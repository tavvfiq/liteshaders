// Skylighting: forward-only port of Community Shaders Features/Skylighting (bottled-shaders
// src/Features/Skylighting.cpp, features/Skylighting/Shaders). A 256x256x128 probe volume around the camera
// stores sky visibility as L1 spherical harmonics; the replica shaders (SKYLIGHTING define) darken ambient and
// sky reflections by it. Each frame (rate limited) the engine's precipitation occlusion-map renderer is reused to
// draw a depth "height map" of static occluders from a random direction near the zenith (every 7th capture
// looks straight down instead); UpdateProbesCS accumulates that into the probes before the opaque pass.
//
// Engine hooks (sites from CS Skylighting::PostPostLoad, verified before writing):
//   BSLightingShaderProperty vfunc 0x2D  occluder pass filter while the skylighting map renders, else vanilla
//   Main::Render -> Precipitation::RenderOcclusion  vanilla rain/snow mask, then the skylighting map
//   Precipitation::UpdateProjection -> NiCamera::SetViewFrustum  quarter frustum per capture (4-frame cycle)
//   BSShaderAccumulator vfunc 0x28 StartGroupingAlphas  pool-full guard (+ pool grown to 1024 when enabled at load)
// Dropped vs CS: shadow-cascade visibility (CopyShadowLightData / t53; LS_SKYLIGHTING_NO_SHADOW_VIS keeps the
// vanilla foliage soft shadow), deferred composite, every other CS feature that samples the probes.
#include "Config.h"
#include "D3D.h"
#include "Feature.h"
#include "Hook.h"
#include "PostProcess.h"
#include "ShaderCompiler.h"
#include "SharedData.h"

#include <imgui.h>

#include <numbers>
#include <set>

namespace
{
	// ---- b6 SkylightingSettings (Common/SharedData.hlsli; CS Skylighting::SkylightingCB) ----
	struct SkylightingCB
	{
		REX::W32::XMFLOAT4X4 OcclusionViewProj;
		REX::W32::XMFLOAT4X4 ZenithViewProj;
		float                OcclusionSHBasis4Pi[4];  // SH basis of the occlusion direction x 4 pi
		float                PosOffset[3];            // cell origin in camera model space
		std::uint32_t        pad0;
		std::uint32_t        ArrayOrigin[3];
		std::uint32_t        pad1;
		std::int32_t         ValidMargin[4];
		float                ZenithOffset[3];  // eye movement since the zenith capture
		std::uint32_t        ZenithValid;
		float                MinDiffuseVisibility;
		float                MinSpecularVisibility;
		std::uint32_t        AccumulateOcclusion;  // 0 on zenith frames
		std::uint32_t        pad2;
	};
	static_assert(sizeof(SkylightingCB) == 224, "must match SharedData::SkylightingSettings (tools/compile_test.py)");

	// ---- constants (CS Skylighting.h; must match Skylighting/Skylighting.hlsli) ----
	constexpr std::uint32_t kDims[3] = { 256, 256, 128 };
	constexpr float         kOcclusionDistance = 10000.0f;
	constexpr float         kBelowGridMargin = 512.0f;  // slack below the grid for eye movement between update and render
	constexpr std::uint32_t kZenithInterval = 7;        // coprime with the 4 frustum quadrants
	constexpr float         kZenithExtent = 4096.0f;
	constexpr std::uint32_t kCoverageUnknown = 2;
	constexpr std::uint32_t kConvergenceFrames = 64;
	constexpr float         kEngineMinOccluderRadius = 32.0f;
	constexpr std::uint32_t kUtilityGeneralStart = 0x2B;  // BSUtilityShader technique id base (CS ShaderTechnique)

	// ---- GPU resource with the views a pass needs ----
	struct Tex
	{
		ComPtr<ID3D11Resource>            res;
		ComPtr<ID3D11ShaderResourceView>  srv;
		ComPtr<ID3D11UnorderedAccessView> uav;
		ComPtr<ID3D11DepthStencilView>    dsv;
	};

	RE::NiPoint3 EyePosition()
	{
		return RE::BSGraphics::RendererShadowState::GetSingleton()->GetRuntimeData().posAdjust.getEye();
	}

	bool MenuOpen(std::string_view a_menu)
	{
		auto* ui = RE::UI::GetSingleton();
		return ui && ui->IsMenuOpen(a_menu);
	}

	// CS Skylighting::Prepass: the probes only exist under a full sky
	bool Exterior()
	{
		auto* sky = RE::Sky::GetSingleton();
		return sky && sky->mode.get() == RE::Sky::Mode::kFull;
	}

	// hook thunks (bodies after the feature class)
	struct OccluderPasses  // BSLightingShaderProperty::GetPrecipitationOcclusionMapRenderPassesImpl
	{
		static RE::BSShaderProperty::RenderPassArray* thunk(RE::BSLightingShaderProperty* a_property, RE::BSGeometry* a_geometry, std::uint32_t a_renderMode, RE::BSShaderAccumulator* a_accumulator);
		static inline REL::Relocation<decltype(thunk)> func;
	};

	struct RenderOcclusionCall  // Main::Render -> Precipitation::RenderOcclusion
	{
		static void thunk();
		static inline REL::Relocation<decltype(thunk)> func;
	};

