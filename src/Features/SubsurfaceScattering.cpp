// Subsurface Scattering: port of Bottled Shaders' screen-space skin SSS (bottled-shaders
// src/Features/SubsurfaceScattering.cpp/.h, features/Subsurface Scattering/Shaders/SubsurfaceScattering/*, GPL-3.0).
// Deferred-only, as in Bottled: it blurs the diffuse light the deferred opaque pass left in kMAIN, before the composite
// adds specular. With Deferred rendering off (forward) nothing here runs and the SSS define changes no forward code.
// What comes from where (Bottled -> here):
//   - define SSS on every replaced class (Bottled HasShaderDefine = true, GetShaderDefineName "SSS"): the replica
//     Lighting.hlsl (unchanged Bottled code) then writes MASKS.xy = (skin amount = baseColor.a, profile human 1 /
//     beast 0) for FACEGEN skin under DEFERRED, MASKS.xy = (subsurface mask, foliage 2 / translucent 3) for True PBR
//     subsurface materials, and turns soft lighting off on deferred skin (HasSoftLighting).
//   - per-draw skin hook (Bottled BSLightingShader_SetupSkin, a write_vfunc<6> on BSLightingShader): Hooks.cpp's own
//     BSLightingShader::SetupGeometry vfunc (same slot) calls SubsurfaceScattering_Bind. Inside the deferred pass, a
//     kFace / kFaceGenRGBTint draw marks the frame (validMaterials) and sets / clears Permutation ExtraFlags
//     IsBeastRace (1 << 2) from the actor's race keyword IsBeastRace (missing actor / keyword = beast, Bottled).
//   - True PBR subsurface materials mark the frame too (Bottled TruePBR.cpp SetupMaterial -> OnSubsurfaceMaterial):
//     TruePBR.cpp calls SubsurfaceScattering_OnSubsurfaceMaterial at the same place.
//   - DrawSSS (Bottled, same passes and bindings): prepass DiffuseExtractionCS (albedo out) -> Burley (default) or
//     separable H + V -> kMAIN through its UAV. Called from Deferred.cpp's composite where Bottled DeferredPasses calls
//     sss.DrawSSS(): after the final-depth copy, before the composite dispatch.
// LiteShaders differences: shaders compile on the pool (no render-thread compile, 0.10.5), with ENABLE_LL under Linear
// Lighting and never REVERSE_Z (forward depth + forward PerFrame, as the composite); the scratch textures are made on
// the first SSS frame and re-made on a kMAIN size change. Not ported: EnableCharacterLighting / strength (the ER Light
// Rig owns the vanilla character light, ERLightRig.cpp), Bottled's i18n / tooltips beyond the essentials.
#include "Feature.h"

#include "D3D.h"
#include "Deferred.h"
#include "PerfOverlay.h"
#include "PostProcess.h"
#include "ShaderCompiler.h"
#include "SharedData.h"
#include "Features/LinearLighting.h"

#include <imgui.h>

namespace
{
	using RTS = RE::RENDER_TARGETS;
	using float3 = std::array<float, 3>;
	using float4 = std::array<float, 4>;

	// Bottled Deferred.h G-buffer slots (same as src/Deferred.cpp kGBuffer)
	constexpr auto kAlbedo = RTS::kINDIRECT;
	constexpr auto kNormalRoughness = RTS::kRAWINDIRECT_DOWNSCALED;
	constexpr auto kMasks = RTS::kRAWINDIRECT_PREVIOUS;

	constexpr std::uint32_t kIsBeastRace = 1u << 2;  // Permutation ExtraFlags::IsBeastRace (Bottled State.h)
	constexpr std::uint32_t kSamples = 21;           // SSSS_N_SAMPLES

	enum ProfileIndex : std::uint32_t { kProfileBase, kProfileHuman, kProfileFoliage, kProfileTranslucent, kProfileCount };
	enum ScatterMode : int { kPreScatter, kPostScatter, kPreAndPostScatter };

	// Bottled SubsurfaceScattering::DiffusionProfile
	struct DiffusionProfile
	{
		float  BlurRadius = 1.0f;
		float  Thickness = 1.0f;
		float3 Strength{};
		float3 Falloff{};
	};
	NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(DiffusionProfile, BlurRadius, Thickness, Strength, Falloff)

