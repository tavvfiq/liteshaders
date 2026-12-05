// Light Limit Fix: forward port of Community Shaders Features/LightLimitFix (bottled-shaders src/Features/LightLimitFix.cpp,
// LightLimitFix/Common.h), with its Inverse Square Lighting (ISL). Removes the vanilla 4/8 point-light limit per object.
//
// Per frame, in Feature::Prepass (main world, before the first opaque batch - CS Prepass):
//   1. Every active light of the main ShadowSceneNode becomes a LightData (colour in working space, camera-relative
//      position, portal-strict room bits, shadow-mask channel) in a structured buffer (PS t35).
//   2. ClusterBuildingCS builds view-space AABBs for a 64 px x 64 px x 32 log-depth-slice grid; ClusterCullingCS
//      writes each cluster's light list (t36) and offset/count (t37).
// Per draw (BSLightingShader / BSEffectShader / BSWaterShader SetupGeometry, vtable slot 6): PS b3 StrictLightData
// gets the room index of the geometry, the shadow-light mask, and outside the main world (inventory, menus) the
// pass's own point lights; the vanilla point-light constant setup is skipped for replaced Lighting techniques.
// The engine's per-object light lists drop global (non-portal-strict, non-shadow) lights (3 ValidLight call sites):
// the clusters carry them. iMagicLightMaxCount is unlocked. The replica HLSL (LIGHT_LIMIT_FIX) reads all of it.
//
// ISL: LIGH records flagged 1<<14 (inverse square) / 1<<15 (linear colour) get CS's extension data in the
// NiLight's unused ambient colour at creation (CreatePointLight detour); ProcessLight turns it into a physical
// radius/fade, and the BSLight::GetLuminance detour ranks ISL lights by their inverse-square luminance.
//
// Local shadow cache (Bottled "(Experimental) Enable Local Light Shadows", default off, restart to install its hooks):
// Features/LightLimitFixLocalShadows.cpp; while it is active, shadow lights with a cached slice get LocalShadow + their
// slice instead of the engine mask channel (Bottled UpdateLights), and the cache is filled at the start of Prepass.
// Not ported (docs/LLF_PORT.md): particle lights, the light-attach gate, LLF contact shadows (deferred-only in CS),
// light editor overrides, lightning lights (PhysicalSky), Effects11 colour override.
#include "D3D.h"
#include "Profiler.h"
#include "Feature.h"
#include "Hook.h"
#include "Hooks.h"
#include "PostProcess.h"
#include "ShaderCache.h"
#include "ShaderCompiler.h"
#include "SharedData.h"
#include "Features/ERGIVolume.h"
#include "Features/LightLimitFixGI.h"
#include "Features/LightLimitFixLocalShadows.h"
#include "Features/LinearLighting.h"

#include <imgui.h>

#include <numbers>

namespace
{
	// ---- GPU layouts (LightLimitFix/Common.hlsli, LightLimitFix.hlsli, Common/SharedData.hlsli) ----
	enum LightFlags : std::uint32_t
	{
		PortalStrict = 1u << 0,
		Shadow = 1u << 1,  // has an engine shadow-mask channel (shadowMaskIndex)
		Simple = 1u << 2,
		ShadowCaster = 1u << 3,
		LocalShadow = 1u << 4,
		Lightning = 1u << 5,
		GIDynamic = LLFGI::kLightFlagGIDynamic,  // ERGIVolume: moving light (LightLimitFixGI.h); no LLF shader reads it
		Initialised = 1u << 8,
		Disabled = 1u << 9,
		InverseSquare = 1u << 10,
		Linear = 1u << 11,
	};

	struct alignas(16) LightData
	{
		float         color[3]{};
		float         fade = 1.0f;
		float         radius = 0, invRadius = 0, fadeZone = 0, sizeBias = 0;
		float         position[4]{};  // camera-relative (CameraPosAdjust), w unused
		std::uint32_t roomFlags[4]{};
		std::uint32_t lightFlags = 0;
		std::uint32_t shadowMaskIndex = 0;
		std::uint32_t localShadowIndex = 0;
		float         sourceRadius = 0;
	};
	static_assert(sizeof(LightData) == 80, "LightLimitFix/Common.hlsli struct Light");

	struct alignas(16) StrictLightDataCB
	{
		std::uint32_t NumStrictLights = 0;
		std::int32_t  RoomIndex = -1;
		std::uint32_t ShadowBitMask = 0;
		std::uint32_t FirstPerson = 0;
		float         WorldEyePosition[4]{};  // local shadows: the world eye for first-person draws (Bottled UpdateLights)
		LightData     StrictLights[15];
	};
	static_assert(sizeof(StrictLightDataCB) == 1232, "LightLimitFix.hlsli cbuffer StrictLightData (fxc: 32 + 1200)");

	struct ClusterAABB
	{
		float minPoint[4], maxPoint[4];
	};
	struct LightGrid
	{
		std::uint32_t offset, lightCount, pad[2];
	};
	struct alignas(16) LightBuildingCB
	{
		float         LightsNear, LightsFar;
		std::uint32_t pad0[2];
		std::uint32_t ClusterSize[4];
	};
	struct alignas(16) LightCullingCB
	{
		std::uint32_t LightCount;
		std::uint32_t pad[3];
		std::uint32_t ClusterSize[4];
	};

	// FeatureData.lightLimitFixSettings (offset guarded by tools/compile_test.py FEATURE_OFFSETS)
	struct alignas(16) PerFrame
	{
		std::uint32_t EnableLightsVisualisation = 0;
		std::uint32_t LightsVisualisationMode = 0;
		float         pad0[2]{};
		std::uint32_t ClusterSize[4]{};
		std::uint32_t EnableContactShadows = 0;  // LLF contact shadows (Bottled GetCommonBufferData)
		std::uint32_t ContactShadowMaxSteps = 0;
		float         ContactShadowMaxDistance = 0;
		float         ContactShadowLength = 0;
		float         ContactShadowDepthThickness = 0;
		float         ContactShadowStrength = 0;
		std::uint32_t EnableLocalShadows = 0;  // local shadow cache (LightLimitFixLocalShadows.cpp PerFrame, Bottled GetCommonBufferData)
		std::uint32_t LocalShadowSamples = 0;
		float         LocalShadowFilterRadius = 0;
		float         LocalShadowTexelSize = 0;
		std::uint32_t ContactShadowSubSamples = 0;
		float         pad1 = 0;
	};
	static_assert(sizeof(PerFrame) == 80);
	constexpr std::size_t kLLFOffset = 176;

	constexpr std::uint32_t kMaxLights = 1024;          // ClusterCullingCS stages every light in one 16x16x4 group
	constexpr std::uint32_t kClusterMaxLights = 128;    // average index-list budget per cluster
	constexpr std::uint32_t kShadowMaskChannels = 4;

	// ---- ISL (CS LightLimitFix.h constants, LLFCommon) ----
	constexpr float kScale = 0.8f;
	constexpr float kMetresToUnits = 70.0f;
	constexpr float kScaledUnitsSq = kScale * kMetresToUnits * kMetresToUnits;
	constexpr float kFadeZoneBase = 4.5f * kScale * kMetresToUnits;
	constexpr float kDefaultCutoff = 0.05f;
	constexpr float kDefaultShadowCasterCutoff = 0.022f;
	constexpr float kSourceRadiusScale = 0.015f, kMinSourceRadius = 1.5f, kMaxSourceRadius = 30.0f, kMaxLightSourceSize = 4.0f;
	constexpr std::uint32_t kLighInverseSquare = 1u << 14, kLighLinear = 1u << 15;  // TESObjectLIGH DATA flags

