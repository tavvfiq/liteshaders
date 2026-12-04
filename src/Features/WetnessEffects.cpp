// Wetness Effects: rain wetness, puddles, raindrop splashes / ripples and wall rain on the replaced shaders.
// Base = Bottled Shaders' Wetness Effects (src/Features/WetnessEffects.cpp/.h), the working reference: the replica
// HLSL already carries its shader path (WETNESS_EFFECTS in Lighting / Water / Grass / ... and WetnessEffects/*.hlsli);
// this file supplies what the Bottled C++ supplies:
//   - per frame: rain intensity from the precipitation emitter and the weather's particle density, wetness / puddle
//     wetness from the current / last weather's precipitation fade-in / fade-out (same formulas as Bottled
//     GetRainIntensity / CalculateWeatherWetness / GetCommonBufferData), an unpaused rain timer, the settings with
//     Bottled's per-frame substitutions -> b6 FeatureData wetnessEffectsSettings (offset 256, 240 bytes);
//   - defines WETNESS_EFFECTS (+ WETNESS_RAIN_FLOW with wall rain);
//   - the vanilla water-ripple toggle hook (po3 Splashes of Storms, MIT, via Bottled), skipped when SoS is loaded.
// Not ported (Bottled-only, optional): the "lite" NoWetness pixel variants (a perf shortcut on its deferred path),
// the precipitation-occlusion map at t70 (declared but unread by the current HLSL), the climate-preset UI.
// Skylighting (on in LiteShaders) keeps covered ground dry, as in Bottled.
#include "Feature.h"
#include "Hook.h"
#include "SharedData.h"

#include <imgui.h>

namespace
{
	constexpr std::size_t kWetnessOffset = 256;  // Common/SharedData.hlsli FeatureData.wetnessEffectsSettings
	constexpr float       kMaxRainParticleDensity = 3.0f;  // Bottled MAX_RAIN_PARTICLE_DENSITY

	// Bottled WetnessEffects::Settings (148 B, same order: copied into the GPU struct)
	struct Settings
	{
		std::uint32_t EnableWetnessEffects = 1;
		float         MaxRainWetness = 1.0f;
		float         MaxPuddleWetness = 1.5f;
		float         MaxShoreWetness = 1.0f;
		std::uint32_t ShoreRange = 32;
		float         PuddleRadius = 1.0f;
		float         PuddleMaxAngle = 0.95f;
		float         PuddleMinWetness = 0.85f;
		float         MinRainWetness = 0.65f;
		float         SkinWetness = 0.95f;
		float         WeatherTransitionSpeed = 3.0f;
		std::uint32_t EnableRaindropFx = 1;
		std::uint32_t EnableSplashes = 1;
		std::uint32_t EnableRipples = 1;
		std::uint32_t EnableVanillaRipples = 0;
		float         RaindropFxRange = 1000.0f;
		float         RaindropGridSize = 3.0f;  // Bottled default 4; a fresh Bottled install applies the Nordic preset (3)
		float         RaindropInterval = 1.0f;
		float         RaindropChance = 1.0f;
		float         SplashesLifetime = 10.0f;
		float         SplashesStrength = 1.05f;
		float         SplashesMinRadius = 0.3f;
		float         SplashesMaxRadius = 0.5f;
		float         RippleStrength = 1.0f;
		float         RippleRadius = 1.0f;
		float         RippleBreadth = 0.5f;
		float         RippleLifetime = 0.5f;
		float         TopDownVisibility = 1.0f;
		float         WallRainDensity = 1.0f;
		float         WallRainDropSize = 1.0f;
		float         WallRainSpeed = 1.0f;
		float         WallRainLayering = 1.0f;
		float         WallRainNormalStrength = 2.0f;
		float         WallRainWetness = 1.0f;
		float         WallRainDarkening = 0.65f;
		std::uint32_t EnableWallRain = 0;
		float         WallRainTrailLength = 1.0f;
	};
	static_assert(sizeof(Settings) == 148);

