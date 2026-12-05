// Sky Sync: port of Bottled Shaders src/Features/SkySync.cpp (GPL-3.0, Bottled core feature, the user's Somnium build).
// Vanilla Sky::Update aims the sun light (and so the sun shadow maps) at a point that only moves every
// fSunShadowUpdateTime, when the sun has drifted fSunUpdateThreshold, and the sun disc / moons are not where the light
// comes from. Sky Sync re-aims the light every Sky::Update from the actual sun / moon position:
//   - the shadow direction moves in steps of Shadow Step Angle, each step gliding over Shadow Step Seconds (Somnium), so
//     the shadow maps stay still between steps instead of jumping (user sunset flicker, video 11-37-57);
//   - a fade between casters (sun <-> Masser / Secunda / zenith fallback) over Shadow Transition Duration game seconds;
//   - the sun never sets the light below Min Shadow Elevation (long-shadow cap), held where it crossed it;
//   - sunlight and VL fade out toward the effective horizon; below it, night colours from the weathers' night values;
//   - optional alternate sun path (southern / northern / custom tilt), sky rotated by the cell's north rotation.
// Hooks: Sky::Update detour (25682 / 26229, after the vanilla update). The colour part runs from VolumetricLighting.cpp's
// Sky::UpdateColors detour (one hook per site), between VL's engine-data capture and its god-ray settings.
// Not ported: Physical Sky / Effects 11 / Linear Lighting sunlight-colour overrides (workingLightColors is only set by
// Physical Sky; LiteShaders converts DirLightColor itself), moon colour / phase intensities (they only feed those),
// celestial-transition requests from other features (a time jump is absorbed by the hour-delta fade advance), debug UI.
#include "Features/SkySync.h"

#include "Feature.h"
#include "Hook.h"

#include <cfloat>
#include <imgui.h>
#include <numbers>

namespace
{
	enum class Caster : std::uint8_t
	{
		Sun,
		Masser,
		Secunda,
		Zenith  // no moon up: straight-up pseudo light, no direct light / VL
	};
	constexpr const char* kCasterNames[] = { "sun", "Masser", "Secunda", "zenith" };
	constexpr std::size_t kBodyCount = 3;

	constexpr float kSunHorizonDistance = 280.0f;
	constexpr float kSunPeakDistance = 400.0f;
	constexpr float kSecondsPerGameHour = 3600.0f;
	constexpr float kAlignmentFadeStartAngle = 2.0f;
	constexpr float kAlignmentFadeEndAngle = 15.0f;
	constexpr float kMaxHorizonFadeHours = 1.5f;
	constexpr float kDefaultSunAlphaTransTime = 2.0f;
	constexpr float kAlternateSunHorizonOffsetHours = 0.25f;
	constexpr float kMaxHorizonFadeElevation = 45.0f;
	constexpr float kMinHorizonElevation = -10.0f;
	constexpr float kHoursPerDay = 24.0f;
	constexpr float kVanillaSunOffsetY = 25.0f;  // Sun::Update's fixed sideways offset of the sun's arc
	constexpr int   kSunCrossingIterations = 16;
	constexpr float kSunDiscFadeStartElevation = -2.0f;
	constexpr float kSunDiscFadeElevation = 2.0f;
	constexpr float kSunGlareScale = 1.0f / 255.0f;
	constexpr float kHoursPerTimingUnit = 1.0f / 6.0f;  // climate TNAM is in 10-minute steps
	constexpr std::uint16_t kSunlightShadowsCellFlag = 1u << 15;
	constexpr RE::NiPoint3  kZenith{ 0.0f, 0.0f, 1.0f };

	float Radians(float a_deg) { return a_deg * (std::numbers::pi_v<float> / 180.0f); }
	float Degrees(float a_rad) { return a_rad * (180.0f / std::numbers::pi_v<float>); }
	float AngleBetween(const RE::NiPoint3& a_a, const RE::NiPoint3& a_b) { return Degrees(std::acos(std::clamp(a_a.Dot(a_b), -1.0f, 1.0f))); }
	RE::NiPoint3 Lerp(const RE::NiPoint3& a_a, const RE::NiPoint3& a_b, float a_t) { return { std::lerp(a_a.x, a_b.x, a_t), std::lerp(a_a.y, a_b.y, a_t), std::lerp(a_a.z, a_b.z, a_t) }; }
	bool Valid(const RE::NiPoint3& a_d) { return a_d.x != 0.0f || a_d.y != 0.0f || a_d.z != 0.0f; }

	// Util::Climate::GetMiddleHour: middle of a sunrise / sunset interval in hours, as Sun::Update computes it
	float MiddleHour(const RE::TESClimate::Timing::Interval& a_i) { return (a_i.end * kHoursPerTimingUnit + a_i.begin * kHoursPerTimingUnit) * 0.5f; }

	RE::BSSkyShaderProperty* SkyProperty(RE::BSTriShape* a_shape)
	{
		return a_shape ? skyrim_cast<RE::BSSkyShaderProperty*>(a_shape->GetGeometryRuntimeData().shaderProperty.get()) : nullptr;
	}

	// Util::Moon::GetFacingAxis: Moon and Stars meshes are a quarter turn off vanilla
	RE::NiPoint3 MoonAxis(const RE::NiMatrix3& a_rotate)
	{
		static const bool moonAndStars = GetModuleHandleW(L"po3_MoonMod.dll") != nullptr;
		const auto d = a_rotate.GetVectorY();
		return moonAndStars ? RE::NiPoint3{ d.y, -d.x, d.z } : d;
	}

	RE::Setting* GameSetting(const char* a_name)
	{
		auto* gmst = RE::GameSettingCollection::GetSingleton();
		return gmst ? gmst->GetSetting(a_name) : nullptr;
	}
}

