// Linear Lighting: port of Community Shaders Features/LinearLighting.cpp (Bottled Shaders fork) for the
// forward path. Pieces, in the order a frame meets them:
//   - FrameBoundary (Present): decides Active() = enabled + replacement on + a tonemap owner running
//     (CS requires its own tonemapper for LL; ours is ERTonemap). A switch recompiles the shader cache,
//     because ENABLE_LL is a compile-time define. Writes the b6 LinearLightingSettings every frame.
//   - SetupGeometry wrappers (Lighting/Effect/Particle/Water, vtable slot 6): per-draw permutation bits
//     (BaseTextureIsWorking, SourceAlphaBlend, ProjectedTextureIsSRGB) and the current render pass.
//   - Upload-site hooks: the engine's Unmap calls after it fills PerMaterial/PerGeometry constants. There the
//     colours are still separable from their linear scalars, so they are rewritten as
//     linear(colour) * scalar. Only when the draw uses a replica pixel shader (vanilla expects sRGB).
//   - SetDirectionalAmbientColors detour: the six ambient colours become linear before the engine builds
//     its DALC matrix (also feeds the SharedData ambient SH).
//   - UI3DSceneManager render detour: RenderToUI=1 so replica shaders encode menu 3D for the UI.
// Not ported: ACEScg, Effects11/ENB, Light Limit Fix light flags, SkySync sun override (none exist here), and
// the ImageSpace volumetric-lighting colour hook (LiteShaders keeps vanilla ImageSpace shaders).
#include "LinearLighting.h"
#include "Profiler.h"

bool LLFIsLinearLight(const RE::NiLight* a_light);  // Features/LightLimitFix.cpp

#include "Config.h"
#include "D3D.h"
#include "Feature.h"
#include "Hook.h"
#include "Hooks.h"
#include "ShaderCache.h"
#include "SharedData.h"

#include <imgui.h>

namespace
{
	// ---- colour space (CS Utils/ColorSpace.cpp: exact sRGB EOTF) ----
	float SRGBToLinear(float a_v)
	{
		const float m = std::abs(a_v);
		const float l = m <= 0.04045f ? m / 12.92f : std::pow((m + 0.055f) / 1.055f, 2.4f);
		return std::copysign(l, a_v);
	}

	bool g_active = false;  // shaders compiled with ENABLE_LL
	bool g_hooks = false;   // every upload-site hook installed (else LL stays off)

	// perf overlay probe (actor flicker with the water cubemap throttle): what the engine fed LL this frame
	struct Probe
	{
		std::uint32_t dalcMain = 0, dalcCube = 0, litDraws = 0, noSun = 0;
		float         mainX[3]{}, cubeX[3]{};  // DALC +X colour (engine input, sRGB)
		float         sunScale = 0;
	};
	Probe g_probe, g_probeLast;  // render thread; g_probeLast = frame just finished
	std::uint32_t g_frameNo = 0;  // render thread; Present count (sun jump probe)

	// b6 LinearLightingSettings (Common/SharedData.hlsli, CS LinearLighting::PerFrameData)
	struct alignas(16) PerFrameData
	{
		std::uint32_t isMainOrLoadingMenu;
		float diffuseGamma;
		float directionalLightMult;
		float pointLightMult;
		float ambientMult;
		float glowmapMult;
		float effectLightingMult;
		float membraneEffectMult;
		float bloodEffectMult;
		float projectedEffectMult;
		float deferredEffectMult;
		float otherEffectMult;
		float particleEffectMult;
		float lightSpriteEffectMult;
		float fireEffectMult;
		float fireEffectCurve;
		float diffuseCurve;
		float diffuseWhiteReflectance;
		float waterGamma;
		float pad;
	};
	static_assert(sizeof(PerFrameData) == 80);

	bool MainOrLoadingMenu()
	{
		auto* ui = RE::UI::GetSingleton();
		return ui && (ui->IsMenuOpen(RE::MainMenu::MENU_NAME) || ui->IsMenuOpen(RE::LoadingMenu::MENU_NAME));
	}

	class LinearLightingFeature final : public Feature
	{
	public:
		std::string_view Id() const override { return "LinearLighting"; }
		std::string_view DisplayName() const override { return "Linear Lighting"; }

		// CS LinearLighting::Settings defaults
		struct Settings
		{
			float diffuseGamma = 2.2f;
			float diffuseMidReflectance = 0.2871746f;
			float diffuseWhiteReflectance = 1.0f;
			float directionalLightMult = 1.0f;
			float pointLightMult = 1.0f;
			float ambientMult = 1.0f;
			float emitColorMult = 1.0f;
			float glowmapMult = 0.66f;
			float effectLightingMult = 0.32f;
			float membraneEffectMult = 1.0f;
			float bloodEffectMult = 1.0f;
			float projectedEffectMult = 1.0f;
			float deferredEffectMult = 1.0f;
			float otherEffectMult = 1.0f;
			float particleEffectMult = 1.0f;
			float lightSpriteEffectMult = 1.0f;
			float fireEffectMult = 1.0f;
			float fireEffectCurve = 1.0f;
		} settings;

