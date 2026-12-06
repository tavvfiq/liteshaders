# Offline HLSL compile check for package/Shaders with fxc.exe (Windows SDK), using the same profiles
# and flags LiteShaders uses at runtime (vs_5_0/ps_5_0, O3, include root = package/Shaders).
# Define sets approximate the engine's vanilla permutations (the runtime asks the game's own
# define function, which cannot run offline), so a pass here is a smoke test, not full coverage.
#
# usage: python -I tools/compile_test.py [--fxc PATH] [--only Lighting] [--jobs N]
import argparse
import concurrent.futures
import glob
import os
import pathlib
import re
import subprocess
import sys

ROOT = pathlib.Path(__file__).resolve().parent.parent
SHADERS = ROOT / "package" / "Shaders"

# feature defines as src/Features/Skylighting.cpp and IBL.cpp emit them (every class except Utility)
SKY = ["SKYLIGHTING", "LS_SKYLIGHTING_NO_SHADOW_VIS"]
IBLF = ["IBL", "LS_IBL_FORWARD"]
# src/Features/ScreenSpaceGI.cpp (Lighting + RunGrass only; tools/patches/30-ssgi-forward.patch)
SSGI = ["LS_SSGI"]
ER = ["LS_ER_SKIN", "LS_ER_FOLIAGE", "LS_ER_SPEC", "LS_ER_GRASS_WIND", "LS_ER_GRASS_LIGHT"]  # ERMaterials.cpp ShaderDefines
RIG = ["LS_ER_RIG"]  # ERLightRig.cpp ShaderDefines (patch 60)
ERAO = ["LS_ER_AO=3"]  # ERAOShadows.cpp ShaderDefines (patch 61; value = AO | contact shadows)
# terrain ports (0.8.7): ExtendedMaterials.cpp, LODBlending.cpp, TerrainBlending.cpp (every class; Lighting has the code)
TERR = ["EXTENDED_MATERIALS", "LOD_BLENDING", "TERRAIN_BLENDING"]
# Wetness Effects (WetnessEffects.cpp, Bottled base: every class) and the ER Detail Maps variant (ShaderDefines.cpp
# kLightingDetailMaps -> DETAIL_MAPS + LS_ER_DETAIL, patch 79)
WEATHER = ["WETNESS_EFFECTS"]
WALLRAIN = ["WETNESS_EFFECTS", "WETNESS_RAIN_FLOW"]
DETAIL = ["DETAIL_MAPS", "LS_ER_DETAIL"]
SNOWC = ["SNOW_COVER"]  # SnowCover.cpp (Bottled base: every class; Lighting / RunGrass / DistantTree read it)
TERRSH = ["TERRAIN_SHADOWS"]  # TerrainShadows.cpp (Bottled base: every class; t60, ShadowSampling GetWorldShadow)
WATERFX = ["WATER_EFFECTS"]  # WaterEffects.cpp (Bottled base: every class; Lighting / RunGrass caustics, Water parallax)
ALLF = SKY + IBLF + SSGI + ER + RIG + ERAO + TERR + WEATHER + DETAIL + SNOWC + WATERFX + TERRSH  # every LiteShaders feature define at once
PBRG = ["TRUE_PBR", "GRASS_LIGHTING"]  # True PBR grass technique 9 (ShaderDefines.cpp GrassDefines)