	// Bottled WetnessEffects::PerFrame (240 B)
	struct PerFrame
	{
		std::array<float, 16> OcclusionViewProj{};
		float                 Time = 0.0f;
		float                 Raining = 0.0f;
		float                 Wetness = 0.0f;
		float                 PuddleWetness = 0.0f;
		Settings              settings;
		std::uint32_t         pad0[3]{};
	};
	static_assert(offsetof(PerFrame, settings) == 80 && sizeof(PerFrame) == 240);

	NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(Settings, EnableWetnessEffects, MaxRainWetness, MaxPuddleWetness, MaxShoreWetness, ShoreRange,
		PuddleRadius, PuddleMaxAngle, PuddleMinWetness, MinRainWetness, SkinWetness, WeatherTransitionSpeed, EnableRaindropFx, EnableSplashes,
		EnableRipples, EnableVanillaRipples, RaindropFxRange, RaindropGridSize, RaindropInterval, RaindropChance, SplashesLifetime, SplashesStrength,
		SplashesMinRadius, SplashesMaxRadius, RippleStrength, RippleRadius, RippleBreadth, RippleLifetime, TopDownVisibility, WallRainDensity,
		WallRainDropSize, WallRainSpeed, WallRainLayering, WallRainNormalStrength, WallRainWetness, WallRainDarkening, EnableWallRain, WallRainTrailLength)

	// Bottled SanitizeWallRainSettings
	void SanitizeWallRain(Settings& a_s)
	{
		const Settings d{};
		const auto     fit = [](float v, float fallback, float lo, float hi) { return std::isfinite(v) ? std::clamp(v, lo, hi) : fallback; };
		a_s.EnableWallRain = a_s.EnableWallRain != 0;
		a_s.WallRainDensity = fit(a_s.WallRainDensity, d.WallRainDensity, 0.0f, 3.0f);
		a_s.WallRainDropSize = fit(a_s.WallRainDropSize, d.WallRainDropSize, 0.5f, 2.0f);
		a_s.WallRainTrailLength = fit(a_s.WallRainTrailLength, d.WallRainTrailLength, 0.25f, 2.0f);
		a_s.WallRainSpeed = fit(a_s.WallRainSpeed, d.WallRainSpeed, 0.0f, 2.0f);
		a_s.WallRainLayering = fit(a_s.WallRainLayering, d.WallRainLayering, 0.0f, 2.0f);
		a_s.WallRainNormalStrength = fit(a_s.WallRainNormalStrength, d.WallRainNormalStrength, 0.0f, 4.0f);
		a_s.WallRainWetness = fit(a_s.WallRainWetness, d.WallRainWetness, 0.0f, 2.0f);
		a_s.WallRainDarkening = fit(a_s.WallRainDarkening, d.WallRainDarkening, 0.0f, 1.5f);
	}

	float LinearStep(float a_e0, float a_e1, float a_x)
	{
		if (a_e0 >= a_e1)
			return a_x >= a_e1 ? 1.0f : 0.0f;
		return std::clamp((a_x - a_e0) / (a_e1 - a_e0), 0.0f, 1.0f);
	}

	RE::BSParticleShaderRainEmitter* RainEmitter(const RE::NiPointer<RE::BSGeometry>& a_precip)
	{
		if (!a_precip)
			return nullptr;
		auto* property = netimmerse_cast<RE::BSParticleShaderProperty*>(a_precip->GetGeometryRuntimeData().shaderProperty.get());
		return property && property->particleEmitter ? reinterpret_cast<RE::BSParticleShaderRainEmitter*>(property->particleEmitter) : nullptr;
	}

	// Bottled GetRainIntensity: the weather's particle density (1..3), only for a rain emitter
	float RainIntensity(const RE::NiPointer<RE::BSGeometry>& a_precip, RE::TESWeather* a_weather)
	{
		if (!a_weather || !a_weather->precipitationData)
			return 0.0f;
		auto* rain = RainEmitter(a_precip);
		if (!rain || !rain->emitterType.any(RE::BSParticleShaderEmitter::EMITTER_TYPE::kRain))
			return 0.0f;
		const float density = a_weather->precipitationData->GetSettingValue(RE::BGSShaderParticleGeometryData::DataID::kParticleDensity).f;
		return density > 0.0f ? std::min(1.0f, density / kMaxRainParticleDensity) : 0.0f;
	}

