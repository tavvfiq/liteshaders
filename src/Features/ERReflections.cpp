// ER Reflections (roadmap step 5, docs/ER_REFLECTIONS_DESIGN.md, DECISIONS 57). Clean-room after Elden Ring's
// screen-space reflections + local probe concept (decompiled ER shaders read for concepts only, no code used).
// After the opaque world (RenderWorld -> BlendedDecals, ScreenSpaceGI's call site, before the ER fog composite):
// copy kMAIN, then LiteShaders/ERReflections.hlsl adds a Fresnel-weighted reflection on glossy pixels (the vanilla SSR
// mask the forward Lighting PS writes into kNORMAL_TAAMASK_SSRMASK.w), traced in screen space and falling back to
// the engine's camera-centred reflection cubemap (DALC ambient when no face was rendered for 30 frames).
// Deferred (Deferred.cpp): the composite writes the same normal + SSR mask back to that target (MASKS2.y, patch 81).
// Camera: main-camera PerFrame snapshot (SharedData::BindForPost, 0.8.6 rule). Depth: forward convention (Reverse-Z).
// No per-frame jitter (user plays with TAA off). Off by default (heavy full-screen trace).
// Reflection mode (0.18.0): "Material-aware" (default) = with deferred + Dynamic Cubemaps, Trace() runs before the
// composite on the pixels it reflects (REFLECTANCE > 0) and the composite blends cube -> trace by the material's
// reflectance (Bottled SSR formula); the classic pass below covers the rest (vanilla glossy pixels). "Classic" or no
// deferred / Dynamic Cubemaps = the additive pass alone, as before.
#include "Features/ERReflections.h"

#include "D3D.h"
#include "Deferred.h"
#include "Feature.h"
#include "Hooks.h"
#include "PerfOverlay.h"
#include "PostProcess.h"
#include "Features/DynamicCubemaps.h"
#include "SharedData.h"

#include <imgui.h>

namespace
{
	struct alignas(16) ReflectionsCB
	{
		std::array<float, 4> params;   // strength, mask strength, all-surface floor, max distance
		std::array<float, 4> params2;  // steps, thickness, probe valid, sky depth threshold
		std::array<float, 4> params3;  // skip composite-owned pixels (material-aware), unused x3
	};
	static_assert(sizeof(ReflectionsCB) == 48);

	constexpr std::uint32_t kProbeStaleFrames = 30;
}

class ERReflections final : public Feature
{
public:
	ERReflections() { enabled = false; }  // opt-in until tested in game (heavy pass)

	std::string_view Id() const override { return "ERReflections"; }
	std::string_view DisplayName() const override { return "ER Reflections"; }

	struct Settings
	{
		float strength = 1.0f;
		float maskStrength = 1.0f;  // x the vanilla glossy (SSR) mask
		float allSurfaces = 0.0f;   // reflectance floor on every opaque pixel (Fresnel still applies)
		float maxDistance = 4000.0f;
		int   steps = 24;
		float thickness = 64.0f;
		bool  materialAware = true;  // deferred + Dynamic Cubemaps: reflective materials take the trace in the composite
	} settings;

