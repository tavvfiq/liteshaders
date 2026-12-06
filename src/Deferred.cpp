// Hybrid deferred main path: port of Bottled Shaders src/Deferred.cpp (GPL-3.0) into LiteShaders' Feature structure.
// What Bottled does, and where it lives here:
//   - G-buffer: ALBEDO / SPECULAR / REFLECTANCE / NORMALROUGHNESS / MASKS / MASKS2 on engine slots vanilla leaves
//     unused (Bottled Deferred.h defines, Deferred::SetupResources / SetupRenderTarget). Created on the first deferred
//     frame, not at boot, so a session that keeps the switch off never touches those slots.
//   - StartDeferred (Bottled Deferred::StartDeferred): back up shadow-state RT slots 0-3, put the G-buffer in slots 2-7
//     with SRTM_CLEAR, then (Hooks.cpp) the feature prepasses, then OverrideBlendStates (Bottled: same order).
//   - OverrideBlendStates / ResetBlendStates (Bottled, same names): the engine's blend-state table (Bottled BlendStates,
//     RelocationID 524749 / 411364) swapped for copies with IndependentBlendEnable, RT1-7 = RT0's blend, RT1-2 alpha
//     blended (normals, motion vectors).
//   - EndDeferred + DeferredPasses (Bottled): restore slots, final opaque depth to the z-prepass copy, composite
//     compute (DeferredCompositeCS.hlsl: t0 specular, t1 albedo, t2 normal-roughness, t3 masks, t4 depth, t14 masks2,
//     u0 main, u1 vanilla normals, u2 motion vectors), reset the blend states.
//   - Deferred descriptor bit (Bottled State::ModifyShaderLookup): Hooks.cpp BeginTechnique adds PixelBit() while
//     InPass(); ShaderDefines.cpp turns it into DEFERRED.
//   - UAV flag on kMAIN, kNORMAL_TAAMASK_SSRMASK(+_SWAP), kMOTION_VECTOR at creation (Bottled Hooks.cpp
//     CreateRenderTarget_Main / _Normals / _NormalsSwap / _MotionVectors, same call sites in BSShaderRenderTargets::Create
//     100458 / 107175): the composite writes them as UAVs. Installed whatever the switch says (resource flag only).
// SSGI (phase B): LiteShaders' SSGI is the pre-NRD CS port, so its composite step follows the pre-NRD Bottled
// (a4085e248^ src/Deferred.cpp DeferredPasses: ssgi.DrawSSGI() after the depth copy, then the composite reads AO /
// IL Y / IL CoCg): ScreenSpaceGI_Deferred::Draw runs the passes on the diffuse-only kMAIN, the composite (LS_SSGI
// variant) applies them at CS t25-t27 with the apply amounts from CS b13 (LiteParams.SSGI).
// Dynamic Cubemaps (phase B, Features/DynamicCubemaps.cpp): Bottled DeferredPasses order, dynamicCubemaps.UpdateCubemap()
// after SSGI and before the composite; the DYNAMIC_CUBEMAPS composite reads t5 REFLECTANCE, t6 env, t7 env-reflections
// (s0 linear). Bottled's INTERIOR variant is the non-skylighting branch with the env cube in place of the
// env-reflections cube, so interiors bind the env cube at t7 instead of compiling a second shader.
// Skylighting + IBL (0.19.0): Bottled's SKYLIGHTING / IBL composite variants and inputs (t8 probes, t11 / t12 IBL SH,
// t18 / t19 coverage + zenith), so deferred ambient specular takes the same sky occlusion / IBL as forward. Interiors
// keep the one shader: Skylighting.hlsli returns full visibility under InInterior, so the skylighting branch reduces to
// the env cube bound at t7 (Bottled's INTERIOR branch).
// Not ported (LiteShaders has no such feature, NOTES-deferred.md): Bottled's composite inputs for SSGI (NRD), SSR (NRD),
// Capsule Shadows, Physical Sky; NRD guides; the debug views; the post-water hook.
// LiteShaders differences: MASKS2 is R16G16_UNORM (Bottled R16_UNORM): .y carries the vanilla SSR mask the forward
// Lighting PS wrote into the normal target, so the composite restores it there (tools/patches/81-deferred.patch) and
// vanilla SSR / ER Reflections keep their mask. The composite reads the forward depth convention (Reverse-Z mirror)
// with the forward PerFrame (SharedData::BindForCompute), so it never compiles with REVERSE_Z.
// Fully deferred lights, phases 1-2 (Features/DeferredLights.cpp, docs/ER_DEFERRED_LIGHTING_RESEARCH.md): while a phase is
// on, MASKS2 is R16G16B16A16_UNORM (.z = deferred-lit weight), Start publishes the frame's switches (BeginFrame), the
// light pass runs right after the final depth copy (before SSGI / SSS / the composite), the composite's
// LS_DEFERRED_LIGHTS variant adds its specular (t28), and the debug views are painted after the composite.
#include "Deferred.h"

#include "ImageSpaceShaders.h"

#include "D3D.h"
#include "Feature.h"
#include "Hook.h"
#include "PerfOverlay.h"
#include "PostProcess.h"
#include "ShaderCache.h"
#include "ShaderCompiler.h"
#include "SharedData.h"
#include "Features/DeferredLights.h"
#include "Features/DynamicCubemaps.h"
#include "Features/ERReflections.h"
#include "Features/LinearLighting.h"
#include "Features/ReverseZ.h"
#include "Features/ScreenSpaceGI.h"

#include <imgui.h>

// Features/SubsurfaceScattering.cpp (Bottled DeferredPasses -> SubsurfaceScattering::DrawSSS)
void SubsurfaceScattering_Draw(const D3D::Target& a_main, ID3D11ShaderResourceView* a_depth);
// Features/ERGIVolume.cpp: phase 2 ground colour gather, needs this frame's ALBEDO + finished depth (after the composite)
void ERGIVolume_GatherGround(ID3D11ShaderResourceView* a_albedo, ID3D11ShaderResourceView* a_depth);
bool                                     Skylighting_CompositeActive();  // Features/Skylighting.cpp
std::array<ID3D11ShaderResourceView*, 3> Skylighting_CompositeSRVs();    // probes, coverage, zenith
bool                                     IBL_CompositeActive();          // Features/IBL.cpp
bool                                     ERGIVolume_CompositeWanted();   // Features/ERGIVolume.cpp: enabled, not failed
ID3D11ShaderResourceView*                IBL_CompositeSkySRV();

