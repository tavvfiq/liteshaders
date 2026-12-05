// ERAtmosphere: "Elden Ring style" distance haze / aerial perspective as an HDR post effect.
// Clean-room: one full-res pass reconstructs each pixel's camera-relative position from depth
// (engine PerFrame CameraViewProjInverse), integrates exponential height fog along the view ray
// analytically (density, height falloff, base height absolute or relative to the camera, start distance),
// and blends toward an in-scattered colour = haze colour x engine ambient + sun colour through a
// Henyey-Greenstein lobe toward SunDirection. Sky gets a reduced amount; interiors use their own
// uniform density. Stands down while ER Volumetric Fog composites (0.9.0 hand-off: both would haze the scene). Runs before ERLightShafts (PostOrder 50 < 100) so rays are not hazed away.
// Shader: Data\Shaders\LiteShaders\ERAtmosphere.hlsl.
#include "D3D.h"
#include "Feature.h"
#include "Features/ERVolumetricFog.h"
#include "Features/LinearLighting.h"
#include "PostProcess.h"

#include <imgui.h>

namespace
{
	// ---- GPU-side layout (must match ERAtmosphere.hlsl AtmoParams) ----
	struct Params
	{
		using float4 = std::array<float, 4>;
		float4 fog;      // density /unit, falloff /unit, base height, start distance
		float4 fog2;     // max opacity, sky amount, interior density /unit, relative base (0/1)
		float4 ambient;  // rgb haze colour * intensity, engine ambient mix
		float4 sun;      // rgb sun tint * intensity, HG g
		float4 misc;     // sky depth, debug view, -, -
	};

	// UI units: density per 10000 game units, falloff per 1000 units (1 unit ~ 1.43 cm)
	constexpr float kDensityUnit = 1.0e-4f;
	constexpr float kFalloffUnit = 1.0e-3f;

	void ReadVec3(const nlohmann::json& a_j, const char* a_key, std::array<float, 3>& a_v)
	{
		if (auto it = a_j.find(a_key); it != a_j.end() && it->is_array() && it->size() == 3)
			for (std::size_t i = 0; i < 3; ++i)
				a_v[i] = (*it)[i].get<float>();
	}
}

class ERAtmosphere final : public Feature
{
public:
	std::string_view Id() const override { return "ERAtmosphere"; }
	std::string_view DisplayName() const override { return "Elden Ring Atmosphere"; }
	bool             IsPostEffect() const override { return true; }
	int              PostOrder() const override { return 50; }

	// ---- settings: defaults give ER's blue-grey distance haze with a warm glow toward the sun ----
	struct Settings
	{
		float                density = 0.12f;       // per 10000 units
		float                heightFalloff = 0.12f;  // per 1000 units
		float                baseHeight = 0.0f;      // units; relative to the camera unless absoluteHeight
		bool                 absoluteHeight = false;
		float                startDistance = 2000.0f;
		float                maxOpacity = 0.85f;
		float                skyAmount = 0.3f;
		float                interiorDensity = 0.2f;  // per 10000 units, uniform
		std::array<float, 3> hazeColor{ 0.62f, 0.7f, 0.84f };
		float                ambientIntensity = 1.0f;
		float                engineAmbientMix = 1.0f;  // 1 = haze colour x engine (DALC) ambient, follows time of day
		std::array<float, 3> sunTint{ 1.0f, 0.86f, 0.66f };
		float                sunIntensity = 0.25f;
		float                anisotropy = 0.6f;  // HG g
		float                skyDepth = 0.999999f;  // as ER fog since 0.11.4: 0.9999 = ridges ~150k units out read as sky
		bool                 debugOpacity = false;
	};

