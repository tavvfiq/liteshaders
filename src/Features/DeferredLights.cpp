// Deferred lights: LiteShaders fully deferred lighting, phases 1 (sun), 2 (point / spot lights) and 3 (shadowed point /
// spot lights from the LLF local shadow cache, "Shadowed lights", NOTES-dlight-shadows.md).
// What: a screen-space light pass (package/Shaders/LiteShaders/ERDeferredLightsCS.hlsl) adds the sun and the LLF clustered
// lights to deferred-lit pixels, and the forward Lighting PS (DEFERRED variant, tools/patches/86-deferred-lights.patch)
// skips exactly those lights there. One lighting model per light for every eligible pixel, no per-object light list.
// Why / design: docs/ER_DEFERRED_LIGHTING_RESEARCH.md (architecture C, sections 3-7), deviations in NOTES-dlight.md.
// Plumbing reused, nothing new hooked:
//   - Bottled hybrid deferred (src/Deferred.cpp): the G-buffer, the opaque window, Composite() (the pass runs there,
//     after the final depth copy and before SSGI / SSS / the composite, research section 6 "Where it runs").
//   - Bottled Light Limit Fix (src/Features/LightLimitFix.cpp, LightLimitFix/*.hlsli): the light buffer and clusters
//     t35-t37 the forward PS read this frame, GetClusterIndex / GetAttenuation unchanged.
//   - the forward PS's sun inputs: engine kSHADOW_MASK (t14), ScreenSpaceShadows (t45), ER AO (t59).
//   - b13 LiteParams (SharedData::SetLiteParams) for the per-frame switches; the PS decides eligibility per pixel.
// Off (both phases, the default until confirmed in game) = no b13 change, no pass, MASKS2 stays R16G16 and the
// composite keeps its old variant: the frame is today's.
#include "Features/DeferredLights.h"

#include "Feature.h"
#include "PerfOverlay.h"
#include "PostProcess.h"
#include "ShaderCompiler.h"
#include "SharedData.h"
#include "Features/LightLimitFixLocalShadows.h"
#include "Features/LinearLighting.h"

#include <imgui.h>

namespace
{
	constexpr std::size_t kParamsOffset = 352;  // b13 LiteParams.DeferredLights (LiteShaders/LiteParams.hlsli)
	constexpr UINT        kLLFSlot = 35;        // t35-t37 LLF lights / list / grid (LightLimitFix.hlsli)
	constexpr UINT        kContactSlot = 45;    // ScreenSpaceShadows.hlsli
	constexpr UINT        kERAOSlot = 59;       // ERAO/ERAOApply.hlsli
	constexpr UINT        kSceneDepthSlot = 17;  // SharedData::DepthTexture (LLF contact shadows)
	constexpr UINT        kSpecularSlot = 28;   // composite t28 (Deferred.cpp), past SSGI t25-t27
	constexpr UINT        kLocalShadowSlot = SharedData::kLLFLocalShadowSlot;  // t102-t103 LLF local shadow cache (LightLimitFix.hlsli)

	// LiteShaders/ERDeferredLights.hlsli Debug* and Input*
	enum DebugView : int { kDebugOff, kDebugEligibility, kDebugDifference, kDebugDoubleCount, kDebugLightCount, kDebugHeatMap, kDebugLocalShadow, kDebugCount };
	constexpr const char* kDebugNames[kDebugCount] = { "Off", "Eligibility (why a pixel is / is not deferred-lit)",
		"Forward vs deferred difference", "Double-count probe (both paths light)", "Light-count check (double / missing)",
		"Lights per pixel (heat map)", "Local shadow: cache vs engine mask" };
	constexpr std::uint32_t kInputContactShadows = 1, kInputERAO = 2, kInputTruePBR = 4, kInputERRig = 8, kInputShadowedLights = 16;
	constexpr UINT          kMasksSlot = 5;  // light pass t5 (LS_DL_PBR): G-buffer MASKS, .y = the True PBR weight
	// G-buffer slots (src/Deferred.cpp kAlbedo / kReflectance / kMasks / kMasks2, as SubsurfaceScattering.cpp names them):
	// the True PBR variant reads and rewrites ALBEDO / REFLECTANCE / MASKS2 through UAVs and reads MASKS
	constexpr auto kAlbedoTarget = RE::RENDER_TARGETS::kINDIRECT;
	constexpr auto kReflectanceTarget = RE::RENDER_TARGETS::kRAWINDIRECT;
	constexpr auto kMasksTarget = RE::RENDER_TARGETS::kRAWINDIRECT_PREVIOUS;
	constexpr auto kMasks2Target = RE::RENDER_TARGETS::kRAWINDIRECT_PREVIOUS_DOWNSCALED;

