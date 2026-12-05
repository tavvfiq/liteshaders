// ERTonemap: an "Elden Ring style" tonemap that owns the tonemap stage (replaces vanilla ISHDR).
// Clean-room reimplementation of the structure of FromSoftware's post pipeline using public math:
//   auto exposure (center-weighted log-average luminance, temporal adaptation, EV clamp, compensation)
//   -> bloom (soft-knee bright pass, 13-tap downsample chain, additive tent upsample)
//   -> scene * exposure + bloom -> 3x4 colour matrix -> vignette -> Hejl-Burgess-Dawson filmic -> gamma
//   -> optional 3D LUT grade in display space (ER's ColorGrading is a 16^3 LUT sampled at texel centres).
// LUTs: Data\Shaders\LiteShaders\LUTs\*.dds, either an N^3 volume or an N*N x N 2D strip (blue = tile).
// Per weather / place grade (ER grades per area, gxposteffect ColorGrading_ppo, concept only): the mapping lives in
// Data\Shaders\LiteShaders\LUTs\ColorGrading.json, editable in the menu. Weather keys are Bottled's form keys
// ("0x<local id>~<plugin>", Bottled Utils/Form.cpp FormIdToSpid) or EditorIDs; places are worldspace / interior cell
// EditorIDs (Snow Cover's key), plus one "Interior" LUT (Bottled Scene Manager InteriorOnly layer). Weather changes
// blend with the sky's own weather blend (last -> current weather, currentWeatherPct: Bottled
// CSEditor/SceneManager/SceneSettingsWeather.cpp GetEffectivePreviousWeatherId); place changes fade over
// TransitionSeconds (Bottled kDefaultLocationTransitionSeconds = 5). Bottled itself refuses weather LUTs (a LUT path
// cannot blend in its generic Scene Manager): here two LUTs are sampled and mixed in the shader instead.
// No mapping match = the single LUT picked in the menu (the pre-0.14 behaviour).
// Why: Skyrim's ISHDR curve and imagespace grading look flat next to ER's warm, slightly desaturated
// filmic image; owning the whole pass keeps the look stable regardless of weather imagespaces.
// All passes live in Data\Shaders\LiteShaders\ERTonemap.hlsl, selected by PASS_* defines.
#include "D3D.h"
#include "Feature.h"
#include "Features/LinearLighting.h"
#include "PostProcess.h"

#include <charconv>
#include <cmath>
#include <directxtk/DDSTextureLoader.h>
#include <imgui.h>

namespace
{
	// ---- constants and GPU-side layouts (must match ERTonemap.hlsl cbuffers) ----
	constexpr int           kMaxBloomLevels = 6;
	constexpr std::uint32_t kLumSize = 256;  // metering texture; power of two so the mip chain ends at 1x1
	constexpr std::uint32_t kLumMips = 9;    // 256 -> 1
	constexpr float         kKey = 0.18f;    // middle grey the metered average maps to
	constexpr const char*   kDebugViews[] = { "Off", "Show luminance", "Show bloom", "Show exposure value" };

	struct Params
	{
		using float4 = std::array<float, 4>;
		float4 colorR, colorG, colorB;  // 3x4 colour matrix rows (xyz scale, w offset)
		float4 vignette;                // scale x, scale y, falloff, bias
		float4 exposure;                // compensation multiplier, key, auto (0/1), source gamma
		float4 adapt;                   // min log2 lum, max log2 lum, speed to brighter, speed to darker
		float4 adapt2;                  // delta time, reset (0/1), center weight, output gamma exponent
		float4 bloom;                   // threshold, knee, intensity / levels, radius
		float4 bloomTint;               // rgb tint, vignette strength
		float4 debug;                   // view mode
		float4 lut;                     // strength (0 = off), size N, layout (0 3D, 1 strip), LUT A present (0/1)
		float4 autoEV;                  // strength, max brightening EV, max darkening EV, -
		float4 lutB;                    // weight of LUT B (0 = A only), size N, layout, LUT B present (0/1)
	};

	struct PassParams
	{
		std::array<float, 4> texel;
		std::array<float, 4> params;
	};

	// render target + views; w/h kept for viewport and texel sizes
	struct Target
	{
		ComPtr<ID3D11Texture2D>          tex;
		ComPtr<ID3D11RenderTargetView>   rtv;
		ComPtr<ID3D11ShaderResourceView> srv;
		std::uint32_t                    w = 0, h = 0;
	};

	Target MakeTarget(std::uint32_t a_w, std::uint32_t a_h, DXGI_FORMAT a_fmt, UINT a_mips = 1)
	{
		Target t;
		t.w = a_w;
		t.h = a_h;
		D3D11_TEXTURE2D_DESC d{};
		d.Width = a_w;
		d.Height = a_h;
		d.MipLevels = a_mips;
		d.ArraySize = 1;
		d.Format = a_fmt;
		d.SampleDesc.Count = 1;
		d.Usage = D3D11_USAGE_DEFAULT;
		d.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
		d.MiscFlags = a_mips > 1 ? static_cast<UINT>(D3D11_RESOURCE_MISC_GENERATE_MIPS) : 0u;
		if (FAILED(D3D::device->CreateTexture2D(&d, nullptr, &t.tex)) ||
			FAILED(D3D::device->CreateRenderTargetView(t.tex.Get(), nullptr, &t.rtv)) ||
			FAILED(D3D::device->CreateShaderResourceView(t.tex.Get(), nullptr, &t.srv)))
			throw std::runtime_error(std::format("ERTonemap: cannot create {}x{} render target (format {})", a_w, a_h, static_cast<int>(a_fmt)));
		return t;
	}

	const std::filesystem::path kLutDir = std::filesystem::path("Data") / "Shaders" / "LiteShaders" / "LUTs";
	const std::filesystem::path kGradeMapPath = kLutDir / "ColorGrading.json";
	constexpr float             kDefaultPlaceTransition = 5.0f;  // Bottled kDefaultLocationTransitionSeconds

	// Bottled Util::FormIdToSpid key: "0x<local form id>~<plugin>" (ESL-aware local id)
	std::string FormKey(const RE::TESForm* a_form)
	{
		const auto* file = a_form ? a_form->GetFile(0) : nullptr;
		if (!file)
			return a_form ? std::format("0x{:X}", a_form->GetFormID()) : std::string{};
		return std::format("0x{:X}~{}", a_form->GetLocalFormID(), file->GetFilename());
	}

