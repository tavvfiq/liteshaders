// ERAOShadows: "Elden Ring style" ambient occlusion + sun contact shadows (roadmap step 3,
// docs/ER_AO_SHADOWS_DESIGN.md). Clean-room concepts, no FromSoftware code:
//   AO: depth-only, half resolution, 8 symmetric sample pairs on a disk sized in world units, per-pixel / per-frame
//       rotation (interleaved gradient noise), range check, temporal reprojection, bilateral upsample.
//   Contact shadows: a short screen-space march from every pixel toward the sun (full resolution, jittered).
// Per frame in Feature::Prepass (main world, before the first opaque batch) from the z-prepass depth copy:
//   ERAO/ERAOCS.hlsl         half-res AO + temporal  -> history[cur] (R16G16F: AO, view depth)
//   ERAO/ERAOResolveCS.hlsl  bilateral AO + march    -> output (RGBA16F: AO, contact shadow, surface depth), PS t59
// The replaced Lighting / RunGrass shaders (LS_ER_AO, tools/patches/61-er-ao-shadows.patch, ERAO/ERAOApply.hlsli)
// apply them per light term through the ER light-rig weights (ERLightRig.cpp: key AO / contact-shadow weights,
// opposite / fill AO weights, ambient and specular AO weights), not as a final-colour multiply. Vanilla SAO is off
// while ER AO produced this frame (VanillaSAO.h, shared with SSGI).
// The CS ports stand down while their ER counterpart runs (ERAOShadows.h): SSGI for AO, ScreenSpaceShadows for
// contact shadows. Interiors / no full sky: no contact shadows (no real sun); AO stays.
#include "Features/ERAOShadows.h"
#include "Features/ReverseZ.h"

#include "D3D.h"
#include "Feature.h"
#include "PostProcess.h"
#include "ShaderCompiler.h"
#include "SharedData.h"
#include "VanillaSAO.h"

#include <imgui.h>

namespace
{
	constexpr std::size_t kApplyOffset = 224;  // LiteShaders/LiteParams.hlsli ERAO

	// ---- ERAO/ERAOCommon.hlsli cbuffer ERAOCB (b0) ----
	struct alignas(16) ERAOCB
	{
		float halfSize[4];
		float fullSize[4];
		float aoParams[4];      // radius, max radius px, intensity, power
		float aoParams2[4];     // -, temporal weight, history valid, frame index
		float shadowParams[4];  // ray length, steps, thickness, max distance
		float enable[4];        // AO on, shadows on
		// last frame's main camera, from LiteShaders' own snapshot: the engine's PerFrame "previous" matrices can
		// belong to the other camera it alternates with, which broke reprojection while moving (user 0.10.8)
		float prevViewProj[16];  // PerFrame CameraViewProjUnjittered bytes (row_major in HLSL)
		float prevPosAdjust[4];
	};
	static_assert(sizeof(ERAOCB) == 176);

	struct Tex
	{
		ComPtr<ID3D11Texture2D>           res;
		ComPtr<ID3D11ShaderResourceView>  srv;
		ComPtr<ID3D11UnorderedAccessView> uav;
	};

	Tex MakeTex(UINT a_width, UINT a_height, DXGI_FORMAT a_format)
	{
		Tex t;
		const D3D11_TEXTURE2D_DESC desc{ a_width, a_height, 1, 1, a_format, { 1, 0 }, D3D11_USAGE_DEFAULT,
			D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS, 0, 0 };
		if (FAILED(D3D::device->CreateTexture2D(&desc, nullptr, &t.res)) || FAILED(D3D::device->CreateShaderResourceView(t.res.Get(), nullptr, &t.srv)) ||
			FAILED(D3D::device->CreateUnorderedAccessView(t.res.Get(), nullptr, &t.uav)))
			throw std::runtime_error(std::format("ER AO texture {}x{} (format {}) creation failed", a_width, a_height, static_cast<int>(a_format)));
		return t;
	}