	// Bottled SubsurfaceScattering::Settings (defaults and JSON keys), minus the character-light pair
	struct Settings
	{
		int              SSMode = 1;  // 0 separable, 1 Burley
		int              ScatterMode = kPreAndPostScatter;
		DiffusionProfile BaseProfile{ 1.0f, 1.0f, { 0.48f, 0.41f, 0.28f }, { 0.56f, 0.56f, 0.56f } };
		DiffusionProfile HumanProfile{ 1.0f, 1.0f, { 0.48f, 0.41f, 0.28f }, { 1.0f, 0.37f, 0.3f } };
		std::uint32_t    BurleySamples = 16;
		float4           MeanFreePathBase{ 0.56f, 0.56f, 0.56f, 2.67f };
		float4           MeanFreePathHuman{ 1.0f, 0.37f, 0.3f, 2.67f };
		bool             EnableFoliageProfile = false;
		DiffusionProfile FoliageProfile{ 0.4f, 1.0f, { 0.3f, 0.45f, 0.2f }, { 0.5f, 0.75f, 0.35f } };
		float4           MeanFreePathFoliage{ 0.5f, 0.8f, 0.35f, 1.0f };
		bool             EnableTranslucentProfile = true;
		DiffusionProfile TranslucentProfile{ 1.5f, 1.0f, { 0.6f, 0.5f, 0.35f }, { 1.0f, 0.7f, 0.4f } };
		float4           MeanFreePathTranslucent{ 1.0f, 0.7f, 0.4f, 6.0f };
	};
	NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(Settings, SSMode, ScatterMode, BaseProfile, HumanProfile, BurleySamples, MeanFreePathBase,
		MeanFreePathHuman, EnableFoliageProfile, FoliageProfile, MeanFreePathFoliage, EnableTranslucentProfile, TranslucentProfile,
		MeanFreePathTranslucent)

	// Bottled BlurCB = SSSCommon.hlsli PerFrameSSS (CS b1); float4 rows + 4 scalars, so 16-byte sized without alignas
	struct BlurCB
	{
		float4        Kernels[kProfileCount][kSamples];
		float4        Profiles[kProfileCount];
		float4        MeanFreePath[kProfileCount];
		float         SSSS_FOVY;
		std::uint32_t BurleySamples;
		std::uint32_t ScatterMode;
		std::uint32_t pad;
	};
	static_assert(sizeof(BlurCB) == (kProfileCount * kSamples + 2 * kProfileCount + 1) * 16);

	// ---- Bottled SubsurfaceScattering::Gaussian / Profile / CalculateKernel (Jimenez separable SSS kernel) ----
	float3 Gaussian(const DiffusionProfile& a_profile, float a_variance, float a_r)
	{
		float3 g{};
		for (int i = 0; i < 3; i++) {
			const float rr = a_r / (0.001f + a_profile.Falloff[i]);
			g[i] = std::exp(-(rr * rr) / (2.0f * a_variance)) / (2.0f * 3.14f * a_variance);
		}
		return g;
	}

	float3 Profile(const DiffusionProfile& a_profile, float a_r)
	{
		constexpr std::pair<float, float> terms[] = { { 0.100f, 0.0484f }, { 0.118f, 0.187f }, { 0.113f, 0.567f }, { 0.358f, 1.99f }, { 0.078f, 7.41f } };
		float3 sum{};
		for (const auto& [w, v] : terms) {
			const auto g = Gaussian(a_profile, v, a_r);
			for (int i = 0; i < 3; i++)
				sum[i] += w * g[i];
		}
		return sum;
	}