namespace
{
	using RT = RE::RENDER_TARGETS::RENDER_TARGET;
	using RTS = RE::RENDER_TARGETS;

	// ---- Bottled Deferred.h: G-buffer on engine slots vanilla leaves unused ----
	constexpr RT kAlbedo = RTS::kINDIRECT;
	constexpr RT kSpecular = RTS::kINDIRECT_DOWNSCALED;
	constexpr RT kReflectance = RTS::kRAWINDIRECT;
	constexpr RT kNormalRoughness = RTS::kRAWINDIRECT_DOWNSCALED;
	constexpr RT kMasks = RTS::kRAWINDIRECT_PREVIOUS;
	constexpr RT kMasks2 = RTS::kRAWINDIRECT_PREVIOUS_DOWNSCALED;

	constexpr UINT kSSGISlot = 25;  // composite CS t25-t27: past every Bottled composite slot (t0-t24), NRD SSGI keeps t9/t10
	constexpr UINT kSkylightingCoverageSlot = 18;  // composite CS t18 coverage, t19 zenith (SKYLIGHTING_COVERAGE_REGISTER, Bottled)
	constexpr UINT kERReflectionsSlot = 29;   // composite CS t29: ER Reflections trace (LS_ER_REFLECTIONS, material-aware mode)
	constexpr UINT kERGICompositeSlot = 30;   // composite CS t30-t35: ER GI volumes, static R G B then moving R G B (LS_ER_GI)
	constexpr UINT kERAOCompositeSlot = 36;   // composite CS t36: ER AO (LS_ER_GI occlusion; null = AO 1 in the shader)
	constexpr UINT kDeferredLightsSlot = 28;  // composite CS t28: the deferred light pass's specular (LS_DEFERRED_LIGHTS)

	struct GBufferTarget
	{
		RT          slot;
		DXGI_FORMAT format;
		const char* name;
	};
	// Bottled Deferred::SetupResources formats; MASKS2 two channels here (see the file header)
	constexpr GBufferTarget kGBuffer[] = {
		{ kAlbedo, DXGI_FORMAT_R10G10B10A2_UNORM, "albedo" },
		{ kSpecular, DXGI_FORMAT_R11G11B10_FLOAT, "specular" },
		{ kReflectance, DXGI_FORMAT_R11G11B10_FLOAT, "reflectance" },
		{ kNormalRoughness, DXGI_FORMAT_R10G10B10A2_UNORM, "normal-roughness" },
		{ kMasks, DXGI_FORMAT_R11G11B10_FLOAT, "masks" },
		{ kMasks2, DXGI_FORMAT_R16G16_UNORM, "masks2 (vertex AO, SSR mask)" },
	};
	// MASKS2 while deferred lights are on: .z = deferred-lit weight (research 2.4 repack; 16 bits keep vertex AO unbanded)
	constexpr DXGI_FORMAT kMasks2Wide = DXGI_FORMAT_R16G16B16A16_UNORM;

	// Bottled Deferred.cpp BlendStates: the engine's blend-state table
	struct BlendStates
	{
		ID3D11BlendState* a[7][2][13][2];
	};
	BlendStates* EngineBlendStates()
	{
		static auto* table = reinterpret_cast<BlendStates*>(REL::RelocationID(524749, 411364).address());
		return table;
	}

	auto& ShadowState() { return RE::BSGraphics::RendererShadowState::GetSingleton()->GetRuntimeData(); }
	auto& RendererTargets() { return RE::BSGraphics::Renderer::GetSingleton()->GetRuntimeData().renderTargets; }

	// ---- Bottled Hooks.cpp CreateRenderTarget_*: UAV access on the targets the composite writes ----
	template <RT Expected>
	struct CreateRenderTarget
	{
		static void thunk(RE::BSGraphics::Renderer* a_this, RT a_target, RE::BSGraphics::RenderTargetProperties* a_properties)
		{
			if (a_target != Expected || !a_properties) {  // the site verified as a call, but not as this target: leave it alone
				logger::error("[Deferred] render-target creation hook for {} saw target {}; UAV flag not added", static_cast<int>(Expected), static_cast<int>(a_target));
				func(a_this, a_target, a_properties);
				return;
			}
			// Bottled: modify in place and restore so chained hooks keep a stable pointer
			const auto saved = *a_properties;
			a_properties->supportUnorderedAccess = true;
			func(a_this, a_target, a_properties);
			*a_properties = saved;
			logger::info("[Deferred] render target {} created with UAV access", static_cast<int>(Expected));
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	std::uintptr_t CallTarget(std::uintptr_t a_site)
	{
		return a_site + 5 + *reinterpret_cast<const std::int32_t*>(a_site + 1);
	}
}

class DeferredFeature final : public Feature
{
public:
	std::string_view Id() const override { return "Deferred"; }
	std::string_view DisplayName() const override { return "Deferred rendering"; }

