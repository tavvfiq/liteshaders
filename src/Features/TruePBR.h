// True PBR: port of Community Shaders TruePBR (bottled-shaders src/TruePBR.cpp/.h, src/TruePBR/*).
// Meshes flagged PBR in their NIF (CS's kMenuScreen convention) and texture sets / material objects listed in
// Data\PBRTextureSets\*.json and Data\PBRMaterialObjects\*.json get physically based materials; their
// Lighting passes carry the CS TruePbr descriptor bit, which compiles the replica Lighting PS with TRUE_PBR
// (+ GLINT). The engine has no shader object for those permutations: Hooks.cpp binds a LiteShaders-owned one
// (ShaderCache::GetPSObject) and this feature uploads the PBR material constants into it (CS SetupMaterial).
// Landscape: TESObjectLAND quads that use a PBR texture set get a PBR landscape material (6 tiles, extended
// textures at PS t80-t91). PBR grass (0.9.1): Features/TruePBRGrass.cpp. Not ported: local-map PBR (Utility), the
// texture-set / material-object editors, Interior Sun, Subsurface Scattering hand-off (DECISIONS 31).
#pragma once

#include "Feature.h"

struct GlintParameters
{
	bool  enabled = false;
	float screenSpaceScale = 1.5f;
	float logMicrofacetDensity = 40.f;
	float microfacetRoughness = .015f;
	float densityRandomization = 2.f;
};

class TruePBR final : public Feature
{
public:
	static TruePBR& Get();

	std::string_view Id() const override { return "TruePBR"; }
	std::string_view DisplayName() const override { return "True PBR"; }

	void LoadSettings(const nlohmann::json& a_j) override;
	void SaveSettings(nlohmann::json& a_j) const override;
	void Sanitize() override;
	void DrawSettings() override;
	void InstallHooks() override;
	void FrameBoundary() override;

	// SetDirtyStates (every draw): extended PBR textures + glint noise for a PBR draw
	static void OnDraw(bool a_pbrDraw);
	// kDataLoaded: DefaultPBRLand texture set (CS DataLoaded)
	static void DataLoaded();

	// ---- b6 TruePBRSettings (Common/SharedData.hlsli; CS TruePBR::Settings) ----
	struct alignas(16) Settings
	{
		float         VertexAOStrength = 1.0f;
		std::uint32_t EnableMicroShadows = 1;
		float         MicroShadowStrength = 1.0f;
		std::uint32_t EnableMultiScatter = 1;
		std::uint32_t EnableHorizonOcclusion = 1;
		std::uint32_t pad[3]{};
	} settings;
	static_assert(sizeof(Settings) == 32);

	// ---- per texture set / material object JSON (CS PBRTextureSetData / PBRMaterialObjectData) ----
	struct PBRTextureSetData
	{
		float           roughnessScale = 1.f;
		float           displacementScale = 1.f;
		float           specularLevel = 0.04f;
		RE::NiColor     subsurfaceColor;
		float           subsurfaceOpacity = 0.f;
		float           subsurfaceBalance = 0.75f;
		bool            thinSurface = false;
		bool            foliage = false;
		float           thinSurfaceSpecularWeight = 0.5f;
		float           thinSurfaceBackSpecularWeight = 0.5f;
		float           thinSurfaceBackRoughnessScale = 1.f;
		RE::NiColor     coatColor = { 1.f, 1.f, 1.f };
		float           coatStrength = 1.f;
		float           coatRoughness = 1.f;
		float           coatSpecularLevel = 0.04f;
		float           innerLayerDisplacementOffset = 0.f;
		RE::NiColor     fuzzColor;
		float           fuzzWeight = 0.f;
		float           fuzzRoughness = -1.f;
		bool            fuzzRoughnessTexture = false;
		GlintParameters glintParameters;
	};

	struct PBRMaterialObjectData
	{
		std::array<float, 3> baseColorScale = { 1.f, 1.f, 1.f };
		float                roughness = 1.f;
		float                specularLevel = 1.f;
		GlintParameters      glintParameters;
	};

	PBRTextureSetData*     GetPBRTextureSetData(const RE::TESForm* a_textureSet);
	bool                   IsPBRTextureSet(const RE::TESForm* a_textureSet) { return GetPBRTextureSetData(a_textureSet) != nullptr; }
	PBRMaterialObjectData* GetPBRMaterialObjectData(const RE::TESForm* a_materialObject);

	bool IsPBRLand(const RE::TESObjectLAND* a_land);
	// CS Util::GetSeasonalSwap / the engine default land texture, for the terrain ports (Features/Terrain.h)
	static RE::BGSTextureSet*  SeasonalSwap(RE::BGSTextureSet* a_textureSet);
	static RE::TESLandTexture* DefaultLandTexture();
	bool TESObjectLAND_SetupMaterial(RE::TESObjectLAND* a_land);
	bool BSLightingShader_SetupMaterial(RE::BSLightingShader* a_shader, const RE::BSLightingShaderMaterialBase* a_material);

	// PBR rendering possible right now: feature on, hooks in, Lighting replaced (else PBR meshes draw vanilla)
	bool Renderable() const;

	std::unordered_map<std::string, PBRTextureSetData>     pbrTextureSets;
	std::unordered_map<std::string, PBRMaterialObjectData> pbrMaterialObjects;
	std::unordered_map<RE::FormID, std::string>            editorIDs;  // CS TESForm_SetFormEditorID store
	std::shared_mutex                                       editorIDLock;
	RE::BGSTextureSet*                                      currentTextureSet = nullptr;  // CS BGSTextureSet_ToShaderTextureSet
	RE::BGSTextureSet*                                      defaultPbrLandTextureSet = nullptr;
	bool                                                    defaultLandTextureSetReplaced = false;
	bool                                                    hooksInstalled = false;
	bool                                                    grassHooks = false;  // PBR grass hooks in (TruePBRGrass)

private:
	void LoadRecordConfigs();
	void SetupDefaultPBRLandTextureSet();
	void SetupGlintsTexture();

	ComPtr<ID3D11Texture2D>          glintsTexture;
	ComPtr<ID3D11ShaderResourceView> glintsSrv;
	bool                             glintsAttempted = false;
};