	bool MenuOpen(std::string_view a_name)
	{
		auto* ui = RE::UI::GetSingleton();
		return ui && ui->IsMenuOpen(a_name);
	}
}

class ERAOShadowsFeature final : public Feature
{
public:
	std::string_view Id() const override { return "ERAOShadows"; }
	std::string_view DisplayName() const override { return "Elden Ring AO + Contact Shadows"; }

	struct Settings
	{
		bool  ao = true;
		bool  shadows = true;
		float aoRadius = 40.0f;      // units
		float aoMaxPixels = 80.0f;   // full-res px
		float aoIntensity = 1.2f;
		float aoPower = 1.3f;
		float temporal = 0.85f;
		float shadowLength = 40.0f;  // units
		int   shadowSteps = 16;
		float shadowThickness = 20.0f;   // units
		float shadowDistance = 3000.0f;  // units
		float aoStrength = 1.0f;
		float shadowStrength = 1.0f;
		float surfaceTolerance = 0.02f;  // relative depth for "this fragment is the z-prepass surface"
	} settings;

	void LoadSettings(const nlohmann::json& a_j) override
	{
		auto& s = settings;
		s.ao = a_j.value("ao", s.ao);
		s.shadows = a_j.value("shadows", s.shadows);
		s.aoRadius = a_j.value("aoRadius", s.aoRadius);
		s.aoMaxPixels = a_j.value("aoMaxPixels", s.aoMaxPixels);
		s.aoIntensity = a_j.value("aoIntensity", s.aoIntensity);
		s.aoPower = a_j.value("aoPower", s.aoPower);
		s.temporal = a_j.value("temporal", s.temporal);
		s.shadowLength = a_j.value("shadowLength", s.shadowLength);
		s.shadowSteps = a_j.value("shadowSteps", s.shadowSteps);
		s.shadowThickness = a_j.value("shadowThickness", s.shadowThickness);
		s.shadowDistance = a_j.value("shadowDistance", s.shadowDistance);
		s.aoStrength = a_j.value("aoStrength", s.aoStrength);
		s.shadowStrength = a_j.value("shadowStrength", s.shadowStrength);
		s.surfaceTolerance = a_j.value("surfaceTolerance", s.surfaceTolerance);
	}

	void SaveSettings(nlohmann::json& a_j) const override
	{
		const auto& s = settings;
		a_j["ao"] = s.ao;
		a_j["shadows"] = s.shadows;
		a_j["aoRadius"] = s.aoRadius;
		a_j["aoMaxPixels"] = s.aoMaxPixels;
		a_j["aoIntensity"] = s.aoIntensity;
		a_j["aoPower"] = s.aoPower;
		a_j["temporal"] = s.temporal;
		a_j["shadowLength"] = s.shadowLength;
		a_j["shadowSteps"] = s.shadowSteps;
		a_j["shadowThickness"] = s.shadowThickness;
		a_j["shadowDistance"] = s.shadowDistance;
		a_j["aoStrength"] = s.aoStrength;
		a_j["shadowStrength"] = s.shadowStrength;
		a_j["surfaceTolerance"] = s.surfaceTolerance;
	}

	void Sanitize() override
	{
		auto& s = settings;
		const Settings d{};
		auto clamp = [](auto& v, auto def, auto lo, auto hi) { v = std::isfinite(static_cast<double>(v)) ? std::clamp(v, lo, hi) : def; };
		clamp(s.aoRadius, d.aoRadius, 1.0f, 400.0f);
		clamp(s.aoMaxPixels, d.aoMaxPixels, 4.0f, 256.0f);
		clamp(s.aoIntensity, d.aoIntensity, 0.0f, 4.0f);
		clamp(s.aoPower, d.aoPower, 0.25f, 4.0f);
		clamp(s.temporal, d.temporal, 0.0f, 0.97f);
		clamp(s.shadowLength, d.shadowLength, 1.0f, 400.0f);
		clamp(s.shadowSteps, d.shadowSteps, 4, 64);
		clamp(s.shadowThickness, d.shadowThickness, 1.0f, 400.0f);
		clamp(s.shadowDistance, d.shadowDistance, 100.0f, 40000.0f);
		clamp(s.aoStrength, d.aoStrength, 0.0f, 1.0f);
		clamp(s.shadowStrength, d.shadowStrength, 0.0f, 1.0f);
		clamp(s.surfaceTolerance, d.surfaceTolerance, 0.001f, 0.2f);
		PushApply(applyActive);
	}