	// ---- hooks: Bottled's four CreateRenderTarget call sites, verified as E8 calls to one and the same function ----
	void InstallHooks() override
	{
		const auto base = REL::RelocationID(100458, 107175).address();
		const std::uintptr_t sites[4] = { base + REL::Relocate(0x3F0, 0x3F3), base + REL::Relocate(0x458, 0x45B),
			base + REL::Relocate(0x46B, 0x46E), base + REL::Relocate(0x4F0, 0x4EF) };
		for (const auto s : sites)
			if (!hook::IsCall(s))
				throw std::runtime_error("BSShaderRenderTargets::Create call sites did not verify on this runtime (see log)");
		const auto callee = CallTarget(sites[0]);
		for (const auto s : sites)
			if (CallTarget(s) != callee)
				throw std::runtime_error(std::format("BSShaderRenderTargets::Create base+{:#x} calls another function than the CreateRenderTarget site", s - REL::Module::get().base()));
		hook::CallSite<CreateRenderTarget<RTS::kMAIN>>("[Deferred] RenderTargets::Create -> kMAIN", sites[0]);
		hook::CallSite<CreateRenderTarget<RTS::kNORMAL_TAAMASK_SSRMASK>>("[Deferred] RenderTargets::Create -> normals", sites[1]);
		hook::CallSite<CreateRenderTarget<RTS::kNORMAL_TAAMASK_SSRMASK_SWAP>>("[Deferred] RenderTargets::Create -> normals swap", sites[2]);
		hook::CallSite<CreateRenderTarget<RTS::kMOTION_VECTOR>>("[Deferred] RenderTargets::Create -> motion vectors", sites[3]);
		hooksInstalled = true;
	}

	void SetupResources() override
	{
		std::string formats;
		for (const auto& t : kGBuffer)
			formats += std::format("{}{} {}", formats.empty() ? "" : ", ", t.name, FormatName(t.format));
		loggedEnabled = enabled;
		logger::info("[Deferred] {} at start (menu switch, no restart); G-buffer: {}", enabled ? "ON" : "off (forward)", formats);
	}

	void OnResize() override { targetWidth = targetHeight = 0; }  // re-made at the next deferred frame

	void DrawSettings() override
	{
		ImGui::TextWrapped("Hybrid deferred main path (Bottled Shaders port): the opaque world writes a G-buffer, a compute "
						   "composite adds specular. Off = the forward path. Takes effect next frame, no restart.");
		ImGui::Text("Status: %s", status);
		ImGui::Text("Deferred frames: %llu, last composite %ux%u", static_cast<unsigned long long>(frames), lastDispatch[0], lastDispatch[1]);
	}

	// ---- per frame (Present): log switch changes ----
	void FrameBoundary() override
	{
		if (enabled != loggedEnabled) {
			loggedEnabled = enabled;
			logger::info("[Deferred] switched {}", enabled ? "ON" : "off (forward path)");
		}
	}

	void FailedFrameBoundary() override
	{
		if (inPass)  // never leave the engine with swapped slots / blend states
			Restore(false);
	}

	// ---------------- Bottled Deferred::StartDeferred ----------------
	void Start()
	{
		if (!Usable())
			return;
		if (!EnsureTargets() || !ShadersReady())
			return;
		auto& ss = ShadowState();
		for (std::uint32_t i = 0; i < 4; ++i)
			forwardTargets[i] = ss.renderTargets[i];
		const auto inRange = [](RT a_rt) { return static_cast<std::uint32_t>(a_rt) < static_cast<std::uint32_t>(RTS::kTOTAL); };
		if (!inRange(forwardTargets[0]) || !inRange(forwardTargets[2])) {  // kNONE = -1 must never index the table
			SetStatus("inactive: the opaque pass has no colour / normal target bound");
			return;
		}
		// the composite writes slot 0 / 2 as UAVs (Bottled: forwardRenderTargets[0] / [2])
		if (!RendererTargets()[forwardTargets[0]].UAV || !RendererTargets()[forwardTargets[2]].UAV || !RendererTargets()[RTS::kMOTION_VECTOR].UAV) {
			SetStatus("inactive: a forward target has no UAV (render-target hooks did not apply)");
			return;
		}
		const RT targets[8]{ RTS::kMAIN, RTS::kMOTION_VECTOR, kNormalRoughness, kAlbedo, kSpecular, kReflectance, kMasks, kMasks2 };
		for (std::uint32_t i = 2; i < 8; ++i) {
			ss.renderTargets[i] = targets[i];  // Bottled: unused targets, so they are indexable
			ss.setRenderTargetMode[i] = RE::BSGraphics::SetRenderTargetMode::SRTM_CLEAR;  // cleared once, on the next RT apply
		}
		ss.stateUpdateFlags.set(RE::BSGraphics::ShaderFlags::DIRTY_RENDERTARGET);
		DeferredLights::BeginFrame(true, ready.floatDepth);  // b13 switches for this frame's Lighting PS and the light pass
		inPass = true;
		SetStatus("active");
	}

	// ---------------- Bottled Deferred::OverrideBlendStates ----------------
	void OverrideBlendStates()
	{
		if (!inPass)
			return;
		auto* table = EngineBlendStates();
		if (!blendStatesMade) {
			blendStatesMade = true;  // Bottled std::call_once: the engine table is built at renderer init and never changes
			std::uint32_t made = 0;
			for (int a = 0; a < 7; ++a)
				for (int b = 0; b < 2; ++b)
					for (int c = 0; c < 13; ++c)
						for (int d = 0; d < 2; ++d) {
							auto* fwd = table->a[a][b][c][d];
							forwardBlend.a[a][b][c][d] = fwd;
							deferredBlend.a[a][b][c][d] = nullptr;
							if (!fwd)
								continue;
							D3D11_BLEND_DESC desc{};
							fwd->GetDesc(&desc);
							desc.IndependentBlendEnable = TRUE;
							for (int i = 1; i < 8; ++i)  // default to the original blending method
								desc.RenderTarget[i] = desc.RenderTarget[0];
							for (int i = 1; i < 3; ++i) {  // normals and motion vectors must use alpha blending
								auto& rt = desc.RenderTarget[i];
								rt.SrcBlend = D3D11_BLEND_SRC_ALPHA;
								rt.DestBlend = D3D11_BLEND_INV_SRC_ALPHA;
								rt.BlendOp = D3D11_BLEND_OP_ADD;
								rt.SrcBlendAlpha = D3D11_BLEND_SRC_ALPHA;
								rt.DestBlendAlpha = D3D11_BLEND_INV_SRC_ALPHA;
								rt.BlendOpAlpha = D3D11_BLEND_OP_ADD;
								rt.RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
							}
							if (FAILED(D3D::device->CreateBlendState(&desc, &deferredBlend.a[a][b][c][d])))
								deferredBlend.a[a][b][c][d] = fwd;  // keep the engine's own state for this entry
							else
								++made;
						}
			logger::info("[Deferred] blend-state table: {} deferred copies made", made);
		}
		std::memcpy(table->a, deferredBlend.a, sizeof(table->a));
		ShadowState().stateUpdateFlags.set(RE::BSGraphics::ShaderFlags::DIRTY_ALPHA_BLEND);
	}