	void LoadSettings(const nlohmann::json& a_j) override
	{
		auto& s = settings;
		s.strength = a_j.value("strength", s.strength);
		s.maskStrength = a_j.value("maskStrength", s.maskStrength);
		s.allSurfaces = a_j.value("allSurfaces", s.allSurfaces);
		s.maxDistance = a_j.value("maxDistance", s.maxDistance);
		s.steps = a_j.value("steps", s.steps);
		s.thickness = a_j.value("thickness", s.thickness);
		s.materialAware = a_j.value("materialAware", s.materialAware);
	}
	void SaveSettings(nlohmann::json& a_j) const override
	{
		const auto& s = settings;
		a_j["strength"] = s.strength;
		a_j["maskStrength"] = s.maskStrength;
		a_j["allSurfaces"] = s.allSurfaces;
		a_j["maxDistance"] = s.maxDistance;
		a_j["steps"] = s.steps;
		a_j["thickness"] = s.thickness;
		a_j["materialAware"] = s.materialAware;
	}
	void Sanitize() override
	{
		auto& s = settings;
		auto clamp = [](float& v, float def, float lo, float hi) { v = std::isfinite(v) ? std::clamp(v, lo, hi) : def; };
		clamp(s.strength, 1.0f, 0.0f, 4.0f);
		clamp(s.maskStrength, 1.0f, 0.0f, 4.0f);
		clamp(s.allSurfaces, 0.0f, 0.0f, 1.0f);
		clamp(s.maxDistance, 4000.0f, 256.0f, 20000.0f);
		clamp(s.thickness, 64.0f, 4.0f, 1024.0f);
		s.steps = std::clamp(s.steps, 4, 96);
	}
	void DrawSettings() override
	{
		auto& s = settings;
		ImGui::TextWrapped("Screen-space reflections on glossy surfaces (the game's own glossy mask), falling back to the camera "
						   "reflection cubemap. Heavy: off by default. Status: %s", status);
		ImGui::SliderFloat("Strength", &s.strength, 0.0f, 4.0f, "%.2f");
		ImGui::SliderFloat("Glossy mask strength", &s.maskStrength, 0.0f, 4.0f, "%.2f");
		ImGui::SliderFloat("All surfaces (wet look)", &s.allSurfaces, 0.0f, 1.0f, "%.2f");
		ImGui::SliderFloat("Max trace distance", &s.maxDistance, 256.0f, 20000.0f, "%.0f");
		ImGui::SliderInt("Trace steps", &s.steps, 4, 96);
		ImGui::SliderFloat("Hit thickness", &s.thickness, 4.0f, 1024.0f, "%.0f");
		ImGui::Checkbox("Material-aware (deferred + Dynamic Cubemaps)", &s.materialAware);
		if (ImGui::IsItemHovered())
			ImGui::SetTooltip("On: metals and other reflective materials take the trace inside the deferred composite, blended with the "
							  "Dynamic Cubemaps reflection by the material's reflectance (no double reflection). Other glossy surfaces keep "
							  "the classic pass. Off: the classic additive pass everywhere (the look before 0.18.0).");
		ImGui::Text("Mode: %s", compositeFrame == frame ? "material-aware (composite) + classic" : "classic");
		Sanitize();
	}
	void DrawOverlayStats() override { ImGui::Text("ER Reflections: %s, probe %s", status, probeValid ? "cubemap" : "ambient"); }

	void FrameBoundary() override
	{
		++frame;
		if (Hooks::LastCubemapFrame().calls)
			lastProbeFrame = frame;
		probeValid = lastProbeFrame && frame - lastProbeFrame <= kProbeStaleFrames;
	}

	bool CompositeWanted() const { return enabled && !failed && settings.materialAware && DynamicCubemaps::Active(); }

	// Deferred.cpp Composite, after the Dynamic Cubemaps update: trace the pixels the composite reflects into `traced`
	ID3D11ShaderResourceView* Trace(const D3D::Target& a_main, ID3D11ShaderResourceView* a_depth, ID3D11ShaderResourceView* a_normalRoughness,
		ID3D11ShaderResourceView* a_reflectance, ID3D11ShaderResourceView* a_masks2)
	{
		if (!CompositeWanted() || !SharedData::inMainWorld || !a_main.texture || !a_main.srv || !a_depth || !a_normalRoughness || !a_reflectance || !a_masks2)
			return nullptr;
		try {
			if (!psTrace) {
				psTrace = PostProcess::CompilePS("ERReflections.hlsl", {}, "TraceMain");
				if (!psTrace)
					throw std::runtime_error("LiteShaders/ERReflections.hlsl TraceMain failed to compile (see log)");
			}
			if (!cbuffer.Get())
				cbuffer.Create(D3D::device);
			D3D11_TEXTURE2D_DESC desc{};
			a_main.texture->GetDesc(&desc);
			EnsureTraced(desc);

			PerfOverlay::Scope scope("World", "ER Reflections trace");
			auto* c = D3D::context;
			D3D::StateBackup backup;
			SharedData::BindForPost(a_depth);  // b4-b6, b12 main-camera snapshot, t17
			const auto& s = settings;
			cbuffer.Update(c, { { s.strength, s.maskStrength, s.allSurfaces, s.maxDistance }, { static_cast<float>(s.steps), s.thickness, 0.0f, 0.99999f }, {} });
			ID3D11Buffer* cb = cbuffer.Get();
			c->PSSetConstantBuffers(0, 1, &cb);
			ID3D11SamplerState* samplers[2] = { PostProcess::LinearClamp(), PostProcess::PointClamp() };
			c->PSSetSamplers(0, 2, samplers);
			ID3D11ShaderResourceView* srvs[5] = { a_main.srv, a_normalRoughness, nullptr, a_reflectance, a_masks2 };
			c->PSSetShaderResources(0, 5, srvs);
			PostProcess::DrawFullscreen(psTrace.Get(), tracedRtv.Get(), desc.Width, desc.Height);
			ID3D11ShaderResourceView* nullSrv[5]{};
			c->PSSetShaderResources(0, 5, nullSrv);
		} catch (const std::exception& e) {
			Fail(std::string("reflection trace failed: ") + e.what());
			return nullptr;
		}
		ownedReflectance = a_reflectance;  // the classic pass later this frame skips these pixels
		ownedMasks2 = a_masks2;
		compositeFrame = frame;
		return tracedSrv.Get();
	}