	// comparable form of a mapping key: lower case, form keys without leading zeros
	std::string NormalizeKey(std::string a_key)
	{
		std::ranges::transform(a_key, a_key.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
		if (const auto tilde = a_key.find('~'); tilde != std::string::npos) {
			std::string_view hex(a_key.data(), tilde);
			if (hex.starts_with("0x"))
				hex.remove_prefix(2);
			std::uint32_t id = 0;
			if (std::from_chars(hex.data(), hex.data() + hex.size(), id, 16).ec == std::errc{})
				return std::format("0x{:x}{}", id, a_key.substr(tilde));
		}
		return a_key;
	}

	const std::string* FindKey(const std::map<std::string, std::string>& a_map, const std::string& a_key)
	{
		if (a_key.empty())
			return nullptr;
		const auto want = NormalizeKey(a_key);
		for (const auto& [key, lut] : a_map)
			if (!lut.empty() && NormalizeKey(key) == want)
				return &lut;
		return nullptr;
	}

	// ---- settings JSON helpers ----
	void ReadVec3(const nlohmann::json& a_j, const char* a_key, std::array<float, 3>& a_v)
	{
		if (auto it = a_j.find(a_key); it != a_j.end() && it->is_array() && it->size() == 3)
			for (std::size_t i = 0; i < 3; ++i)
				a_v[i] = (*it)[i].get<float>();
	}
}

class ERTonemap final : public Feature
{
public:
	std::string_view Id() const override { return "ERTonemap"; }
	std::string_view DisplayName() const override { return "Elden Ring Tonemap"; }
	bool             OwnsTonemap() const override { return true; }

	// ---- settings: defaults give a slightly desaturated, warm, filmic look ----
	struct Settings
	{
		float sourceGamma = 2.2f;

		bool  autoExposure = true;
		float exposureComp = 0.0f;  // EV
		float minLum = -4.0f;       // clamp of the adapted log2 average luminance
		float maxLum = 3.0f;
		float speedUp = 3.0f;       // adapting to a brighter scene
		float speedDown = 1.2f;     // adapting to a darker scene (slower, like eyes)
		float centerWeight = 0.6f;
		// Skyrim weathers are authored for a fixed exposure: full auto (average -> middle grey) lifts fog, dusk and
		// overcast to a flat bright veil. Correct only part of the way, and brighten far less than darken.
		float autoStrength = 0.5f;   // 0 = fixed exposure, 1 = full auto
		float maxBoostEV = 0.5f;     // most auto exposure may brighten
		float maxCutEV = 2.0f;       // most auto exposure may darken

		bool                 bloom = true;
		float                bloomThreshold = 1.0f;  // in exposed linear units (middle grey = 0.18)
		float                bloomKnee = 0.5f;
		float                bloomIntensity = 0.1f;
		float                bloomRadius = 1.0f;
		int                  bloomLevels = kMaxBloomLevels;
		std::array<float, 3> bloomTint{ 1.0f, 0.95f, 0.88f };

		float                saturation = 0.88f;
		std::array<float, 3> tint{ 1.04f, 1.0f, 0.92f };  // per-channel gain
		std::array<float, 3> offset{ 0.0f, 0.0f, 0.0f };  // linear lift

		float vignetteStrength = 0.3f;
		float vignetteScaleX = 1.0f;
		float vignetteScaleY = 1.0f;
		float vignetteFalloff = 0.55f;
		float vignetteBias = -0.25f;

		float displayGamma = 2.2f;
		int   debugView = 0;

		bool        lut = false;
		std::string lutFile = "Identity16.dds";
		float       lutStrength = 1.0f;
		bool        lutByScene = true;  // ColorGrading.json mapping; without a match lutFile applies
	};

	void LoadSettings(const nlohmann::json& a_j) override
	{
		auto& s = settings;
		s.sourceGamma = a_j.value("sourceGamma", s.sourceGamma);
		s.autoExposure = a_j.value("autoExposure", s.autoExposure);
		s.exposureComp = a_j.value("exposureComp", s.exposureComp);
		s.minLum = a_j.value("minLum", s.minLum);
		s.maxLum = a_j.value("maxLum", s.maxLum);
		s.speedUp = a_j.value("speedUp", s.speedUp);
		s.speedDown = a_j.value("speedDown", s.speedDown);
		s.centerWeight = a_j.value("centerWeight", s.centerWeight);
		s.autoStrength = a_j.value("autoStrength", s.autoStrength);
		s.maxBoostEV = a_j.value("maxBoostEV", s.maxBoostEV);
		s.maxCutEV = a_j.value("maxCutEV", s.maxCutEV);
		s.bloom = a_j.value("bloom", s.bloom);
		s.bloomThreshold = a_j.value("bloomThreshold", s.bloomThreshold);
		s.bloomKnee = a_j.value("bloomKnee", s.bloomKnee);
		s.bloomIntensity = a_j.value("bloomIntensity", s.bloomIntensity);
		s.bloomRadius = a_j.value("bloomRadius", s.bloomRadius);
		s.bloomLevels = a_j.value("bloomLevels", s.bloomLevels);
		ReadVec3(a_j, "bloomTint", s.bloomTint);
		s.saturation = a_j.value("saturation", s.saturation);
		ReadVec3(a_j, "tint", s.tint);
		ReadVec3(a_j, "offset", s.offset);
		s.vignetteStrength = a_j.value("vignetteStrength", s.vignetteStrength);
		s.vignetteScaleX = a_j.value("vignetteScaleX", s.vignetteScaleX);
		s.vignetteScaleY = a_j.value("vignetteScaleY", s.vignetteScaleY);
		s.vignetteFalloff = a_j.value("vignetteFalloff", s.vignetteFalloff);
		s.vignetteBias = a_j.value("vignetteBias", s.vignetteBias);
		s.displayGamma = a_j.value("displayGamma", s.displayGamma);
		s.debugView = a_j.value("debugView", s.debugView);
		s.lut = a_j.value("lut", s.lut);
		s.lutFile = a_j.value("lutFile", s.lutFile);
		s.lutStrength = a_j.value("lutStrength", s.lutStrength);
		s.lutByScene = a_j.value("lutByScene", s.lutByScene);
		resetAdapt = true;
	}