	// ---------------- Bottled Deferred::EndDeferred (+ DeferredPasses) ----------------
	void End()
	{
		if (!inPass)
			return;
		Restore(true);
	}

	void Abort()
	{
		if (!inPass)
			return;
		static bool logged = false;
		if (!std::exchange(logged, true))
			logger::error("[Deferred] the world pass ended without the decal call: state restored without a composite");
		Restore(false);
	}

	bool InPass() const { return inPass; }
	bool AppliesGI() const { return inPass && cs && ready.erGI; }
	bool Usable() const { return enabled && !failed && hooksInstalled && endHookInstalled; }

	bool endHookInstalled = false;

private:
	void SetStatus(const char* a_status)
	{
		if (status != a_status) {
			status = a_status;
			logger::info("[Deferred] {}", a_status);
		}
	}

	static const char* FormatName(DXGI_FORMAT a_format)
	{
		switch (a_format) {
		case DXGI_FORMAT_R10G10B10A2_UNORM: return "R10G10B10A2_UNORM";
		case DXGI_FORMAT_R11G11B10_FLOAT: return "R11G11B10_FLOAT";
		case DXGI_FORMAT_R16G16_UNORM: return "R16G16_UNORM";
		case DXGI_FORMAT_R16G16B16A16_UNORM: return "R16G16B16A16_UNORM";
		default: return "?";
		}
	}

	// slots back to the forward set, composite (a_composite), blend states back (Bottled EndDeferred order)
	void Restore(bool a_composite)
	{
		auto& ss = ShadowState();
		for (std::uint32_t i = 0; i < 4; ++i)  // do not render to our targets past this point
			ss.renderTargets[i] = forwardTargets[i];
		for (std::uint32_t i = 4; i < 8; ++i)
			ss.renderTargets[i] = RTS::kNONE;
		D3D::context->OMSetRenderTargets(0, nullptr, nullptr);
		if (a_composite) {
			Composite();
			DeferredLights::DebugOut(D3D::GetTarget(forwardTargets[0]));  // no-op unless a deferred-lights debug view is on
		}
		ss.stateUpdateFlags.set(RE::BSGraphics::ShaderFlags::DIRTY_RENDERTARGET);
		inPass = false;
		if (blendStatesMade) {  // Bottled ResetBlendStates
			std::memcpy(EngineBlendStates()->a, forwardBlend.a, sizeof(forwardBlend.a));
			ss.stateUpdateFlags.set(RE::BSGraphics::ShaderFlags::DIRTY_ALPHA_BLEND);
		}
	}