	void CalculateKernel(const DiffusionProfile& a_profile, float4 (&a_kernel)[kSamples])
	{
		const float range = kSamples > 20 ? 3.0f : 2.0f;
		const float exponent = 2.0f;
		const float step = 2.0f * range / (kSamples - 1);
		for (std::uint32_t i = 0; i < kSamples; i++) {
			const float o = -range + float(i) * step;
			const float sign = o < 0.0f ? -1.0f : 1.0f;
			a_kernel[i][3] = range * sign * std::abs(std::pow(o, exponent)) / std::pow(range, exponent);
		}
		for (std::uint32_t i = 0; i < kSamples; i++) {
			const float w0 = i > 0 ? std::abs(a_kernel[i][3] - a_kernel[i - 1][3]) : 0.0f;
			const float w1 = i < kSamples - 1 ? std::abs(a_kernel[i][3] - a_kernel[i + 1][3]) : 0.0f;
			const auto  t = Profile(a_profile, a_kernel[i][3]);
			for (int c = 0; c < 3; c++)
				a_kernel[i][c] = (w0 + w1) / 2.0f * t[c];
		}
		// offset 0.0 first
		const auto t = a_kernel[kSamples / 2];
		for (std::uint32_t i = kSamples / 2; i > 0; i--)
			a_kernel[i] = a_kernel[i - 1];
		a_kernel[0] = t;
		float3 sum{};
		for (std::uint32_t i = 0; i < kSamples; i++)
			for (int c = 0; c < 3; c++)
				sum[c] += a_kernel[i][c];
		for (std::uint32_t i = 0; i < kSamples; i++)
			for (int c = 0; c < 3; c++)
				a_kernel[i][c] /= sum[c];
		// strength: centre lerp(1, k, s), others k * s
		for (int c = 0; c < 3; c++)
			a_kernel[0][c] = (1.0f - a_profile.Strength[c]) + a_profile.Strength[c] * a_kernel[0][c];
		for (std::uint32_t i = 1; i < kSamples; i++)
			for (int c = 0; c < 3; c++)
				a_kernel[i][c] *= a_profile.Strength[c];
	}

	struct Scratch  // Bottled diffuseNoAlbedoTex / blurHorizontalTemp: kMAIN-sized, SRV + UAV
	{
		ComPtr<ID3D11Texture2D>           tex;
		ComPtr<ID3D11ShaderResourceView>  srv;
		ComPtr<ID3D11UnorderedAccessView> uav;
	};

	struct Shaders
	{
		ComPtr<ID3D11ComputeShader> prepass, prepassBurley, horizontal, vertical, burley;
	};
}

class SubsurfaceScattering final : public Feature
{
public:
	std::string_view Id() const override { return "SubsurfaceScattering"; }
	std::string_view DisplayName() const override { return "Subsurface Scattering"; }

	void LoadSettings(const nlohmann::json& a_j) override { settings = a_j; }

	// Bottled LoadSettings clamps
	void Sanitize() override
	{
		auto& s = settings;
		const Settings d{};
		s.SSMode = std::clamp(s.SSMode, 0, 1);
		s.ScatterMode = std::clamp(s.ScatterMode, (int)kPreScatter, (int)kPreAndPostScatter);
		s.BurleySamples = std::clamp(s.BurleySamples, 1u, 64u);
		auto clampFinite = [](float& a_v, float a_def) { a_v = std::isfinite(a_v) ? std::clamp(a_v, 0.01f, 10.0f) : a_def; };  // Bottled Util::ClampFinite
		clampFinite(s.MeanFreePathBase[3], d.MeanFreePathBase[3]);
		clampFinite(s.MeanFreePathHuman[3], d.MeanFreePathHuman[3]);
		clampFinite(s.MeanFreePathFoliage[3], d.MeanFreePathFoliage[3]);
		clampFinite(s.MeanFreePathTranslucent[3], d.MeanFreePathTranslucent[3]);
		updateKernels = true;
	}

	void SaveSettings(nlohmann::json& a_j) const override { a_j.update(nlohmann::json(settings)); }

	void ShaderDefines(std::vector<std::pair<std::string, std::string>>& a_out) const override { a_out.emplace_back("SSS", ""); }