class SkySyncFeature final : public Feature
{
public:
	static SkySyncFeature& Self() { return Feature::Registrar<SkySyncFeature>::instance; }

	std::string_view Id() const override { return "SkySync"; }
	std::string_view DisplayName() const override { return "Sky Sync"; }

	struct Settings
	{
		bool  useAlternateSunPath = false;
		int   moonLightSource = 0;  // 0 brightest, 1 Masser, 2 Secunda
		int   sunPath = 0;          // 0 southern, 1 northern, 2 vanilla, 3 custom
		float customAngle = -35.0f;
		float minShadowElevation = 7.0f;
		float shadowTransitionDuration = 300.0f;
		float shadowStepAngle = 1.0f;
		float shadowStepSeconds = 1.0f;
		bool  dimSunlightUnderHorizon = true;
		bool  dimVolumetricLighting = true;
		float horizonFadeHours = 0.7f;
		float horizonFadeElevation = 7.0f;
		float horizonElevation = -1.0f;
		std::vector<std::string> disabledWorldspaces{ "Blackreach", "AlftandWorld", "Sovngarde", "DLC01SoulCairn", "DLC01Boneyard", "DLC2ApocryphaWorld" };
	} s;

	void LoadSettings(const nlohmann::json& a_j) override
	{
		s.useAlternateSunPath = a_j.value("UseAlternateSunPath", s.useAlternateSunPath);
		s.moonLightSource = a_j.value("MoonLightSource", s.moonLightSource);
		s.sunPath = a_j.value("SunPath", s.sunPath);
		s.customAngle = a_j.value("CustomAngle", s.customAngle);
		s.minShadowElevation = a_j.value("MinShadowElevation", s.minShadowElevation);
		s.shadowTransitionDuration = a_j.value("ShadowTransitionDuration", s.shadowTransitionDuration);
		s.shadowStepAngle = a_j.value("ShadowStepAngle", s.shadowStepAngle);
		s.shadowStepSeconds = a_j.value("ShadowStepSeconds", s.shadowStepSeconds);
		s.dimSunlightUnderHorizon = a_j.value("DimSunlightUnderHorizon", s.dimSunlightUnderHorizon);
		s.dimVolumetricLighting = a_j.value("DimVolumetricLighting", s.dimVolumetricLighting);
		s.horizonFadeHours = a_j.value("HorizonFadeHours", s.horizonFadeHours);
		s.horizonFadeElevation = a_j.value("HorizonFadeElevation", s.horizonFadeElevation);
		s.horizonElevation = a_j.value("HorizonElevation", s.horizonElevation);
		s.disabledWorldspaces = a_j.value("DisabledWorldspaces", s.disabledWorldspaces);
	}

	void SaveSettings(nlohmann::json& a_j) const override
	{
		a_j["UseAlternateSunPath"] = s.useAlternateSunPath;
		a_j["MoonLightSource"] = s.moonLightSource;
		a_j["SunPath"] = s.sunPath;
		a_j["CustomAngle"] = s.customAngle;
		a_j["MinShadowElevation"] = s.minShadowElevation;
		a_j["ShadowTransitionDuration"] = s.shadowTransitionDuration;
		a_j["ShadowStepAngle"] = s.shadowStepAngle;
		a_j["ShadowStepSeconds"] = s.shadowStepSeconds;
		a_j["DimSunlightUnderHorizon"] = s.dimSunlightUnderHorizon;
		a_j["DimVolumetricLighting"] = s.dimVolumetricLighting;
		a_j["HorizonFadeHours"] = s.horizonFadeHours;
		a_j["HorizonFadeElevation"] = s.horizonFadeElevation;
		a_j["HorizonElevation"] = s.horizonElevation;
		a_j["DisabledWorldspaces"] = s.disabledWorldspaces;
	}

	void Sanitize() override
	{
		const auto fin = [](float& v, float lo, float hi, float d) { v = std::isfinite(v) ? std::clamp(v, lo, hi) : d; };
		s.moonLightSource = std::clamp(s.moonLightSource, 0, 2);
		s.sunPath = std::clamp(s.sunPath, 0, 3);
		fin(s.customAngle, -90.0f, 90.0f, -35.0f);
		fin(s.minShadowElevation, 0.0f, 45.0f, 7.0f);
		fin(s.shadowTransitionDuration, 0.0f, 500.0f, 300.0f);
		fin(s.shadowStepAngle, 0.0f, 5.0f, 1.0f);
		fin(s.shadowStepSeconds, 0.0f, 5.0f, 1.0f);
		fin(s.horizonFadeHours, 0.0f, kMaxHorizonFadeHours, 0.7f);
		fin(s.horizonFadeElevation, 0.0f, kMaxHorizonFadeElevation, 7.0f);
		fin(s.horizonElevation, kMinHorizonElevation, 0.0f, -1.0f);
		SetSunAngle();
		worldspaceChecked = false;
	}