	// True PBR mode needs typed UAV load + store on the ALBEDO / REFLECTANCE / wide MASKS2 formats (Deferred.cpp kGBuffer,
	// kMasks2Wide); typed loads of these formats are optional in D3D11, so it is asked once (and logged once when missing)
	bool GBufferUAVFormatsSupported()
	{
		static const bool supported = [] {
			for (const auto format : { DXGI_FORMAT_R10G10B10A2_UNORM, DXGI_FORMAT_R11G11B10_FLOAT, DXGI_FORMAT_R16G16B16A16_UNORM }) {
				D3D11_FEATURE_DATA_FORMAT_SUPPORT2 s2{ format, 0 };
				constexpr UINT need = D3D11_FORMAT_SUPPORT2_UAV_TYPED_LOAD | D3D11_FORMAT_SUPPORT2_UAV_TYPED_STORE;
				if (FAILED(D3D::device->CheckFeatureSupport(D3D11_FEATURE_FORMAT_SUPPORT2, &s2, sizeof(s2))) || (s2.OutFormatSupport2 & need) != need) {
					logger::warn("[DeferredLights] the GPU cannot read + write DXGI format {} through a UAV: True PBR stays forward", static_cast<int>(format));
					return false;
				}
			}
			return true;
		}();
		return supported;
	}

	// a full-size float target the pass writes through a UAV (typed store only) and the next pass reads
	struct Scratch
	{
		DXGI_FORMAT                       format;
		ComPtr<ID3D11Texture2D>           tex;
		ComPtr<ID3D11ShaderResourceView>  srv;
		ComPtr<ID3D11UnorderedAccessView> uav;
		UINT                              width = 0, height = 0;

		bool Ensure(UINT a_width, UINT a_height)
		{
			if (tex && width == a_width && height == a_height)
				return true;
			tex.Reset();
			srv.Reset();
			uav.Reset();
			D3D11_TEXTURE2D_DESC desc{ a_width, a_height, 1, 1, format, { 1, 0 }, D3D11_USAGE_DEFAULT,
				D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS, 0, 0 };
			if (FAILED(D3D::device->CreateTexture2D(&desc, nullptr, &tex)) || FAILED(D3D::device->CreateShaderResourceView(tex.Get(), nullptr, &srv)) ||
				FAILED(D3D::device->CreateUnorderedAccessView(tex.Get(), nullptr, &uav))) {
				tex.Reset();
				srv.Reset();
				uav.Reset();
				return false;
			}
			width = a_width;
			height = a_height;
			return true;
		}
	};

	// a define some enabled feature adds to every replaced shader, i.e. the Lighting PS was built with it
	bool DefineActive(std::string_view a_name)
	{
		std::vector<std::pair<std::string, std::string>> defines;
		for (auto* f : Feature::All()) {
			if (!f->enabled || f->failed)
				continue;
			defines.clear();
			f->ShaderDefines(defines);
			for (const auto& d : defines)
				if (d.first == a_name)
					return true;
		}
		return false;
	}
}

class DeferredLightsFeature final : public Feature
{
public:
	std::string_view Id() const override { return "DeferredLights"; }
	std::string_view DisplayName() const override { return "Deferred lights (sun, point lights)"; }

	void LoadSettings(const nlohmann::json& a_j) override
	{
		sun = a_j.value("sun", sun);
		points = a_j.value("points", points);
		truePBR = a_j.value("truePBR", truePBR);
		shadowed = a_j.value("shadowedLights", shadowed);
	}
	void SaveSettings(nlohmann::json& a_j) const override
	{
		a_j["sun"] = sun;
		a_j["points"] = points;
		a_j["truePBR"] = truePBR;
		a_j["shadowedLights"] = shadowed;
	}
	void Sanitize() override { debugView = std::clamp(debugView, 0, kDebugCount - 1); }