	struct SetViewFrustumCall  // Precipitation::UpdateProjection -> NiCamera::SetViewFrustum
	{
		static void thunk(RE::NiCamera* a_camera, RE::NiFrustum* a_frustum);
		static inline REL::Relocation<decltype(thunk)> func;
	};

	struct StartGroupingAlphas  // BSShaderAccumulator vfunc 0x28
	{
		static constexpr std::uint32_t kVanillaPool = 512;
		static constexpr std::uint32_t kPool = kVanillaPool * 2;
		static inline std::uint32_t    capacity = kVanillaPool;

		static void GrowPool();
		static RE::BSBatchRenderer::GeometryGroup* thunk(RE::BSShaderAccumulator* a_accumulator, RE::NiBound* a_bound);
		static inline REL::Relocation<decltype(thunk)> func;
	};
}

class Skylighting final : public Feature
{
public:
	Skylighting() { enabled = false; }  // opt-in: new engine hooks, untested in game

	std::string_view Id() const override { return "Skylighting"; }
	std::string_view DisplayName() const override { return "Skylighting"; }

	// ---- settings (CS Skylighting::Settings, same defaults and ranges) ----
	struct Settings
	{
		float maxZenith = std::numbers::pi_v<float> / 2.0f;  // radians
		float minDiffuseVisibility = 0.1f;
		float minSpecularVisibility = 0.1f;
		float occlusionUpdateInterval = 33.0f;  // ms between height-map renders
		float occlusionDistanceCulling = 0.0f;
		float occlusionMinRadius = kEngineMinOccluderRadius;
	} settings;

	void LoadSettings(const nlohmann::json& a_j) override
	{
		auto& s = settings;
		s.maxZenith = a_j.value("maxZenith", s.maxZenith);
		s.minDiffuseVisibility = a_j.value("minDiffuseVisibility", s.minDiffuseVisibility);
		s.minSpecularVisibility = a_j.value("minSpecularVisibility", s.minSpecularVisibility);
		s.occlusionUpdateInterval = a_j.value("occlusionUpdateInterval", s.occlusionUpdateInterval);
		s.occlusionDistanceCulling = a_j.value("occlusionDistanceCulling", s.occlusionDistanceCulling);
		s.occlusionMinRadius = a_j.value("occlusionMinRadius", s.occlusionMinRadius);
	}

	void SaveSettings(nlohmann::json& a_j) const override
	{
		const auto& s = settings;
		a_j["maxZenith"] = s.maxZenith;
		a_j["minDiffuseVisibility"] = s.minDiffuseVisibility;
		a_j["minSpecularVisibility"] = s.minSpecularVisibility;
		a_j["occlusionUpdateInterval"] = s.occlusionUpdateInterval;
		a_j["occlusionDistanceCulling"] = s.occlusionDistanceCulling;
		a_j["occlusionMinRadius"] = s.occlusionMinRadius;
	}

	// CS LoadSettings ClampFinite: non-finite -> default, else clamp
	void Sanitize() override
	{
		const Settings d{};
		const auto clamp = [](float& a_v, float a_default, float a_lo, float a_hi) {
			a_v = std::isfinite(a_v) ? std::clamp(a_v, a_lo, a_hi) : a_default;
		};
		auto& s = settings;
		clamp(s.maxZenith, d.maxZenith, 0.0f, std::numbers::pi_v<float> / 2.0f);
		clamp(s.minDiffuseVisibility, d.minDiffuseVisibility, 0.0f, 1.0f);
		clamp(s.minSpecularVisibility, d.minSpecularVisibility, 0.0f, 1.0f);
		clamp(s.occlusionUpdateInterval, d.occlusionUpdateInterval, 0.0f, 100.0f);
		clamp(s.occlusionDistanceCulling, d.occlusionDistanceCulling, 0.0f, 1.0f);
		clamp(s.occlusionMinRadius, d.occlusionMinRadius, kEngineMinOccluderRadius, 512.0f);
	}