	// ---------------- Bottled Deferred::DeferredPasses (the parts LiteShaders has) ----------------
	void Composite()
	{
		auto* c = D3D::context;
		auto* renderer = RE::BSGraphics::Renderer::GetSingleton();
		// Bottled: publish the finished opaque depth (the z-prepass copy lacks alpha-tested geometry) before any
		// post-geometry pass reads it; water and soft effects sample this copy too
		auto& depthTargets = renderer->GetDepthStencilData().depthStencils;
		auto& mainDepth = depthTargets[RE::RENDER_TARGETS_DEPTHSTENCIL::kMAIN];
		auto& zCopy = depthTargets[RE::RENDER_TARGETS_DEPTHSTENCIL::kPOST_ZPREPASS_COPY];
		if (mainDepth.texture && zCopy.texture)
			c->CopyResource(d3d_cast<ID3D11Texture2D>(zCopy.texture), d3d_cast<ID3D11Texture2D>(mainDepth.texture));

		const auto main = D3D::GetTarget(forwardTargets[0]);
		const auto normals = D3D::GetTarget(forwardTargets[2]);
		const auto motion = D3D::GetTarget(RTS::kMOTION_VECTOR);
		auto* depth = D3D::DepthSRV();  // forward convention under Reverse-Z, matching BindForCompute's PerFrame
		if (!cs || !main.uav || !normals.uav || !motion.uav || !depth)
			return;

		// Bottled a4085e248^ DeferredPasses: ssgi.DrawSSGI() before the composite, radiance = the diffuse-only kMAIN
		// (outside the composite's StateBackup / overlay line: SSGI binds and unbinds its own state, as in forward)
		// deferred lights (research 6 C "Where it runs"): before SSGI, SSS and the composite, so they see the same kMAIN /
		// SPECULAR inputs as with forward lights
		DeferredLights::Dispatch({ main, depth, D3D::GetTarget(kAlbedo).srv, D3D::GetTarget(kNormalRoughness).srv, D3D::GetTarget(kReflectance).srv,
			D3D::GetTarget(kMasks2).srv, D3D::GetTarget(kSpecular).srv, D3D::GetTarget(RTS::kSHADOW_MASK).srv });

		std::array<ID3D11ShaderResourceView*, 3> ssgi{};
		if (ready.ssgi)
			ssgi = ScreenSpaceGI_Deferred::Draw(D3D::GetTarget(kNormalRoughness).srv);
		SubsurfaceScattering_Draw(main, depth);  // Bottled DeferredPasses: sss.DrawSSS() on the diffuse-only main, before the composite
		DynamicCubemaps::Update();  // Bottled order: SSGI, SSS, then this, before the composite; also binds PS t30 / t31
		// ER Reflections, material-aware mode: the trace at Bottled's DrawSSR position (after the cubemap update, before the
		// composite), on the diffuse-only kMAIN as Bottled's SSR
		ID3D11ShaderResourceView* erReflections = ready.erReflections ? ERReflections_Trace(main, depth, D3D::GetTarget(kNormalRoughness).srv,
			D3D::GetTarget(kReflectance).srv, D3D::GetTarget(kMasks2).srv) : nullptr;

		PerfOverlay::Scope scope("World", "Deferred composite");
		D3D::StateBackup backup;
		SharedData::BindForCompute();  // CS b4-b6 + b12 (Bottled: CS b12 = the engine PerFrame)
		ID3D11ShaderResourceView* srvs[15]{
			D3D::GetTarget(kSpecular).srv,         // t0  SpecularTexture
			D3D::GetTarget(kAlbedo).srv,           // t1  AlbedoTexture
			D3D::GetTarget(kNormalRoughness).srv,  // t2  NormalRoughnessTexture
			D3D::GetTarget(kMasks).srv,            // t3  MasksTexture
			depth,                                 // t4  DepthTexture
		};
		if (ready.dynamicCubemaps) {  // Bottled DeferredPasses t5-t7 + s0
			srvs[5] = D3D::GetTarget(kReflectance).srv;                                                                // t5 ReflectanceTexture
			srvs[6] = DynamicCubemaps::EnvSRV();                                                                     // t6 EnvTexture
			srvs[7] = SharedData::InInterior() ? DynamicCubemaps::EnvSRV() : DynamicCubemaps::EnvReflectionsSRV();  // t7 (INTERIOR: env)
			ID3D11SamplerState* linear = PostProcess::LinearClamp();
			c->CSSetSamplers(0, 1, &linear);
		}
		std::array<ID3D11ShaderResourceView*, 3> sky{};
		if (ready.skylighting)
			sky = Skylighting_CompositeSRVs();
		srvs[8] = sky[0];                                      // t8  SkylightingProbeArray
		srvs[12] = ready.ibl ? IBL_CompositeSkySRV() : nullptr;  // t12 SkyIBLTexture (t11 EnvIBL null: DALCMode 2, as forward)
		srvs[14] = D3D::GetTarget(kMasks2).srv;  // t14 Masks2Texture
		c->CSSetShaderResources(0, static_cast<UINT>(std::size(srvs)), srvs);
		c->CSSetShaderResources(kSkylightingCoverageSlot, 2, &sky[1]);  // t18 coverage, t19 zenith
		// t25-t27 LsSsgiAo / LsSsgiIlY / LsSsgiIlCoCg (null = SSGI idle this frame: the shader skips it), b13 LiteParams.SSGI
		c->CSSetShaderResources(kSSGISlot, static_cast<UINT>(ssgi.size()), ssgi.data());
		ID3D11Buffer* lite = SharedData::LiteCB();
		c->CSSetConstantBuffers(13, 1, &lite);
		ID3D11ShaderResourceView* lightsSpecular = ready.deferredLights ? DeferredLights::SpecularSRV() : nullptr;
		c->CSSetShaderResources(kDeferredLightsSlot, 1, &lightsSpecular);  // t28 (null = the pass did not run: adds 0)
		c->CSSetShaderResources(kERReflectionsSlot, 1, &erReflections);    // t29 (null = not traced: the cube stays)
		if (ready.erGI) {  // ER GI: the PS volumes at t30-t35 and ER AO at t36 (the shader adds nothing unless GIParams.w owns it)
			const auto gi = SharedData::ERGIViews();
			ID3D11ShaderResourceView* ao = SharedData::ERAOView();
			c->CSSetShaderResources(kERGICompositeSlot, static_cast<UINT>(gi.size()), gi.data());
			c->CSSetShaderResources(kERAOCompositeSlot, 1, &ao);
		}
		ID3D11UnorderedAccessView* uavs[3]{ main.uav, normals.uav, motion.uav };
		c->CSSetUnorderedAccessViews(0, 3, uavs, nullptr);
		c->CSSetShader(cs.Get(), nullptr, 0);
		D3D11_TEXTURE2D_DESC desc{};
		main.texture->GetDesc(&desc);
		lastDispatch[0] = desc.Width;
		lastDispatch[1] = desc.Height;
		c->Dispatch((desc.Width + 7) / 8, (desc.Height + 7) / 8, 1);  // numthreads(8, 8, 1)
		ID3D11ShaderResourceView* nullSrvs[15]{};
		ID3D11UnorderedAccessView* nullUavs[3]{};
		c->CSSetShaderResources(0, static_cast<UINT>(std::size(nullSrvs)), nullSrvs);
		c->CSSetShaderResources(kSSGISlot, static_cast<UINT>(ssgi.size()), nullSrvs);  // outside StateBackup's CS t0-t17
		c->CSSetShaderResources(kDeferredLightsSlot, 1, nullSrvs);
		c->CSSetShaderResources(kERReflectionsSlot, 1, nullSrvs);
		if (ready.erGI) {
			c->CSSetShaderResources(kERGICompositeSlot, 6, nullSrvs);
			c->CSSetShaderResources(kERAOCompositeSlot, 1, nullSrvs);
		}
		c->CSSetShaderResources(kSkylightingCoverageSlot, 2, nullSrvs);
		c->CSSetUnorderedAccessViews(0, 3, nullUavs, nullptr);
		ERGIVolume_GatherGround(D3D::GetTarget(kAlbedo).srv, depth);  // ER GI: the ground's colour for next frame's sun bounce
		++frames;
	}