# (file, [define sets]); every set compiles as both VSHADER and PSHADER
CASES = {
    "Lighting.hlsl": [
        [],
        ["VC"],
        ["SKINNED"],
        ["VC", "SPECULAR", "SOFT_LIGHTING", "RIM_LIGHTING", "BACK_LIGHTING"],
        ["MODELSPACENORMALS", "SKINNED", "SPECULAR"],
        ["ENVMAP"],
        ["PARALLAX"],
        ["FACEGEN", "SKINNED", "MODELSPACENORMALS"],
        ["HAIR", "SKINNED"],
        ["LANDSCAPE", "VC"],
        ["LODLANDSCAPE"],
        ["LODOBJECTS", "VC"],
        ["TREE_ANIM", "VC"],
        ["EYE", "SKINNED"],
        ["DO_ALPHA_TEST", "VC"],
        ["PROJECTED_UV", "VC"],
        ["MULTI_LAYER_PARALLAX"],
        ["SPARKLE", "PROJECTED_UV"],
        # ERMaterials (src/Features/ERMaterials.cpp) defines
        ["FACEGEN", "SKINNED", "MODELSPACENORMALS", "SPECULAR", "SOFT_LIGHTING", "LS_ER_SKIN"],
        ["FACEGEN_RGB_TINT", "SKINNED", "MODELSPACENORMALS", "SPECULAR", "LS_ER_SKIN"],
        ["TREE_ANIM", "VC", "LS_ER_FOLIAGE"],
        ["VC", "SPECULAR", "LS_ER_SPEC"],
        ["LANDSCAPE", "VC", "SPECULAR", "LS_ER_SPEC"],
        ["FACEGEN", "SKINNED", "MODELSPACENORMALS", "SPECULAR", "LS_ER_SKIN", "LS_ER_FOLIAGE", "LS_ER_SPEC", "LS_ER_GRASS_WIND"],
        # Skylighting / IBL (forward ports)
        SKY,
        IBLF,
        SKY + IBLF,
        ["VC", "SPECULAR", "SOFT_LIGHTING", "RIM_LIGHTING", "BACK_LIGHTING"] + SKY + IBLF,
        ["LANDSCAPE", "VC"] + SKY + IBLF,
        ["TREE_ANIM", "VC", "LS_ER_FOLIAGE"] + SKY + IBLF,
        ["FACEGEN", "SKINNED", "MODELSPACENORMALS", "SPECULAR", "LS_ER_SKIN"] + SKY + IBLF,
        ["HAIR", "SKINNED"] + SKY + IBLF,
        ["ENVMAP"] + SKY + IBLF,
        ["LODLANDSCAPE"] + SKY + IBLF,
        ["LODOBJECTS", "VC"] + SKY + IBLF,
        ["EYE", "SKINNED"] + SKY + IBLF,
        ["MULTI_LAYER_PARALLAX"] + SKY + IBLF,
        # forward SSGI apply (+ ERMaterials sharing the b13 declaration)
        SSGI,
        ["VC", "SPECULAR", "SOFT_LIGHTING", "RIM_LIGHTING", "BACK_LIGHTING"] + SSGI + SKY + IBLF,
        ["HAIR", "SKINNED"] + SSGI,
        # True PBR (Features/TruePBR.cpp): the permutations CS generates (None/TreeAnim/LODObjects/MTLand(LODBlend)
        # x VC/Skinned/AlphaTest/ProjectedUV, AnisoLighting = GLINT), alone and with every feature define
        ["VC", "TRUE_PBR"],
        ["VC", "SKINNED", "DO_ALPHA_TEST", "TRUE_PBR"],
        ["VC", "TRUE_PBR", "GLINT"],
        ["VC", "PROJECTED_UV", "TRUE_PBR"],
        ["VC", "PROJECTED_UV", "TRUE_PBR", "GLINT"],
        ["TREE_ANIM", "VC", "TRUE_PBR"],
        ["LODOBJECTS", "VC", "TRUE_PBR"],
        ["LANDSCAPE", "VC", "TRUE_PBR"],
        ["LANDSCAPE", "VC", "TRUE_PBR", "GLINT"],
        ["LANDSCAPE", "VC", "LOD_LAND_BLEND", "TRUE_PBR"],
        ["VC", "TRUE_PBR"] + ALLF,
        ["VC", "SKINNED", "DO_ALPHA_TEST", "TRUE_PBR", "GLINT"] + ALLF,
        ["VC", "PROJECTED_UV", "TRUE_PBR"] + ALLF,
        ["TREE_ANIM", "VC", "TRUE_PBR"] + ALLF,
        ["LANDSCAPE", "VC", "TRUE_PBR", "GLINT"] + ALLF,
        ["LANDSCAPE", "VC", "LOD_LAND_BLEND", "TRUE_PBR"] + ALLF,
        # forward contact shadows (patch 40), alone and with every other feature define
        ["VC", "SPECULAR", "SOFT_LIGHTING", "RIM_LIGHTING", "BACK_LIGHTING"] + SSGI + SKY + IBLF,
        ["HAIR", "SKINNED"],
        ["FACEGEN", "SKINNED", "MODELSPACENORMALS", "SPECULAR", "LS_ER_SKIN"] + SSGI + SKY + IBLF,
        ["LANDSCAPE", "VC"],
        ["TREE_ANIM", "VC", "LS_ER_FOLIAGE"],
        ["LODLANDSCAPE"],
        ["ENVMAP"],
        ["FACEGEN", "SKINNED", "MODELSPACENORMALS", "SPECULAR", "LS_ER_SKIN", "LS_ER_FOLIAGE", "LS_ER_SPEC"] + SSGI + SKY + IBLF,
        ["LANDSCAPE", "VC", "SPECULAR", "LS_ER_SPEC"] + SSGI,
        ["TREE_ANIM", "VC", "LS_ER_FOLIAGE"] + SSGI + SKY + IBLF,
        ["LODLANDSCAPE"] + SSGI,
        ["EYE", "SKINNED"] + SSGI,
        ["MULTI_LAYER_PARALLAX"] + SSGI,
        # ER light rig (patch 60): every material family, alone and with every feature define
        RIG,
        ["VC", "SPECULAR", "LS_ER_SPEC"] + RIG,
        ["FACEGEN", "SKINNED", "MODELSPACENORMALS", "SPECULAR"] + ALLF,
        ["TREE_ANIM", "VC"] + ALLF,
        ["HAIR", "SKINNED"] + ALLF,
        ["EYE", "SKINNED"] + ALLF,
        ["LANDSCAPE", "VC"] + ALLF,
        ["LODLANDSCAPE"] + ALLF,
        ["LODOBJECTS", "VC"] + ALLF,
        ["ENVMAP", "SPECULAR"] + ALLF,
        ["MULTI_LAYER_PARALLAX"] + ALLF,
        ["SPARKLE", "PROJECTED_UV"] + ALLF,
        # ER AO + contact shadows (patch 61) alone and with the rig, as the runtime emits them (CS SSGI off)
        ERAO,
        ["VC", "SPECULAR"] + ["LS_ER_AO=1"],
        ["VC", "SPECULAR", "SOFT_LIGHTING", "RIM_LIGHTING", "BACK_LIGHTING"] + ERAO + RIG + ER + SKY + IBLF,
        ["FACEGEN", "SKINNED", "MODELSPACENORMALS", "SPECULAR"] + ERAO + RIG + ER + SKY + IBLF,
        ["VC", "SKINNED", "DO_ALPHA_TEST", "TRUE_PBR", "GLINT"] + ERAO + RIG + SKY + IBLF,
        ["LANDSCAPE", "VC", "TRUE_PBR"] + ERAO + RIG,
        ["LODLANDSCAPE"] + ERAO,
        # ER fog on blended Lighting geometry (patch 65) with the rig moved after the ambient
        ["VC", "SPECULAR", "LS_ER_FOG"] + RIG + ERAO + SKY + IBLF,
        ["VC", "SKINNED", "TRUE_PBR", "LS_ER_FOG"] + RIG + ERAO + SKY + IBLF,
        ["HAIR", "SKINNED", "LS_ER_FOG"] + RIG + ERAO,
        # terrain ports (0.8.7): Extended Materials (parallax / complex material / terrain parallax incl. Terrain Helper),
        # LOD Blending, Terrain Blending, Landscape Seams (CS LightingShaderFlags::LandscapeSeams -> LANDSCAPE_SEAMS,
        # MTLand / MTLandLODBlend only, ShaderDefines.cpp)
        ["PARALLAX"] + TERR,
        ["ENVMAP"] + TERR,
        ["ENVMAP", "SPECULAR", "SKINNED"] + TERR,
        ["MULTI_LAYER_PARALLAX"] + TERR,
        ["EYE", "SKINNED"] + TERR,
        ["LANDSCAPE", "VC"] + TERR,
        ["LANDSCAPE", "VC", "LOD_LAND_BLEND"] + TERR,
        ["LANDSCAPE", "VC", "LANDSCAPE_SEAMS"] + TERR,
        ["LANDSCAPE", "VC", "LOD_LAND_BLEND", "LANDSCAPE_SEAMS"] + TERR,
        ["LANDSCAPE", "VC", "TRUE_PBR", "LANDSCAPE_SEAMS"] + TERR,
        ["LANDSCAPE", "VC", "TRUE_PBR", "GLINT", "LANDSCAPE_SEAMS"] + TERR,
        ["LANDSCAPE", "VC", "LOD_LAND_BLEND", "TRUE_PBR", "LANDSCAPE_SEAMS"] + ALLF,
        ["LANDSCAPE", "VC", "LANDSCAPE_SEAMS"] + ALLF,
        ["LODLANDSCAPE"] + TERR,
        ["LODOBJECTS", "VC"] + TERR,
        ["LODOBJECTSHD", "VC"] + TERR,
        ["DO_ALPHA_TEST", "VC"] + TERR,
        ["TREE_ANIM", "VC", "DO_ALPHA_TEST"] + TERR,
        ["VC", "TRUE_PBR"] + TERR,
        ["FACEGEN", "SKINNED", "MODELSPACENORMALS"] + TERR,
        ["SPARKLE", "PROJECTED_UV"] + TERR,
        # ER weather + detail maps (patch 79) and ER BRDF on glint / thin-surface lobes (patch 80), alone and together
        WEATHER,
        DETAIL,
        ["VC", "SPECULAR"] + WEATHER + DETAIL,
        ["VC", "SPECULAR"] + WEATHER + DETAIL + SKY + RIG,
        ["LANDSCAPE", "VC"] + WEATHER + SKY,
        ["LANDSCAPE", "VC", "TRUE_PBR", "GLINT"] + WEATHER + SKY + RIG,
        ["LODLANDSCAPE"] + WEATHER,
        ["LODOBJECTS", "VC"] + WEATHER + DETAIL,
        ["TREE_ANIM", "VC"] + WEATHER + DETAIL + SKY,
        ["TREE_ANIM", "VC", "TRUE_PBR"] + WEATHER + DETAIL + SKY + RIG,
        ["VC", "TRUE_PBR", "GLINT"] + WEATHER + DETAIL + RIG,
        ["VC", "SKINNED", "TRUE_PBR"] + WEATHER + DETAIL + RIG + SKY,
        ["FACEGEN", "SKINNED", "MODELSPACENORMALS", "SPECULAR", "LS_ER_SKIN"] + WEATHER + DETAIL,
        ["HAIR", "SKINNED"] + WEATHER + DETAIL,
        ["EYE", "SKINNED"] + WEATHER + DETAIL,
        ["ENVMAP", "SPECULAR"] + WEATHER + DETAIL,
        ["PARALLAX"] + WEATHER + DETAIL + TERR,
        ["MULTI_LAYER_PARALLAX"] + WEATHER + DETAIL,
        ["SPARKLE", "PROJECTED_UV"] + WEATHER + DETAIL,
        ["DO_ALPHA_TEST", "VC"] + WEATHER + DETAIL,
        ["VC", "SPECULAR"] + WALLRAIN + SKY,
        ["LANDSCAPE", "VC", "TRUE_PBR"] + WALLRAIN + SKY + RIG,
        ["VC", "SKINNED", "TRUE_PBR"] + WALLRAIN + SKY + RIG + ["LS_ER_THIN_GLINT"],
        ["TREE_ANIM", "VC", "TRUE_PBR"] + SKY + RIG + ["LS_ER_THIN_GLINT"],
        ["VC", "TRUE_PBR", "GLINT"] + SKY + RIG + ["LS_ER_THIN_GLINT"],
        # Snow Cover (SnowCover.cpp): every snow path in Lighting.hlsl
        ["VC"] + SNOWC + SKY,
        ["LANDSCAPE", "VC"] + SNOWC + SKY + TERR,
        ["LANDSCAPE", "VC", "TRUE_PBR"] + SNOWC + SKY + TERR + RIG,
        ["LODLANDNOISE", "MODELSPACENORMALS"] + SNOWC,  # LOD terrain: the LODLANDNOISE path lives under MODELSPACENORMALS
        ["LODLANDSCAPE", "MODELSPACENORMALS"] + SNOWC + TERR,
        ["LODLANDSCAPE"] + SNOWC + TERR,
        ["LODOBJECTS", "VC", "DO_ALPHA_TEST"] + SNOWC + TERR,
        ["DO_ALPHA_TEST", "VC"] + SNOWC + SKY + TERR,
        ["TREE_ANIM", "VC"] + SNOWC + SKY + ["LS_ER_FOLIAGE"],
        ["TREE_ANIM", "VC", "TRUE_PBR"] + SNOWC + SKY + RIG,
        ["VC", "TRUE_PBR"] + SNOWC + SKY + RIG + ["LS_ER_THIN_GLINT"],
        ["PARALLAX", "VC"] + SNOWC + SKY + TERR,
        ["ENVMAP", "VC"] + SNOWC + SKY + WEATHER,
        ["SKINNED", "VC"] + SNOWC,
    ],
    # the sets below mirror src/ShaderDefines.cpp Build() for common vanilla descriptors (after ModifyLookup)
    "RunGrass.hlsl": [  # technique 0 / RenderDepth(7,8), AlphaTest 0x10000
        [],
        WEATHER + SKY,
        ["DO_ALPHA_TEST"] + WALLRAIN + SKY + IBLF,
        SNOWC + SKY,
        ["DO_ALPHA_TEST"] + SNOWC + SKY + WEATHER,
        ["DO_ALPHA_TEST"],
        ["RENDER_DEPTH"],
        ["RENDER_DEPTH", "DO_ALPHA_TEST"],
        ["LS_ER_GRASS_WIND"],
        ["DO_ALPHA_TEST", "LS_ER_GRASS_WIND"],
        ["RENDER_DEPTH", "LS_ER_GRASS_WIND"],
        SKY + IBLF,
        ["DO_ALPHA_TEST", "LS_ER_GRASS_WIND"] + SKY + IBLF,
        ["RENDER_DEPTH"] + SKY + IBLF,
        SSGI,
        ["DO_ALPHA_TEST", "LS_ER_GRASS_WIND"] + SSGI + SKY + IBLF,
        ["DO_ALPHA_TEST", "LS_ER_GRASS_WIND"] + SSGI + SKY + IBLF,
        ["RENDER_DEPTH"] + SSGI,
        ["DO_ALPHA_TEST"] + ALLF,
        ERAO,
        ["DO_ALPHA_TEST", "LS_ER_GRASS_WIND"] + ERAO + RIG + SKY + IBLF,
        ["RENDER_DEPTH"] + ERAO,
        # ER grass lighting (ERMaterials.cpp LS_ER_GRASS_LIGHT, tools/patches/68-er-grass-light.patch)
        ["LS_ER_GRASS_LIGHT"],
        ["RENDER_DEPTH", "LS_ER_GRASS_LIGHT"],
        ["DO_ALPHA_TEST", "LS_ER_GRASS_WIND", "LS_ER_GRASS_LIGHT"] + SSGI + SKY + IBLF,
        ["DO_ALPHA_TEST", "LS_ER_GRASS_WIND", "LS_ER_GRASS_LIGHT"] + ERAO + RIG + SKY + IBLF,
        # True PBR grass (TruePBRGrass.cpp, CS technique 9 = TRUE_PBR + GRASS_LIGHTING, ShaderDefines.cpp GrassDefines)
        PBRG,
        PBRG + ["DO_ALPHA_TEST"],
        PBRG + ["DO_ALPHA_TEST"] + SNOWC + SKY,  # RunGrass ApplySnowFoliagePBR
        PBRG + ["DO_ALPHA_TEST", "LS_ER_GRASS_WIND", "LS_ER_GRASS_LIGHT"],
        PBRG + ["DO_ALPHA_TEST", "LS_ER_GRASS_WIND", "LS_ER_GRASS_LIGHT"] + ALLF,
    ],
    "Sky.hlsl": [  # techniques 0..8
        ["OCCLUSION"],
        ["TEX", "DITHER"] + WEATHER,
        ["TEX", "DITHER"],
        ["TEX", "MOONMASK"],
        ["HORIZFADE"],
        ["TEX", "CLOUDS"],
        ["TEX", "CLOUDS", "TEXLERP"],
        ["TEX", "CLOUDS", "TEXFADE"],
        ["TEX"],
        ["DITHER"],
        ["TEX", "CLOUDS"] + SKY + IBLF,
        ["TEX", "CLOUDS", "HORIZON_FIX"],
        ["HORIZFADE", "HORIZON_FIX"] + ALLF,
    ],
    "Water.hlsl": [  # Reflections/Cubemap/Interior are stripped from the lookup (read from b4)
        ["WATER", "FOG", "SPECULAR", "NUM_SPECULAR_LIGHTS=0", "REFRACTIONS", "DEPTH", "FLOWMAP", "BLEND_NORMALS"] + WEATHER + SKY,
        ["WATER", "FOG", "VC", "SPECULAR", "NUM_SPECULAR_LIGHTS=2", "DEPTH", "WADING"] + WEATHER,
        ["WATER", "FOG", "SPECULAR", "NUM_SPECULAR_LIGHTS=0", "REFRACTIONS", "DEPTH", "FLOWMAP", "BLEND_NORMALS"],
        ["WATER", "FOG", "SPECULAR", "NUM_SPECULAR_LIGHTS=0", "VC", "REFRACTIONS", "DEPTH", "WADING", "VERTEX_ALPHA_DEPTH"],
        ["WATER", "FOG", "VC", "SPECULAR", "NUM_SPECULAR_LIGHTS=2", "DEPTH", "WADING"],
        ["WATER", "FOG", "UNDERWATER", "REFRACTIONS", "DEPTH"],
        ["WATER", "FOG", "UNDERWATER", "REFRACTIONS", "DEPTH", "FLOWMAP"],
        ["WATER", "FOG", "LOD"],
        ["WATER", "FOG", "STENCIL"],
        ["WATER", "FOG", "SIMPLE", "VERTEX_ALPHA_DEPTH", "NORMAL_TEXCOORD"],
        ["WATER", "FOG", "SPECULAR", "NUM_SPECULAR_LIGHTS=0", "REFRACTIONS", "DEPTH", "FLOWMAP", "BLEND_NORMALS"] + SKY + IBLF,
        ["WATER", "FOG", "UNDERWATER", "REFRACTIONS", "DEPTH"] + SKY + IBLF,
        ["WATER", "FOG", "LOD"] + SKY + IBLF,
        # Horizon Fix (HorizonFix.cpp, only while HorizonFix.dll is loaded)
        ["WATER", "FOG", "SPECULAR", "NUM_SPECULAR_LIGHTS=0", "REFRACTIONS", "DEPTH", "FLOWMAP", "BLEND_NORMALS", "HORIZON_FIX"],
        ["WATER", "FOG", "SPECULAR", "NUM_SPECULAR_LIGHTS=0", "VC", "REFRACTIONS", "DEPTH", "WADING", "VERTEX_ALPHA_DEPTH", "HORIZON_FIX"],
        ["WATER", "FOG", "VC", "SPECULAR", "NUM_SPECULAR_LIGHTS=2", "DEPTH", "WADING", "HORIZON_FIX"],
        ["WATER", "FOG", "UNDERWATER", "REFRACTIONS", "DEPTH", "HORIZON_FIX"],
        ["WATER", "FOG", "LOD", "HORIZON_FIX"],
        ["WATER", "FOG", "STENCIL", "HORIZON_FIX"],
        ["WATER", "FOG", "SIMPLE", "VERTEX_ALPHA_DEPTH", "NORMAL_TEXCOORD", "HORIZON_FIX"],
        ["WATER", "FOG", "SPECULAR", "NUM_SPECULAR_LIGHTS=0", "REFRACTIONS", "DEPTH", "FLOWMAP", "BLEND_NORMALS", "HORIZON_FIX"] + ALLF,
        # ER Volumetric Fog on the water surface (patch 71): VC and refraction paths, LOD / simple
        ["WATER", "FOG", "SPECULAR", "NUM_SPECULAR_LIGHTS=0", "REFRACTIONS", "DEPTH", "FLOWMAP", "BLEND_NORMALS", "LS_ER_FOG"],
        ["WATER", "FOG", "SPECULAR", "NUM_SPECULAR_LIGHTS=0", "VC", "REFRACTIONS", "DEPTH", "WADING", "VERTEX_ALPHA_DEPTH", "LS_ER_FOG"],
        ["WATER", "FOG", "VC", "SPECULAR", "NUM_SPECULAR_LIGHTS=2", "DEPTH", "WADING", "LS_ER_FOG"],
        ["WATER", "FOG", "UNDERWATER", "REFRACTIONS", "DEPTH", "LS_ER_FOG"],
        ["WATER", "FOG", "LOD", "LS_ER_FOG"],
        ["WATER", "FOG", "SIMPLE", "VERTEX_ALPHA_DEPTH", "NORMAL_TEXCOORD", "LS_ER_FOG"],
        ["WATER", "FOG", "SPECULAR", "NUM_SPECULAR_LIGHTS=0", "REFRACTIONS", "DEPTH", "FLOWMAP", "BLEND_NORMALS", "HORIZON_FIX", "LS_ER_FOG"] + ALLF,
    ],
    "BloodSplatter.hlsl": [["SPLATTER"], ["FLARE"], ["SPLATTER"] + SKY + IBLF],
    "Effect.hlsl": [  # GrayscaleToColor/Alpha and IgnoreTexAlpha are stripped from the lookup (read from b4)
        ["TEXCOORD", "TEXTURE"] + WEATHER,
        ["TEXCOORD", "TEXTURE"],
        ["VC", "TEXCOORD", "TEXTURE", "ADDBLEND"],
        ["SKINNED", "NORMALS", "TEXCOORD", "TEXTURE", "FALLOFF", "MEMBRANE"],
        ["NORMALS", "BINORMAL_TANGENT", "TEXCOORD", "TEXTURE", "LIGHTING"],
        ["VC", "TEXCOORD", "TEXTURE", "PARTICLES", "SOFT"],
        ["VC", "TEXCOORD", "NORMALS", "TEXTURE", "FALLOFF", "SOFT"],
        ["VC", "TEXCOORD", "TEXTURE", "STRIP_PARTICLES"],
        ["TEXCOORD", "TEXTURE", "PROJECTED_UV", "MULTBLEND"],
        ["TEXCOORD", "TEXTURE", "BLOOD", "MULTBLEND_DECAL"],
        ["TEXCOORD", "TEXTURE", "SKY_OBJECT"],
        ["TEXCOORD", "TEXTURE", "ALPHA_TEST"],
        ["TEXCOORD", "TEXCOORD_INDEX", "TEXTURE", "INDEXED_TEXTURE"],
        ["SKINNED", "NORMALS", "MSN_SPU_SKINNED", "TEXCOORD", "TEXTURE", "MOTIONVECTORS_NORMALS"],
        ["TEXCOORD", "TEXTURE"] + SKY + IBLF,
        ["NORMALS", "BINORMAL_TANGENT", "TEXCOORD", "TEXTURE", "LIGHTING"] + SKY + IBLF,
        ["VC", "TEXCOORD", "TEXTURE", "PARTICLES", "SOFT"] + SKY + IBLF,
        ["SKINNED", "NORMALS", "TEXCOORD", "TEXTURE", "FALLOFF", "MEMBRANE"] + SKY + IBLF,
        # ER light rig on lit effects (patch 62); unlit / additive sets compile it inert
        ["NORMALS", "BINORMAL_TANGENT", "TEXCOORD", "TEXTURE", "LIGHTING"] + RIG,
        ["NORMALS", "BINORMAL_TANGENT", "TEXCOORD", "TEXTURE", "LIGHTING"] + RIG + SKY + IBLF,
        ["VC", "TEXCOORD", "TEXTURE", "PARTICLES", "SOFT"] + RIG,
        # ER Volumetric Fog (patch 63): vanilla fog dropped + light volume on lit effects
        ["NORMALS", "BINORMAL_TANGENT", "TEXCOORD", "TEXTURE", "LIGHTING", "LS_ER_FOG"] + RIG + SKY + IBLF,
        ["VC", "TEXCOORD", "TEXTURE", "ADDBLEND", "LS_ER_FOG"],
        ["VC", "TEXCOORD", "NORMALS", "TEXTURE", "FALLOFF", "SOFT", "LS_ER_FOG"],
        ["TEXCOORD", "TEXTURE", "PROJECTED_UV", "MULTBLEND", "LS_ER_FOG"],
    ],
    "Particle.hlsl": [  # techniques 0..5
        [],
        WEATHER,
        ["GRAYSCALE_TO_COLOR"],
        ["GRAYSCALE_TO_ALPHA"],
        ["GRAYSCALE_TO_COLOR", "GRAYSCALE_TO_ALPHA"],
        ["ENVCUBE", "SNOW"],
        ["ENVCUBE", "RAIN"],
        SKY + IBLF,
        ["ENVCUBE", "SNOW"] + SKY + IBLF,
        RIG,  # ER light rig on weather particles (patch 62)
        ["ENVCUBE", "SNOW"] + RIG + SKY + IBLF,
        ["ENVCUBE", "RAIN"] + RIG,
        ["LS_ER_FOG"] + RIG,  # ER fog light volume on weather particles (patch 63)
        ["ENVCUBE", "SNOW", "LS_ER_FOG"] + RIG + SKY + IBLF,
    ],
    "DistantTree.hlsl": [[], ["DO_ALPHA_TEST"], ["RENDER_DEPTH"], ["RENDER_DEPTH", "DO_ALPHA_TEST"], WEATHER + SKY, SNOWC + SKY, ["DO_ALPHA_TEST"] + SNOWC,
                         SKY + IBLF, ["DO_ALPHA_TEST"] + SKY + IBLF, ["RENDER_DEPTH"] + SKY + IBLF,
                         ["DO_ALPHA_TEST"] + SKY + IBLF],
    "Utility.hlsl": [  # Build() always adds SHADOWSPLITCOUNT=3
        ["RENDER_SHADOWMAP", "SHADOWSPLITCOUNT=3", "NO_PIXEL_SHADER"],
        ["TEXTURE", "ALPHA_TEST", "RENDER_SHADOWMAP", "SHADOWSPLITCOUNT=3"],
        ["SKINNED", "RENDER_SHADOWMAP", "RENDER_SHADOWMAP_CLAMPED", "SHADOWSPLITCOUNT=3"],
        ["TEXTURE", "ALPHA_TEST", "RENDER_SHADOWMAP", "RENDER_SHADOWMAP_PB", "SHADOWSPLITCOUNT=3"],
        ["LOD_LANDSCAPE", "RENDER_SHADOWMAP", "SHADOWSPLITCOUNT=3"],
        ["VC", "RENDER_SHADOWMAP", "TREE_ANIM", "SHADOWSPLITCOUNT=3"],
        ["RENDER_SHADOWMAP", "LOD_OBJECT", "SHADOWSPLITCOUNT=3"],
        ["RENDER_DEPTH", "SHADOWSPLITCOUNT=3", "NO_PIXEL_SHADER"],
        ["TEXTURE", "ALPHA_TEST", "RENDER_DEPTH", "DEPTH_WRITE_DECALS", "SHADOWSPLITCOUNT=3"],
        ["TEXTURE", "ALPHA_TEST", "ADDITIONAL_ALPHA_MASK", "RENDER_DEPTH", "SHADOWSPLITCOUNT=3"],
        ["TEXTURE", "ALPHA_TEST", "RENDER_DEPTH", "GRAYSCALE_MASK", "SHADOWSPLITCOUNT=3"],
        ["TEXTURE", "RENDER_DEPTH", "OPAQUE_EFFECT", "GRAYSCALE_TO_ALPHA", "SHADOWSPLITCOUNT=3"],
        ["RENDER_SHADOWMASK", "SHADOWFILTER=0", "SHADOWSPLITCOUNT=3"],
        ["RENDER_SHADOWMASK", "SHADOWFILTER=4", "SHADOWSPLITCOUNT=3"],
        ["FOCUS_SHADOW", "RENDER_SHADOWMASK", "SHADOWFILTER=0", "SHADOWSPLITCOUNT=3"],
        ["RENDER_SHADOWMASKSPOT", "SHADOWFILTER=1", "SHADOWSPLITCOUNT=3"],
        ["RENDER_SHADOWMASKPB", "SHADOWFILTER=0", "SHADOWSPLITCOUNT=3"],
        ["RENDER_SHADOWMASKDPB", "SHADOWFILTER=8", "SHADOWSPLITCOUNT=3"],
        ["TEXTURE", "NORMALS", "RENDER_NORMAL", "SHADOWSPLITCOUNT=3"],
        ["STENCIL_ABOVE_WATER", "SHADOWSPLITCOUNT=3"],
        ["VC", "LOCALMAP_FOGOFWAR", "SHADOWSPLITCOUNT=3"],
        ["TEXTURE", "RENDER_BASE_TEXTURE", "SHADOWSPLITCOUNT=3"],
        ["DEBUG_COLOR", "SHADOWSPLITCOUNT=3"],
        # Skylighting height map (src/Features/Skylighting.cpp occluder passes): RenderDepth + Vc/AlphaTest/LodObject/TreeAnim
        ["VC", "RENDER_DEPTH", "SHADOWSPLITCOUNT=3"],
        ["VC", "TEXTURE", "ALPHA_TEST", "RENDER_DEPTH", "SHADOWSPLITCOUNT=3"],
        ["VC", "RENDER_DEPTH", "TREE_ANIM", "SHADOWSPLITCOUNT=3"],
        ["VC", "TEXTURE", "ALPHA_TEST", "RENDER_DEPTH", "TREE_ANIM", "SHADOWSPLITCOUNT=3"],
        ["RENDER_DEPTH", "LOD_OBJECT", "SHADOWSPLITCOUNT=3"],
        ["VC", "TEXTURE", "ALPHA_TEST", "RENDER_DEPTH", "LOD_OBJECT", "SHADOWSPLITCOUNT=3"],
        # Terrain Blending offset vertex shader (TerrainBlending.cpp: exactly these defines, VS used)
        ["RENDER_DEPTH", "OFFSET_DEPTH"],
    ],
    "LiteShaders/ERTonemap.hlsl": None,  # pixel-only effect file: compiled as ps_5_0 entry main
    "LiteShaders/ERAntiAliasing.hlsl": None,  # pixel-only (ERAntiAliasing.cpp)
    "LiteShaders/ERSharpen.hlsl": None,  # pixel-only (ERSharpen.cpp, Bottled RCAS)
}