	// a hand-edited file or a Ctrl+click typed menu value must not produce div-by-zero gammas, pow(0, -x) = inf -> NaN
	// through bloom / exposure, or out-of-range indices (review ER-9). Feature::LoadAll and DebugQuery call it after
	// LoadSettings, DrawSettings after every frame of edits.
	void Sanitize() override
	{
		auto&          s = settings;
		const Settings d{};
		// a typed "nan" / "inf" passes std::clamp unchanged: back to the default first
		const auto finite = [](float& a_v, float a_default) {
			if (!std::isfinite(a_v))
				a_v = a_default;
		};
		for (auto m : { &Settings::sourceGamma, &Settings::exposureComp, &Settings::minLum, &Settings::maxLum, &Settings::speedUp,
				 &Settings::speedDown, &Settings::centerWeight, &Settings::autoStrength, &Settings::maxBoostEV, &Settings::maxCutEV,
				 &Settings::bloomThreshold, &Settings::bloomKnee, &Settings::bloomIntensity, &Settings::bloomRadius, &Settings::saturation,
				 &Settings::vignetteStrength, &Settings::vignetteScaleX, &Settings::vignetteScaleY, &Settings::vignetteFalloff,
				 &Settings::vignetteBias, &Settings::displayGamma, &Settings::lutStrength })
			finite(s.*m, d.*m);
		for (auto m : { &Settings::bloomTint, &Settings::tint, &Settings::offset })
			for (std::size_t i = 0; i < 3; ++i)
				finite((s.*m)[i], (d.*m)[i]);
		s.exposureComp = std::clamp(s.exposureComp, -16.0f, 16.0f);  // exp2(200) = inf -> NaN in the filmic curve
		s.bloomThreshold = std::max(s.bloomThreshold, 0.0f);
		s.sourceGamma = std::clamp(s.sourceGamma, 0.5f, 4.0f);
		s.displayGamma = std::clamp(s.displayGamma, 0.5f, 4.0f);
		s.bloomLevels = std::clamp(s.bloomLevels, 1, kMaxBloomLevels);
		s.debugView = std::clamp(s.debugView, 0, static_cast<int>(std::size(kDebugViews)) - 1);
		s.bloomKnee = std::max(s.bloomKnee, 0.0f);
		s.lutStrength = std::clamp(s.lutStrength, 0.0f, 1.0f);
		s.autoStrength = std::clamp(s.autoStrength, 0.0f, 1.0f);
		s.maxBoostEV = std::clamp(s.maxBoostEV, 0.0f, 6.0f);
		s.maxCutEV = std::clamp(s.maxCutEV, 0.0f, 8.0f);
		s.speedUp = std::max(s.speedUp, 0.01f);
		s.speedDown = std::max(s.speedDown, 0.01f);
		s.bloomRadius = std::max(s.bloomRadius, 0.01f);
	}

	void SaveSettings(nlohmann::json& a_j) const override
	{
		const auto& s = settings;
		a_j["sourceGamma"] = s.sourceGamma;
		a_j["autoExposure"] = s.autoExposure;
		a_j["exposureComp"] = s.exposureComp;
		a_j["minLum"] = s.minLum;
		a_j["maxLum"] = s.maxLum;
		a_j["speedUp"] = s.speedUp;
		a_j["speedDown"] = s.speedDown;
		a_j["centerWeight"] = s.centerWeight;
		a_j["autoStrength"] = s.autoStrength;
		a_j["maxBoostEV"] = s.maxBoostEV;
		a_j["maxCutEV"] = s.maxCutEV;
		a_j["bloom"] = s.bloom;
		a_j["bloomThreshold"] = s.bloomThreshold;
		a_j["bloomKnee"] = s.bloomKnee;
		a_j["bloomIntensity"] = s.bloomIntensity;
		a_j["bloomRadius"] = s.bloomRadius;
		a_j["bloomLevels"] = s.bloomLevels;
		a_j["bloomTint"] = s.bloomTint;
		a_j["saturation"] = s.saturation;
		a_j["tint"] = s.tint;
		a_j["offset"] = s.offset;
		a_j["vignetteStrength"] = s.vignetteStrength;
		a_j["vignetteScaleX"] = s.vignetteScaleX;
		a_j["vignetteScaleY"] = s.vignetteScaleY;
		a_j["vignetteFalloff"] = s.vignetteFalloff;
		a_j["vignetteBias"] = s.vignetteBias;
		a_j["displayGamma"] = s.displayGamma;
		a_j["debugView"] = s.debugView;
		a_j["lut"] = s.lut;
		a_j["lutFile"] = s.lutFile;
		a_j["lutStrength"] = s.lutStrength;
		a_j["lutByScene"] = s.lutByScene;
	}