	// ---- Bottled Deferred::SetupResources / SetupRenderTarget, made on the first deferred frame and on a size change ----
	bool EnsureTargets()
	{
		auto& targets = RendererTargets();
		auto* mainTex = d3d_cast<ID3D11Texture2D>(targets[RTS::kMAIN].texture);
		if (!mainTex)
			return false;
		D3D11_TEXTURE2D_DESC mainDesc{};
		mainTex->GetDesc(&mainDesc);
		const bool wideMasks2 = DeferredLights::WideMasks2();
		const bool lightsUAVs = DeferredLights::GBufferUAVs();  // Include True PBR: the light pass rewrites ALBEDO / REFLECTANCE / MASKS2
		if (mainDesc.Width == targetWidth && mainDesc.Height == targetHeight && wideMasks2 == targetsWide && lightsUAVs == targetsUAV)
			return true;
		// Bottled State::CheckTypedUAVLoadSupport: the composite reads kMAIN through its UAV (MainRW)
		D3D11_FEATURE_DATA_FORMAT_SUPPORT2 support{ mainDesc.Format, 0 };
		if (FAILED(D3D::device->CheckFeatureSupport(D3D11_FEATURE_FORMAT_SUPPORT2, &support, sizeof(support))) ||
			!(support.OutFormatSupport2 & D3D11_FORMAT_SUPPORT2_UAV_TYPED_LOAD)) {
			Fail(std::format("the GPU cannot read kMAIN (DXGI format {}) through a UAV", static_cast<int>(mainDesc.Format)));
			return false;
		}
		for (const auto& t : kGBuffer) {
			auto& data = targets[t.slot];
			// Bottled SetupRenderTarget: release whatever the slot held, then make texture + SRV + RTV
			for (auto** p : { reinterpret_cast<IUnknown**>(&data.UAV), reinterpret_cast<IUnknown**>(&data.RTV), reinterpret_cast<IUnknown**>(&data.SRVCopy),
					 reinterpret_cast<IUnknown**>(&data.SRV), reinterpret_cast<IUnknown**>(&data.textureCopy), reinterpret_cast<IUnknown**>(&data.texture) })
				if (*p) {
					(*p)->Release();
					*p = nullptr;
				}
			const DXGI_FORMAT format = t.slot == kMasks2 && wideMasks2 ? kMasks2Wide : t.format;
			const bool        uav = lightsUAVs && (t.slot == kAlbedo || t.slot == kReflectance || t.slot == kMasks2);
			D3D11_TEXTURE2D_DESC desc{ mainDesc.Width, mainDesc.Height, 1, 1, format, { 1, 0 }, D3D11_USAGE_DEFAULT,
				D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE | (uav ? D3D11_BIND_UNORDERED_ACCESS : 0u), 0, 0 };
			ID3D11Texture2D*           tex = nullptr;
			ID3D11ShaderResourceView*  srv = nullptr;
			ID3D11RenderTargetView*    rtv = nullptr;
			ID3D11UnorderedAccessView* uavView = nullptr;
			if (FAILED(D3D::device->CreateTexture2D(&desc, nullptr, &tex)) || FAILED(D3D::device->CreateShaderResourceView(tex, nullptr, &srv)) ||
				FAILED(D3D::device->CreateRenderTargetView(tex, nullptr, &rtv)) || (uav && FAILED(D3D::device->CreateUnorderedAccessView(tex, nullptr, &uavView)))) {
				if (rtv)
					rtv->Release();
				if (srv)
					srv->Release();
				if (tex)
					tex->Release();
				Fail(std::format("G-buffer {} target {}x{} could not be created", t.name, mainDesc.Width, mainDesc.Height));
				return false;
			}
			data.texture = reinterpret_cast<REX::W32::ID3D11Texture2D*>(tex);  // the engine slot owns them from here (Bottled)
			data.SRV = reinterpret_cast<REX::W32::ID3D11ShaderResourceView*>(srv);
			data.RTV = reinterpret_cast<REX::W32::ID3D11RenderTargetView*>(rtv);
			data.UAV = reinterpret_cast<REX::W32::ID3D11UnorderedAccessView*>(uavView);  // null unless Include True PBR
		}
		targetWidth = mainDesc.Width;
		targetHeight = mainDesc.Height;
		targetsWide = wideMasks2;
		targetsUAV = lightsUAVs;
		logger::info("[Deferred] G-buffer made: {}x{}, 6 targets, {:.1f} MB, masks2 {}, albedo / reflectance / masks2 UAVs {}", targetWidth, targetHeight,
			targetWidth * targetHeight * (wideMasks2 ? 28.0 : 24.0) / (1024.0 * 1024.0), FormatName(wideMasks2 ? kMasks2Wide : DXGI_FORMAT_R16G16_UNORM), lightsUAVs);
		return true;
	}

	// ---- composite compile on the pool (no render-thread compile, 0.10.5); Bottled GetComputeMainComposite defines ----
	struct Variant
	{
		bool          linear = false;      // ENABLE_LL: kMAIN holds linear light under Linear Lighting
		bool          floatDepth = false;  // TERRAIN_BLENDING: depth view is R32_FLOAT (Reverse-Z mirror), Bottled's type switch
		bool          ssgi = false;        // LS_SSGI: ScreenSpaceGI on and ER AO off (Bottled: SSGI define while the feature is loaded)
		bool          dynamicCubemaps = false;  // DYNAMIC_CUBEMAPS: the feature is on (Lighting then writes REFLECTANCE)
		bool          deferredLights = false;   // LS_DEFERRED_LIGHTS: a deferred-lights phase is on (t28 specular, MASKS2 RGBA16)
		bool          erReflections = false;    // LS_ER_REFLECTIONS: ER Reflections material-aware mode (t29; needs DYNAMIC_CUBEMAPS)
		bool          skylighting = false;      // SKYLIGHTING: the Skylighting feature is on (forward gets it too)
		bool          ibl = false;              // IBL: the IBL feature is on (the shader drops it without DYNAMIC_CUBEMAPS)
		bool          erGI = false;             // LS_ER_GI: ER GI Volume on; the composite adds the bounce (t30-t36)
		std::uint32_t generation = 0;      // hot reload
		bool          operator==(const Variant&) const = default;
	};