	// CS LLFCommon::RuntimeLightDataExt: overlays NiLight's runtime data; ISL lives in the (unused) ambient colour
	struct RuntimeLightDataExt
	{
		std::uint32_t flags;
		float         cutoffOverride;
		RE::FormID    lighFormId;
		RE::NiColor   diffuse;
		float         radius;
		float         pad1C;
		float         size;
		float         fade;
	};
	static_assert(offsetof(RuntimeLightDataExt, diffuse) == 0x0C && offsetof(RuntimeLightDataExt, radius) == 0x18 && offsetof(RuntimeLightDataExt, fade) == 0x24);
	RuntimeLightDataExt* Ext(RE::NiLight* a_light) { return reinterpret_cast<RuntimeLightDataExt*>(&a_light->GetLightRuntimeData()); }

	float CalculateRadius(float a_intensity, bool a_shadowCaster, float a_cutoffOverride, float a_size)
	{
		float cutoff = a_shadowCaster ? kDefaultShadowCasterCutoff : kDefaultCutoff;
		cutoff = a_cutoffOverride == 1.0f ? cutoff : a_cutoffOverride;
		const float radius = std::sqrt(kScaledUnitsSq * ((2 * a_intensity - cutoff * a_size * a_size) / (2 * cutoff)));
		return radius > 0.0f ? radius : 1.0f;  // NaN (negative root) also lands here
	}

	float GetAttenuation(float a_distance, float a_radius, float a_size)
	{
		const float attenuation = kScaledUnitsSq / (a_distance * a_distance + kScaledUnitsSq * a_size * a_size / 2);
		const float fadeZone = std::clamp(kFadeZoneBase / a_radius, 0.0f, 1.0f);
		const float t = std::clamp((a_radius - a_distance) / (a_radius * fadeZone), 0.0f, 1.0f);
		return attenuation * t * t * (3.0f - 2.0f * t);
	}

	RE::NiNode* GetParentRoomNode(RE::NiAVObject* a_object)
	{
		static const auto* roomRtti = REL::Relocation<const RE::NiRTTI*>{ RE::NiRTTI_BSMultiBoundRoom }.get();
		static const auto* portalRtti = REL::Relocation<const RE::NiRTTI*>{ RE::NiRTTI_BSPortalSharedNode }.get();
		for (; a_object; a_object = a_object->parent) {
			const auto* rtti = a_object->GetRTTI();
			if (rtti == roomRtti || rtti == portalRtti)
				return static_cast<RE::NiNode*>(a_object);
		}
		return nullptr;
	}

	RE::ShadowSceneNode* MainShadowSceneNode() { return RE::BSShaderManager::State::GetSingleton().shadowSceneNode[0]; }

	bool InMainWorldAccumulator()
	{
		static REL::Relocation<RE::BSShaderAccumulator**> current{ REL::RelocationID(527650, 414600) };
		auto* accumulator = *current.get();
		return accumulator && accumulator->GetRuntimeData().activeShadowSceneNode == MainShadowSceneNode();
	}

	std::uint32_t ShadowMaskIndex(RE::BSShadowLight* a_light) { return a_light ? a_light->GetRuntimeData().maskIndex : 255u; }

	void TryAssignShadowMask(LightData& a_light, RE::BSShadowLight* a_shadowLight)
	{
		if (const auto mask = ShadowMaskIndex(a_shadowLight); mask < kShadowMaskChannels) {
			a_light.shadowMaskIndex = mask;
			a_light.lightFlags |= Shadow;
		}
	}

	struct Buffer
	{
		ComPtr<ID3D11Buffer>              res;
		ComPtr<ID3D11ShaderResourceView>  srv;
		ComPtr<ID3D11UnorderedAccessView> uav;
	};

	Buffer MakeStructured(UINT a_stride, UINT a_count, bool a_dynamic)
	{
		Buffer b;
		D3D11_BUFFER_DESC desc{ a_stride * a_count, a_dynamic ? D3D11_USAGE_DYNAMIC : D3D11_USAGE_DEFAULT,
			D3D11_BIND_SHADER_RESOURCE | (a_dynamic ? 0u : D3D11_BIND_UNORDERED_ACCESS), a_dynamic ? D3D11_CPU_ACCESS_WRITE : 0u,
			D3D11_RESOURCE_MISC_BUFFER_STRUCTURED, a_stride };
		D3D11_SHADER_RESOURCE_VIEW_DESC srv{};
		srv.Format = DXGI_FORMAT_UNKNOWN;
		srv.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
		srv.Buffer.NumElements = a_count;
		D3D11_UNORDERED_ACCESS_VIEW_DESC uav{};
		uav.Format = DXGI_FORMAT_UNKNOWN;
		uav.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
		uav.Buffer.NumElements = a_count;
		if (FAILED(D3D::device->CreateBuffer(&desc, nullptr, &b.res)) || FAILED(D3D::device->CreateShaderResourceView(b.res.Get(), &srv, &b.srv)) ||
			(!a_dynamic && FAILED(D3D::device->CreateUnorderedAccessView(b.res.Get(), &uav, &b.uav))))
			throw std::runtime_error(std::format("structured buffer {} x {} B creation failed", a_count, a_stride));
		return b;
	}
}

class LightLimitFix final : public Feature
{
public:
	static LightLimitFix& Self() { return Feature::Registrar<LightLimitFix>::instance; }

	std::string_view Id() const override { return "LightLimitFix"; }
	std::string_view DisplayName() const override { return "Light Limit Fix"; }

	struct Settings
	{
		bool  EnableLightsVisualisation = false;
		int   LightsVisualisationMode = 0;
		float LightSourceSize = 1.0f;
		// contact shadows (Bottled LightLimitFix.h Settings defaults): short screen-space shadows toward every point light
		bool          EnableContactShadows = false;
		std::uint32_t ContactShadowMaxSteps = 4;
		float         ContactShadowMaxDistance = 1024.0f;
		float         ContactShadowLength = 8.0f;
		float         ContactShadowDepthThickness = 16.0f;
		float         ContactShadowStrength = 1.0f;
		std::uint32_t ContactShadowSubSamples = 1;
	} settings;

	void LoadSettings(const nlohmann::json& a_j) override
	{
		auto& s = settings;
		s.EnableLightsVisualisation = a_j.value("EnableLightsVisualisation", s.EnableLightsVisualisation);
		s.LightsVisualisationMode = a_j.value("LightsVisualisationMode", s.LightsVisualisationMode);
		s.LightSourceSize = a_j.value("LightSourceSize", s.LightSourceSize);
		s.EnableContactShadows = a_j.value("EnableContactShadows", s.EnableContactShadows);
		s.ContactShadowMaxSteps = a_j.value("ContactShadowMaxSteps", s.ContactShadowMaxSteps);
		s.ContactShadowMaxDistance = a_j.value("ContactShadowMaxDistance", s.ContactShadowMaxDistance);
		s.ContactShadowLength = a_j.value("ContactShadowLength", s.ContactShadowLength);
		s.ContactShadowDepthThickness = a_j.value("ContactShadowDepthThickness", s.ContactShadowDepthThickness);
		s.ContactShadowStrength = a_j.value("ContactShadowStrength", s.ContactShadowStrength);
		s.ContactShadowSubSamples = a_j.value("ContactShadowSubSamples", s.ContactShadowSubSamples);
		LLFLocalShadows::Load(a_j);
	}

	void SaveSettings(nlohmann::json& a_j) const override
	{
		a_j["EnableLightsVisualisation"] = settings.EnableLightsVisualisation;
		a_j["LightsVisualisationMode"] = settings.LightsVisualisationMode;
		a_j["LightSourceSize"] = settings.LightSourceSize;
		a_j["EnableContactShadows"] = settings.EnableContactShadows;
		a_j["ContactShadowMaxSteps"] = settings.ContactShadowMaxSteps;
		a_j["ContactShadowMaxDistance"] = settings.ContactShadowMaxDistance;
		a_j["ContactShadowLength"] = settings.ContactShadowLength;
		a_j["ContactShadowDepthThickness"] = settings.ContactShadowDepthThickness;
		a_j["ContactShadowStrength"] = settings.ContactShadowStrength;
		a_j["ContactShadowSubSamples"] = settings.ContactShadowSubSamples;
		LLFLocalShadows::Save(a_j);
	}