	void DrawSettings() override
	{
		auto& s = settings;
		if (ImGui::Button("Reset to defaults"))
			s = Settings{};
		ImGui::TextWrapped("Exterior sky occlusion for ambient light and sky reflections (Community Shaders port, forward only).");
		ImGui::SliderFloat("Diffuse min visibility", &s.minDiffuseVisibility, 0.01f, 1.0f, "%.2f");
		ImGui::SliderFloat("Specular min visibility", &s.minSpecularVisibility, 0.01f, 1.0f, "%.2f");
		ImGui::Separator();
		if (ImGui::Button("Rebuild skylighting"))
			queuedReset = true;
		ImGui::TextDisabled("Below: apply after a rebuild, a loading screen or moving away.");
		ImGui::SliderAngle("Max zenith angle", &s.maxZenith, 0.0f, 90.0f, "%.0f deg", ImGuiSliderFlags_AlwaysClamp);
		ImGui::SliderFloat("Occlusion update interval", &s.occlusionUpdateInterval, 0.0f, 100.0f, "%.0f ms", ImGuiSliderFlags_AlwaysClamp);
		ImGui::SliderFloat("Occlusion distance culling", &s.occlusionDistanceCulling, 0.0f, 1.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
		ImGui::SliderFloat("Occlusion min radius", &s.occlusionMinRadius, kEngineMinOccluderRadius, 512.0f, "%.0f", ImGuiSliderFlags_AlwaysClamp);
		Sanitize();
	}

	// SKYLIGHTING to every replaced class (CS HasShaderDefine = true); Utility gets no feature defines
	void ShaderDefines(std::vector<std::pair<std::string, std::string>>& a_out) const override
	{
		a_out.emplace_back("SKYLIGHTING", "1");
		a_out.emplace_back("LS_SKYLIGHTING_NO_SHADOW_VIS", "1");  // tools/patches/21-skylighting-forward.patch
	}

	// ---- GPU lifetime: the compute shader now; textures on first use (the precipitation map they clone is
	// created after InitD3D) ----
	void SetupResources() override
	{
		PollShaders();  // review LIGHT-1: queued on the pool; a failure throws from Prepass (-> Fail)
	}

	// ---- hooks: every call site verified (E8) before anything is written ----
	void InstallHooks() override
	{
		const auto renderOcclusion = REL::RelocationID(35560, 36559).address() + hook::Select<std::uintptr_t>(0x3A1, 0x3A1, 0x3BF);
		const auto setFrustum = REL::RelocationID(25643, 26185).address() + REL::Relocate(0x5D9, 0x59D);
		if (!hook::IsCall(renderOcclusion) || !hook::IsCall(setFrustum))
			throw std::runtime_error("engine call sites did not verify on this runtime (see log)");
		hook::CallSite<RenderOcclusionCall>("[Skylighting] Main::Render -> Precipitation::RenderOcclusion", renderOcclusion);
		hook::CallSite<SetViewFrustumCall>("[Skylighting] Precipitation::UpdateProjection -> SetViewFrustum", setFrustum);

		REL::Relocation<std::uintptr_t> propertyVtbl{ RE::VTABLE_BSLightingShaderProperty[0] };
		OccluderPasses::func = propertyVtbl.write_vfunc(0x2D, OccluderPasses::thunk);
		// the occlusion render adds alpha groups to a fixed engine pool; grow it only when the feature can run
		if (enabled)
			StartGroupingAlphas::GrowPool();
		REL::Relocation<std::uintptr_t> accumulatorVtbl{ RE::VTABLE_BSShaderAccumulator[0] };
		StartGroupingAlphas::func = accumulatorVtbl.write_vfunc(0x28, StartGroupingAlphas::thunk);
		logger::info("[{}] vfuncs BSLightingShaderProperty 0x2D, BSShaderAccumulator 0x28 hooked", Id());
	}

	// ---- per frame: reset after a load screen (CS MenuOpenCloseEventHandler) or while disabled ----
	void FrameBoundary() override
	{
		// review LIGHT-1: compile from the main menu on; a failed first compile fails the feature here (main menu), before
		// its define is in the world's shaders (it failed in SetupResources before)
		if (enabled && PollShaders() == PostProcess::AsyncComputeSet::State::kFailed && shaders.empty())
			return Fail("Skylighting/UpdateProbesCS.hlsl failed to compile, see the log");
		const bool loading = MenuOpen(RE::LoadingMenu::MENU_NAME);
		if ((wasLoading && !loading) || !enabled)
			queuedReset = true;
		wasLoading = loading;
	}

	// ---- before the opaque pass: b6 data (exactly once per world pass), probe update, PS bindings ----
	bool UsesPrepass() const override { return true; }

	void Prepass() override
	{
		if (!EnsureResources())
			return;
		SkylightingCB cb{};  // CS GetCommonBufferData: zero while the map is open
		if (!MenuOpen(RE::MapMenu::MENU_NAME))
			cb = BuildBufferData();
		SharedData::SetFeatureData(SharedData::kSkylightingOffset, &cb, sizeof(cb));
		SharedData::BindForCompute();
		if (MenuOpen(RE::MapMenu::MENU_NAME) || !Exterior())
			return;

		switch (PollShaders()) {  // hot reload keeps the previous shader while compiling or if the edit does not compile
		case PostProcess::AsyncComputeSet::State::kFailed:
			if (shaders.empty())
				throw std::runtime_error("Skylighting/UpdateProbesCS.hlsl failed to compile, see the log");
			break;
		case PostProcess::AsyncComputeSet::State::kCompiling:
			if (shaders.empty())
				return;  // first compile still running: no probe update yet
			break;
		default:
			break;
		}

		auto* c = D3D::context;
		ID3D11ShaderResourceView*  srvs[5] = { occlusion.srv.Get(), nullptr, nullptr, nullptr, zenith.srv.Get() };
		ID3D11UnorderedAccessView* uavs[5] = { probes.uav.Get(), accumFrames.uav.Get(), nullptr, nullptr, coverage.uav.Get() };
		ID3D11SamplerState*        sampler = comparisonSampler.Get();
		c->CSSetSamplers(0, 1, &sampler);
		c->CSSetShaderResources(0, 5, srvs);
		ID3D11ShaderResourceView* nullPs[4]{};  // PS t50-t53 read these textures; free them before the UAV write
		c->PSSetShaderResources(50, 4, nullPs);
		c->CSSetUnorderedAccessViews(0, 5, uavs, nullptr);
		c->CSSetShader(shaders[0].Get(), nullptr, 0);
		c->Dispatch((kDims[0] + 7) / 8, (kDims[1] + 7) / 8, kDims[2]);
		occlusionFresh = false;

		std::fill(std::begin(srvs), std::end(srvs), nullptr);
		std::fill(std::begin(uavs), std::end(uavs), nullptr);
		sampler = nullptr;
		c->CSSetSamplers(0, 1, &sampler);
		c->CSSetShaderResources(0, 5, srvs);
		c->CSSetUnorderedAccessViews(0, 5, uavs, nullptr);
		c->CSSetShader(nullptr, nullptr, 0);

		// Skylighting.hlsli PS slots t50 probes, t51 coverage, t52 zenith depth
		ID3D11ShaderResourceView* ps[3] = { probes.srv.Get(), coverage.srv.Get(), zenith.srv.Get() };
		c->PSSetShaderResources(50, 3, ps);
	}

	// Deferred.cpp composite (Bottled DeferredPasses: SKYLIGHTING define while the feature is loaded; t8 probes, t18
	// coverage, t19 zenith): the same textures the forward PS reads at t50-t52 (null until made)
	bool CompositeActive() const { return enabled && !failed; }
	std::array<ID3D11ShaderResourceView*, 3> CompositeSRVs() const { return { probes.srv.Get(), coverage.srv.Get(), zenith.srv.Get() }; }

	// ---- Main::Render -> Precipitation::RenderOcclusion (CS Skylighting::RenderOcclusion) ----
	void RenderOcclusion()
	{
		RenderOcclusionCall::func();  // vanilla rain/snow occlusion mask, unchanged
		if (!enabled || failed || !Config::Get().replaceShaders || !Exterior())
			return;
		auto* sky = RE::Sky::GetSingleton();
		auto* precip = sky ? sky->precip : nullptr;
		if (!precip || !precip->occlusionData.camera || !EnsureResources() || !ShouldRenderOcclusion())
			return;

		if (queuedReset)
			ResetProbes();
		++frameCount;
		zenithFrame = frameCount % kZenithInterval == 0;
		if (zenithFrame && convergedFrames > 0)
			--convergedFrames;

		// render into our depth target through the engine's precipitation-map entry, restored below
		auto& precipDS = RE::BSGraphics::Renderer::GetSingleton()->GetDepthStencilData().depthStencils[RE::RENDER_TARGETS_DEPTHSTENCIL::kPRECIPITATION_OCCLUSION_MAP];
		const auto savedDS = precipDS;
		const Tex& target = zenithFrame ? zenith : occlusion;
		if (zenithFrame) {
			ID3D11ShaderResourceView* none = nullptr;  // bound at PS t52 since the last Prepass
			D3D::context->PSSetShaderResources(52, 1, &none);
		}
		precipDS.depthSRV = reinterpret_cast<REX::W32::ID3D11ShaderResourceView*>(target.srv.Get());
		precipDS.texture = reinterpret_cast<REX::W32::ID3D11Texture2D*>(target.res.Get());
		precipDS.views[0] = reinterpret_cast<REX::W32::ID3D11DepthStencilView*>(target.dsv.Get());

		static REL::Relocation<RE::NiPoint3*> precipDirection{ REL::RelocationID(515509, 401648) };
		float&       cubeSize = RE::Precipitation::GetCubeSize();
		const float  savedCubeSize = cubeSize;
		const auto   savedDirection = *precipDirection;
		const float  savedLastCubeSize = precip->lastCubeSize;

		inOcclusion = true;
		occlusionEye = EyePosition();
		cubeSize = zenithFrame ? kZenithExtent : kOcclusionDistance;
		precip->lastCubeSize = cubeSize;

		RE::NiPoint3 direction{ 0.0f, 0.0f, -1.0f };
		if (!zenithFrame) {
			// R2 low-discrepancy sequence mapped onto the disc of directions within maxZenith
			float px = static_cast<float>(randSeed) / RAND_MAX + static_cast<float>(randFrame) * 0.245122333753f;
			float py = static_cast<float>(randSeed) / RAND_MAX + static_cast<float>(randFrame) * 0.430159709002f;
			px -= std::floor(px);
			py -= std::floor(py);
			if (++randFrame == 1000) {
				randFrame = 0;
				randSeed = std::rand();
			}
			const float r = std::sqrt(px) * std::sin(settings.maxZenith);
			const float a = py * 2.0f * std::numbers::pi_v<float>;
			const float vx = r * std::cos(a), vy = r * std::sin(a);
			direction = { -vx, -vy, -std::sqrt(std::max(0.0f, 1.0f - (vx * vx + vy * vy))) };
			direction.Unitize();
		}
		*precipDirection = direction;

		precip->UpdateProjection(precip->occlusionData.camera);
		precip->SetupMask();
		// RenderMask only writes the projection into the emitter (CS passes an uninitialised one)
		alignas(16) static std::array<std::byte, sizeof(RE::BSParticleShaderRainEmitter)> emitterStorage;
		emitterStorage.fill(std::byte{ 0 });
		auto* emitter = reinterpret_cast<RE::BSParticleShaderRainEmitter*>(emitterStorage.data());
		precip->RenderMask(emitter);
		inOcclusion = false;

		if (zenithFrame) {
			zenithTransform = emitter->occlusionProjection;
			zenithEyePending = true;
		} else {
			// SH L1 basis of the sky direction (-direction) x 4 pi, evaluated once per capture (CS SphericalHarmonics::Evaluate)
			constexpr float c0 = 0.28209479177387814f, c1 = 0.48860251190291992f, fourPi = 4.0f * std::numbers::pi_v<float>;
			const RE::NiPoint3 d = -direction;
			occlusionBasis = { c0 * fourPi, -c1 * d.y * fourPi, c1 * d.z * fourPi, -c1 * d.x * fourPi };
			occlusionTransform = emitter->occlusionProjection;
			occlusionFresh = true;
		}

		cubeSize = savedCubeSize;
		precip->lastCubeSize = savedLastCubeSize;
		*precipDirection = savedDirection;
		precipDS = savedDS;
		precip->UpdateProjection(precip->occlusionData.camera);
	}

	// ---- render-thread state shared with the hook thunks ----
	bool         inOcclusion = false;
	bool         zenithFrame = false;
	std::uint32_t frameCount = 0;
	RE::NiPoint3 occlusionEye{};
	float        probeGridBottomZ = -FLT_MAX;  // world height of the grid's bottom layer

private:
	// UpdateProbesCS on the pool (review LIGHT-1); the variant: the shader-file generation
	PostProcess::AsyncComputeSet::State PollShaders()
	{
		return compileSet.Poll(ShaderCompiler::Generation(), [] {
			return std::vector<ShaderCompiler::Request>{ { "Data\\Shaders\\Skylighting\\UpdateProbesCS.hlsl", "main", "cs_5_0", { { "LS_SKYLIGHTING_NO_SHADOW_VIS", "1" } } } };
		}, shaders);
	}

	// occlusion/zenith depth (clones of the precipitation map), probe volumes, comparison sampler
	bool EnsureResources()
	{
		if (probes.res)
			return true;
		auto& precip = RE::BSGraphics::Renderer::GetSingleton()->GetDepthStencilData().depthStencils[RE::RENDER_TARGETS_DEPTHSTENCIL::kPRECIPITATION_OCCLUSION_MAP];
		if (!precip.texture || !precip.depthSRV || !precip.views[0])
			return false;  // engine target not created yet
		auto* device = D3D::device;
		const auto fail = [&](const char* a_what) {
			Fail(std::string(a_what) + " failed");
			occlusion = zenith = probes = accumFrames = coverage = {};
			return false;
		};

		D3D11_TEXTURE2D_DESC          depthDesc{};
		D3D11_SHADER_RESOURCE_VIEW_DESC depthSrvDesc{};
		D3D11_DEPTH_STENCIL_VIEW_DESC depthDsvDesc{};
		d3d_cast<ID3D11Texture2D>(precip.texture)->GetDesc(&depthDesc);
		d3d_cast<ID3D11ShaderResourceView>(precip.depthSRV)->GetDesc(&depthSrvDesc);
		d3d_cast<ID3D11DepthStencilView>(precip.views[0])->GetDesc(&depthDsvDesc);
		for (Tex* t : { &occlusion, &zenith }) {
			ComPtr<ID3D11Texture2D> tex;
			if (FAILED(device->CreateTexture2D(&depthDesc, nullptr, &tex)) || FAILED(device->CreateShaderResourceView(tex.Get(), &depthSrvDesc, &t->srv)) ||
				FAILED(device->CreateDepthStencilView(tex.Get(), &depthDsvDesc, &t->dsv)))
				return fail("occlusion depth target");
			t->res = tex;
		}

		const auto make3D = [&](Tex& a_tex, DXGI_FORMAT a_format) {
			const D3D11_TEXTURE3D_DESC desc{ kDims[0], kDims[1], kDims[2], 1, a_format, D3D11_USAGE_DEFAULT,
				D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS, 0, 0 };
			ComPtr<ID3D11Texture3D> tex;
			D3D11_SHADER_RESOURCE_VIEW_DESC srv{};
			srv.Format = a_format;
			srv.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE3D;
			srv.Texture3D.MipLevels = 1;
			D3D11_UNORDERED_ACCESS_VIEW_DESC uav{};
			uav.Format = a_format;
			uav.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE3D;
			uav.Texture3D.WSize = kDims[2];
			if (FAILED(device->CreateTexture3D(&desc, nullptr, &tex)) || FAILED(device->CreateShaderResourceView(tex.Get(), &srv, &a_tex.srv)) ||
				FAILED(device->CreateUnorderedAccessView(tex.Get(), &uav, &a_tex.uav)))
				return false;
			a_tex.res = tex;
			return true;
		};
		// shadow bitmask / visibility volumes are not created: no shadow input, LS_SKYLIGHTING_NO_SHADOW_VIS
		if (!make3D(accumFrames, DXGI_FORMAT_R8_UINT) || !make3D(coverage, DXGI_FORMAT_R8_UINT) || !make3D(probes, DXGI_FORMAT_R16G16B16A16_FLOAT))
			return fail("probe volume");

		D3D11_SAMPLER_DESC sd{};
		sd.Filter = D3D11_FILTER_COMPARISON_MIN_MAG_MIP_LINEAR;
		sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
		sd.ComparisonFunc = D3D11_COMPARISON_LESS_EQUAL;
		sd.MaxLOD = D3D11_FLOAT32_MAX;
		if (FAILED(device->CreateSamplerState(&sd, &comparisonSampler)))
			return fail("comparison sampler");

		ResetProbes();
		logger::info("[{}] resources created ({}x{}x{} probes, occlusion map {}x{})", Id(), kDims[0], kDims[1], kDims[2], depthDesc.Width, depthDesc.Height);
		return true;
	}

	// CS ResetSkylighting: unit-SH probes, no history, coverage unknown
	void ResetProbes()
	{
		auto* c = D3D::context;
		const float unitSH[4] = { std::sqrt(4.0f * std::numbers::pi_v<float>), 0.0f, 0.0f, 0.0f };
		c->ClearUnorderedAccessViewFloat(probes.uav.Get(), unitSH);
		const UINT zero[4] = {};
		c->ClearUnorderedAccessViewUint(accumFrames.uav.Get(), zero);
		const UINT unknown[4] = { kCoverageUnknown, kCoverageUnknown, kCoverageUnknown, kCoverageUnknown };
		c->ClearUnorderedAccessViewUint(coverage.uav.Get(), unknown);
		zenithValid = false;
		zenithEyePending = false;
		probeGridBottomZ = -FLT_MAX;  // stale until the next buffer update, so nothing is culled meanwhile
		queuedReset = false;
	}

	// CS ShouldRenderOcclusion: rate limit, and stop once the camera stayed in one probe cell long enough
	bool ShouldRenderOcclusion()
	{
		const auto now = std::chrono::steady_clock::now();
		if (queuedReset) {
			haveLastCell = false;
			convergedFrames = 0;
			lastRender = now;
			return true;
		}
		if (settings.occlusionUpdateInterval > 0.0f && std::chrono::duration<float, std::milli>(now - lastRender).count() < settings.occlusionUpdateInterval)
			return false;
		const auto cell = CellID(EyePosition());
		if (haveLastCell && cell == lastCell) {
			if (convergedFrames >= kConvergenceFrames)
				return false;
			++convergedFrames;
		} else {
			lastCell = cell;
			haveLastCell = true;
			convergedFrames = 0;
		}
		lastRender = now;
		return true;
	}

	static RE::NiPoint3 CellSize()
	{
		return { kOcclusionDistance / kDims[0], kOcclusionDistance / kDims[1], kOcclusionDistance * 0.5f / kDims[2] };
	}

	static RE::NiPoint3 CellID(const RE::NiPoint3& a_eye)
	{
		const auto size = CellSize();
		return { std::round(a_eye.x / size.x), std::round(a_eye.y / size.y), std::round(a_eye.z / size.z) };
	}

	// CS GetCommonBufferData(true): side effects (prevCell, zenith eye), so exactly once per world pass
	SkylightingCB BuildBufferData()
	{
		const auto eye = EyePosition();
		if (zenithEyePending) {
			zenithEye = eye;
			zenithValid = true;
			zenithEyePending = false;
		}
		const auto size = CellSize();
		const auto cell = CellID(eye);
		const RE::NiPoint3 origin{ cell.x * size.x, cell.y * size.y, cell.z * size.z };
		probeGridBottomZ = origin.z - size.z * kDims[2] * 0.5f;
		const RE::NiPoint3 margin = prevCell - cell;
		prevCell = cell;

		SkylightingCB cb{};
		cb.OcclusionViewProj = occlusionTransform;
		cb.ZenithViewProj = zenithTransform;
		if (occlusionFresh)
			std::copy(occlusionBasis.begin(), occlusionBasis.end(), cb.OcclusionSHBasis4Pi);
		cb.PosOffset[0] = origin.x - eye.x;
		cb.PosOffset[1] = origin.y - eye.y;
		cb.PosOffset[2] = origin.z - eye.z;
		// unsigned wrap like CS ((int)cell - dim/2) % dim
		const float cellIds[3] = { cell.x, cell.y, cell.z };
		for (int i = 0; i < 3; ++i)
			cb.ArrayOrigin[i] = (static_cast<std::uint32_t>(static_cast<std::int32_t>(cellIds[i])) - kDims[i] / 2) % kDims[i];
		cb.ValidMargin[0] = static_cast<std::int32_t>(margin.x);
		cb.ValidMargin[1] = static_cast<std::int32_t>(margin.y);
		cb.ValidMargin[2] = static_cast<std::int32_t>(margin.z);
		cb.ZenithOffset[0] = eye.x - zenithEye.x;
		cb.ZenithOffset[1] = eye.y - zenithEye.y;
		cb.ZenithOffset[2] = eye.z - zenithEye.z;
		cb.ZenithValid = zenithValid;
		cb.MinDiffuseVisibility = settings.minDiffuseVisibility;
		cb.MinSpecularVisibility = settings.minSpecularVisibility;
		cb.AccumulateOcclusion = !zenithFrame;
		return cb;
	}

	// ---- GPU ----
	PostProcess::AsyncComputeSet             compileSet;  // review LIGHT-1: compiled on the pool
	std::vector<ComPtr<ID3D11ComputeShader>> shaders;     // [0] UpdateProbesCS
	ComPtr<ID3D11SamplerState>  comparisonSampler;
	Tex                         occlusion, zenith, probes, accumFrames, coverage;

	// ---- capture state ----
	bool                                  queuedReset = true;
	bool                                  wasLoading = false;
	bool                                  occlusionFresh = false;
	REX::W32::XMFLOAT4X4                  occlusionTransform{};
	std::array<float, 4>                  occlusionBasis{};
	REX::W32::XMFLOAT4X4                  zenithTransform{};
	RE::NiPoint3                          zenithEye{};
	bool                                  zenithValid = false;
	bool                                  zenithEyePending = false;  // eye is current only at the next buffer update
	RE::NiPoint3                          prevCell{};
	RE::NiPoint3                          lastCell{};
	bool                                  haveLastCell = false;
	std::uint32_t                         convergedFrames = 0;
	std::chrono::steady_clock::time_point lastRender = std::chrono::steady_clock::now();
	int                                   randSeed = std::rand();
	std::uint32_t                         randFrame = 0;
};

namespace
{
	Skylighting& Self() { return Feature::Registrar<Skylighting>::instance; }

