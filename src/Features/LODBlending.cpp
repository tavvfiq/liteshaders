// LOD Blending: port of Bottled Shaders src/Features/LODBlending.cpp (GPL-3.0). Brightness / gamma for LOD terrain and
// LOD objects so they match the full-detail cells next to them, and an option to drop the vertex colours of near terrain
// (pairs with xLODGen terrain LOD generated at vertex colour intensity 0). Shader side: Lighting.hlsl LOD_BLENDING,
// settings at b6 FeatureData.lodBlendingSettings (offset guarded by tools/compile_test.py).
#include "Feature.h"
#include "SharedData.h"

#include <imgui.h>

namespace
{
	constexpr std::size_t kLODBlendingOffset = 736;  // FeatureData.lodBlendingSettings (fxc; tools/compile_test.py)

	// Common/SharedData.hlsli LODBlendingSettings (CS LODBlending::Settings)
	struct Settings
	{
		float         LODTerrainBrightness = 1;
		float         LODObjectBrightness = 1;
		float         LODObjectSnowBrightness = 1;
		std::uint32_t DisableTerrainVertexColors = 0;
		float         LODTerrainGamma = 1;
		float         LODObjectGamma = 1;
		float         LODObjectSnowGamma = 1;
		float         pad = 0;
	};
	static_assert(sizeof(Settings) == 32);
}

class LODBlending final : public Feature
{
public:
	std::string_view Id() const override { return "LODBlending"; }
	std::string_view DisplayName() const override { return "LOD Blending"; }

	void LoadSettings(const nlohmann::json& a_j) override
	{
		auto& s = settings;
		s.LODTerrainBrightness = a_j.value("LODTerrainBrightness", s.LODTerrainBrightness);
		s.LODObjectBrightness = a_j.value("LODObjectBrightness", s.LODObjectBrightness);
		s.LODObjectSnowBrightness = a_j.value("LODObjectSnowBrightness", s.LODObjectSnowBrightness);
		s.DisableTerrainVertexColors = a_j.value("DisableTerrainVertexColors", s.DisableTerrainVertexColors);
		s.LODTerrainGamma = a_j.value("LODTerrainGamma", s.LODTerrainGamma);
		s.LODObjectGamma = a_j.value("LODObjectGamma", s.LODObjectGamma);
		s.LODObjectSnowGamma = a_j.value("LODObjectSnowGamma", s.LODObjectSnowGamma);
	}

	void SaveSettings(nlohmann::json& a_j) const override
	{
		const auto& s = settings;
		a_j["LODTerrainBrightness"] = s.LODTerrainBrightness;
		a_j["LODObjectBrightness"] = s.LODObjectBrightness;
		a_j["LODObjectSnowBrightness"] = s.LODObjectSnowBrightness;
		a_j["DisableTerrainVertexColors"] = s.DisableTerrainVertexColors;
		a_j["LODTerrainGamma"] = s.LODTerrainGamma;
		a_j["LODObjectGamma"] = s.LODObjectGamma;
		a_j["LODObjectSnowGamma"] = s.LODObjectSnowGamma;
	}

	void Sanitize() override
	{
		const auto clamp = [](float& a_v, float a_lo, float a_hi) { a_v = std::isfinite(a_v) ? std::clamp(a_v, a_lo, a_hi) : 1.0f; };
		auto& s = settings;
		clamp(s.LODTerrainBrightness, 0.01f, 5.f);
		clamp(s.LODObjectBrightness, 0.01f, 5.f);
		clamp(s.LODObjectSnowBrightness, 0.01f, 5.f);
		clamp(s.LODTerrainGamma, 0.1f, 3.f);
		clamp(s.LODObjectGamma, 0.1f, 3.f);
		clamp(s.LODObjectSnowGamma, 0.1f, 3.f);
		s.DisableTerrainVertexColors = s.DisableTerrainVertexColors ? 1u : 0u;
	}

	void DrawSettings() override
	{
		auto& s = settings;
		ImGui::SliderFloat("LOD Terrain Brightness", &s.LODTerrainBrightness, 0.01f, 5.f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
		ImGui::SliderFloat("LOD Object Brightness", &s.LODObjectBrightness, 0.01f, 5.f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
		ImGui::SliderFloat("LOD Object Snow Brightness", &s.LODObjectSnowBrightness, 0.01f, 5.f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
		ImGui::SliderFloat("LOD Terrain Gamma", &s.LODTerrainGamma, 0.1f, 3.f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
		ImGui::SliderFloat("LOD Object Gamma", &s.LODObjectGamma, 0.1f, 3.f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
		ImGui::SliderFloat("LOD Object Snow Gamma", &s.LODObjectSnowGamma, 0.1f, 3.f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
		bool disable = s.DisableTerrainVertexColors != 0;
		if (ImGui::Checkbox("Disable Terrain Vertex Colors", &disable))
			s.DisableTerrainVertexColors = disable ? 1u : 0u;
		if (ImGui::IsItemHovered())
			ImGui::SetTooltip("Drops vertex colouring on nearby terrain. Best with terrain LOD generated in xLODGen at Vertex Color Intensity 0.");
	}

	void ShaderDefines(std::vector<std::pair<std::string, std::string>>& a_out) const override { a_out.emplace_back("LOD_BLENDING", ""); }

	// b6 dedups unchanged bytes, so writing every frame costs nothing
	void FrameBoundary() override { SharedData::SetFeatureData(kLODBlendingOffset, &settings, sizeof(settings)); }

private:
	Settings settings;
};

static Feature::Registrar<LODBlending> reg;
