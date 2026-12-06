# Checks for the ER GI Volume bounce in the deferred composite (0.33.0, docs/superpowers/plans/2026-12-06-er-gi-composite.md).
# What: pixels written in the deferred pass get the bounce once per pixel in DeferredCompositeCS (variant LS_ER_GI,
# volumes at CS t30-t35, ER AO at t36) instead of in the Lighting / RunGrass PS; the PS skip it while the composite owns
# it (LiteParams GIParams.w bit 4). With SSGI the two combine by CombineIL (SSGI replaces the volume where it has data).
# Run: python -I tools/test_er_gi_composite.py
import pathlib
import sys
import traceback

ROOT = pathlib.Path(__file__).resolve().parent.parent
SRC = ROOT / "src"
SHADERS = ROOT / "package" / "Shaders"
TOOLS = ROOT / "tools"


def read(p):
    return p.read_text(encoding="utf-8") if p.exists() else ""


def combine_il(gi, ssgi):
    """Reference for LsERGIComposite::CombineIL (linear rgb tuples)."""
    lum = lambda c: 0.2126 * c[0] + 0.7152 * c[1] + 0.0722 * c[2]
    w = min(max(lum(ssgi) / max(lum(gi), 1e-6), 0.0), 1.0)
    return tuple(g + (s - g) * w for g, s in zip(gi, ssgi))


def test_combine_il():
    assert combine_il((0.2, 0.2, 0.2), (0.0, 0.0, 0.0)) == (0.2, 0.2, 0.2)  # no SSGI data: volume
    assert combine_il((0.2, 0.2, 0.2), (0.5, 0.4, 0.3)) == (0.5, 0.4, 0.3)  # SSGI brighter: SSGI only
    assert combine_il((0.0, 0.0, 0.0), (0.1, 0.1, 0.1)) == (0.1, 0.1, 0.1)
    r = combine_il((0.4, 0.4, 0.4), (0.1, 0.1, 0.1))  # never the sum
    assert 0.1 < r[0] < 0.4


def test_composite_include_and_registers():
    inc = read(SHADERS / "LiteShaders" / "ERGI" / "ERGIComposite.hlsli")
    for t in range(30, 37):
        assert f"register(t{t})" in inc, f"t{t} missing"
    assert "float3 CombineIL(" in inc and "bool Owns()" in inc and "float AOAt(" in inc
    cs = read(SHADERS / "DeferredCompositeCS.hlsl")
    assert '#	include "LiteShaders/ERGI/ERGIComposite.hlsli"' in cs
    assert cs.count("LsERGIComposite::Sample(") == 1, "one sample per pixel"
    assert "LsERGIComposite::CombineIL(" in cs, "SSGI branch must replace, not add"
    assert "LsERGIComposite::Owns()" in cs


def test_compile_sets_cover_er_gi():
    ct = read(TOOLS / "compile_test.py")
    i = ct.index('"DeferredCompositeCS.hlsl":')
    assert "LS_ER_GI" in ct[i:i + 2500]


def test_cpp_variant_and_bindings():
    d = read(SRC / "Deferred.cpp")
    assert "bool          erGI = false;" in d and 'emplace_back("LS_ER_GI", "")' in d
    assert "kERGICompositeSlot = 30" in d and "kERAOCompositeSlot = 36" in d
    assert d.count("kERGICompositeSlot") >= 3, "constant, bind, unbind"
    assert d.count("kERAOCompositeSlot") >= 3, "constant, bind, unbind"
    assert "bool CompositeAppliesGI()" in d and "bool CompositeAppliesGI();" in read(SRC / "Deferred.h")
    sd = read(SRC / "SharedData.h")
    assert "ERGIViews();" in sd and "ERAOView();" in sd


def test_ownership_bit():
    g = read(SRC / "Features" / "ERGIVolume.cpp")
    assert "bool ERGIVolume_CompositeWanted()" in g
    i = g.index("void PushParams(bool a_active)")
    body = g[i:i + 1500]
    assert "Deferred::CompositeAppliesGI()" in body and "s.debugView == 0" in body and "4u" in body


def test_ps_skip_when_composite_owns():
    a = read(SHADERS / "LiteShaders" / "ERGI" / "ERGIApply.hlsli")
    assert "bool CompositeOwns()" in a
    l = read(SHADERS / "Lighting.hlsl")
    i = l.index("// ER GI Volume: one bounce")
    assert "defined(DEFERRED)" in l[i:i + 1200] and "LsERGIApply::CompositeOwns()" in l[i:i + 1200]
    g = read(SHADERS / "RunGrass.hlsl")
    assert g.count("LsERGIApply::CompositeOwns()") >= 2, "PBR grass + normal grass"


def test_grass_writes_occlusion_for_composite():
    # review 0.33.0 #1: ALBEDO carries the occlusion (Lighting's albedo carries vertex AO the same way); MASKS2 keeps
    # vertex AO so the SSGI division is unchanged
    g = read(SHADERS / "RunGrass.hlsl")
    assert "psout.Albedo = float4(albedo * erGrassOcclusion, 1);" in g
    assert "psout.Masks2 = float4(1.0 - erGrassOcclusion" not in g


def test_bounce_not_occluded_by_vertex_ao_twice():
    # review #1: the albedo already holds vertexColor (vertex AO), so the bounce must not read MASKS2.x
    cs = read(SHADERS / "DeferredCompositeCS.hlsl")
    i = cs.index("lsGIOcc = ", cs.index("lsGIAlbedo = LsERGIComposite::Sample("))  # the assignment, not the declaration
    assert "Masks2Texture" not in cs[i:cs.index(";", i)]


def test_er_ao_surface_match():
    # review #2: ER AO comes from the pre-opaque depth copy; a pixel that is not that surface reads AO 1 (as LsERAO::Get)
    inc = read(SHADERS / "LiteShaders" / "ERGI" / "ERGIComposite.hlsli")
    i = inc.index("float AOAt(")
    body = inc[i:inc.index("// SSGI replaces", i)]
    assert "a_depth" in body and "SharedData::GetScreenDepth(" in body and "LiteParams::ERAO.z" in body
    assert "sceneDepth > 0.0" in body


def test_plain_add_in_scene_space():
    # review #3: without SSGI the PS added the bounce in scene space; the composite adds it there too (identity under LL)
    cs = read(SHADERS / "DeferredCompositeCS.hlsl")
    i = cs.index("ER GI without SSGI")
    blk = cs[i:i + 1600]
    assert "ColorManagement::LinearToScene(linDiffuseColor)" in blk
    assert "linDiffuseColor = ColorManagement::SceneToLinear(" in blk


def test_ambient_replace_uses_occluded_bounce():
    # review #4: the PS compared gi * ao with the (occluded) ambient
    cs = read(SHADERS / "DeferredCompositeCS.hlsl")
    assert cs.count("AmbientScale(lsGIAlbedo * lsGIOcc,") == 2
    assert "AmbientScale(lsGIAlbedo," not in cs


def test_patch_recorded():
    p = read(ROOT / "tools" / "patches" / "97-er-gi-composite.patch")
    for f in ("DeferredCompositeCS.hlsl", "Lighting.hlsl", "RunGrass.hlsl"):
        assert f in p, f
    assert "CompositeOwns" in p and "LsERGIComposite" in p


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