	// Bottled CalculateWeatherWetness
	std::pair<float, float> WeatherWetness(RE::TESWeather* a_weather, float a_pct, bool a_current)
	{
		if (!a_weather || !a_weather->precipitationData || !a_weather->data.flags.any(RE::TESWeather::WeatherDataFlag::kRainy))
			return { 0.0f, 0.0f };
		if (a_current) {
			const float fade = a_weather->data.precipitationBeginFadeIn / 255.0f;
			const float wet = fade == 0.0f ? (a_pct > 0.1f ? 1.0f : 0.0f) : LinearStep(255.0f * (1.0f - fade), 255.0f, a_pct * 255.0f);
			return { wet, wet * wet };
		}
		const float wet = 1.0f - LinearStep(255.0f * (a_weather->data.precipitationEndFadeOut / 255.0f), 255.0f, a_pct * 255.0f);
		return { wet, std::pow(std::max(wet, 1.0f - a_pct), 0.25f) };
	}

	// po3 Splashes of Storms via Bottled: vanilla water ripples follow EnableVanillaRipples while wetness runs
	bool g_ripplesEnabled = false, g_vanillaRipples = false;
	struct ToggleWaterSplashes
	{
		static void thunk(RE::TESWaterSystem* a_water, bool a_enabled, float a_fade)
		{
			if (g_ripplesEnabled)
				a_enabled = a_enabled && g_vanillaRipples;
			for (auto& object : a_water->waterObjects)
				if (object && object->waterRippleObject)
					object->waterRippleObject->SetAppCulled(!a_enabled);
			func(a_water, a_enabled, a_fade);
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};
}

class WetnessEffects final : public Feature
{
public:
	std::string_view Id() const override { return "WetnessEffects"; }
	std::string_view DisplayName() const override { return "Wetness Effects"; }

	void LoadSettings(const nlohmann::json& a_j) override
	{
		settings = a_j.value("settings", Settings{});
		Sanitize();
	}

	void SaveSettings(nlohmann::json& a_j) const override { a_j["settings"] = settings; }

	void Sanitize() override
	{
		SanitizeWallRain(settings);
		UpdateRippleFlags();
	}

