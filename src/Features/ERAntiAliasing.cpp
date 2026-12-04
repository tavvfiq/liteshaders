// ER Anti-Aliasing: Elden Ring style single-frame edge AA on the tonemapped image (roadmap step 6, camera: AA).
// Elden Ring ships single-frame post AA (FXAA / directionally localized AA) rather than a temporal one; this is a
// clean-room shader in that spirit (Data\Shaders\LiteShaders\ERAntiAliasing.hlsl): no history and no jitter, so it
// cannot ghost or reveal per-frame noise, which matters because the user plays without TAA (bUseTAA=0).
// Runs from PostProcess::RunTonemap right after the tonemap owner wrote the LDR target and before the UI: the target
// is copied to a scratch texture, then the AA pass reads the copy and writes the target. Skipped in menus /
// passthrough frames. Vanilla FXAA (bFXAAEnabled) would stack on top: the menu says so when it is on.
#include "D3D.h"
#include "Feature.h"
#include "PerfOverlay.h"
#include "PostProcess.h"

#include <imgui.h>

namespace
{
	// ---- ERAntiAliasing.hlsl cbuffer AAParams (b0) ----
	struct AAParams
	{
		std::array<float, 4> texel;     // 1/w, 1/h, w, h
		std::array<float, 4> settings;  // abs threshold, relative threshold, edge strength, sub-pixel strength
		std::array<float, 4> settings2; // long-edge reach (px), debug view
	};

	// typed view format of a (possibly typeless) LDR target
	DXGI_FORMAT ViewFormat(DXGI_FORMAT a_f)
	{
		switch (a_f) {
		case DXGI_FORMAT_R8G8B8A8_TYPELESS: return DXGI_FORMAT_R8G8B8A8_UNORM;
		case DXGI_FORMAT_B8G8R8A8_TYPELESS: return DXGI_FORMAT_B8G8R8A8_UNORM;
		case DXGI_FORMAT_R10G10B10A2_TYPELESS: return DXGI_FORMAT_R10G10B10A2_UNORM;
		case DXGI_FORMAT_R16G16B16A16_TYPELESS: return DXGI_FORMAT_R16G16B16A16_FLOAT;
		default: return a_f;
		}
	}
}

class ERAntiAliasing final : public Feature
{
public:
	std::string_view Id() const override { return "ERAntiAliasing"; }
	std::string_view DisplayName() const override { return "Elden Ring Anti-Aliasing"; }

	// ---- settings ----
	struct Settings
	{
		float absThreshold = 0.04f;   // luma contrast below this is left alone (flat areas, noise)
		float relThreshold = 0.10f;   // ... or below this fraction of the local maximum
		float edgeStrength = 1.0f;
		float subpixel = 0.5f;        // thin single-pixel features
		float longEdge = 6.0f;        // reach of the long stair-step taps, pixels (0 = off)
		int   debugView = 0;          // 0 off, 1 show where it applies
	} settings;

	void LoadSettings(const nlohmann::json& a_j) override
	{
		auto& s = settings;
		s.absThreshold = a_j.value("absThreshold", s.absThreshold);
		s.relThreshold = a_j.value("relThreshold", s.relThreshold);
		s.edgeStrength = a_j.value("edgeStrength", s.edgeStrength);
		s.subpixel = a_j.value("subpixel", s.subpixel);
		s.longEdge = a_j.value("longEdge", s.longEdge);
		s.debugView = a_j.value("debugView", s.debugView);
	}

	void SaveSettings(nlohmann::json& a_j) const override
	{
		const auto& s = settings;
		a_j["absThreshold"] = s.absThreshold;
		a_j["relThreshold"] = s.relThreshold;
		a_j["edgeStrength"] = s.edgeStrength;
		a_j["subpixel"] = s.subpixel;
		a_j["longEdge"] = s.longEdge;
		a_j["debugView"] = s.debugView;
	}

	void Sanitize() override
	{
		auto& s = settings;
		s.absThreshold = std::clamp(s.absThreshold, 0.0f, 0.5f);
		s.relThreshold = std::clamp(s.relThreshold, 0.0f, 1.0f);
		s.edgeStrength = std::clamp(s.edgeStrength, 0.0f, 1.0f);
		s.subpixel = std::clamp(s.subpixel, 0.0f, 1.0f);
		s.longEdge = std::clamp(s.longEdge, 0.0f, 12.0f);
		s.debugView = std::clamp(s.debugView, 0, 1);
	}