	// Occluder filter for the skylighting height map (CS thunk, inOcclusion branch); vanilla otherwise
	RE::BSShaderProperty::RenderPassArray* OccluderPasses::thunk(RE::BSLightingShaderProperty* a_property, RE::BSGeometry* a_geometry, std::uint32_t a_renderMode, RE::BSShaderAccumulator* a_accumulator)
	{
		auto& self = Self();
		if (!self.inOcclusion)
			return func(a_property, a_geometry, a_renderMode, a_accumulator);

		if (auto* batch = a_accumulator ? a_accumulator->GetRuntimeData().batchRenderer : nullptr; batch && batch->geometryGroups[14])
			batch->geometryGroups[14]->flags &= ~1;

		using enum RE::BSShaderProperty::EShaderPropertyFlag;
		auto* passes = &a_property->occlusionPasses;
		passes->Clear();
		const auto& flags = a_property->flags;
		if (flags.any(kSkinned) && flags.none(kTreeAnim))
			return passes;
		const bool validOccluder = flags.any(kZBufferWrite) && flags.none(kRefraction, kTempRefraction, kLODLandscape, kEyeReflect, kDecal, kDynamicDecal);
		float minRadius = self.settings.occlusionMinRadius;
		if (self.settings.occlusionDistanceCulling > 0.0f) {
			const float distance = a_geometry->worldBound.center.GetDistance(self.occlusionEye);
			minRadius += self.settings.occlusionDistanceCulling * 256.0f * std::min(distance / kOcclusionDistance, 1.0f);
		}
		if (!validOccluder || !(a_geometry->worldBound.radius > minRadius))
			return passes;
		// only occluders above a probe lie on its ray to the sky
		if (a_geometry->worldBound.center.z + a_geometry->worldBound.radius < self.probeGridBottomZ - kBelowGridMargin)
			return passes;

		// movable / animated references (BSX flags on the owning fade node) are not static occluders
		if (a_geometry->GetUserData()) {
			RE::BSFadeNode* fadeNode = nullptr;
			for (auto* parent = a_geometry->parent; parent && !fadeNode; parent = parent->parent)
				fadeNode = parent->AsFadeNode();
			static const RE::BSFixedString bsxKey{ "BSX" };
			if (auto* bsx = fadeNode ? static_cast<RE::BSXFlags*>(fadeNode->GetExtraData(bsxKey)) : nullptr) {
				using BSX = RE::BSXFlags::Flag;
				constexpr auto reject = static_cast<std::int32_t>(BSX::kRagdoll) | static_cast<std::int32_t>(BSX::kDynamic) |
				                        static_cast<std::int32_t>(BSX::kAddon) | static_cast<std::int32_t>(BSX::kNeedsTransformUpdate) |
				                        static_cast<std::int32_t>(BSX::kMagicShaderParticles) | static_cast<std::int32_t>(BSX::kLights) |
				                        static_cast<std::int32_t>(BSX::kBreakable) | static_cast<std::int32_t>(BSX::kSearchedBreakable);
				if (bsx->value & reject)
					return passes;
			}
		}

		using UF = RE::BSUtilityShader::Flags;
		auto technique = static_cast<std::uint32_t>(UF::RenderDepth);
		if (flags.any(kVertexColors))
			technique |= static_cast<std::uint32_t>(UF::Vc);
		const auto* alpha = static_cast<RE::NiAlphaProperty*>(a_geometry->GetGeometryRuntimeData().alphaProperty.get());
		if (alpha && alpha->GetAlphaTesting())
			technique |= static_cast<std::uint32_t>(UF::Texture) | static_cast<std::uint32_t>(UF::AlphaTest);
		if (flags.any(kLODObjects, kHDLODObjects))
			technique |= static_cast<std::uint32_t>(UF::LodObject);
		if (flags.any(kTreeAnim))
			technique |= static_cast<std::uint32_t>(UF::TreeAnim);
		passes->EmplacePass(RE::BSUtilityShader::GetSingleton(), a_property, a_geometry, technique + kUtilityGeneralStart);
		return passes;
	}

