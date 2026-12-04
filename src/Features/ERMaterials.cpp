// ERMaterials: "Elden Ring style" material and geometry looks on Skyrim's own data (clean-room concepts,
// no FromSoftware code: ER's shaders need its vertex formats, bindless instance data and matbin params).
//   Skin (LS_ER_SKIN)       Facegen / FacegenRGBTint: wrapped diffuse with a red-shifted scatter band,
//                           two GGX lobes from the vanilla shininess, fresnel rim sheen.
//   Foliage (LS_ER_FOLIAGE) TREE_ANIM: sun light transmitted through leaves toward the viewer + softened N.L.
//   Grass wind (LS_ER_GRASS_WIND) travelling multi-octave gust field added to the vanilla grass sway.
//   Grass light (LS_ER_GRASS_LIGHT) blade occlusion toward the root (height above the instance root) + the mesh's
//                           baked vertex occlusion back, a scaled terrain N.L and sun transmission toward the viewer.
//   ER specular (LS_ER_SPEC) other Lighting materials: normalized GGX + Schlick instead of Blinn-Phong.
// Each concept is a define (toggling one recompiles the shader cache); the math is in
// Data\Shaders\LiteShaders\ERMaterials.hlsli, hooked into the replica HLSL by tools/patches/10-er-materials.patch.
// Tunables go to the b13 LiteShaders buffer via SharedData::SetLiteParams whenever they change.
#include "Feature.h"
#include "Features/LinearLighting.h"
#include "SharedData.h"

#include <imgui.h>

namespace
{
	// ---- GPU-side layout (must match LiteShaders/LiteParams.hlsli, b13 bytes 0..111) ----
	struct Params
	{
		using float4 = std::array<float, 4>;
		float4 skin;         // wrap, scatter strength, second-lobe mix, sheen strength
		float4 skinScatter;  // rgb scatter colour, sheen power
		float4 skinSpec;     // lobe 1 roughness scale, lobe 2 roughness scale, intensity, F0
		float4 foliage;      // transmission strength, transmission power, N.L wrap, vertex-colour influence
		float4 grass;        // amplitude, gust frequency (1/units), gust scale, gust speed (units/s)
		float4 grass2;       // flutter amount, flutter frequency (rad/s), -, -
		float4 spec;         // intensity, roughness scale, F0, -
	};
	static_assert(sizeof(Params) % 16 == 0 && sizeof(Params) <= SharedData::kLiteSSGIOffset);  // b13: SSGI params follow at 112

	// b13 bytes 304..335 (LiteParams.hlsli GrassLight / GrassLight2)
	struct GrassLightParams
	{
		std::array<float, 4> light;   // root light, fade height, vertex-occlusion strength, sun N.L scale
		std::array<float, 4> light2;  // transmission strength, transmission power, -, -
	};
	constexpr std::size_t kGrassLightOffset = 304;
	static_assert(kGrassLightOffset + sizeof(GrassLightParams) <= SharedData::kLiteCBSize);

	void ReadVec3(const nlohmann::json& a_j, const char* a_key, std::array<float, 3>& a_v)
	{
		if (auto it = a_j.find(a_key); it != a_j.end() && it->is_array() && it->size() == 3)
			for (std::size_t i = 0; i < 3; ++i)
				a_v[i] = (*it)[i].get<float>();
	}
}

class ERMaterials final : public Feature
{
public:
	std::string_view Id() const override { return "ERMaterials"; }
	std::string_view DisplayName() const override { return "Elden Ring Materials"; }

	// ---- settings: defaults aim at ER's soft, slightly translucent skin and lively vegetation ----
	struct Settings
	{
		bool skin = true;
		bool foliage = true;
		bool grassWind = true;
		bool grassLight = true;
		bool spec = false;