	// ---- Bottled DrawSettings (same controls) ----
	void DrawSettings() override
	{
		auto& s = settings;
		ImGui::TextWrapped("Screen-space skin scattering (Bottled Shaders port). Needs Deferred rendering: with it off this does nothing.");
		ImGui::Text("Status: %s; SSS frames: %llu", status, static_cast<unsigned long long>(frames));
		if (ImGui::Button("Reset to defaults")) {
			s = Settings{};
			updateKernels = true;
		}
		ImGui::RadioButton("Separable SSS", &s.SSMode, 0);
		ImGui::SameLine();
		ImGui::RadioButton("Burley", &s.SSMode, 1);

		auto separable = [&](const char* a_label, DiffusionProfile& a_p) {
			ImGui::SeparatorText(a_label);
			ImGui::PushID(a_label);
			ImGui::SliderFloat("Blur Radius", &a_p.BlurRadius, 0, 3, "%.2f");
			ImGui::SliderFloat("Thickness", &a_p.Thickness, 0, 3, "%.2f");
			updateKernels |= ImGui::ColorEdit3("Strength", a_p.Strength.data());
			updateKernels |= ImGui::ColorEdit3("Falloff", a_p.Falloff.data());
			ImGui::PopID();
		};
		auto burley = [&](const char* a_label, float4& a_mfp) {
			ImGui::SeparatorText(a_label);
			ImGui::PushID(a_label);
			ImGui::ColorEdit3("Mean Free Path Color", a_mfp.data());
			ImGui::SliderFloat("Mean Free Path Distance", &a_mfp[3], 0.01f, 10.0f, "%.2f");
			ImGui::PopID();
		};
		if (s.SSMode == 0) {
			ImGui::Text("Albedo Handling");
			ImGui::RadioButton("Pre-scatter", &s.ScatterMode, kPreScatter);
			ImGui::SameLine();
			ImGui::RadioButton("Post-scatter", &s.ScatterMode, kPostScatter);
			ImGui::SameLine();
			ImGui::RadioButton("Pre and Post", &s.ScatterMode, kPreAndPostScatter);
			separable("Base Profile (beast races)", s.BaseProfile);
			separable("Human Profile", s.HumanProfile);
		} else {
			ImGui::SliderInt("Burley Samples", (int*)&s.BurleySamples, 1, 64, "%d", ImGuiSliderFlags_AlwaysClamp);
			burley("Base Profile (beast races)", s.MeanFreePathBase);
			burley("Human Profile", s.MeanFreePathHuman);
		}
		ImGui::Spacing();
		ImGui::Checkbox("Foliage Profile", &s.EnableFoliageProfile);
		if (ImGui::IsItemHovered())
			ImGui::SetTooltip("Softens True PBR foliage that has subsurface data. Costly on dense leaves.");
		ImGui::Checkbox("Translucent Profile", &s.EnableTranslucentProfile);
		if (ImGui::IsItemHovered())
			ImGui::SetTooltip("Diffuses light inside thick True PBR subsurface materials such as wax, marble or ice.");
		if (s.EnableFoliageProfile)
			s.SSMode == 0 ? separable("Foliage Profile Settings", s.FoliageProfile) : burley("Foliage Profile Settings", s.MeanFreePathFoliage);
		if (s.EnableTranslucentProfile)
			s.SSMode == 0 ? separable("Translucent Profile Settings", s.TranslucentProfile) : burley("Translucent Profile Settings", s.MeanFreePathTranslucent);
	}

	void SetupResources() override
	{
		blurCB.Create(D3D::device);
		if (!blurCB.Get())
			throw std::runtime_error("SSS constant buffer could not be created");
	}

	void OnResize() override { scratchWidth = scratchHeight = 0; }

	// Present: start the compile early (Bottled compiles on first use; here off the render thread), log state changes
	void FrameBoundary() override
	{
		if (enabled && Deferred::Enabled())
			ShadersReady();
		if (enabled != loggedEnabled) {
			loggedEnabled = enabled;
			logger::info("[SSS] switched {}", enabled ? "ON (active with Deferred rendering)" : "off");
		}
	}

	// ---- Bottled BSLightingShader_SetupSkin ----
	void Bind(RE::BSRenderPass* a_pass)
	{
		if (!enabled || failed || !Deferred::InPass() || !a_pass || !a_pass->shaderProperty)
			return;
		using F = RE::BSShaderProperty::EShaderPropertyFlag;
		if (!a_pass->shaderProperty->flags.any(F::kFace, F::kFaceGenRGBTint))
			return;
		bool isBeastRace = true;
		if (isBeastRaceKeyword && a_pass->geometry)
			if (auto* ref = a_pass->geometry->GetUserData())
				if (auto* actor = ref->As<RE::Actor>())
					if (auto* race = actor->GetRace())
						isBeastRace = race->HasKeyword(isBeastRaceKeyword);
		validMaterials = true;
		auto& extra = SharedData::permutation.ExtraShaderDescriptor;
		extra = isBeastRace ? (extra | kIsBeastRace) : (extra & ~kIsBeastRace);
	}