# Water Effects (src/Features/WaterEffects.cpp, on by default): caustics on Lighting / RunGrass (incl. LANDSCAPE, LOD and
# cubemap undef paths), water-surface parallax on Water (non-VC only)
CASES["Lighting.hlsl"] += [WATERFX, ["LANDSCAPE", "VC"] + WATERFX + WEATHER, ["LODLANDSCAPE"] + WATERFX, ["VC", "TRUE_PBR"] + WATERFX]
CASES["RunGrass.hlsl"] += [WATERFX, ["DO_ALPHA_TEST"] + WATERFX + SKY, PBRG + WATERFX]
CASES["Water.hlsl"] += [["WATER", "FOG", "SPECULAR", "NUM_SPECULAR_LIGHTS=0", "REFRACTIONS", "DEPTH", "FLOWMAP", "BLEND_NORMALS"] + WATERFX + WEATHER,
                        ["WATER", "FOG", "VC", "SPECULAR", "NUM_SPECULAR_LIGHTS=2", "DEPTH", "WADING"] + WATERFX,
                        ["WATER", "FOG", "UNDERWATER", "REFRACTIONS", "DEPTH"] + WATERFX,
                        ["WATER", "FOG", "LOD"] + WATERFX]

# Light Limit Fix (src/Features/LightLimitFix.cpp, on by default) adds LIGHT_LIMIT_FIX to every class but Utility; the
# files with LLF code compile every set again with it (Sky / BloodSplatter / DistantTree have none: the define is inert).
# LLFDEBUG = its lights-visualisation switch.
LLF = ["LIGHT_LIMIT_FIX"]
for _file in ("Lighting.hlsl", "RunGrass.hlsl", "Effect.hlsl", "Particle.hlsl", "Water.hlsl"):
    CASES[_file] = CASES[_file] + [s + LLF for s in CASES[_file]]