	void DrawSettings() override
	{
		ImGui::TextWrapped("Elden Ring style screen-space lighting on the deferred path: the sun and point / spot lights are "
						   "lit once per pixel from the G-buffer instead of per object. Needs Deferred rendering; point lights "
						   "need Light Limit Fix. Vanilla materials, and with Include True PBR standard True PBR materials (skin, "
						   "hair, eyes, env-mapped, wet and snow-covered pixels, PBR subsurface / coat / fuzz / glint / foliage stay "
						   "forward). Both phases are off until confirmed in game.");
		ImGui::Checkbox("Phase 1: sun in screen space", &sun);
		ImGui::Checkbox("Phase 2: point / spot lights in screen space", &points);
		ImGui::Checkbox("Include True PBR", &truePBR);
		if (ImGui::IsItemHovered())
			ImGui::SetTooltip("Standard metal / roughness True PBR pixels get the phases above too. Off = True PBR stays forward, as before.");
		if (truePBR && !GBufferUAVFormatsSupported())
			ImGui::TextWrapped("This GPU cannot read and write the G-buffer formats through UAVs: True PBR stays forward.");
		ImGui::Checkbox("Shadowed lights", &shadowed);
		if (ImGui::IsItemHovered())
			ImGui::SetTooltip("Phase 3: shadow-casting point / spot lights with a slot in the Light Limit Fix local shadow cache are lit "
							  "in screen space too. Needs phase 2 and Light Limit Fix > (Experimental) Enable Local Light Shadows. Lights "
							  "without a cache slot this frame, portal-strict lights and lightning stay forward.");
		if (shadowed && !LLFLocalShadows::CacheActive())
			ImGui::TextWrapped("Shadowed lights stay forward: the Light Limit Fix local shadow cache is off (or not yet made; it needs a restart after enabling).");
		ImGui::Combo("Debug view", &debugView, kDebugNames, kDebugCount);
		if (debugView == kDebugEligibility)
			ImGui::TextWrapped("green deferred-lit (pale: partial weight), grey material excluded, blue not the main view, purple no "
							   "sun shadow flags, orange rim / soft / back / additive / ER GGX spec, cyan wet / snow / caustics / "
							   "changed PBR material, red draw sun differs from the frame sun, yellow per-light parallax shadows, black "
							   "phases off; True PBR: brown subsurface / coat / fuzz / hair / glint / foliage / thin lobe, teal horizon "
							   "occlusion, white material out of the storable range, grey = Include True PBR off; shadowed lights "
							   "(deferred-lit pixels): lime a cached shadowed light is lit here, olive a shadowed light stays forward "
							   "(no cache slot this frame, or Shadowed lights off)");
		else if (debugView == kDebugDifference)
			ImGui::TextWrapped("deferred-lit pixels: |forward - deferred| / brightness of the owned lights, Turbo colour map, "
							   "black 0 %%, red 5 %% or more. Other pixels grey.");
		else if (debugView == kDebugDoubleCount)
			ImGui::TextWrapped("both paths light the owned lights: deferred-lit pixels must get exactly twice the sun / point "
							   "light, nothing else may change.");
		else if (debugView == kDebugLightCount)
			ImGui::TextWrapped("green: the lights the forward shader skipped = the lights the pass applied; red: the pass "
							   "applied more (a light twice); blue: fewer (a light missing).");
		else if (debugView == kDebugHeatMap)
			ImGui::TextWrapped("owned point lights per deferred-lit pixel, Turbo colour map, 0 .. 32; magenta hatching: at least one "
							   "owned shadowed (cached) light.");
		else if (debugView == kDebugLocalShadow)
			ImGui::TextWrapped("deferred-lit pixels lit by an owned cached shadowed light whose map the engine also rendered this frame: "
							   "largest |cache - engine mask| visibility, Turbo 0 .. 1 (filters differ, so shadow edges show some colour; "
							   "flat areas must be dark blue). Steel blue: only cache-only shadowed lights (their engine map is from "
							   "an earlier frame, slot rotation). Other pixels grey. Needs Shadowed lights.");
		ImGui::Text("Status: %s", status);
		if (!statsText.empty())
			ImGui::TextWrapped("%s", statsText.c_str());
		ImGui::Text("Frames lit: %llu, inputs: contact shadows %s, ER AO %s", static_cast<unsigned long long>(frames),
			(lastInputs & kInputContactShadows) ? "yes" : "no", (lastInputs & kInputERAO) ? "yes" : "no");
	}

	void DrawOverlayStats() override
	{
		if (sun || points)
			ImGui::Text("Deferred lights: sun %s, points %s, %s", lastParams[0] > 0.5f ? "on" : "off", lastParams[1] > 0.5f ? "on" : "off", status);
		if (!statsText.empty())
			ImGui::TextUnformatted(statsText.c_str());
	}

