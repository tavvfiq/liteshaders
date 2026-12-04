// ERLightRig: the "Elden Ring style" light rig and BRDF for the replaced Lighting shader (roadmap step 2,
// docs/ER_MATERIALS_DESIGN.md). Clean-room concepts, no FromSoftware code:
//   - ER BRDF for every material (True PBR included): GGX + Hammon height-correlated visibility + Schlick, with the
//     sun's roughness widened by its angular size (Common/PBRMath.hlsli SpecularMicrofacet and ER Materials' GGX).
//   - opposite light (coloured, from the other side of the sky, follows the sun's brightness), sky fill and ground
//     fill (hemisphere lights coloured by the engine's directional ambient), each with toggle / strength / colour and
//     its own AO weight; wrap diffuse + transmission for skin / cloth / foliage.
//   - per-light AO / contact-shadow weights read by ER AO + contact shadows (ERAOShadows.cpp, roadmap step 3).
//   - lit particles / effects (smoke, dust, snow) take the same rig through a forward-scattering phase function
//     (tools/patches/62-er-particles.patch); unlit / additive glow effects are untouched. Particles receive light,
//     they do not emit it (point lights on particles come from Light Limit Fix's clustered lights).
// HLSL: Data\Shaders\LiteShaders\ERBRDF.hlsli + ERLightRig.hlsli, hooked in by tools/patches/60-er-light-rig.patch
// under LS_ER_RIG. Tunables go to b13 [128, 224) and [240, 256) (LiteShaders/LiteParams.hlsli); pushed whether the
// feature is on or not, because the AO weights there are also read by ER AO.
// Interiors: the engine's directional light is a fixed fake there, so the opposite light is scaled by
// "Interior opposite" (default 0); fills follow the interior ambient and stay on. Menus (inventory 3D): no rig.
// Vanilla character light (camera-attached actor fill, BSShaderManager::State characterLightEnabled): off while the rig
// and Lighting replacement run, like Bottled (SubsurfaceScattering EnableCharacterLighting, default off). Its strength
// comes from the 1x1 mip of an engine image-space texture that follows the last-rendered water-cubemap face, so with
// the cubemap throttle (one face per frame) actors went near-black on single frames (user video 2026-12-02).
#include "Feature.h"
#include "Features/LinearLighting.h"
#include "ShaderCache.h"
#include "SharedData.h"

#include <imgui.h>

namespace
{
	constexpr std::size_t kRigOffset = 128;       // LiteShaders/LiteParams.hlsli RigKey
	constexpr std::size_t kParticleOffset = 240;  // LiteShaders/LiteParams.hlsli RigParticle
	constexpr std::size_t kCharacterOffset = 336;  // LiteShaders/LiteParams.hlsli RigCharacter

	// ---- GPU-side layout (LiteParams.hlsli RigKey .. RigMisc, b13 bytes 128..223) ----
	struct RigParams
	{
		using float4 = std::array<float, 4>;
		float4 key;         // sun widening, key AO weight, key contact-shadow weight, interior opposite scale
		float4 opposite;    // rgb colour x strength, AO weight
		float4 fillSky;     // rgb colour x strength, AO weight
		float4 fillGround;  // rgb colour x strength, AO weight
		float4 wrap;        // skin, cloth, foliage, transmission strength
		float4 misc;        // ambient AO weight, specular AO weight, fill specular, transmission power
	};
	static_assert(sizeof(RigParams) == 96 && kRigOffset + sizeof(RigParams) == 224);  // ER AO apply follows at 224 (LiteParams.hlsli)

	using Color3 = std::array<float, 3>;

	void ReadVec3(const nlohmann::json& a_j, const char* a_key, Color3& a_v)
	{
		if (auto it = a_j.find(a_key); it != a_j.end() && it->is_array() && it->size() == 3)
			for (std::size_t i = 0; i < 3; ++i)
				if ((*it)[i].is_number())
					a_v[i] = (*it)[i].get<float>();
	}

	struct RigLight
	{
		bool   enabled;
		Color3 color;
		float  strength;
		float  aoWeight;
	};

	void LoadLight(const nlohmann::json& a_j, const char* a_key, RigLight& a_l)
	{
		auto it = a_j.find(a_key);
		if (it == a_j.end() || !it->is_object())
			return;
		a_l.enabled = it->value("enabled", a_l.enabled);
		ReadVec3(*it, "color", a_l.color);
		a_l.strength = it->value("strength", a_l.strength);
		a_l.aoWeight = it->value("aoWeight", a_l.aoWeight);
	}