	// Bottled OnSubsurfaceMaterial (caller: TruePBR.cpp, deferred pass only)
	void OnSubsurfaceMaterial(bool a_foliage)
	{
		if (enabled && !failed && Deferred::InPass() && (a_foliage ? settings.EnableFoliageProfile : settings.EnableTranslucentProfile))
			validMaterials = true;
	}

	// Bottled DataLoaded
	void DataLoaded()
	{
		isBeastRaceKeyword = RE::TESForm::LookupByEditorID<RE::BGSKeyword>("IsBeastRace");
		if (isBeastRaceKeyword)
			logger::info("[SSS] IsBeastRace keyword found: beast races use the base profile, others the human profile");
		else
			logger::warn("[SSS] IsBeastRace keyword is unavailable; using the default SSS skin classification (base profile)");
	}

	// ---------------- Bottled SubsurfaceScattering::DrawSSS ----------------
	void Draw(const D3D::Target& a_main, ID3D11ShaderResourceView* a_depth)
	{
		if (!enabled || failed || !validMaterials)
			return;
		validMaterials = false;
		if (!ShadersReady() || !a_main.texture || !a_main.srv || !a_main.uav || !a_depth)
			return;
		const auto& s = settings;
		auto* prepassShader = (s.SSMode == 1 ? shaders.prepassBurley : shaders.prepass).Get();
		auto* firstBlur = (s.SSMode == 0 ? shaders.horizontal : shaders.burley).Get();
		auto* secondBlur = (s.SSMode == 0 ? shaders.vertical : shaders.burley).Get();
		if (!prepassShader || !firstBlur || !secondBlur || !EnsureScratch(a_main))
			return;

		if (updateKernels) {  // Bottled Reset()
			updateKernels = false;
			CalculateKernel(s.BaseProfile, cb.Kernels[kProfileBase]);
			CalculateKernel(s.HumanProfile, cb.Kernels[kProfileHuman]);
			CalculateKernel(s.FoliageProfile, cb.Kernels[kProfileFoliage]);
			CalculateKernel(s.TranslucentProfile, cb.Kernels[kProfileTranslucent]);
		}
		const auto& eye = RE::BSGraphics::RendererShadowState::GetSingleton()->GetRuntimeData().cameraData.getEye();
		cb.SSSS_FOVY = std::atan(1.0f / eye.projMat.m[0][0]) * 2.0f * (180.0f / 3.14159265359f);
		auto profileData = [](const DiffusionProfile& a_p, bool a_on) { return float4{ a_p.BlurRadius, a_p.Thickness, a_on ? 1.0f : 0.0f, 0.0f }; };
		cb.Profiles[kProfileBase] = profileData(s.BaseProfile, true);
		cb.Profiles[kProfileHuman] = profileData(s.HumanProfile, true);
		cb.Profiles[kProfileFoliage] = profileData(s.FoliageProfile, s.EnableFoliageProfile);
		cb.Profiles[kProfileTranslucent] = profileData(s.TranslucentProfile, s.EnableTranslucentProfile);
		cb.BurleySamples = s.BurleySamples;
		cb.ScatterMode = s.SSMode == 0 ? (std::uint32_t)s.ScatterMode : (std::uint32_t)kPostScatter;  // Burley always removes / reapplies albedo
		cb.MeanFreePath[kProfileBase] = s.MeanFreePathBase;
		cb.MeanFreePath[kProfileHuman] = s.MeanFreePathHuman;
		cb.MeanFreePath[kProfileFoliage] = s.MeanFreePathFoliage;
		cb.MeanFreePath[kProfileTranslucent] = s.MeanFreePathTranslucent;

		auto* c = D3D::context;
		blurCB.Update(c, cb);
		PerfOverlay::Scope scope("World", "Subsurface Scattering");
		D3D::StateBackup backup;
		SharedData::BindForCompute();  // b4-b6 + b12 (SharedData BufferDim / FrameCount, FrameBuffer camera)
		ID3D11Buffer* buffer = blurCB.Get();
		c->CSSetConstantBuffers(1, 1, &buffer);
		ID3D11SamplerState* point = PostProcess::PointClamp();
		c->CSSetSamplers(0, 1, &point);
		ID3D11ShaderResourceView* views[5]{ a_main.srv, a_depth, D3D::GetTarget(kMasks).srv, D3D::GetTarget(kAlbedo).srv, D3D::GetTarget(kNormalRoughness).srv };
		c->CSSetShaderResources(0, 5, views);
		const UINT gx = (scratchWidth + 7) / 8, gy = (scratchHeight + 7) / 8;  // numthreads(8, 8, 1)
		auto run = [&](ID3D11ComputeShader* a_cs, ID3D11UnorderedAccessView* a_uav) {
			c->CSSetUnorderedAccessViews(0, 1, &a_uav, nullptr);
			c->CSSetShader(a_cs, nullptr, 0);
			c->Dispatch(gx, gy, 1);
			ID3D11UnorderedAccessView* none = nullptr;
			c->CSSetUnorderedAccessViews(0, 1, &none, nullptr);
		};
		// prepass: albedo removed from the diffuse -> diffuseNoAlbedo, which then replaces the colour input
		run(prepassShader, diffuseNoAlbedo.uav.Get());
		views[0] = diffuseNoAlbedo.srv.Get();
		c->CSSetShaderResources(0, 1, views);
		if (s.SSMode == 0) {
			run(firstBlur, blurTemp.uav.Get());  // horizontal: diffuseNoAlbedo -> blurTemp
			views[0] = blurTemp.srv.Get();
			c->CSSetShaderResources(0, 1, views);
			run(secondBlur, a_main.uav);  // vertical: blurTemp -> main
		} else {
			run(firstBlur, a_main.uav);  // Burley: diffuseNoAlbedo -> main (SSS pixels only)
		}
		ID3D11ShaderResourceView* nullViews[5]{};
		c->CSSetShaderResources(0, 5, nullViews);
		++frames;
	}

private:
	void SetStatus(const char* a_status)
	{
		if (status != a_status) {
			status = a_status;
			logger::info("[SSS] {}", a_status);
		}
	}