	// ---- UI ----
	void DrawSettings() override
	{
		auto& s = settings;
		if (ImGui::Button("Reset to defaults")) {
			s = Settings{};
			resetAdapt = true;
		}

		ImGui::SeparatorText("Input");
		if (LinearLighting::Active())
			ImGui::TextDisabled("Source gamma: 1.0 (Linear Lighting: the HDR buffer is already linear)");
		else
			ImGui::SliderFloat("Source gamma", &s.sourceGamma, 1.0f, 3.0f, "%.2f");

		ImGui::SeparatorText("Exposure");
		if (ImGui::Checkbox("Auto exposure", &s.autoExposure))
			resetAdapt = true;
		ImGui::SliderFloat("Exposure compensation (EV)", &s.exposureComp, -4.0f, 4.0f, "%.2f");
		ImGui::BeginDisabled(!s.autoExposure);
		ImGui::SliderFloat("Auto exposure strength", &s.autoStrength, 0.0f, 1.0f, "%.2f");
		ImGui::SliderFloat("Max brightening (EV)", &s.maxBoostEV, 0.0f, 6.0f, "%.2f");
		ImGui::SliderFloat("Max darkening (EV)", &s.maxCutEV, 0.0f, 8.0f, "%.2f");
		ImGui::SliderFloat("Min adapted luminance (log2)", &s.minLum, -12.0f, 4.0f, "%.2f");
		ImGui::SliderFloat("Max adapted luminance (log2)", &s.maxLum, -4.0f, 12.0f, "%.2f");
		ImGui::SliderFloat("Adapt speed to brighter", &s.speedUp, 0.05f, 10.0f, "%.2f");
		ImGui::SliderFloat("Adapt speed to darker", &s.speedDown, 0.05f, 10.0f, "%.2f");
		ImGui::SliderFloat("Metering center weight", &s.centerWeight, 0.0f, 1.0f, "%.2f");
		ImGui::EndDisabled();

		ImGui::SeparatorText("Bloom");
		ImGui::Checkbox("Bloom", &s.bloom);
		ImGui::BeginDisabled(!s.bloom);
		ImGui::SliderFloat("Threshold", &s.bloomThreshold, 0.0f, 8.0f, "%.2f");
		ImGui::SliderFloat("Soft knee", &s.bloomKnee, 0.0f, 1.0f, "%.2f");
		ImGui::SliderFloat("Intensity", &s.bloomIntensity, 0.0f, 1.0f, "%.3f");
		ImGui::SliderFloat("Radius", &s.bloomRadius, 0.25f, 3.0f, "%.2f");
		ImGui::SliderInt("Levels", &s.bloomLevels, 1, kMaxBloomLevels);
		ImGui::ColorEdit3("Bloom tint", s.bloomTint.data());
		ImGui::EndDisabled();

		ImGui::SeparatorText("Color");
		ImGui::SliderFloat("Saturation", &s.saturation, 0.0f, 2.0f, "%.2f");
		ImGui::ColorEdit3("Tint (gain)", s.tint.data(), ImGuiColorEditFlags_Float | ImGuiColorEditFlags_HDR);
		ImGui::SliderFloat3("Offset (lift)", s.offset.data(), -0.05f, 0.05f, "%.4f");

		ImGui::SeparatorText("Vignette");
		ImGui::SliderFloat("Strength", &s.vignetteStrength, 0.0f, 1.0f, "%.2f");
		ImGui::SliderFloat("Scale X", &s.vignetteScaleX, 0.0f, 2.0f, "%.2f");
		ImGui::SliderFloat("Scale Y", &s.vignetteScaleY, 0.0f, 2.0f, "%.2f");
		ImGui::SliderFloat("Falloff", &s.vignetteFalloff, 0.0f, 2.0f, "%.2f");
		ImGui::SliderFloat("Bias", &s.vignetteBias, -1.0f, 1.0f, "%.2f");

		ImGui::SeparatorText("Colour LUT");
		ImGui::Checkbox("LUT grade", &s.lut);
		ImGui::BeginDisabled(!s.lut);
		if (ImGui::BeginCombo("LUT file", s.lutFile.c_str())) {
			if (ImGui::IsWindowAppearing())
				ScanLuts();
			for (const auto& name : lutFiles)
				if (ImGui::Selectable(name.c_str(), name == s.lutFile))
					s.lutFile = name;
			if (lutFiles.empty())
				ImGui::TextDisabled("no .dds files in Data/Shaders/LiteShaders/LUTs");
			ImGui::EndCombo();
		}
		ImGui::SliderFloat("LUT strength", &s.lutStrength, 0.0f, 1.0f, "%.2f");
		if (const auto* global = s.lut ? FindLut(s.lutFile) : nullptr; global && global->srv)
			ImGui::TextDisabled("%d^3 %s", global->size, global->strip ? "strip" : "volume");
		else if (global)
			ImGui::TextDisabled("load failed: %s", global->error.c_str());
		DrawSceneLutSettings();
		ImGui::EndDisabled();

		ImGui::SeparatorText("Output");
		ImGui::SliderFloat("Display gamma", &s.displayGamma, 1.6f, 2.8f, "%.2f");
		ImGui::Combo("Debug view", &s.debugView, kDebugViews, static_cast<int>(std::size(kDebugViews)));
		if (s.debugView == 3) {
			if (!s.autoExposure)
				ImGui::Text("Manual exposure: %+.2f EV", s.exposureComp);
			else if (debugLumValid)
				ImGui::Text("Adapted log2 luminance: %.2f   exposure: %+.2f EV", debugLum,
					s.exposureComp + std::clamp((std::log2(kKey) - debugLum) * s.autoStrength, -s.maxCutEV, s.maxBoostEV));
			else
				ImGui::TextUnformatted("Adapted luminance: waiting for GPU readback...");
		}
		Sanitize();  // Ctrl+click typing bypasses the slider ranges
	}

	// ---- GPU lifetime: shaders recompiled on every call (hot reload), persistent 1x1 targets once ----
	void SetupResources() override
	{
		auto compile = [](const char* a_pass) {
			std::vector<std::pair<std::string, std::string>> defines;
			if (a_pass)
				defines.emplace_back(a_pass, "1");
			auto ps = PostProcess::CompilePS("ERTonemap.hlsl", defines);
			if (!ps)
				throw std::runtime_error(std::format("ERTonemap.hlsl ({}) failed to compile, see the log", a_pass ? a_pass : "tonemap"));
			return ps;
		};
		auto lum = compile("PASS_LUM");
		auto adapt = compile("PASS_ADAPT");
		auto prefilter = compile("PASS_PREFILTER");
		auto down = compile("PASS_DOWN");
		auto up = compile("PASS_UP");
		auto copy = compile("PASS_COPY");
		auto tonemap = compile(nullptr);
		psLum = std::move(lum);
		psAdapt = std::move(adapt);
		psPrefilter = std::move(prefilter);
		psDown = std::move(down);
		psUp = std::move(up);
		psTonemap = std::move(tonemap);
		psCopy = std::move(copy);
		luts.clear();  // hot reload also re-reads the LUT files

		if (!paramsCb.Get()) {
			paramsCb.Create(D3D::device);
			passCb.Create(D3D::device);
			if (!paramsCb.Get() || !passCb.Get())
				throw std::runtime_error("ERTonemap: constant buffer creation failed");
		}
		if (!lumTarget.tex || !staging[0] || !staging[staging.size() - 1]) {  // retry if a previous attempt threw halfway
			lumTarget = MakeTarget(kLumSize, kLumSize, DXGI_FORMAT_R16G16_FLOAT, kLumMips);
			for (auto& a : adaptTargets)
				a = MakeTarget(1, 1, DXGI_FORMAT_R32_FLOAT);
			D3D11_TEXTURE2D_DESC d{};
			d.Width = d.Height = 1;
			d.MipLevels = d.ArraySize = 1;
			d.Format = DXGI_FORMAT_R32_FLOAT;
			d.SampleDesc.Count = 1;
			d.Usage = D3D11_USAGE_STAGING;
			d.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
			for (auto& st : staging)
				if (FAILED(D3D::device->CreateTexture2D(&d, nullptr, &st)))
					throw std::runtime_error("ERTonemap: staging texture creation failed");
		}
		resetAdapt = true;
		logger::info("[{}] shaders compiled, resources ready", Id());
	}

	void OnResize() override
	{
		for (auto& t : bloomDown)
			t = {};
		for (auto& t : bloomUp)
			t = {};
		resetAdapt = true;
	}

	// ---- per frame: exposure -> bloom -> tonemap ----
	void ResetHistory() override
	{
		resetAdapt = true;
		snapGrade = true;  // teleport / new scene: no fade from the previous place's grade
	}

