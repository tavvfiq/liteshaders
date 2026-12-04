// True PBR feature: port of Community Shaders src/TruePBR.cpp (Bottled Shaders fork, GPL-3.0). See TruePBR.h.
//
// Engine hooks (all CS's, same IDs / vtable slots):
//   BGSTextureSet::ToShaderTextureSet (detour)      remember the record a material is being built from
//   BSLightingShaderProperty::OnLoadTextureSet       ... and forget it afterwards
//   BSLightingShaderProperty vfuncs 0x18 / 0x1E / 0x2A  NIF load (PBR material), per-NIF extra data, TruePbr pass bit
//   BSLightingShader vfuncs 0x4 / 0x6                PBR material constants, light-count / ambient-specular bits
//   BSLightingShader::GetPixelTechnique (replaced)   keep the TruePbr bit in the pixel descriptor
//   TESForm Get/SetFormEditorID on 5 vtables         the engine drops these editor IDs; JSON is keyed by them
//   BSTempEffectSimpleDecal / GeometryDecal          PBR decals
//   TESObjectSTAT Clone3D (vfunc 0x4A)               PBR material objects (MATO)
//   TESObjectLAND::SetupMaterial (detour)            PBR landscape
// LiteShaders differences: GetPixelTechnique keeps the bit only while PBR can render (feature on, Lighting
// replaced), otherwise it is the vanilla function and PBR meshes draw with vanilla shaders as before.
// SetupMaterial only takes the PBR path when Hooks.cpp actually bound the PBR object (Hooks::PBRTechniqueActive).
#include "Features/TruePBR.h"
#include "Profiler.h"
#include "Features/Terrain.h"

#include "D3D.h"
#include "Features/TruePBR/BSLightingShaderMaterialPBR.h"
#include "Features/TruePBR/BSLightingShaderMaterialPBRLandscape.h"
#include "Features/TruePBRGrass.h"
#include "Hook.h"
#include "Hooks.h"
#include "ShaderCache.h"
#include "ShaderCompiler.h"
#include "SharedData.h"

#include <imgui.h>

void SubsurfaceScattering_OnSubsurfaceMaterial(bool a_foliage);  // Features/SubsurfaceScattering.cpp

namespace
{
	constexpr std::size_t kTruePBROffset = 1792;  // FeatureData.truePBRSettings (fxc; tools/compile_test.py)

	// CS SIE::ShaderCache::LightingShaderFlags / LightingShaderTechniques (subset)
	namespace LF
	{
		constexpr std::uint32_t VC = 1u << 0, Skinned = 1u << 1, ModelSpaceNormals = 1u << 2, TruePbr = 1u << 3,
								Deferred = 1u << 4, LandscapeSeams = 1u << 5, Specular = 1u << 9, ProjectedUV = 1u << 15,
								AnisoLighting = 1u << 16, AmbientSpecular = 1u << 17, CharacterLight = 1u << 22;
	}
	namespace LT
	{
		// CS SIE::ShaderCache::LightingShaderTechniques (Bottled ShaderCache.h:663). 0.9.7: TreeAnim was 11 and MTLandLODBlend 16
		// (= Eye): PBR terrain outside the player's cell (LOD-blend technique 19) drew black, user 0.9.6.
		constexpr std::uint32_t None = 0, MTLand = 8, LODLand = 9, TreeAnim = 12, LODObjects = 13, LODObjectHD = 15, MTLandLODBlend = 19, LODLandNoise = 18;
	}

	// CS ShaderConstants::LightingPS (the indices ShaderCache::GetPSObject's constant table uses)
	namespace PSC
	{
		constexpr std::size_t ParallaxOccData = 22, LODTexParams = 24, SparkleParams = 26, MultiLayerParallaxData = 27,
							  LightingEffectParams = 28, CharacterLightParams = 35, PBRFlags = 36, PBRParams1 = 37, PBRParams2 = 43,
							  LandscapeTexture1GlintParameters = 44, MaterialObjectRGBScale = 50;
	}

	// ---- JSON (CS NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT: absent keys keep defaults) ----
	void ReadColor(const nlohmann::json& a_j, const char* a_key, RE::NiColor& a_out)
	{
		if (auto it = a_j.find(a_key); it != a_j.end() && it->is_array() && it->size() == 3 && (*it)[0].is_number() && (*it)[1].is_number() && (*it)[2].is_number())
			a_out = { (*it)[0].get<float>(), (*it)[1].get<float>(), (*it)[2].get<float>() };
	}

	GlintParameters ReadGlint(const nlohmann::json& a_j, GlintParameters a_g)
	{
		if (auto it = a_j.find("glintParameters"); it != a_j.end() && it->is_object()) {
			const auto& j = *it;
			a_g.enabled = j.value("enabled", a_g.enabled);
			a_g.screenSpaceScale = j.value("screenSpaceScale", a_g.screenSpaceScale);
			a_g.logMicrofacetDensity = j.value("logMicrofacetDensity", a_g.logMicrofacetDensity);
			a_g.microfacetRoughness = j.value("microfacetRoughness", a_g.microfacetRoughness);
			a_g.densityRandomization = j.value("densityRandomization", a_g.densityRandomization);
		}
		return a_g;
	}

	TruePBR::PBRTextureSetData ReadTextureSet(const nlohmann::json& j)
	{
		TruePBR::PBRTextureSetData d;
		d.roughnessScale = j.value("roughnessScale", d.roughnessScale);
		d.displacementScale = j.value("displacementScale", d.displacementScale);
		d.specularLevel = j.value("specularLevel", d.specularLevel);
		ReadColor(j, "subsurfaceColor", d.subsurfaceColor);
		d.subsurfaceOpacity = j.value("subsurfaceOpacity", d.subsurfaceOpacity);
		d.subsurfaceBalance = j.value("subsurfaceBalance", d.subsurfaceBalance);
		d.thinSurface = j.value("thinSurface", d.thinSurface);
		d.foliage = j.value("foliage", d.foliage);
		d.thinSurfaceSpecularWeight = j.value("thinSurfaceSpecularWeight", d.thinSurfaceSpecularWeight);
		d.thinSurfaceBackSpecularWeight = j.value("thinSurfaceBackSpecularWeight", d.thinSurfaceBackSpecularWeight);
		d.thinSurfaceBackRoughnessScale = j.value("thinSurfaceBackRoughnessScale", d.thinSurfaceBackRoughnessScale);
		ReadColor(j, "coatColor", d.coatColor);
		d.coatStrength = j.value("coatStrength", d.coatStrength);
		d.coatRoughness = j.value("coatRoughness", d.coatRoughness);
		d.coatSpecularLevel = j.value("coatSpecularLevel", d.coatSpecularLevel);
		d.innerLayerDisplacementOffset = j.value("innerLayerDisplacementOffset", d.innerLayerDisplacementOffset);
		ReadColor(j, "fuzzColor", d.fuzzColor);
		d.fuzzWeight = j.value("fuzzWeight", d.fuzzWeight);
		d.fuzzRoughness = j.value("fuzzRoughness", d.fuzzRoughness);
		d.fuzzRoughnessTexture = j.value("fuzzRoughnessTexture", d.fuzzRoughnessTexture);
		d.glintParameters = ReadGlint(j, d.glintParameters);
		return d;
	}

	TruePBR::PBRMaterialObjectData ReadMaterialObject(const nlohmann::json& j)
	{
		TruePBR::PBRMaterialObjectData d;
		if (auto it = j.find("baseColorScale"); it != j.end() && it->is_array() && it->size() == 3)
			d.baseColorScale = { (*it)[0].get<float>(), (*it)[1].get<float>(), (*it)[2].get<float>() };
		d.roughness = j.value("roughness", d.roughness);
		d.specularLevel = j.value("specularLevel", d.specularLevel);
		d.glintParameters = ReadGlint(j, d.glintParameters);
		return d;
	}

	// CS PNState::ReadPBRRecordConfigs: every Data\<folder>\*.json, sorted, keyed by file stem (= editor ID)
	template <class T, class Fn>
	std::size_t ReadRecordConfigs(const char* a_folder, std::unordered_map<std::string, T>& a_out, Fn a_read)
	{
		a_out.clear();
		std::error_code ec;
		const std::filesystem::path root = std::filesystem::path("Data") / a_folder;
		if (!std::filesystem::exists(root, ec))
			return 0;
		std::vector<std::filesystem::path> files;
		for (std::filesystem::directory_iterator it(root, ec), end; !ec && it != end; it.increment(ec))
			if (it->path().extension() == ".json")
				files.push_back(it->path());
		std::ranges::sort(files);
		std::size_t failed = 0;
		for (const auto& path : files) {
			try {
				std::ifstream in(path);
				const auto j = nlohmann::json::parse(in, nullptr, true, true);
				a_out.insert_or_assign(path.stem().string(), a_read(j));
			} catch (const std::exception& e) {
				++failed;
				logger::warn("[TruePBR] {} unreadable ({})", path.string(), e.what());
			}
		}
		logger::info("[TruePBR] {}: {} configs ({} unreadable)", root.string(), a_out.size(), failed);
		return a_out.size();
	}

