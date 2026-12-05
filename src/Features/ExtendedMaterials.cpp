// Extended Materials (Complex Parallax Materials): port of Bottled Shaders src/Features/ExtendedMaterials.cpp (GPL-3.0).
// Parallax occlusion mapping on parallax meshes, Complex Material env-mask parallax / metals (the meshes PGLite's
// complexmaterial patcher makes), terrain parallax + height blending (Terrain Helper displacement or the legacy
// landscape-alpha mode) and parallax / normal-map self shadows. Shader side: Lighting.hlsl EXTENDED_MATERIALS +
// ExtendedMaterials/*.hlsli; settings at b6 FeatureData.extendedMaterialSettings (offset guarded by tools/compile_test.py).
#include "Feature.h"
#include "SharedData.h"

#include <imgui.h>

namespace
{
	constexpr std::size_t kCPMOffset = 48;  // FeatureData.extendedMaterialSettings (fxc; tools/compile_test.py)

	// Common/SharedData.hlsli CPMSettings (CS ExtendedMaterials::Settings)
	struct alignas(16) Settings
	{
		std::uint32_t EnableComplexMaterial = 1;
		std::uint32_t EnableParallax = 1;
		std::uint32_t EnableTerrain = 0;
		std::uint32_t EnableHeightBlending = 1;
		std::uint32_t EnableShadows = 1;
		std::uint32_t EnableParallaxWarpingFix = 1;
		float         ParallaxQuality = 1.0f;
		std::uint32_t EnableNormalMapShadows = 0;
		float         NormalMapShadowHeightScale = 1.0f;
		float         NormalMapShadowLength = 0.05f;
		float         NormalMapShadowHardness = 10.0f;
		std::uint32_t HeightMapShadowMode = 0;
	};
	static_assert(sizeof(Settings) == 48);

	bool Check(const char* a_label, std::uint32_t& a_value, const char* a_tooltip)
	{
		bool v = a_value != 0;
		const bool changed = ImGui::Checkbox(a_label, &v);
		a_value = v ? 1u : 0u;
		if (ImGui::IsItemHovered())
			ImGui::SetTooltip("%s", a_tooltip);
		return changed;
	}
}

class ExtendedMaterials final : public Feature
{
public:
	std::string_view Id() const override { return "ExtendedMaterials"; }
	std::string_view DisplayName() const override { return "Extended Materials"; }

	void LoadSettings(const nlohmann::json& a_j) override
	{
		auto& s = settings;
		s.EnableComplexMaterial = a_j.value("EnableComplexMaterial", s.EnableComplexMaterial);
		s.EnableParallax = a_j.value("EnableParallax", s.EnableParallax);
		s.EnableTerrain = a_j.value("EnableTerrain", s.EnableTerrain);
		s.EnableHeightBlending = a_j.value("EnableHeightBlending", s.EnableHeightBlending);
		s.EnableShadows = a_j.value("EnableShadows", s.EnableShadows);
		s.EnableParallaxWarpingFix = a_j.value("EnableParallaxWarpingFix", s.EnableParallaxWarpingFix);
		s.ParallaxQuality = a_j.value("ParallaxQuality", s.ParallaxQuality);
		s.EnableNormalMapShadows = a_j.value("EnableNormalMapShadows", s.EnableNormalMapShadows);
		s.NormalMapShadowHeightScale = a_j.value("NormalMapShadowHeightScale", s.NormalMapShadowHeightScale);
		s.NormalMapShadowLength = a_j.value("NormalMapShadowLength", s.NormalMapShadowLength);
		s.NormalMapShadowHardness = a_j.value("NormalMapShadowHardness", s.NormalMapShadowHardness);
		s.HeightMapShadowMode = a_j.value("HeightMapShadowMode", s.HeightMapShadowMode);
	}

	void SaveSettings(nlohmann::json& a_j) const override
	{
		const auto& s = settings;
		a_j["EnableComplexMaterial"] = s.EnableComplexMaterial;
		a_j["EnableParallax"] = s.EnableParallax;
		a_j["EnableTerrain"] = s.EnableTerrain;
		a_j["EnableHeightBlending"] = s.EnableHeightBlending;
		a_j["EnableShadows"] = s.EnableShadows;
		a_j["EnableParallaxWarpingFix"] = s.EnableParallaxWarpingFix;
		a_j["ParallaxQuality"] = s.ParallaxQuality;
		a_j["EnableNormalMapShadows"] = s.EnableNormalMapShadows;
		a_j["NormalMapShadowHeightScale"] = s.NormalMapShadowHeightScale;
		a_j["NormalMapShadowLength"] = s.NormalMapShadowLength;
		a_j["NormalMapShadowHardness"] = s.NormalMapShadowHardness;
		a_j["HeightMapShadowMode"] = s.HeightMapShadowMode;
	}