CASES["Lighting.hlsl"] += [["VC"] + LLF + ["LLFDEBUG"], ["VC", "TRUE_PBR"] + ALLF + LLF + ["LLFDEBUG"]]
CASES["RunGrass.hlsl"] += [LLF + ["LLFDEBUG"]]
CASES["Effect.hlsl"] += [["NORMALS", "BINORMAL_TANGENT", "TEXCOORD", "TEXTURE", "LIGHTING"] + LLF + ["LLFDEBUG"]]

# Reverse-Z (src/Features/ReverseZ.cpp, ShaderCache BuildDefines): REVERSE_Z on every class, Utility included, while active.
# Every set of every forward class compiles once more with it.
RZ = ["REVERSE_Z"]
for _file in [f for f in CASES if CASES[f] is not None and not f.startswith("LiteShaders/")]:
    CASES[_file] = CASES[_file] + [s + RZ for s in CASES[_file]]
# Grass Optimizations (src/Features/GrassOptimizations.cpp, on by default): GRASS_OPTIMIZATIONS on every replaced class;
# only RunGrass has code for it, so every RunGrass set compiles again with it (instanced VS path, b3 bucket window).
CASES["RunGrass.hlsl"] += [s + ["GRASS_OPTIMIZATIONS"] for s in CASES["RunGrass.hlsl"]]
# Grass Collision (src/Features/GrassCollision.cpp, on by default): GRASS_COLLISION on every replaced class, RunGrass VS
# only (VS b5 / t100); engine and instanced paths, depth and colour, with the ER grass sets.
GC = ["GRASS_COLLISION"]
CASES["RunGrass.hlsl"] += [s + GC + o for s in ([], ["DO_ALPHA_TEST"], ["RENDER_DEPTH"], ["DO_ALPHA_TEST", "LS_ER_GRASS_WIND", "LS_ER_GRASS_LIGHT"] + LLF)
                           for o in ([], ["GRASS_OPTIMIZATIONS"], ["GRASS_OPTIMIZATIONS", "REVERSE_Z"])]