	void DrawSettings() override
	{
		ImGui::TextWrapped("Aims the sun / moon light (and the sun shadows) at the real sun and moons every frame, moving the shadow direction in small gliding steps instead of vanilla's periodic jumps. Status: %s", status);
		static constexpr const char* kPaths[] = { "Southern Sky", "Northern Sky", "Vanilla", "Custom" };
		static constexpr const char* kMoons[] = { "Brightest", "Masser", "Secunda" };
		ImGui::Checkbox("Use alternate sun path", &s.useAlternateSunPath);
		if (s.useAlternateSunPath) {
			ImGui::SliderInt("Sun path", &s.sunPath, 0, 3, kPaths[std::clamp(s.sunPath, 0, 3)], ImGuiSliderFlags_AlwaysClamp);
			if (s.sunPath == 3)
				ImGui::SliderFloat("Custom angle", &s.customAngle, -90.0f, 90.0f, "%.0f", ImGuiSliderFlags_AlwaysClamp);
		}
		ImGui::SliderInt("Moon light source", &s.moonLightSource, 0, 2, kMoons[std::clamp(s.moonLightSource, 0, 2)], ImGuiSliderFlags_AlwaysClamp);
		ImGui::SliderFloat("Min shadow elevation", &s.minShadowElevation, 0.0f, 45.0f, "%.1f deg", ImGuiSliderFlags_AlwaysClamp);
		if (ImGui::IsItemHovered())
			ImGui::SetTooltip("Lowest angle the light is set to. Caps shadow length at sunrise / sunset.");
		ImGui::SliderFloat("Shadow transition duration", &s.shadowTransitionDuration, 0.0f, 500.0f, "%.0f", ImGuiSliderFlags_AlwaysClamp);
		if (ImGui::IsItemHovered())
			ImGui::SetTooltip("Game seconds the light takes to swing between sun and moons (300 = ~15 s at timescale 20).");
		ImGui::SliderFloat("Shadow step angle", &s.shadowStepAngle, 0.0f, 5.0f, "%.2f deg", ImGuiSliderFlags_AlwaysClamp);
		if (ImGui::IsItemHovered())
			ImGui::SetTooltip("The shadow direction follows the sun in steps of this angle (0 = every frame).\nBetween steps the shadow maps stay still: no leaf / god-ray shimmer.");
		ImGui::SliderFloat("Shadow step glide", &s.shadowStepSeconds, 0.0f, 5.0f, "%.1f s", ImGuiSliderFlags_AlwaysClamp);
		ImGui::SliderFloat("Effective horizon", &s.horizonElevation, kMinHorizonElevation, 0.0f, "%.1f deg", ImGuiSliderFlags_AlwaysClamp);
		ImGui::Checkbox("Dim sunlight under horizon", &s.dimSunlightUnderHorizon);
		ImGui::Checkbox("Fade volumetric lighting", &s.dimVolumetricLighting);
		if (s.dimSunlightUnderHorizon || s.dimVolumetricLighting) {
			ImGui::SliderFloat("Moonlight fade duration", &s.horizonFadeHours, 0.0f, kMaxHorizonFadeHours, "%.1f h", ImGuiSliderFlags_AlwaysClamp);
			ImGui::SliderFloat("Horizon fade elevation", &s.horizonFadeElevation, 0.0f, kMaxHorizonFadeElevation, "%.1f deg", ImGuiSliderFlags_AlwaysClamp);
		}
		ImGui::TextDisabled("Disabled worldspaces (vanilla light): %zu (Settings.json DisabledWorldspaces)", s.disabledWorldspaces.size());
		Sanitize();
	}

	void DrawOverlayStats() override
	{
		ImGui::Text("Sky Sync: %s, caster %s%s, shadow direction step this frame %.3f deg%s", status, kCasterNames[static_cast<int>(f.target)],
			f.transitioning ? " (transitioning)" : "", lastStepDegrees, f.stepping ? ", gliding" : "");
	}

	void InstallHooks() override
	{
		if (GetModuleHandleW(L"EVLaS.dll"))
			throw std::runtime_error("EVLaS.dll is loaded: both cannot be used together (Bottled DisableOnConflict)");
		const auto target = REL::RelocationID(25682, 26229).address();
		if (*reinterpret_cast<const std::uint8_t*>(target) == 0xE9)
			logger::warn("[{}] Sky::Update at base+{:#x} already starts with a jump (another plugin hooked it); chaining", Id(), target - REL::Module::get().base());
		if (!hook::detour<Sky_Update>(target))
			throw std::runtime_error("Sky::Update detour failed");
		gSunPosition = reinterpret_cast<RE::NiPoint3*>(REL::RelocationID(527924, 414871).address());
		hooked = true;
		logger::info("[{}] hooks installed: Sky::Update detour at base+{:#x}; shadow direction driven by Sky Sync (steps of {:.2f} deg gliding {:.1f} s, "
					 "vanilla fSunShadowUpdateTime / fSunUpdateThreshold re-aims overridden every update); colours via VolumetricLighting's Sky::UpdateColors",
			Id(), target - REL::Module::get().base(), s.shadowStepAngle, s.shadowStepSeconds);
	}

	void FrameBoundary() override
	{
		if (!hooked)
			status = "hooks not installed";
		else if (!enabled)
			status = "off (vanilla sun)";
		else if (conflict)
			status = "off: DVLaSS.esp loaded";
		else
			status = active ? "steering the light" : "idle (interior / disabled worldspace)";
	}

	void RequestGameLoad() { gameLoadRequested = true; }