	void RenderOcclusionCall::thunk()
	{
		Self().RenderOcclusion();
	}

	// quarter of the occlusion frustum per capture, cycling through the 4 corners (CS SetViewFrustum)
	void SetViewFrustumCall::thunk(RE::NiCamera* a_camera, RE::NiFrustum* a_frustum)
	{
		auto& self = Self();
		if (self.inOcclusion && !self.zenithFrame && a_frustum) {
			const std::uint32_t corner = self.frameCount % 4;
			const float size = a_frustum->fTop;
			a_frustum->fBottom = (corner == 0 || corner == 1) ? -size : 0.0f;
			a_frustum->fLeft = (corner == 0 || corner == 2) ? -size : 0.0f;
			a_frustum->fRight = (corner == 1 || corner == 3) ? size : 0.0f;
			a_frustum->fTop = (corner == 2 || corner == 3) ? size : 0.0f;
		}
		func(a_camera, a_frustum);
	}

	// Repoints the engine's 512-entry alpha group pool to a 1024-entry one. The pool base is only addressed by
	// `lea reg, [rip+disp32]` in its sort/allocate/peek/render functions; all 5 must be found or nothing is written.
	void StartGroupingAlphas::GrowPool()
	{
		constexpr std::size_t kScan = 0x100, kLea = 7, kDisp = 3, kReferences = 5;
		const std::uintptr_t  vanillaPool = REL::RelocationID(528327, 415278).address();
		std::set<std::uintptr_t> sites;  // scan windows can overlap adjacent functions
		for (const auto id : { REL::RelocationID(100857, 107647), REL::RelocationID(100874, 107670), REL::RelocationID(100876, 107672), REL::RelocationID(100877, 107673) }) {
			const auto* code = reinterpret_cast<const std::uint8_t*>(id.address());
			for (const auto* p = code; p < code + kScan; ++p) {
				const bool ripLea = (p[0] & 0xFB) == 0x48 && p[1] == 0x8D && (p[2] & 0xC7) == 0x05;  // REX.W(R) 8D, RIP-relative ModRM
				const auto site = reinterpret_cast<std::uintptr_t>(p);
				if (ripLea && site + kLea + *reinterpret_cast<const std::int32_t*>(p + kDisp) == vanillaPool)
					sites.insert(site);
			}
		}
		if (sites.size() != kReferences) {
			logger::warn("[Skylighting] found {}/{} alpha group pool references, keeping the vanilla pool of {}", sites.size(), kReferences, kVanillaPool);
			return;
		}

		constexpr std::size_t poolBytes = kPool * sizeof(RE::BSBatchRenderer::GeometryGroup);
		static SKSE::Trampoline poolMemory{ "LiteShaders Skylighting alpha group pool" };  // near the exe: rel32 reachable
		poolMemory.create(poolBytes);
		void* pool = poolMemory.allocate(poolBytes);
		std::memset(pool, 0, poolBytes);  // the engine expects a zeroed .bss pool
		std::vector<std::pair<std::uintptr_t, std::int32_t>> patches;
		for (const auto site : sites) {
			const auto disp = static_cast<std::intptr_t>(reinterpret_cast<std::uintptr_t>(pool)) - static_cast<std::intptr_t>(site + kLea);
			if (disp < INT32_MIN || disp > INT32_MAX) {
				logger::warn("[Skylighting] grown alpha group pool out of rel32 range, keeping the vanilla pool");
				return;
			}
			patches.emplace_back(site, static_cast<std::int32_t>(disp));
		}
		for (const auto& [site, disp] : patches)
			REL::safe_write(site + kDisp, &disp, sizeof(disp));
		capacity = kPool;
		logger::info("[Skylighting] alpha group pool grown from {} to {}", kVanillaPool, kPool);
	}

	// the engine allocates alpha groups without a bounds check; callers already handle a null group
	RE::BSBatchRenderer::GeometryGroup* StartGroupingAlphas::thunk(RE::BSShaderAccumulator* a_accumulator, RE::NiBound* a_bound)
	{
		static REL::Relocation<std::uint32_t*> poolCount{ REL::RelocationID(528319, 415271) };
		if (*poolCount >= capacity) {
			static bool warned = false;
			if (!std::exchange(warned, true))
				logger::warn("[Skylighting] alpha group pool full, extra ordered geometry renders unsorted");
			return nullptr;
		}
		return func(a_accumulator, a_bound);
	}
}

static Feature::Registrar<Skylighting> reg;

bool Skylighting_CompositeActive() { return Feature::Registrar<Skylighting>::instance.CompositeActive(); }
std::array<ID3D11ShaderResourceView*, 3> Skylighting_CompositeSRVs() { return Feature::Registrar<Skylighting>::instance.CompositeSRVs(); }