	// Bottled SetupResources / EnsureBlurHorizontalTemp: kMAIN's description and view formats, SRV + UAV
	bool EnsureScratch(const D3D::Target& a_main)
	{
		D3D11_TEXTURE2D_DESC desc{};
		a_main.texture->GetDesc(&desc);
		const bool needTemp = settings.SSMode == 0;
		if (desc.Width == scratchWidth && desc.Height == scratchHeight && (!needTemp || blurTemp.tex))
			return true;
		D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc{};
		a_main.srv->GetDesc(&srvDesc);
		D3D11_UNORDERED_ACCESS_VIEW_DESC uavDesc{};
		a_main.uav->GetDesc(&uavDesc);
		desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
		desc.MiscFlags = 0;
		desc.CPUAccessFlags = 0;
		desc.Usage = D3D11_USAGE_DEFAULT;
		auto make = [&](Scratch& a_out) {
			a_out = {};
			return SUCCEEDED(D3D::device->CreateTexture2D(&desc, nullptr, &a_out.tex)) &&
			       SUCCEEDED(D3D::device->CreateShaderResourceView(a_out.tex.Get(), &srvDesc, &a_out.srv)) &&
			       SUCCEEDED(D3D::device->CreateUnorderedAccessView(a_out.tex.Get(), &uavDesc, &a_out.uav));
		};
		if (!make(diffuseNoAlbedo) || (needTemp && !make(blurTemp))) {
			Fail(std::format("scratch textures {}x{} could not be created", desc.Width, desc.Height));
			return false;
		}
		scratchWidth = desc.Width;
		scratchHeight = desc.Height;
		logger::info("[SSS] scratch textures made: {}x{} ({})", scratchWidth, scratchHeight, needTemp ? "diffuse + separable temp" : "diffuse");
		return true;
	}