	void SaveLight(nlohmann::json& a_j, const char* a_key, const RigLight& a_l)
	{
		a_j[a_key] = { { "enabled", a_l.enabled }, { "color", a_l.color }, { "strength", a_l.strength }, { "aoWeight", a_l.aoWeight } };
	}

	// sRGB picker colour -> working space, x strength; zero when off
	RigParams::float4 Pack(const RigLight& a_l)
	{
		if (!a_l.enabled)
			return { 0, 0, 0, a_l.aoWeight };
		const auto c = LinearLighting::ToWorking({ a_l.color[0], a_l.color[1], a_l.color[2] });
		return { c.red * a_l.strength, c.green * a_l.strength, c.blue * a_l.strength, a_l.aoWeight };
	}

	bool DrawLight(const char* a_label, RigLight& a_l, float a_maxStrength)
	{
		bool changed = false;
		ImGui::PushID(a_label);
		ImGui::SeparatorText(a_label);
		changed |= ImGui::Checkbox("Enabled##light", &a_l.enabled);
		ImGui::BeginDisabled(!a_l.enabled);
		changed |= ImGui::ColorEdit3("Colour", a_l.color.data());
		changed |= ImGui::SliderFloat("Strength", &a_l.strength, 0.0f, a_maxStrength, "%.2f");
		changed |= ImGui::SliderFloat("AO weight", &a_l.aoWeight, 0.0f, 1.0f, "%.2f");
		ImGui::EndDisabled();
		ImGui::PopID();
		return changed;
	}
}

class ERLightRig final : public Feature
{
public:
	std::string_view Id() const override { return "ERLightRig"; }
	std::string_view DisplayName() const override { return "Elden Ring Light Rig"; }

	struct Settings
	{
		float keyWiden = 0.04f;        // added to GGX alpha for the sun / moon
		float keyAOWeight = 0.2f;      // ER AO on the key light (direct light keeps most of its energy)
		float keyShadowWeight = 1.0f;  // ER contact shadow on the key light
		float interiorOpposite = 0.0f;

		RigLight opposite{ true, { 0.55f, 0.65f, 0.90f }, 0.25f, 0.6f };
		RigLight fillSky{ true, { 1.0f, 1.0f, 1.0f }, 0.3f, 1.0f };
		RigLight fillGround{ true, { 0.9f, 0.8f, 0.7f }, 0.15f, 1.0f };

		float wrapSkin = 0.5f;
		float wrapCloth = 0.3f;
		float wrapFoliage = 0.5f;
		float transmission = 0.5f;
		float transmissionPower = 8.0f;

		float ambientAOWeight = 1.0f;
		float specularAOWeight = 0.7f;
		float fillSpecular = 0.5f;

		float particlePhase = 0.35f;     // forward scattering of lit particles (0 = vanilla flat)
		float particleStrength = 1.0f;   // rig on lit particles (0 = vanilla)

		RigLight character{ true, { 1.0f, 1.0f, 1.0f }, 1.0f, 0.5f };  // camera-side fill on actors, x average ambient
		bool vanillaCharacterLight = false;  // engine camera fill on actors (flickers with the cubemap throttle)
		bool thinGlint = true;  // ER BRDF on True PBR glint / thin-surface lobes (LS_ER_THIN_GLINT, patch 80): ER shading on the CS PBR base
	};

	void LoadSettings(const nlohmann::json& a_j) override
	{
		auto& s = settings;
		s.keyWiden = a_j.value("keyWiden", s.keyWiden);
		s.keyAOWeight = a_j.value("keyAOWeight", s.keyAOWeight);
		s.keyShadowWeight = a_j.value("keyShadowWeight", s.keyShadowWeight);
		s.interiorOpposite = a_j.value("interiorOpposite", s.interiorOpposite);
		LoadLight(a_j, "opposite", s.opposite);
		LoadLight(a_j, "fillSky", s.fillSky);
		LoadLight(a_j, "fillGround", s.fillGround);
		s.wrapSkin = a_j.value("wrapSkin", s.wrapSkin);
		s.wrapCloth = a_j.value("wrapCloth", s.wrapCloth);
		s.wrapFoliage = a_j.value("wrapFoliage", s.wrapFoliage);
		s.transmission = a_j.value("transmission", s.transmission);
		s.transmissionPower = a_j.value("transmissionPower", s.transmissionPower);
		s.ambientAOWeight = a_j.value("ambientAOWeight", s.ambientAOWeight);
		s.specularAOWeight = a_j.value("specularAOWeight", s.specularAOWeight);
		s.fillSpecular = a_j.value("fillSpecular", s.fillSpecular);
		s.particlePhase = a_j.value("particlePhase", s.particlePhase);
		s.particleStrength = a_j.value("particleStrength", s.particleStrength);
		LoadLight(a_j, "character", s.character);
		s.vanillaCharacterLight = a_j.value("vanillaCharacterLight", s.vanillaCharacterLight);
		s.thinGlint = a_j.value("thinGlint", s.thinGlint);
	}