	void LoadSettings(const nlohmann::json& a_j) override
	{
		auto& s = settings;
		s.density = a_j.value("density", s.density);
		s.heightFalloff = a_j.value("heightFalloff", s.heightFalloff);
		s.baseHeight = a_j.value("baseHeight", s.baseHeight);
		s.absoluteHeight = a_j.value("absoluteHeight", s.absoluteHeight);
		s.startDistance = a_j.value("startDistance", s.startDistance);
		s.maxOpacity = a_j.value("maxOpacity", s.maxOpacity);
		s.skyAmount = a_j.value("skyAmount", s.skyAmount);
		s.interiorDensity = a_j.value("interiorDensity", s.interiorDensity);
		ReadVec3(a_j, "hazeColor", s.hazeColor);
		s.ambientIntensity = a_j.value("ambientIntensity", s.ambientIntensity);
		s.engineAmbientMix = a_j.value("engineAmbientMix", s.engineAmbientMix);
		ReadVec3(a_j, "sunTint", s.sunTint);
		s.sunIntensity = a_j.value("sunIntensity", s.sunIntensity);
		s.anisotropy = a_j.value("anisotropy", s.anisotropy);
		s.skyDepth = a_j.value("skyDepth", s.skyDepth);
		if (s.skyDepth == 0.9999f)  // the old default saved in Settings.json: move it to the corrected one (review ER-2)
			s.skyDepth = Settings{}.skyDepth;
		s.debugOpacity = a_j.value("debugOpacity", s.debugOpacity);
		Sanitize();
	}

	void SaveSettings(nlohmann::json& a_j) const override
	{
		const auto& s = settings;
		a_j["density"] = s.density;
		a_j["heightFalloff"] = s.heightFalloff;
		a_j["baseHeight"] = s.baseHeight;
		a_j["absoluteHeight"] = s.absoluteHeight;
		a_j["startDistance"] = s.startDistance;
		a_j["maxOpacity"] = s.maxOpacity;
		a_j["skyAmount"] = s.skyAmount;
		a_j["interiorDensity"] = s.interiorDensity;
		a_j["hazeColor"] = s.hazeColor;
		a_j["ambientIntensity"] = s.ambientIntensity;
		a_j["engineAmbientMix"] = s.engineAmbientMix;
		a_j["sunTint"] = s.sunTint;
		a_j["sunIntensity"] = s.sunIntensity;
		a_j["anisotropy"] = s.anisotropy;
		a_j["skyDepth"] = s.skyDepth;
		a_j["debugOpacity"] = s.debugOpacity;
	}

	// ---- UI ----
	void DrawSettings() override
	{
		auto& s = settings;
		if (ImGui::Button("Reset to defaults"))
			s = Settings{};

		if (standingDown)
			ImGui::TextWrapped("Standing down: ER Volumetric Fog is running and replaces this haze.");
		ImGui::SeparatorText("Height fog");
		ImGui::SliderFloat("Density (per 10k units)", &s.density, 0.0f, 2.0f, "%.3f");
		ImGui::SliderFloat("Height falloff (per 1k units)", &s.heightFalloff, 0.0f, 2.0f, "%.3f");
		ImGui::Checkbox("Absolute base height", &s.absoluteHeight);
		ImGui::SliderFloat(s.absoluteHeight ? "Base height (world Z)" : "Base height (relative to camera)", &s.baseHeight, -20000.0f, 20000.0f, "%.0f");
		ImGui::SliderFloat("Start distance", &s.startDistance, 0.0f, 50000.0f, "%.0f");
		ImGui::SliderFloat("Max opacity", &s.maxOpacity, 0.0f, 1.0f, "%.2f");
		ImGui::SliderFloat("Sky amount", &s.skyAmount, 0.0f, 1.0f, "%.2f");
		ImGui::SliderFloat("Interior density (per 10k units)", &s.interiorDensity, 0.0f, 5.0f, "%.3f");

		ImGui::SeparatorText("Scattering");
		ImGui::ColorEdit3("Haze colour", s.hazeColor.data());
		ImGui::SliderFloat("Ambient intensity", &s.ambientIntensity, 0.0f, 4.0f, "%.2f");
		ImGui::SliderFloat("Engine ambient mix", &s.engineAmbientMix, 0.0f, 1.0f, "%.2f");
		ImGui::ColorEdit3("Sun tint", s.sunTint.data());
		ImGui::SliderFloat("Sun intensity", &s.sunIntensity, 0.0f, 2.0f, "%.2f");
		ImGui::SliderFloat("Sun lobe anisotropy (g)", &s.anisotropy, 0.0f, 0.95f, "%.2f");

		ImGui::SeparatorText("Debug");
		ImGui::SliderFloat("Sky depth", &s.skyDepth, 0.99f, 1.0f, "%.6f");
		ImGui::Checkbox("Show fog opacity", &s.debugOpacity);
		Sanitize();
	}