	// RenderWorld -> BlendedDecals: opaque + decals are in kMAIN, nothing blended yet
	void AfterOpaque()
	{
		if (!enabled || failed || !SharedData::inMainWorld || lastFrame == frame)
			return;
		lastFrame = frame;
		try {
			Run();
		} catch (const std::exception& e) {
			Fail(std::string("reflection pass failed: ") + e.what());
		}
	}

private:
	void Run()
	{
		if (!ps) {
			ps = PostProcess::CompilePS("ERReflections.hlsl");  // EffectPath adds Data/Shaders/LiteShaders
			if (!ps)
				throw std::runtime_error("LiteShaders/ERReflections.hlsl failed to compile (see log)");
			cbuffer.Create(D3D::device);
		}
		const auto main = D3D::GetTarget(RE::RENDER_TARGETS::kMAIN);
		auto*      depth = D3D::DepthSRV();
		auto*      normals = NormalTarget();
		if (!main.texture || !main.rtv || !depth || !normals) {
			status = "idle: no kMAIN / depth / normal target";
			return;
		}
		D3D11_TEXTURE2D_DESC desc{};
		main.texture->GetDesc(&desc);
		EnsureCopy(desc);

		auto* c = D3D::context;
		D3D::StateBackup backup;
		c->OMSetRenderTargets(0, nullptr, nullptr);  // depth and the normal target are read below
		RE::BSGraphics::RendererShadowState::GetSingleton()->GetRuntimeData().stateUpdateFlags.set(RE::BSGraphics::ShaderFlags::DIRTY_RENDERTARGET);
		depth = D3D::DepthSRV();  // with the DSV unbound the Reverse-Z forward mirror can refresh
		SharedData::BindForPost(depth);  // b4-b6, b12 main-camera snapshot, t17

		const auto& s = settings;
		auto*       renderer = RE::BSGraphics::Renderer::GetSingleton();
		auto*       cube = reinterpret_cast<ID3D11ShaderResourceView*>(renderer->GetRendererData().cubemapRenderTargets[RE::RENDER_TARGETS_CUBEMAP::kREFLECTIONS].SRV);
		const bool  probe = probeValid && cube;
		const bool skipOwned = compositeFrame == frame;  // Trace ran this frame: the composite reflected those pixels
		// deferred: the composite ran before this pass, the G-buffer roughness is this frame's (fades rough surfaces, 0.32.1)
		auto* roughness = Deferred::Enabled() ? D3D::GetTarget(RE::RENDER_TARGETS::kRAWINDIRECT_DOWNSCALED).srv : nullptr;
		cbuffer.Update(c, { { s.strength, s.maskStrength, s.allSurfaces, s.maxDistance }, { static_cast<float>(s.steps), s.thickness, probe ? 1.0f : 0.0f, 0.99999f },
							  { skipOwned ? 1.0f : 0.0f, roughness ? 1.0f : 0.0f, 0.0f, 0.0f } });

		c->CopySubresourceRegion(sceneCopy.Get(), 0, 0, 0, 0, main.texture, 0, nullptr);
		ID3D11Buffer* cb = cbuffer.Get();
		c->PSSetConstantBuffers(0, 1, &cb);
		ID3D11SamplerState* samplers[2] = { PostProcess::LinearClamp(), PostProcess::PointClamp() };
		c->PSSetSamplers(0, 2, samplers);
		ID3D11ShaderResourceView* srvs[6] = { sceneCopySrv.Get(), normals, probe ? cube : nullptr, skipOwned ? ownedReflectance : nullptr,
			skipOwned ? ownedMasks2 : nullptr, roughness };
		c->PSSetShaderResources(0, 6, srvs);
		PostProcess::DrawFullscreen(ps.Get(), main.rtv, desc.Width, desc.Height);
		ID3D11ShaderResourceView* nullSrv[6]{};
		c->PSSetShaderResources(0, 6, nullSrv);
		status = "running";
	}