		void LoadSettings(const nlohmann::json& a_j) override
		{
			auto& s = settings;
			const auto get = [&](const char* a_key, float& a_v) { a_v = a_j.value(a_key, a_v); };
			get("diffuseGamma", s.diffuseGamma);
			get("diffuseMidReflectance", s.diffuseMidReflectance);
			get("diffuseWhiteReflectance", s.diffuseWhiteReflectance);
			get("directionalLightMult", s.directionalLightMult);
			get("pointLightMult", s.pointLightMult);
			get("ambientMult", s.ambientMult);
			get("emitColorMult", s.emitColorMult);
			get("glowmapMult", s.glowmapMult);
			get("effectLightingMult", s.effectLightingMult);
			get("membraneEffectMult", s.membraneEffectMult);
			get("bloodEffectMult", s.bloodEffectMult);
			get("projectedEffectMult", s.projectedEffectMult);
			get("deferredEffectMult", s.deferredEffectMult);
			get("otherEffectMult", s.otherEffectMult);
			get("particleEffectMult", s.particleEffectMult);
			get("lightSpriteEffectMult", s.lightSpriteEffectMult);
			get("fireEffectMult", s.fireEffectMult);
			get("fireEffectCurve", s.fireEffectCurve);
		}

		void SaveSettings(nlohmann::json& a_j) const override
		{
			const auto& s = settings;
			a_j["diffuseGamma"] = s.diffuseGamma;
			a_j["diffuseMidReflectance"] = s.diffuseMidReflectance;
			a_j["diffuseWhiteReflectance"] = s.diffuseWhiteReflectance;
			a_j["directionalLightMult"] = s.directionalLightMult;
			a_j["pointLightMult"] = s.pointLightMult;
			a_j["ambientMult"] = s.ambientMult;
			a_j["emitColorMult"] = s.emitColorMult;
			a_j["glowmapMult"] = s.glowmapMult;
			a_j["effectLightingMult"] = s.effectLightingMult;
			a_j["membraneEffectMult"] = s.membraneEffectMult;
			a_j["bloodEffectMult"] = s.bloodEffectMult;
			a_j["projectedEffectMult"] = s.projectedEffectMult;
			a_j["deferredEffectMult"] = s.deferredEffectMult;
			a_j["otherEffectMult"] = s.otherEffectMult;
			a_j["particleEffectMult"] = s.particleEffectMult;
			a_j["lightSpriteEffectMult"] = s.lightSpriteEffectMult;
			a_j["fireEffectMult"] = s.fireEffectMult;
			a_j["fireEffectCurve"] = s.fireEffectCurve;
		}

		void Sanitize() override
		{
			// same bounds CS GetCommonBufferData applies before upload
			auto& s = settings;
			const auto fin = [](float& a_v, float a_fallback, float a_min, float a_max) {
				a_v = std::clamp(std::isfinite(a_v) ? a_v : a_fallback, a_min, a_max);
			};
			fin(s.diffuseGamma, 2.2f, 0.1f, 4.0f);
			fin(s.diffuseWhiteReflectance, 1.0f, 0.001f, 1.0f);
			fin(s.diffuseMidReflectance, 0.2871746f, 0.0001f, s.diffuseWhiteReflectance * 0.999f);
			fin(s.fireEffectCurve, 1.0f, 0.1f, 8.0f);
			for (float* m : { &s.directionalLightMult, &s.pointLightMult, &s.ambientMult, &s.emitColorMult, &s.glowmapMult,
					 &s.effectLightingMult, &s.membraneEffectMult, &s.bloodEffectMult, &s.projectedEffectMult, &s.deferredEffectMult,
					 &s.otherEffectMult, &s.particleEffectMult, &s.lightSpriteEffectMult, &s.fireEffectMult })
				fin(*m, 1.0f, 0.0f, 10.0f);
		}

		void DrawSettings() override
		{
			auto& s = settings;
			ImGui::TextWrapped("Status: %s", g_active ? "active (linear)" :
			                                   !g_hooks                 ? "unavailable (hooks not installed, see log)" :
			                                                              "off (needs every scene shader class replaced + an enabled tonemap owner, e.g. ER Tonemap)");
			if (ImGui::Button("Reset to defaults"))
				s = Settings{};
			ImGui::SeparatorText("Lighting");
			ImGui::SliderFloat("Directional light", &s.directionalLightMult, 0.0f, 10.0f, "%.2f");
			ImGui::SliderFloat("Point light", &s.pointLightMult, 0.0f, 10.0f, "%.2f");
			ImGui::SliderFloat("Ambient", &s.ambientMult, 0.0f, 10.0f, "%.2f");
			ImGui::SliderFloat("Emissive colour", &s.emitColorMult, 0.0f, 10.0f, "%.2f");
			ImGui::SliderFloat("Glow map", &s.glowmapMult, 0.0f, 10.0f, "%.2f");
			ImGui::SeparatorText("Diffuse calibration");
			ImGui::SliderFloat("Diffuse gamma", &s.diffuseGamma, 0.1f, 4.0f, "%.3f");
			ImGui::SliderFloat("Reflectance at 0.5", &s.diffuseMidReflectance, 0.0001f, 0.999f, "%.4f");
			ImGui::SliderFloat("White reflectance", &s.diffuseWhiteReflectance, 0.001f, 1.0f, "%.3f");
			ImGui::SeparatorText("Effects");
			ImGui::SliderFloat("Effect lighting", &s.effectLightingMult, 0.0f, 10.0f, "%.2f");
			ImGui::SliderFloat("Membrane", &s.membraneEffectMult, 0.0f, 10.0f, "%.2f");
			ImGui::SliderFloat("Blood", &s.bloodEffectMult, 0.0f, 10.0f, "%.2f");
			ImGui::SliderFloat("Projected", &s.projectedEffectMult, 0.0f, 10.0f, "%.2f");
			ImGui::SliderFloat("Other effects", &s.otherEffectMult, 0.0f, 10.0f, "%.2f");
			ImGui::SliderFloat("Particles", &s.particleEffectMult, 0.0f, 10.0f, "%.2f");
			ImGui::SliderFloat("Light sprites", &s.lightSpriteEffectMult, 0.0f, 10.0f, "%.2f");
			ImGui::SliderFloat("Fire", &s.fireEffectMult, 0.0f, 10.0f, "%.2f");
			ImGui::SliderFloat("Fire curve", &s.fireEffectCurve, 0.1f, 8.0f, "%.2f");
			Sanitize();
		}