	void DrawSettings() override
	{
		auto& s = settings;
		ImGui::TextWrapped("Single-frame edge anti-aliasing on the final image, as Elden Ring does it: no history, so no ghosting "
						   "and no frame-to-frame noise. Runs after ER Tonemap.");
		if (vanillaFXAA)
			ImGui::TextColored({ 1.0f, 0.7f, 0.3f, 1.0f }, "Vanilla FXAA (bFXAAEnabled) is also on: both would smooth the image.");
		ImGui::SliderFloat("Edge strength", &s.edgeStrength, 0.0f, 1.0f, "%.2f");
		ImGui::SliderFloat("Sub-pixel (thin details)", &s.subpixel, 0.0f, 1.0f, "%.2f");
		ImGui::SliderFloat("Long-edge reach (px)", &s.longEdge, 0.0f, 12.0f, "%.1f");
		ImGui::SliderFloat("Contrast threshold", &s.absThreshold, 0.0f, 0.2f, "%.3f");
		ImGui::SliderFloat("Relative threshold", &s.relThreshold, 0.0f, 0.5f, "%.2f");
		ImGui::Combo("Debug view", &s.debugView, "Off\0Show where it applies\0");
		ImGui::Text("Status: %s", status);
		Sanitize();
	}

	void DrawOverlayStats() override { ImGui::Text("ER AA: %s", status); }

	void SetupResources() override
	{
		ps = PostProcess::CompilePS("ERAntiAliasing.hlsl");
		if (!ps)
			throw std::runtime_error("ERAntiAliasing.hlsl failed to compile, see the log");
		params.Create(D3D::device);
		if (auto* prefs = RE::INIPrefSettingCollection::GetSingleton())
			if (auto* fxaa = prefs->GetSetting("bFXAAEnabled:Display"))
				vanillaFXAA = fxaa->data.b;
		logger::info("[{}] ready (vanilla FXAA {})", Id(), vanillaFXAA ? "also on" : "off");
	}

	void OnResize() override { scratch.Reset(), scratchSrv.Reset(); }

	// PostProcess::RunTonemap, after the tonemap owner wrote a_target (render thread, state already backed up)
	void Apply(ID3D11Texture2D* a_target, ID3D11RenderTargetView* a_rtv)
	{
		if (!enabled || failed || !ps || !a_target || !a_rtv)
			return;
		D3D11_TEXTURE2D_DESC desc{};
		a_target->GetDesc(&desc);
		if (!EnsureScratch(desc)) {
			status = "scratch texture creation failed";
			return;
		}
		PerfOverlay::Scope scope("Post", Id());
		auto* c = D3D::context;
		c->CopySubresourceRegion(scratch.Get(), 0, 0, 0, 0, a_target, 0, nullptr);

		const auto& s = settings;
		const float w = static_cast<float>(desc.Width), h = static_cast<float>(desc.Height);
		params.Update(c, { { 1.0f / w, 1.0f / h, w, h }, { s.absThreshold, s.relThreshold, s.edgeStrength, s.subpixel },
							 { s.longEdge, static_cast<float>(s.debugView), 0.0f, 0.0f } });
		ID3D11Buffer* cb = params.Get();
		c->PSSetConstantBuffers(0, 1, &cb);
		ID3D11SamplerState* sampler = PostProcess::LinearClamp();
		c->PSSetSamplers(0, 1, &sampler);
		ID3D11ShaderResourceView* srv = scratchSrv.Get();
		c->PSSetShaderResources(0, 1, &srv);
		PostProcess::DrawFullscreen(ps.Get(), a_rtv, desc.Width, desc.Height);
		ID3D11ShaderResourceView* none = nullptr;
		c->PSSetShaderResources(0, 1, &none);
		status = "running";
	}

private:
	bool EnsureScratch(const D3D11_TEXTURE2D_DESC& a_desc)
	{
		if (scratch) {
			D3D11_TEXTURE2D_DESC have{};
			scratch->GetDesc(&have);
			if (have.Width == a_desc.Width && have.Height == a_desc.Height && have.Format == a_desc.Format)
				return true;
			scratch.Reset();
			scratchSrv.Reset();
		}
		D3D11_TEXTURE2D_DESC d{ a_desc.Width, a_desc.Height, 1, 1, a_desc.Format, { 1, 0 }, D3D11_USAGE_DEFAULT, D3D11_BIND_SHADER_RESOURCE, 0, 0 };
		if (FAILED(D3D::device->CreateTexture2D(&d, nullptr, &scratch)))
			return false;
		D3D11_SHADER_RESOURCE_VIEW_DESC v{};
		v.Format = ViewFormat(a_desc.Format);
		v.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
		v.Texture2D.MipLevels = 1;
		if (FAILED(D3D::device->CreateShaderResourceView(scratch.Get(), &v, &scratchSrv))) {
			scratch.Reset();
			return false;
		}
		return true;
	}

	ComPtr<ID3D11PixelShader>                   ps;
	PostProcess::ConstantBuffer<AAParams>       params;
	ComPtr<ID3D11Texture2D>                     scratch;
	ComPtr<ID3D11ShaderResourceView>            scratchSrv;
	bool                                        vanillaFXAA = false;
	const char*                                 status = "waiting for the first frame";
};

static Feature::Registrar<ERAntiAliasing> reg;

// PostProcess.cpp: after the tonemap owner ran (not in menus / passthrough)
void ERAntiAliasing_Apply(ID3D11Texture2D* a_target, ID3D11RenderTargetView* a_rtv)
{
	Feature::Registrar<ERAntiAliasing>::instance.Apply(a_target, a_rtv);
}