	void DrawSettings() override
	{
		auto& s = settings;
		ImGui::TextWrapped("Rain wetness, puddles, raindrop splashes / ripples (Bottled Shaders' Wetness Effects). Needs Skylighting to "
						   "keep covered ground dry.");
		ImGui::Text("Now: raining %.2f, wetness %.2f, puddles %.2f", last.Raining, last.Wetness, last.PuddleWetness);
		bool on = s.EnableWetnessEffects != 0;
		if (ImGui::Checkbox("Enable wetness", &on))
			s.EnableWetnessEffects = on;
		ImGui::SliderFloat("Max rain wetness", &s.MaxRainWetness, 0.0f, 3.0f, "%.2f");
		ImGui::SliderFloat("Max puddle wetness", &s.MaxPuddleWetness, 0.0f, 3.0f, "%.2f");
		ImGui::SliderFloat("Max shore wetness", &s.MaxShoreWetness, 0.0f, 3.0f, "%.2f");
		ImGui::SliderFloat("Puddle radius", &s.PuddleRadius, 0.1f, 4.0f, "%.2f");
		ImGui::SliderFloat("Puddle max angle", &s.PuddleMaxAngle, 0.0f, 1.0f, "%.2f");
		ImGui::SliderFloat("Puddle min wetness", &s.PuddleMinWetness, 0.0f, 1.0f, "%.2f");
		ImGui::SliderFloat("Min rain wetness", &s.MinRainWetness, 0.0f, 1.0f, "%.2f");
		ImGui::SliderFloat("Skin wetness", &s.SkinWetness, 0.0f, 1.0f, "%.2f");
		ImGui::SliderFloat("Weather transition speed", &s.WeatherTransitionSpeed, 0.5f, 10.0f, "%.1f");
		if (ImGui::TreeNode("Raindrops")) {
			const auto toggle = [](const char* a_label, std::uint32_t& a_v) { bool b = a_v != 0; if (ImGui::Checkbox(a_label, &b)) a_v = b; };
			toggle("Raindrop effects", s.EnableRaindropFx);
			toggle("Splashes", s.EnableSplashes);
			toggle("Ripples", s.EnableRipples);
			toggle("Vanilla water ripples", s.EnableVanillaRipples);
			ImGui::SliderFloat("Range", &s.RaindropFxRange, 100.0f, 5000.0f, "%.0f");
			ImGui::SliderFloat("Grid size", &s.RaindropGridSize, 1.0f, 10.0f, "%.1f");
			ImGui::SliderFloat("Interval", &s.RaindropInterval, 0.1f, 2.0f, "%.2f");
			ImGui::SliderFloat("Chance", &s.RaindropChance, 0.0f, 1.0f, "%.2f");
			ImGui::SliderFloat("Splash strength", &s.SplashesStrength, 0.0f, 2.0f, "%.2f");
			ImGui::SliderFloat("Ripple strength", &s.RippleStrength, 0.0f, 2.0f, "%.2f");
			ImGui::SliderFloat("Top-down visibility", &s.TopDownVisibility, 0.0f, 1.0f, "%.2f");
			ImGui::TreePop();
		}
		if (ImGui::TreeNode("Wall rain")) {
			bool wall = s.EnableWallRain != 0;
			if (ImGui::Checkbox("Wall rain (recompiles shaders)", &wall))
				s.EnableWallRain = wall;
			ImGui::SliderFloat("Density", &s.WallRainDensity, 0.0f, 3.0f, "%.2f");
			ImGui::SliderFloat("Darkening", &s.WallRainDarkening, 0.0f, 1.5f, "%.2f");
			ImGui::TreePop();
		}
		if (ImGui::TreeNode("Preview (not saved)")) {
			ImGui::Checkbox("Override wetness", &overrideWetness);
			ImGui::SliderFloat("Wetness##ov", &overrideValues[0], 0.0f, 1.0f, "%.2f");
			ImGui::Checkbox("Override puddles", &overridePuddles);
			ImGui::SliderFloat("Puddles##ov", &overrideValues[1], 0.0f, 1.0f, "%.2f");
			ImGui::Checkbox("Override rain", &overrideRain);
			ImGui::SliderFloat("Rain##ov", &overrideValues[2], 0.0f, 1.0f, "%.2f");
			ImGui::TreePop();
		}
		Sanitize();
	}

	void DrawOverlayStats() override { ImGui::Text("Wetness: rain %.2f wet %.2f", last.Raining, last.Wetness); }

	void ShaderDefines(std::vector<std::pair<std::string, std::string>>& a_out) const override
	{
		a_out.emplace_back("WETNESS_EFFECTS", "");
		if (settings.EnableWallRain)
			a_out.emplace_back("WETNESS_RAIN_FLOW", "");
	}

	void InstallHooks() override
	{
		if (GetModuleHandleW(L"po3_SplashesOfStorms.dll")) {  // Bottled: SoS owns the ripples then
			logger::info("[{}] Splashes of Storms detected: ripple hook skipped", Id());
			return;
		}
		const REL::Relocation<std::uintptr_t> site{ RELOCATION_ID(25638, 26179), REL::VariantOffset(0x238, 0x223, 0x238) };
		if (hook::CallSite<ToggleWaterSplashes>("WetnessEffects TESWaterSystem ripples", site.address()))
			logger::info("[{}] ripple hook installed", Id());
	}