	void Sanitize() override
	{
		auto& s = settings;
		s.LightsVisualisationMode = std::clamp(s.LightsVisualisationMode, 0, 3);
		s.LightSourceSize = std::isfinite(s.LightSourceSize) ? std::clamp(s.LightSourceSize, 0.0f, kMaxLightSourceSize) : 1.0f;
		// Bottled GetCommonBufferData clamps
		const auto clampF = [](float v, float lo, float hi) { return std::isfinite(v) ? std::clamp(v, lo, hi) : lo; };
		s.ContactShadowMaxSteps = std::clamp<std::uint32_t>(s.ContactShadowMaxSteps, 1u, 32u);
		s.ContactShadowMaxDistance = clampF(s.ContactShadowMaxDistance, 64.0f, 8192.0f);
		s.ContactShadowLength = clampF(s.ContactShadowLength, 1.0f, 256.0f);
		s.ContactShadowDepthThickness = clampF(s.ContactShadowDepthThickness, 1.0f, 128.0f);
		s.ContactShadowStrength = clampF(s.ContactShadowStrength, 0.0f, 1.0f);
		s.ContactShadowSubSamples = s.ContactShadowSubSamples >= 4 ? 4u : (s.ContactShadowSubSamples >= 2 ? 2u : 1u);
		LLFLocalShadows::Sanitize();
	}