	RE::BGSTextureSet* GetSeasonalSwap(RE::BGSTextureSet* a_textureSet)  // CS Util::GetSeasonalSwap
	{
		if (a_textureSet && a_textureSet->pad12C > 0)
			if (auto* form = RE::TESForm::LookupByID<RE::BGSTextureSet>(a_textureSet->pad12C))
				return form;
		return a_textureSet;
	}

	RE::TESLandTexture* GetDefaultLandTexture()
	{
		static const REL::Relocation<RE::TESLandTexture**> address{ RELOCATION_ID(514783, 400936) };
		return *address;
	}

	auto& GraphicsState() { return RE::BSGraphics::State::GetSingleton()->GetRuntimeData(); }

	// ---- PS t80-t91: landscape displacement / RMAOS (CS ExtendedRendererState) ----
	struct ExtendedRendererState
	{
		static constexpr std::uint32_t NumPSTextures = 12;
		static constexpr std::uint32_t FirstPSTexture = 80;

		std::uint32_t                                          modifiedBits = 0;
		std::array<ID3D11ShaderResourceView*, NumPSTextures> textures{};

		void SetPSTexture(std::size_t a_index, RE::BSGraphics::Texture* a_texture)
		{
			textures[a_index] = a_texture ? d3d_cast<ID3D11ShaderResourceView>(a_texture->resourceView) : nullptr;
			modifiedBits |= 1u << a_index;
		}
	} g_extended;

	bool IsPBRShaderProperty(const RE::BSShaderProperty* a_property)
	{
		using F = RE::BSShaderMaterial::Feature;
		return a_property->material != nullptr && a_property->flags.any(RE::BSShaderProperty::EShaderPropertyFlag::kVertexLighting) &&
		       (a_property->material->GetFeature() == F::kDefault || a_property->material->GetFeature() == F::kMultiTexLandLODBlend);
	}

	// vtable of our own material classes: a stray TruePbr bit (a pass this feature did not build) must never make
	// SetupMaterial read PBR fields past the end of a vanilla material
	const void* PBRVtable()
	{
		static const void* vtable = [] { BSLightingShaderMaterialPBR m; return *reinterpret_cast<void**>(&m); }();
		return vtable;
	}
	const void* PBRLandVtable()
	{
		static const void* vtable = [] { BSLightingShaderMaterialPBRLandscape m; return *reinterpret_cast<void**>(&m); }();
		return vtable;
	}

	// ======================= hooks (CS TruePBR.cpp, same order) =======================

