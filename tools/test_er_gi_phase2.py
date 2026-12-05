# Source-structure checks for ER GI Volume phase 2 (docs/ER_GI_VOLUME_DESIGN.md "Phase 2", 0.32.0): the ground colour
# map gathered after the deferred composite and read by the sun bounce, and particles / lit effects reading the volume.
# The math is tools/test_er_gi_math.py (ground_seen / ground_blend / ground_albedo / ground_map_inside).
# Run: python -I tools/test_er_gi_phase2.py
import pathlib
import re
import sys
import traceback

ROOT = pathlib.Path(__file__).resolve().parent.parent
SRC = ROOT / "src"
SHADERS = ROOT / "package" / "Shaders"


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


def read(path):
    return path.read_text(encoding="utf-8") if path.exists() else ""


GI = read(SRC / "Features" / "ERGIVolume.cpp")
DEFERRED = read(SRC / "Deferred.cpp")
GROUND_CS = read(SHADERS / "LiteShaders" / "ERGI" / "ERGIGroundCS.hlsl")
GROUND_H = read(SHADERS / "LiteShaders" / "ERGI" / "ERGIGround.hlsli")
INJECT = read(SHADERS / "LiteShaders" / "ERGI" / "ERGIInjectCS.hlsl")
APPLY = read(SHADERS / "LiteShaders" / "ERGI" / "ERGIApply.hlsli")
VOLUME = read(SHADERS / "LiteShaders" / "ERGI" / "ERGIVolume.hlsli")


# the gather needs this frame's albedo and finished depth: right after the composite's dispatch, inside Composite
def test_gather_after_composite():
    comp = body(DEFERRED, "void Composite()")
    assert "ERGIVolume_GatherGround(" in comp, "Composite does not run the ground gather"
    assert comp.index("c->Dispatch(") < comp.index("ERGIVolume_GatherGround("), "gather before the composite"
    assert "kAlbedo" in comp[comp.index("ERGIVolume_GatherGround("):][:200], "gather not given the ALBEDO target"


# one GroundHeight for both readers (the sun bounce and the gather)
def test_ground_height_shared():
    assert "bool GroundHeight(" in GROUND_H, "GroundHeight not in ERGIGround.hlsli"
    assert "bool GroundHeight(" not in INJECT and '"LiteShaders/ERGI/ERGIGround.hlsli"' in INJECT, "inject keeps its own copy"
    assert '"LiteShaders/ERGI/ERGIGround.hlsli"' in GROUND_CS, "gather does not use the shared GroundHeight"


# ground_seen: pixel rebuilt from depth vs the projected point, 48 + 2% of the distance, unwritten albedo rejected
def test_gather_seen_rule():
    assert "CameraViewProj" in GROUND_CS and "CameraViewProjInverse" in GROUND_CS, "no projection / reconstruction"
    assert "48.0 + 0.02" in GROUND_CS and "0.002" in GROUND_CS, "seen rule differs from ground_seen"
    assert "DynamicResolutionParams2" in GROUND_CS, "composite uv mapping not inverted"


# ground_blend / ground_albedo: premultiplied moving average, the constant fills the unseen share
def test_blend_and_fallback():
    assert "0.1" in GROUND_CS and "RWTexture2D<float4>" in GROUND_CS, "no moving average into the map"
    assert re.search(r"\(1\.0 - \w+\.a\)", INJECT), "sun bounce does not fill the unseen share with the constant"
    assert "MapOrigin" in INJECT and "GroundMap" in INJECT, "sun bounce does not read the map"


# ground_map_inside: the inject CB carries the gather's origin and whether it ran
def test_map_origin_in_cb():
    cb = GI[GI.index("struct alignas(16) InjectCB"):]
    cb = cb[:cb.index("};")]
    assert "mapOrigin" in cb, "InjectCB lacks the map origin"
    assert "static_assert(sizeof(InjectCB) == 128)" in GI, "InjectCB size not updated"


# the map is bound to the sun pass at t4; zero / constant when the gather did not run
def test_sun_pass_binds_map():
    d = body(GI, "void Dispatch(")
    assert "ground.srv.Get()" in d and "CSSetShaderResources(2, 3," in d, "sun pass does not bind the map at t4"


# cleared with the volume (new place, teleport, debug-term switch), and scrolled like it
def test_map_cleared_with_volume():
    run = body(GI, "void Run()")
    assert "mapClearPending" in run, "volume clear does not reach the map"
    g = body(GI, "void GatherGround(")
    assert "NeedsClear(" in g and "mapClearPending" in g, "gather has no teleport / clear rule"


# setting saved, loaded, in the menu; gather gated on it, on the sun input, and on this frame's run
def test_ground_setting_and_gates():
    assert GI.count('"groundFromScreen"') >= 2, "groundFromScreen not loaded / saved"
    g = body(GI, "void GatherGround(")
    for gate in ("groundFromScreen", "kInputSun", "lastRunFrame"):
        assert gate in g, f"gather not gated on {gate}"
    assert "ground" in body(GI, "std::vector<std::string> DebugLines() const").lower(), "gi query does not report the map"


# compiled with the other passes; compile_test covers it
def test_ground_cs_compiled():
    assert 'CompileCS("ERGI\\\\ERGIGroundCS.hlsl"' in GI, "ground CS not compiled"
    ct = read(ROOT / "tools" / "compile_test.py")
    assert "ERGI/ERGIGroundCS.hlsl" in ct, "compile_test has no ground CS case"


# particles / lit effects: non-directional L0 read, through patch 94
def test_omni_apply():
    assert "float3 ApplyOmni(" in APPLY, "no ApplyOmni"
    assert "a_omni" in VOLUME, "SampleGI has no omni mode"
    for name in ("Particle.hlsl", "Effect.hlsl"):
        s = read(SHADERS / name)
        assert "LsERGIApply::ApplyOmni(" in s and '"LiteShaders/ERGI/ERGIApply.hlsli"' in s, f"{name} does not read the volume"
    assert "Color::EffectLightingScale" in read(SHADERS / "Effect.hlsl")[read(SHADERS / "Effect.hlsl").index("ApplyOmni("):][:120], \
        "Effect GI not scaled like its lights"
    patch = read(ROOT / "tools" / "patches" / "94-er-gi-particles.patch")
    assert "Particle.hlsl" in patch and "Effect.hlsl" in patch, "patch 94 missing a file"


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
