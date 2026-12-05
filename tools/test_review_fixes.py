# Source-structure checks for the fixes from the 2026-12-05 feature review (docs/REVIEW-2026-12-05-features.md):
# each test pins one finding so it cannot quietly come back. The glue runs only inside the game, so these read the
# source the way tools/test_framegen_wiring.py does.
# Run: python -I tools/test_review_fixes.py
import pathlib
import re
import sys
import traceback

SRC = pathlib.Path(__file__).resolve().parent.parent / "src"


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


# TERR-1: the extra first draw is for terrain only; an unbraced if made every z-prepass draw go out twice
def test_terr1_terrain_first_draw_braced():
    s = read("Features/TerrainBlending.cpp")
    i = s.index("// first of two draws")
    head = s[s.rfind("if (inTerrain)", 0, i):i]
    assert re.match(r"if \(inTerrain\)\s*\{", head), "the terrain-only first draw is not inside a braced if"


# CORE-3: a wrongly typed core key must not discard the whole settings file; a failed write must not replace it
def test_core3_settings_type_safe_and_save_checked():
    s = read("Config.cpp")
    load = body(s, "void Load()")
    assert "j.value(" not in load, "core keys still read with json::value (throws type_error on a wrong type)"
    assert "Read(" in load, "core keys not read through the type-checked helper"
    # review of the fix: a non-object root used to throw in value() and reset; contains() does not, so check it
    assert "!g_raw.is_object()" in load, "a non-object settings root survives Load (Save then throws in the Present hook)"
    assert "numeric_limits" in s, "unsigned core keys not range-checked"
    save = body(s, "void Save()")
    assert "out.good()" in save or "!out" in save, "Save renames the temp file without checking the write"


# ER-2: ER Atmosphere / ER Light Shafts on the sky threshold ER fog moved to in 0.11.4 (0.9999 = ridges as sky)
def test_er2_sky_threshold_matches_fog():
    for f in ("Features/ERAtmosphere.cpp", "Features/ERLightShafts.cpp"):
        s = read(f)
        assert "skyDepth = 0.999999f" in s, f"{f}: default sky threshold still 0.9999"
        assert "skyDepth == 0.9999f" in s, f"{f}: the old saved default is not migrated"


# LIGHT-2: under Reverse-Z the deferred light pass must march forward depth, as the forward-lit pixels do
def test_light2_deferred_contact_shadow_depth_forward():
    s = read("Features/DeferredLights.cpp")
    i = s.index("PSGetShaderResources(kSceneDepthSlot")
    seg = s[i:s.index("CSSetShaderResources(kSceneDepthSlot", i)]
    assert "ReverseZ::ForwardDepth(sceneDepth)" in seg, "the scene depth handed to the light pass is not converted under Reverse-Z"


# CORE-1: one cache folder per shader-tree generation; older generations are deleted
def test_core1_cache_generations_pruned():
    s = read("ShaderCompiler.cpp")
    start = body(s, "void Start()")
    assert "PruneCache" in start, "Start does not prune old cache generations"
    assert start.index("g_newestStamp =") < start.index("PruneCache()"), "prune runs before the stamp: it would delete the live generation"
    path = body(s, "std::filesystem::path CachePath(")
    assert "CacheDir()" in path, "cache files not placed in the per-generation folder"
    prune = body(s, "void PruneCache(")
    assert "remove_all" in prune, "PruneCache deletes nothing"
    assert "catch" in prune, "an exception can escape the detached prune thread (std::terminate)"
    assert "logger::warn" in prune, "a failed delete is not logged"


# ER-1: ER fog shades with the main-camera snapshot (first world upload, as BindForPost and its own reprojection),
# not whatever camera the engine uploaded last before its call site
def test_er1_fog_binds_main_camera_snapshot():
    sd = read("SharedData.cpp")
    assert "g_frameCache" in body(sd, "ID3D11Buffer* MainCameraPerFrame()"), "snapshot helper does not use the cache"
    for sig in ("void BindForCompute(bool a_mainCamera)", "void BindPerFramePS(bool a_mainCamera)"):
        assert "MainCameraPerFrame()" in body(sd, sig), f"{sig} cannot bind the snapshot"
    fog = read("Features/ERVolumetricFog.cpp")
    assert "BindForCompute(true)" in fog and "BindPerFramePS(true)" in fog, "ER fog does not ask for the main camera"



# WATER-1 (0.30.6, in game): water tiles are built at the frame's first draw, which can be the water-reflection or sun
# shadow camera; heights relative to that eye put the water above the main camera (downview over Riverwood: caustics
# and wetness on dry ground). The eye must be the main camera's.
def test_water1_tiles_use_main_camera_eye():
    s = read("SharedData.cpp")
    fn = body(s, "SharedData::float4 TryGetWaterData(")
    assert "WorldRootCamera()" in fn, "water tiles take the eye from whatever camera posAdjust holds at the first draw"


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
