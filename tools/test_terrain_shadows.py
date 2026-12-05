# Source-structure checks for Terrain Shadows (Bottled Shaders port, 0.31.0): heightmap discovery (both naming schemes),
# b6 terraOccSettings at its guarded offset, PS t60 bound through SharedData (re-asserted by Bind), the update compute
# shader compiled on the pool, the strip-by-strip update with an immediate refresh on load / time jumps.
# Run: python -I tools/test_terrain_shadows.py
import pathlib
import re
import sys
import traceback

ROOT = pathlib.Path(__file__).resolve().parent.parent
SRC = ROOT / "src"


def body(text, signature):
    """Text of the brace block that follows the first occurrence of signature."""
    i = text.index(signature)
    i = text.index("{", i)
    depth = 0
    for j in range(i, len(text)):
        depth += {"{": 1, "}": -1}.get(text[j], 0)
        if depth == 0:
            return text[i:j + 1]
    raise AssertionError(f"unbalanced block after {signature}")


def read(rel):
    return (SRC / rel).read_text(encoding="utf-8")


def ts():
    return read("Features/TerrainShadows.cpp")


def test_feature_registered_with_define():
    s = ts()
    assert "Feature::Registrar<TerrainShadows>" in s, "feature not registered"
    assert '"TERRAIN_SHADOWS"' in body(s, "void ShaderDefines("), "no TERRAIN_SHADOWS define"


# Bottled ParseHeightmapPath: xLODGen style <ws>.Terrain.HeightMap.W.S.E.N.zmin.zmax (9 fields, textures\Terrain\<dir>)
# and the readme style <ws>.HeightMap.W.S.E.N.zblack.zwhite.zmin.zmax (10 fields, textures\heightmaps)
def test_heightmap_names_both_styles():
    p = body(ts(), "std::optional<HeightMap> ParseHeightmapName(")
    assert "9" in p and "10" in p and '"terrain"' in p.lower() and '"heightmap"' in p.lower(), "both naming schemes not parsed"
    assert "4096" in p and "8.0f" in p, "cells / z units not converted (4096 units per cell, z / 8)"
    scan = body(ts(), "void ScanHeightmaps()")
    assert "textures" in scan.lower() and "heightmaps" in scan.lower() and "terrain" in scan.lower(), "not both folders scanned"


# b6 FeatureData.terraOccSettings: written at the offset compile_test guards
def test_b6_offset_guarded():
    assert re.search(r"kTerraOccOffset\s*=\s*128", ts()), "terraOccSettings offset"
    ct = (ROOT / "tools" / "compile_test.py").read_text(encoding="utf-8")
    assert '"terraOccSettings": 128' in ct, "compile_test does not guard the offset"
    assert "TERRAIN_SHADOWS" in ct and "TerrainShadows/ShadowUpdate.cs.hlsl" in ct, "no compile cases"


# t60 re-asserted after the engine's ResetState like every other LiteShaders PS slot
def test_t60_bound_through_shared_data():
    h = read("SharedData.h")
    assert re.search(r"kTerrainShadowSlot\s*=\s*60", h), "no t60 slot constant"
    assert "kTerrainShadowSlot" in body(read("SharedData.cpp"), "void Bind()"), "Bind does not re-assert t60"
    assert "SharedData::SetTerrainShadowView(" in ts(), "the feature does not publish its view"


# review LIGHT-1 rule: no compute-shader compile on the render thread
def test_update_shader_on_pool():
    s = ts()
    assert ".Poll(" in s and "ShaderCompiler::Compile(" not in s and "CompileCS(" not in s, "compiled on the render thread"


# Bottled refreshes the whole map after a load / time jump (wait, sleep, fast travel, set gamehour) and otherwise
# updates one 128-pixel strip per frame; LiteShaders detects the jump from the sun direction itself
def test_refresh_on_jump_and_strip_updates():
    s = ts()
    pre = body(s, "void Prepass() override")
    assert "SunJumped(" in pre and "UpdateShadow(" in pre, "no refresh on a sun jump"
    upd = body(s, "bool UpdateShadow(")
    assert "kUpdateLength" in upd and "Dispatch(" in upd, "no strip update"



# review M-3 (re-graded): a filename the code page cannot represent throws from path::string(); it must skip that file,
# not end the scan (every heightmap listed after it was lost)
def test_scan_survives_one_bad_name():
    s = ts()
    scan = body(s, "void ScanFolders()")
    add = scan[scan.index("const auto add"):]
    assert "try" in add[:add.index("};")] and "catch" in add[:add.index("};")], "one bad filename stops the whole scan"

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
