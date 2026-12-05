// True PBR grass (0.9.1): port of Community Shaders / Bottled Shaders TruePBR grass (src/TruePBR.cpp SetupGrassMaterial,
// SetGrassPBRTextures, GetGrassPBRConstants, BSGrassShaderProperty ctor / GetRenderPasses, BSGrassShader SetupTechnique /
// SetupMaterial). Grass forms whose model is PBR (CS kMenuScreen in the NIF, kVertexLighting once loaded) get a PBR grass
// material; their passes use the CS TruePbr grass technique (9), compiled from the replica RunGrass.hlsl with TRUE_PBR +
// GRASS_LIGHTING (ShaderDefines.cpp). The engine has no technique 9: SetupTechnique runs the vanilla FlatLit technique
// (fog, shadow mask, alpha test) with Requested() set, and Hooks.cpp's BeginTechnique looks the replica up as technique 9.
// PS b1 (PerMaterial, GrassPBRConstants) is a LiteShaders buffer bound per draw (OnDraw); Grass Optimizations binds its
// bucket window there instead. Hooks are installed from TruePBR::InstallHooks and behave like vanilla while PBR is off.
#pragma once

#include "Features/GrassOptimizations/GrassMeshLibrary.h"  // GrassPBRConstants (Bottled layout, 80 bytes)

class BSLightingShaderMaterialPBR;

namespace TruePBRGrass
{
	void Install();  // throws when a site does not verify (TruePBR logs it and keeps landscape / mesh PBR)

	// render thread: the vanilla technique now being set up is the stand-in for the PBR grass technique
	bool Requested();
	// textures t2-t6 of a PBR grass material (Bottled SetGrassPBRTextures)
	void SetTextures(const BSLightingShaderMaterialPBR* a_material);
	// PerMaterial constants of a PBR grass material (Bottled GetGrassPBRConstants)
	GrassPBRConstants Constants(const BSLightingShaderMaterialPBR* a_material);
	// BSGrassShader::SetupMaterial (and Grass Optimizations' native path): PBR textures + constants for a PBR technique
	void SetupMaterial(const RE::BSLightingShaderMaterialBase* a_material);
	// b4 grass flags of the next draw (Bottled State::SetGrassFlags + GrassCanopyHeight)
	void SetDrawFlags(bool a_sphereNormal, bool a_pbr, bool a_solid);
	// grass-system object resting on the ground (pebbles, stones, flat leaf piles: model bound centre below 0.12 x radius;
	// grass 0.21-0.71, DebugQuery "grass"): RunGrass lights it as a solid surface, not a thin blade
	bool IsSolidGrass(float a_centerZ, float a_radius);
	// Grass Optimizations pass setup: a bucket's material window is (true) / is not (false) bound at PS b1
	void BucketBoundMaterial(bool a_bound);
	// the property was converted to PBR grass (CS kMenuScreen marker on a BSLightingShaderMaterialPBR)
	bool IsPBRGrass(const RE::BSShaderProperty* a_property);
	// SetDirtyStates: PS b1 for a native PBR grass draw
	void OnDraw();
	// grass properties converted to PBR so far (menu / overlay)
	std::uint32_t ConvertedCount();
}

static_assert(sizeof(GrassPBRConstants) == 80, "RunGrass.hlsl PerMaterial (b1) layout");