		float                skinWrap = 0.5f;
		std::array<float, 3> skinScatterColor{ 0.9f, 0.25f, 0.15f };
		float                skinScatter = 0.6f;
		float                skinLobeMix = 0.15f;
		float                skinRough1 = 1.0f;
		float                skinRough2 = 0.5f;
		float                skinSpecIntensity = 1.0f;
		float                skinF0 = 0.028f;
		float                skinSheen = 0.15f;
		float                skinSheenPower = 4.0f;

		float foliageTransmission = 0.6f;
		float foliagePower = 6.0f;
		float foliageWrap = 0.4f;
		float foliageVertexColor = 0.8f;

		float grassAmplitude = 0.6f;
		float grassGustSize = 800.0f;  // units per noise cell (frequency = 1 / size)
		float grassGustScale = 1.0f;
		float grassGustSpeed = 300.0f;  // units/s
		float grassFlutter = 0.15f;
		float grassFlutterFreq = 2.5f;  // rad/s

		// ER grass lighting: vanilla grass is lit like the flat ground facing the sun, with its baked root darkening
		// divided out, so it reads bright and detached from the terrain
		float grassRootLight = 0.35f;     // light left at the root (1 = no blade occlusion)
		float grassFadeHeight = 30.0f;    // units above the root where blade occlusion is gone
		float grassVertexAO = 1.0f;       // baked vertex occlusion strength (0 = CS replica: removed)
		float grassSunScale = 0.75f;      // terrain-normal N.L on the blades
		float grassTransmission = 0.5f;   // sun shining through the blades toward the viewer
		float grassTransPower = 6.0f;

		float specIntensity = 1.0f;
		float specRoughness = 1.0f;
		float specF0 = 0.04f;
	};

	void LoadSettings(const nlohmann::json& a_j) override
	{
		auto& s = settings;
		s.skin = a_j.value("skin", s.skin);
		s.foliage = a_j.value("foliage", s.foliage);
		s.grassWind = a_j.value("grassWind", s.grassWind);
		s.spec = a_j.value("spec", s.spec);
		s.skinWrap = a_j.value("skinWrap", s.skinWrap);
		ReadVec3(a_j, "skinScatterColor", s.skinScatterColor);
		s.skinScatter = a_j.value("skinScatter", s.skinScatter);
		s.skinLobeMix = a_j.value("skinLobeMix", s.skinLobeMix);
		s.skinRough1 = a_j.value("skinRough1", s.skinRough1);
		s.skinRough2 = a_j.value("skinRough2", s.skinRough2);
		s.skinSpecIntensity = a_j.value("skinSpecIntensity", s.skinSpecIntensity);
		s.skinF0 = a_j.value("skinF0", s.skinF0);
		s.skinSheen = a_j.value("skinSheen", s.skinSheen);
		s.skinSheenPower = a_j.value("skinSheenPower", s.skinSheenPower);
		s.foliageTransmission = a_j.value("foliageTransmission", s.foliageTransmission);
		s.foliagePower = a_j.value("foliagePower", s.foliagePower);
		s.foliageWrap = a_j.value("foliageWrap", s.foliageWrap);
		s.foliageVertexColor = a_j.value("foliageVertexColor", s.foliageVertexColor);
		s.grassAmplitude = a_j.value("grassAmplitude", s.grassAmplitude);
		s.grassGustSize = a_j.value("grassGustSize", s.grassGustSize);
		s.grassGustScale = a_j.value("grassGustScale", s.grassGustScale);
		s.grassGustSpeed = a_j.value("grassGustSpeed", s.grassGustSpeed);
		s.grassFlutter = a_j.value("grassFlutter", s.grassFlutter);
		s.grassFlutterFreq = a_j.value("grassFlutterFreq", s.grassFlutterFreq);
		s.grassLight = a_j.value("grassLight", s.grassLight);
		s.grassRootLight = a_j.value("grassRootLight", s.grassRootLight);
		s.grassFadeHeight = a_j.value("grassFadeHeight", s.grassFadeHeight);
		s.grassVertexAO = a_j.value("grassVertexAO", s.grassVertexAO);
		s.grassSunScale = a_j.value("grassSunScale", s.grassSunScale);
		s.grassTransmission = a_j.value("grassTransmission", s.grassTransmission);
		s.grassTransPower = a_j.value("grassTransPower", s.grassTransPower);
		s.specIntensity = a_j.value("specIntensity", s.specIntensity);
		s.specRoughness = a_j.value("specRoughness", s.specRoughness);
		s.specF0 = a_j.value("specF0", s.specF0);
		Sanitize();
	}