	// Present: log switch changes (state changes go to the log, CLAUDE / project convention)
	void FrameBoundary() override
	{
		if (debugView == kDebugOff || debugView == kDebugDoubleCount)
			statsText.clear();
		if (sun != loggedSun || points != loggedPoints || debugView != loggedDebug || truePBR != loggedTruePBR || shadowed != loggedShadowed) {
			loggedSun = sun;
			loggedPoints = points;
			loggedDebug = debugView;
			loggedTruePBR = truePBR;
			loggedShadowed = shadowed;
			logger::info("[DeferredLights] sun {}, point lights {}, True PBR {}, shadowed lights {}, debug view {}", sun ? "on" : "off", points ? "on" : "off",
				truePBR ? "on" : "off", shadowed ? "on" : "off", kDebugNames[debugView]);
		}
	}

	bool Wanted() const { return enabled && !failed && (sun || points); }
	// phase 3: point lights in screen space + the box + LLF's local shadow cache made (LightLimitFixLocalShadows.cpp)
	bool ShadowedWanted() const { return Wanted() && points && shadowed && LLFLocalShadows::CacheActive(); }
	// "Include True PBR": a phase on, the box ticked and the GPU able to rewrite ALBEDO / REFLECTANCE (Deferred.cpp then
	// makes those two targets with UAVs)
	bool PbrWanted() const { return Wanted() && truePBR && GBufferUAVFormatsSupported(); }

	// ---- Deferred::Start: this frame's switches for the Lighting PS and the pass ----
	void BeginFrame(bool a_active, bool a_floatDepth)
	{
		TakeCompiled();
		ranThisFrame = false;
		std::array<float, 4> p{};
		if (!Wanted())
			SetStatus(enabled ? "off (both phases off)" : "off");
		else if (!a_active)
			SetStatus("waiting for a deferred frame");
		else if (ShadersReady(a_floatDepth)) {
			const bool llf = DefineActive("LIGHT_LIMIT_FIX");
			const bool mask = D3D::GetTarget(RE::RENDER_TARGETS::kSHADOW_MASK).srv != nullptr;
			// True PBR only with the LS_DL_PBR pass ready and the G-buffer remade with ALBEDO / REFLECTANCE UAVs
			const bool pbr = ready.pbr && D3D::GetTarget(kAlbedoTarget).uav && D3D::GetTarget(kReflectanceTarget).uav && D3D::GetTarget(kMasks2Target).uav &&
			                 D3D::GetTarget(kMasksTarget).srv;
			const bool shadowedOn = llf && ShadowedWanted();
			const std::uint32_t inputs = (DefineActive("SCREEN_SPACE_SHADOWS") ? kInputContactShadows : 0u) | (DefineActive("LS_ER_AO") ? kInputERAO : 0u) |
			                             (pbr ? kInputTruePBR : 0u) | (DefineActive("LS_ER_RIG") ? kInputERRig : 0u) | (shadowedOn ? kInputShadowedLights : 0u);
			p = { sun && mask ? 1.0f : 0.0f, points && llf ? 1.0f : 0.0f, static_cast<float>(debugView), static_cast<float>(inputs) };
			lastInputs = inputs;
			if (sun && !mask)
				SetStatus("active; sun stays forward: the engine shadow mask has no view");
			else if (points && !llf)
				SetStatus("active; point lights stay forward: Light Limit Fix is off");
			else if (truePBR && !pbr)
				SetStatus("active; True PBR stays forward: the GPU cannot rewrite the G-buffer (see log)");
			else if (shadowed && points && !shadowedOn)
				SetStatus("active; shadowed lights stay forward: the LLF local shadow cache is off");
			else if (shadowedOn)
				SetStatus(pbr ? "active (True PBR included, shadowed lights)" : "active (shadowed lights)");
			else
				SetStatus(pbr ? "active (True PBR included)" : "active");
			if (ready.pbr && !pbr) {  // the LS_DL_PBR pass reads ALBEDO / REFLECTANCE only as UAVs: without them it must not run
				p = {};
				SetStatus("inactive: the True PBR pass has no G-buffer UAVs (see the [Deferred] G-buffer log line)");
			}
		}
		frameActive = p[0] > 0.5f || p[1] > 0.5f;
		if (p != lastParams) {  // only on change: the b13 mirror persists
			lastParams = p;
			SharedData::SetLiteParams(p.data(), sizeof(p), kParamsOffset);
		}
	}