	struct BGSTextureSet_ToShaderTextureSet
	{
		static RE::BSShaderTextureSet* thunk(RE::BGSTextureSet* a_textureSet)
		{
			TruePBR::Get().currentTextureSet = a_textureSet;
			return func(a_textureSet);
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	struct BSLightingShaderProperty_OnLoadTextureSet
	{
		static void thunk(RE::BSLightingShaderProperty* a_property, void* a2)
		{
			func(a_property, a2);
			TruePBR::Get().currentTextureSet = nullptr;
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	// CS BSLightingShaderProperty_LoadBinary: full replacement of the engine's reader (it never calls func)
	struct BSLightingShaderProperty_LoadBinary
	{
		static void thunk(RE::BSLightingShaderProperty* property, RE::NiStream& stream)
		{
			using enum RE::BSShaderProperty::EShaderPropertyFlag;

			RE::BSShaderMaterial::Feature feature = RE::BSShaderMaterial::Feature::kDefault;
			stream.iStr->read(&feature, 1);

			{
				auto vtable = REL::Relocation<void***>(RE::NiShadeProperty::VTABLE[0]);
				auto baseMethod = reinterpret_cast<void (*)(RE::NiShadeProperty*, RE::NiStream&)>((vtable.get()[0x18]));
				baseMethod(property, stream);
			}

			stream.iStr->read(&property->flags, 1);

			bool isPbr = false;
			{
				RE::BSLightingShaderMaterialBase* material = nullptr;
				if (property->flags.any(kMenuScreen)) {
					auto* pbrMaterial = BSLightingShaderMaterialPBR::Make();
					pbrMaterial->inputFilePath = stream.inputFilePath;
					pbrMaterial->loadedWithFeature = feature;
					material = pbrMaterial;
					isPbr = true;
				} else {
					material = RE::BSLightingShaderMaterialBase::CreateMaterial(feature);
				}
				property->SetMaterial(nullptr, false);
				property->material = material;
			}

			{
				stream.iStr->read(&property->material->texCoordOffset[0].x, 1);
				stream.iStr->read(&property->material->texCoordOffset[0].y, 1);
				stream.iStr->read(&property->material->texCoordScale[0].x, 1);
				stream.iStr->read(&property->material->texCoordScale[0].y, 1);

				property->material->texCoordOffset[1] = property->material->texCoordOffset[0];
				property->material->texCoordScale[1] = property->material->texCoordScale[0];
			}

			stream.LoadLinkID();

			{
				RE::NiColor emissiveColor{};
				stream.iStr->read(&emissiveColor.red, 1);
				stream.iStr->read(&emissiveColor.green, 1);
				stream.iStr->read(&emissiveColor.blue, 1);

				if (property->emissiveColor != nullptr && property->flags.any(kOwnEmit)) {
					*property->emissiveColor = emissiveColor;
				}
			}

			stream.iStr->read(&property->emissiveMult, 1);

			static_cast<RE::BSLightingShaderMaterialBase*>(property->material)->LoadBinary(stream);

			if (isPbr) {
				auto pbrMaterial = static_cast<BSLightingShaderMaterialPBR*>(property->material);
				if (property->flags.any(kMultiLayerParallax)) {
					pbrMaterial->pbrFlags.set(PBRFlags::TwoLayer);
					if (property->flags.any(kSoftLighting))
						pbrMaterial->pbrFlags.set(PBRFlags::InterlayerParallax);
					if (property->flags.any(kBackLighting))
						pbrMaterial->pbrFlags.set(PBRFlags::CoatNormal);
					if (property->flags.any(kEffectLighting))
						pbrMaterial->pbrFlags.set(PBRFlags::ColoredCoat);
				} else if (property->flags.any(kBackLighting)) {
					pbrMaterial->pbrFlags.set(PBRFlags::HairMarschner);
				} else {
					// These NIF flags select thin-surface behavior only outside coat and hair materials.
					if (property->flags.any(kAnisotropicLighting))
						pbrMaterial->nifThinSurfaceFlags.set(PBRFlags::ThinSurface);
					if (property->flags.any(kEffectLighting))
						pbrMaterial->nifThinSurfaceFlags.set(PBRFlags::Foliage);
					pbrMaterial->pbrFlags.set(pbrMaterial->nifThinSurfaceFlags.get());

					if (property->flags.any(kRimLighting))
						pbrMaterial->pbrFlags.set(PBRFlags::Subsurface);
					if (property->flags.any(kSoftLighting))
						pbrMaterial->pbrFlags.set(PBRFlags::Fuzz);
					else if (property->flags.any(kFitSlope))
						pbrMaterial->glintParameters.enabled = true;
				}

				// CS: kMenuScreen marks PBR in the NIF; internally kVertexLighting (unused by Lighting) carries it
				property->flags.set(kVertexLighting);

				property->flags.reset(kMenuScreen, kSpecular, kGlowMap, kEnvMap, kMultiLayerParallax, kSoftLighting, kRimLighting, kBackLighting, kAnisotropicLighting, kEffectLighting, kFitSlope);
			} else {
				// There are some modded non-PBR meshes with kVertexLighting enabled.
				property->flags.reset(kVertexLighting);
			}
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	std::span<const float> GetNifFloats(RE::BSLightingShaderProperty* a_property, const char* a_name, std::uint32_t a_count, const RE::NiStream& a_stream)
	{
		const auto* extra = a_property->GetExtraData(a_name);
		if (!extra)
			return {};
		const auto* floats = netimmerse_cast<const RE::NiFloatsExtraData*>(extra);
		if (!floats || floats->size != a_count || !floats->value) {
			logger::warn("[TruePBR] {} has invalid {} extra data, expected {} floats", a_stream.inputFilePath, a_name, a_count);
			return {};
		}
		return { floats->value, floats->size };
	}

	struct BSLightingShaderProperty_PostLinkObject
	{
		static void thunk(RE::BSLightingShaderProperty* property, RE::NiStream& stream)
		{
			func(property, stream);
			if (!IsPBRShaderProperty(property))
				return;

			const auto thinSurfaceParameters = GetNifFloats(property, "PBRThinSurface", 4, stream);
			const auto fuzzParameters = GetNifFloats(property, "PBRFuzz", 2, stream);
			if (thinSurfaceParameters.empty() && fuzzParameters.empty())
				return;

			auto* material = static_cast<BSLightingShaderMaterialPBR*>(property->material);
			if (*reinterpret_cast<void**>(material) != PBRVtable() || material->pbrFlags.any(PBRFlags::TwoLayer, PBRFlags::HairMarschner))
				return;

			// Per-NIF values must not modify a material shared by another shader property.
			BSLightingShaderMaterialPBR source;
			source.CopyMembers(material);
			if (const auto* textureSetData = BSLightingShaderMaterialPBR::GetExtensions(&source).textureSetData)
				source.ApplyTextureSetData(*textureSetData);

			bool applied = false;
			if (!thinSurfaceParameters.empty()) {
				if (source.ApplyNifThinSurfaceParameters(thinSurfaceParameters))
					applied = true;
				else
					logger::warn("[TruePBR] {} has non-finite PBRThinSurface parameters", stream.inputFilePath);
			}
			if (!fuzzParameters.empty()) {
				if (source.ApplyNifFuzzParameters(fuzzParameters))
					applied = true;
				else
					logger::warn("[TruePBR] {} has invalid PBRFuzz values, expected finite roughness and 0 or 1", stream.inputFilePath);
			}

			if (applied)
				property->SetMaterial(&source, true);
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	// Lighting passes: drop CS-only bits 3-5 (the engine's point-light count lives there until SetupGeometry,
	// CS moves it into SetupGeometry below), then mark PBR passes; Specular off, AnisoLighting = glint.
	struct BSLightingShaderProperty_GetRenderPasses
	{
		static RE::BSShaderProperty::RenderPassArray* thunk(RE::BSLightingShaderProperty* property, RE::BSGeometry* geometry, std::uint32_t renderFlags, RE::BSShaderAccumulator* accumulator)
		{
			Prof::Scope prof(Prof::kTruePBRPasses);
			RE::BSShaderProperty::RenderPassArray* renderPasses = nullptr;
			{
				Prof::Scope engine(Prof::kEngine);
				renderPasses = func(property, geometry, renderFlags, accumulator);
			}
			if (renderPasses == nullptr)
				return renderPasses;

			// the TruePbr bit only while PBR can render: vanilla SetupGeometry must not see it for a vanilla PS
			const bool isPbr = IsPBRShaderProperty(property) && TruePBR::Get().Renderable();
			for (auto* pass = renderPasses->head; pass != nullptr; pass = pass->next) {
				if (pass->shader->shaderType != RE::BSShader::Type::Lighting)
					continue;
				constexpr std::uint32_t LightingTechniqueStart = 0x4800002D;
				auto lightingTechnique = pass->passEnum - LightingTechniqueStart;
				auto lightingFlags = lightingTechnique & ~(~0u << 24);
				const auto lightingType = (lightingTechnique >> 24) & 0x3F;
				lightingFlags &= ~(LF::TruePbr | LF::Deferred | LF::LandscapeSeams);
				// Landscape Seams: blended quads draw the LANDSCAPE_SEAMS permutation (set after the light-count bits are gone)
				if ((lightingType == LT::MTLand || lightingType == LT::MTLandLODBlend) && TruePBR::Get().Renderable() && LandscapeSeams::Blended(geometry))
					lightingFlags |= LF::LandscapeSeams;
				if (isPbr) {
					lightingFlags |= LF::TruePbr;
					lightingFlags &= ~LF::Specular;
					if (property->flags.any(RE::BSShaderProperty::EShaderPropertyFlag::kMultiTextureLandscape)) {
						auto* material = static_cast<BSLightingShaderMaterialPBRLandscape*>(property->material);
						if (*reinterpret_cast<void**>(material) == PBRLandVtable() && material->HasGlint())
							lightingFlags |= LF::AnisoLighting;
					} else {
						auto* material = static_cast<BSLightingShaderMaterialPBR*>(property->material);
						if (*reinterpret_cast<void**>(material) == PBRVtable() &&
							(material->glintParameters.enabled || (property->flags.any(RE::BSShaderProperty::EShaderPropertyFlag::kProjectedUV) && material->projectedMaterialGlintParameters.enabled)))
							lightingFlags |= LF::AnisoLighting;
					}
				}
				lightingTechnique = (lightingType << 24) | lightingFlags;
				pass->passEnum = lightingTechnique + LightingTechniqueStart;
			}
			return renderPasses;
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	struct BSLightingShader_SetupGeometry
	{
		static void thunk(RE::BSLightingShader* shader, RE::BSRenderPass* pass, std::uint32_t renderFlags)
		{
			Prof::Scope prof(Prof::kTruePBRGeometry);
			const auto originalTechnique = shader->currentRawTechnique;
			if ((shader->currentRawTechnique & LF::TruePbr) != 0 && Hooks::PBRTechniqueActive()) {
				shader->currentRawTechnique |= LF::AmbientSpecular;
				shader->currentRawTechnique ^= LF::AnisoLighting;
			}
			shader->currentRawTechnique &= ~0b111000u;
			shader->currentRawTechnique |= (std::min((pass->numLights - 1), 7) << 3);
			{
				Prof::Scope engine(Prof::kEngine);
				func(shader, pass, renderFlags);
			}
			shader->currentRawTechnique = originalTechnique;
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	// replaces the engine function (verified bytes before install): vanilla clears bits 3-8
	struct BSLightingShader_GetPixelTechnique
	{
		static std::uint32_t thunk(std::uint32_t rawTechnique)
		{
			std::uint32_t pixelTechnique = rawTechnique;
			pixelTechnique &= ~0b111000000u;
			if (!TruePBR::Get().Renderable())
				pixelTechnique &= ~0b111000u;  // vanilla: no PBR pixel permutations without the replica
			if ((pixelTechnique & LF::ModelSpaceNormals) == 0)
				pixelTechnique &= ~LF::Skinned;
			pixelTechnique |= LF::VC;
			return pixelTechnique;
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	struct TESForm_GetFormEditorID
	{
		static const char* thunk(const RE::TESForm* form)
		{
			auto& self = TruePBR::Get();
			std::shared_lock lock(self.editorIDLock);
			auto it = self.editorIDs.find(form->GetFormID());
			return it == self.editorIDs.cend() ? "" : it->second.c_str();
		}
	};

	template <int N>  // one original per vtable
	struct TESForm_SetFormEditorID
	{
		static bool thunk(RE::TESForm* form, const char* editorId)
		{
			{
				auto& self = TruePBR::Get();
				std::unique_lock lock(self.editorIDLock);
				// first ID wins: GetFormEditorID hands out c_str() pointers that must stay valid
				self.editorIDs.try_emplace(form->GetFormID(), editorId ? editorId : "");
			}
			return func(form, editorId);
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	void SetDecalFlags(RE::BSLightingShaderProperty* a_property, BSLightingShaderMaterialPBR* a_material)
	{
		constexpr static RE::NiColor whiteColor(1.f, 1.f, 1.f);
		*a_property->emissiveColor = whiteColor;
		const bool hasEmissive = a_material->emissiveTexture != nullptr && a_material->emissiveTexture != GraphicsState().defaultTextureBlack;
		a_property->emissiveMult = hasEmissive ? 1.f : 0.f;
	}

	struct BSTempEffectSimpleDecal_SetupGeometry
	{
		static void thunk(RE::BSTempEffectSimpleDecal* decal, RE::BSGeometry* geometry, RE::BGSTextureSet* textureSet, bool blended)
		{
			func(decal, geometry, textureSet, blended);
			if (!TruePBR::Get().hooksInstalled)
				return;
			static const REL::Relocation<const RE::NiRTTI*> lightingRtti{ RE::BSLightingShaderProperty::Ni_RTTI };
			auto* unknownProperty = geometry->GetGeometryRuntimeData().shaderProperty.get();
			auto* shaderProperty = unknownProperty && unknownProperty->GetRTTI() == lightingRtti.get() ? static_cast<RE::BSLightingShaderProperty*>(unknownProperty) : nullptr;
			if (shaderProperty != nullptr && TruePBR::Get().IsPBRTextureSet(textureSet)) {
				{
					BSLightingShaderMaterialPBR srcMaterial;
					shaderProperty->SetMaterial(&srcMaterial, true);
				}
				auto pbrMaterial = static_cast<BSLightingShaderMaterialPBR*>(shaderProperty->material);
				pbrMaterial->OnLoadTextureSet(0, textureSet);
				SetDecalFlags(shaderProperty, pbrMaterial);
				using enum RE::BSShaderProperty::EShaderPropertyFlag8;
				shaderProperty->SetFlags(kParallaxOcclusion, false);
				shaderProperty->SetFlags(kParallax, false);
				shaderProperty->SetFlags(kGlowMap, false);
				shaderProperty->SetFlags(kEnvMap, false);
				shaderProperty->SetFlags(kSpecular, false);
				shaderProperty->SetFlags(kVertexLighting, true);
			}
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	struct BSTempEffectGeometryDecal_Initialize
	{
		static void thunk(RE::BSTempEffectGeometryDecal* decal)
		{
			func(decal);
			if (TruePBR::Get().hooksInstalled && decal->decal != nullptr && TruePBR::Get().IsPBRTextureSet(decal->texSet)) {
				auto* shaderProperty = RE::BSLightingShaderProperty::Create();
				if (!shaderProperty)
					return;
				{
					BSLightingShaderMaterialPBR srcMaterial;
					shaderProperty->SetMaterial(&srcMaterial, true);
				}
				auto pbrMaterial = static_cast<BSLightingShaderMaterialPBR*>(shaderProperty->material);
				pbrMaterial->OnLoadTextureSet(0, decal->texSet);
				SetDecalFlags(shaderProperty, pbrMaterial);
				{
					using enum RE::BSShaderProperty::EShaderPropertyFlag8;
					shaderProperty->SetFlags(kSkinned, true);
					shaderProperty->SetFlags(kDynamicDecal, true);
					shaderProperty->SetFlags(kZBufferTest, true);
					shaderProperty->SetFlags(kZBufferWrite, false);
					shaderProperty->SetFlags(kVertexLighting, true);
				}
				if (auto* alphaProperty = static_cast<RE::NiAlphaProperty*>(decal->decal->GetGeometryRuntimeData().alphaProperty.get()))
					alphaProperty->alphaFlags = (alphaProperty->alphaFlags & ~0x1FE) | 0xED;
				shaderProperty->SetupGeometry(decal->decal.get());
				decal->decal->GetGeometryRuntimeData().shaderProperty = RE::NiPointer(shaderProperty);
			}
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	struct TESBoundObject_Clone3D
	{
		static RE::NiAVObject* thunk(RE::TESBoundObject* object, RE::TESObjectREFR* ref, bool arg3)
		{
			auto* result = func(object, ref, arg3);
			if (result == nullptr || ref == nullptr || ref->data.objectReference == nullptr || ref->data.objectReference->formType != RE::FormType::Static)
				return result;
			auto* stat = static_cast<RE::TESObjectSTAT*>(ref->data.objectReference);
			RE::BGSMaterialObject* currentMato = stat->data.materialObj;
			auto* pbrData = (currentMato != nullptr && currentMato->directionalData.singlePass) ? TruePBR::Get().GetPBRMaterialObjectData(currentMato) : nullptr;
			if (pbrData == nullptr)
				return result;
			RE::BSVisit::TraverseScenegraphGeometries(result, [pbrData, ref](RE::BSGeometry* geometry) {
				auto* shaderProperty = static_cast<RE::BSShaderProperty*>(geometry->GetGeometryRuntimeData().shaderProperty.get());
				if (!shaderProperty || shaderProperty->GetMaterialType() != RE::BSShaderMaterial::Type::kLighting ||
					!shaderProperty->flags.any(RE::BSShaderProperty::EShaderPropertyFlag::kVertexLighting))
					return RE::BSVisit::BSVisitControl::kContinue;
				auto* material = static_cast<BSLightingShaderMaterialPBR*>(shaderProperty->material);
				if (!material || *reinterpret_cast<void**>(material) != PBRVtable())
					return RE::BSVisit::BSVisitControl::kContinue;
				auto& ext = BSLightingShaderMaterialPBR::GetExtensions(material);
				const auto prevOwnerRefID = ext.lastOwnerRefFormID;
				// CS fork-before-write: a material shared with another ref that uses a different MATO is cloned first
				const bool wouldContaminate = (prevOwnerRefID != 0) && (prevOwnerRefID != ref->GetFormID()) && (ext.materialObjectData != pbrData);
				BSLightingShaderMaterialPBR* targetMat = material;
				if (wouldContaminate) {
					{
						BSLightingShaderMaterialPBR srcMaterial;
						srcMaterial.CopyMembers(material);
						shaderProperty->SetMaterial(&srcMaterial, true);
					}
					targetMat = static_cast<BSLightingShaderMaterialPBR*>(shaderProperty->material);
					if (!targetMat) {
						logger::warn("[TruePBR] failed to clone PBR material for ref {:08X}; skipping to avoid contamination", ref->GetFormID());
						return RE::BSVisit::BSVisitControl::kContinue;
					}
				}
				targetMat->ApplyMaterialObjectData(*pbrData);
				auto& targetExt = BSLightingShaderMaterialPBR::GetExtensions(targetMat);
				targetExt.materialObjectData = pbrData;
				targetExt.lastOwnerRefFormID = ref->GetFormID();
				return RE::BSVisit::BSVisitControl::kContinue;
			});
			return result;
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	struct LAND_SetupMaterial
	{
		static bool thunk(RE::TESObjectLAND* land)
		{
			const bool vanillaResult = func(land);
			// Terrain Helper keys its height maps by the vanilla material hash: before PBR replaces the material (CS order)
			if (vanillaResult)
				TerrainHelper::OnLandSetup(land);
			// only while PBR renders: a PBR landscape material can never be drawn by the vanilla shaders
			const bool result = (TruePBR::Get().Renderable() && TruePBR::Get().TESObjectLAND_SetupMaterial(land)) || vanillaResult;
			if (result)
				LandscapeSeams::OnLandSetup(land);  // after PBR (CS: its detour is outer); reads quad textures only
			return result;
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	struct Lighting_SetupMaterial
	{
		static void thunk(RE::BSLightingShader* shader, const RE::BSLightingShaderMaterialBase* material)
		{
			TerrainHelper::OnSetupMaterial(nullptr);  // clear its descriptor bits on every path; re-set below for vanilla terrain
			if (TruePBR::Get().BSLightingShader_SetupMaterial(shader, material))
				return;
			// a PBR landscape material is laid out differently from the engine's landscape material: never hand it
			// to the engine (PBR off at runtime / object still compiling: the quad keeps the last bound textures)
			if (*reinterpret_cast<void* const*>(material) == PBRLandVtable())
				return;
			// Vanilla dereferences these unconditionally; they are null when the texture set never loaded or was cleared.
			if ((material->diffuseRenderTargetSourceIndex == -1 && !material->diffuseTexture) || !material->normalTexture)
				return;
			func(shader, material);
			TerrainHelper::OnSetupMaterial(material);  // PS t92-t97 + descriptor bits for terrain height maps
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	void SetupPBRLandscapeTextureParameters(BSLightingShaderMaterialPBRLandscape& material, const TruePBR::PBRTextureSetData& textureSetData, std::uint32_t textureIndex)
	{
		material.displacementScales[textureIndex] = textureSetData.displacementScale;
		material.roughnessScales[textureIndex] = textureSetData.roughnessScale;
		material.specularLevels[textureIndex] = textureSetData.specularLevel;
		material.glintParameters[textureIndex] = textureSetData.glintParameters;
	}

	void SetupLandscapeTexture(BSLightingShaderMaterialPBRLandscape& material, RE::TESLandTexture& landTexture, std::uint32_t textureIndex, std::array<TruePBR::PBRTextureSetData*, BSLightingShaderMaterialPBRLandscape::NumTiles>& textureSets)
	{
		if (textureIndex >= 6)
			return;
		auto textureSet = GetSeasonalSwap(landTexture.textureSet);
		if (textureSet == nullptr)
			return;
		auto* textureSetData = TruePBR::Get().GetPBRTextureSetData(textureSet);
		const bool isPbr = textureSetData != nullptr;
		textureSets[textureIndex] = textureSetData;

		textureSet->SetTexture(BSLightingShaderMaterialPBRLandscape::BaseColorTexture, material.landscapeBaseColorTextures[textureIndex]);
		textureSet->SetTexture(BSLightingShaderMaterialPBRLandscape::NormalTexture, material.landscapeNormalTextures[textureIndex]);
		if (isPbr) {
			textureSet->SetTexture(BSLightingShaderMaterialPBRLandscape::RmaosTexture, material.landscapeRMAOSTextures[textureIndex]);
			textureSet->SetTexture(BSLightingShaderMaterialPBRLandscape::DisplacementTexture, material.landscapeDisplacementTextures[textureIndex]);
			SetupPBRLandscapeTextureParameters(material, *textureSetData, textureIndex);
		}
		material.isPbr[textureIndex] = isPbr;
		if (material.landscapeBaseColorTextures[textureIndex] != nullptr)
			material.numLandscapeTextures = std::max(material.numLandscapeTextures, textureIndex + 1);
	}

	bool HasFuzzRoughnessTexture(const BSLightingShaderMaterialPBR* material)
	{
		if (!material->fuzzRoughnessTexture || material->displacementTexture == GraphicsState().defaultTextureBlack)
			return false;
		const auto* texture = material->displacementTexture.get();
		return texture != nullptr && texture->rendererTexture != nullptr && texture->rendererTexture->resourceView != nullptr;
	}

	template <class T>
	void WriteVfunc(const char* a_name, REL::VariantID a_vtable, std::size_t a_index)
	{
		REL::Relocation<std::uintptr_t> vtbl{ a_vtable };
		T::func = vtbl.write_vfunc(a_index, T::thunk);
		logger::debug("[TruePBR] vfunc {} slot {:#x} hooked", a_name, a_index);
	}
}

// ======================= feature =======================

TruePBR& TruePBR::Get() { return Feature::Registrar<TruePBR>::instance; }

bool TruePBR::Renderable() const
{
	return hooksInstalled && enabled && !failed && ShaderCache::Enabled(RE::BSShader::Type::Lighting);
}

void TruePBR::LoadSettings(const nlohmann::json& a_j)
{
	auto& s = settings;
	s.VertexAOStrength = a_j.value("VertexAOStrength", s.VertexAOStrength);
	s.EnableMicroShadows = a_j.value("EnableMicroShadows", s.EnableMicroShadows);
	s.MicroShadowStrength = a_j.value("MicroShadowStrength", s.MicroShadowStrength);
	s.EnableMultiScatter = a_j.value("EnableMultiScatter", s.EnableMultiScatter);
	s.EnableHorizonOcclusion = a_j.value("EnableHorizonOcclusion", s.EnableHorizonOcclusion);
}

void TruePBR::SaveSettings(nlohmann::json& a_j) const
{
	const auto& s = settings;
	a_j["VertexAOStrength"] = s.VertexAOStrength;
	a_j["EnableMicroShadows"] = s.EnableMicroShadows;
	a_j["MicroShadowStrength"] = s.MicroShadowStrength;
	a_j["EnableMultiScatter"] = s.EnableMultiScatter;
	a_j["EnableHorizonOcclusion"] = s.EnableHorizonOcclusion;
}

void TruePBR::Sanitize()
{
	auto& s = settings;
	s.VertexAOStrength = std::isfinite(s.VertexAOStrength) ? std::clamp(s.VertexAOStrength, 0.0f, 1.0f) : 1.0f;
	s.MicroShadowStrength = std::isfinite(s.MicroShadowStrength) ? std::clamp(s.MicroShadowStrength, 0.0f, 1.0f) : 1.0f;
	s.EnableMicroShadows = s.EnableMicroShadows ? 1 : 0;
	s.EnableMultiScatter = s.EnableMultiScatter ? 1 : 0;
	s.EnableHorizonOcclusion = s.EnableHorizonOcclusion ? 1 : 0;
}

void TruePBR::DrawSettings()
{
	auto& s = settings;
	if (ImGui::Button("Reset to defaults"))
		s = Settings{};
	ImGui::TextWrapped("Physically based materials for meshes, decals and landscape authored for Community Shaders True PBR "
					   "(Data\\PBRTextureSets, Data\\PBRMaterialObjects). Needs Lighting replacement.");
	ImGui::Text("Status: %s | %zu texture sets, %zu material objects", Renderable() ? "active" : (hooksInstalled ? "inactive (feature or Lighting replacement off)" : "hooks not installed"),
		pbrTextureSets.size(), pbrMaterialObjects.size());
	ImGui::Text("PBR grass: %s, %u grass properties converted", grassHooks ? (ShaderCache::Enabled(RE::BSShader::Type::Grass) ? "active" : "inactive (Grass replacement off)") : "hooks not installed",
		TruePBRGrass::ConvertedCount());
	ImGui::SliderFloat("Vertex AO strength", &s.VertexAOStrength, 0.f, 1.f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
	bool micro = s.EnableMicroShadows != 0, multi = s.EnableMultiScatter != 0, horizon = s.EnableHorizonOcclusion != 0;
	if (ImGui::Checkbox("Micro shadows", &micro))
		s.EnableMicroShadows = micro;
	if (micro)
		ImGui::SliderFloat("Micro shadow strength", &s.MicroShadowStrength, 0.f, 1.f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
	if (ImGui::Checkbox("Multiple scattering", &multi))
		s.EnableMultiScatter = multi;
	if (ImGui::Checkbox("Horizon occlusion", &horizon))
		s.EnableHorizonOcclusion = horizon;
}

void TruePBR::FrameBoundary()
{
	// CS: TruePBR is core (always loaded), so its b6 block is always the real settings
	SharedData::SetFeatureData(kTruePBROffset, &settings, sizeof(settings));
	if (Renderable() && !glintsAttempted)
		SetupGlintsTexture();  // between frames: a compute dispatch here cannot disturb a draw sequence
}

// ---- hooks: verified where a byte check is possible; any failure leaves PBR inactive (vanilla draws) ----
void TruePBR::InstallHooks()
{
	// GetPixelTechnique is replaced, not chained: check it is still the 0x12-byte vanilla function
	const auto pixelTechnique = REL::RelocationID(101633, 108700).address();
	constexpr std::array<std::uint8_t, 12> kPixelTechnique{ 0x8B, 0xC1, 0xD1, 0xE8, 0x83, 0xE0, 0x02, 0x0D, 0x05, 0xFE, 0xFF, 0xFF };
	if (std::memcmp(reinterpret_cast<const void*>(pixelTechnique), kPixelTechnique.data(), kPixelTechnique.size()) != 0)
		throw std::runtime_error("BSLightingShader::GetPixelTechnique is not the vanilla function (hooked by another plugin?)");

	LoadRecordConfigs();  // before any NIF / texture set loads (kPostPostLoad)

	const bool detours = hook::detour<BGSTextureSet_ToShaderTextureSet>(REL::RelocationID(20905, 21361)) &&
	                     hook::detour<BSLightingShaderProperty_OnLoadTextureSet>(REL::RelocationID(99865, 106510)) &&
	                     hook::detour<BSTempEffectSimpleDecal_SetupGeometry>(REL::RelocationID(29253, 30108)) &&
	                     hook::detour<LAND_SetupMaterial>(REL::RelocationID(18368, 18791)) &&
	                     hook::detour<BSLightingShader_GetPixelTechnique>(pixelTechnique);
	if (!detours)
		throw std::runtime_error("a True PBR detour failed (see log)");

	WriteVfunc<BSLightingShaderProperty_LoadBinary>("BSLightingShaderProperty::LoadBinary", RE::VTABLE_BSLightingShaderProperty[0], 0x18);
	WriteVfunc<BSLightingShaderProperty_PostLinkObject>("BSLightingShaderProperty::PostLinkObject", RE::VTABLE_BSLightingShaderProperty[0], 0x1E);
	WriteVfunc<BSLightingShaderProperty_GetRenderPasses>("BSLightingShaderProperty::GetRenderPasses", RE::VTABLE_BSLightingShaderProperty[0], 0x2A);
	WriteVfunc<BSLightingShader_SetupGeometry>("BSLightingShader::SetupGeometry", RE::VTABLE_BSLightingShader[0], 0x6);
	WriteVfunc<Lighting_SetupMaterial>("BSLightingShader::SetupMaterial", RE::VTABLE_BSLightingShader[0], 0x4);
	WriteVfunc<TESForm_SetFormEditorID<0>>("TESLandTexture::SetFormEditorID", RE::VTABLE_TESLandTexture[0], 0x33);
	WriteVfunc<TESForm_SetFormEditorID<1>>("BGSTextureSet::SetFormEditorID", RE::VTABLE_BGSTextureSet[0], 0x33);
	WriteVfunc<TESForm_SetFormEditorID<2>>("BGSMaterialObject::SetFormEditorID", RE::VTABLE_BGSMaterialObject[0], 0x33);
	WriteVfunc<TESForm_SetFormEditorID<3>>("BGSLightingTemplate::SetFormEditorID", RE::VTABLE_BGSLightingTemplate[0], 0x33);
	WriteVfunc<TESForm_SetFormEditorID<4>>("TESWeather::SetFormEditorID", RE::VTABLE_TESWeather[0], 0x33);
	for (const auto& vtable : { RE::VTABLE_TESLandTexture[0], RE::VTABLE_BGSTextureSet[0], RE::VTABLE_BGSMaterialObject[0], RE::VTABLE_BGSLightingTemplate[0], RE::VTABLE_TESWeather[0] }) {
		REL::Relocation<std::uintptr_t> vtbl{ vtable };
		vtbl.write_vfunc(0x32, TESForm_GetFormEditorID::thunk);  // CS: replaced, the engine returns "" for these
	}
	WriteVfunc<BSTempEffectGeometryDecal_Initialize>("BSTempEffectGeometryDecal::Initialize", RE::VTABLE_BSTempEffectGeometryDecal[0], 0x25);
	WriteVfunc<TESBoundObject_Clone3D>("TESObjectSTAT::Clone3D", RE::VTABLE_TESObjectSTAT[0], 0x4A);
	hooksInstalled = true;
	logger::info("[TruePBR] hooks installed: 5 detours (GetPixelTechnique replaced), 16 vfuncs");
	// PBR grass (0.9.1): its own sites; a failure leaves grass vanilla and keeps the mesh / landscape PBR above
	try {
		TruePBRGrass::Install();
		grassHooks = true;
	} catch (const std::exception& e) {
		logger::error("[TruePBR] PBR grass disabled: {}", e.what());
	}
}

void TruePBR::LoadRecordConfigs()
{
	ReadRecordConfigs("PBRTextureSets", pbrTextureSets, ReadTextureSet);
	ReadRecordConfigs("PBRMaterialObjects", pbrMaterialObjects, ReadMaterialObject);
}

TruePBR::PBRTextureSetData* TruePBR::GetPBRTextureSetData(const RE::TESForm* a_textureSet)
{
	if (a_textureSet == nullptr)
		return nullptr;
	auto it = pbrTextureSets.find(a_textureSet->GetFormEditorID());
	return it == pbrTextureSets.end() ? nullptr : &it->second;
}

TruePBR::PBRMaterialObjectData* TruePBR::GetPBRMaterialObjectData(const RE::TESForm* a_materialObject)
{
	if (a_materialObject == nullptr)
		return nullptr;
	auto it = pbrMaterialObjects.find(a_materialObject->GetFormEditorID());
	return it == pbrMaterialObjects.end() ? nullptr : &it->second;
}

void TruePBR::DataLoaded()
{
	auto& self = Get();
	if (!self.hooksInstalled)
		return;
	self.defaultPbrLandTextureSet = RE::TESForm::LookupByEditorID<RE::BGSTextureSet>("DefaultPBRLand");
	self.SetupDefaultPBRLandTextureSet();
}

void TruePBR::SetupDefaultPBRLandTextureSet()
{
	if (!defaultLandTextureSetReplaced && defaultPbrLandTextureSet != nullptr) {
		if (auto* defaultLandTexture = GetDefaultLandTexture()) {
			logger::info("[TruePBR] replacing default land texture set record with {}", defaultPbrLandTextureSet->GetFormEditorID());
			defaultLandTexture->textureSet = defaultPbrLandTextureSet;
			defaultLandTextureSetReplaced = true;
		}
	}
}

// CS SetupGlintsTexture: 128x128 RGBA32F noise from Common/Glints/noisegen.cs.hlsl, PS t20
void TruePBR::SetupGlintsTexture()
{
	glintsAttempted = true;
	constexpr UINT size = 128;
	const D3D11_TEXTURE2D_DESC desc{ size, size, 1, 1, DXGI_FORMAT_R32G32B32A32_FLOAT, { 1, 0 }, D3D11_USAGE_DEFAULT,
		D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS, 0, 0 };
	ComPtr<ID3D11UnorderedAccessView> uav;
	if (FAILED(D3D::device->CreateTexture2D(&desc, nullptr, &glintsTexture)) || FAILED(D3D::device->CreateShaderResourceView(glintsTexture.Get(), nullptr, &glintsSrv)) ||
		FAILED(D3D::device->CreateUnorderedAccessView(glintsTexture.Get(), nullptr, &uav))) {
		logger::error("[TruePBR] glint noise texture creation failed; glints read zero");
		glintsSrv.Reset();
		return;
	}
	ComPtr<ID3D11ComputeShader> cs;
	if (auto code = ShaderCompiler::Compile({ "Data\\Shaders\\Common\\Glints\\noisegen.cs.hlsl", "main", "cs_5_0", {} }))
		D3D::device->CreateComputeShader(code->GetBufferPointer(), code->GetBufferSize(), nullptr, &cs);
	if (!cs) {
		logger::error("[TruePBR] Common/Glints/noisegen.cs.hlsl failed to compile; glints read zero");
		return;
	}
	auto*                      c = D3D::context;
	ID3D11UnorderedAccessView* uavs[1]{ uav.Get() };
	c->CSSetShader(cs.Get(), nullptr, 0);
	c->CSSetUnorderedAccessViews(0, 1, uavs, nullptr);
	c->Dispatch((size + 31) >> 5, (size + 31) >> 5, 1);
	uavs[0] = nullptr;
	c->CSSetUnorderedAccessViews(0, 1, uavs, nullptr);
	c->CSSetShader(nullptr, nullptr, 0);
	logger::info("[TruePBR] glint noise generated");
}

// CS State::Draw -> TruePBR::SetShaderResources (+ the t20 bind CS does once per frame in Prepass)
void TruePBR::OnDraw(bool a_pbrDraw)
{
	auto& self = Get();
	if (!a_pbrDraw)
		return;
	auto* c = D3D::context;
	ID3D11ShaderResourceView* glints = self.glintsSrv.Get();
	c->PSSetShaderResources(20, 1, &glints);
	std::uint32_t mask = g_extended.modifiedBits;
	while (mask) {
		const std::uint32_t start = std::countr_zero(mask);
		const std::uint32_t count = std::countr_one(mask >> start);
		c->PSSetShaderResources(ExtendedRendererState::FirstPSTexture + start, count, &g_extended.textures[start]);
		mask &= ~(((1u << count) - 1u) << start);
	}
	g_extended.modifiedBits = 0;
}

RE::BGSTextureSet* TruePBR::SeasonalSwap(RE::BGSTextureSet* a_textureSet) { return GetSeasonalSwap(a_textureSet); }
RE::TESLandTexture* TruePBR::DefaultLandTexture() { return GetDefaultLandTexture(); }

bool TruePBR::IsPBRLand(const RE::TESObjectLAND* land)
{
	if (land == nullptr || land->loadedData == nullptr)
		return false;
	for (std::uint32_t quadIndex = 0; quadIndex < 4; ++quadIndex) {
		if (land->loadedData->defQuadTextures[quadIndex] != nullptr) {
			if (IsPBRTextureSet(GetSeasonalSwap(land->loadedData->defQuadTextures[quadIndex]->textureSet)))
				return true;
		} else if (defaultPbrLandTextureSet != nullptr) {
			return true;
		}
		for (std::uint32_t textureIndex = 0; textureIndex < 6; ++textureIndex) {
			if (land->loadedData->quadTextures[quadIndex][textureIndex] != nullptr) {
				if (IsPBRTextureSet(GetSeasonalSwap(land->loadedData->quadTextures[quadIndex][textureIndex]->textureSet)))
					return true;
			}
		}
	}
	return false;
}

bool TruePBR::TESObjectLAND_SetupMaterial(RE::TESObjectLAND* land)
{
	if (!IsPBRLand(land))
		return false;
	if (land->loadedData == nullptr || land->loadedData->mesh[0] == nullptr)
		return false;

	land->data.flags.set(static_cast<RE::OBJ_LAND::Flag>(8));
	for (std::uint32_t quadIndex = 0; quadIndex < 4; ++quadIndex) {
		auto* quadMesh = land->loadedData->mesh[quadIndex];
		if (quadMesh == nullptr || quadMesh->GetChildren().empty() || quadMesh->GetChildren()[0] == nullptr)
			continue;

		auto* shaderProperty = RE::BSLightingShaderProperty::Create();
		if (!shaderProperty)
			continue;
		{
			BSLightingShaderMaterialPBRLandscape srcMaterial;
			shaderProperty->SetMaterial(&srcMaterial, true);
		}

		auto  material = static_cast<BSLightingShaderMaterialPBRLandscape*>(shaderProperty->material);
		const auto& stateData = GraphicsState();
		for (std::uint32_t textureIndex = 0; textureIndex < BSLightingShaderMaterialPBRLandscape::NumTiles; ++textureIndex) {
			material->landscapeBaseColorTextures[textureIndex] = stateData.defaultTextureBlack;
			material->landscapeNormalTextures[textureIndex] = stateData.defaultTextureNormalMap;
			material->landscapeDisplacementTextures[textureIndex] = stateData.defaultTextureBlack;
			material->landscapeRMAOSTextures[textureIndex] = stateData.defaultTextureWhite;
		}

		auto& textureSets = BSLightingShaderMaterialPBRLandscape::GetTextureSets(material);
		if (auto defTexture = land->loadedData->defQuadTextures[quadIndex])
			SetupLandscapeTexture(*material, *defTexture, 0, textureSets);
		else if (auto* defaultLand = GetDefaultLandTexture())
			SetupLandscapeTexture(*material, *defaultLand, 0, textureSets);
		for (std::uint32_t textureIndex = 0; textureIndex < BSLightingShaderMaterialPBRLandscape::NumTiles - 1; ++textureIndex) {
			if (auto landTexture = land->loadedData->quadTextures[quadIndex][textureIndex])
				SetupLandscapeTexture(*material, *landTexture, textureIndex + 1, textureSets);
		}

		static auto* landFade = RE::INISettingCollection::GetSingleton()->GetSetting("bEnableLandFade:Display");
		if (landFade && landFade->GetBool())
			shaderProperty->unk108 = 0.0f;  // CS writes false into this field

		bool noLODLandBlend = false;
		if (auto* worldSpace = RE::TES::GetSingleton()->GetRuntimeData2().worldSpace) {
			if (auto* terrainManager = worldSpace->GetTerrainManager())
				noLODLandBlend = reinterpret_cast<bool*>(terrainManager)[0x36];
		}
		using enum RE::BSShaderProperty::EShaderPropertyFlag8;
		shaderProperty->SetFlags(kMultiTextureLandscape, true);
		shaderProperty->SetFlags(kReceiveShadows, true);
		shaderProperty->SetFlags(kCastShadows, true);
		shaderProperty->SetFlags(kNoLODLandBlend, noLODLandBlend);
		shaderProperty->SetFlags(kVertexLighting, true);

		auto geometry = static_cast<RE::BSGeometry*>(quadMesh->GetChildren()[0].get());
		shaderProperty->SetupGeometry(geometry);
		geometry->GetGeometryRuntimeData().shaderProperty = RE::NiPointer(shaderProperty);

		RE::BSShaderManager::State::GetSingleton().shadowSceneNode[0]->AttachObject(geometry);
	}
	return true;
}

// CS TruePBR::BSLightingShader_SetupMaterial: only while Hooks.cpp bound the PBR object for this technique
bool TruePBR::BSLightingShader_SetupMaterial(RE::BSLightingShader* shader, const RE::BSLightingShaderMaterialBase* material)
{
	using RE::BSGraphics::ConstantGroupLevel;
	if (!Hooks::PBRTechniqueActive())
		return false;
	auto lightingFlags = shader->currentRawTechnique & ~(~0u << 24);
	auto lightingType = (shader->currentRawTechnique >> 24) & 0x3F;
	if (lightingType == LT::LODLand || lightingType == LT::LODLandNoise || !(lightingFlags & LF::TruePbr))
		return false;

	auto* shadowState = RE::BSGraphics::RendererShadowState::GetSingleton();
	auto* renderer = RE::BSGraphics::Renderer::GetSingleton();
	auto& smState = RE::BSShaderManager::State::GetSingleton();
	const auto& stateData = GraphicsState();

	if (lightingType == LT::MTLand || lightingType == LT::MTLandLODBlend) {
		if (*reinterpret_cast<void* const*>(material) != PBRLandVtable())
			return false;
	} else if (lightingType == LT::None || lightingType == LT::TreeAnim || lightingType == LT::LODObjects || lightingType == LT::LODObjectHD) {
		if (*reinterpret_cast<void* const*>(material) != PBRVtable())
			return false;
		auto* pbrMaterial = static_cast<const BSLightingShaderMaterialPBR*>(material);
		if (!pbrMaterial->diffuseTexture || !pbrMaterial->normalTexture || !pbrMaterial->rmaosTexture) {
			logger::warn("[TruePBR] {} missing a base texture; treating as nonPBR", pbrMaterial->inputFilePath);
			return false;
		}
	} else {
		return false;  // other techniques (none expected with TruePbr): the engine's own material setup
	}

	RE::BSGraphics::Renderer::PrepareVSConstantGroup(ConstantGroupLevel::PerMaterial);
	RE::BSGraphics::Renderer::PreparePSConstantGroup(ConstantGroupLevel::PerMaterial);

	if (lightingType == LT::MTLand || lightingType == LT::MTLandLODBlend) {
		auto* pbrMaterial = static_cast<const BSLightingShaderMaterialPBRLandscape*>(material);
		constexpr std::size_t NormalStartIndex = 7;
		using BSLM = BSLightingShaderMaterialPBRLandscape;
		for (std::uint32_t textureIndex = 0; textureIndex < BSLM::NumTiles; ++textureIndex) {
			if (pbrMaterial->landscapeBaseColorTextures[textureIndex] != nullptr) {
				shadowState->SetPSTexture(textureIndex, pbrMaterial->landscapeBaseColorTextures[textureIndex]->rendererTexture);
				shadowState->SetPSTextureAddressMode(textureIndex, RE::BSGraphics::TextureAddressMode::kWrapSWrapT);
				shadowState->SetPSTextureFilterMode(textureIndex, RE::BSGraphics::TextureFilterMode::kAnisotropic);
			}
			if (pbrMaterial->landscapeNormalTextures[textureIndex] != nullptr) {
				const std::uint32_t normalTextureIndex = NormalStartIndex + textureIndex;
				shadowState->SetPSTexture(normalTextureIndex, pbrMaterial->landscapeNormalTextures[textureIndex]->rendererTexture);
				shadowState->SetPSTextureAddressMode(normalTextureIndex, RE::BSGraphics::TextureAddressMode::kWrapSWrapT);
				shadowState->SetPSTextureFilterMode(normalTextureIndex, RE::BSGraphics::TextureFilterMode::kAnisotropic);
			}
			if (pbrMaterial->landscapeDisplacementTextures[textureIndex] != nullptr)
				g_extended.SetPSTexture(textureIndex, pbrMaterial->landscapeDisplacementTextures[textureIndex]->rendererTexture);
			if (pbrMaterial->landscapeRMAOSTextures[textureIndex] != nullptr)
				g_extended.SetPSTexture(BSLM::NumTiles + textureIndex, pbrMaterial->landscapeRMAOSTextures[textureIndex]->rendererTexture);
		}
		if (pbrMaterial->terrainOverlayTexture != nullptr) {
			shadowState->SetPSTexture(13, pbrMaterial->terrainOverlayTexture->rendererTexture);
			shadowState->SetPSTextureAddressMode(13, RE::BSGraphics::TextureAddressMode::kClampSClampT);
			shadowState->SetPSTextureFilterMode(13, RE::BSGraphics::TextureFilterMode::kAnisotropic);
		}
		if (pbrMaterial->terrainNoiseTexture != nullptr) {
			shadowState->SetPSTexture(15, pbrMaterial->terrainNoiseTexture->rendererTexture);
			shadowState->SetPSTextureAddressMode(15, RE::BSGraphics::TextureAddressMode::kWrapSWrapT);
			shadowState->SetPSTextureFilterMode(15, RE::BSGraphics::TextureFilterMode::kBilinear);
		}
		{
			std::uint32_t flags = 0;
			for (std::uint32_t textureIndex = 0; textureIndex < BSLM::NumTiles; ++textureIndex) {
				if (pbrMaterial->isPbr[textureIndex]) {
					flags |= (1 << textureIndex);
					if (pbrMaterial->landscapeDisplacementTextures[textureIndex] != nullptr && pbrMaterial->landscapeDisplacementTextures[textureIndex] != stateData.defaultTextureBlack)
						flags |= (1 << (BSLM::NumTiles + textureIndex));
					if (pbrMaterial->glintParameters[textureIndex].enabled)
						flags |= (1 << (2 * BSLM::NumTiles + textureIndex));
				}
			}
			shadowState->SetPSConstant(flags, ConstantGroupLevel::PerMaterial, PSC::PBRFlags);
		}
		for (std::uint32_t textureIndex = 0; textureIndex < BSLM::NumTiles; ++textureIndex) {
			std::array<float, 3> PBRParams{ pbrMaterial->roughnessScales[textureIndex], pbrMaterial->displacementScales[textureIndex], pbrMaterial->specularLevels[textureIndex] };
			shadowState->SetPSConstant(PBRParams, ConstantGroupLevel::PerMaterial, PSC::PBRParams1 + textureIndex);
			const auto& g = pbrMaterial->glintParameters[textureIndex];
			std::array<float, 4> glintParameters{ g.screenSpaceScale, 40.f - g.logMicrofacetDensity, g.microfacetRoughness, g.densityRandomization };
			shadowState->SetPSConstant(glintParameters, ConstantGroupLevel::PerMaterial, PSC::LandscapeTexture1GlintParameters + textureIndex);
		}
		std::array<float, 4> lodTexParams{ pbrMaterial->terrainTexOffsetX, pbrMaterial->terrainTexOffsetY, 1.f, pbrMaterial->terrainTexFade };
		shadowState->SetPSConstant(lodTexParams, ConstantGroupLevel::PerMaterial, PSC::LODTexParams);
	} else {
		auto* pbrMaterial = static_cast<const BSLightingShaderMaterialPBR*>(material);
		const auto clamp = static_cast<RE::BSGraphics::TextureAddressMode>(pbrMaterial->textureClampMode);
		auto bind = [&](std::size_t a_slot, const RE::NiPointer<RE::NiSourceTexture>& a_texture) {
			shadowState->SetPSTexture(a_slot, a_texture->rendererTexture);
			shadowState->SetPSTextureAddressMode(a_slot, clamp);
			shadowState->SetPSTextureFilterMode(a_slot, RE::BSGraphics::TextureFilterMode::kAnisotropic);
		};
		if (pbrMaterial->diffuseRenderTargetSourceIndex != -1) {
			shadowState->SetPSTexture(0, renderer->GetRuntimeData().renderTargets[pbrMaterial->diffuseRenderTargetSourceIndex]);
			shadowState->SetPSTextureAddressMode(0, clamp);
			shadowState->SetPSTextureFilterMode(0, RE::BSGraphics::TextureFilterMode::kAnisotropic);
		} else {
			bind(0, pbrMaterial->diffuseTexture);
		}
		bind(1, pbrMaterial->normalTexture);
		bind(5, pbrMaterial->rmaosTexture);

		SKSE::stl::enumeration<PBRShaderFlags> shaderFlags;
		if (!pbrMaterial->pbrFlags.any(PBRFlags::TwoLayer, PBRFlags::HairMarschner)) {
			if (pbrMaterial->pbrFlags.any(PBRFlags::ThinSurface))
				shaderFlags.set(PBRShaderFlags::ThinSurface);
			if (pbrMaterial->pbrFlags.any(PBRFlags::Foliage))
				shaderFlags.set(PBRShaderFlags::Foliage);
		}
		const auto& thinSurfaceParams = pbrMaterial->GetThinSurfaceParameters();
		std::array<float, 4> lightingEffectParams{ pbrMaterial->GetSubsurfaceBalance(), thinSurfaceParams[0], thinSurfaceParams[1], thinSurfaceParams[2] };
		shadowState->SetPSConstant(lightingEffectParams, ConstantGroupLevel::PerMaterial, PSC::LightingEffectParams);
		if (pbrMaterial->pbrFlags.any(PBRFlags::TwoLayer)) {
			shaderFlags.set(PBRShaderFlags::TwoLayer);
			if (pbrMaterial->pbrFlags.any(PBRFlags::InterlayerParallax))
				shaderFlags.set(PBRShaderFlags::InterlayerParallax);
			if (pbrMaterial->pbrFlags.any(PBRFlags::CoatNormal))
				shaderFlags.set(PBRShaderFlags::CoatNormal);
			if (pbrMaterial->pbrFlags.any(PBRFlags::ColoredCoat))
				shaderFlags.set(PBRShaderFlags::ColoredCoat);
			const auto& coat = pbrMaterial->GetCoatColor();
			std::array<float, 4> PBRParams2{ coat.red, coat.green, coat.blue, pbrMaterial->GetCoatStrength() };
			shadowState->SetPSConstant(PBRParams2, ConstantGroupLevel::PerMaterial, PSC::PBRParams2);
			std::array<float, 4> PBRParams3{ pbrMaterial->GetCoatRoughness(), pbrMaterial->GetCoatSpecularLevel(), 0.f, 0.f };
			shadowState->SetPSConstant(PBRParams3, ConstantGroupLevel::PerMaterial, PSC::MultiLayerParallaxData);
		} else if (pbrMaterial->pbrFlags.any(PBRFlags::HairMarschner)) {
			shaderFlags.set(PBRShaderFlags::HairMarschner);
		} else {
			if (pbrMaterial->pbrFlags.any(PBRFlags::Subsurface)) {
				shaderFlags.set(PBRShaderFlags::Subsurface);
				// Bottled TruePBR.cpp: a deferred subsurface draw (foliage, or not thin) makes SSS run this frame
				const bool foliage = shaderFlags.any(PBRShaderFlags::Foliage);
				if (foliage || !shaderFlags.any(PBRShaderFlags::ThinSurface))
					SubsurfaceScattering_OnSubsurfaceMaterial(foliage);  // checks the deferred pass and the profile switch itself
				const auto& sss = pbrMaterial->GetSubsurfaceColor();
				std::array<float, 4> PBRParams2{ sss.red, sss.green, sss.blue, pbrMaterial->GetSubsurfaceOpacity() };
				shadowState->SetPSConstant(PBRParams2, ConstantGroupLevel::PerMaterial, PSC::PBRParams2);
			}
			if (pbrMaterial->pbrFlags.any(PBRFlags::Fuzz)) {
				shaderFlags.set(PBRShaderFlags::Fuzz);
				const auto& fuzz = pbrMaterial->GetFuzzColor();
				std::array<float, 4> PBRParams3{ fuzz.red, fuzz.green, fuzz.blue, pbrMaterial->GetFuzzWeight() };
				shadowState->SetPSConstant(PBRParams3, ConstantGroupLevel::PerMaterial, PSC::MultiLayerParallaxData);
			} else {
				if (pbrMaterial->GetGlintParameters().enabled) {
					shaderFlags.set(PBRShaderFlags::Glint);
					const auto& g = pbrMaterial->GetGlintParameters();
					std::array<float, 4> GlintParameters{ g.screenSpaceScale, 40.f - g.logMicrofacetDensity, g.microfacetRoughness, g.densityRandomization };
					shadowState->SetPSConstant(GlintParameters, ConstantGroupLevel::PerMaterial, PSC::MultiLayerParallaxData);
				}
				if ((lightingFlags & LF::ProjectedUV) != 0 && pbrMaterial->GetProjectedMaterialGlintParameters().enabled) {
					shaderFlags.set(PBRShaderFlags::ProjectedGlint);
					const auto& g = pbrMaterial->GetProjectedMaterialGlintParameters();
					std::array<float, 4> ProjectedGlintParameters{ g.screenSpaceScale, 40.f - g.logMicrofacetDensity, g.microfacetRoughness, g.densityRandomization };
					shadowState->SetPSConstant(ProjectedGlintParameters, ConstantGroupLevel::PerMaterial, PSC::SparkleParams);
				}
			}
		}
		{
			const auto& scale = pbrMaterial->GetProjectedMaterialBaseColorScale();
			std::array<float, 4> PBRProjectedUVParams1{ scale[0], scale[1], scale[2], pbrMaterial->GetFuzzRoughness() };
			shadowState->SetPSConstant(PBRProjectedUVParams1, ConstantGroupLevel::PerMaterial, PSC::MaterialObjectRGBScale);
			std::array<float, 4> PBRProjectedUVParams2{ pbrMaterial->GetProjectedMaterialRoughness(), pbrMaterial->GetProjectedMaterialSpecularLevel(), 0.f, 0.f };
			shadowState->SetPSConstant(PBRProjectedUVParams2, ConstantGroupLevel::PerMaterial, PSC::ParallaxOccData);
		}
		if (pbrMaterial->emissiveTexture != nullptr && pbrMaterial->emissiveTexture != stateData.defaultTextureBlack) {
			bind(6, pbrMaterial->emissiveTexture);
			shaderFlags.set(PBRShaderFlags::HasEmissive);
		}
		if (pbrMaterial->displacementTexture != nullptr && pbrMaterial->displacementTexture != stateData.defaultTextureBlack) {
			bind(4, pbrMaterial->displacementTexture);
			shaderFlags.set(PBRShaderFlags::HasDisplacement);
		}
		if (pbrMaterial->featuresTexture0 != nullptr && pbrMaterial->featuresTexture0 != stateData.defaultTextureWhite) {
			bind(12, pbrMaterial->featuresTexture0);
			shaderFlags.set(PBRShaderFlags::HasFeaturesTexture0);
		}
		if (pbrMaterial->featuresTexture1 != nullptr && pbrMaterial->featuresTexture1 != stateData.defaultTextureWhite) {
			bind(9, pbrMaterial->featuresTexture1);
			shaderFlags.set(PBRShaderFlags::HasFeaturesTexture1);
		}
		if (shaderFlags.any(PBRShaderFlags::Fuzz) && HasFuzzRoughnessTexture(pbrMaterial))
			shaderFlags.set(PBRShaderFlags::HasFuzzRoughnessTexture);
		shadowState->SetPSConstant(shaderFlags.underlying(), ConstantGroupLevel::PerMaterial, PSC::PBRFlags);
		std::array<float, 3> PBRParams1{ pbrMaterial->GetRoughnessScale(), pbrMaterial->GetDisplacementScale(), pbrMaterial->GetSpecularLevel() };
		shadowState->SetPSConstant(PBRParams1, ConstantGroupLevel::PerMaterial, PSC::PBRParams1);
	}

	{
		const std::uint32_t bufferIndex = smState.textureTransformCurrentBuffer;
		std::array<float, 4> texCoordOffsetScale{ material->texCoordOffset[bufferIndex].x, material->texCoordOffset[bufferIndex].y,
			material->texCoordScale[bufferIndex].x, material->texCoordScale[bufferIndex].y };
		shadowState->SetVSConstant(texCoordOffsetScale, ConstantGroupLevel::PerMaterial, 11);  // TexcoordOffset
	}

	if (lightingFlags & LF::CharacterLight) {
		static const REL::Relocation<RE::ImageSpaceTexture*> characterLightTexture{ RELOCATION_ID(513464, 391302) };
		if (characterLightTexture->renderTarget >= RE::RENDER_TARGET::kFRAMEBUFFER) {
			shadowState->SetPSTexture(11, renderer->GetRuntimeData().renderTargets[characterLightTexture->renderTarget]);
			shadowState->SetPSTextureAddressMode(11, RE::BSGraphics::TextureAddressMode::kClampSClampT);
		}
		std::array<float, 4> characterLightParams{};
		if (smState.characterLightEnabled)
			std::copy_n(smState.characterLightParams, 4, characterLightParams.data());
		shadowState->SetPSConstant(characterLightParams, ConstantGroupLevel::PerMaterial, PSC::CharacterLightParams);
	}

	RE::BSGraphics::Renderer::FlushVSConstantGroup(ConstantGroupLevel::PerMaterial);
	RE::BSGraphics::Renderer::FlushPSConstantGroup(ConstantGroupLevel::PerMaterial);
	RE::BSGraphics::Renderer::ApplyVSConstantGroup(ConstantGroupLevel::PerMaterial);
	RE::BSGraphics::Renderer::ApplyPSConstantGroup(ConstantGroupLevel::PerMaterial);
	return true;
}

static Feature::Registrar<TruePBR> reg;