		void DrawOverlayStats() override
		{
			const auto& p = g_probeLast;
			const auto cube = Hooks::LastCubemapFrame();
			ImGui::Text("LL %s: DALC main %u (+X %.3f %.3f %.3f) cubemap %u (+X %.3f %.3f %.3f) | lit draws %u, no sun %u, sun scale %.2f",
				g_active ? "on" : "off", p.dalcMain, p.mainX[0], p.mainX[1], p.mainX[2], p.dalcCube, p.cubeX[0], p.cubeX[1], p.cubeX[2],
				p.litDraws, p.noSun, p.sunScale);
			ImGui::Text("  cubemap: %u calls, faces %02X, last call faces %02X", cube.calls, cube.faces, cube.lastFaces);
		}

		void ShaderDefines(std::vector<std::pair<std::string, std::string>>& a_out) const override
		{
			if (g_active)
				a_out.emplace_back("ENABLE_LL", "");
		}

		// CS LinearLighting::GetCommonBufferData; inactive = the neutral values CS uploads
		PerFrameData Data() const
		{
			const auto& s = settings;
			PerFrameData d{};
			d.isMainOrLoadingMenu = MainOrLoadingMenu();
			d.diffuseGamma = s.diffuseGamma;
			d.diffuseWhiteReflectance = s.diffuseWhiteReflectance;
			const float midpoint = std::pow(0.5f, d.diffuseGamma);
			d.diffuseCurve = s.diffuseMidReflectance * (1.0f - midpoint) / (midpoint * (d.diffuseWhiteReflectance - s.diffuseMidReflectance));
			d.waterGamma = 1.0f;
			d.directionalLightMult = d.pointLightMult = d.ambientMult = d.glowmapMult = d.effectLightingMult = 1.0f;
			d.membraneEffectMult = d.bloodEffectMult = d.projectedEffectMult = d.deferredEffectMult = d.otherEffectMult = 1.0f;
			d.particleEffectMult = d.lightSpriteEffectMult = d.fireEffectMult = d.fireEffectCurve = 1.0f;
			if (!g_active)
				return d;
			d.directionalLightMult = RE::NI_PI * s.directionalLightMult;  // no PhysicalSky here: always x pi
			d.pointLightMult = RE::NI_PI * s.pointLightMult;
			d.ambientMult = s.ambientMult;
			d.glowmapMult = s.glowmapMult;
			d.effectLightingMult = s.effectLightingMult;
			d.membraneEffectMult = s.membraneEffectMult;
			d.bloodEffectMult = s.bloodEffectMult;
			d.projectedEffectMult = s.projectedEffectMult;
			d.deferredEffectMult = s.deferredEffectMult;
			d.otherEffectMult = s.otherEffectMult;
			d.particleEffectMult = s.particleEffectMult;
			d.lightSpriteEffectMult = s.lightSpriteEffectMult;
			d.fireEffectMult = s.fireEffectMult;
			d.fireEffectCurve = s.fireEffectCurve;
			return d;
		}
	};

	Feature::Registrar<LinearLightingFeature> reg;
	LinearLightingFeature& Self() { return Feature::Registrar<LinearLightingFeature>::instance; }

	// ---- per-draw state (CS keeps the same thread_local: SetupGeometry reuses its spill slots before Unmap) ----
	thread_local RE::BSRenderPass* g_pass = nullptr;

	auto& ShadowState() { return RE::BSGraphics::RendererShadowState::GetSingleton()->GetRuntimeData(); }

	// engine shader flag bits (CS SIE::ShaderCache flags) and Permutation ExtraFlags
	constexpr std::uint32_t kLightingTruePbr = 1u << 3, kLightingSpecular = 1u << 9, kLightingProjectedUV = 1u << 15;
	constexpr std::uint32_t kEffectBlood = 1u << 14, kEffectMembrane = 1u << 15, kEffectLighting = 1u << 16, kEffectGrayscaleToColor = 1u << 19;
	constexpr std::uint32_t kExtraSourceAlphaBlend = 1u << 15, kExtraProjectedTextureIsSRGB = 1u << 21;

	using Group = RE::BSGraphics::ConstantGroupLevel;