	// ---- Deferred::Composite: the light pass (research 6 C) ----
	void Dispatch(const DeferredLights::Inputs& a_in)
	{
		if (!frameActive || !cs || !a_in.main.uav || !a_in.main.texture || !a_in.depth)
			return;
		D3D11_TEXTURE2D_DESC desc{};
		a_in.main.texture->GetDesc(&desc);
		const bool debugPass = debugView != kDebugOff && debugView != kDebugDoubleCount;
		if (!specular.Ensure(desc.Width, desc.Height) || (debugPass && !debug.Ensure(desc.Width, desc.Height))) {
			Fail(std::format("could not create the {}x{} pass targets", desc.Width, desc.Height));
			return;
		}
		auto* c = D3D::context;
		PerfOverlay::Scope scope("World", "Deferred lights");
		D3D::StateBackup backup;
		SharedData::BindForCompute();  // CS b4-b6 + b12: SharedData (sun, buffer size), LLF settings, the main camera
		// True PBR variant (BeginFrame set InputTruePBR): ALBEDO / REFLECTANCE / MASKS2 go in as UAVs u3-u5 (never also as SRVs),
		// MASKS at t5
		const bool pbr = (static_cast<std::uint32_t>(lastParams[3] + 0.5f) & kInputTruePBR) != 0;
		ID3D11ShaderResourceView* srvs[15]{ pbr ? nullptr : a_in.albedo, a_in.normalRoughness, pbr ? nullptr : a_in.reflectance,
			pbr ? nullptr : a_in.masks2, a_in.depth };
		if (pbr)
			srvs[kMasksSlot] = D3D::GetTarget(kMasksTarget).srv;
		srvs[8] = a_in.specular;
		srvs[14] = a_in.shadowMask;
		c->CSSetShaderResources(0, static_cast<UINT>(std::size(srvs)), srvs);
		// the views the Lighting PS read this frame (PSGet adds a reference each)
		ID3D11ShaderResourceView* llf[3]{};
		ID3D11ShaderResourceView* contact = nullptr;
		ID3D11ShaderResourceView* erao = nullptr;
		c->PSGetShaderResources(kLLFSlot, 3, llf);
		c->PSGetShaderResources(kContactSlot, 1, &contact);
		c->PSGetShaderResources(kERAOSlot, 1, &erao);
		// LLF contact shadows march SharedData::DepthTexture t17: the view the PS marched (post-Z-prepass copy / Terrain Blending
		// depth, SharedData::Bind); StateBackup restores CS t17
		ID3D11ShaderResourceView* sceneDepth = nullptr;
		c->PSGetShaderResources(kSceneDepthSlot, 1, &sceneDepth);
		if (!sceneDepth && a_in.depth) {  // never march an unbound (all-zero) depth: that would shadow everything
			sceneDepth = a_in.depth;
			sceneDepth->AddRef();
		}
		c->CSSetShaderResources(kSceneDepthSlot, 1, &sceneDepth);
		// phase 3: the LLF local shadow cache (projections t102, slices t103) the Lighting PS shadowed the same lights with
		const bool shadowedPass = (static_cast<std::uint32_t>(lastParams[3] + 0.5f) & kInputShadowedLights) != 0;
		ID3D11ShaderResourceView* localShadow[2]{};
		if (shadowedPass)
			c->PSGetShaderResources(kLocalShadowSlot, 2, localShadow);
		if ((lastInputs & kInputContactShadows) && !contact || (lastInputs & kInputERAO) && !erao || (lastParams[1] > 0.5f && !llf[2]) ||
			(shadowedPass && (!localShadow[0] || !localShadow[1]))) {
			static bool logged = false;
			if (!std::exchange(logged, true))
				logger::warn("[DeferredLights] an input the Lighting PS read is not bound at the pass (contact shadows {}, ER AO {}, LLF grid {}, local "
							 "shadow cache {}): that term is skipped (an owned shadowed light then lights unshadowed); the difference view shows where",
					contact != nullptr, erao != nullptr, llf[2] != nullptr, !shadowedPass || (localShadow[0] && localShadow[1]));
		}
		c->CSSetShaderResources(kLLFSlot, 3, llf);
		if (shadowedPass)
			c->CSSetShaderResources(kLocalShadowSlot, 2, localShadow);
		c->CSSetShaderResources(kContactSlot, 1, &contact);
		c->CSSetShaderResources(kERAOSlot, 1, &erao);
		ID3D11Buffer* lite = SharedData::LiteCB();
		c->CSSetConstantBuffers(13, 1, &lite);
		ID3D11SamplerState* linear = PostProcess::LinearClamp();
		c->CSSetSamplers(0, 1, &linear);
		ID3D11UnorderedAccessView* uavs[6]{ a_in.main.uav, specular.uav.Get(), debugPass ? debug.uav.Get() : nullptr,
			pbr ? D3D::GetTarget(kAlbedoTarget).uav : nullptr, pbr ? D3D::GetTarget(kReflectanceTarget).uav : nullptr,
			pbr ? D3D::GetTarget(kMasks2Target).uav : nullptr };
		c->CSSetUnorderedAccessViews(0, 6, uavs, nullptr);
		c->CSSetShader(cs.Get(), nullptr, 0);
		c->Dispatch((desc.Width + 7) / 8, (desc.Height + 7) / 8, 1);  // numthreads(8, 8, 1)

		ID3D11ShaderResourceView*  nullSrvs[15]{};
		ID3D11UnorderedAccessView* nullUavs[6]{};
		c->CSSetShaderResources(0, static_cast<UINT>(std::size(nullSrvs)), nullSrvs);
		c->CSSetShaderResources(kLLFSlot, 3, nullSrvs);  // outside StateBackup's CS t0-t17
		c->CSSetShaderResources(kContactSlot, 1, nullSrvs);
		c->CSSetShaderResources(kERAOSlot, 1, nullSrvs);
		if (shadowedPass)
			c->CSSetShaderResources(kLocalShadowSlot, 2, nullSrvs);
		c->CSSetUnorderedAccessViews(0, 6, nullUavs, nullptr);
		for (auto* v : { llf[0], llf[1], llf[2], contact, erao, localShadow[0], localShadow[1], sceneDepth })
			if (v)
				v->Release();
		albedoForDebug = a_in.albedo;
		ranThisFrame = true;
		++frames;
	}

