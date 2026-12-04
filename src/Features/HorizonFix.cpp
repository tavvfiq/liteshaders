// Horizon Fix: port of Bottled Shaders src/Features/HorizonFix.cpp (GPL-3.0), the shader side of the HorizonFix SKSE
// plugin. The plugin fills the gap between the farthest water and the sky with a skirt of distant water tiles that lie
// beyond the far clip plane; the replica Water.hlsl (HORIZON_FIX) folds them back onto the far plane and shades them as
// bottomless where nothing rendered behind. Only while HorizonFix.dll is loaded (checked at kPostPostLoad, when every
// SKSE plugin is in); without it water keeps the vanilla far-clip look. b6 horizonFixSettings.farWaterDistance carries
// the plugin's reach (read by the CS Exponential Height Fog path, which LiteShaders does not have).
// Optional override of the plugin's runtime options through its exports (blend band, band degrees, skirt radius, rim
// quality); unticked, the plugin runs on its own HorizonFix.ini. LiteShaders never writes HorizonFix.ini.
// Not ported: hiding the band while Exponential Height Fog runs (no EHF in LiteShaders), Scene Manager integration.
#include "Feature.h"
#include "SharedData.h"

#include <imgui.h>

namespace
{
	constexpr std::size_t kHorizonFixOffset = 2336;  // FeatureData.horizonFixSettings (fxc; tools/compile_test.py)
	constexpr float       kMaxBlendDegrees = 5.0f;
	constexpr int         kMinSkirtRadius = 524288;  // the plugin raises any smaller radius to four LOD32 blocks
	constexpr int         kMaxSkirtRadius = 5000000;
	constexpr int         kMaxRimQuality = 6;

	struct alignas(16) Buffer
	{
		float farWaterDistance = 0.0f;
		float pad[3]{};
	};
	static_assert(sizeof(Buffer) == 16);
}

class HorizonFix final : public Feature
{
public:
	std::string_view Id() const override { return "HorizonFix"; }
	std::string_view DisplayName() const override { return "Horizon Fix"; }

	void LoadSettings(const nlohmann::json& a_j) override
	{
		overrideSettings = a_j.value("OverrideHorizonFixSettings", overrideSettings);
		blendBand = a_j.value("HorizonBlendBand", blendBand);
		blendDegrees = a_j.value("HorizonBlendDegrees", blendDegrees);
		skirtRadius = a_j.value("WaterSkirtRadius", skirtRadius);
		rimQuality = a_j.value("WaterSkirtRimQuality", rimQuality);
	}

	void SaveSettings(nlohmann::json& a_j) const override
	{
		a_j["OverrideHorizonFixSettings"] = overrideSettings;
		a_j["HorizonBlendBand"] = blendBand;
		a_j["HorizonBlendDegrees"] = blendDegrees;
		a_j["WaterSkirtRadius"] = skirtRadius;
		a_j["WaterSkirtRimQuality"] = rimQuality;
	}

	void Sanitize() override
	{
		blendDegrees = std::isfinite(blendDegrees) ? std::clamp(blendDegrees, 0.0f, kMaxBlendDegrees) : 1.5f;
		skirtRadius = std::clamp(skirtRadius, kMinSkirtRadius, kMaxSkirtRadius);
		rimQuality = std::clamp(rimQuality, 0, kMaxRimQuality);
	}

	void DrawSettings() override
	{
		ImGui::TextWrapped("Shader support for the HorizonFix plugin's far water. Status: %s", module ? "HorizonFix.dll loaded" : "HorizonFix.dll not installed (inactive)");
		if (!module || (!setBand && !setDegrees && !setRadius && !setRim))
			return;
		ImGui::Checkbox("Override HorizonFix Settings", &overrideSettings);
		if (ImGui::IsItemHovered())
			ImGui::SetTooltip("Use the options below instead of HorizonFix.ini. Unticked, HorizonFix runs on its own INI settings.");
		ImGui::BeginDisabled(!overrideSettings);
		if (setBand)
			ImGui::Checkbox("Horizon Blend Band", &blendBand);
		if (setDegrees)
			ImGui::SliderFloat("Horizon Blend Degrees", &blendDegrees, 0.0f, kMaxBlendDegrees, "%.2f", ImGuiSliderFlags_AlwaysClamp);
		if (setRadius)
			ImGui::SliderInt("Water Skirt Radius", &skirtRadius, kMinSkirtRadius, kMaxSkirtRadius, "%d", ImGuiSliderFlags_AlwaysClamp);
		if (setRim)
			ImGui::SliderInt("Water Skirt Rim Quality", &rimQuality, 0, kMaxRimQuality, "%d", ImGuiSliderFlags_AlwaysClamp);
		ImGui::EndDisabled();
	}

	// Water (and Sky, inert without EHF) only have HORIZON_FIX code; without the plugin the define stays off
	void ShaderDefines(std::vector<std::pair<std::string, std::string>>& a_out) const override
	{
		if (module)
			a_out.emplace_back("HORIZON_FIX", "");
	}