	// address of constant `a_index` in the current pixel shader's group, only for replica draws
	float* PixelConstant(Group a_group, std::uint32_t a_index)
	{
		if (!Hooks::ReplacedTechnique())
			return nullptr;
		auto* shader = ShadowState().currentPixelShader;
		if (!shader)
			return nullptr;
		auto& buffer = shader->constantBuffers[static_cast<std::uint32_t>(a_group)];
		if (!buffer.buffer || !buffer.data)
			return nullptr;
		return reinterpret_cast<float*>(buffer.data) + shader->constantTable[a_index];
	}

	void WriteRGB(Group a_group, std::uint32_t a_index, const RE::NiColor& a_color, std::uint32_t a_element = 0)
	{
		if (auto* v = PixelConstant(a_group, a_index)) {
			v += a_element * 4;
			v[0] = a_color.red;
			v[1] = a_color.green;
			v[2] = a_color.blue;
		}
	}

	void WriteDirectionalLight(RE::BSRenderPass* a_pass, std::uint32_t a_index, bool a_effect = false)
	{
		if (!a_pass || !a_pass->sceneLights || !a_pass->numLights || !a_pass->sceneLights[0] || !a_pass->sceneLights[0]->light)
			return;
		const auto* light = skyrim_cast<RE::NiDirectionalLight*>(a_pass->sceneLights[0]->light.get());
		if (!light)
			return;
		const auto written = LinearLighting::LightColor(light, a_effect) * (light->GetLightRuntimeData().fade * LinearLighting::SunlightScale());
		WriteRGB(Group::PerGeometry, a_index, written);
		// flicker probe (user 0.10.10: Linear Lighting off stops it; same probe as Bottled's "Somnium DirJump"): the first
		// main-view sun value of each frame, logged when it differs from the previous frame's by > 10 % (first 300 jumps)
		if (!a_effect && !Hooks::InCubemapRender()) {
			static std::uint32_t lastFrame = ~0u, jumps = 0;
			static float         lastLum = -1.0f;
			const std::uint32_t  frame = g_frameNo;
			if (frame != lastFrame) {
				const float lum = 0.2126f * written.red + 0.7152f * written.green + 0.0722f * written.blue;
				if (lastLum >= 0.0f && std::abs(lum - lastLum) > 0.10f * std::max(lastLum, 1e-4f) && jumps < 300) {
					const auto& d = light->GetLightRuntimeData().diffuse;
					const auto& m = light->local.rotate;
					logger::info("[LinearLighting] sun jump frame {}: lum {:.4f} -> {:.4f}, diffuse ({:.3f},{:.3f},{:.3f}) fade {:.3f} sunlightScale {:.3f} dir ({:.3f},{:.3f},{:.3f}) light {}",
						frame, lastLum, lum, d.red, d.green, d.blue, light->GetLightRuntimeData().fade, LinearLighting::SunlightScale(),
						-m.entry[0][0], -m.entry[1][0], -m.entry[2][0], static_cast<const void*>(light));
					++jumps;
				}
				lastFrame = frame;
				lastLum = lum;
			}
		}
	}

	bool IsSRGB(DXGI_FORMAT a_f)
	{
		switch (a_f) {
		case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
		case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
		case DXGI_FORMAT_B8G8R8X8_UNORM_SRGB:
		case DXGI_FORMAT_BC1_UNORM_SRGB:
		case DXGI_FORMAT_BC2_UNORM_SRGB:
		case DXGI_FORMAT_BC3_UNORM_SRGB:
		case DXGI_FORMAT_BC7_UNORM_SRGB:
			return true;
		default:
			return false;
		}
	}