	ID3D11ShaderResourceView* SpecularSRV() const { return ranThisFrame ? specular.srv.Get() : nullptr; }

	// ---- after the composite: paint the debug view over the frame ----
	void DebugOut(const D3D::Target& a_main)
	{
		if (!ranThisFrame || debugView == kDebugOff || debugView == kDebugDoubleCount || !debugCs || !a_main.uav || !debug.srv)
			return;
		D3D11_TEXTURE2D_DESC desc{};
		a_main.texture->GetDesc(&desc);
		auto*                c = D3D::context;
		PerfOverlay::Scope   scope("World", "Deferred lights debug");
		D3D::StateBackup     backup;
		SharedData::BindForCompute();
		const bool stats = EnsureStats();
		ID3D11ShaderResourceView* srvs[2]{ debug.srv.Get(), albedoForDebug };
		c->CSSetShaderResources(0, 2, srvs);
		ID3D11Buffer* lite = SharedData::LiteCB();
		c->CSSetConstantBuffers(13, 1, &lite);
		const UINT zeros[4]{};
		if (stats)
			c->ClearUnorderedAccessViewUint(statsUav.Get(), zeros);
		ID3D11UnorderedAccessView* uavs[2]{ a_main.uav, stats ? statsUav.Get() : nullptr };
		c->CSSetUnorderedAccessViews(0, 2, uavs, nullptr);
		c->CSSetShader(debugCs.Get(), nullptr, 0);
		c->Dispatch((desc.Width + 7) / 8, (desc.Height + 7) / 8, 1);
		ID3D11ShaderResourceView*  nullSrvs[2]{};
		ID3D11UnorderedAccessView* nullUavs[2]{};
		c->CSSetShaderResources(0, 2, nullSrvs);
		c->CSSetUnorderedAccessViews(0, 2, nullUavs, nullptr);
		if (stats)
			ReadStats();
	}

private:
	// ---- debug statistics: 8 uints per frame (ERDeferredLightsCS.hlsl LS_DL_DEBUG_OUT Stats), read back 2 frames late ----
	bool EnsureStats()
	{
		if (statsBuf)
			return true;
		D3D11_BUFFER_DESC desc{ kStatsBytes, D3D11_USAGE_DEFAULT, D3D11_BIND_UNORDERED_ACCESS, 0, D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS, 0 };
		D3D11_UNORDERED_ACCESS_VIEW_DESC uavDesc{};
		uavDesc.Format = DXGI_FORMAT_R32_TYPELESS;
		uavDesc.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
		uavDesc.Buffer = { 0, kStatsBytes / 4, D3D11_BUFFER_UAV_FLAG_RAW };
		if (FAILED(D3D::device->CreateBuffer(&desc, nullptr, &statsBuf)) || FAILED(D3D::device->CreateUnorderedAccessView(statsBuf.Get(), &uavDesc, &statsUav))) {
			statsBuf.Reset();
			return false;
		}
		D3D11_BUFFER_DESC stagingDesc{ kStatsBytes, D3D11_USAGE_STAGING, 0, D3D11_CPU_ACCESS_READ, 0, 0 };
		for (auto& s : statsStaging)
			if (FAILED(D3D::device->CreateBuffer(&stagingDesc, nullptr, &s))) {
				statsBuf.Reset();
				statsUav.Reset();
				return false;
			}
		return true;
	}