	void DrawSettings() override
	{
		auto& s = settings;
		bool changed = false;
		if (ImGui::Button("Reset to defaults")) {
			s = Settings{};
			changed = true;
		}
		ImGui::TextWrapped("ER-style ambient occlusion and sun contact shadows from the depth buffer, applied per light "
						   "through the ER light rig weights. Replaces vanilla SSAO; Community Shaders SSGI and Contact "
						   "Shadows stand down while these run.");
		ImGui::Text("Status: %s", status);
		changed |= ImGui::Checkbox("Ambient occlusion", &s.ao);
		ImGui::BeginDisabled(!s.ao);
		changed |= ImGui::SliderFloat("Radius (units)", &s.aoRadius, 1.0f, 400.0f, "%.0f");
		changed |= ImGui::SliderFloat("Max radius (px)", &s.aoMaxPixels, 4.0f, 256.0f, "%.0f");
		changed |= ImGui::SliderFloat("Intensity", &s.aoIntensity, 0.0f, 4.0f, "%.2f");
		changed |= ImGui::SliderFloat("Power", &s.aoPower, 0.25f, 4.0f, "%.2f");
		changed |= ImGui::SliderFloat("Temporal", &s.temporal, 0.0f, 0.97f, "%.2f");
		changed |= ImGui::SliderFloat("AO strength", &s.aoStrength, 0.0f, 1.0f, "%.2f");
		ImGui::EndDisabled();
		changed |= ImGui::Checkbox("Contact shadows", &s.shadows);
		ImGui::BeginDisabled(!s.shadows);
		changed |= ImGui::SliderFloat("Ray length (units)", &s.shadowLength, 1.0f, 400.0f, "%.0f");
		changed |= ImGui::SliderInt("Steps", &s.shadowSteps, 4, 64);
		changed |= ImGui::SliderFloat("Thickness (units)", &s.shadowThickness, 1.0f, 400.0f, "%.0f");
		changed |= ImGui::SliderFloat("Max distance (units)", &s.shadowDistance, 100.0f, 40000.0f, "%.0f");
		changed |= ImGui::SliderFloat("Shadow strength", &s.shadowStrength, 0.0f, 1.0f, "%.2f");
		ImGui::EndDisabled();
		changed |= ImGui::SliderFloat("Surface match tolerance", &s.surfaceTolerance, 0.001f, 0.2f, "%.3f");
		if (changed)
			Sanitize();
	}

	// value = which parts run (1 AO, 2 contact shadows): ticking one changes the define, so the menu rebuilds the
	// shader cache and the CS ports (which stand down per part) re-evaluate their own defines in the same rebuild
	void ShaderDefines(std::vector<std::pair<std::string, std::string>>& a_out) const override
	{
		a_out.emplace_back("LS_ER_AO", std::to_string((settings.ao ? 1 : 0) | (settings.shadows ? 2 : 0)));
	}

	void SetupResources() override { PushApply(false); }
	void OnResize() override
	{
		SharedData::SetERAOView(White());  // SharedData keeps a raw pointer and rebinds it every frame
		DropTextures();
	}
	void ResetHistory() override { historyValid = false; }

	bool UsesPrepass() const override { return true; }