	// kPostPostLoad: every SKSE plugin is loaded; resolve the plugin and its exports (each may predate the plugin version)
	void InstallHooks() override
	{
		module = GetModuleHandleW(L"HorizonFix.dll");
		if (!module) {
			logger::info("[HorizonFix] HorizonFix plugin not detected, compatibility disabled");
			return;
		}
		const auto get = [this](const char* a_name) { return GetProcAddress(module, a_name); };
		farWater = reinterpret_cast<float (*)()>(get("HorizonFix_GetFarWaterDistance"));
		if (get("HorizonFix_ResetHorizonBand")) {
			setBand = reinterpret_cast<bool (*)(bool)>(get("HorizonFix_SetHorizonBandEnabled"));
			resetBand = reinterpret_cast<bool (*)()>(get("HorizonFix_ResetHorizonBand"));
		}
		if (get("HorizonFix_GetHorizonBlendDegrees") && get("HorizonFix_ResetHorizonBlendDegrees")) {
			setDegrees = reinterpret_cast<void (*)(float)>(get("HorizonFix_SetHorizonBlendDegrees"));
			resetDegrees = reinterpret_cast<void (*)()>(get("HorizonFix_ResetHorizonBlendDegrees"));
		}
		if (get("HorizonFix_GetWaterSkirtRadius") && get("HorizonFix_ResetWaterSkirtRadius")) {
			setRadius = reinterpret_cast<void (*)(float)>(get("HorizonFix_SetWaterSkirtRadius"));
			resetRadius = reinterpret_cast<void (*)()>(get("HorizonFix_ResetWaterSkirtRadius"));
		}
		if (get("HorizonFix_GetWaterSkirtRimQuality") && get("HorizonFix_ResetWaterSkirtRimQuality")) {
			setRim = reinterpret_cast<void (*)(int)>(get("HorizonFix_SetWaterSkirtRimQuality"));
			resetRim = reinterpret_cast<void (*)()>(get("HorizonFix_ResetWaterSkirtRimQuality"));
		}
		logger::info("[HorizonFix] HorizonFix plugin detected, compatibility enabled (far water distance export {}, runtime options {}/{}/{}/{})",
			farWater ? "yes" : "no", setBand ? "band" : "-", setDegrees ? "degrees" : "-", setRadius ? "radius" : "-", setRim ? "rim" : "-");
	}

	// Present: publish the far-water reach, hand the plugin every option that changed (or its INI value back)
	void FrameBoundary() override
	{
		Buffer b;
		if (module && farWater && enabled)
			b.farWaterDistance = std::max(farWater(), 0.0f);
		SharedData::SetFeatureData(kHorizonFixOffset, &b, sizeof(b));
		if (!module)
			return;
		const bool overriding = enabled && overrideSettings;
		Sync(setBand && resetBand, appliedBandHidden, overriding && !blendBand ? std::optional<bool>(true) : std::nullopt,
			[&](bool) { setBand(false); }, [&] { resetBand(); });
		Sync(setDegrees && resetDegrees, appliedDegrees, overriding ? std::optional<float>(blendDegrees) : std::nullopt,
			[&](float v) { setDegrees(v); }, [&] { resetDegrees(); });
		Sync(setRadius && resetRadius, appliedRadius, overriding ? std::optional<int>(skirtRadius) : std::nullopt,
			[&](int v) { setRadius(static_cast<float>(v)); }, [&] { resetRadius(); });
		Sync(setRim && resetRim, appliedRim, overriding ? std::optional<int>(rimQuality) : std::nullopt,
			[&](int v) { setRim(v); }, [&] { resetRim(); });
	}

private:
	// empty = the plugin's own INI value (how it starts); calls only on a change
	template <class T, class Set, class Reset>
	static void Sync(bool a_available, std::optional<T>& a_applied, std::optional<T> a_want, Set a_set, Reset a_reset)
	{
		if (!a_available || a_want == a_applied)
			return;
		if (a_want)
			a_set(*a_want);
		else
			a_reset();
		a_applied = a_want;
	}

	bool  overrideSettings = false;
	bool  blendBand = true;
	float blendDegrees = 1.5f;
	int   skirtRadius = 2000000;
	int   rimQuality = 0;

	HMODULE module = nullptr;
	float (*farWater)() = nullptr;
	bool (*setBand)(bool) = nullptr;
	bool (*resetBand)() = nullptr;
	void (*setDegrees)(float) = nullptr;
	void (*resetDegrees)() = nullptr;
	void (*setRadius)(float) = nullptr;
	void (*resetRadius)() = nullptr;
	void (*setRim)(int) = nullptr;
	void (*resetRim)() = nullptr;

	std::optional<bool>  appliedBandHidden;
	std::optional<float> appliedDegrees;
	std::optional<int>   appliedRadius;
	std::optional<int>   appliedRim;
};

static Feature::Registrar<HorizonFix> reg;