	void ReadStats()
	{
		auto* c = D3D::context;
		c->CopyResource(statsStaging[statsFrame % 3].Get(), statsBuf.Get());
		++statsFrame;
		if (statsFrame < 3)
			return;
		D3D11_MAPPED_SUBRESOURCE mapped{};
		if (FAILED(c->Map(statsStaging[statsFrame % 3].Get(), 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &mapped)))
			return;  // not ready yet: keep the last text
		std::uint32_t v[kStatsBytes / 4]{};
		std::memcpy(v, mapped.pData, sizeof(v));
		c->Unmap(statsStaging[statsFrame % 3].Get(), 0);
		const double n = v[0] ? static_cast<double>(v[0]) : 1.0;
		switch (debugView) {
		case kDebugEligibility:
			statsText = std::format("Lighting pixels {}, deferred-lit {} ({:.1f} %), partial weight {}; deferred-lit with an owned shadowed light {}, "
									"with a shadowed light kept forward {}", v[0], v[1], 100.0 * v[1] / n, v[3], v[4], v[5]);
			break;
		case kDebugDifference:
			statsText = std::format("compared {} px: mean error {:.2f} ulp, max {:.2f} ulp, {} px >= 4 ulp (R11G11B10 ulp = 1/64 relative)", v[0],
				v[1] / 16.0 / n, v[2] / 16.0, v[3]);
			break;
		case kDebugLightCount:
			statsText = std::format("Lighting pixels {}: light applied twice {}, light missing {}, max count mismatch {}", v[0], v[1], v[3], v[2]);
			break;
		case kDebugHeatMap:
			statsText = std::format("deferred-lit {} px: mean {:.2f} owned point lights, max {}, {} px at the 256 cluster cap; {} px with owned shadowed "
									"lights (mean {:.2f}, max {})", v[0], v[1] / n, v[2], v[3], v[4], v[4] ? static_cast<double>(v[5]) / v[4] : 0.0, v[6]);
			break;
		case kDebugLocalShadow:
			statsText = std::format("compared {} px: mean |cache - mask| {:.3f}, max {:.3f}, {} px above 0.25; {} px lit only by cache-only shadowed lights",
				v[0], v[1] / 255.0 / n, v[2] / 255.0, v[3], v[4]);
			break;
		default:
			statsText.clear();
		}
		if (statsFrame - statsLogged >= 120) {  // about every 2 s while a debug view is on
			statsLogged = statsFrame;
			logger::info("[DeferredLights] {}: {}", kDebugNames[debugView], statsText);
		}
	}

	void SetStatus(const char* a_status)
	{
		if (status != a_status) {
			status = a_status;
			logger::info("[DeferredLights] {}", a_status);
		}
	}

	// ---- pool compile (no render-thread compile, 0.10.5), the composite's pattern (Deferred.cpp ShadersReady) ----
	struct Variant
	{
		bool          linear = false;      // ENABLE_LL: kMAIN holds linear light under Linear Lighting
		bool          floatDepth = false;  // TERRAIN_BLENDING: R32_FLOAT depth view (Reverse-Z mirror), as the composite
		bool          pbr = false;         // LS_DL_PBR (light pass only): Include True PBR
		std::uint32_t generation = 0;      // hot reload
		bool          operator==(const Variant&) const = default;
	};