	// the normal / glossy-mask target the opaque pass wrote: whichever of the pair is bound as RT2 right now
	ID3D11ShaderResourceView* NormalTarget()
	{
		ID3D11RenderTargetView* bound[3]{};
		D3D::context->OMGetRenderTargets(3, bound, nullptr);
		const auto a = D3D::GetTarget(RE::RENDER_TARGETS::kNORMAL_TAAMASK_SSRMASK);
		const auto b = D3D::GetTarget(RE::RENDER_TARGETS::kNORMAL_TAAMASK_SSRMASK_SWAP);
		ID3D11ShaderResourceView* srv = bound[2] && bound[2] == b.rtv ? b.srv : a.srv;
		// deferred (Deferred.cpp End): the composite wrote the slot-2 target and left nothing bound; the engine's
		// shadow state names it (forward keeps the bound-RT test above unchanged)
		if (!bound[2] && Deferred::Enabled())
			srv = RE::BSGraphics::RendererShadowState::GetSingleton()->GetRuntimeData().renderTargets[2] == RE::RENDER_TARGETS::kNORMAL_TAAMASK_SSRMASK_SWAP ? b.srv : a.srv;
		for (auto* v : bound)
			if (v)
				v->Release();
		return srv;
	}

	void EnsureCopy(const D3D11_TEXTURE2D_DESC& a_main)
	{
		if (sceneCopy && copyDesc.Width == a_main.Width && copyDesc.Height == a_main.Height && copyDesc.Format == a_main.Format)
			return;
		sceneCopy.Reset();
		sceneCopySrv.Reset();
		D3D11_TEXTURE2D_DESC desc{ a_main.Width, a_main.Height, 1, 1, a_main.Format, { 1, 0 }, D3D11_USAGE_DEFAULT, D3D11_BIND_SHADER_RESOURCE, 0, 0 };
		if (FAILED(D3D::device->CreateTexture2D(&desc, nullptr, &sceneCopy)) || FAILED(D3D::device->CreateShaderResourceView(sceneCopy.Get(), nullptr, &sceneCopySrv)))
			throw std::runtime_error("scene copy creation failed");
		copyDesc = desc;
	}

	void EnsureTraced(const D3D11_TEXTURE2D_DESC& a_main)
	{
		if (traced && tracedWidth == a_main.Width && tracedHeight == a_main.Height)
			return;
		traced.Reset();
		tracedRtv.Reset();
		tracedSrv.Reset();
		D3D11_TEXTURE2D_DESC desc{ a_main.Width, a_main.Height, 1, 1, DXGI_FORMAT_R16G16B16A16_FLOAT, { 1, 0 }, D3D11_USAGE_DEFAULT,
			D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET, 0, 0 };
		if (FAILED(D3D::device->CreateTexture2D(&desc, nullptr, &traced)) || FAILED(D3D::device->CreateRenderTargetView(traced.Get(), nullptr, &tracedRtv)) ||
			FAILED(D3D::device->CreateShaderResourceView(traced.Get(), nullptr, &tracedSrv)))
			throw std::runtime_error("trace target creation failed");
		tracedWidth = a_main.Width;
		tracedHeight = a_main.Height;
	}

	ComPtr<ID3D11PixelShader>                  ps;
	ComPtr<ID3D11PixelShader>                  psTrace;
	ComPtr<ID3D11Texture2D>                    traced;  // material-aware trace: rgb hit colour, a availability
	ComPtr<ID3D11RenderTargetView>             tracedRtv;
	ComPtr<ID3D11ShaderResourceView>           tracedSrv;
	UINT                                       tracedWidth = 0, tracedHeight = 0;
	ID3D11ShaderResourceView*                  ownedReflectance = nullptr;  // Deferred's G-buffer views, valid for compositeFrame only
	ID3D11ShaderResourceView*                  ownedMasks2 = nullptr;
	std::uint32_t                              compositeFrame = 0;
	PostProcess::ConstantBuffer<ReflectionsCB> cbuffer;
	ComPtr<ID3D11Texture2D>                    sceneCopy;
	ComPtr<ID3D11ShaderResourceView>           sceneCopySrv;
	D3D11_TEXTURE2D_DESC                       copyDesc{};
	std::uint32_t                              frame = 1, lastFrame = 0, lastProbeFrame = 0;
	bool                                       probeValid = false;
	const char*                                status = "idle";
};

static Feature::Registrar<ERReflections> reg;

void ERReflections_AfterOpaque() { Feature::Registrar<ERReflections>::instance.AfterOpaque(); }
bool ERReflections_CompositeWanted() { return Feature::Registrar<ERReflections>::instance.CompositeWanted(); }
ID3D11ShaderResourceView* ERReflections_Trace(const D3D::Target& a_main, ID3D11ShaderResourceView* a_depth, ID3D11ShaderResourceView* a_normalRoughness,
	ID3D11ShaderResourceView* a_reflectance, ID3D11ShaderResourceView* a_masks2)
{
	return Feature::Registrar<ERReflections>::instance.Trace(a_main, a_depth, a_normalRoughness, a_reflectance, a_masks2);
}