	void Tonemap(TonemapContext& a_ctx) override
	{
		if (!psTonemap || !paramsCb.Get())
			throw std::runtime_error("ERTonemap: resources not set up");
		auto* c = D3D::context;
		const auto& s = settings;

		// main/loading menus under Linear Lighting: the UI scene is already display-encoded (RenderToUI);
		// copy it through like CS's replica ISHDR does instead of the vanilla tonemap
		if (a_ctx.passthrough) {
			UnbindTarget();
			SetSources({ a_ctx.hdr, nullptr, nullptr });
			PostProcess::DrawFullscreen(psCopy.Get(), a_ctx.output, a_ctx.width, a_ctx.height);
			UnbindTarget();
			SetSources({});
			return;
		}

		const bool doBloom = s.bloom && s.bloomIntensity > 0.0f;
		if (doBloom && (!bloomDown[0].tex || bloomSrcW != a_ctx.hdrWidth || bloomSrcH != a_ctx.hdrHeight))
			CreateBloom(a_ctx.hdrWidth, a_ctx.hdrHeight);
		const int levels = std::clamp(s.bloomLevels, 1, kMaxBloomLevels);  // ImGui ctrl+click can type past the slider range

		const LutTex* lutA = nullptr;
		const LutTex* lutB = nullptr;
		if (s.lut) {
			UpdateGrade(a_ctx.deltaTime);
			lutA = GetLut(grade.from);
			lutB = GetLut(grade.to);
			lutA = lutA && lutA->srv ? lutA : nullptr;
			lutB = lutB && lutB->srv ? lutB : nullptr;
		}
		UpdateParams(a_ctx.deltaTime, doBloom ? levels : 0, lutA, lutB);
		ID3D11Buffer* cbs[] = { paramsCb.Get(), passCb.Get() };
		c->PSSetConstantBuffers(0, 2, cbs);

		// exposure: meter, mip-average, adapt into the ping-pong 1x1 target
		ID3D11ShaderResourceView* adapted = nullptr;
		if (s.autoExposure) {
			constexpr float texel = 1.0f / static_cast<float>(kLumSize);
			Draw(psLum.Get(), lumTarget, { a_ctx.hdr }, texel, texel);
			UnbindTarget();
			c->GenerateMips(lumTarget.srv.Get());
			const int cur = adaptIndex ^ 1;
			Draw(psAdapt.Get(), adaptTargets[cur], { lumTarget.srv.Get(), adaptTargets[adaptIndex].srv.Get() }, 0.0f, 0.0f, static_cast<float>(kLumMips - 1));
			adaptIndex = cur;
			resetAdapt = false;
			adapted = adaptTargets[cur].srv.Get();
			if (s.debugView == 3)
				ReadBackExposure(adaptTargets[cur].tex.Get());
		} else {
			resetAdapt = true;  // snap instead of drifting when auto exposure is turned back on
		}

		// bloom: prefilter at half res, downsample chain, additive tent upsample back to level 0
		ID3D11ShaderResourceView* bloomSrv = nullptr;
		if (doBloom) {
			Draw(psPrefilter.Get(), bloomDown[0], { a_ctx.hdr, nullptr, adapted }, 1.0f / static_cast<float>(a_ctx.hdrWidth), 1.0f / static_cast<float>(a_ctx.hdrHeight));
			for (int i = 1; i < levels; ++i) {
				const auto& src = bloomDown[i - 1];
				Draw(psDown.Get(), bloomDown[i], { src.srv.Get() }, 1.0f / static_cast<float>(src.w), 1.0f / static_cast<float>(src.h));
			}
			for (int i = levels - 2; i >= 0; --i) {
				auto* lower = i == levels - 2 ? bloomDown[i + 1].srv.Get() : bloomUp[i + 1].srv.Get();
				Draw(psUp.Get(), bloomUp[i], { bloomDown[i].srv.Get(), lower }, 1.0f / static_cast<float>(bloomDown[i + 1].w), 1.0f / static_cast<float>(bloomDown[i + 1].h));
			}
			bloomSrv = levels == 1 ? bloomDown[0].srv.Get() : bloomUp[0].srv.Get();
		}

		// final composite into the engine's LDR target
		UnbindTarget();
		SetSources({ a_ctx.hdr, bloomSrv, adapted });
		// t3 / t4 LUT A (volume / strip), t5 / t6 LUT B: bound only during this pass
		ID3D11ShaderResourceView* lutViews[4] = { lutA && !lutA->strip ? lutA->srv.Get() : nullptr, lutA && lutA->strip ? lutA->srv.Get() : nullptr,
			lutB && !lutB->strip ? lutB->srv.Get() : nullptr, lutB && lutB->strip ? lutB->srv.Get() : nullptr };
		c->PSSetShaderResources(3, 4, lutViews);
		PostProcess::DrawFullscreen(psTonemap.Get(), a_ctx.output, a_ctx.width, a_ctx.height);
		UnbindTarget();
		SetSources({});
		std::ranges::fill(lutViews, nullptr);
		c->PSSetShaderResources(3, 4, lutViews);
	}

private:
	using Sources = std::array<ID3D11ShaderResourceView*, 3>;

	// ---- pass helpers ----
	static void UnbindTarget()
	{
		ID3D11RenderTargetView* nullRtv = nullptr;
		D3D::context->OMSetRenderTargets(1, &nullRtv, nullptr);
	}

	static void SetSources(const Sources& a_srvs)
	{
		D3D::context->PSSetShaderResources(0, static_cast<UINT>(a_srvs.size()), a_srvs.data());
	}

	// unbind the previous output first so it can be read here without the runtime nulling the SRV
	void Draw(ID3D11PixelShader* a_ps, const Target& a_dst, const Sources& a_srvs, float a_texelX, float a_texelY, float a_param = 0.0f)
	{
		UnbindTarget();
		SetSources(a_srvs);
		passCb.Update(D3D::context, PassParams{ { a_texelX, a_texelY, 0.0f, 0.0f }, { a_param, 0.0f, 0.0f, 0.0f } });
		PostProcess::DrawFullscreen(a_ps, a_dst.rtv.Get(), a_dst.w, a_dst.h);
	}

	void CreateBloom(std::uint32_t a_w, std::uint32_t a_h)
	{
		std::uint32_t w = std::max(a_w / 2, 1u), h = std::max(a_h / 2, 1u);
		for (int i = 0; i < kMaxBloomLevels; ++i) {
			bloomDown[i] = MakeTarget(w, h, DXGI_FORMAT_R11G11B10_FLOAT);
			bloomUp[i] = i < kMaxBloomLevels - 1 ? MakeTarget(w, h, DXGI_FORMAT_R11G11B10_FLOAT) : Target{};
			w = std::max(w / 2, 1u);
			h = std::max(h / 2, 1u);
		}
		bloomSrcW = a_w;
		bloomSrcH = a_h;
		logger::info("[{}] bloom chain for {}x{} source", Id(), a_w, a_h);
	}