	void Sanitize() override
	{
		auto& s = settings;
		// a hand-edited file must not produce a divide by zero or negative wrap (dark seams)
		s.skinWrap = std::clamp(s.skinWrap, 0.0f, 1.0f);
		s.foliageWrap = std::clamp(s.foliageWrap, 0.0f, 1.0f);
		s.skinLobeMix = std::clamp(s.skinLobeMix, 0.0f, 1.0f);
		s.foliageVertexColor = std::clamp(s.foliageVertexColor, 0.0f, 1.0f);
		s.grassGustSize = std::max(s.grassGustSize, 1.0f);
		s.grassRootLight = std::clamp(s.grassRootLight, 0.0f, 1.0f);
		s.grassFadeHeight = std::clamp(s.grassFadeHeight, 1.0f, 200.0f);
		s.grassVertexAO = std::clamp(s.grassVertexAO, 0.0f, 1.0f);
		s.grassSunScale = std::clamp(s.grassSunScale, 0.0f, 2.0f);
		s.grassTransmission = std::clamp(s.grassTransmission, 0.0f, 3.0f);
		s.grassTransPower = std::clamp(s.grassTransPower, 1.0f, 32.0f);
		s.skinF0 = std::clamp(s.skinF0, 0.0f, 1.0f);
		s.specF0 = std::clamp(s.specF0, 0.0f, 1.0f);
		Push();
	}

	void SaveSettings(nlohmann::json& a_j) const override
	{
		const auto& s = settings;
		a_j["skin"] = s.skin;
		a_j["foliage"] = s.foliage;
		a_j["grassWind"] = s.grassWind;
		a_j["spec"] = s.spec;
		a_j["skinWrap"] = s.skinWrap;
		a_j["skinScatterColor"] = s.skinScatterColor;
		a_j["skinScatter"] = s.skinScatter;
		a_j["skinLobeMix"] = s.skinLobeMix;
		a_j["skinRough1"] = s.skinRough1;
		a_j["skinRough2"] = s.skinRough2;
		a_j["skinSpecIntensity"] = s.skinSpecIntensity;
		a_j["skinF0"] = s.skinF0;
		a_j["skinSheen"] = s.skinSheen;
		a_j["skinSheenPower"] = s.skinSheenPower;
		a_j["foliageTransmission"] = s.foliageTransmission;
		a_j["foliagePower"] = s.foliagePower;
		a_j["foliageWrap"] = s.foliageWrap;
		a_j["foliageVertexColor"] = s.foliageVertexColor;
		a_j["grassAmplitude"] = s.grassAmplitude;
		a_j["grassGustSize"] = s.grassGustSize;
		a_j["grassGustScale"] = s.grassGustScale;
		a_j["grassGustSpeed"] = s.grassGustSpeed;
		a_j["grassFlutter"] = s.grassFlutter;
		a_j["grassFlutterFreq"] = s.grassFlutterFreq;
		a_j["grassLight"] = s.grassLight;
		a_j["grassRootLight"] = s.grassRootLight;
		a_j["grassFadeHeight"] = s.grassFadeHeight;
		a_j["grassVertexAO"] = s.grassVertexAO;
		a_j["grassSunScale"] = s.grassSunScale;
		a_j["grassTransmission"] = s.grassTransmission;
		a_j["grassTransPower"] = s.grassTransPower;
		a_j["specIntensity"] = s.specIntensity;
		a_j["specRoughness"] = s.specRoughness;
		a_j["specF0"] = s.specF0;
	}