	void SaveSettings(nlohmann::json& a_j) const override
	{
		const auto& s = settings;
		a_j["keyWiden"] = s.keyWiden;
		a_j["keyAOWeight"] = s.keyAOWeight;
		a_j["keyShadowWeight"] = s.keyShadowWeight;
		a_j["interiorOpposite"] = s.interiorOpposite;
		SaveLight(a_j, "opposite", s.opposite);
		SaveLight(a_j, "fillSky", s.fillSky);
		SaveLight(a_j, "fillGround", s.fillGround);
		a_j["wrapSkin"] = s.wrapSkin;
		a_j["wrapCloth"] = s.wrapCloth;
		a_j["wrapFoliage"] = s.wrapFoliage;
		a_j["transmission"] = s.transmission;
		a_j["transmissionPower"] = s.transmissionPower;
		a_j["ambientAOWeight"] = s.ambientAOWeight;
		a_j["specularAOWeight"] = s.specularAOWeight;
		a_j["fillSpecular"] = s.fillSpecular;
		a_j["particlePhase"] = s.particlePhase;
		a_j["particleStrength"] = s.particleStrength;
		SaveLight(a_j, "character", s.character);
		a_j["vanillaCharacterLight"] = s.vanillaCharacterLight;
		a_j["thinGlint"] = s.thinGlint;
	}

	// hand-edited files: no NaN, no negative light, weights in [0, 1], a power the shader can raise to
	void Sanitize() override
	{
		auto& s = settings;
		const Settings d{};
		auto clamp = [](float& v, float def, float lo, float hi) { v = std::isfinite(v) ? std::clamp(v, lo, hi) : def; };
		clamp(s.keyWiden, d.keyWiden, 0.0f, 0.5f);
		clamp(s.keyAOWeight, d.keyAOWeight, 0.0f, 1.0f);
		clamp(s.keyShadowWeight, d.keyShadowWeight, 0.0f, 1.0f);
		clamp(s.interiorOpposite, d.interiorOpposite, 0.0f, 1.0f);
		for (auto* l : { &s.opposite, &s.fillSky, &s.fillGround, &s.character }) {
			for (auto& c : l->color)
				clamp(c, 1.0f, 0.0f, 1.0f);
			clamp(l->strength, 0.0f, 0.0f, 4.0f);
			clamp(l->aoWeight, 1.0f, 0.0f, 1.0f);
		}
		clamp(s.wrapSkin, d.wrapSkin, 0.0f, 1.0f);
		clamp(s.wrapCloth, d.wrapCloth, 0.0f, 1.0f);
		clamp(s.wrapFoliage, d.wrapFoliage, 0.0f, 1.0f);
		clamp(s.transmission, d.transmission, 0.0f, 4.0f);
		clamp(s.transmissionPower, d.transmissionPower, 1.0f, 64.0f);
		clamp(s.ambientAOWeight, d.ambientAOWeight, 0.0f, 1.0f);
		clamp(s.specularAOWeight, d.specularAOWeight, 0.0f, 1.0f);
		clamp(s.fillSpecular, d.fillSpecular, 0.0f, 2.0f);
		clamp(s.particlePhase, d.particlePhase, 0.0f, 0.6f);  // HG forward peak at g 0.6 is ~10x the average
		clamp(s.particleStrength, d.particleStrength, 0.0f, 1.0f);
		Push();
	}