# Deferred (src/Deferred.cpp, on by default): the DEFERRED variant of Lighting / Effect / DistantTree inside the main
# world's opaque window (Deferred.h PixelBit -> ShaderDefines.cpp), with LiteShaders' DEFERRED changes (patch 81)
DEF = ["DEFERRED"]
CASES["Lighting.hlsl"] += [s + DEF for s in (
    [], ["VC", "SPECULAR"], ["SKINNED"], ["ENVMAP"], ["PARALLAX"], ["FACEGEN", "SKINNED", "MODELSPACENORMALS", "SPECULAR", "LS_ER_SKIN"],
    ["HAIR", "SKINNED"], ["EYE", "SKINNED"], ["LANDSCAPE", "VC"], ["LODLANDSCAPE"], ["LODOBJECTS", "VC"], ["TREE_ANIM", "VC", "LS_ER_FOLIAGE"],
    ["DO_ALPHA_TEST", "VC"], ["MULTI_LAYER_PARALLAX"], ["SPARKLE", "PROJECTED_UV"],
    ["VC", "TRUE_PBR"], ["VC", "TRUE_PBR", "GLINT"], ["LANDSCAPE", "VC", "TRUE_PBR"], ["LANDSCAPE", "VC", "TRUE_PBR", "LANDSCAPE_SEAMS"] + TERR,
    ["LANDSCAPE", "VC", "LOD_LAND_BLEND", "TRUE_PBR"] + ALLF, ["VC", "SPECULAR"] + ALLF, ["VC", "TRUE_PBR"] + ALLF + LLF,
    ["LANDSCAPE", "VC"] + ALLF + LLF + RZ, ["TREE_ANIM", "VC"] + ALLF + RZ, ["FACEGEN", "SKINNED", "MODELSPACENORMALS", "SPECULAR"] + ALLF + LLF,
    ["ENVMAP", "SPECULAR"] + ALLF + RZ, ["VC", "SPECULAR"] + DETAIL + LLF + RZ, ["VC", "SPECULAR"] + RIG + ERAO + SSGI)]
CASES["Effect.hlsl"] += [s + DEF for s in (
    ["TEXCOORD", "TEXTURE"], ["VC", "TEXCOORD", "NORMALS", "TEXTURE", "FALLOFF", "SOFT"],
    ["SKINNED", "NORMALS", "MSN_SPU_SKINNED", "TEXCOORD", "TEXTURE", "MOTIONVECTORS_NORMALS"],
    ["NORMALS", "BINORMAL_TANGENT", "TEXCOORD", "TEXTURE", "LIGHTING"] + LLF, ["TEXCOORD", "TEXTURE", "ALPHA_TEST"] + RZ,
    ["SKINNED", "NORMALS", "TEXCOORD", "TEXTURE", "FALLOFF", "MEMBRANE"], ["TEXCOORD", "TEXTURE"] + WEATHER + SKY + IBLF)]
CASES["DistantTree.hlsl"] += [s + DEF for s in ([], ["DO_ALPHA_TEST"], ["DO_ALPHA_TEST"] + SKY + IBLF + SNOWC, SKY + IBLF + RZ)]
# Subsurface Scattering (src/Features/SubsurfaceScattering.cpp, Bottled port, on by default): SSS on every replaced class;
# only Lighting has code for it (Bottled branches + patch 82): deferred skin / True PBR masks, and inert in forward
SUBS = ["SSS"]
CASES["Lighting.hlsl"] += [s + SUBS for s in (
    ["FACEGEN", "SKINNED", "MODELSPACENORMALS", "SPECULAR", "SOFT_LIGHTING", "LS_ER_SKIN"],
    ["FACEGEN", "SKINNED", "MODELSPACENORMALS", "SPECULAR", "SOFT_LIGHTING", "LS_ER_SKIN"] + DEF,
    ["FACEGEN_RGB_TINT", "SKINNED", "MODELSPACENORMALS", "SPECULAR", "LS_ER_SKIN"] + DEF,
    ["FACEGEN", "SKINNED", "MODELSPACENORMALS", "SPECULAR"] + DEF + ALLF + LLF,
    ["VC", "TRUE_PBR"] + DEF, ["TREE_ANIM", "VC", "TRUE_PBR"] + DEF + ALLF, ["VC", "SPECULAR"] + DEF)]

# Deferred lights phases 1-2 (src/Features/DeferredLights.cpp, LiteShaders/ERDeferredLights.hlsli included by every DEFERRED
# Lighting set above): the per-light self-shadow test (EXTENDED_MATERIALS parallax / NMS / terrain) next to LLF
CASES["Lighting.hlsl"] += [s + DEF + LLF for s in (["PARALLAX", "EXTENDED_MATERIALS"], ["VC", "SPECULAR", "EXTENDED_MATERIALS"],
                                                   ["LANDSCAPE", "VC", "EXTENDED_MATERIALS"], ["VC", "SPECULAR", "LS_ER_AO=3"])]