	void DrawSettings() override
	{
		auto& s = settings;
		if (ImGui::Button("Reset to defaults"))
			s = Settings{};
		ImGui::TextWrapped("Removes the vanilla per-object point-light limit: lights are culled into screen clusters and every "
						   "replaced shader reads all lights of its cluster (Community Shaders port, includes Inverse Square Lighting). "
						   "Needs Lighting replacement.");
		ImGui::Text("Status: %s | %u clustered lights", Active() ? "active" : (hooksInstalled ? "inactive (feature or Lighting replacement off)" : "hooks not installed"), lightCount);
		ImGui::SliderFloat("Light source size", &s.LightSourceSize, 0.0f, kMaxLightSourceSize, "%.2f", ImGuiSliderFlags_AlwaysClamp);
		if (ImGui::IsItemHovered())
			ImGui::SetTooltip("Gives local lights a physical size, so highlights on polished and wet surfaces have a shape. 0 = off.");
		ImGui::Checkbox("Lights visualisation (debug)", &s.EnableLightsVisualisation);
		const char* modes[] = { "Light limit", "Strict lights count", "Clustered lights count", "Shadow mask" };
		ImGui::Combo("Visualisation mode", &s.LightsVisualisationMode, modes, 4);
		LLFLocalShadows::DrawSettings();

		// Bottled LightLimitFix::DrawSettings "Contact Shadows" (no restart here: the define change recompiles the shaders)
		ImGui::SeparatorText("Contact Shadows");
		ImGui::Checkbox("Enable contact shadows", &s.EnableContactShadows);
		if (ImGui::IsItemHovered())
			ImGui::SetTooltip("Short screen-space shadows traced toward every point light.\nThey add the contact detail shadow maps miss and give lights "
							  "without a shadow map a shadow of their own.\nNeeds Deferred rendering (Bottled: DEFERRED only).");
		if (s.EnableContactShadows) {
			int steps = static_cast<int>(s.ContactShadowMaxSteps);
			if (ImGui::SliderInt("Max steps", &steps, 1, 32, "%d", ImGuiSliderFlags_AlwaysClamp))
				s.ContactShadowMaxSteps = static_cast<std::uint32_t>(steps);
			if (ImGui::IsItemHovered())
				ImGui::SetTooltip("Samples per light for surfaces near the camera. Above four, rays that never approach an occluder are rejected early.");
			ImGui::SliderFloat("Max distance", &s.ContactShadowMaxDistance, 64.0f, 8192.0f, "%.0f", ImGuiSliderFlags_AlwaysClamp);
			if (ImGui::IsItemHovered())
				ImGui::SetTooltip("Distance from the camera at which contact shadows fade out completely.");
			ImGui::SliderFloat("Length", &s.ContactShadowLength, 1.0f, 256.0f, "%.1f", ImGuiSliderFlags_AlwaysClamp | ImGuiSliderFlags_Logarithmic);
			if (ImGui::IsItemHovered())
				ImGui::SetTooltip("Length of the ray traced toward each light near the camera; farther away it grows with distance.");
			ImGui::SliderFloat("Thickness", &s.ContactShadowDepthThickness, 1.0f, 128.0f, "%.1f", ImGuiSliderFlags_AlwaysClamp | ImGuiSliderFlags_Logarithmic);
			if (ImGui::IsItemHovered())
				ImGui::SetTooltip("Assumed thickness of every surface. Rays passing further behind a surface go around it.");
			ImGui::SliderFloat("Strength", &s.ContactShadowStrength, 0.0f, 1.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
			const char* quality[] = { "1x", "2x", "4x" };
			int q = s.ContactShadowSubSamples >= 4 ? 2 : (s.ContactShadowSubSamples >= 2 ? 1 : 0);
			if (ImGui::Combo("Edge quality", &q, quality, 3))
				s.ContactShadowSubSamples = q == 0 ? 1u : (q == 1 ? 2u : 4u);
			if (ImGui::IsItemHovered())
				ImGui::SetTooltip("Rays per pixel from different sub-pixel positions: softer edges, costs that many marches where a ray can hit.");
		}
	}

	void ShaderDefines(std::vector<std::pair<std::string, std::string>>& a_out) const override
	{
		a_out.emplace_back("LIGHT_LIMIT_FIX", "");
		if (settings.EnableLightsVisualisation)
			a_out.emplace_back("LLFDEBUG", "");
		if (settings.EnableContactShadows)
			a_out.emplace_back("LLF_CONTACT_SHADOWS", "");  // Bottled ShaderCache.cpp:233 (Lighting.hlsl DEFERRED light loop)
	}

	bool UsesPrepass() const override { return true; }

	void OnResize() override { DropResources(); }

	// b3 stays bound from device creation on: UI 3D scenes (inventory, main menu) draw before any main-world Prepass
	void SetupResources() override
	{
		if (!strictCB.Get())
			strictCB.Create(D3D::device);
		SharedData::SetLLFResources({}, strictCB.Get());
	}

	void WriteFeatureData()
	{
		PerFrame data{};
		data.EnableLightsVisualisation = settings.EnableLightsVisualisation;
		data.LightsVisualisationMode = static_cast<std::uint32_t>(settings.LightsVisualisationMode);
		std::copy_n(clusterSize, 3, data.ClusterSize);
		const auto& s = settings;
		data.EnableContactShadows = s.EnableContactShadows ? 1u : 0u;  // also read by the deferred light pass (runtime branch)
		data.ContactShadowMaxSteps = s.ContactShadowMaxSteps;
		data.ContactShadowMaxDistance = s.ContactShadowMaxDistance;
		data.ContactShadowLength = s.ContactShadowLength;
		data.ContactShadowDepthThickness = s.ContactShadowDepthThickness;
		data.ContactShadowStrength = s.ContactShadowStrength;
		data.ContactShadowSubSamples = s.ContactShadowSubSamples;
		const auto local = LLFLocalShadows::PerFrame();
		data.EnableLocalShadows = local.enable;
		data.LocalShadowSamples = local.samples;
		data.LocalShadowFilterRadius = local.filterRadius;
		data.LocalShadowTexelSize = local.texelSize;
		SharedData::SetFeatureData(kLLFOffset, &data, sizeof(data));
	}

	void FrameBoundary() override
	{
		WriteFeatureData();
		if (enabled)
			PollShaders();  // review LIGHT-1: compile from the main menu on, not in the first world frame
		if (!enabled) {
			DropResources();
			LLFLocalShadows::Release();  // Prepass (which releases it when disabled) no longer runs
		} else if (Active())
			UnlockMagicLights();
	}

	void FailedFrameBoundary() override { LLFLocalShadows::Release(); }

	// perf overlay: this frame's light list (the shadow-light counts explain single-frame dark flickers)
	void DrawOverlayStats() override
	{
		const auto& c = counts;
		ImGui::Text("LLF: %u lights, %u shadow casters (%u cached, %u masked, %u unshadowed omni, %u spots dropped, %u stale masks), %u rooms%s, eye %s",
			lightCount, c.casters, c.cached, c.masked, c.unshadowed, c.dropped, c.stale, static_cast<std::uint32_t>(roomNodes.size()),
			roomNodes.empty() ? " (no room filter)" : " (portal-strict lights forward)", c.eyeFromSnapshot ? "snapshot" : "FALLBACK");
		if (const auto local = LLFLocalShadows::Stats(); !local.empty())
			ImGui::TextUnformatted(local.c_str());
	}

	// DebugQuery "llf": this frame's light-list counts (same numbers as the perf overlay)
	std::string DebugLine() const
	{
		const auto& c = counts;
		return std::format("  lights {} | casters {} cached {} masked {} unshadowed-omni {} spots-dropped {} stale-masks {} | eye {}\n",
			lightCount, c.casters, c.cached, c.masked, c.unshadowed, c.dropped, c.stale, c.eyeFromSnapshot ? "snapshot" : "FALLBACK");
	}

	void Prepass() override
	{
		if (!EnsureResources())  // throws -> Fail (drops LIGHT_LIMIT_FIX with a shader-cache clear)
			return;              // cluster shaders still compiling (first load on a cold cache): no light list yet
		UpdateEye();
		LLFLocalShadows::Prepass(eyePosition);  // Bottled EarlyPrepass: this frame's shadow maps into the cache, before the light list
		WriteFeatureData();  // this frame's ClusterSize (first frame after enable / resize would index with stale dims) + cache texel size
		UpdateLights();
		UpdateStructure();
		SharedData::SetLLFResources({ lights.srv.Get(), lightIndexList.srv.Get(), lightGrid.srv.Get() }, strictCB.Get());
	}

	void InstallHooks() override;

	// LLF changes engine behaviour (light lists, point-light constants) only while its shaders actually draw
	bool Active() const { return Running() && ShaderCache::Enabled(RE::BSShader::Type::Lighting); }
	// its shaders may draw (LIGHT_LIMIT_FIX compiled in): keep the per-draw strict buffer current
	bool Running() const { return hooksInstalled && enabled && !failed; }

	// ---- per-draw strict light data (CS BSLightingShader_SetupGeometry_Before / ...ConstantPointLights / _After) ----
	void SetupGeometryBefore(RE::BSRenderPass* a_pass)
	{
		strict.NumStrictLights = 0;
		strict.ShadowBitMask = 0;
		strict.FirstPerson = LLFLocalShadows::FirstPersonPass() ? 1u : 0u;  // Bottled SetupGeometry_Before :434 (local shadow eye)
		strict.RoomIndex = -1;
		if (!roomNodes.empty() && a_pass) {
			if (auto* room = GetParentRoomNode(a_pass->geometry))
				if (const auto it = roomNodes.find(room); it != roomNodes.end())
					strict.RoomIndex = it->second;
		}
	}

	void SetupStrictLights(RE::BSRenderPass* a_pass)
	{
		const bool inWorld = InMainWorldAccumulator();
		const std::uint32_t count = inWorld || a_pass->numLights == 0 ? 0u : std::min<std::uint32_t>(a_pass->numLights - 1u, 15u);
		std::uint32_t written = 0;
		for (std::uint32_t i = 0; i < count; ++i) {
			auto* bsLight = a_pass->sceneLights[i + 1];
			auto* niLight = bsLight ? bsLight->light.get() : nullptr;
			if (!niLight)
				continue;
			auto light = ProcessLight(bsLight, niLight);
			light.lightFlags &= ~(Shadow | ShadowCaster | LocalShadow);
			light.fade *= bsLight->lodDimmer;
			SetLightPosition(light, niLight->world.translate, inWorld);
			if (i < a_pass->numShadowLights) {
				light.lightFlags |= ShadowCaster;
				TryAssignShadowMask(light, static_cast<RE::BSShadowLight*>(bsLight));
			}
			strict.StrictLights[written++] = light;
		}
		strict.NumStrictLights = written;
		for (std::uint32_t i = 0; i < a_pass->numShadowLights && i + 1u < a_pass->numLights; ++i) {
			if (auto* bsLight = a_pass->sceneLights[i + 1])
				if (const auto mask = ShadowMaskIndex(static_cast<RE::BSShadowLight*>(bsLight)); mask < kShadowMaskChannels)
					strict.ShadowBitMask |= 1u << mask;
		}
	}

	void SetupGeometryAfter()
	{
		if (!strictCB.Get())
			return;
		// upload only what the shader reads (header + used lights) when it changed
		const std::size_t bytes = offsetof(StrictLightDataCB, StrictLights) + strict.NumStrictLights * sizeof(LightData);
		if (!strictValid || std::memcmp(&strict, &uploaded, bytes) != 0) {
			std::memcpy(&uploaded, &strict, bytes);
			strictValid = true;
			strictCB.Update(D3D::context, strict);
		}
	}

	// ---- ISL (CS SetExtLightData / ProcessLight / BSLight_GetLuminance) ----
	static void SetExtLightData(RE::NiLight* a_light, const RE::TESObjectLIGH* a_ligh)
	{
		auto* ext = Ext(a_light);
		const auto flags = a_ligh->data.flags.underlying();
		ext->flags = Initialised;
		if (flags & kLighInverseSquare)
			ext->flags |= InverseSquare;
		if (flags & kLighLinear)
			ext->flags |= Linear;
		ext->cutoffOverride = std::clamp(a_ligh->data.fallofExponent, 0.01f, 1.0f);
		ext->lighFormId = a_ligh->formID;
		const float size = a_ligh->data.fov >= 50.0f ? std::numbers::sqrt2_v<float> : a_ligh->data.fov;
		ext->size = std::clamp(size, 0.01f, 50.0f);
	}

	float LuminanceISL(RE::BSLight* a_light, RE::NiPoint3* a_target, RE::NiLight* a_ref, bool& a_handled) const
	{
		a_handled = false;
		auto* niLight = a_light->light.get();
		if (!niLight || !Active())
			return 0.0f;
		auto* ext = Ext(niLight);
		a_handled = true;
		if (a_ref == niLight || (ext->flags & Disabled))
			return 0.0f;
		if (!a_light->pointLight || !(ext->flags & InverseSquare)) {
			a_handled = false;
			return 0.0f;
		}
		const float attenuation = GetAttenuation(niLight->world.translate.GetDistance(*a_target), ext->radius, ext->size);
		const float luminance = (ext->diffuse.red + ext->diffuse.green + ext->diffuse.blue) * ext->fade * 4 * attenuation * (1.0f / 3.0f);
		a_light->luminance = luminance;
		return luminance;
	}

	bool hooksInstalled = false;

private:
	LightData ProcessLight(RE::BSLight* a_bsLight, RE::NiLight* a_niLight)
	{
		auto* ext = Ext(a_niLight);
		if (!(ext->flags & Initialised))
			ext->flags = Initialised;  // created before the hook / not by CreatePointLight: regular light (CS logs it)

		LightData light{};
		light.lightFlags = ext->flags;
		// ISL "linear" lights carry a linear colour already; the rest convert like every engine light colour
		const auto color = LinearLighting::LightColor(a_niLight);  // skips conversion for ISL "linear" lights
		light.color[0] = color.red;
		light.color[1] = color.green;
		light.color[2] = color.blue;
		light.radius = ext->radius;
		light.fade = ext->fade;
		if (a_bsLight->pointLight && (ext->flags & InverseSquare)) {
			light.fade *= 4;
			light.radius = CalculateRadius(light.fade, a_bsLight->IsShadowLight(), ext->cutoffOverride, ext->size);
			ext->radius = light.radius;
			light.fadeZone = 1.0f / (light.radius * std::clamp(kFadeZoneBase / light.radius, 0.0f, 1.0f));
			light.sizeBias = kScaledUnitsSq * ext->size * ext->size * 0.5f;
		}
		light.invRadius = light.radius > 0.0f ? 1.0f / light.radius : 0.0f;
		light.sourceRadius = std::clamp(light.radius * kSourceRadiusScale, kMinSourceRadius, kMaxSourceRadius) * settings.LightSourceSize;
		return light;
	}

	void SetLightPosition(LightData& a_light, const RE::NiPoint3& a_world, bool a_cached)
	{
		const auto eye = a_cached ? eyePosition : RE::BSGraphics::RendererShadowState::GetSingleton()->GetRuntimeData().posAdjust.getEye();
		a_light.position[0] = a_world.x - eye.x;
		a_light.position[1] = a_world.y - eye.y;
		a_light.position[2] = a_world.z - eye.z;
	}

	// this frame's camera (Bottled UpdateLights: frameBufferCached CameraPosAdjust); the cache rebases its projections on it
	void UpdateEye()
	{
		float posAdjust[4];
		counts = {};
		counts.eyeFromSnapshot = SharedData::PerFrameSnapshot(640, posAdjust, sizeof(posAdjust));  // FrameBuffer CameraPosAdjust (c40)
		eyePosition = counts.eyeFromSnapshot ? RE::NiPoint3{ posAdjust[0], posAdjust[1], posAdjust[2] }
		                                     : RE::BSGraphics::RendererShadowState::GetSingleton()->GetRuntimeData().posAdjust.getEye();
		if (LLFLocalShadows::Enabled()) {  // Bottled UpdateLights :737-738
			strict.WorldEyePosition[0] = eyePosition.x;
			strict.WorldEyePosition[1] = eyePosition.y;
			strict.WorldEyePosition[2] = eyePosition.z;
		}
	}

	// CS UpdateLights (no particle / lightning lights); local shadow cache branch: Bottled LightLimitFix.cpp:767-808
	void UpdateLights()
	{
		lightsData.clear();
		roomNodes.clear();
		giWorld.clear();
		++giFrame;
		auto* ssn = MainShadowSceneNode();
		const bool gi = ERGIVolume::Wanted();  // GI inputs (motion tracking, room boxes) cost per light: only for ER GI
		const auto addRoom = [&](RE::NiNode* a_node, LightData& a_light) {
			if (!a_node)
				return;
			auto [it, added] = roomNodes.try_emplace(a_node, static_cast<std::uint32_t>(roomNodes.size()));
			if (it->second < 128)  // 4 x 32 room bits (CS uint128_t)
				a_light.roomFlags[it->second / 32] |= 1u << (it->second % 32);
		};
		const auto addLight = [&](RE::BSLight* a_bsLight) {
			auto* niLight = a_bsLight ? a_bsLight->light.get() : nullptr;
			if (!niLight || niLight->GetFlags().any(RE::NiAVObject::Flag::kHidden) || lightsData.size() >= kMaxLights)
				return;
			auto light = ProcessLight(a_bsLight, niLight);
			light.lightFlags &= ~(Shadow | ShadowCaster | LocalShadow);
			const bool cache = LLFLocalShadows::CacheActive();
			// a shadow light's lodDimmer is zeroed past the shadow distance, which would drop demoted lights: with the cache,
			// the light LOD fade instead (Bottled :767-773)
			if (cache && a_bsLight->IsShadowLight()) {
				const float radius = niLight->GetLightRuntimeData().radius.x;
				light.fade *= LLFLocalShadows::LightLODDimmer(niLight->world.translate.GetSquaredDistance(eyePosition) - radius * radius);
			} else
				light.fade *= a_bsLight->lodDimmer;
			if (a_bsLight->portalStrict || !a_bsLight->portalGraph) {  // not a global light: limited to its rooms
				for (auto* room : a_bsLight->rooms)
					addRoom(room, light);
				for (auto* portal : a_bsLight->portals)
					if (portal)
						addRoom(portal->portalSharedNode.get(), light);
				light.lightFlags |= PortalStrict;
			}
			if (a_bsLight->IsShadowLight()) {
				auto* shadowLight = static_cast<RE::BSShadowLight*>(a_bsLight);
				light.lightFlags |= ShadowCaster;
				++counts.casters;
				// Bottled IsShadowMapRendered: RemoveLight leaves maskIndex set, so a re-added light keeps a stale channel
				// (its shadow then reads another light's mask: black frames). Trust the channel only while the light is
				// in this frame's shadow accumulation.
				const bool    rendered = LLFLocalShadows::IsShadowMapRendered(ssn, shadowLight);
				std::uint32_t slice = 0;
				float         spotFadeIn = 1.0f;
				if (cache && LLFLocalShadows::Slice(shadowLight, slice, spotFadeIn)) {
					// cached slice (Bottled :796-801): LocalShadow, no mask channel; spots fade in whole
					light.localShadowIndex = slice;
					light.lightFlags |= LocalShadow;
					light.fade *= spotFadeIn;
					// LiteShaders, deferred lights "local shadow" debug view only: the engine mask channel when the engine also
					// rendered this light this frame, else 255. Every shader reads shadowLightIndex only under the Shadow flag,
					// which a cached light never has (Bottled leaves 0 here)
					light.shadowMaskIndex = rendered ? ShadowMaskIndex(shadowLight) : 255u;
					++counts.cached;
				} else if (rendered)
					TryAssignShadowMask(light, shadowLight);  // no slice (cache off / full / not copied yet): the engine mask
				else if (ShadowMaskIndex(shadowLight) < kShadowMaskChannels)
					++counts.stale;
				if (light.lightFlags & LocalShadow) {
					// shadowed from the cache
				} else if (light.lightFlags & Shadow) {
					++counts.masked;
				} else if (shadowLight->GetIsFrustumLight()) {
					++counts.dropped;
					return;  // a spot light without a mask would light its whole cone unshadowed (CS drops it)
				} else {
					// omni caster the engine gave no shadow map this frame (shadow budget): light it unshadowed for the
					// frame instead of dropping it (dropping = the lit area goes black for a frame; Bottled does the
					// same with its local shadow cache, :806-808)
					++counts.unshadowed;
				}
			}
			SetLightPosition(light, niLight->world.translate, true);
			if (gi && IsGIDynamic(a_bsLight, niLight))
				light.lightFlags |= GIDynamic;
			if ((light.color[0] + light.color[1] + light.color[2]) * light.fade > 1e-4f && light.radius > 1e-4f) {
				lightsData.push_back(light);
				giWorld.push_back(niLight->world.translate);
			}
		};
		if (ssn) {
			for (auto& e : ssn->GetRuntimeData().activeLights)
				addLight(e.get());
			for (auto& e : ssn->GetRuntimeData().activeShadowLights)
				addLight(e.get());
		}

		// No room this frame (exteriors: no light has a portal graph, so none has rooms): SetupGeometryBefore leaves
		// RoomIndex -1 on every draw and IsLightIgnored never filters a PortalStrict light. The flag then changes nothing
		// in forward; clearing it lets the deferred light pass own these lights (ERDeferredLights.hlsli OwnsLight).
		// Frames with rooms (interiors with room markers) keep it: the room filter is per draw, the pass is per pixel.
		if (roomNodes.empty())
			for (auto& l : lightsData)
				l.lightFlags &= ~PortalStrict;
		if (gi)
			UpdateGI();
		else {
			giLights.clear();
			giRooms.clear();
			giMotion.clear();
		}

		lightCount = static_cast<std::uint32_t>(lightsData.size());
		D3D11_MAPPED_SUBRESOURCE mapped{};
		if (lightCount && SUCCEEDED(D3D::context->Map(lights.res.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) {
			std::memcpy(mapped.pData, lightsData.data(), sizeof(LightData) * lightCount);
			D3D::context->Unmap(lights.res.Get(), 0);
		}
	}

	// CS UpdateStructure
	void UpdateStructure()
	{
		auto* c = D3D::context;
		SharedData::SetLLFResources({}, strictCB.Get());  // t36/t37 are written as UAVs below
		SharedData::BindForCompute();                     // b12 = engine PerFrame (main camera at the world start)

		static auto* cameraNear = reinterpret_cast<float*>(REL::RelocationID(517032, 403540).address() + 0x40);
		static auto* cameraFar = reinterpret_cast<float*>(REL::RelocationID(517032, 403540).address() + 0x44);

		LightBuildingCB build{};
		build.LightsNear = *cameraNear;
		build.LightsFar = *cameraFar;
		std::copy_n(clusterSize, 3, build.ClusterSize);
		buildCB.Update(c, build);
		ID3D11Buffer* cb = buildCB.Get();
		c->CSSetConstantBuffers(0, 1, &cb);
		ID3D11UnorderedAccessView* clusterUav = clusters.uav.Get();
		c->CSSetUnorderedAccessViews(0, 1, &clusterUav, nullptr);
		c->CSSetShader(shaders[kBuild].Get(), nullptr, 0);
		c->Dispatch((clusterSize[0] * clusterSize[1] * clusterSize[2] + 63) / 64, 1, 1);
		ID3D11UnorderedAccessView* nullUav = nullptr;
		c->CSSetUnorderedAccessViews(0, 1, &nullUav, nullptr);

		LightCullingCB cull{};
		cull.LightCount = lightCount;
		std::copy_n(clusterSize, 3, cull.ClusterSize);
		cullCB.Update(c, cull);
		const UINT zero[4]{};
		c->ClearUnorderedAccessViewUint(lightIndexCounter.uav.Get(), zero);
		cb = cullCB.Get();
		c->CSSetConstantBuffers(0, 1, &cb);
		ID3D11ShaderResourceView* srvs[] = { clusters.srv.Get(), lights.srv.Get() };
		c->CSSetShaderResources(0, 2, srvs);
		ID3D11UnorderedAccessView* uavs[] = { lightIndexCounter.uav.Get(), lightIndexList.uav.Get(), lightGrid.uav.Get() };
		c->CSSetUnorderedAccessViews(0, 3, uavs, nullptr);
		c->CSSetShader(shaders[kCull].Get(), nullptr, 0);
		c->Dispatch((clusterSize[0] + 15) / 16, (clusterSize[1] + 15) / 16, (clusterSize[2] + 3) / 4);

		ID3D11ShaderResourceView*  nullSrvs[2]{};
		ID3D11UnorderedAccessView* nullUavs[3]{};
		ID3D11Buffer*              nullCb = nullptr;
		c->CSSetShader(nullptr, nullptr, 0);
		c->CSSetConstantBuffers(0, 1, &nullCb);
		c->CSSetShaderResources(0, 2, nullSrvs);
		c->CSSetUnorderedAccessViews(0, 3, nullUavs, nullptr);
	}

	bool EnsureResources()
	{
		auto* gs = RE::BSGraphics::State::GetSingleton();
		const std::uint32_t w = gs && gs->screenWidth ? gs->screenWidth : D3D::width;
		const std::uint32_t h = gs && gs->screenHeight ? gs->screenHeight : D3D::height;
		const std::uint32_t size[3] = { (w + 63) / 64, (h + 63) / 64, 32 };
		if (!lights.res || !std::equal(size, size + 3, clusterSize)) {
			DropResources();
			std::copy_n(size, 3, clusterSize);
			const UINT clusterCount = size[0] * size[1] * size[2];
			clusters = MakeStructured(sizeof(ClusterAABB), clusterCount, false);
			lightIndexCounter = MakeStructured(sizeof(std::uint32_t), 1, false);
			lightIndexList = MakeStructured(sizeof(std::uint32_t), clusterCount * kClusterMaxLights, false);
			lightGrid = MakeStructured(sizeof(LightGrid), clusterCount, false);
			lights = MakeStructured(sizeof(LightData), kMaxLights, true);
			logger::info("[{}] clusters {}x{}x{} for {}x{}", Id(), size[0], size[1], size[2], w, h);
		}
		if (!buildCB.Get())
			buildCB.Create(D3D::device);
		if (!cullCB.Get())
			cullCB.Create(D3D::device);
		if (!strictCB.Get())
			strictCB.Create(D3D::device);
		if (!buildCB.Get() || !cullCB.Get() || !strictCB.Get())
			throw std::runtime_error("constant buffer creation failed");
		switch (PollShaders()) {
		case PostProcess::AsyncComputeSet::State::kFailed:
			if (shaders.empty())
				throw std::runtime_error("cluster compute shaders failed to compile (see log)");
			break;  // hot reload with a broken edit: the previous set stays
		case PostProcess::AsyncComputeSet::State::kCompiling:
			return !shaders.empty();  // hot reload: the previous set meanwhile
		default:
			break;
		}
		return true;
	}

	// cluster build + cull, compiled on the pool (review LIGHT-1); the variant: the shader-file generation
	PostProcess::AsyncComputeSet::State PollShaders()
	{
		return compileSet.Poll(ShaderCompiler::Generation(), [] {
			const auto dir = std::filesystem::path("Data") / "Shaders" / "LightLimitFix";
			return std::vector<ShaderCompiler::Request>{ { dir / "ClusterBuildingCS.hlsl", "main", "cs_5_0", {} },
				{ dir / "ClusterCullingCS.hlsl", "main", "cs_5_0", {} } };
		}, shaders);
	}

	void DropResources()
	{
		SharedData::SetLLFResources({}, strictCB.Get());  // b3 is not resolution-dependent: keep it bound
		clusters = lightIndexCounter = lightIndexList = lightGrid = lights = {};
		std::fill_n(clusterSize, 3, 0u);
		strictValid = false;
	}

	// CS DataLoaded: the engine's magic-light cap would hide light spells LLF can now draw. Re-applied whenever the
	// value changes (plugins load GMSTs after the first frames). shortcut: not restored when LLF is turned off.
	void UnlockMagicLights()
	{
		if (!magicLightSetting)
			if (auto* gmst = RE::GameSettingCollection::GetSingleton())
				magicLightSetting = gmst->GetSetting("iMagicLightMaxCount");
		if (magicLightSetting && magicLightSetting->data.i != std::numeric_limits<std::int32_t>::max()) {
			magicLightSetting->data.i = std::numeric_limits<std::int32_t>::max();
			logger::info("[{}] unlocked iMagicLightMaxCount", Id());
		}
	}

	Buffer                                       clusters, lightIndexCounter, lightIndexList, lightGrid, lights;
	PostProcess::ConstantBuffer<LightBuildingCB> buildCB;
	PostProcess::ConstantBuffer<LightCullingCB>  cullCB;
	PostProcess::ConstantBuffer<StrictLightDataCB> strictCB;
	enum : std::size_t
	{
		kBuild,
		kCull
	};
	PostProcess::AsyncComputeSet             compileSet;  // review LIGHT-1: compiled on the pool
	std::vector<ComPtr<ID3D11ComputeShader>> shaders;     // kBuild, kCull
	std::uint32_t                                clusterSize[3]{};
	std::uint32_t                                lightCount = 0;
	struct Counts
	{
		std::uint32_t casters = 0, cached = 0, masked = 0, unshadowed = 0, dropped = 0, stale = 0;
		bool          eyeFromSnapshot = false;
	} counts;
	RE::NiPoint3                                 eyePosition{};
	std::vector<LightData>                       lightsData;
	std::unordered_map<RE::NiNode*, std::uint32_t> roomNodes;

public:
	// ---- ER GI Volume inputs (LightLimitFixGI.h), rebuilt every UpdateLights ----
	std::vector<LLFGI::GILight> giLights;
	std::vector<LLFGI::GIRoom>  giRooms;
	bool                        giRoomsVerified = true;
	std::uint32_t               giRoomsDropped = 0;

private:
	struct GIMotion
	{
		RE::NiPoint3  anchor;  // where the light last settled; flicker jitter around it is not movement
		std::uint64_t lastMove = 0;
		std::uint64_t lastSeen = 0;
		bool          moved = false;
	};
	static constexpr std::uint64_t kGIDynamicHoldFrames = 30;     // tools/test_er_gi_rooms.py DYNAMIC_HOLD_FRAMES
	static constexpr float         kGIDynamicAnchorDist = 32.0f;  // tools/test_er_gi_rooms.py DYNAMIC_ANCHOR_DIST
	std::vector<RE::NiPoint3>                              giWorld;  // world position per lightsData entry
	std::unordered_map<const RE::BSLight*, GIMotion>       giMotion;
	std::uint64_t                                          giFrame = 0;
	bool                                                   giRoomLogged = false;

	// tools/test_er_gi_rooms.py is_dynamic: left its anchor (> 32 units, one static cell) within the last 30 frames, or under an actor.
	// The anchor, not last frame's position: LIGH flicker movement jitters placed torches every frame.
	bool IsGIDynamic(const RE::BSLight* a_bsLight, RE::NiAVObject* a_niLight)
	{
		const auto& pos = a_niLight->world.translate;
		auto [it, added] = giMotion.try_emplace(a_bsLight, GIMotion{ pos, 0, giFrame, false });
		auto& m = it->second;
		if (!added && m.anchor.GetDistance(pos) > kGIDynamicAnchorDist) {
			m.anchor = pos;
			m.lastMove = giFrame;
			m.moved = true;
		}
		m.lastSeen = giFrame;
		if (m.moved && giFrame - m.lastMove < kGIDynamicHoldFrames)
			return true;
		for (auto* n = a_niLight; n; n = n->parent)
			if (auto* ref = n->GetUserData(); ref && ref->As<RE::Actor>())
				return true;
		return false;
	}

	// tools/test_er_gi_rooms.py pick_half_extent along candidate axes: a candidate box is accepted when its +-0.95 points
	// along every axis are inside the engine's own room test and its +-1.05 points are outside
	static bool BoxMatches(RE::BSMultiBoundNode* a_room, const RE::NiPoint3& a_center, const float a_half[3], const float a_axes[9])
	{
		for (int axis = 0; axis < 3; ++axis)
			for (float sign : { -1.0f, 1.0f })
				for (auto [scale, want] : { std::pair{ 0.95f, true }, std::pair{ 1.05f, false } }) {
					const float  t = sign * scale * a_half[axis];
					RE::NiPoint3 p{ a_center.x + t * a_axes[axis], a_center.y + t * a_axes[3 + axis], a_center.z + t * a_axes[6 + axis] };
					if (a_room->QPointWithin(p) != want)
						return false;
				}
		return true;
	}

	// tools/test_er_gi_rooms.py pick_box: size or size / 2, rotation or its transpose (neither is documented)
	static bool MatchRoomBox(RE::BSMultiBoundRoom* a_room, LLFGI::GIRoom& a_out)
	{
		auto& bound = static_cast<RE::BSMultiBoundNode*>(a_room)->GetRuntimeData().multiBound;
		auto* aabb = bound ? netimmerse_cast<RE::BSMultiBoundAABB*>(bound->data.get()) : nullptr;
		if (!aabb)
			return false;
		auto* obb = netimmerse_cast<RE::BSMultiBoundOBB*>(aabb);
		float rot[9]{ 1, 0, 0, 0, 1, 0, 0, 0, 1 };
		if (obb)
			for (int r = 0; r < 3; ++r)
				for (int c = 0; c < 3; ++c)
					rot[3 * r + c] = obb->rotation.entry[r][c];
		const float tr[9]{ rot[0], rot[3], rot[6], rot[1], rot[4], rot[7], rot[2], rot[5], rot[8] };
		for (const float* axes : { static_cast<const float*>(rot), static_cast<const float*>(tr) })
			for (float scale : { 1.0f, 0.5f }) {
				const float half[3]{ aabb->size.x * scale, aabb->size.y * scale, aabb->size.z * scale };
				if (BoxMatches(a_room, aabb->center, half, axes)) {
					a_out.center[0] = aabb->center.x;
					a_out.center[1] = aabb->center.y;
					a_out.center[2] = aabb->center.z;
					std::copy_n(half, 3, a_out.halfExtents);
					std::copy_n(axes, 9, a_out.axes);
					return true;
				}
			}
		return false;
	}

	void UpdateGI()
	{
		giLights.clear();
		giLights.reserve(lightsData.size());
		for (std::size_t i = 0; i < lightsData.size(); ++i) {
			const auto&     l = lightsData[i];
			LLFGI::GILight  g{};
			g.position[0] = giWorld[i].x;
			g.position[1] = giWorld[i].y;
			g.position[2] = giWorld[i].z;
			g.radius = l.radius;
			std::copy_n(l.color, 3, g.color);
			g.fade = l.fade;
			g.flags = l.lightFlags;
			std::copy_n(l.roomFlags, 4, g.roomFlags);
			g.localShadowIndex = (l.lightFlags & LocalShadow) ? static_cast<std::int32_t>(l.localShadowIndex) : -1;
			giLights.push_back(g);
		}
		std::erase_if(giMotion, [&](const auto& a_e) { return a_e.second.lastSeen + 120 < giFrame; });

		// room boxes: every frame (a few dozen rooms at most; no cache that could go stale across cells)
		giRooms.clear();
		giRoomsVerified = true;
		giRoomsDropped = 0;
		for (auto& [node, index] : roomNodes) {
			if (index >= LLFGI::kMaxRooms) {
				++giRoomsDropped;
				continue;
			}
			auto* room = netimmerse_cast<RE::BSMultiBoundRoom*>(node);
			if (!room)
				continue;  // a portal's shared node: it has a room bit but no box
			LLFGI::GIRoom r{};
			r.index = index;
			if (MatchRoomBox(room, r)) {
				giRooms.push_back(r);
				continue;
			}
			giRoomsVerified = false;
			if (!std::exchange(giRoomLogged, true)) {
				auto& bound = static_cast<RE::BSMultiBoundNode*>(room)->GetRuntimeData().multiBound;
				auto* aabb = bound ? netimmerse_cast<RE::BSMultiBoundAABB*>(bound->data.get()) : nullptr;
				logger::warn("[ERGIVolume] room '{}' box did not match the engine room test (shape {}, centre {} size {}): "
							 "portal-strict lights get no GI bounce",
					room->name.c_str(), aabb ? (netimmerse_cast<RE::BSMultiBoundOBB*>(aabb) ? "OBB" : "AABB") : "none",
					aabb ? std::format("{:.0f},{:.0f},{:.0f}", aabb->center.x, aabb->center.y, aabb->center.z) : "-",
					aabb ? std::format("{:.0f},{:.0f},{:.0f}", aabb->size.x, aabb->size.y, aabb->size.z) : "-");
			}
		}
	}

private:
	StrictLightDataCB                            strict{}, uploaded{};
	bool                                         strictValid = false;
	RE::Setting*                                 magicLightSetting = nullptr;
};

namespace
{
	auto& LLF() { return LightLimitFix::Self(); }

	// ---- SetupGeometry (vtable slot 6) for the three shaders whose replicas read StrictLightData ----
	struct BSLightingShader_SetupGeometry
	{
		static void thunk(RE::BSShader* a_this, RE::BSRenderPass* a_pass, std::uint32_t a_flags)
		{
			Prof::Scope prof(Prof::kLLFGeometry);
			const bool active = LLF().Running();
			if (active)
				LLF().SetupGeometryBefore(a_pass);
			{
				Prof::Scope engine(Prof::kEngine);
				func(a_this, a_pass, a_flags);
			}
			if (active)
				LLF().SetupGeometryAfter();
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	template <int N>  // N: Effect / Water (no point-light constants of their own here)
	struct OtherShader_SetupGeometry
	{
		static void thunk(RE::BSShader* a_this, RE::BSRenderPass* a_pass, std::uint32_t a_flags)
		{
			func(a_this, a_pass, a_flags);
			if (LLF().Running()) {
				Prof::Scope prof(Prof::kLLFGeometry);
				LLF().SetupGeometryBefore(a_pass);
				LLF().SetupGeometryAfter();
			}
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	// BSLightingShader::SetupGeometry -> GeometrySetupConstantPointLights (CS Hooks.cpp): replaced Lighting techniques
	// read StrictLightData instead; vanilla techniques (fallback while compiling, Lighting replacement off) keep it.
	struct GeometrySetupConstantPointLights
	{
		static void thunk(RE::BSGraphics::PixelShader* a_ps, RE::BSRenderPass* a_pass, void* a_transform, std::uint32_t a_lights,
			std::uint32_t a_shadowLights, float a_worldScale, std::uint32_t a_7)
		{
			if (LLF().Active() && Hooks::ReplacedTechnique()) {
				Prof::Scope prof(Prof::kLLFStrictLights);
				LLF().SetupStrictLights(a_pass);
			}
			else
				func(a_ps, a_pass, a_transform, a_lights, a_shadowLights, a_worldScale, a_7);
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	// per-object light lists keep portal-strict and shadow lights only; global lights come from the clusters
	template <int N>
	struct ValidLight
	{
		static bool thunk(RE::BSShaderProperty* a_property, RE::BSLight* a_light)
		{
			return func(a_property, a_light) && (!LLF().Active() || a_light->portalStrict || !a_light->portalGraph || a_light->IsShadowLight());
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	// ISL extension data on every created point light (inert in the engine: it lives in the unused ambient colour)
	struct CreatePointLight
	{
		static RE::NiPointLight* thunk(RE::TESObjectLIGH* a_ligh, RE::TESObjectREFR* a_refr, RE::NiAVObject* a_root, bool a_forceDynamic,
			bool a_useLightRadius, bool a_affectRequesterOnly)
		{
			auto* light = func(a_ligh, a_refr, a_root, a_forceDynamic, a_useLightRadius, a_affectRequesterOnly);
			if (a_ligh && a_root && light)
				LightLimitFix::SetExtLightData(light, a_ligh);
			return light;
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	struct BSLight_GetLuminance
	{
		static float thunk(RE::BSLight* a_light, RE::NiPoint3* a_target, RE::NiLight* a_ref)
		{
			bool handled = false;
			const float luminance = LLF().LuminanceISL(a_light, a_target, a_ref, handled);
			return handled ? luminance : func(a_light, a_target, a_ref);
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	template <class T>
	void WriteVfunc(const char* a_name, REL::VariantID a_vtable)
	{
		REL::Relocation<std::uintptr_t> vtbl{ a_vtable };
		T::func = vtbl.write_vfunc(0x6, T::thunk);
		logger::debug("[LightLimitFix] vfunc {}::SetupGeometry hooked", a_name);
	}
}

// Sites: CS LightLimitFix::Hooks::Install, PostPostLoad, Hooks.cpp. Call sites are checked for an E8 call first
// (all checked against SkyrimSE 1.7.104 with the address library: 107300+0xB30 -> 107313, ValidLight -> 105550).
void LightLimitFix::InstallHooks()
{
	using hook::Select;
	const std::uintptr_t pointLights = REL::RelocationID(100565, 107300).address() + Select<std::uintptr_t>(0x523, 0xB0E, 0xB30);
	const std::uintptr_t valid1 = REL::RelocationID(100994, 107781).address() + 0x92;
	const std::uintptr_t valid2 = REL::RelocationID(100997, 107784).address() + REL::Relocate(0x139, 0x12A);
	const std::uintptr_t valid3 = REL::RelocationID(101296, 108283).address() + REL::Relocate(0xB7, 0x7E);
	for (const auto site : { pointLights, valid1, valid2, valid3 })
		if (!hook::IsCall(site))
			throw std::runtime_error("a Light Limit Fix call site is not the expected call (see log)");
	if (!hook::detour<CreatePointLight>(REL::RelocationID(17208, 17610)) || !hook::detour<BSLight_GetLuminance>(REL::RelocationID(101303, 108292)))
		throw std::runtime_error("an Inverse Square Lighting detour failed (see log)");

	hook::CallSite<GeometrySetupConstantPointLights>("BSLightingShader::SetupGeometry -> GeometrySetupConstantPointLights", pointLights);
	hook::CallSite<ValidLight<1>>("LLF ValidLight 1", valid1);
	hook::CallSite<ValidLight<2>>("LLF ValidLight 2", valid2);
	hook::CallSite<ValidLight<3>>("LLF ValidLight 3", valid3);
	WriteVfunc<BSLightingShader_SetupGeometry>("BSLightingShader", RE::VTABLE_BSLightingShader[0]);
	WriteVfunc<OtherShader_SetupGeometry<0>>("BSEffectShader", RE::VTABLE_BSEffectShader[0]);
	WriteVfunc<OtherShader_SetupGeometry<1>>("BSWaterShader", RE::VTABLE_BSWaterShader[0]);
	hooksInstalled = true;
	logger::info("[{}] hooks installed: 4 call sites, 3 SetupGeometry vfuncs, 2 ISL detours", Id());
	// Bottled PostPostLoad :581-584: the local shadow hooks only when the setting is on at startup (verified inside; a
	// refusal leaves the cache off and LLF working)
	if (LLFLocalShadows::settings.EnableLocalShadows)
		LLFLocalShadows::InstallHooks();
}

// Features/LightLimitFixLocalShadows.cpp: the caster rotation only runs while LLF draws (Bottled: `loaded`)
bool LLFActive()
{
	return Feature::Registrar<LightLimitFix>::instance.Active();
}

// DebugQuery "llf": this frame's light-list counts (same numbers as the perf overlay) + the local shadow cache state
std::string LLFDebugFrame()
{
	return Feature::Registrar<LightLimitFix>::instance.DebugLine() + LLFLocalShadows::DebugFrame();
}

static Feature::Registrar<LightLimitFix> reg;

// For LinearLighting::LightColor: ISL "linear" lights carry a linear colour already (CS LightColorToWorking). The flag
// lives in the NiLight ambient overlay, written only by the CreatePointLight detour, so it is read only once hooked.
bool LLFIsLinearLight(const RE::NiLight* a_light)
{
	// point (and spot) lights only, as Bottled (netimmerse_cast<NiPointLight*>): the ext flags live in point-light
	// runtime data; for the sun (NiDirectionalLight) those bytes are other fields, so the sun colour randomly skipped
	// its sRGB -> linear conversion (2x bright, flickering as the sun moved; user log 0.10.11 "sun jump" 1.178 / 0.560)
	return a_light && Feature::Registrar<LightLimitFix>::instance.hooksInstalled &&
	       netimmerse_cast<RE::NiPointLight*>(const_cast<RE::NiLight*>(a_light)) &&
	       (Ext(const_cast<RE::NiLight*>(a_light))->flags & (Initialised | Linear)) == (Initialised | Linear);
}

// ER GI Volume inputs (LightLimitFixGI.h)
namespace LLFGI
{
	std::span<const GILight> Lights()
	{
		auto& l = Feature::Registrar<LightLimitFix>::instance;
		return l.enabled && !l.failed ? std::span<const GILight>(l.giLights) : std::span<const GILight>{};
	}
	std::span<const GIRoom> Rooms() { return Feature::Registrar<LightLimitFix>::instance.giRooms; }
	bool                    RoomsVerified() { return Feature::Registrar<LightLimitFix>::instance.giRoomsVerified; }
	std::uint32_t           RoomsDropped() { return Feature::Registrar<LightLimitFix>::instance.giRoomsDropped; }
}