	void FrameBoundary() override
	{
		++frame;
		if (wasLoading && !MenuOpen(RE::LoadingMenu::MENU_NAME))
			historyValid = false;  // new cell: last frame's AO is somewhere else
		wasLoading = MenuOpen(RE::LoadingMenu::MENU_NAME);
		if (!enabled && output.res) {
			SharedData::SetERAOView(White());
			DropTextures();
		}
		// b13 is uploaded once, at the next frame's first draw: the shaders apply the result only when it was produced
		// in the frame just finished (an unbound t59 reads 0 = black, so "not running" must mean strength 0)
		const bool ran = enabled && lastRunFrame + 1 == frame;
		PushApply(ran);
		// vanilla SAO only goes while ER AO actually produced the frame that was just shown
		VanillaSAO::Request(VanillaSAO::kERAO, ran && settings.ao, Id());
	}

	void Prepass() override
	{
		try {
			Run();
		} catch (...) {
			// Fail() follows (Feature::PrepassAll) and FrameBoundary stops for a failed feature: undo everything now
			PushApply(false);
			SharedData::SetERAOView(White());
			VanillaSAO::Request(VanillaSAO::kERAO, false, Id());
			throw;
		}
	}

	bool AOActive() const { return enabled && !failed && settings.ao; }
	bool ShadowsActive() const { return enabled && !failed && settings.shadows; }

private:
	void Run()
	{
		// a missing shader must not leave LS_ER_AO reading an unbound (black = fully occluded) t59:
		// throwing makes Feature::PrepassAll call Fail(), which drops the define with a shader-cache clear
		if (!EnsureResources())
			throw std::runtime_error(status);
		SharedData::SetERAOView(White());  // written below as a UAV
		auto* depth = ReverseZ::ForwardDepth(d3d_cast<ID3D11ShaderResourceView>(  // forward convention under Reverse-Z
			RE::BSGraphics::Renderer::GetSingleton()->GetDepthStencilData().depthStencils[RE::RENDER_TARGETS_DEPTHSTENCIL::kPOST_ZPREPASS_COPY].depthSRV));
		if (!depth) {
			const FLOAT one[4]{ 1, 1, 0, 0 };  // depth 0: no surface, the apply step keeps (1, 1)
			D3D::context->ClearUnorderedAccessViewFloat(output.uav.Get(), one);
			SharedData::SetERAOView(output.srv.Get());
			historyValid = false;
			return SetStatus("idle: no z-prepass depth copy");
		}
		Draw(depth);
		SharedData::SetERAOView(output.srv.Get());
	}

	void SetStatus(const char* a_status)
	{
		if (a_status != status)
			logger::debug("[{}] status: {}", Id(), a_status);
		status = a_status;
	}

	// a_active: t59 holds this frame's result; otherwise the shaders read strength 0 (no AO, no contact shadow)
	void PushApply(bool a_active)
	{
		applyActive = a_active;
		const auto& s = settings;
		const std::array<float, 4> p{ a_active ? s.aoStrength : 0.0f, a_active ? s.shadowStrength : 0.0f, s.surfaceTolerance, 0.0f };
		SharedData::SetLiteParams(p.data(), sizeof(p), kApplyOffset);
	}

	// 1x1 (AO 1, shadow 1) bound whenever t59 holds no result (failure mid-frame, resize, UAV write): the b13
	// strengths of the frame may still be on, and an unbound t59 reads 0 = black + fully shadowed
	ID3D11ShaderResourceView* White()
	{
		if (!white) {
			const std::uint8_t texel[2]{ 255, 255 };
			const D3D11_TEXTURE2D_DESC desc{ 1, 1, 1, 1, DXGI_FORMAT_R8G8_UNORM, { 1, 0 }, D3D11_USAGE_IMMUTABLE, D3D11_BIND_SHADER_RESOURCE, 0, 0 };
			const D3D11_SUBRESOURCE_DATA data{ texel, 2, 0 };
			ComPtr<ID3D11Texture2D> tex;
			if (SUCCEEDED(D3D::device->CreateTexture2D(&desc, &data, &tex)))
				D3D::device->CreateShaderResourceView(tex.Get(), nullptr, &white);
		}
		return white.Get();
	}

