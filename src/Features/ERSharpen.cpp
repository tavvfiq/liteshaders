// ER Sharpen: RCAS (Robust Contrast Adaptive Sharpening) on the display image, after ER Anti-Aliasing and before the UI.
// Base = Bottled Shaders' RCAS (src/Features/Upscaling/RCAS/RCAS.cpp + Upscaling.cpp slider conversion, shader
// features/Upscaling/Shaders/Upscaling/RCAS/RCAS.hlsl, AMD FSR1 RCAS, MIT). Bottled only sharpens the DLSS output in HDR;
// LiteShaders has no upscaler, so the same pass runs on the final LDR image, where Elden Ring's SharpenFilter sits.
// Bottled's compute + UAV becomes a pixel pass (the LDR target may have no UAV): copy the target, draw RCAS into it,
// the same pattern as ER Anti-Aliasing. Off by default (Bottled default: sharpening off, 0).
#include "D3D.h"
#include "Feature.h"
#include "PerfOverlay.h"
#include "PostProcess.h"

#include <imgui.h>

namespace
{
	// ---- ERSharpen.hlsl cbuffer RCASConfig (b0) ----
	struct RCASConfig
	{
		float sharpness = 0.0f;  // RCAS attenuation
		float debugView = 0.0f;
		float pad[2]{};
	};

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

class ERSharpen final : public Feature
{
public:
	ERSharpen() { enabled = false; }

	std::string_view Id() const override { return "ERSharpen"; }
	std::string_view DisplayName() const override { return "Elden Ring Sharpen (RCAS)"; }

	void LoadSettings(const nlohmann::json& a_j) override
	{
		sharpness = a_j.value("sharpness", sharpness);
		debugView = a_j.value("debugView", debugView);
		Sanitize();
	}

	void SaveSettings(nlohmann::json& a_j) const override
	{
		a_j["sharpness"] = sharpness;
		a_j["debugView"] = debugView;
	}

	void Sanitize() override  // Bottled Upscaling sharpness sanitize: finite, 0..1
	{
		sharpness = std::isfinite(sharpness) ? std::clamp(sharpness, 0.0f, 1.0f) : 0.5f;
	}

	void DrawSettings() override
	{
		ImGui::TextWrapped("Contrast-adaptive sharpening (AMD RCAS, from Bottled Shaders) on the final image, after ER Anti-Aliasing. "
						   "Sharpens detail without haloes; flat and noisy areas are left alone.");
		ImGui::SliderFloat("Sharpness", &sharpness, 0.0f, 1.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
		ImGui::Checkbox("Debug view (show sharpening)", &debugView);
		ImGui::Text("Status: %s", status);
		Sanitize();
	}

	void DrawOverlayStats() override { ImGui::Text("ER Sharpen: %s", status); }

	void SetupResources() override
	{
		ps = PostProcess::CompilePS("ERSharpen.hlsl");
		if (!ps)
			throw std::runtime_error("ERSharpen.hlsl failed to compile, see the log");
		config.Create(D3D::device);
		logger::info("[{}] ready", Id());
	}

	void OnResize() override { scratch.Reset(), scratchSrv.Reset(); }

	// PostProcess::RunTonemap, after ER Anti-Aliasing (render thread, state already backed up)
	void Apply(ID3D11Texture2D* a_target, ID3D11RenderTargetView* a_rtv)
	{
		if (!enabled || failed || !ps || !a_target || !a_rtv || sharpness <= 0.0f)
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
		// Bottled Upscaling.cpp (FSR3 slider -> RCAS attenuation): exp2(-(-2 * slider + 2))
		config.Update(c, { std::exp2(2.0f * sharpness - 2.0f), debugView ? 1.0f : 0.0f });
		ID3D11Buffer* cb = config.Get();
		c->PSSetConstantBuffers(0, 1, &cb);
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

	float                                     sharpness = 0.5f;
	bool                                      debugView = false;
	ComPtr<ID3D11PixelShader>                 ps;
	PostProcess::ConstantBuffer<RCASConfig>   config;
	ComPtr<ID3D11Texture2D>                   scratch;
	ComPtr<ID3D11ShaderResourceView>          scratchSrv;
	const char*                               status = "waiting for the first frame";
};

static Feature::Registrar<ERSharpen> reg;

// PostProcess.cpp: after ER Anti-Aliasing (not in menus / passthrough)
void ERSharpen_Apply(ID3D11Texture2D* a_target, ID3D11RenderTargetView* a_rtv)
{
	Feature::Registrar<ERSharpen>::instance.Apply(a_target, a_rtv);
}