	bool ShadersReady()
	{
		// the depth view's type without asking for the Reverse-Z mirror here (that would build one before the opaque pass):
		// under Reverse-Z the composite reads the R32_FLOAT mirror (ReverseZ.cpp), otherwise the engine view
		auto* engineDepth = d3d_cast<ID3D11ShaderResourceView>(
			RE::BSGraphics::Renderer::GetSingleton()->GetDepthStencilData().depthStencils[RE::RENDER_TARGETS_DEPTHSTENCIL::kMAIN].depthSRV);
		if (!engineDepth)
			return false;
		D3D11_SHADER_RESOURCE_VIEW_DESC desc{};
		engineDepth->GetDesc(&desc);
		const Variant want{ LinearLighting::Active(), ReverseZ::Active() || desc.Format == DXGI_FORMAT_R32_FLOAT, ScreenSpaceGI_Deferred::CompositeWanted(),
			DynamicCubemaps::Active(), DeferredLights::CompositeWanted(), DynamicCubemaps::Active() && ERReflections_CompositeWanted(), Skylighting_CompositeActive(), IBL_CompositeActive(),
			ERGIVolume_CompositeWanted(), ShaderCompiler::Generation() };
		if (want == ready && cs)
			return true;
		if (compiling.load())
			return false;
		if (want == lastFailed) {
			SetStatus("inactive: DeferredCompositeCS.hlsl failed to compile (see log)");
			return false;
		}
		compiling = true;
		SetStatus("compiling the composite");
		ShaderCompiler::Request req{ std::filesystem::path("Data") / "Shaders" / "DeferredCompositeCS.hlsl", "main", "cs_5_0", { { "COMPUTESHADER", "" } } };
		if (want.linear)
			req.defines.emplace_back("ENABLE_LL", "");
		if (want.floatDepth)
			req.defines.emplace_back("TERRAIN_BLENDING", "");
		if (want.ssgi)
			req.defines.emplace_back("LS_SSGI", "");
		if (want.dynamicCubemaps)
			req.defines.emplace_back("DYNAMIC_CUBEMAPS", "");
		if (want.deferredLights)
			req.defines.emplace_back("LS_DEFERRED_LIGHTS", "");
		if (want.erReflections)
			req.defines.emplace_back("LS_ER_REFLECTIONS", "");
		if (want.skylighting)
			req.defines.emplace_back("SKYLIGHTING", "");
		if (want.ibl)
			req.defines.emplace_back("IBL", "");
		if (want.erGI)
			req.defines.emplace_back("LS_ER_GI", "");
		ShaderCompiler::Enqueue([this, req = std::move(req), want]() {
			ComPtr<ID3D11ComputeShader> next;
			auto code = ShaderCompiler::Compile(req);
			if (code && SUCCEEDED(D3D::device->CreateComputeShader(code->GetBufferPointer(), code->GetBufferSize(), nullptr, &next))) {
				std::scoped_lock lock(compileLock);
				pending = std::move(next);
				pendingVariant = want;
				logger::info("[Deferred] composite ready (ENABLE_LL {}, float depth {}, SSGI {}, Dynamic Cubemaps {}, deferred lights {}, ER Reflections {}, Skylighting {}, IBL {}, ER GI {})",
					want.linear, want.floatDepth, want.ssgi, want.dynamicCubemaps, want.deferredLights, want.erReflections, want.skylighting, want.ibl, want.erGI);
			} else {
				std::scoped_lock lock(compileLock);
				pendingFailed = true;
				pendingVariant = want;
				logger::error("[Deferred] DeferredCompositeCS.hlsl failed to compile (see the compiler log above)");
			}
			compiling = false;
		});
		return false;
	}

public:
	// render thread (Deferred::Start): take a finished compile (the pool never touches cs / ready)
	void TakeCompiled()
	{
		std::scoped_lock lock(compileLock);
		if (pending) {
			cs = std::move(pending);
			ready = pendingVariant;
		} else if (pendingFailed) {
			pendingFailed = false;
			lastFailed = pendingVariant;
		}
	}

private:
	bool hooksInstalled = false;
	bool inPass = false;
	bool loggedEnabled = true;
	bool blendStatesMade = false;
	RT   forwardTargets[4]{};
	BlendStates forwardBlend{}, deferredBlend{};
	UINT targetWidth = 0, targetHeight = 0;
	bool targetsWide = false;  // MASKS2 made as kMasks2Wide (deferred lights on)
	bool targetsUAV = false;   // ALBEDO / REFLECTANCE / MASKS2 made with UAVs (deferred lights, Include True PBR)
	std::uint64_t frames = 0;
	UINT lastDispatch[2]{};
	const char* status = "waiting for the first world frame";

	ComPtr<ID3D11ComputeShader> cs;
	Variant                     ready{}, lastFailed{ false, false, false, false, false, false, false, false, false, ~0u };
	std::mutex                  compileLock;
	ComPtr<ID3D11ComputeShader> pending;
	Variant                     pendingVariant{};
	bool                        pendingFailed = false;
	std::atomic<bool>           compiling{ false };
};

namespace
{
	Feature::Registrar<DeferredFeature> reg;
	DeferredFeature& Self() { return Feature::Registrar<DeferredFeature>::instance; }
}

namespace Deferred
{
	std::uint32_t PixelBit(RE::BSShader::Type a_type)
	{
		switch (a_type) {
		case RE::BSShader::Type::Lighting: return kLightingBit;
		case RE::BSShader::Type::Effect: return kEffectBit;
		case RE::BSShader::Type::DistantTree: return kDistantTreeBit;
		default: return 0;
		}
	}

	bool Enabled() { return Self().Usable(); }
	bool InPass() { return Self().InPass(); }
	bool CompositeAppliesGI() { return Self().Usable() && Self().AppliesGI(); }

	bool WaterHistoryOurs()
	{
		for (auto slot : { RTS::kWATER_1, RTS::kWATER_2 }) {  // both: the second creation can fail after the first worked
			auto* tex = d3d_cast<ID3D11Texture2D>(RendererTargets()[slot].texture);
			if (!tex)
				return false;
			D3D11_TEXTURE2D_DESC d{};
			tex->GetDesc(&d);
			if (d.Format != DXGI_FORMAT_R16G16B16A16_FLOAT)
				return false;
		}
		return true;
	}