	void DrawSettings() override
	{
		auto& s = settings;
		bool changed = false;
		if (ImGui::Button("Reset to defaults")) {
			s = Settings{};
			changed = true;
		}
		ImGui::TextWrapped("ER-style lighting: opposite light + sky / ground fills next to the sun, ER BRDF on every material "
						   "(True PBR included), wrap and transmission for skin, cloth and foliage. Interiors: no opposite "
						   "light by default (the interior sun is a fake).");

		ImGui::SeparatorText("Key light (sun / moon)");
		changed |= ImGui::SliderFloat("Light size (roughness widening)", &s.keyWiden, 0.0f, 0.5f, "%.3f");
		changed |= ImGui::SliderFloat("AO weight##key", &s.keyAOWeight, 0.0f, 1.0f, "%.2f");
		changed |= ImGui::SliderFloat("Contact-shadow weight", &s.keyShadowWeight, 0.0f, 1.0f, "%.2f");

		changed |= DrawLight("Opposite light", s.opposite, 2.0f);
		changed |= ImGui::SliderFloat("Interior opposite", &s.interiorOpposite, 0.0f, 1.0f, "%.2f");
		changed |= DrawLight("Sky fill", s.fillSky, 2.0f);
		changed |= DrawLight("Ground fill", s.fillGround, 2.0f);
		changed |= ImGui::SliderFloat("Fill specular", &s.fillSpecular, 0.0f, 2.0f, "%.2f");

		ImGui::SeparatorText("Wrap / transmission (rig lights)");
		changed |= ImGui::SliderFloat("Skin / subsurface wrap", &s.wrapSkin, 0.0f, 1.0f, "%.2f");
		changed |= ImGui::SliderFloat("Cloth wrap", &s.wrapCloth, 0.0f, 1.0f, "%.2f");
		changed |= ImGui::SliderFloat("Foliage wrap", &s.wrapFoliage, 0.0f, 1.0f, "%.2f");
		changed |= ImGui::SliderFloat("Transmission", &s.transmission, 0.0f, 4.0f, "%.2f");
		changed |= ImGui::SliderFloat("Transmission power", &s.transmissionPower, 1.0f, 64.0f, "%.1f");

		ImGui::SeparatorText("Occlusion weights (ER AO)");
		changed |= ImGui::SliderFloat("Ambient", &s.ambientAOWeight, 0.0f, 1.0f, "%.2f");
		changed |= ImGui::SliderFloat("Reflections / specular", &s.specularAOWeight, 0.0f, 1.0f, "%.2f");

		ImGui::SeparatorText("Lit particles / effects");
		changed |= ImGui::SliderFloat("Rig strength##particles", &s.particleStrength, 0.0f, 1.0f, "%.2f");
		changed |= ImGui::SliderFloat("Forward scattering", &s.particlePhase, 0.0f, 0.6f, "%.2f");

		changed |= DrawLight("Character fill", s.character, 4.0f);
		if (ImGui::IsItemHovered())
			ImGui::SetTooltip("Soft light from the camera on actors, scaled by the scene's ambient.");

		ImGui::SeparatorText("Vanilla");
		ImGui::Checkbox("Vanilla character light", &s.vanillaCharacterLight);
		ImGui::Checkbox("ER BRDF on True PBR glint / thin surfaces", &s.thinGlint);
		if (ImGui::IsItemHovered())
			ImGui::SetTooltip("The engine's camera-attached fill light on actors. Off: the rig's sky / ground fills light them.\n"
							  "Its brightness follows the water reflection cubemap, so with the cubemap throttle on it makes\n"
							  "actors flash dark on single frames.");

		if (changed)
			Sanitize();
	}

	void SetupResources() override { Push(); }

	// every frame, enabled or not: the engine flag is ours to restore when the rig or Lighting replacement is off
	void FrameBoundary() override { SetCharacterLight(!enabled || !ShaderCache::Enabled(RE::BSShader::Type::Lighting) || settings.vanillaCharacterLight); }
	void FailedFrameBoundary() override { SetCharacterLight(true); }

	void ShaderDefines(std::vector<std::pair<std::string, std::string>>& a_out) const override
	{
		a_out.emplace_back("LS_ER_RIG", "1");
		if (settings.thinGlint)
			a_out.emplace_back("LS_ER_THIN_GLINT", "1");
	}

private:
	static void SetCharacterLight(bool a_on)
	{
		auto& state = RE::BSShaderManager::State::GetSingleton();
		if (state.characterLightEnabled != a_on) {
			state.characterLightEnabled = a_on;
			logger::info("[ERLightRig] vanilla character light {}", a_on ? "on" : "off");
		}
	}

	void Push() const
	{
		const auto& s = settings;
		RigParams p{};
		p.key = { s.keyWiden, s.keyAOWeight, s.keyShadowWeight, s.interiorOpposite };
		p.opposite = Pack(s.opposite);
		p.fillSky = Pack(s.fillSky);
		p.fillGround = Pack(s.fillGround);
		p.wrap = { s.wrapSkin, s.wrapCloth, s.wrapFoliage, s.transmission };
		p.misc = { s.ambientAOWeight, s.specularAOWeight, s.fillSpecular, s.transmissionPower };
		SharedData::SetLiteParams(&p, sizeof(p), kRigOffset);
		const std::array<float, 4> particle{ s.particlePhase, s.particleStrength, 0.0f, 0.0f };
		SharedData::SetLiteParams(particle.data(), sizeof(particle), kParticleOffset);
		const auto character = Pack(s.character);
		SharedData::SetLiteParams(character.data(), sizeof(character), kCharacterOffset);
	}

	Settings settings;
};

static Feature::Registrar<ERLightRig> reg;