	bool ShadersReady(bool a_floatDepth)
	{
		const Variant want{ LinearLighting::Active(), a_floatDepth, PbrWanted(), ShaderCompiler::Generation() };
		if (want == ready && cs && debugCs)
			return true;
		if (compiling.load())
			return false;
		if (want == lastFailed) {
			SetStatus("inactive: ERDeferredLightsCS.hlsl failed to compile (see log)");
			return false;
		}
		compiling = true;
		SetStatus("compiling the light pass");
		ShaderCompiler::Enqueue([this, want]() {
			auto compile = [&](bool a_debugOut) -> ComPtr<ID3D11ComputeShader> {
				ShaderCompiler::Request req{ std::filesystem::path("Data") / "Shaders" / "LiteShaders" / "ERDeferredLightsCS.hlsl", "main", "cs_5_0",
					{ { "COMPUTESHADER", "" } } };
				if (want.linear)
					req.defines.emplace_back("ENABLE_LL", "");
				if (want.floatDepth)
					req.defines.emplace_back("TERRAIN_BLENDING", "");
				if (a_debugOut)
					req.defines.emplace_back("LS_DL_DEBUG_OUT", "");
				else if (want.pbr)
					req.defines.emplace_back("LS_DL_PBR", "");
				ComPtr<ID3D11ComputeShader> out;
				auto code = ShaderCompiler::Compile(req);
				if (code && FAILED(D3D::device->CreateComputeShader(code->GetBufferPointer(), code->GetBufferSize(), nullptr, &out)))
					out = nullptr;
				return out;
			};
			auto pass = compile(false);
			auto debugPass = compile(true);
			std::scoped_lock lock(compileLock);
			if (pass && debugPass) {
				pending = std::move(pass);
				pendingDebug = std::move(debugPass);
				logger::info("[DeferredLights] light pass ready (ENABLE_LL {}, float depth {}, True PBR {})", want.linear, want.floatDepth, want.pbr);
			} else {
				pendingFailed = true;
				logger::error("[DeferredLights] ERDeferredLightsCS.hlsl failed to compile (see the compiler log above)");
			}
			pendingVariant = want;
			compiling = false;
		});
		return false;
	}

	// render thread: take a finished compile (the pool never touches cs / debugCs / ready)
	void TakeCompiled()
	{
		std::scoped_lock lock(compileLock);
		if (pending) {
			cs = std::move(pending);
			debugCs = std::move(pendingDebug);
			ready = pendingVariant;
		} else if (pendingFailed) {
			pendingFailed = false;
			lastFailed = pendingVariant;
		}
	}

public:
	// settings: both phases off by default until the user confirms them in game (NOTES-dlight.md)
	bool sun = false;
	bool points = false;
	bool truePBR = false;        // "Include True PBR": off = True PBR stays forward (NOTES-dlight-pbr.md)
	bool shadowed = false;       // "Shadowed lights" (phase 3): off = shadowed lights stay forward (NOTES-dlight-shadows.md)
	int  debugView = kDebugOff;  // not saved: a session starts without a debug view

private:
	bool                 loggedSun = false, loggedPoints = false, loggedTruePBR = false, loggedShadowed = false;
	int                  loggedDebug = kDebugOff;
	bool                 frameActive = false;
	bool                 ranThisFrame = false;
	std::array<float, 4> lastParams{};
	std::uint32_t        lastInputs = 0;
	std::uint64_t        frames = 0;
	const char*          status = "off";
	Scratch              specular{ DXGI_FORMAT_R11G11B10_FLOAT };  // the G-buffer SPECULAR's own format
	Scratch              debug{ DXGI_FORMAT_R16G16B16A16_FLOAT };    // debug payloads (debug views only)
	ID3D11ShaderResourceView* albedoForDebug = nullptr;  // this frame's G-buffer albedo (engine-owned view), debug backdrop
	ComPtr<ID3D11Buffer>              statsBuf;
	ComPtr<ID3D11UnorderedAccessView> statsUav;
	ComPtr<ID3D11Buffer>              statsStaging[3];
	static constexpr UINT             kStatsBytes = 32;  // ERDeferredLightsCS.hlsl Stats: [0..3] per view, [4..7] shadowed-light extras
	std::uint64_t                     statsFrame = 0, statsLogged = 0;
	std::string                       statsText;

	ComPtr<ID3D11ComputeShader> cs, debugCs;
	Variant                     ready{}, lastFailed{ false, false, false, ~0u };
	std::mutex                  compileLock;
	ComPtr<ID3D11ComputeShader> pending, pendingDebug;
	Variant                     pendingVariant{};
	bool                        pendingFailed = false;
	std::atomic<bool>           compiling{ false };
};

namespace
{
	Feature::Registrar<DeferredLightsFeature> reg;
	DeferredLightsFeature& Self() { return Feature::Registrar<DeferredLightsFeature>::instance; }
}

namespace DeferredLights
{
	bool WideMasks2() { return Self().Wanted(); }
	bool GBufferUAVs() { return Self().PbrWanted(); }
	bool CompositeWanted() { return Self().Wanted(); }
	void BeginFrame(bool a_deferredActive, bool a_floatDepth) { Self().BeginFrame(a_deferredActive, a_floatDepth); }
	void Dispatch(const Inputs& a_in) { Self().Dispatch(a_in); }
	ID3D11ShaderResourceView* SpecularSRV() { return Self().SpecularSRV(); }
	void DebugOut(const D3D::Target& a_main) { Self().DebugOut(a_main); }
}