	// ---- SetupGeometry wrappers (vtable slot 6), CS LinearLighting.cpp SetupGeometry<Type> ----
	template <RE::BSShader::Type Type>
	struct SetupGeometry
	{
		static void thunk(RE::BSShader* a_shader, RE::BSRenderPass* a_pass, std::uint32_t a_flags)
		{
			Prof::Scope prof(Prof::kLinearLighting);
			auto* previous = std::exchange(g_pass, a_pass);
			if (!g_active) {
				Prof::Scope engine(Prof::kEngine);
				func(a_shader, a_pass, a_flags);
				g_pass = previous;
				return;
			}
			auto& perm = SharedData::permutation;
			if constexpr (Type == RE::BSShader::Type::Lighting) {
				// albedo sampled from a scene render target is already in working space
				perm.BaseTextureIsWorking = 0;
				if (a_pass && a_pass->shaderProperty && a_pass->shaderProperty->material) {
					const auto* material = static_cast<const RE::BSLightingShaderMaterialBase*>(a_pass->shaderProperty->material);
					const auto target = material->diffuseRenderTargetSourceIndex;
					perm.BaseTextureIsWorking = target == RE::RENDER_TARGETS::kWATER_REFLECTIONS ||
					                            (!perm.RenderToUI && (target == RE::RENDER_TARGETS::kMAIN || target == RE::RENDER_TARGETS::kMAIN_COPY));
				}
			}
			if constexpr (Type == RE::BSShader::Type::Effect || Type == RE::BSShader::Type::Particle) {
				auto& extra = perm.ExtraShaderDescriptor;
				extra &= ~kExtraSourceAlphaBlend;
				if (a_pass && a_pass->geometry && a_pass->shaderProperty &&
					!a_pass->shaderProperty->flags.any(RE::BSShaderProperty::EShaderPropertyFlag::kPremultAlpha)) {
					const auto* alpha = a_pass->geometry->GetGeometryRuntimeData().alphaProperty.get();
					using AF = RE::NiAlphaProperty::AlphaFunction;
					if (alpha && alpha->GetAlphaBlending() && alpha->GetSrcBlendMode() == AF::kSrcAlpha &&
						(alpha->GetDestBlendMode() == AF::kInvSrcAlpha || alpha->GetDestBlendMode() == AF::kOne))
						extra |= kExtraSourceAlphaBlend;
				}
			}
			{
				Prof::Scope engine(Prof::kEngine);
				func(a_shader, a_pass, a_flags);
			}
			if constexpr (Type == RE::BSShader::Type::Lighting) {
				auto& extra = perm.ExtraShaderDescriptor;
				extra &= ~kExtraProjectedTextureIsSRGB;
				if (Hooks::PixelDescriptor() & kLightingProjectedUV) {
					if (auto* srv = d3d_cast<ID3D11ShaderResourceView>(ShadowState().PSTexture[3])) {
						D3D11_SHADER_RESOURCE_VIEW_DESC desc{};
						srv->GetDesc(&desc);
						if (IsSRGB(desc.Format))
							extra |= kExtraProjectedTextureIsSRGB;
					}
				}
			}
			g_pass = previous;
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	// ---- upload sites: replace the engine's `context->Unmap(buffer, sub)` after it filled the constants ----
	struct LightingMaterialUpload
	{
		static void thunk(ID3D11DeviceContext* a_ctx, ID3D11Resource* a_buffer, UINT a_sub, const RE::BSLightingShaderMaterialBase* a_material)
		{
			const auto desc = Hooks::PixelDescriptor();
			if (a_material && g_active && (desc & kLightingSpecular) && !(desc & kLightingTruePbr))
				WriteRGB(Group::PerMaterial, 25, LinearLighting::ToWorking(a_material->specularColor) * a_material->specularColorScale);
			a_ctx->Unmap(a_buffer, a_sub);
		}
	};

	struct EffectMaterialUpload
	{
		static void thunk(ID3D11DeviceContext* a_ctx, ID3D11Resource* a_buffer, UINT a_sub, const RE::BSEffectShaderMaterial* a_material)
		{
			if (a_material && g_active && !(Hooks::PixelDescriptor() & (kEffectGrayscaleToColor | kEffectBlood))) {
				const auto& c = a_material->baseColor;
				WriteRGB(Group::PerMaterial, 15, LinearLighting::ToWorking({ c.red, c.green, c.blue }) * a_material->baseColorScale);
			}
			a_ctx->Unmap(a_buffer, a_sub);
		}
	};

	struct WaterMaterialUpload
	{
		static void thunk(ID3D11DeviceContext* a_ctx, ID3D11Resource* a_buffer, UINT a_sub, const RE::BSWaterShaderMaterial* a_material)
		{
			if (a_material && g_active) {
				static REL::Relocation<const RE::NiColor*> waterLighting{ REL::RelocationID(527901, 414848) };
				const auto lighting = LinearLighting::ToWorking(*waterLighting);
				const auto& deep = a_material->deepWaterColor;
				const auto& reflection = a_material->reflectionColor;
				WriteRGB(Group::PerMaterial, 1, LinearLighting::ToWorking(a_material->shallowWaterColor) * lighting);
				WriteRGB(Group::PerMaterial, 2, LinearLighting::ToWorking({ deep.red, deep.green, deep.blue }) * lighting);
				WriteRGB(Group::PerMaterial, 3, LinearLighting::ToWorking({ reflection.red, reflection.green, reflection.blue }) * lighting);
			}
			a_ctx->Unmap(a_buffer, a_sub);
		}
	};

	struct LightingGeometryUpload
	{
		static void thunk(ID3D11DeviceContext* a_ctx, ID3D11Resource* a_buffer)
		{
			auto* pass = g_pass;
			if (pass && g_active) {
				if (!Hooks::InCubemapRender()) {
					++g_probe.litDraws;
					if (!pass->sceneLights || !pass->numLights || !pass->sceneLights[0] || !pass->sceneLights[0]->light ||
						!skyrim_cast<RE::NiDirectionalLight*>(pass->sceneLights[0]->light.get()))
						++g_probe.noSun;
				}
				WriteDirectionalLight(pass, 4);
				const auto* property = static_cast<const RE::BSLightingShaderProperty*>(pass->shaderProperty);
				if (property && property->emissiveColor)
					WriteRGB(Group::PerGeometry, 8, LinearLighting::ToWorking(*property->emissiveColor) * (property->emissiveMult * Self().settings.emitColorMult));
				if (pass->sceneLights) {
					for (std::uint32_t i = 1; i < std::min<std::uint32_t>(pass->numLights, 8); ++i) {
						const auto* bsLight = pass->sceneLights[i];
						if (!bsLight || !bsLight->light)
							continue;
						const auto& data = bsLight->light->GetLightRuntimeData();
						WriteRGB(Group::PerGeometry, 2, LinearLighting::LightColor(bsLight->light.get()) * (data.fade * bsLight->lodDimmer), i - 1);
					}
				}
			}
			a_ctx->Unmap(a_buffer, 0);
		}
	};

	struct EffectGeometryUpload
	{
		static void thunk(ID3D11DeviceContext* a_ctx, ID3D11Resource* a_buffer)
		{
			auto* pass = g_pass;
			const auto desc = Hooks::PixelDescriptor();
			const bool membrane = desc & kEffectMembrane;
			if (pass && pass->shaderProperty && g_active) {
				if (!membrane && (desc & kEffectLighting))
					WriteDirectionalLight(pass, 11, true);
				auto* property = pass->shaderProperty;
				const bool grayscale = desc & kEffectGrayscaleToColor;
				if (membrane && property->effectData && !grayscale) {
					const auto& data = *property->effectData;
					WriteRGB(Group::PerGeometry, 0, LinearLighting::ToWorking({ data.fillColor.red, data.fillColor.green, data.fillColor.blue }) * data.baseFillScale);
				} else if (static REL::Relocation<const RE::NiRTTI*> effectRtti{ RE::BSEffectShaderProperty::Ni_RTTI };
						   !membrane && !grayscale && property->GetRTTI() == effectRtti.get()) {  // exact type, like CS
					const auto* effect = static_cast<const RE::BSEffectShaderProperty*>(property);
					WriteRGB(Group::PerGeometry, 0, LinearLighting::ToWorking(effect->emittanceColor ? *effect->emittanceColor : RE::NiColor{ 1.0f, 1.0f, 1.0f }));
				}
				if (!membrane && (desc & kEffectLighting) && pass->numLights && pass->sceneLights && pass->sceneLights[0]) {
					// effect point lights are stored channel-planar: r[4], g[4], b[4]
					for (std::uint32_t i = 1; i < std::min<std::uint32_t>(pass->numLights, 5); ++i) {
						const auto* bsLight = pass->sceneLights[i];
						if (!bsLight || !bsLight->light)
							continue;
						const auto& data = bsLight->light->GetLightRuntimeData();
						const auto color = LinearLighting::LightColor(bsLight->light.get()) * (data.fade * bsLight->lodDimmer);
						if (auto* r = PixelConstant(Group::PerGeometry, 8))
							r[i - 1] = color.red;
						if (auto* g = PixelConstant(Group::PerGeometry, 9))
							g[i - 1] = color.green;
						if (auto* b = PixelConstant(Group::PerGeometry, 10))
							b[i - 1] = color.blue;
					}
				}
			}
			a_ctx->Unmap(a_buffer, 0);
		}
	};

	struct WaterGeometryUpload
	{
		static void thunk(ID3D11DeviceContext* a_ctx, ID3D11Resource* a_buffer)
		{
			auto* pass = g_pass;
			const std::uint32_t lightCount = (Hooks::PixelDescriptor() >> 11) & 0xF;
			if (pass && pass->shaderProperty && pass->sceneLights && g_active && lightCount < 8) {
				const auto* material = static_cast<const RE::BSWaterShaderMaterial*>(pass->shaderProperty->material);
				for (std::uint32_t i = 0; material && i < lightCount && i + 1 < pass->numLights; ++i) {
					const auto* bsLight = pass->sceneLights[i + 1];
					if (!bsLight || !bsLight->light || !bsLight->affectWater)
						continue;
					const auto& data = bsLight->light->GetLightRuntimeData();
					// BSWaterShaderMaterial +0xAC: per-material light scale (CS reads it raw)
					const float lightScale = *reinterpret_cast<const float*>(reinterpret_cast<const std::byte*>(material) + 0xAC);
					WriteRGB(Group::PerGeometry, 18, LinearLighting::LightColor(bsLight->light.get()) * (data.fade * bsLight->lodDimmer * lightScale), i);
				}
			}
			a_ctx->Unmap(a_buffer, 0);
		}
	};

	// six DALC axis colours -> linear before the engine builds its ambient matrix
	struct DirectionalAmbientColors
	{
		RE::NiColor colors[3][2];
	};
	struct SetDirectionalAmbientColors
	{
		static void thunk(DirectionalAmbientColors& a_colors, RE::NiColor* a_specularTint, float a_fresnel)
		{
			const bool cube = Hooks::InCubemapRender();
			++(cube ? g_probe.dalcCube : g_probe.dalcMain);
			const auto& x = a_colors.colors[0][0];
			auto* out = cube ? g_probe.cubeX : g_probe.mainX;
			out[0] = x.red, out[1] = x.green, out[2] = x.blue;
			if (!g_active) {
				func(a_colors, a_specularTint, a_fresnel);
				return;
			}
			DirectionalAmbientColors converted = a_colors;
			for (auto& axis : converted.colors)
				for (auto& c : axis)
					c = LinearLighting::ToWorking(c);
			RE::NiColor tint{};
			auto* tintPtr = a_specularTint;
			if (a_specularTint) {
				tint = LinearLighting::ToWorking(*a_specularTint);
				tintPtr = &tint;
			}
			func(converted, tintPtr, a_fresnel);
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	// inventory / loading-screen 3D: the UI composites it directly, so replica shaders encode for display
	struct RenderMenuScene
	{
		static DWORD thunk(RE::UI3DSceneManager* a_manager, int a_scheme, RE::NiCamera* a_camera, bool a_arg4)
		{
			if (!g_active)
				return func(a_manager, a_scheme, a_camera, a_arg4);
			auto& renderToUI = SharedData::permutation.RenderToUI;
			const auto previous = renderToUI;
			renderToUI = 1;
			const auto result = func(a_manager, a_scheme, a_camera, a_arg4);
			renderToUI = previous;
			return result;
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	// x64 stub for the material sites: thunk(ctx, buffer, 0, material) where the material lives in rbx
	// (AE water: r15) at the call. Same code CS generates with Xbyak (LinearLighting::Load UploadCall).
	std::uintptr_t MakeMaterialStub(std::uintptr_t a_target, bool a_r15)
	{
		std::array<std::uint8_t, 18> code{
			0x49, 0x89, 0xD9,  // mov r9, rbx   (a_r15: 4D 89 F9 = mov r9, r15)
			0x45, 0x31, 0xC0,  // xor r8d, r8d
			0x48, 0xB8, 0, 0, 0, 0, 0, 0, 0, 0,  // mov rax, imm64
			0xFF, 0xE0         // jmp rax
		};
		if (a_r15) {
			code[0] = 0x4D;
			code[2] = 0xF9;
		}
		std::memcpy(code.data() + 8, &a_target, sizeof(a_target));
		auto* mem = SKSE::GetTrampoline().allocate(code.size());
		std::memcpy(mem, code.data(), code.size());
		return reinterpret_cast<std::uintptr_t>(mem);
	}

	template <std::size_t N>
	bool Matches(const char* a_name, std::uintptr_t a_addr, const std::array<std::uint8_t, N>& a_expected)
	{
		const auto* actual = reinterpret_cast<const std::uint8_t*>(a_addr);
		if (std::memcmp(actual, a_expected.data(), N) == 0)
			return true;
		std::string found;
		for (std::size_t i = 0; i < N; ++i)
			found += std::format("{:02X} ", actual[i]);
		logger::error("linear lighting: {} at base+{:#x} does not match the verified layout (found {}); ABORTED",
			a_name, a_addr - REL::Module::get().base(), found);
		return false;
	}
}

namespace LinearLighting
{
	bool Active() { return g_active; }

	void ToWorking(float* a_rgb3)
	{
		if (!g_active || !a_rgb3)
			return;
		for (int i = 0; i < 3; ++i)
			a_rgb3[i] = SRGBToLinear(a_rgb3[i]);
	}

	RE::NiColor ToWorking(RE::NiColor a_srgb)
	{
		ToWorking(&a_srgb.red);
		return a_srgb;
	}

	RE::NiColor LightColor(const RE::NiLight* a_light, bool a_effect)
	{
		if (!a_light)
			return {};
		auto color = a_effect ? static_cast<const RE::NiDirectionalLight*>(a_light)->GetDirectionalLightRuntimeData().effectColor :
		                        a_light->GetLightRuntimeData().diffuse;
		if (!a_effect && LLFIsLinearLight(a_light))
			return color;
		return ToWorking(color);
	}

	float EmitColorMult() { return Active() ? Self().settings.emitColorMult : 1.0f; }

	float SunlightScale()
	{
		auto* ism = RE::ImageSpaceManager::GetSingleton();
		return ism ? ism->GetImageSpaceData().baseData.hdr.sunlightScale : 1.0f;
	}

	void FrameBoundary(bool a_shaderHooks)
	{
		auto& self = Self();
		bool tonemapOwner = false;
		if (Config::Get().postProcess) {
			for (auto* f : Feature::All())
				tonemapOwner |= f->OwnsTonemap() && f->enabled && !f->failed;
		}
		// every class that draws lit colour into the scene must be replaced: a vanilla shader would read the
		// linear ambient (DALC) and write gamma values into a buffer the tonemap now treats as linear
		using T = RE::BSShader::Type;
		bool allClasses = true;
		for (auto type : { T::Lighting, T::Grass, T::Sky, T::Water, T::BloodSplatter, T::Effect, T::Particle, T::DistantTree })
			allClasses &= ShaderCache::Enabled(type);
		const bool want = self.enabled && !self.failed && g_hooks && a_shaderHooks && Config::Get().replaceShaders && tonemapOwner && allClasses;
		if (want != g_active) {
			g_active = want;
			ShaderCache::Clear();  // ENABLE_LL is a compile-time define
			// the reflections cubemap holds the other colour space; CS clears it on every LL switch
			if (auto* renderer = RE::BSGraphics::Renderer::GetSingleton()) {
				const float clear[4]{};
				for (auto* rtv : renderer->GetRendererData().cubemapRenderTargets[RE::RENDER_TARGETS_CUBEMAP::kREFLECTIONS].cubeSideRTV)
					if (rtv)
						D3D::context->ClearRenderTargetView(d3d_cast<ID3D11RenderTargetView>(rtv), clear);
			}
			for (auto* f : Feature::All()) {
				f->Sanitize();      // features re-push colour parameters in the new space
				f->ResetHistory();  // exposure adapted in the other space would jump (CS RequestHistoryReset)
			}
			logger::info("linear lighting {}", g_active ? "ON (scene lit in linear space)" : "off");
		}
		const auto data = self.Data();
		SharedData::SetFeatureData(SharedData::kLinearLightingOffset, &data, sizeof(data));
		g_probe.sunScale = SunlightScale();
		g_probeLast = std::exchange(g_probe, {});
		++g_frameNo;
	}

	void InstallHooks()
	{
		// every site is verified before anything is written: a mismatch leaves Linear Lighting unavailable
		constexpr std::array<std::uint8_t, 6> unmapCall{ 0x48, 0x8B, 0x01, 0xFF, 0x50, 0x78 };       // mov rax,[rcx]; call [rax+78h]
		constexpr std::array<std::uint8_t, 6> waterUnmapCall{ 0x45, 0x33, 0xC0, 0xFF, 0x50, 0x78 };  // xor r8d,r8d; call [rax+78h]
		constexpr std::array<std::uint8_t, 16> menuEntry{ 0x48, 0x8B, 0xC4, 0x44, 0x88, 0x48, 0x20, 0x55, 0x56, 0x57, 0x41, 0x54, 0x41, 0x55, 0x41, 0x56 };

		// Lighting geometry: SE / AE 1.6 / AE 1.7.99+ (CS Util::VersionedRelocation::Select(0xC1E, 0x12F0, 0x1312))
		const bool ae1799 = REL::Module::IsAE() && REL::Module::IsAtLeast(SKSE::RUNTIME_SSE_1_7_99);
		const std::uintptr_t lightingGeomOffset = !REL::Module::IsAE() ? 0xC1E : (ae1799 ? 0x1312 : 0x12F0);

		const auto lightingMaterial = REL::RelocationID(100563, 107298).address() + REL::Relocate(0xACD, 0xC65);
		const auto effectMaterial = REL::RelocationID(100744, 107525).address() + REL::Relocate(0x3E2, 0x3E3);
		const auto lightingGeometry = REL::RelocationID(100565, 107300).address() + lightingGeomOffset;
		const auto effectGeometry = REL::RelocationID(100746, 107527).address() + REL::Relocate(0xF16, 0xE6F);
		const auto waterMaterial = REL::RelocationID(100602, 107363).address() + REL::Relocate(0x5FA, 0x626);
		const auto waterGeometry = REL::RelocationID(100604, 107365).address() + REL::Relocate(0x52F, 0x61F);
		const auto menuScene = REL::RelocationID(51855, 52727).address();

		const bool sites = Matches("Lighting material Unmap", lightingMaterial, unmapCall) &&
		                   Matches("Effect material Unmap", effectMaterial, unmapCall) &&
		                   Matches("Lighting geometry Unmap", lightingGeometry, unmapCall) &&
		                   Matches("Effect geometry Unmap", effectGeometry, unmapCall) &&
		                   Matches("Water material Unmap", waterMaterial, unmapCall) &&
		                   Matches("Water geometry Unmap", waterGeometry, waterUnmapCall) &&
		                   Matches("UI3DSceneManager render", menuScene, menuEntry);
		if (!sites) {
			logger::error("linear lighting unavailable on this runtime");
			return;
		}

		if (!hook::detour<RenderMenuScene>(menuScene) || !hook::detour<SetDirectionalAmbientColors>(REL::RelocationID(98989, 105643))) {
			logger::error("linear lighting: detour failed; unavailable");
			return;
		}

		REL::Relocation<std::uintptr_t> lightingVtbl{ RE::VTABLE_BSLightingShader[0] };
		SetupGeometry<RE::BSShader::Type::Lighting>::func = lightingVtbl.write_vfunc(0x6, SetupGeometry<RE::BSShader::Type::Lighting>::thunk);
		REL::Relocation<std::uintptr_t> effectVtbl{ RE::VTABLE_BSEffectShader[0] };
		SetupGeometry<RE::BSShader::Type::Effect>::func = effectVtbl.write_vfunc(0x6, SetupGeometry<RE::BSShader::Type::Effect>::thunk);
		REL::Relocation<std::uintptr_t> particleVtbl{ RE::VTABLE_BSParticleShader[0] };
		SetupGeometry<RE::BSShader::Type::Particle>::func = particleVtbl.write_vfunc(0x6, SetupGeometry<RE::BSShader::Type::Particle>::thunk);
		REL::Relocation<std::uintptr_t> waterVtbl{ RE::VTABLE_BSWaterShader[0] };
		SetupGeometry<RE::BSShader::Type::Water>::func = waterVtbl.write_vfunc(0x6, SetupGeometry<RE::BSShader::Type::Water>::thunk);

		auto& t = SKSE::GetTrampoline();
		t.write_call<6>(lightingMaterial, MakeMaterialStub(reinterpret_cast<std::uintptr_t>(&LightingMaterialUpload::thunk), false));
		t.write_call<6>(effectMaterial, MakeMaterialStub(reinterpret_cast<std::uintptr_t>(&EffectMaterialUpload::thunk), false));
		t.write_call<6>(waterMaterial, MakeMaterialStub(reinterpret_cast<std::uintptr_t>(&WaterMaterialUpload::thunk), REL::Module::IsAE()));
		t.write_call<6>(lightingGeometry, reinterpret_cast<std::uintptr_t>(&LightingGeometryUpload::thunk));
		t.write_call<6>(effectGeometry, reinterpret_cast<std::uintptr_t>(&EffectGeometryUpload::thunk));
		t.write_call<6>(waterGeometry, reinterpret_cast<std::uintptr_t>(&WaterGeometryUpload::thunk));

		g_hooks = true;
		logger::info("linear lighting: 6 upload sites, 4 SetupGeometry wrappers, DALC + menu-scene detours installed");
	}
}