	// ---- UI: concept toggles change ShaderDefines (the menu recompiles), sliders only re-push b13 ----
	void DrawSettings() override
	{
		auto& s = settings;
		bool changed = false;
		if (ImGui::Button("Reset to defaults")) {
			s = Settings{};
			changed = true;
		}

		ImGui::SeparatorText("Skin (face / head)");
		ImGui::Checkbox("ER skin", &s.skin);
		ImGui::BeginDisabled(!s.skin);
		changed |= ImGui::SliderFloat("Wrap", &s.skinWrap, 0.0f, 1.0f, "%.2f");
		changed |= ImGui::ColorEdit3("Scatter colour", s.skinScatterColor.data());
		changed |= ImGui::SliderFloat("Scatter strength", &s.skinScatter, 0.0f, 2.0f, "%.2f");
		changed |= ImGui::SliderFloat("Sharp lobe mix", &s.skinLobeMix, 0.0f, 1.0f, "%.2f");
		changed |= ImGui::SliderFloat("Broad lobe roughness scale", &s.skinRough1, 0.25f, 2.0f, "%.2f");
		changed |= ImGui::SliderFloat("Sharp lobe roughness scale", &s.skinRough2, 0.1f, 1.5f, "%.2f");
		changed |= ImGui::SliderFloat("Specular intensity##skin", &s.skinSpecIntensity, 0.0f, 4.0f, "%.2f");
		changed |= ImGui::SliderFloat("F0##skin", &s.skinF0, 0.0f, 0.1f, "%.3f");
		changed |= ImGui::SliderFloat("Rim sheen", &s.skinSheen, 0.0f, 1.0f, "%.2f");
		changed |= ImGui::SliderFloat("Rim sheen power", &s.skinSheenPower, 0.5f, 10.0f, "%.1f");
		ImGui::EndDisabled();

		ImGui::SeparatorText("Foliage (trees)");
		ImGui::Checkbox("ER foliage translucency", &s.foliage);
		ImGui::BeginDisabled(!s.foliage);
		changed |= ImGui::SliderFloat("Transmission", &s.foliageTransmission, 0.0f, 3.0f, "%.2f");
		changed |= ImGui::SliderFloat("Transmission power", &s.foliagePower, 1.0f, 32.0f, "%.1f");
		changed |= ImGui::SliderFloat("N.L wrap", &s.foliageWrap, 0.0f, 1.0f, "%.2f");
		changed |= ImGui::SliderFloat("Vertex colour thickness", &s.foliageVertexColor, 0.0f, 1.0f, "%.2f");
		ImGui::EndDisabled();

		ImGui::SeparatorText("Grass wind");
		ImGui::Checkbox("ER grass gusts", &s.grassWind);
		ImGui::BeginDisabled(!s.grassWind);
		changed |= ImGui::SliderFloat("Amplitude", &s.grassAmplitude, 0.0f, 3.0f, "%.2f");
		changed |= ImGui::SliderFloat("Gust size (units)", &s.grassGustSize, 100.0f, 4000.0f, "%.0f");
		changed |= ImGui::SliderFloat("Gust scale", &s.grassGustScale, 0.0f, 3.0f, "%.2f");
		changed |= ImGui::SliderFloat("Gust speed (units/s)", &s.grassGustSpeed, 0.0f, 1500.0f, "%.0f");
		changed |= ImGui::SliderFloat("Flutter", &s.grassFlutter, 0.0f, 1.0f, "%.2f");
		changed |= ImGui::SliderFloat("Flutter frequency", &s.grassFlutterFreq, 0.0f, 10.0f, "%.2f");
		ImGui::EndDisabled();

		ImGui::SeparatorText("Grass lighting");
		ImGui::Checkbox("ER grass lighting", &s.grassLight);
		ImGui::BeginDisabled(!s.grassLight);
		changed |= ImGui::SliderFloat("Root light", &s.grassRootLight, 0.0f, 1.0f, "%.2f");
		if (ImGui::IsItemHovered())
			ImGui::SetTooltip("Light left at the base of the blades. Lower = darker roots, grass sits in the ground.");
		changed |= ImGui::SliderFloat("Root shade height (units)", &s.grassFadeHeight, 1.0f, 200.0f, "%.0f");
		changed |= ImGui::SliderFloat("Baked vertex occlusion", &s.grassVertexAO, 0.0f, 1.0f, "%.2f");
		changed |= ImGui::SliderFloat("Sun on blades", &s.grassSunScale, 0.0f, 2.0f, "%.2f");
		if (ImGui::IsItemHovered())
			ImGui::SetTooltip("Direct sun brightness on grass (vanilla = 1).");
		changed |= ImGui::SliderFloat("Sun transmission", &s.grassTransmission, 0.0f, 3.0f, "%.2f");
		changed |= ImGui::SliderFloat("Transmission power", &s.grassTransPower, 1.0f, 32.0f, "%.1f");
		ImGui::EndDisabled();

		ImGui::SeparatorText("Specular (other materials)");
		ImGui::Checkbox("ER specular (GGX)", &s.spec);
		ImGui::BeginDisabled(!s.spec);
		changed |= ImGui::SliderFloat("Specular intensity", &s.specIntensity, 0.0f, 4.0f, "%.2f");
		changed |= ImGui::SliderFloat("Roughness scale", &s.specRoughness, 0.25f, 2.0f, "%.2f");
		changed |= ImGui::SliderFloat("F0", &s.specF0, 0.0f, 0.1f, "%.3f");
		ImGui::EndDisabled();
		if (changed)
			Push();
	}