	// Bottled Reset (timer) + GetCommonBufferData, once per frame
	void FrameBoundary() override
	{
		if (!enabled) {
			if (pushed) {  // feature switched off: back to the "not loaded" zeros
				const PerFrame zero{};
				SharedData::SetFeatureData(kWetnessOffset, &zero, sizeof(zero));
				pushed = false;
			}
			return;
		}
		if (auto* ui = RE::UI::GetSingleton(); ui && !ui->GameIsPaused())
			rainTimer += static_cast<std::uint64_t>(std::max(RE::GetSecondsSinceLastFrame(), 0.0f) * 1000000.0f);

		PerFrame d{};
		if (settings.EnableWetnessEffects) {
			if (auto* sky = RE::Sky::GetSingleton()) {
				if (sky->mode.get() == RE::Sky::Mode::kFull) {
					if (auto* precip = sky->precip) {
						if (auto* rain = RainEmitter(precip->currentPrecip ? precip->currentPrecip : precip->lastPrecip))
							std::memcpy(d.OcclusionViewProj.data(), &rain->occlusionProjection, sizeof(d.OcclusionViewProj));
						const float currentRaining = precip->currentPrecip && sky->currentWeather ? RainIntensity(precip->currentPrecip, sky->currentWeather) : 0.0f;
						const float lastRaining = precip->lastPrecip && sky->lastWeather ? RainIntensity(precip->lastPrecip, sky->lastWeather) : 0.0f;
						// the game's own Sky::IsRaining fade thresholds, so effects never lead the rain particles
						float currentWeight = 0.0f, lastWeight = 0.0f;
						if (sky->currentWeather && sky->currentWeather->data.flags.any(RE::TESWeather::WeatherDataFlag::kRainy))
							currentWeight = LinearStep(sky->currentWeather->data.precipitationBeginFadeIn / 255.0f, 1.0f, sky->currentWeatherPct);
						if (sky->lastWeather && sky->lastWeather->data.flags.any(RE::TESWeather::WeatherDataFlag::kRainy))
							lastWeight = 1.0f - LinearStep(0.0f, sky->lastWeather->data.precipitationEndFadeOut / 255.0f, sky->currentWeatherPct);
						d.Raining = currentRaining * currentWeight + lastRaining * lastWeight;
					}
					const auto [cw, cp] = WeatherWetness(sky->currentWeather, sky->currentWeatherPct, true);
					const auto [lw, lp] = WeatherWetness(sky->lastWeather, sky->currentWeatherPct, false);
					d.Wetness = std::min(1.0f, cw + lw);
					d.PuddleWetness = std::min(1.0f, cp + lp);
				}
				if (overrideWetness)
					d.Wetness = overrideValues[0];
				if (overridePuddles)
					d.PuddleWetness = overrideValues[1];
				if (overrideRain)
					d.Raining = overrideValues[2];
			}
		}
		d.Time = static_cast<float>(static_cast<double>(rainTimer) / 1000000.0);

		// Bottled's per-frame substitutions (the HLSL reads several fields as reciprocals)
		const Settings def{};
		const auto     positive = [](float v, float fallback) { return std::isfinite(v) && v > 0.0f ? v : fallback; };
		const float    grid = positive(settings.RaindropGridSize, def.RaindropGridSize);
		const float    interval = positive(settings.RaindropInterval, def.RaindropInterval);
		d.settings = settings;
		SanitizeWallRain(d.settings);
		d.settings.MaxShoreWetness = settings.EnableWetnessEffects ? settings.MaxShoreWetness : 0.0f;
		d.settings.RaindropChance *= d.Raining * d.Raining;
		d.settings.RaindropGridSize = 1.0f / grid;
		d.settings.RaindropInterval = 1.0f / interval;
		d.settings.RippleLifetime = interval / positive(settings.RippleLifetime, def.RippleLifetime);
		d.settings.SplashesLifetime = positive(settings.SplashesLifetime, def.SplashesLifetime);
		d.settings.PuddleRadius = positive(settings.PuddleRadius, def.PuddleRadius);
		d.settings.PuddleMaxAngle = positive(settings.PuddleMaxAngle, def.PuddleMaxAngle);

		if ((d.Raining > 0.0f) != (last.Raining > 0.0f))
			logger::info("[{}] rain {} (intensity {:.2f}, wetness {:.2f})", Id(), d.Raining > 0.0f ? "started" : "stopped", d.Raining, d.Wetness);
		last = d;
		SharedData::SetFeatureData(kWetnessOffset, &d, sizeof(d));
		pushed = true;
	}

private:
	void UpdateRippleFlags()
	{
		g_ripplesEnabled = enabled && settings.EnableWetnessEffects;
		g_vanillaRipples = settings.EnableVanillaRipples != 0;
	}

	Settings      settings;
	PerFrame      last{};
	std::uint64_t rainTimer = 0;
	bool          pushed = false;
	bool          overrideWetness = false, overridePuddles = false, overrideRain = false;
	float         overrideValues[3]{ 1.0f, 1.0f, 1.0f };
};

static Feature::Registrar<WetnessEffects> reg;
