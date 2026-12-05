# Source-structure checks for review batch A (docs/REVIEW-2026-12-05-features.md: ER-7, ER-8, ER-9, ER-10, CORE-2,
# CORE-6, FX-7, TERR-9) and FX-1(a) + FX-5 (Bottled's ISWaterBlend replica + history clear). Each test pins one finding.
# Run: python -I tools/test_batch_a.py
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


# ER-9: values typed into the ER Tonemap menu (Ctrl+click) bypass the LoadSettings clamps: gamma 0 = white, < 0 = NaN
def test_er9_tonemap_sanitized_after_menu_edits():
    s = read("Features/ERTonemap.cpp")
    san = body(s, "void Sanitize() override")
    assert "sourceGamma" in san and "displayGamma" in san, "ER Tonemap has no Sanitize with the gamma clamps"
    assert "Sanitize();" in body(s, "void DrawSettings() override"), "menu edits are not sanitized"
    # fix review: a typed nan passes std::clamp; exposureComp 200 -> exp2 inf -> NaN
    assert "isfinite" in san and "exposureComp" in san, "non-finite / huge typed values still reach the shader"


# ER-8: a stale camera snapshot must hand the frame to vanilla TAA (false), not skip the resolve (true = raw jitter)
def test_er8_stale_camera_lets_vanilla_taa_resolve():
    r = body(read("Features/ERTemporalAA.cpp"), "bool Resolve()")
    assert re.search(r"CameraAge\(\) > SharedData::kMaxPostCameraAge\)\s*\n\s*return false;", r), "stale camera still ships a raw jittered frame"


# ER-7: a camera cut (1st/3rd person toggle, kill cam, teleport without a load screen) must drop the TAA history
def test_er7_camera_cut_resets_taa_history():
    s = read("Features/ERTemporalAA.cpp")
    assert "WorldRootCamera()" in body(s, "bool CameraCut()"), "no camera-cut test on the main camera"
    assert "CameraCut()" in body(s, "bool Resolve()"), "Resolve does not check for camera cuts"
    assert "currentState" in body(s, "bool CameraCut()"), "a 1st / 3rd person switch at close zoom can stay under the distance threshold"


# ER-10: ER fog volumes (44-124 MB) stay resident after the feature is turned off
def test_er10_fog_volumes_dropped_when_off():
    fb = body(read("Features/ERVolumetricFog.cpp"), "void FrameBoundary() override")
    assert "(!enabled || failed)" in fb and "dims = {}" in fb, "ER fog keeps its volumes when disabled or failed"


# CORE-2: without the Present / ResizeBuffers detours nothing per-frame runs; replacement must stay off
def test_core2_failed_swapchain_hooks_keep_plugin_inactive():
    s = read("Hooks.cpp")
    i = s.index("const bool resize = hook::detour_vfunc<13, SwapChain_ResizeBuffers>")
    seg = s[i:s.index("g_ready = true;", i)]
    resize = body(s, "struct SwapChain_ResizeBuffers")
    assert "!g_ready" in resize[:resize.index("Menu::OnResizeBegin")], "ResizeBuffers runs feature resizes after init stopped"
    present = body(s, "struct SwapChain_Present")
    assert "!g_ready" in present[:present.index("Menu::Render")], "Present runs the per-frame steps after init stopped"
    assert re.search(r"if \(!present \|\| !resize\)\s*\{.*?logger::critical.*?return;", seg, re.S), "a failed swap-chain detour still sets g_ready"


# CORE-6: a truncated or corrupt cache blob must not become a permanent failure; a failed write must not be renamed in
def test_core6_cache_blob_validated_and_write_checked():
    s = read("ShaderCompiler.cpp")
    store = body(s, "void StoreCached(")
    assert "out.good()" in store or "!out" in store, "StoreCached renames without checking the write"
    comp = body(s, "ComPtr<ID3DBlob> Compile(const Request& a_request, std::string* a_errors)")
    assert "ValidBlob(" in comp, "cached bytes are used without a container check"
    v = body(s, "bool ValidBlob(")
    assert '"DXBC"' in v, "the container check does not test the DXBC magic"


# FX-7: HeatHaze's VS buffer references must be restored and released even when ShadersReady throws
def test_fx7_heathaze_vs_buffers_released_on_throw():
    s = read("Features/HeatHaze.cpp")
    assert "~VsRestore()" in s, "vsSaved is released by a manual loop the ShadersReady exception skips"
    assert "for (auto* b : vsSaved)" not in s, "the manual release loop is still there"


# TERR-9: SnowCover::Bind's early return must clear its per-draw ExtraFlags, or the previous draw's bits leak
def test_terr9_snowcover_early_return_clears_flags():
    b = body(read("Features/SnowCover.cpp"), "void Bind(RE::BSRenderPass* a_pass)")
    early = b[:b.index("return;")]
    assert "&= ~(kNoSnow" in early, "early return leaves stale snow bits"


# FX-1(a): Bottled's ISWaterBlend replica (premultiplied coverage history in the RGBA16F water targets) plus Bottled's
# clear of the history target before each ISWaterBlend render (discarded non-water pixels keep stale coverage otherwise)
def test_fx1_iswaterblend_replica_and_history_clear():
    iss = read("ImageSpaceShaders.cpp")
    assert '"ISWaterBlend"' in iss, "ISWaterBlend is not in the replica list"
    d = read("Deferred.cpp")
    assert "VTABLE_BSImagespaceShaderISWaterBlend[3]" in d and "write_vfunc(0x1" in d, "no ISWaterBlend Render hook"
    thunk = body(d, "static void thunk(void* a_shader")
    assert "ClearRenderTargetView" in thunk, "the Render hook does not clear the history"
    # fix review: clear only the water history slots, and only while the replica (not vanilla) draws
    assert "RTS::kWATER_1" in thunk and "RTS::kWATER_2" in thunk, "the clear target is not limited to the water history"
    assert "ImageSpaceShaders::ReplicaActive(" in thunk, "the history is cleared under the vanilla ISWaterBlend too"
    assert "kWATER_2" in body(d, "bool WaterHistoryOurs()"), "only kWATER_1 is checked"
    assert "Deferred::InstallWaterBlendHook()" in read("Hooks.cpp"), "the Render hook is never installed"
    assert "WaterHistoryOurs()" in body(iss, "bool Wanted("), "the replica is not gated on our history targets"
    ct = (SRC.parent / "tools" / "compile_test.py").read_text(encoding="utf-8")
    assert '"ISWaterBlend.hlsl"' in ct, "the replica has no compile test case"


# FX-5: the freshly made RGBA16F water-history targets start undefined; clear them once at creation
def test_fx5_water_history_cleared_at_creation():
    assert "ClearRenderTargetView" in body(read("Deferred.cpp"), "void EnsureWaterTargets()"), "new water targets not initialised"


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