	namespace
	{
		struct ISWaterBlend_Render
		{
			static void thunk(void* a_shader, RE::BSTriShape* a_shape, RE::ImageSpaceEffectParam* a_param)
			{
				// Bottled: "Clear stale coverage left by discarded non-water pixels" (render target 1 = the history written)
				// only the water history slots (Bottled trusts render target 1 blindly; a wrong slot would wipe a live
				// target), and only while the replica draws: the vanilla shader's history layout is unknown
				const auto target = RE::BSGraphics::RendererShadowState::GetSingleton()->GetRuntimeData().renderTargets[1];
				if ((target == RTS::kWATER_1 || target == RTS::kWATER_2) && ImageSpaceShaders::ReplicaActive("ISWaterBlend")) {
					if (auto* rtv = d3d_cast<ID3D11RenderTargetView>(RendererTargets()[target].RTV)) {
						constexpr float kZero[4]{};
						D3D::context->ClearRenderTargetView(rtv, kZero);
					}
				}
				func(a_shader, a_shape, a_param);
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};
	}

	void InstallWaterBlendHook()
	{
		REL::Relocation<std::uintptr_t> vtbl{ RE::VTABLE_BSImagespaceShaderISWaterBlend[3] };
		ISWaterBlend_Render::func = vtbl.write_vfunc(0x1, ISWaterBlend_Render::thunk);
		logger::info("[Deferred] vfunc BSImagespaceShaderISWaterBlend Render hooked (water history clear)");
	}

	void EnsureWaterTargets()
	{
		static std::uint32_t madeW = 0, madeH = 0;
		auto& targets = RendererTargets();
		auto* mainTex = d3d_cast<ID3D11Texture2D>(targets[RTS::kMAIN].texture);
		if (!mainTex)
			return;
		D3D11_TEXTURE2D_DESC mainDesc{};
		mainTex->GetDesc(&mainDesc);
		if (mainDesc.Width == madeW && mainDesc.Height == madeH) {
			// still ours? (the engine can recreate its targets, e.g. on a resize it did itself)
			auto* tex = d3d_cast<ID3D11Texture2D>(targets[RTS::kWATER_1].texture);
			D3D11_TEXTURE2D_DESC d{};
			if (tex)
				tex->GetDesc(&d);
			if (tex && d.Format == DXGI_FORMAT_R16G16B16A16_FLOAT)
				return;
		}
		for (auto slot : { RTS::kWATER_1, RTS::kWATER_2 }) {
			auto& data = targets[slot];
			// keep the engine's size for the slot (fall back to kMAIN's), Bottled SetupRenderTarget releases what the slot held
			D3D11_TEXTURE2D_DESC desc{ mainDesc.Width, mainDesc.Height, 1, 1, DXGI_FORMAT_R16G16B16A16_FLOAT, { 1, 0 }, D3D11_USAGE_DEFAULT,
				D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE, 0, 0 };
			if (auto* old = d3d_cast<ID3D11Texture2D>(data.texture)) {
				D3D11_TEXTURE2D_DESC od{};
				old->GetDesc(&od);
				desc.Width = od.Width;
				desc.Height = od.Height;
			}
			ID3D11Texture2D*          tex = nullptr;
			ID3D11ShaderResourceView* srv = nullptr;
			ID3D11RenderTargetView*   rtv = nullptr;
			if (FAILED(D3D::device->CreateTexture2D(&desc, nullptr, &tex)) || FAILED(D3D::device->CreateShaderResourceView(tex, nullptr, &srv)) ||
				FAILED(D3D::device->CreateRenderTargetView(tex, nullptr, &rtv))) {
				if (rtv)
					rtv->Release();
				if (srv)
					srv->Release();
				if (tex)
					tex->Release();
				logger::error("[Deferred] water history target {} ({}x{} RGBA16F) could not be created; vanilla format kept", static_cast<int>(slot), desc.Width, desc.Height);
				madeW = mainDesc.Width;  // do not retry every frame
				madeH = mainDesc.Height;
				return;
			}
			for (auto** p : { reinterpret_cast<IUnknown**>(&data.UAV), reinterpret_cast<IUnknown**>(&data.RTV), reinterpret_cast<IUnknown**>(&data.SRVCopy),
					 reinterpret_cast<IUnknown**>(&data.SRV), reinterpret_cast<IUnknown**>(&data.textureCopy), reinterpret_cast<IUnknown**>(&data.texture) })
				if (*p) {
					(*p)->Release();
					*p = nullptr;
				}
			data.texture = reinterpret_cast<REX::W32::ID3D11Texture2D*>(tex);
			data.SRV = reinterpret_cast<REX::W32::ID3D11ShaderResourceView*>(srv);
			data.RTV = reinterpret_cast<REX::W32::ID3D11RenderTargetView*>(rtv);
			constexpr float kZero[4]{};
			D3D::context->ClearRenderTargetView(rtv, kZero);  // review FX-5: a new texture's contents are undefined
			logger::info("[Deferred] water history target {} made RGBA16F {}x{} (Bottled water coverage alpha)", static_cast<int>(slot), desc.Width, desc.Height);
		}
		madeW = mainDesc.Width;
		madeH = mainDesc.Height;
	}

	void Start()
	{
		auto& f = Self();
		f.TakeCompiled();
		// the G-buffer is written only by replica shaders (Bottled replaces every class it marks deferred)
		using T = RE::BSShader::Type;
		if (!ShaderCache::Enabled(T::Lighting) || !ShaderCache::Enabled(T::Grass) || !ShaderCache::Enabled(T::DistantTree) || !ShaderCache::Enabled(T::Effect)) {
			static bool logged = false;
			if (f.Usable() && !std::exchange(logged, true))
				logger::warn("[Deferred] inactive: Lighting, Grass, DistantTree and Effect replacement must all be on");
			return;
		}
		f.Start();
	}

	void OverrideBlendStates() { Self().OverrideBlendStates(); }
	void End() { Self().End(); }
	void Abort() { Self().Abort(); }
	void SetEndHookInstalled() { Self().endHookInstalled = true; }
}