	// callers rebind t59 to White() first
	void DropTextures()
	{
		history[0] = history[1] = output = {};
		width = height = 0;
		historyValid = false;
	}

	bool EnsureResources()
	{
		auto* mainTex = D3D::GetTarget(RE::RENDER_TARGETS::kMAIN).texture;
		if (!mainTex) {
			SetStatus("no kMAIN render target");
			return false;
		}
		D3D11_TEXTURE2D_DESC desc{};
		mainTex->GetDesc(&desc);
		if (desc.Width != width || desc.Height != height) {
			SharedData::SetERAOView(White());
			DropTextures();
			const UINT hw = std::max(desc.Width / 2, 1u), hh = std::max(desc.Height / 2, 1u);
			history[0] = MakeTex(hw, hh, DXGI_FORMAT_R16G16_FLOAT);  // throws -> Fail (Feature::PrepassAll guard)
			history[1] = MakeTex(hw, hh, DXGI_FORMAT_R16G16_FLOAT);
			output = MakeTex(desc.Width, desc.Height, DXGI_FORMAT_R16G16B16A16_FLOAT);  // + surface depth (ERAOApply match)
			width = desc.Width;
			height = desc.Height;
			logger::info("[{}] textures {}x{} (AO {}x{})", Id(), width, height, hw, hh);
		}
		if (!cbuffer.Get())
			cbuffer.Create(D3D::device);
		if (ShaderCompiler::Generation() != compiledGeneration) {
			compiledGeneration = ShaderCompiler::Generation();
			const std::vector<std::pair<std::string, std::string>> defines{ { "COMPUTESHADER", "" } };
			aoCS = PostProcess::CompileCS("ERAO\\ERAOCS.hlsl", defines);
			resolveCS = PostProcess::CompileCS("ERAO\\ERAOResolveCS.hlsl", defines);
			if (!aoCS || !resolveCS)
				logger::error("[{}] ERAO compute shaders failed to compile (see the shader compiler log lines)", Id());
		}
		if (!aoCS || !resolveCS) {
			SetStatus("compute shaders failed to compile (see log)");
			return false;
		}
		return true;
	}

	void Draw(ID3D11ShaderResourceView* a_depth)
	{
		auto* c = D3D::context;
		const auto& s = settings;
		// this frame's main camera (snapshot of the world pass's first PerFrame upload); last frame's kept below
		float curViewProj[16]{}, curPosAdjust[4]{};
		const bool camera = SharedData::PerFrameSnapshot(12 * 16, curViewProj, sizeof(curViewProj)) &&
		                    SharedData::PerFrameSnapshot(40 * 16, curPosAdjust, sizeof(curPosAdjust));
		const bool history_ok = historyValid && lastRunFrame + 1 == frame && camera && prevCameraValid;
		auto* sky = RE::Sky::GetSingleton();
		const bool sun = s.shadows && sky && sky->mode.get() == RE::Sky::Mode::kFull && !SharedData::Current().InInterior;
		const UINT hw = std::max(width / 2, 1u), hh = std::max(height / 2, 1u);

		ERAOCB data{};
		const float fw = static_cast<float>(width), fh = static_cast<float>(height);
		const float hwf = static_cast<float>(hw), hhf = static_cast<float>(hh);
		std::array<float, 4> v;
		v = { hwf, hhf, 1.0f / hwf, 1.0f / hhf };
		std::copy(v.begin(), v.end(), data.halfSize);
		v = { fw, fh, 1.0f / fw, 1.0f / fh };
		std::copy(v.begin(), v.end(), data.fullSize);
		v = { s.aoRadius, s.aoMaxPixels, s.aoIntensity, s.aoPower };
		std::copy(v.begin(), v.end(), data.aoParams);
		v = { 0.0f, s.temporal, history_ok ? 1.0f : 0.0f, static_cast<float>(SharedData::GameTAA() ? frame % 1024 : 0) };  // TAA off: static pattern (thin-edge flashes, user video 12-39-38)
		std::copy(v.begin(), v.end(), data.aoParams2);
		v = { s.shadowLength, static_cast<float>(s.shadowSteps), s.shadowThickness, s.shadowDistance };
		std::copy(v.begin(), v.end(), data.shadowParams);
		v = { s.ao ? 1.0f : 0.0f, sun ? 1.0f : 0.0f, 0.0f, 0.0f };
		std::copy(v.begin(), v.end(), data.enable);
		std::copy(std::begin(prevViewProj), std::end(prevViewProj), data.prevViewProj);
		std::copy(std::begin(prevPosAdjust), std::end(prevPosAdjust), data.prevPosAdjust);
		cbuffer.Update(c, data);
		std::copy(std::begin(curViewProj), std::end(curViewProj), prevViewProj);
		std::copy(std::begin(curPosAdjust), std::end(curPosAdjust), prevPosAdjust);
		prevCameraValid = camera;

		SharedData::BindForCompute();  // b4-b6 + engine PerFrame b12 (main camera at the start of the world pass)
		ID3D11Buffer* cb = cbuffer.Get();
		c->CSSetConstantBuffers(0, 1, &cb);

		const int cur = current ^ 1;
		// pass 1: half-res AO + temporal into history[cur]
		ID3D11ShaderResourceView* views[2] = { a_depth, history[current].srv.Get() };
		ID3D11UnorderedAccessView* uav = history[cur].uav.Get();
		c->CSSetShaderResources(0, 2, views);
		c->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);
		c->CSSetShader(aoCS.Get(), nullptr, 0);
		c->Dispatch((hw + 7) / 8, (hh + 7) / 8, 1);

