// Entry points of the terrain ports (Terrain Helper, Landscape Seams, Terrain Blending; Bottled Shaders, GPL-3.0) for hooks
// owned elsewhere: one hook per engine site, so the owners call in here.
//   TruePBR.cpp   TESObjectLAND::SetupMaterial detour, BSLightingShader::SetupMaterial / GetRenderPasses vfuncs
//   Hooks.cpp     BSGraphics::SetDirtyStates (per draw), BSLightingShader::SetupGeometry, Main::RenderWorld end
//   ScreenSpaceGI.cpp  RenderWorld -> BlendedDecals call site
#pragma once

namespace TerrainHelper
{
	void OnLandSetup(RE::TESObjectLAND* a_land);  // after the vanilla material exists, before True PBR replaces it
	void OnSetupMaterial(const RE::BSLightingShaderMaterialBase* a_material);  // vanilla Lighting material bound
	void OnDraw();  // binds PS t92-t97 when they changed
	bool Active();  // feature on and TerrainHelper.esp loaded (Landscape Seams reads extra layers' height maps then)
}

namespace LandscapeSeams
{
	void OnLandSetup(RE::TESObjectLAND* a_land);  // after True PBR (reads quad textures, not the material)
	bool Blended(RE::BSGeometry* a_geometry);     // the quad has seam data: its MTLand passes get the seams bit
	void Bind(const RE::BSRenderPass* a_pass);    // SetupGeometry of a pass with the seams bit: PS t104-t121
	inline constexpr std::uint32_t kFlag = 1u << 5;  // CS LightingShaderFlags::LandscapeSeams
}

namespace TerrainBlending
{
	void OnDraw();         // depth pre-pass terrain draws: second depth target / offset vertex shader
	void BeforeDecals();   // RenderWorld -> BlendedDecals: deferred terrain + no-blend passes
	void WorldEnd();       // Main::RenderWorld returned: flush anything still deferred
	// live main depth for passes that must not see the blended copy (HiZ pyramids); null = use the engine table
	ID3D11ShaderResourceView* MainDepthBackup();
	ID3D11ShaderResourceView* SceneDepth16();  // PS t17 while blending: the R16 blended depth (unorm, as Lighting declares it)
}