	// pool compile of Bottled's five compute variants (GetComputeShader*: DiffuseExtractionCS [BURLEY],
	// SeparableSSSCS HORIZONTAL / - / BURLEY); recompiled when Linear Lighting switches or on hot reload
	bool ShadersReady()
	{
		const auto state = compileState.load();
		if (state == 1)
			return false;
		const bool          linear = LinearLighting::Active();
		const std::uint32_t generation = ShaderCompiler::Generation();
		if (state == 0 || linear != compiledLinear || generation != compiledGeneration) {
			compiledLinear = linear;
			compiledGeneration = generation;
			compileState = 1;
			SetStatus("compiling");
			ShaderCompiler::Enqueue([this, linear]() {
				const auto dir = std::filesystem::path("Data") / "Shaders" / "SubsurfaceScattering";
				auto compile = [&](const char* a_file, const char* a_define) -> ComPtr<ID3D11ComputeShader> {
					ShaderCompiler::Request req{ dir / a_file, "main", "cs_5_0", { { "COMPUTESHADER", "" } } };
					if (a_define)
						req.defines.emplace_back(a_define, "");
					if (linear)
						req.defines.emplace_back("ENABLE_LL", "");
					ComPtr<ID3D11ComputeShader> out;
					auto code = ShaderCompiler::Compile(req);
					if (code && FAILED(D3D::device->CreateComputeShader(code->GetBufferPointer(), code->GetBufferSize(), nullptr, &out)))
						out = nullptr;
					return out;
				};
				Shaders next{ compile("DiffuseExtractionCS.hlsl", nullptr), compile("DiffuseExtractionCS.hlsl", "BURLEY"),
					compile("SeparableSSSCS.hlsl", "HORIZONTAL"), compile("SeparableSSSCS.hlsl", nullptr), compile("SeparableSSSCS.hlsl", "BURLEY") };
				const bool ok = next.prepass && next.prepassBurley && next.horizontal && next.vertical && next.burley;
				shaders = std::move(next);  // the render thread reads shaders only while compileState == 2
				compileState = ok ? 2 : 3;
				if (ok)
					logger::info("[SSS] shaders ready (ENABLE_LL {})", linear);
				else
					logger::error("[SSS] SubsurfaceScattering shaders failed to compile (see the compiler log above)");
			});
			return false;
		}
		if (state == 3) {
			Fail("SubsurfaceScattering shaders failed to compile");  // drops the SSS define: skin gets its soft lighting back
			return false;
		}
		SetStatus("ready (runs on frames with deferred skin / subsurface pixels)");
		return true;
	}

	Settings                                settings;
	BlurCB                                  cb{};
	PostProcess::ConstantBuffer<BlurCB>     blurCB;
	Scratch                                 diffuseNoAlbedo, blurTemp;
	UINT                                    scratchWidth = 0, scratchHeight = 0;
	Shaders                                 shaders;
	std::atomic<int>                        compileState{ 0 };  // 0 none, 1 compiling, 2 ready, 3 failed
	bool                                    compiledLinear = false;
	std::uint32_t                           compiledGeneration = 0;
	bool                                    updateKernels = true;
	bool                                    validMaterials = false;  // Bottled: a skin / subsurface draw this deferred frame
	bool                                    loggedEnabled = true;
	RE::BGSKeyword*                         isBeastRaceKeyword = nullptr;
	const char*                             status = "waiting for Deferred rendering";
	std::uint64_t                           frames = 0;
};

namespace
{
	Feature::Registrar<SubsurfaceScattering> reg;
	SubsurfaceScattering& Self() { return Feature::Registrar<SubsurfaceScattering>::instance; }
}

// Hooks.cpp BSLightingShader::SetupGeometry (Bottled SubsurfaceScattering::Hooks::BSLightingShader_SetupGeometry)
void SubsurfaceScattering_Bind(RE::BSRenderPass* a_pass) { Self().Bind(a_pass); }
// TruePBR.cpp SetupMaterial, subsurface materials (Bottled TruePBR.cpp -> OnSubsurfaceMaterial)
void SubsurfaceScattering_OnSubsurfaceMaterial(bool a_foliage) { Self().OnSubsurfaceMaterial(a_foliage); }
// main.cpp kDataLoaded (Bottled SubsurfaceScattering::DataLoaded)
void SubsurfaceScattering_DataLoaded() { Self().DataLoaded(); }
// Deferred.cpp composite, before the composite dispatch (Bottled DeferredPasses -> sss.DrawSSS())
void SubsurfaceScattering_Draw(const D3D::Target& a_main, ID3D11ShaderResourceView* a_depth) { Self().Draw(a_main, a_depth); }