	// Sky::UpdateColors (VolumetricLighting.cpp detour, after the vanilla call)
	void OnSkyUpdateColors(RE::Sky* a_sky)
	{
		if (!a_sky)
			return;
		static std::atomic<int> traced{ 0 };
		if (traced.fetch_add(1) < 40)
			logger::info("[SkySync] trace: UpdateColors hook");
		ApplyMoonlightColors(a_sky);
		if (!enabled || !active) {
			flashWeight = 0.0f;
			return;
		}
		const auto lightFactor = [&](bool a_dimmed) { return a_dimmed ? f.intensityFactor * currentDim : f.intensityFactor; };
		auto& dirLight = a_sky->skyColor[RE::TESWeather::ColorTypes::kSunlight];
		// lightning strikes from overhead rather than the caster: only the light under the flash is dimmed
		const float flash = DirectionalFlash(a_sky);
		const RE::NiColor flashLight{ std::min(flash, dirLight.red), std::min(flash, dirLight.green), std::min(flash, dirLight.blue) };
		dirLight = (dirLight - flashLight) * (lightFactor(s.dimSunlightUnderHorizon) * f.casterFade) + flashLight;
		const float total = dirLight.red + dirLight.green + dirLight.blue;
		flashWeight = total > 0.0f ? (flashLight.red + flashLight.green + flashLight.blue) / total : 0.0f;
		RE::BSVolumetricLightingRenderData::GetCurrentRenderData().intensity *= lightFactor(s.dimVolumetricLighting) * f.casterFade;
	}

private:
	// ---- Sky::Update detour: vanilla first, then re-aim the sun disc / light ----
	struct Sky_Update
	{
		static void thunk(RE::Sky* a_sky, float a_delta)
		{
			// hang trace (user 0.10.6: game hung ~2 s after loading): the first calls log entry / exit of each half
			static std::atomic<int> traced{ 0 };
			const bool trace = traced.fetch_add(1) < 40;
			if (trace)
				logger::info("[SkySync] trace: Sky::Update vanilla enter");
			func(a_sky, a_delta);
			if (trace)
				logger::info("[SkySync] trace: Sky::Update vanilla done, Sky Sync enter");
			Self().Update(a_sky);
			if (trace)
				logger::info("[SkySync] trace: Sky Sync done");
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	struct ShadowFader
	{
		RE::NiPoint3 currentDir = kZenith, startDir = kZenith, dimDir = kZenith;
		Caster       target = Caster::Sun, source = Caster::Sun;
		float        fadeTimer = 0.0f, immediateRemaining = 0.0f;
		bool         transitioning = false;
		float        intensityFactor = 1.0f, startIntensityFactor = 1.0f;
		float        casterFade = 1.0f, startCasterFade = 1.0f;
		RE::NiPoint3 stepFrom = kZenith, stepTo = kZenith;
		float        stepTimer = 0.0f;
		bool         stepping = false;

		void Reset() { *this = ShadowFader{}; }
	};

	void Update(RE::Sky* a_sky)
	{
		active = false;
		currentDim = 1.0f;
		if (!enabled || conflict) {
			ResetSkyRotation(a_sky);
			gameLoadRequested = false;
			return;
		}
		if (!a_sky || !a_sky->sun || !a_sky->sun->light || !a_sky->currentClimate)
			return;
		auto* player = RE::PlayerCharacter::GetSingleton();
		if (!player)
			return;
		ResolveOnce();

		if (gameLoadRequested.exchange(false)) {
			f.Reset();
			currentCell = nullptr;
			currentCellInterior = false;
			currentWorldspace = nullptr;
			currentSkyRotation = FLT_MAX;
			immediateReady = true;
		}

		auto*      cell = player->GetParentCell();
		bool       resetTransition = false;
		if (cell != currentCell) {
			const auto* prev = currentCell;
			const bool  newSpace = cell && prev && (cell->IsInteriorCell() != currentCellInterior || cell->GetRuntimeData().worldSpace != currentWorldspace);
			resetTransition = !prev || newSpace;  // crossing exterior cells must not cut a sun / moon fade short
			if (cell)
				SetSkyRotation(a_sky, cell);
			else
				currentCell = nullptr;
			if (newSpace)
				f.Reset();
			lastGameHour = -1.0f;
			worldspaceChecked = false;
		}
		if (!worldspaceChecked) {
			worldspaceChecked = true;
			const char* id = currentWorldspace ? currentWorldspace->GetFormEditorID() : nullptr;
			worldspaceDisabled = id && std::ranges::any_of(s.disabledWorldspaces, [id](const std::string& w) { return !_stricmp(w.c_str(), id); });
		}
		// exteriors unless listed; interiors only with the sunlight-shadows flag; no parent cell (main menu backdrop, the
		// window during a load) is inactive too (review FX-4: it steered the light while the status said idle)
		if (!cell || worldspaceDisabled || (cell->IsInteriorCell() && !(static_cast<std::uint16_t>(cell->cellFlags.underlying()) & kSunlightShadowsCellFlag))) {
			immediateReady = false;
			return;
		}
		active = true;

		const auto& timing = a_sky->currentClimate->timing;
		const float hour = a_sky->currentGameHour;
		RE::NiPoint3 dirs[kBodyCount]{};
		float        intensities[kBodyCount]{};
		const auto   sunDir = SunDirectionAtHour(timing, hour);
		const float  sunHeight = HeightAboveHorizon(sunDir);

		// sun: the disc moves too (vanilla mirrors its night arc above the horizon)
		SetSunPosition(a_sky->sun, sunDir, SunDistance(a_sky));
		FadeSunAtHorizon(a_sky, sunHeight);
		dirs[0] = sunDir;
		if (auto* p = SkyProperty(a_sky->sun->sunBase.get()))
			intensities[0] = p->kBlendColor.alpha;
		ProcessMoon(a_sky, Caster::Masser, dirs, intensities);
		ProcessMoon(a_sky, Caster::Secunda, dirs, intensities);

		sunBelowHorizon = sunHeight < 0.0f;
		if (!sunBelowHorizon)
			HoldLowSunDirection(timing, hour, sunDir, dirs[0]);

		// the clock can outrun real time (wait, fast travel) or move with frames paused (console): take the larger
		auto*  calendar = RE::Calendar::GetSingleton();
		float  advance = calendar ? std::max(RE::GetSecondsSinceLastFrame() * calendar->GetTimescale(), 0.0f) : 0.0f;
		if (lastGameHour >= 0.0f)
			advance = std::max(advance, std::abs(std::remainder(hour - lastGameHour, kHoursPerDay)) * kSecondsPerGameHour);
		lastGameHour = hour;

		const bool immediate = std::exchange(immediateReady, false);
		const auto before = f.currentDir;
		UpdateFader(a_sky, dirs, intensities, advance, immediate || resetTransition);
		lastStepDegrees = AngleBetween(before, f.currentDir);

		twilightCap = TwilightCap(timing, hour, sunHeight);
		const float target = sunBelowHorizon ? 1.0f : 0.0f;
		const float step = s.horizonFadeHours > 0.0f ? (advance / kSecondsPerGameHour) / s.horizonFadeHours : 1.0f;
		moonlightFade = std::min(immediate ? target : std::clamp(target, moonlightFade - step, moonlightFade + step), twilightCap);
		// at night follow the light's own direction, so the dim stays continuous while it swings between moons
		currentDim = sunBelowHorizon ? moonlightFade * HorizonDim(HeightAboveHorizon(f.dimDir)) : HorizonDim(sunHeight);
	}

	void ResolveOnce()
	{
		if (resolved)
			return;
		resolved = true;
		sunAlphaTransTime = GameSetting("fSunAlphaTransTime");
		weatherFlashDirectional = GameSetting("fWeatherFlashDirectional");
		if (auto* data = RE::TESDataHandler::GetSingleton(); data && (data->LookupLoadedModByName("DVLaSS.esp") || data->LookupLoadedLightModByName("DVLaSS.esp"))) {
			conflict = true;
			logger::warn("[{}] DVLaSS.esp is loaded: Sky Sync stays off (both steer the sun light)", Id());
		}
	}

	// ---- colours (Sky::UpdateColors) ----
	void ApplyMoonlightColors(RE::Sky* a_sky)
	{
		// only where vanilla lights from weather colours; lighting templates and rooms are left alone
		if (!enabled || !active || !sunBelowHorizon || !a_sky->currentWeather || a_sky->mode.get() != RE::Sky::Mode::kFull || a_sky->extLightingOverride ||
			a_sky->currentRoom || a_sky->previousRoom)
			return;
		// vanilla blends sunset into night on the climate's colour timings, which outlast the sun: night values only
		const float currentWeight = a_sky->currentWeatherPct;
		const float lastWeight = a_sky->lastWeather ? 1.0f - currentWeight : 0.0f;
		const auto  nightBlend = [&](RE::TESWeather::ColorType a_type) {
            const auto night = [a_type](const RE::TESWeather* w) { return w ? w->colorData[a_type][RE::TESWeather::ColorTime::kNight] : RE::Color{}; };
            return RE::Sky::COLOR_BLEND{ { night(a_sky->currentWeather), {}, night(a_sky->lastWeather), {} }, { currentWeight, 0.0f, lastWeight, 0.0f } };
		};
		if (s.dimSunlightUnderHorizon) {  // full night at once: the light is dimmed out at the handover
			auto sunlight = nightBlend(RE::TESWeather::ColorTypes::kSunlight);
			a_sky->SetColor(a_sky->skyColor[RE::TESWeather::ColorTypes::kSunlight], &sunlight, DirectionalFlash(a_sky));
		}
		// Moon::Update tints the discs with this; ease it in with the moonlight
		auto        glareBlend = nightBlend(RE::TESWeather::ColorTypes::kMoonGlare);
		RE::NiColor nightGlare;
		a_sky->SetColor(nightGlare, &glareBlend, 0.0f);
		auto& glare = a_sky->skyColor[RE::TESWeather::ColorTypes::kMoonGlare];
		glare += (nightGlare - glare) * twilightCap;
		if (s.dimVolumetricLighting)
			RE::BSVolumetricLightingRenderData::GetCurrentRenderData() = BlendNightVL(a_sky, currentWeight, lastWeight);
	}

	float DirectionalFlash(const RE::Sky* a_sky) const
	{
		// Sky::SetColor caps the added flash at 1
		return !a_sky->lastWeather && weatherFlashDirectional ? std::min(weatherFlashDirectional->GetFloat() * a_sky->flash, 1.0f) : 0.0f;
	}

	static RE::BSVolumetricLightingRenderData DefaultVL()
	{
		// the engine's VL fallback for weathers without a VL form (fVolumetricLighting*:Display), read live
		auto* ini = RE::INISettingCollection::GetSingleton();
		const auto v = [ini](const char* a_name) {
			auto* setting = ini ? ini->GetSetting(a_name) : nullptr;
			return setting ? setting->GetFloat() : 0.0f;
		};
		RE::BSVolumetricLightingRenderData d{};
		d.intensity = v("fVolumetricLightingIntensity:Display");
		d.customColor.contribution = v("fVolumetricLightingCustomColorContribution:Display");
		d.color = { 1.0f, 1.0f, 1.0f };
		d.density = { v("fVolumetricLightingDensityContribution:Display"), v("fVolumetricLightingDensityScale:Display"),
			v("fVolumetricLightingWindSpeedScale:Display"), v("fVolumetricLightingWindFallingSpeed:Display") };
		d.phaseFunction = { v("fVolumetricLightingPhaseContribution:Display"), v("fVolumetricLightingPhaseScattering:Display") };
		d.samplingRepartition.rangeFactor = v("fVolumetricLightingRangeFactor:Display");
		return d;
	}

	static RE::BSVolumetricLightingRenderData BlendNightVL(const RE::Sky* a_sky, float a_current, float a_last)
	{
		const auto night = [](const RE::TESWeather* w) {
			const auto* form = w ? w->volumetricLighting[RE::TESWeather::ColorTime::kNight] : nullptr;
			return form ? static_cast<const RE::BSVolumetricLightingRenderData&>(*form) : DefaultVL();
		};
		constexpr std::size_t kFloats = sizeof(RE::BSVolumetricLightingRenderData) / sizeof(float);
		static_assert(kFloats * sizeof(float) == sizeof(RE::BSVolumetricLightingRenderData));
		RE::BSVolumetricLightingRenderData result{};
		const auto add = [&](const RE::BSVolumetricLightingRenderData& d, float w) {
			const auto* src = reinterpret_cast<const float*>(&d);
			auto*       dst = reinterpret_cast<float*>(&result);
			for (std::size_t i = 0; i < kFloats; ++i)
				dst[i] += src[i] * w;
		};
		add(night(a_sky->currentWeather), a_current);
		if (a_last > 0.0f)
			add(night(a_sky->lastWeather), a_last);
		return result;
	}

	// ---- sun path ----
	float HeightAboveHorizon(const RE::NiPoint3& a_d) const { return std::asin(std::clamp(a_d.z, -1.0f, 1.0f)) - Radians(s.horizonElevation); }
	float HorizonDim(float a_height) const { return std::clamp(a_height / std::max(Radians(s.horizonFadeElevation), FLT_EPSILON), 0.0f, 1.0f); }

	std::pair<float, float> SunHorizonHours(const RE::TESClimate::Timing& a_t) const
	{
		// vanilla's sun touches the horizon where its alpha fade ends: interval midpoint +- half fSunAlphaTransTime
		const float half = s.useAlternateSunPath ? kAlternateSunHorizonOffsetHours : (sunAlphaTransTime ? sunAlphaTransTime->GetFloat() : kDefaultSunAlphaTransTime) * 0.5f;
		return { MiddleHour(a_t.sunrise) - half, MiddleHour(a_t.sunset) + half };
	}

	RE::NiPoint3 SunDirectionAtHour(const RE::TESClimate::Timing& a_t, float a_hour) const
	{
		const auto [sunrise, sunset] = SunHorizonHours(a_t);
		const float dayLength = sunset - sunrise;
		const float since = a_hour >= sunrise ? a_hour - sunrise : a_hour + kHoursPerDay - sunrise;
		const bool  day = since < dayLength;
		RE::NiPoint3 dir;
		if (s.useAlternateSunPath) {
			const float phase = day ? std::numbers::pi_v<float> * since / dayLength : std::numbers::pi_v<float> * (1.0f + (since - dayLength) / (kHoursPerDay - dayLength));
			const float tilt = Radians(sunAngle);
			dir = { std::cos(phase), -std::sin(phase) * std::cos(tilt), std::sin(phase) * std::sin(tilt) };
		} else {
			// Sun::Update's arc, with the night half below the horizon instead of mirrored above it
			const float x = day ? (1.0f - 2.0f * since / dayLength) * kSunPeakDistance : (2.0f * (since - dayLength) / (kHoursPerDay - dayLength) - 1.0f) * kSunPeakDistance;
			const float z = day ? kSunPeakDistance - std::abs(x) : std::abs(x) - kSunPeakDistance;
			dir = { x, kVanillaSunOffsetY, z };
		}
		dir.Unitize();
		return dir;
	}

	// hour the sun crosses an elevation (radians), rising before midday or setting after it; bisected within one half
	float SunCrossingHour(const RE::TESClimate::Timing& a_t, float a_elevation, bool a_rising) const
	{
		const auto [sunrise, sunset] = SunHorizonHours(a_t);
		const float halfNight = (kHoursPerDay - (sunset - sunrise)) * 0.5f;
		float       above = (sunrise + sunset) * 0.5f;
		float       below = a_rising ? sunrise - halfNight : sunset + halfNight;
		for (int i = 0; i < kSunCrossingIterations; ++i) {
			const float middle = (above + below) * 0.5f;
			(std::asin(std::clamp(SunDirectionAtHour(a_t, middle).z, -1.0f, 1.0f)) >= a_elevation ? above : below) = middle;
		}
		return below;
	}

	// below the minimum shadow elevation, hold the direction where the sun crossed it (no up / sideways creep)
	void HoldLowSunDirection(const RE::TESClimate::Timing& a_t, float a_hour, const RE::NiPoint3& a_sunDir, RE::NiPoint3& a_shadowDir) const
	{
		const float minElevation = Radians(s.minShadowElevation);
		if (std::asin(std::clamp(a_sunDir.z, -1.0f, 1.0f)) >= minElevation)
			return;
		const auto [sunrise, sunset] = SunHorizonHours(a_t);
		a_shadowDir = SunDirectionAtHour(a_t, SunCrossingHour(a_t, minElevation, a_hour < (sunrise + sunset) * 0.5f));
	}

	float TwilightCap(const RE::TESClimate::Timing& a_t, float a_hour, float a_sunHeight) const
	{
		if (a_sunHeight >= 0.0f)
			return 0.0f;
		const float sunrise = SunHorizonHours(a_t).first;
		const float toSunrise = a_hour < sunrise ? sunrise - a_hour : sunrise + kHoursPerDay - a_hour;
		float       sinceHandover = a_hour - SunCrossingHour(a_t, Radians(s.horizonElevation), false);
		if (sinceHandover < 0.0f)
			sinceHandover += kHoursPerDay;
		if (toSunrise < sinceHandover)
			return HorizonDim(-a_sunHeight);
		return std::min(s.horizonFadeHours > 0.0f ? sinceHandover / s.horizonFadeHours : 1.0f, 1.0f);
	}

	void SetSunAngle()
	{
		static constexpr float kAngles[] = { 90.0f - 35.0f, 90.0f + 35.0f, 90.0f + 5.0f };
		sunAngle = s.sunPath == 3 ? 90.0f + s.customAngle : kAngles[std::clamp(s.sunPath, 0, 2)];
	}

	float SunDistance(const RE::Sky* a_sky) const
	{
		if (s.useAlternateSunPath) {
			const auto [sunrise, sunset] = SunHorizonHours(a_sky->currentClimate->timing);
			const float hour = a_sky->currentGameHour;
			const float dayLength = sunset - sunrise;
			const float since = hour >= sunrise ? hour - sunrise : hour + kHoursPerDay - sunrise;
			const float phase = since < dayLength ? std::numbers::pi_v<float> * since / dayLength : std::numbers::pi_v<float> * (1.0f + (since - dayLength) / (kHoursPerDay - dayLength));
			return std::lerp(kSunHorizonDistance, kSunPeakDistance, std::max(std::sin(phase), 0.0f));
		}
		const float d = a_sky->sun->root ? a_sky->sun->root->local.translate.Length() : 0.0f;
		return d < FLT_EPSILON ? kSunPeakDistance : d;
	}

	void SetSunPosition(RE::Sun* a_sun, const RE::NiPoint3& a_dir, float a_distance) const
	{
		const auto position = a_dir * a_distance;
		if (a_sun->root)
			a_sun->root->local.translate = position;
		if (a_sun->sunGlareNode)
			a_sun->sunGlareNode->local.translate = position;
		if (gSunPosition)
			*gSunPosition = position;
	}

	// fades the disc and glare in from the effective horizon (Sun::Update's clock-based fade runs on well after sunrise)
	static void FadeSunAtHorizon(const RE::Sky* a_sky, float a_sunHeight)
	{
		const float fade = std::clamp((a_sunHeight - Radians(kSunDiscFadeStartElevation)) / Radians(kSunDiscFadeElevation), 0.0f, 1.0f);
		const auto  weatherGlare = [](const RE::TESWeather* w, float a_w) { return w ? w->data.sunGlare * kSunGlareScale * a_w : 0.0f; };
		const float glare = weatherGlare(a_sky->currentWeather, a_sky->currentWeatherPct) + weatherGlare(a_sky->lastWeather, 1.0f - a_sky->currentWeatherPct);
		if (auto* p = SkyProperty(a_sky->sun->sunBase.get()))
			p->kBlendColor.alpha = fade;
		if (auto* p = SkyProperty(a_sky->sun->sunGlare.get()))
			p->kBlendColor.alpha = glare * fade;
	}

	void ProcessMoon(const RE::Sky* a_sky, Caster a_type, RE::NiPoint3 a_dirs[], float a_intensities[]) const
	{
		const int idx = static_cast<int>(a_type);
		auto*     moon = a_type == Caster::Masser ? a_sky->masser : a_sky->secunda;
		if (!moon || !moon->root)
			return;
		const auto flags = moon->root->GetFlags();
		const bool hiddenByWeather = flags.any(RE::NiAVObject::Flag::kHidden) && a_sky->skyColor[RE::TESWeather::ColorTypes::kMoonGlare] == RE::NiColor{};
		if (flags.none(RE::NiAVObject::Flag::kDisplayObject) || hiddenByWeather)
			return;
		a_dirs[idx] = MoonAxis(moon->root->local.rotate);
		const bool source = s.moonLightSource == 0 || (s.moonLightSource == 1 && a_type == Caster::Masser) || (s.moonLightSource == 2 && a_type == Caster::Secunda);
		auto*      prop = SkyProperty(moon->moonMesh.get());
		// a moon sinking toward the horizon loses out to one that is still up (Bottled: phase colour alpha = blend alpha)
		if (source && prop)
			a_intensities[idx] = prop->kBlendColor.alpha * HorizonDim(HeightAboveHorizon(a_dirs[idx]));
	}

	void SetSkyRotation(const RE::Sky* a_sky, RE::TESObjectCELL* a_cell)
	{
		// an uninitialised interior has no north-rotation extra data yet: retry next frame
		if (a_cell->IsInteriorCell() && a_cell->cellState.underlying() == 0)
			return;
		currentCell = a_cell;
		currentCellInterior = a_cell->IsInteriorCell();
		currentWorldspace = a_cell->GetRuntimeData().worldSpace;
		const float rotation = a_cell->GetNorthRotation();
		if (rotation == currentSkyRotation || !a_sky->root)
			return;
		currentSkyRotation = rotation;
		skyRotationApplied = true;
		a_sky->root->local.rotate = RE::NiMatrix3{ RE::NiPoint3{ 0.0f, 0.0f, -rotation } };
		RE::NiUpdateData update;
		a_sky->root->Update(update);
	}

	void ResetSkyRotation(const RE::Sky* a_sky)
	{
		currentSkyRotation = FLT_MAX;  // re-enabling reapplies the cell's north rotation
		currentCell = nullptr;
		if (!skyRotationApplied || !a_sky || !a_sky->root)
			return;
		a_sky->root->local.rotate = RE::NiMatrix3{ RE::NiPoint3{ 0.0f, 0.0f, 0.0f } };
		RE::NiUpdateData update;
		a_sky->root->Update(update);
		skyRotationApplied = false;
	}

	// ---- shadow fader: caster choice, caster swings, Somnium shadow steps ----
	static float AlignmentFactor(const RE::NiPoint3& a_current, const RE::NiPoint3& a_target)
	{
		return std::clamp((kAlignmentFadeEndAngle - AngleBetween(a_current, a_target)) / (kAlignmentFadeEndAngle - kAlignmentFadeStartAngle), 0.0f, 1.0f);
	}

	void UpdateFader(const RE::Sky* a_sky, RE::NiPoint3 a_dirs[], float a_intensities[], float a_advance, bool a_immediate)
	{
		const float duration = s.shadowTransitionDuration;
		f.immediateRemaining = duration > 0.0f && a_immediate ? duration : std::max(f.immediateRemaining - a_advance, 0.0f);

		Caster best = Caster::Sun;
		if (sunBelowHorizon) {
			// a moon that gives no light must not hold off the zenith fallback
			const auto lit = [&](Caster c) { return Valid(a_dirs[static_cast<int>(c)]) && a_intensities[static_cast<int>(c)] > 0.0f; };
			const bool masser = lit(Caster::Masser), secunda = lit(Caster::Secunda);
			best = !masser && !secunda ? Caster::Zenith :
			       !masser             ? Caster::Secunda :
			       (!secunda || a_intensities[2] <= a_intensities[1]) ? Caster::Masser : Caster::Secunda;
		}
		const auto casterDir = [&](Caster c) { return c == Caster::Zenith ? kZenith : a_dirs[static_cast<int>(c)]; };

		if (best != f.target) {
			f.source = f.target;
			f.target = best;
			f.startDir = f.currentDir;
			f.startIntensityFactor = f.intensityFactor;
			f.startCasterFade = f.casterFade;
			f.fadeTimer = 0.0f;
			f.transitioning = true;
			f.stepping = false;  // a caster change takes over from a shadow step in progress
		}
		const auto  targetDir = casterDir(f.target);
		const float targetCasterFade = f.target == Caster::Zenith ? 0.0f : 1.0f;
		const auto  apply = [&] { SetLighting(a_sky, f.currentDir); };

		if (!f.transitioning) {
			f.dimDir = targetDir;  // the dim follows the body every frame; the light direction moves in steps
			StepDirection(targetDir);
			f.intensityFactor = 1.0f;
			f.casterFade = targetCasterFade;
			f.immediateRemaining = 0.0f;
			return apply();
		}

		f.fadeTimer = std::min(f.fadeTimer + (f.immediateRemaining > 0.0f ? duration : a_advance), duration);
		const float t = duration > 0.0f ? f.fadeTimer / duration : 1.0f;
		f.currentDir = Lerp(f.startDir, targetDir, t);
		if (f.currentDir.Unitize() <= FLT_EPSILON)  // opposite directions cancel mid-swing: pass straight up
			f.currentDir = kZenith;
		if (t >= 1.0f) {
			f.currentDir = targetDir;
			f.transitioning = false;
			f.immediateRemaining = 0.0f;
		}
		// the zenith is a stand-in: a swing to or from it is dimmed by the real caster's elevation
		if (f.target == Caster::Zenith) {
			const auto sourceDir = casterDir(f.source);
			f.dimDir = Valid(sourceDir) ? sourceDir : f.startDir;
		} else {
			f.dimDir = f.source == Caster::Zenith ? targetDir : f.currentDir;
		}
		f.intensityFactor = std::max(f.startIntensityFactor * AlignmentFactor(f.currentDir, f.startDir), AlignmentFactor(f.currentDir, targetDir));
		f.casterFade = std::lerp(f.startCasterFade, targetCasterFade, t);
		apply();
	}

	// Somnium: move toward a_want only once it is Shadow Step Angle away, gliding over Shadow Step Seconds (smoothstep);
	// between steps the light keeps one direction, so the shadow maps (and what samples them) are stable
	void StepDirection(const RE::NiPoint3& a_want)
	{
		if (s.shadowStepAngle <= 0.0f) {
			f.currentDir = a_want;
			f.stepping = false;
			return;
		}
		if (!f.stepping) {
			if (AngleBetween(f.currentDir, a_want) < s.shadowStepAngle)
				return;
			f.stepFrom = f.currentDir;
			f.stepTo = a_want;
			f.stepTimer = 0.0f;
			f.stepping = true;
		}
		f.stepTimer += std::max(RE::GetSecondsSinceLastFrame(), 0.0f);
		float t = s.shadowStepSeconds > 0.0f ? std::min(f.stepTimer / s.shadowStepSeconds, 1.0f) : 1.0f;
		if (t >= 1.0f) {
			f.currentDir = f.stepTo;
			f.stepping = false;
			return;
		}
		t = t * t * (3.0f - 2.0f * t);
		f.currentDir = Lerp(f.stepFrom, f.stepTo, t);
		if (f.currentDir.Unitize() <= FLT_EPSILON)
			f.currentDir = f.stepTo;
	}

	void SetLighting(const RE::Sky* a_sky, RE::NiPoint3 a_dir) const
	{
		// steer toward the strike for as long as the flash outshines the caster
		if (flashWeight > 0.0f) {
			a_dir = a_dir + (kZenith - a_dir) * flashWeight;
			if (a_dir.Unitize() <= FLT_EPSILON)
				a_dir = kZenith;
		}
		// never below the minimum shadow elevation
		const float minElev = Radians(s.minShadowElevation);
		if (std::asin(std::clamp(a_dir.z, -1.0f, 1.0f)) < minElev) {
			const float heading = std::atan2(a_dir.y, a_dir.x);
			a_dir = { std::cos(minElev) * std::cos(heading), std::cos(minElev) * std::sin(heading), std::sin(minElev) };
		}
		auto& m = a_sky->sun->light->local.rotate;
		m.entry[0][0] = -a_dir.x;
		m.entry[1][0] = -a_dir.y;
		m.entry[2][0] = -a_dir.z;
		RE::NiUpdateData update;
		a_sky->sun->light->Update(update);
	}

	// ---- state ----
	inline static RE::NiPoint3* gSunPosition = nullptr;
	RE::Setting*       sunAlphaTransTime = nullptr;
	RE::Setting*       weatherFlashDirectional = nullptr;
	bool               hooked = false, resolved = false, conflict = false;
	bool               active = false, sunBelowHorizon = false, immediateReady = false;
	std::atomic<bool>  gameLoadRequested{ false };
	RE::TESObjectCELL* currentCell = nullptr;
	bool               currentCellInterior = false;
	RE::TESWorldSpace* currentWorldspace = nullptr;
	bool               worldspaceChecked = false, worldspaceDisabled = false;
	float              sunAngle = 90.0f - 35.0f;
	float              currentSkyRotation = FLT_MAX;
	bool               skyRotationApplied = false;
	float              lastGameHour = -1.0f;
	float              currentDim = 1.0f, moonlightFade = 0.0f, twilightCap = 0.0f, flashWeight = 0.0f;
	float              lastStepDegrees = 0.0f;
	ShadowFader        f;
	const char*        status = "waiting for the first sky update";
};

static Feature::Registrar<SkySyncFeature> reg;

void SkySync_OnSkyUpdateColors(RE::Sky* a_sky) { SkySyncFeature::Self().OnSkyUpdateColors(a_sky); }
void SkySync_RequestGameLoad() { SkySyncFeature::Self().RequestGameLoad(); }