		// pass 2: full-res bilateral AO + contact shadows into the output
		ID3D11UnorderedAccessView* nullUav = nullptr;
		c->CSSetUnorderedAccessViews(0, 1, &nullUav, nullptr);
		views[1] = history[cur].srv.Get();
		c->CSSetShaderResources(0, 2, views);
		uav = output.uav.Get();
		c->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);
		c->CSSetShader(resolveCS.Get(), nullptr, 0);
		c->Dispatch((width + 7) / 8, (height + 7) / 8, 1);

		ID3D11ShaderResourceView* nullViews[2]{};
		ID3D11Buffer*             nullCb = nullptr;
		c->CSSetShaderResources(0, 2, nullViews);
		c->CSSetUnorderedAccessViews(0, 1, &nullUav, nullptr);
		c->CSSetConstantBuffers(0, 1, &nullCb);
		c->CSSetShader(nullptr, nullptr, 0);

		current = cur;
		historyValid = true;
		lastRunFrame = frame;
		SetStatus(sun ? "running" : "running (AO only: interior / no sun)");
	}

	Tex                                    history[2], output;
	ComPtr<ID3D11ShaderResourceView>       white;  // never dropped
	int                                    current = 0;
	UINT                                   width = 0, height = 0;
	bool                                   historyValid = false;
	float                                  prevViewProj[16]{}, prevPosAdjust[4]{};  // last frame's main camera (Draw)
	bool                                   prevCameraValid = false;
	bool                                   applyActive = false;
	bool                                   wasLoading = false;
	std::uint32_t                          frame = 0;
	std::uint32_t                          lastRunFrame = ~0u - 1;
	PostProcess::ConstantBuffer<ERAOCB>    cbuffer;
	ComPtr<ID3D11ComputeShader>            aoCS, resolveCS;
	std::uint32_t                          compiledGeneration = ~0u;
	const char*                            status = "waiting for the first world frame";
};

static Feature::Registrar<ERAOShadowsFeature> reg;

namespace ERAOShadows
{
	bool AOActive() { return Feature::Registrar<ERAOShadowsFeature>::instance.AOActive(); }
	bool ShadowsActive() { return Feature::Registrar<ERAOShadowsFeature>::instance.ShadowsActive(); }
}
