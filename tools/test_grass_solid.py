# Checks for solid grass objects (0.32.5): pebbles, stones and flat leaf piles placed by the grass system were lit as
# thin translucent blades (RunGrass: opacity 0.5 from the SSS amount, canopy occlusion 0.5 at the base), so they drew at
# 25-50% brightness (user 2026-12-06, dark round stones). A grass mesh whose model bound centre sits at ground level
# (centre z < 0.12 x radius; grass is 0.21-0.71, query `grass`) gets ExtraFlags::GrassSolid and is lit as a solid surface.
# Run: python -I tools/test_grass_solid.py
import pathlib
import sys
import traceback

ROOT = pathlib.Path(__file__).resolve().parent.parent
SRC = ROOT / "src"
SHADERS = ROOT / "package" / "Shaders"


def read(p):
    return p.read_text(encoding="utf-8")


def is_solid(center_z, radius):
    """Reference for TruePBRGrass::IsSolidGrass."""
    return radius > 0.0 and center_z < 0.12 * radius


# measured in game (query `grass`, Enderal, 2026-12-06): (centre z, radius)
SOLID = {"RockGrass01": (-0.7, 33.9), "Rocks_Generic_01": (0.1, 23.2), "Rocks_Snowy": (1.6, 31.1),
         "Leafpile_Aspen_Large": (-1.4, 35.9), "Leafpile_Pineforest_03": (4.3, 96.1), "Leafpile_Pineforest_01": (7.2, 69.5)}
BLADES = {"Clovers3D": (7.8, 53.8), "tg_coast_grasspatch": (9.6, 46.0), "FieldGrass0406_Short": (17.3, 59.9),
          "Grass_MXGrass_Small": (25.4, 49.1), "Leafpile_Pinecones": (4.7, 25.5), "Twig_Pile_02": (10.5, 55.7)}


def test_rule_on_measured_meshes():
    for name, (z, r) in SOLID.items():
        assert is_solid(z, r), f"{name} should be solid"
    for name, (z, r) in BLADES.items():
        assert not is_solid(z, r), f"{name} should keep blade lighting"
    assert not is_solid(0.0, 0.0), "empty bound is not solid"


def test_cpp_rule_and_both_draw_paths():
    h = read(SRC / "Features" / "TruePBRGrass.h")
    cpp = read(SRC / "Features" / "TruePBRGrass.cpp")
    assert "bool IsSolidGrass(float a_centerZ, float a_radius)" in h, "no IsSolidGrass"
    assert "0.12f * a_radius" in cpp, "cut-off differs from the reference"
    assert "kSolidFlag = 1u << 23" in cpp, "GrassSolid flag bit not 23"
    opt = read(SRC / "Features" / "GrassOptimizations.cpp")
    assert "IsSolidGrass(b.asset.key.draw.boundCenter[2], b.asset.key.draw.modelRadius)" in opt, "bucket path does not set it"
    i = cpp.index("struct BSGrassShader_SetupGeometry")
    assert "IsSolidGrass(bound.center.z, bound.radius)" in cpp[i:i + 2000], "native path does not set it"


def test_shader_flag_and_both_paths():
    perm = read(SHADERS / "Common" / "Permutation.hlsli")
    assert "static const uint GrassSolid = (1 << 23);" in perm
    s = read(SHADERS / "RunGrass.hlsl")
    assert s.count("Permutation::ExtraFlags::GrassSolid") >= 2, "both PS paths must read GrassSolid"
    assert s.count("solid ? 1.0 : GrassLighting::GetCanopyVisibility(") == 2, "canopy occlusion not skipped for solid"
    assert "solid ? 0.0 : SharedData::grassLightingSettings.SubsurfaceScatteringAmount" in s, "solid still splits light"
    assert "const float grassOpacity = solid ? 1.0 :" in s and "const bool hasSubsurface = !solid &&" in s


# 0.32.6: technique 2 grass (pebbles) compiles the LS_ER_GRASS_LIGHT path (GRASS_LIGHTING is PBR grass only,
# ShaderDefines.cpp); in game grassRootLight 0.35 -> 1.0 lifted the pebbles from black. Solid objects: no root
# occlusion (rise 1), plain N.L for the sun (no sun scale, no transmission); baked vertex AO stays.
def test_er_grass_light_path_reads_solid():
    s = read(SHADERS / "RunGrass.hlsl")
    i = s.index("// ER grass: the terrain-normal N.L")
    block = s[i:i + 1400]
    assert "Permutation::ExtraFlags::GrassSolid" in block, "ER grass light path ignores GrassSolid"
    assert "erSolid ? 1.0 : smoothstep(" in block, "solid objects still get root occlusion"
    assert "erSolid ? input.DirLightAngle :" in block, "solid objects still get the blade sun scale / transmission"


# 0.32.7: at night (in game, one held frame) the pebbles drew at 0.46 x the ground; Skylighting minDiffuseVisibility 1.0
# lifted them to 0.71. The probe sample is pushed half a cell along the normal: a half-buried stone's sides / underside
# push it into the ground (occluded). Solid objects sample half a cell straight up, like the ground beside them.
def test_solid_skylighting_sample_lifted():
    s = read(SHADERS / "RunGrass.hlsl")
    assert "float3 positionMSSkylight = input.WorldPosition.xyz + (lsSolidSky ? float3(0.0, 0.0, Skylighting::CELL_SIZE.z * 0.5) : 0.0);" in s,         "solid objects still sample skylighting inside the ground"
    assert "const bool lsSolidSky = (Permutation::ExtraShaderDescriptor & Permutation::ExtraFlags::GrassSolid) != 0;" in s


def test_normal_grass_path_has_snow_cover():
    # 0.33.1: pebbles / blades on the non-PBR grass path (the third main, no GRASS_LIGHTING) never got Snow Cover: the
    # include and the ApplySnowFoliage call lived only in the GRASS_LIGHTING mains (user, snowy ground, 2026-12-06)
    g = read(SHADERS / "RunGrass.hlsl")
    m = g.index("PS_OUTPUT main(PS_INPUT input)" + chr(10))  # the third main (no SV_IsFrontFace)
    head = g[g.rindex("#" + chr(9) + "else", 0, m):m]
    assert "SnowCover/SnowCover.hlsli" in head and "defined(SNOW_COVER)" in head
    body = g[m:]
    i = body.index("SnowCover::ApplySnowFoliage(albedo")
    assert body.index("float3 albedo = baseColor.xyz * vertexColor;") < i < body.index("psout.Albedo")


def test_snow_patch_recorded():
    p = read(ROOT / "tools" / "patches" / "98-grass-snow-cover.patch")
    assert "RunGrass.hlsl" in p and "ApplySnowFoliage" in p


if __name__ == "__main__":
    failed = 0
    tests = [v for k, v in sorted(globals().items()) if k.startswith("test_")]
    for t in tests:
        try:
            t()
        except Exception:
            failed += 1
            print(f"FAIL {t.__name__}: {traceback.format_exc().strip().splitlines()[-1]}")
    print(f"{len(tests) - failed} passed, {failed} failed")
    sys.exit(1 if failed else 0)