	struct LutTex;
	void UpdateParams(float a_dt, int a_bloomLevels, const LutTex* a_lutA, const LutTex* a_lutB)
	{
		const auto& s = settings;
		Params p{};

		// colour matrix = gain * saturation (Rec.709 luma), offset in w
		constexpr float luma[3] = { 0.2126f, 0.7152f, 0.0722f };
		Params::float4* rows[3] = { &p.colorR, &p.colorG, &p.colorB };
		for (int r = 0; r < 3; ++r) {
			for (int col = 0; col < 3; ++col)
				(*rows[r])[col] = s.tint[r] * ((1.0f - s.saturation) * luma[col] + (r == col ? s.saturation : 0.0f));
			(*rows[r])[3] = s.offset[r];
		}

		const float lo = std::min(s.minLum, s.maxLum), hi = std::max(s.minLum, s.maxLum);
		p.vignette = { s.vignetteScaleX, s.vignetteScaleY, s.vignetteFalloff, s.vignetteBias };
		p.exposure = { std::exp2(s.exposureComp), kKey, s.autoExposure ? 1.0f : 0.0f, LinearLighting::Active() ? 1.0f : s.sourceGamma };
		p.adapt = { lo, hi, s.speedUp, s.speedDown };
		p.adapt2 = { std::max(a_dt, 0.0f), resetAdapt ? 1.0f : 0.0f, s.centerWeight, 2.2f / std::max(s.displayGamma, 0.1f) };
		p.bloom = { s.bloomThreshold, std::max(s.bloomKnee, 0.0f), a_bloomLevels > 0 ? s.bloomIntensity / static_cast<float>(a_bloomLevels) : 0.0f, s.bloomRadius };
		p.bloomTint = { s.bloomTint[0], s.bloomTint[1], s.bloomTint[2], s.vignetteStrength };
		p.debug = { static_cast<float>(s.debugView), 0.0f, 0.0f, 0.0f };
		// A = grade faded from, B = grade faded to; a missing side is the ungraded image (size 2: no divide by 0)
		const bool same = grade.from == grade.to;
		p.lut = { s.lut && (a_lutA || a_lutB) ? s.lutStrength : 0.0f, a_lutA ? static_cast<float>(a_lutA->size) : 2.0f,
			a_lutA && a_lutA->strip ? 1.0f : 0.0f, a_lutA ? 1.0f : 0.0f };
		p.lutB = { same ? 0.0f : std::clamp(grade.mix, 0.0f, 1.0f), a_lutB ? static_cast<float>(a_lutB->size) : 2.0f,
			a_lutB && a_lutB->strip ? 1.0f : 0.0f, a_lutB && !same ? 1.0f : 0.0f };
		p.autoEV = { s.autoStrength, s.maxBoostEV, s.maxCutEV, 0.0f };
		paramsCb.Update(D3D::context, p);
	}

	// ---- LUT: list and load Data\Shaders\LiteShaders\LUTs\<name>.dds (3D volume or 2D strip) ----
	void ScanLuts()
	{
		lutFiles.clear();
		std::error_code ec;
		for (const auto& e : std::filesystem::directory_iterator(kLutDir, ec))
			if (e.is_regular_file(ec) && _wcsicmp(e.path().extension().c_str(), L".dds") == 0)
				lutFiles.push_back(e.path().filename().string());
		std::ranges::sort(lutFiles);
	}

	// ---- LUT files: Data\Shaders\LiteShaders\LUTs\<name>.dds (3D volume or 2D strip), cached by name ----
	// failure is remembered by name (no retry every frame); a failed or empty name grades nothing
	struct LutTex
	{
		ComPtr<ID3D11ShaderResourceView> srv;
		int                              size = 0;
		bool                             strip = false;
		std::string                      error;
	};

	const LutTex* FindLut(const std::string& a_name) const
	{
		const auto it = luts.find(a_name);
		return it != luts.end() ? &it->second : nullptr;
	}

	const LutTex* GetLut(const std::string& a_name)
	{
		if (a_name.empty())
			return nullptr;
		if (const auto* found = FindLut(a_name))
			return found;
		return &(luts[a_name] = LoadLut(a_name));
	}

	LutTex LoadLut(const std::string& a_name)
	{
		LutTex                           lut;
		ComPtr<ID3D11Resource>           res;
		ComPtr<ID3D11ShaderResourceView> srv;
		const auto                       path = kLutDir / a_name;
		// display-space LUT: ignore an _SRGB format so sampling returns the stored values unconverted
		const HRESULT hr = DirectX::CreateDDSTextureFromFileEx(D3D::device, path.c_str(), 0, D3D11_USAGE_IMMUTABLE, D3D11_BIND_SHADER_RESOURCE, 0, 0,
			DirectX::DDS_LOADER_IGNORE_SRGB, &res, &srv);
		if (FAILED(hr)) {
			lut.error = std::format("cannot load ({:#010x})", static_cast<std::uint32_t>(hr));
		} else {
			D3D11_RESOURCE_DIMENSION dim{};
			res->GetType(&dim);
			ComPtr<ID3D11Texture3D> tex3;
			ComPtr<ID3D11Texture2D> tex2;
			if (dim == D3D11_RESOURCE_DIMENSION_TEXTURE3D && SUCCEEDED(res.As(&tex3))) {
				D3D11_TEXTURE3D_DESC d{};
				tex3->GetDesc(&d);
				if (d.Width == d.Height && d.Width == d.Depth && d.Width >= 2)
					lut.size = static_cast<int>(d.Width);
				else
					lut.error = std::format("volume must be N x N x N, got {}x{}x{}", d.Width, d.Height, d.Depth);
			} else if (dim == D3D11_RESOURCE_DIMENSION_TEXTURE2D && SUCCEEDED(res.As(&tex2))) {
				D3D11_TEXTURE2D_DESC d{};
				tex2->GetDesc(&d);
				if (d.Height >= 2 && d.Width == d.Height * d.Height && d.ArraySize == 1) {
					lut.size = static_cast<int>(d.Height);
					lut.strip = true;
				} else {
					lut.error = std::format("2D LUT must be a N*N x N strip, got {}x{}", d.Width, d.Height);
				}
			} else {
				lut.error = "not a 2D or 3D texture";
			}
			if (lut.size)
				lut.srv = srv;
		}
		if (lut.srv)
			logger::info("[{}] LUT {} loaded ({}^3, {})", Id(), a_name, lut.size, lut.strip ? "strip" : "volume");
		else
			logger::error("[{}] LUT {}: {}", Id(), path.string(), lut.error);
		return lut;
	}

