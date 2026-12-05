# Source-structure checks for review batch C (docs/REVIEW-2026-12-05-features.md: CORE-4, CORE-7, LIGHT-4, LIGHT-5,
# FX-3, ER-12, TERR-6, FX-4) and the deferred batch-A minor (Reverse-Z + failed swap-chain detour). One test per finding.
# Run: python -I tools/test_batch_c.py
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


# CORE-4: the sun / moon pass binds kMAIN depth at VS + PS t17; the first non-sky technique after it must get the default
# t17 back (and VS t17 cleared) instead of keeping it until the next ResetState
def test_core4_sun_depth_restored_after_sky():
    sd = read("SharedData.cpp")
    end = body(sd, "void EndSunGlareDepth()")
    assert "VSSetShaderResources(17" in end and "PSSetShaderResources(17" in end, "t17 not restored"
    assert "g_sunDepthBound = true" in body(sd, "void BindSunGlareVS()"), "the sun bind is not tracked"
    hooks = read("Hooks.cpp")
    # fix review I-1: at BeginTechnique the sky's z-prepass DSV is still bound (OM applies in SetDirtyStates), so an SRV
    # of it set there is nulled by D3D; restore at draw time, after the OM is applied, before Reverse-Z's per-draw swap
    assert "EndSunGlareDepth()" not in body(hooks, "struct BeginTechnique_SetVertexShader"), "restore still at BeginTechnique"
    dirty = body(hooks, "struct BSGraphics_SetDirtyStates")
    assert "EndSunGlareDepth()" in dirty and "Type::Sky" in dirty, "no restore at the first non-sky draw"
    assert dirty.index("EndSunGlareDepth()") < dirty.index("ReverseZ::BeforeDraw("), "restore after Reverse-Z's swap"
    assert "PSGetShaderResources(17" in end, "a bind D3D nulled (DSV conflict) counts as restored"


# CORE-7: PBR pixel-shader objects pinned for the engine grew on every Clear; retired ones are freed once the engine no
# longer points at them
def test_core7_retired_pbr_objects_freed():
    s = read("ShaderCache.cpp")
    rel = body(s, "void ReleaseRetired()")
    assert "use_count()" in rel and "currentPixelShader" in rel, "retired objects are never freed"
    assert "ReleaseRetired()" in body(s, "void PrewarmStep()"), "nothing calls the release"


# LIGHT-4: HiZ must decide reversed depth from the view's identity (a converted engine target), never from the format
def test_light4_hiz_reverse_by_identity():
    s = read("Features/HiZOcclusion.cpp")
    line = next(l for l in s.splitlines() if "const bool wantReverse" in l)
    assert "IsReversedView(" in line and "Format" not in line, "HiZ still decides reversed depth from the format"
    assert "bool IsReversedView(" in read("Features/ReverseZ.h"), "no identity query in ReverseZ"


# LIGHT-5: HiZ Collect (engine cull threads) and Consolidate / ClearThreadLists (render thread) share each list
def test_light5_hiz_lists_locked():
    s = read("Features/HiZOcclusion.cpp")
    col = body(s, "void Collect(RE::BSGeometry* a_geo)")
    assert re.search(r"lock_guard\s+\w+\(\s*list->lock\s*\)", col), "Collect pushes without the list's lock"
    for sig in ("void ClearThreadLists()", "std::vector<GeoRef> Consolidate()"):
        assert "l->lock" in body(s, sig), f"{sig} touches a list without its lock"


# FX-3: a generation change must not reset a replica that is still compiling (second compile racing r.cs)
def test_fx3_vl_no_reset_while_compiling():
    s = read("Features/VolumetricLighting.cpp")
    fb = body(s, "void FrameBoundary() override")
    assert "r.state != 1" in fb and "r.generation" in fb, "replicas still compiling are reset"


# ER-12: the detail-map binding shortcut must check what is actually bound at t23 / b8
def test_er12_detail_binding_checks_slots():
    s = read("Features/ERDetailMaps.cpp")
    assert "PSGetShaderResources(kTextureSlot" in s and "PSGetConstantBuffers(kPerDrawSlot" in s, "bound slots not checked"


# TERR-6: engine INI values a feature changed go back when the feature (option) is turned off
def test_terr6_ini_restored():
    tb = body(read("Features/TerrainBlending.cpp"), "void FrameBoundary() override")
    assert "landFadeChanged" in tb, "bEnableLandFade change not tracked"
    assert "data.b = true" in body(read("Features/TerrainBlending.cpp"), "void RestoreLandFade()"), "bEnableLandFade never restored"
    em = read("Features/ExtendedMaterials.cpp")
    assert "landSpecularChanged" in body(em, "void RestoreLandSpecular()") and "data.b = false" in body(em, "void RestoreLandSpecular()"), "bLandSpecular never restored"
    # fix review M-1 / M-2: restore whenever the chain is not running (replacement / Lighting class off, SSGI failed), and
    # when the feature itself failed (FailedFrameBoundary replaces FrameBoundary)
    tbs = read("Features/TerrainBlending.cpp")
    assert re.search(r"if \(!running\)\s*RestoreLandFade\(\);", tb), "land fade restore keyed on the switch only"
    assert "RestoreLandFade();" in body(tbs, "void FailedFrameBoundary() override"), "failed Terrain Blending keeps land fade off"
    assert "RestoreLandSpecular();" in body(em, "void FailedFrameBoundary() override"), "failed Extended Materials keeps bLandSpecular on"


# FX-4: no parent cell (main menu backdrop, loads): Sky Sync is inactive, not steering the light while saying idle
def test_fx4_skysync_inactive_without_cell():
    s = read("Features/SkySync.cpp")
    i = s.index("active = true;")
    seg = s[s.rfind("if (", 0, i):i]
    assert "!cell" in seg, "no parent cell still counts as active"


# batch-A deferred minor: depth targets already converted when init stops (CORE-2) -> Reverse-Z steps back to vanilla
def test_reversez_abandoned_when_init_stops():
    s = read("Hooks.cpp")
    i = s.index("if (!present || !resize)")
    assert "ReverseZ::Abandon(" in s[i:s.index("return;", i)], "Reverse-Z stays active with no per-draw fix-up"
    ab = body(read("Features/ReverseZ.cpp"), "void Abandon(")
    assert "g_active = false" in ab, "Abandon does not turn it off"
    assert "g_latched = false" in ab, "a later BSShaderRenderTargets::Create would convert the targets again (review M-3)"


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