# ... and on True PBR ("Include True PBR", NOTES-dlight-pbr.md): parallax (PBRParallax), wetness, terrain, SSS masks, cubemaps
CASES["Lighting.hlsl"] += [s + DEF + LLF for s in (["VC", "TRUE_PBR", "EXTENDED_MATERIALS"], ["LANDSCAPE", "VC", "TRUE_PBR"] + ALLF,
                                                   ["VC", "TRUE_PBR", "SSS", "DYNAMIC_CUBEMAPS"] + RIG + ERAO + WEATHER, ["VC", "PROJECTED_UV", "TRUE_PBR"] + ALLF)]

# LLF contact shadows (LightLimitFix.cpp, off by default, 0.22.0): LLF_CONTACT_SHADOWS reaches the DEFERRED light loop only
LLFCS = ["LLF_CONTACT_SHADOWS"]
CONTACT_SETS = [s + DEF + LLF + LLFCS for s in ([], ["VC", "SPECULAR"], ["VC", "TRUE_PBR"], ["HAIR", "SKINNED"],
                                                ["FACEGEN", "SKINNED", "MODELSPACENORMALS", "SPECULAR"] + ALLF, ["LANDSCAPE", "VC"] + ALLF + RZ)]
CASES["Lighting.hlsl"] += CONTACT_SETS

# ER GI Volume (src/Features/ERGIVolume.cpp ShaderDefines, patch 93): LS_ER_GI in the Lighting / RunGrass PS, forward and
# DEFERRED, with and without ER AO (the bounce takes ER AO through RigMisc.x); every RunGrass lighting path
GI = ["LS_ER_GI"]
CASES["Lighting.hlsl"] += [s + GI for s in (
    [], ["VC", "SPECULAR"] + ALLF, ["VC", "SPECULAR"] + DEF + ALLF + LLF, ["VC", "TRUE_PBR"] + DEF + ALLF, ["LANDSCAPE", "VC", "TRUE_PBR"] + ALLF,
    ["LANDSCAPE", "VC", "LOD_LAND_BLEND", "TRUE_PBR"] + ALLF, ["FACEGEN", "SKINNED", "MODELSPACENORMALS", "SPECULAR"] + DEF + ALLF + LLF + SUBS,
    ["HAIR", "SKINNED"] + RIG, ["TREE_ANIM", "VC"] + DEF + ALLF, ["LODLANDSCAPE"], ["VC", "SPECULAR"] + LLF)]
CASES["RunGrass.hlsl"] += [s + GI for s in (
    ["DO_ALPHA_TEST"], ["DO_ALPHA_TEST", "LS_ER_GRASS_WIND", "LS_ER_GRASS_LIGHT"] + ERAO + RIG + SKY + IBLF, ["GRASS_LIGHTING"] + ERAO,
    PBRG + ERAO + SKY, ["DO_ALPHA_TEST"] + ALLF, ["RENDER_DEPTH"])]
# phase 2 (patch 94): particles and lit effects read the volume's L0 (LsERGIApply::ApplyOmni); unlit sets compile it out
CASES["Effect.hlsl"] += [s + GI for s in (
    ["NORMALS", "BINORMAL_TANGENT", "TEXCOORD", "TEXTURE", "LIGHTING"], ["NORMALS", "BINORMAL_TANGENT", "TEXCOORD", "TEXTURE", "LIGHTING", "LS_ER_FOG"] + RIG + SKY + IBLF,
    ["NORMALS", "BINORMAL_TANGENT", "TEXCOORD", "TEXTURE", "LIGHTING"] + DEF + LLF, ["VC", "TEXCOORD", "TEXTURE", "PARTICLES", "SOFT"] + RIG)]
CASES["Particle.hlsl"] += [s + GI for s in ([], ["ENVCUBE", "SNOW"] + RIG, ["ENVCUBE", "RAIN"], SKY + IBLF + RIG + ["LS_ER_FOG"], WEATHER)]

# Dynamic Cubemaps (src/Features/DynamicCubemaps.cpp, Bottled core: DYNAMIC_CUBEMAPS on every replaced class, on by
# default): forward and DEFERRED Lighting (DEFERRED drops patch 81's fold and writes REFLECTANCE), the other classes
# that read it (RunGrass / Water / Effect / DistantTree) on a slice of their existing sets
DC = ["DYNAMIC_CUBEMAPS"]
CASES["Lighting.hlsl"] += [s + DC + d for d in ([], DEF) for s in (
    [], ["VC", "SPECULAR"], ["ENVMAP", "SPECULAR"], ["EYE", "SKINNED"], ["MULTI_LAYER_PARALLAX"], ["HAIR", "SKINNED"], ["VC", "TRUE_PBR"],
    ["VC", "TRUE_PBR", "GLINT"], ["LANDSCAPE", "VC"] + ALLF + LLF + RZ, ["VC", "SPECULAR"] + ALLF + WALLRAIN, ["ENVMAP", "SPECULAR"] + ALLF + RZ,
    ["FACEGEN", "SKINNED", "MODELSPACENORMALS", "SPECULAR"] + ALLF + LLF)]
for f, n in (("RunGrass.hlsl", 8), ("Water.hlsl", 8), ("Effect.hlsl", 6), ("DistantTree.hlsl", 4)):
    CASES[f] += [s + DC for s in CASES[f][:n]]

# pixel-only effect files with pass-selecting defines: (file, [define sets]), each compiled as ps_5_0 main
PS_CASES = {
    "LiteShaders/ERTonemap.hlsl": [["PASS_COPY"], ["PASS_LUM"], ["PASS_ADAPT"], ["PASS_PREFILTER"], ["PASS_DOWN"], ["PASS_UP"]],
    "LiteShaders/ERLightShafts.hlsl": [["PASS_MASK"], ["PASS_BLUR"], []],
    "LiteShaders/ERAtmosphere.hlsl": [[]],
    "LiteShaders/ERAntiAliasing.hlsl": [[]],
    "LiteShaders/ERTemporalAA.hlsl": [[], ["ENTRY=DebugMain"]],
    "LiteShaders/DLSS/DLSSDebug.hlsl": [[]],  # DLSS.cpp debug views (motion vectors / reactive mask), no defines  # ERTemporalAA.cpp: main (resolve), DebugMain (debug views)
    "LiteShaders/ERSharpen.hlsl": [[]],
    "LiteShaders/ERFog/ERFogComposite.hlsl": [[]],  # ERVolumetricFog.cpp PostProcess::CompilePS, no defines
    "LiteShaders/ERReflections.hlsl": [[], ["ENTRY=TraceMain"]],  # ERReflections.cpp PostProcess::CompilePS: main (classic), TraceMain
    # HeatHaze.cpp: PS with TERRAIN_BLENDING when the depth view is R32_FLOAT (Reverse-Z mirror), else none
    "HeatHaze/HeatHazePS.hlsl": [[], ["TERRAIN_BLENDING"]],
    # src/ImageSpaceShaders.cpp: engine macros (APPLY_SAO / APPLY_FOG, from the exe strings) + PSHADER + ENABLE_LL
    "ISSAOComposite.hlsl": [["PSHADER", "ENABLE_LL"] + m for m in (["APPLY_SAO"], ["APPLY_FOG"], ["APPLY_SAO", "APPLY_FOG"])],
    # VolumetricLighting.cpp (0.10.0) via ImageSpaceShaders: engine macros + PSHADER, ENABLE_LL only under Linear Lighting
    "ISApplyVolumetricLighting.hlsl": [["PSHADER"] + l for l in ([], ["ENABLE_LL"])],
    # ImageSpaceShaders.cpp (0.30.7, review FX-1a): Bottled's ISWaterBlend replica, engine macros (none) + PSHADER [+ ENABLE_LL]
    "ISWaterBlend.hlsl": [["PSHADER"], ["PSHADER", "ENABLE_LL"]],
    "ISCompositeLensFlareVolumetricLighting.hlsl": [["PSHADER"] + m + l for m in (["VOLUMETRIC_LIGHTING"], ["LENS_FLARE"], ["VOLUMETRIC_LIGHTING", "LENS_FLARE"])
                                                    for l in ([], ["ENABLE_LL"])],
}

# vertex shaders the features compile at runtime (vs_5_0 main)
VS_CASES = {
    "HeatHaze/HeatHazeVS.hlsl": [[]],  # HeatHaze.cpp, no defines
}