	// ---- per weather / place grade: Data\Shaders\LiteShaders\LUTs\ColorGrading.json ----
	// { "TransitionSeconds": 5, "Interior": "<lut>", "Places": { "<EditorID>": "<lut>" },
	//   "Weathers": { "0x<local id>~<plugin>" or "<EditorID>": "<lut>" } }
	// Exterior: weather entry, else worldspace entry, else the menu LUT. Interior: cell entry, else Interior, else the menu LUT.
	struct GradeMap
	{
		float                              transitionSeconds = kDefaultPlaceTransition;
		std::string                        interior;  // every interior without its own Places entry
		std::map<std::string, std::string> places;    // worldspace / interior cell EditorID -> LUT
		std::map<std::string, std::string> weathers;  // form key or EditorID -> LUT
	};

	void LoadGradeMap()
	{
		gradeMapLoaded = true;
		gradeMap = {};
		weatherLutCache.clear();
		std::error_code ec;
		if (!std::filesystem::exists(kGradeMapPath, ec)) {
			gradeMapStatus = "no ColorGrading.json: the menu LUT applies everywhere";
			logger::info("[{}] {} not found: single LUT grade", Id(), kGradeMapPath.generic_string());
			return;
		}
		try {
			std::ifstream  file(kGradeMapPath);
			nlohmann::json j = nlohmann::json::parse(file);
			gradeMap.transitionSeconds = std::clamp(j.value("TransitionSeconds", kDefaultPlaceTransition), 0.0f, 300.0f);
			gradeMap.interior = j.value("Interior", std::string{});
			auto readMap = [&](const char* a_key, std::map<std::string, std::string>& a_out) {
				if (auto it = j.find(a_key); it != j.end() && it->is_object())
					for (const auto& [key, value] : it->items())
						if (value.is_string())
							a_out[key] = value.get<std::string>();
			};
			readMap("Places", gradeMap.places);
			readMap("Weathers", gradeMap.weathers);
			gradeMapStatus = std::format("ColorGrading.json: {} weathers, {} places", gradeMap.weathers.size(), gradeMap.places.size());
			logger::info("[{}] {} loaded: {} weathers, {} places", Id(), kGradeMapPath.generic_string(), gradeMap.weathers.size(), gradeMap.places.size());
		} catch (const std::exception& e) {
			gradeMap = {};
			gradeMapStatus = std::format("ColorGrading.json parse error: {}", e.what());
			logger::error("[{}] {}: {} (menu LUT applies everywhere)", Id(), kGradeMapPath.generic_string(), e.what());
		}
	}

	void SaveGradeMap()
	{
		nlohmann::json j{ { "TransitionSeconds", gradeMap.transitionSeconds }, { "Interior", gradeMap.interior },
			{ "Places", nlohmann::json::object() }, { "Weathers", nlohmann::json::object() } };
		for (const auto& [key, lut] : gradeMap.places)
			if (!lut.empty())
				j["Places"][key] = lut;
		for (const auto& [key, lut] : gradeMap.weathers)
			if (!lut.empty())
				j["Weathers"][key] = lut;
		std::error_code ec;
		std::filesystem::create_directories(kLutDir, ec);
		std::ofstream file(kGradeMapPath);
		file << j.dump(4);
		file.close();
		gradeMapStatus = file ? std::format("saved {}", kGradeMapPath.generic_string()) : std::format("failed to save {}", kGradeMapPath.generic_string());
		if (file)
			logger::info("[{}] {}", Id(), gradeMapStatus);
		else
			logger::error("[{}] {}", Id(), gradeMapStatus);
	}

	// weather -> its LUT name ("" = no weather entry), cached per form until the mapping changes
	std::string WeatherLut(RE::TESWeather* a_weather)
	{
		if (!a_weather)
			return {};
		auto [it, inserted] = weatherLutCache.try_emplace(a_weather->GetFormID());
		if (inserted) {
			const auto* lut = FindKey(gradeMap.weathers, FormKey(a_weather));
			if (!lut)
				lut = FindKey(gradeMap.weathers, a_weather->GetFormEditorID());
			it->second = lut ? *lut : std::string{};
		}
		return it->second;
	}

	// the LUT for the current place under one weather (null weather = no weather layer)
	std::string ResolveLut(RE::TESWeather* a_weather)
	{
		const auto& s = settings;
		if (!s.lutByScene)
			return s.lutFile;
		if (!scene.interior)
			if (auto lut = WeatherLut(a_weather); !lut.empty())
				return lut;
		if (const auto* lut = FindKey(gradeMap.places, scene.place))
			return *lut;
		if (scene.interior && !gradeMap.interior.empty())
			return gradeMap.interior;
		return s.lutFile;
	}

	// per frame (tonemap): where the player is, and the two grades to mix
	void UpdateGrade(float a_dt)
	{
		if (!gradeMapLoaded)
			LoadGradeMap();

		scene = {};
		auto* tes = RE::TES::GetSingleton();
		if (tes && tes->interiorCell) {
			scene.interior = true;
			if (const char* id = tes->interiorCell->GetFormEditorID(); id && *id)
				scene.place = id;
		} else if (auto* world = tes ? tes->GetRuntimeData2().worldSpace : nullptr) {
			if (const char* id = world->GetFormEditorID(); id && *id)
				scene.place = id;
		}
		// Bottled GetEffectivePreviousWeatherId: the sky blends lastWeather -> currentWeather by currentWeatherPct
		if (auto* sky = RE::Sky::GetSingleton(); !scene.interior && sky && sky->mode.get() == RE::Sky::Mode::kFull && sky->currentWeather) {
			scene.weather = sky->currentWeather;
			scene.weatherPct = std::clamp(sky->currentWeatherPct, 0.0f, 1.0f);
			scene.lastWeather = scene.weatherPct < 1.0f ? sky->lastWeather : nullptr;
		}

		const std::string to = ResolveLut(scene.weather);
		if (scene.lastWeather) {
			if (std::string from = ResolveLut(scene.lastWeather); from != to) {
				grade = { std::move(from), to, scene.weatherPct };  // weather change: follow the sky's own blend
				snapGrade = false;
				LogGrade();
				return;
			}
		}
		if (snapGrade || gradeMap.transitionSeconds <= 0.0f) {
			grade = { to, to, 1.0f };
		} else if (to != grade.to) {
			grade = { grade.mix >= 0.5f ? grade.to : grade.from, to, 0.0f };  // a fade in progress restarts from its nearer end
		} else if (grade.from != grade.to) {
			grade.mix = std::min(grade.mix + std::max(a_dt, 0.0f) / gradeMap.transitionSeconds, 1.0f);
			if (grade.mix >= 1.0f)
				grade.from = grade.to;
		}
		snapGrade = false;
		LogGrade();
	}