	void SetupResources() override { Push(); }

	void ShaderDefines(std::vector<std::pair<std::string, std::string>>& a_out) const override
	{
		const auto& s = settings;
		if (s.skin)
			a_out.emplace_back("LS_ER_SKIN", "1");
		if (s.foliage)
			a_out.emplace_back("LS_ER_FOLIAGE", "1");
		if (s.grassWind)
			a_out.emplace_back("LS_ER_GRASS_WIND", "1");
		if (s.grassLight)
			a_out.emplace_back("LS_ER_GRASS_LIGHT", "1");
		if (s.spec)
			a_out.emplace_back("LS_ER_SPEC", "1");
	}

private:
	// settings -> b13 layout; the SharedData mirror persists, so pushing on change is enough
	void Push() const
	{
		const auto& s = settings;
		Params p{};
		p.skin = { s.skinWrap, s.skinScatter, s.skinLobeMix, s.skinSheen };
		// sRGB picker colour -> working space (LinearLighting re-runs Sanitize, i.e. this Push, when it switches)
		const auto scatter = LinearLighting::ToWorking({ s.skinScatterColor[0], s.skinScatterColor[1], s.skinScatterColor[2] });
		p.skinScatter = { scatter.red, scatter.green, scatter.blue, s.skinSheenPower };
		p.skinSpec = { s.skinRough1, s.skinRough2, s.skinSpecIntensity, s.skinF0 };
		p.foliage = { s.foliageTransmission, s.foliagePower, s.foliageWrap, s.foliageVertexColor };
		p.grass = { s.grassAmplitude, 1.0f / std::max(s.grassGustSize, 1.0f), s.grassGustScale, s.grassGustSpeed };
		p.grass2 = { s.grassFlutter, s.grassFlutterFreq, 0.0f, 0.0f };
		p.spec = { s.specIntensity, s.specRoughness, s.specF0, 0.0f };
		SharedData::SetLiteParams(&p, sizeof(p));
		const GrassLightParams g{ { s.grassRootLight, s.grassFadeHeight, s.grassVertexAO, s.grassSunScale }, { s.grassTransmission, s.grassTransPower, 0.0f, 0.0f } };
		SharedData::SetLiteParams(&g, sizeof(g), kGrassLightOffset);
	}

	Settings settings;
};

static Feature::Registrar<ERMaterials> reg;