# compute shaders the features compile at runtime (cs_5_0 main, same defines as the C++ passes)
CS_CASES = {
    "Skylighting/UpdateProbesCS.hlsl": [[], ["LS_SKYLIGHTING_NO_SHADOW_VIS"]],
    "IBL/DiffuseIBLCS.hlsl": [[]],
    "TerrainShadows/ShadowUpdate.cs.hlsl": [[]],
    # ERAOShadows.cpp: PostProcess::CompileCS with COMPUTESHADER
    "LiteShaders/ERAO/ERAOCS.hlsl": [["COMPUTESHADER"]],
    # ERVolumetricFog.cpp: PostProcess::CompileCS without defines
    "LiteShaders/ERFog/ERFogInjectCS.hlsl": [[]],
    "LiteShaders/ERFog/ERFogIntegrateCS.hlsl": [[]],
    "LiteShaders/ERAO/ERAOResolveCS.hlsl": [["COMPUTESHADER"]],
    # ERGIVolume.cpp: COMPUTESHADER, ENABLE_LL under Linear Lighting, LS_ERGI_SUN for the exterior static pass
    "LiteShaders/ERGI/ERGIInjectCS.hlsl": [["COMPUTESHADER"] + l + s for l in ([], ["ENABLE_LL"]) for s in ([], ["LS_ERGI_SUN"])],
    "LiteShaders/ERGI/ERGIDynamicCS.hlsl": [["COMPUTESHADER"] + l for l in ([], ["ENABLE_LL"])],
    "LiteShaders/ERGI/ERGIGroundCS.hlsl": [["COMPUTESHADER"] + l for l in ([], ["ENABLE_LL"])],  # phase 2 ground colour
    "LightLimitFix/ClusterBuildingCS.hlsl": [[]],  # LightLimitFix.cpp, no defines
    "LiteShaders/DLSS/DLSSEncodeCS.hlsl": [[]],  # DLSS.cpp reactive mask, no defines
    "LiteShaders/FrameGen/FGDepthCS.hlsl": [[]],  # FrameGeneration.cpp depth input (raw engine depth -> R32F), no defines
    # Deferred.cpp composite: COMPUTESHADER (Bottled Util::CompileShader), ENABLE_LL under Linear Lighting, TERRAIN_BLENDING
    # when the depth view is R32_FLOAT (Reverse-Z mirror); never REVERSE_Z (forward depth + PerFrame); LS_SSGI while SSGI runs
    # and DYNAMIC_CUBEMAPS while Dynamic Cubemaps is on
    # LS_DEFERRED_LIGHTS while a deferred-lights phase is on (Features/DeferredLights.cpp CompositeWanted); LS_ER_REFLECTIONS
    # only with DYNAMIC_CUBEMAPS (ER Reflections material-aware mode, Deferred.cpp)
    # LS_ER_GI (0.33.0): the ER GI Volume bounce in the composite (Deferred.cpp Variant erGI), every set with and without it
    "DeferredCompositeCS.hlsl": [["COMPUTESHADER"] + d + l + s + c + g + e for d in ([], ["TERRAIN_BLENDING"]) for l in ([], ["ENABLE_LL"])
                                 for s in ([], ["LS_SSGI"]) for c in ([], ["DYNAMIC_CUBEMAPS"], ["DYNAMIC_CUBEMAPS", "LS_ER_REFLECTIONS"])
                                 for g in ([], ["LS_DEFERRED_LIGHTS"]) for e in ([], ["LS_ER_GI"])]
    # SKYLIGHTING / IBL while those features are on (Deferred.cpp Variant, 0.19.0); not the full cross product
    + [["COMPUTESHADER", "ENABLE_LL", "LS_SSGI", "LS_DEFERRED_LIGHTS"] + d + c + k + e for d in ([], ["TERRAIN_BLENDING"])
       for c in ([], ["DYNAMIC_CUBEMAPS"], ["DYNAMIC_CUBEMAPS", "LS_ER_REFLECTIONS"]) for k in (["SKYLIGHTING"], ["IBL"], ["SKYLIGHTING", "IBL"])
       for e in ([], ["LS_ER_GI"])],
    # DeferredLights.cpp: the light pass and its debug output pass (LS_DL_DEBUG_OUT), COMPUTESHADER, ENABLE_LL under Linear
    # Lighting, TERRAIN_BLENDING with the composite's R32_FLOAT depth view; never REVERSE_Z (forward depth + PerFrame)
    # LS_DL_PBR on the light pass (not the debug output) with "Include True PBR": ALBEDO + REFLECTANCE read / rewritten as UAVs
    "LiteShaders/ERDeferredLightsCS.hlsl": [["COMPUTESHADER"] + o + d + l for o in ([], ["LS_DL_DEBUG_OUT"], ["LS_DL_PBR"]) for d in ([], ["TERRAIN_BLENDING"])
                                            for l in ([], ["ENABLE_LL"])],
    # DynamicCubemaps.cpp: COMPUTESHADER (Bottled Util::CompileShader), ENABLE_LL under Linear Lighting, Bottled's per-shader defines
    **{f"DynamicCubemaps/{f}": [["COMPUTESHADER"] + d + l for d in ds for l in ([], ["ENABLE_LL"])]
       for f, ds in (("DetectCaptureLightingCS.hlsl", ([],)), ("UpdateCubemapCS.hlsl", ([], ["REFLECTIONS"], ["FAKEREFLECTIONS"])),
                     ("InferCubemapCS.hlsl", ([], ["REFLECTIONS"], ["FAKEREFLECTIONS"])), ("SpecularIrradianceCS.hlsl", ([],)))},
    # VolumetricLighting.cpp: CSHADER (Bottled compute class define), never REVERSE_Z (compute gets the forward depth mirror)
    **{f"ISVolumetricLighting{f}CS.hlsl": [["CSHADER"]] for f in ("Generate", "Raymarch", "BlurH", "BlurV")},
    "LightLimitFix/ClusterCullingCS.hlsl": [[]],
    # LightLimitFixLocalShadows.cpp: the local shadow cache's downsampling copy (Bottled EnsureLocalShadowCopyShader, no defines)
    "LightLimitFix/LocalShadowCopyCS.hlsl": [[]],
    # SubsurfaceScattering.cpp: Bottled's five variants (DiffuseExtractionCS [BURLEY], SeparableSSSCS HORIZONTAL / - / BURLEY),
    # COMPUTESHADER, ENABLE_LL under Linear Lighting, never REVERSE_Z (forward depth + PerFrame, as the composite)
    "SubsurfaceScattering/DiffuseExtractionCS.hlsl": [["COMPUTESHADER"] + b + l for b in ([], ["BURLEY"]) for l in ([], ["ENABLE_LL"])],
    "SubsurfaceScattering/SeparableSSSCS.hlsl": [["COMPUTESHADER"] + v + l for v in (["HORIZONTAL"], [], ["BURLEY"]) for l in ([], ["ENABLE_LL"])],
    # HiZOcclusion.cpp: REVERSE_Z when the z-prepass depth copy is a float (Reverse-Z) target
    "LiteShaders/HiZOcclusion/HiZBuildLevel0CS.hlsl": [[], ["REVERSE_Z"]],
    "LiteShaders/HiZOcclusion/HiZDownsampleCS.hlsl": [[], ["REVERSE_Z"]],
    "LiteShaders/HiZOcclusion/HiZTestCS.hlsl": [[], ["REVERSE_Z"]],
    "LiteShaders/ReverseZ/ForwardDepthCS.hlsl": [[]],  # ReverseZ.cpp forward mirror, no defines
    "TerrainBlending/DepthBlend.hlsl": [[]],  # TerrainBlending.cpp: no defines (R16 copy always made, Reverse-Z never)
    # GrassOptimizations.cpp GrassGlobals::CompileCS: no defines (forward depth convention also under Reverse-Z)
    "GrassCollision/CollisionUpdateCS.hlsl": [[]],  # GrassCollision.cpp: no defines
    "GrassOptimizations/GrassCullingCS.hlsl": [[]],
    "GrassOptimizations/GrassHiZCS.hlsl": [[]],
    "GrassOptimizations/SPD/SPD.hlsl": [[]],
    # ScreenSpaceGI.cpp CompileShaders(): COMPUTESHADER always, ENABLE_LL from compile_test's own LL variant below,
    # resolution x denoiser x GI as the menu sets them
    **{f"LiteShaders/SSGI/{f}": [["COMPUTESHADER"] + (["WEIGHTED_FILTER"] if f.startswith("prefilterDepths") else []) + r + d + g
                                 for r in ([], ["HALF_RES"], ["QUARTER_RES"]) for d in ([], ["TEMPORAL_DENOISER"]) for g in ([], ["GI"])]
       for f in ("prefilterDepths.cs.hlsl", "normalFromDepth.cs.hlsl", "radianceDisocc.cs.hlsl", "prefilterRadiance.cs.hlsl",
                 "prefilterNormal.cs.hlsl", "gi.cs.hlsl", "blur.cs.hlsl", "upsample.cs.hlsl")},
}