	void Sanitize() override
	{
		const Settings d{};
		auto&          s = settings;
		const auto     clamp = [](float& a_v, float a_lo, float a_hi, float a_default) { a_v = std::isfinite(a_v) ? std::clamp(a_v, a_lo, a_hi) : a_default; };
		clamp(s.ParallaxQuality, 0.25f, 2.0f, d.ParallaxQuality);
		clamp(s.NormalMapShadowHeightScale, 0.1f, 4.0f, d.NormalMapShadowHeightScale);
		clamp(s.NormalMapShadowLength, 0.005f, 0.25f, d.NormalMapShadowLength);
		clamp(s.NormalMapShadowHardness, 1.0f, 64.0f, d.NormalMapShadowHardness);
		s.HeightMapShadowMode = std::min(s.HeightMapShadowMode, 2u);
		for (auto* b : { &s.EnableComplexMaterial, &s.EnableParallax, &s.EnableTerrain, &s.EnableHeightBlending, &s.EnableShadows,
				 &s.EnableParallaxWarpingFix, &s.EnableNormalMapShadows })
			*b = *b ? 1u : 0u;
	}

	void DrawSettings() override
	{
		auto& s = settings;
		Check("Enable Complex Material", s.EnableComplexMaterial,
			"Complex Material meshes (environment-mask alpha = height): parallax, metals and specular. Modded meshes with an invalid env-mask alpha may warp.");
		ImGui::SeparatorText("Parallax");
		Check("Enable Parallax", s.EnableParallax, "Parallax occlusion mapping on meshes made for parallax.");
		Check("Enable Legacy Terrain", s.EnableTerrain,
			"Terrain parallax from the alpha channel of every landscape diffuse (all landscape textures must support it). Turns on bLandSpecular.");
		Check("Enable Terrain Height Blending", s.EnableHeightBlending, "Landscape textures blend by their parallax height.");
		Check("Enable Parallax Warping Fix", s.EnableParallaxWarpingFix,
			"Less parallax depth on curved / smooth-normal triangles and a softer view ray at grazing angles.");
		ImGui::SliderFloat("Parallax Quality", &s.ParallaxQuality, 0.25f, 2.0f, "%.2fx", ImGuiSliderFlags_AlwaysClamp);
		if (ImGui::IsItemHovered())
			ImGui::SetTooltip("Height samples per pixel (meshes and terrain). Above 1.00x the cost grows with the square; 2.00x is about four times as much.");
		Check("Enable Soft Shadows", s.EnableShadows, "Cheap soft parallax self-shadows from directional and point lights.");
		Check("Enable Normal Mapping Shadows", s.EnableNormalMapShadows, "Self-shadowing traced from the normal map (sun and point lights).");
		if (s.EnableNormalMapShadows) {
			const char* modes[] = { "Parallax Soft Shadows", "Normal Mapping Shadows", "Both" };
			int         mode = static_cast<int>(s.HeightMapShadowMode);
			ImGui::BeginDisabled(!s.EnableShadows);
			if (ImGui::Combo("Height-Mapped Surfaces", &mode, modes, IM_ARRAYSIZE(modes)))
				s.HeightMapShadowMode = static_cast<std::uint32_t>(mode);
			ImGui::EndDisabled();
			ImGui::SliderFloat("Normal Shadow Height Scale", &s.NormalMapShadowHeightScale, 0.1f, 4.0f, "%.2fx", ImGuiSliderFlags_AlwaysClamp);
			ImGui::SliderFloat("Normal Shadow Length", &s.NormalMapShadowLength, 0.005f, 0.25f, "%.3f", ImGuiSliderFlags_AlwaysClamp);
			ImGui::SliderFloat("Normal Shadow Hardness", &s.NormalMapShadowHardness, 1.0f, 64.0f, "%.1f", ImGuiSliderFlags_AlwaysClamp);
		}
	}

	// Lighting.hlsl is the only replaced class with EXTENDED_MATERIALS code; the others ignore the define
	void ShaderDefines(std::vector<std::pair<std::string, std::string>>& a_out) const override { a_out.emplace_back("EXTENDED_MATERIALS", ""); }

	void FrameBoundary() override
	{
		SharedData::SetFeatureData(kCPMOffset, &settings, sizeof(settings));
		// CS DataLoaded: legacy terrain parallax reads the landscape specular path
		if (enabled && settings.EnableTerrain && !landSpecularSet) {
			landSpecularSet = true;
			if (auto* ini = RE::INISettingCollection::GetSingleton()) {
				if (auto* setting = ini->GetSetting("bLandSpecular:Landscape"); setting && !setting->data.b) {
					logger::info("[ExtendedMaterials] bLandSpecular false -> true for legacy terrain parallax");
					setting->data.b = true;
					landSpecularChanged = true;
				}
			}
		}
		if (!(enabled && settings.EnableTerrain))
			RestoreLandSpecular();
	}

	// failed: FrameBoundary no longer runs, so the engine value comes back here
	void FailedFrameBoundary() override { RestoreLandSpecular(); }

	// review TERR-6: legacy terrain parallax off (or the feature failed): the engine's value comes back, only if we set it
	void RestoreLandSpecular()
	{
		landSpecularSet = false;
		if (!std::exchange(landSpecularChanged, false))
			return;
		if (auto* ini = RE::INISettingCollection::GetSingleton())
			if (auto* setting = ini->GetSetting("bLandSpecular:Landscape")) {
				setting->data.b = false;
				logger::info("[ExtendedMaterials] bLandSpecular restored to false");
			}
	}

private:
	Settings settings;
	bool     landSpecularSet = false;
	bool landSpecularChanged = false;  // we turned bLandSpecular on (restore when off)
};

static Feature::Registrar<ExtendedMaterials> reg;