	// ---- GPU lifetime: shader recompiled on every call (hot reload); no size-dependent textures ----
	void SetupResources() override
	{
		auto ps = PostProcess::CompilePS("ERAtmosphere.hlsl");
		if (!ps)
			throw std::runtime_error("ERAtmosphere.hlsl failed to compile, see the log");
		psFog = std::move(ps);
		if (!paramsCb.Get()) {
			paramsCb.Create(D3D::device);
			if (!paramsCb.Get())
				throw std::runtime_error("ERAtmosphere: constant buffer creation failed");
		}
		logger::info("[{}] shader compiled", Id());
	}

	// ---- per frame: one full-res pass (without depth it degrades to a copy: depth 0 = no fog) ----
	bool PostProcess(PostContext& a_ctx) override
	{
		if (!psFog || !paramsCb.Get()) {
			failed = true;
			failReason = "resources not set up";
			return false;
		}
		const bool fog = ERVolumetricFog_Running();
		if (fog != standingDown)
			logger::info("[{}] {}", Id(), fog ? "standing down: ER Volumetric Fog runs" : "running (ER Volumetric Fog not running)");
		standingDown = fog;
		if (fog)
			return false;  // the chain keeps the input
		const auto& s = settings;
		Params p{};
		p.fog = { s.density * kDensityUnit, s.heightFalloff * kFalloffUnit, s.baseHeight, s.startDistance };
		p.fog2 = { s.maxOpacity, s.skyAmount, s.interiorDensity * kDensityUnit, s.absoluteHeight ? 0.0f : 1.0f };
		// picker colours are sRGB; under Linear Lighting the HDR buffer they mix into is linear
		const auto haze = LinearLighting::ToWorking({ s.hazeColor[0], s.hazeColor[1], s.hazeColor[2] });
		const auto sunTint = LinearLighting::ToWorking({ s.sunTint[0], s.sunTint[1], s.sunTint[2] });
		p.ambient = { haze.red * s.ambientIntensity, haze.green * s.ambientIntensity, haze.blue * s.ambientIntensity, s.engineAmbientMix };
		p.sun = { sunTint.red * s.sunIntensity, sunTint.green * s.sunIntensity, sunTint.blue * s.sunIntensity, s.anisotropy };
		p.misc = { s.skyDepth, s.debugOpacity ? 1.0f : 0.0f, 0.0f, 0.0f };

		auto* c = D3D::context;
		paramsCb.Update(c, p);
		ID3D11Buffer* cb = paramsCb.Get();
		c->PSSetConstantBuffers(0, 1, &cb);
		c->PSSetShaderResources(0, 1, &a_ctx.input);
		PostProcess::DrawFullscreen(psFog.Get(), a_ctx.output, a_ctx.width, a_ctx.height);
		return true;
	}

	void DrawOverlayStats() override { ImGui::Text("ER Atmosphere: %s", standingDown ? "standing down (ER fog runs)" : "running"); }

private:
	bool standingDown = false;

	void Sanitize() override
	{
		auto& s = settings;
		s.density = std::max(s.density, 0.0f);
		s.heightFalloff = std::max(s.heightFalloff, 0.0f);
		s.interiorDensity = std::max(s.interiorDensity, 0.0f);
		s.startDistance = std::max(s.startDistance, 0.0f);
		s.maxOpacity = std::clamp(s.maxOpacity, 0.0f, 1.0f);
		s.skyAmount = std::clamp(s.skyAmount, 0.0f, 1.0f);
		s.anisotropy = std::clamp(s.anisotropy, -0.95f, 0.95f);  // |g| -> 1 makes the HG lobe a spike
	}

	// ---- state ----
	Settings                            settings;
	ComPtr<ID3D11PixelShader>           psFog;
	PostProcess::ConstantBuffer<Params> paramsCb;
};

static Feature::Registrar<ERAtmosphere> reg;