def fxc_path(explicit: str | None) -> str:
    if explicit:
        return explicit
    hits = sorted(glob.glob(r"C:\Program Files (x86)\Windows Kits\10\bin\*\x64\fxc.exe"))
    if not hits:
        sys.exit("fxc.exe not found; pass --fxc")
    return hits[-1]


def compile_one(fxc: str, file: str, profile: str, defines: list[str]) -> tuple[bool, str]:
    # a define-set item "ENTRY=<name>" picks the entry point (default main) instead of defining a macro
    entry = next((d[6:] for d in defines if d.startswith("ENTRY=")), "main")
    args = [fxc, "/nologo", "/T", profile, "/E", entry, "/O3", "/I", str(SHADERS), "/Fo", os.devnull]
    for d in defines:
        if not d.startswith("ENTRY="):
            args += ["/D", d]
    args.append(str(SHADERS / file))
    r = subprocess.run(args, capture_output=True, text=True)
    text = (r.stdout + r.stderr).strip()
    errors = "\n".join(l for l in text.splitlines() if "error" in l.lower())
    return r.returncode == 0, errors


# b6 struct offsets that src/SharedData.cpp NeutralFeatureData() writes; a CS sync that moves them must fail here
# (and the Skylighting / IBL features write through SharedData::SetFeatureData)
FEATURE_OFFSETS = {"grassLightingSettings": 0, "skylightingSettings": 496, "lodBlendingSettings": 736, "extendedMaterialSettings": 48,
                   "terrainBlendingSettings": 1488, "horizonFixSettings": 2336, "iblSettings": 864, "linearLightingSettings": 944,
                   "postProcessingSettings": 2640, "truePBRSettings": 1792,
                   "lightLimitFixSettings": 176,  # LightLimitFix.cpp kLLFOffset
                   "volumetricLightingSettings": 2320,  # VolumetricLighting.cpp kVLOffset
                   "wetnessEffectsSettings": 256,  # WetnessEffects.cpp kWetnessOffset
                   "snowCoverSettings": 1984,  # SnowCover.cpp kSnowOffset
                   "terraOccSettings": 128}  # TerrainShadows.cpp kTerraOccOffset


def check_feature_offsets(fxc: str) -> list[str]:
    import re, tempfile
    with tempfile.TemporaryDirectory() as tmp:
        lst = pathlib.Path(tmp) / "l.txt"
        subprocess.run([fxc, "/nologo", "/T", "ps_5_0", "/E", "main", "/O3", "/I", str(SHADERS), "/D", "PSHADER",
                        "/Fo", os.devnull, "/Fc", str(lst), str(SHADERS / "Lighting.hlsl")], capture_output=True)
        text = lst.read_text(errors="ignore") if lst.exists() else ""
    bad = []
    for name, want in FEATURE_OFFSETS.items():
        m = re.search(r"\} SharedData::" + name + r";\s*// Offset:\s*(\d+)", text)
        got = int(m.group(1)) if m else None
        if got != want:
            bad.append(f"FeatureData.{name} offset {got}, src/SharedData.cpp expects {want}")
    return bad


# ER GI Volume slot contract (src/SharedData.h kERGISlot, DECISIONS 76): with LS_ER_GI the replaced PS read the six
# volumes at t24-t29 (static R G B, moving R G B), forward and DEFERRED, Lighting and RunGrass.
GI_SLOT_SETS = [("Lighting.hlsl", ["VC", "SPECULAR", "LS_ER_GI"]), ("Lighting.hlsl", ["VC", "SPECULAR", "DEFERRED", "LS_ER_GI"]),
                ("RunGrass.hlsl", ["DO_ALPHA_TEST", "LS_ER_GI"]), ("RunGrass.hlsl", ["GRASS_LIGHTING", "LS_ER_GI"]),
                ("RunGrass.hlsl", ["TRUE_PBR", "GRASS_LIGHTING", "LS_ER_GI"])]


def check_cs_paths() -> list[str]:
    """Every PostProcess::CompileCS / CompilePS("...") literal in src/ names a file under package/Shaders/LiteShaders
    (CompileCS prefixes Data/Shaders/LiteShaders itself; 0.28.1 passed "LiteShaders/ERGI/..." = "cannot open" at
    runtime). A lone backslash is a C++ escape, not a separator ("DLSS<one backslash>DLSSEncodeCS" lost it, 0.29.0 review)."""
    out = []
    for cpp in sorted((ROOT / "src").rglob("*.cpp")):
        for m in re.finditer(r'PostProcess::Compile[CP]S\(\s*"([^"]+)"', cpp.read_text(errors="ignore")):
            if "\\" in m.group(1).replace("\\\\", ""):
                out.append(f"{cpp.relative_to(ROOT)}: \"{m.group(1)}\" has a single backslash (C++ escape); write \\\\")
                continue
            rel = m.group(1).replace("\\\\", "/")
            if not (SHADERS / "LiteShaders" / rel).is_file():
                out.append(f"{cpp.relative_to(ROOT)}: CompileCS(\"{m.group(1)}\") -> Data/Shaders/LiteShaders/{rel} does not exist")
    return out


def check_gi_slots(fxc: str) -> list[str]:
    import re, tempfile
    bad = []
    with tempfile.TemporaryDirectory() as tmp:
        for i, (file, defs) in enumerate(GI_SLOT_SETS):
            lst = pathlib.Path(tmp) / f"{i}.txt"
            args = [fxc, "/nologo", "/T", "ps_5_0", "/E", "main", "/O3", "/I", str(SHADERS), "/D", "PSHADER", "/Fo", os.devnull, "/Fc", str(lst)]
            for d in defs:
                args += ["/D", d]
            subprocess.run(args + [str(SHADERS / file)], capture_output=True)
            text = lst.read_text(errors="ignore") if lst.exists() else ""
            slots = {int(m.group(1)) for m in re.finditer(r"^//\s+\S+\s+texture\s+.*?\bt(\d+)\s+1\s*$", text, re.M)}
            missing = [t for t in range(24, 30) if t not in slots]
            if missing:
                bad.append(f"{file} {' '.join(defs)}: ER GI volumes not read at t{missing} (LS_ER_GI apply missing)")
    return bad


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--fxc")
    ap.add_argument("--only")
    ap.add_argument("--jobs", type=int, default=max(1, (os.cpu_count() or 2) - 1))
    a = ap.parse_args()
    fxc = fxc_path(a.fxc)

    jobs = []
    for file, sets in CASES.items():
        if a.only and a.only not in file:
            continue
        if not (SHADERS / file).exists():
            print(f"SKIP {file} (missing)")
            continue
        if sets is None:
            jobs.append((file, "ps_5_0", []))
            continue
        for s in sets:
            # every set also compiles with ENABLE_LL (Linear Lighting, on by default at runtime);
            # Utility never gets feature defines (src/ShaderCache.cpp BuildDefines)
            variants = [s] if file == "Utility.hlsl" else [s, s + ["ENABLE_LL"]]
            for v in variants:
                jobs.append((file, "vs_5_0", ["VSHADER"] + v))
                jobs.append((file, "ps_5_0", ["PSHADER"] + v))
    for file, sets in PS_CASES.items():
        if (a.only and a.only not in file) or not (SHADERS / file).exists():
            continue
        jobs += [(file, "ps_5_0", s) for s in sets]
    for file, sets in VS_CASES.items():
        if (a.only and a.only not in file) or not (SHADERS / file).exists():
            continue
        jobs += [(file, "vs_5_0", s) for s in sets]
    for file, sets in CS_CASES.items():
        if (a.only and a.only not in file) or not (SHADERS / file).exists():
            continue
        jobs += [(file, "cs_5_0", s) for s in sets]
        if file.startswith("LiteShaders/SSGI/"):  # radiance input is linear under Linear Lighting
            jobs += [(file, "cs_5_0", s + ["ENABLE_LL"]) for s in sets]

    failed = 0
    with concurrent.futures.ThreadPoolExecutor(a.jobs) as pool:
        futures = {pool.submit(compile_one, fxc, *j): j for j in jobs}
        for fut in concurrent.futures.as_completed(futures):
            file, profile, defs = futures[fut]
            ok, err = fut.result()
            tag = "ok  " if ok else "FAIL"
            print(f"{tag} {file} {profile} {' '.join(defs)}")
            if not ok:
                failed += 1
                print("     " + err.replace("\n", "\n     ")[:2000])
    print(f"{len(jobs) - failed}/{len(jobs)} passed")
    for msg in check_cs_paths() + check_feature_offsets(fxc) + check_gi_slots(fxc):
        print("FAIL " + msg)
        failed += 1
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