	void LogGrade()
	{
		if (grade.to == loggedGrade)
			return;
		loggedGrade = grade.to;
		logger::info("[{}] grade -> {} (place {}, weather {})", Id(), grade.to.empty() ? "none" : grade.to, scene.place.empty() ? "none" : scene.place,
			scene.weather ? FormKey(scene.weather) : std::string("none"));
	}

	// LUT picker for one mapping entry: "(inherit)" = no entry
	bool LutCombo(const char* a_label, std::string& a_value)
	{
		bool changed = false;
		if (ImGui::BeginCombo(a_label, a_value.empty() ? "(inherit)" : a_value.c_str())) {
			if (ImGui::IsWindowAppearing())
				ScanLuts();
			if (ImGui::Selectable("(inherit)", a_value.empty())) {
				a_value.clear();
				changed = true;
			}
			for (const auto& name : lutFiles)
				if (ImGui::Selectable(name.c_str(), name == a_value)) {
					a_value = name;
					changed = true;
				}
			ImGui::EndCombo();
		}
		return changed;
	}

	void DrawSceneLutSettings()
	{
		auto& s = settings;
		ImGui::Checkbox("Per weather / place LUTs", &s.lutByScene);
		if (ImGui::IsItemHovered())
			ImGui::SetTooltip("Data\\Shaders\\LiteShaders\\LUTs\\ColorGrading.json picks a LUT per weather, per worldspace / interior cell\n"
							  "and for all interiors. Weather changes blend with the sky; place changes fade. No match = the LUT above.");
		if (!s.lutByScene)
			return;
		if (!gradeMapLoaded)
			LoadGradeMap();
		ImGui::TextDisabled("%s", gradeMapStatus.c_str());

		const std::string weatherKey = scene.weather ? FormKey(scene.weather) : std::string{};
		const char*       weatherId = scene.weather ? scene.weather->GetFormEditorID() : nullptr;
		ImGui::Text("Now: %s %s", scene.interior ? "interior" : "worldspace", scene.place.empty() ? "(no EditorID)" : scene.place.c_str());
		if (!weatherKey.empty())
			ImGui::Text("Weather: %s%s", weatherKey.c_str(), weatherId && *weatherId ? std::format(" ({})", weatherId).c_str() : "");
		if (scene.lastWeather)
			ImGui::Text("Weather change from %s: %.0f%%", FormKey(scene.lastWeather).c_str(), scene.weatherPct * 100.0f);
		if (grade.from == grade.to)
			ImGui::Text("Grade: %s", grade.to.empty() ? "none" : grade.to.c_str());
		else
			ImGui::Text("Grade: %s -> %s (%.0f%%)", grade.from.empty() ? "none" : grade.from.c_str(), grade.to.empty() ? "none" : grade.to.c_str(),
				grade.mix * 100.0f);

		bool edited = false;
		if (!weatherKey.empty()) {
			// the file may spell this weather differently (EditorID, leading zeros): edit that entry
			std::string key = weatherKey;
			for (const auto& [k, lut] : gradeMap.weathers)
				if (!lut.empty() && (NormalizeKey(k) == NormalizeKey(weatherKey) || (weatherId && *weatherId && NormalizeKey(k) == NormalizeKey(weatherId))))
					key = k;
			edited |= LutCombo("This weather", gradeMap.weathers[key]);
		}
		if (!scene.place.empty())
			edited |= LutCombo(scene.interior ? "This interior cell" : "This worldspace", gradeMap.places[scene.place]);
		edited |= LutCombo("All interiors", gradeMap.interior);
		edited |= ImGui::SliderFloat("Place change fade (s)", &gradeMap.transitionSeconds, 0.0f, 60.0f, "%.1f", ImGuiSliderFlags_AlwaysClamp);
		if (edited)
			weatherLutCache.clear();
		if (ImGui::Button("Save mapping"))
			SaveGradeMap();
		ImGui::SameLine();
		if (ImGui::Button("Reload mapping"))
			LoadGradeMap();
	}

	// 3-deep staging ring: read the copy made two frames ago without stalling the GPU
	void ReadBackExposure(ID3D11Texture2D* a_src)
	{
		auto* c = D3D::context;
		if (!staging[stagingIndex] || !a_src)
			return;
		c->CopyResource(staging[stagingIndex].Get(), a_src);
		stagingWritten[stagingIndex] = true;
		stagingIndex = (stagingIndex + 1) % staging.size();
		if (!stagingWritten[stagingIndex])
			return;
		D3D11_MAPPED_SUBRESOURCE mapped{};
		if (c->Map(staging[stagingIndex].Get(), 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &mapped) == S_OK) {
			std::memcpy(&debugLum, mapped.pData, sizeof(float));
			c->Unmap(staging[stagingIndex].Get(), 0);
			debugLumValid = true;
		}
	}

	// ---- state ----
	Settings settings;

	ComPtr<ID3D11PixelShader> psLum, psAdapt, psPrefilter, psDown, psUp, psTonemap, psCopy;
	PostProcess::ConstantBuffer<Params>     paramsCb;
	PostProcess::ConstantBuffer<PassParams> passCb;

	Target                    lumTarget;
	std::array<Target, 2>     adaptTargets;
	int                       adaptIndex = 0;
	bool                      resetAdapt = true;
	std::array<Target, kMaxBloomLevels> bloomDown, bloomUp;
	std::uint32_t             bloomSrcW = 0, bloomSrcH = 0;

	std::array<ComPtr<ID3D11Texture2D>, 3> staging;
	std::array<bool, 3>                    stagingWritten{};
	std::size_t                            stagingIndex = 0;
	float                                  debugLum = 0.0f;
	bool                                   debugLumValid = false;

	std::unordered_map<std::string, LutTex> luts;  // every LUT tried so far (failures too: no retry per frame)
	std::vector<std::string>                lutFiles;

	struct Scene
	{
		bool            interior = false;
		std::string     place;  // worldspace / interior cell EditorID
		RE::TESWeather* weather = nullptr;
		RE::TESWeather* lastWeather = nullptr;  // set while a weather change is in progress
		float           weatherPct = 1.0f;
	} scene;
	struct Grade
	{
		std::string from, to;  // LUT names, "" = ungraded
		float       mix = 1.0f;
	} grade;
	GradeMap                                    gradeMap;
	bool                                        gradeMapLoaded = false;
	std::string                                 gradeMapStatus;
	std::unordered_map<RE::FormID, std::string> weatherLutCache;
	std::string                                 loggedGrade = "?";  // log the first resolve
	bool                                        snapGrade = true;
};

static Feature::Registrar<ERTonemap> reg;
