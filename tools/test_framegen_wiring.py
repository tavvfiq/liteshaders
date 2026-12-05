# Source-structure checks for the frame-generation glue that cannot run outside the game (plan
# docs/superpowers/plans/2026-12-05-dlss-phase3-framegen.md, Tasks 4-6): each test pins one ordering or guard.
# Run: python -I tools/test_framegen_wiring.py
import pathlib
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
    p = SRC / rel
    return p.read_text(encoding="utf-8") if p.exists() else ""


FG = read("Features/FrameGeneration.cpp")
MAIN = read("main.cpp")
TAA = read("Features/ERTemporalAA.cpp")
REFLEX = read("Reflex.cpp")
DLSS = read("Features/DLSS.cpp")
PROXY = read("FrameGen/Proxy.cpp")


def test_iat_hook_only_when_enabled():
    # the IAT patch must never install while the feature is off (startup switch, off by default)
    b = body(FG, "void NvFrameGen::InstallStartupHook()")
    assert "PatchIAT" in b, "InstallStartupHook does not patch the IAT"
    assert b.index("enabled") < b.index("PatchIAT"), "enabled is not checked before PatchIAT"
    assert "return" in b[b.index("enabled"):b.index("PatchIAT")], "no early return when disabled"


def test_hook_falls_back_to_original():
    # every non-proxy path (windowed off, wrong vendor, DLSS-G unsupported, Proxy::Create failure) calls the original
    b = body(FG, "HRESULT WINAPI HookCreateDeviceAndSwapChain(")
    assert b.count("CallOriginal(") >= 2, "hook does not call the saved original on fallback paths"
    assert "Proxy::Create(" in b and b.index("Proxy::Create(") < b.rindex("CallOriginal("), "no original call after a Create failure"


def test_startup_hook_after_loadall():
    # settings must be loaded before the hook decides whether it is enabled
    b = body(MAIN, "SKSEPluginLoad(")
    assert "NvFrameGen::InstallStartupHook()" in b, "InstallStartupHook not called from SKSEPluginLoad"
    assert b.index("Feature::LoadAll()") < b.index("NvFrameGen::InstallStartupHook()"), "hook installed before settings load"


def test_inputs_captured_before_hud():
    # the hudless copy must happen at interface start, before the engine draws the HUD (the original call)
    b = body(TAA, "void MenuManagerDrawInterfaceStart::thunk(")
    assert "g_interfaceStart" in b, "ER TAA interface start does not call the frame-generation callback"
    assert b.index("g_interfaceStart") < b.index("func(a1)"), "callback runs after the original (HUD already drawn)"
    cap = body(FG, "void CaptureInputs()")
    assert "CopyResource(" in cap, "capture does not copy the frame"


def test_inputs_follow_resize():
    # the shared inputs are sized like the backbuffer: a resize drops them so the next capture recreates them
    assert "DropInputs()" in body(FG, "void OnResize() override"), "OnResize keeps stale inputs"
    d = body(FG, "void DropInputs()")
    for name in ("hudless", "depth", "motion"):
        assert name in d, f"DropInputs does not drop {name}"


def test_vsync_rule_applied():
    # tools/test_framegen_math.py sync_interval: forced 1 only while running and DLSS-G supports app VSync
    b = body(FG, "void OnPresent(")
    assert b.count("a_syncInterval =") == 1, "sync interval written more than once"
    i = b.index("a_syncInterval = 1")
    guard = b[max(0, i - 160):i]
    assert "running" in guard and "vsyncOk" in guard, "sync interval forced without the running && vsyncOk guard"


def test_free_only_on_user_off():
    # tools/test_framegen_math.py free_on_transition: paused menus keep DLSS-G memory (eRetainResourcesWhenOff)
    assert FG.count("DLSSG::Free()") == 1, "DLSSG::Free called from more than one place"
    i = FG.index("DLSSG::Free()")
    assert "FreeOnTransition(" in FG[max(0, i - 200):i], "Free not guarded by FreeOnTransition"


def test_sl_backend_when_proxy():
    # DLSS-G needs Reflex from Streamline itself: under the proxy the backend is SL, NVAPI otherwise (Phase 1 path)
    b = body(REFLEX, "void Init(")
    assert "Proxy::Active()" in b, "Init does not pick the backend from Proxy::Active()"
    assert "slReflexSetOptions(" in REFLEX and "slReflexSleep(" in REFLEX and "slPCLSetMarker(" in REFLEX, "SL backend calls missing"


def test_request_max():
    # DLSS and frame generation each request a mode; the effective one is reflex_mode (max, >= 1 while generating)
    assert "Reflex::Request(" in DLSS and "Reflex::Request(" in FG, "a feature does not use Reflex::Request"
    for name, text in (("DLSS.cpp", DLSS), ("FrameGeneration.cpp", FG), ("Reflex.cpp", REFLEX)):
        assert "SetMode(" not in text, f"{name} still calls SetMode"


# output pace (0.31.1): the divisor setting reaches the cap, is saved, and is clamped
def test_output_divisor_setting():
    assert "FrameLimitUs(refreshHz, generating ? mode : 0, settings.outputDivisor)" in FG, "divisor not passed to the cap"
    assert '"outputDivisor"' in FG and FG.count('"outputDivisor"') >= 2, "divisor not loaded / saved"
    assert "std::clamp(settings.outputDivisor, 1, 4)" in FG, "divisor not clamped"
    assert "a_divisor" in FG[FG.index("std::uint32_t FrameLimitUs("):FG.index("std::uint32_t FrameLimitUs(") + 400], "C++ rule lacks the divisor"


# 0.31.2: Streamline caps the SHOWN rate while DLSS-G runs (measured), so the C++ rule must not divide by the multiplier
def test_frame_limit_caps_shown_frames():
    i = FG.index("std::uint32_t FrameLimitUs(")
    rule = FG[i:FG.index("\n\t}", i)]
    assert "(a_mode + 1)" not in rule, "cap still divided by the multiplier (capped shown frames at refresh / multiplier)"
    assert "kReflexOvershoot" in rule and "16.0 / 15.0" in FG, "limiter overshoot not compensated"

def test_frame_limit_from_rule():
    # tools/test_framegen_math.py frame_limit_us feeds the Reflex frame cap
    assert "Reflex::SetFrameLimitUs(FrameLimitUs(" in FG, "frame cap not taken from FrameLimitUs"


def test_vram_estimate_not_per_frame():
    # eRequestVRAMEstimate is expensive (DLSS-G guide): only on enable / mode change / resize, never every frame
    assert FG.count("Query(true)") == 1, "VRAM estimate queried from more than one place"
    assert "Query(true)" in body(FG, "void RefreshEstimate()"), "estimate not inside RefreshEstimate"
    calls = [i for i in range(len(FG)) if FG.startswith("RefreshEstimate()", i) and not FG.startswith("void ", i - 5)]
    assert calls, "RefreshEstimate never called"
    for i in calls:
        assert "estimatePending" in FG[max(0, i - 120):i], "RefreshEstimate called without the estimatePending guard"
    for site in ("void OnResize() override",):
        assert "estimatePending = true" in body(FG, site), f"{site} does not ask for a new estimate"


def test_warning_never_changes_settings():
    # measure and warn only (user decision): the VRAM check must not turn anything off
    b = body(FG, "void CheckVram()")
    assert "VramWarning(" in b, "CheckVram does not use the vram_warning rule"
    assert "settings." not in b and "enabled" not in b and "SetOptions(" not in b, "VRAM warning changes settings"


# ---- final review fixes (0.30.0 whole-branch review) ----
def test_reflex_on_while_mode_on():
    # review I1: Reflex off in a paused menu made the first resumed frame report "Reflex not running"
    b = body(FG, "void FrameBoundary() override")
    assert "Reflex::Request(Reflex::kFrameGen, generating" not in b, "Reflex requested only while generating"
    assert "Reflex::Request(Reflex::kFrameGen, mode" in b, "Reflex not requested from the chosen mode"


def test_bad_status_needs_sustained_run():
    # review I1: a transient DLSS-G status must not fail the feature; the count restarts outside running
    b = body(FG, "void FrameBoundary() override")
    assert "badFrames = 0" in b, "badFrames not reset outside running"
    import re
    m = re.search(r"kBadStatusFrames\s*=\s*(\d+)", FG)
    assert m and int(m.group(1)) >= 60, "fail threshold missing or below 60 frames"
    assert "badFrames >= kBadStatusFrames" in b, "threshold constant not used"


def test_state_changes_logged():
    # build rule: every key state change in the log
    b = body(FG, "void FrameBoundary() override")
    assert "loggedState" in b and "kStateText" in b and "logger::info" in b, "state changes not logged"


def test_depth_srv_unbinds_om():
    # review: kMAIN may still be bound as the depth target; D3D11 then nulls the depth SRV (zero depth to DLSS-G)
    b = body(FG, "void CaptureInputs()")
    assert "OMSetRenderTargets(0, nullptr, nullptr)" in b, "OM not unbound before reading depth"
    assert b.index("OMSetRenderTargets(0, nullptr, nullptr)") < b.index("CSSetShaderResources(0, 1, &depthSrv)"), "unbind after the SRV bind"


def test_present_without_backbuffer_safe():
    # review minor 1 (crash): a failed resize leaves no shared backbuffer; Present must not record on null
    b = body(PROXY, "HRESULT SwapChainProxy::Present(")
    assert "!g->shared12" in b and b.index("!g->shared12") < b.index("CopyResource("), "Present copies from a null backbuffer"


def test_capture_misses_named():
    # 0.30.1 in game: state stuck at needs-taa with ER TAA + DLSS running and nothing in the log saying why
    b = body(FG, "void CaptureInputs()")
    returns = b.count("return;")
    assert returns >= 5 and b.count("captureMiss =") >= returns, "a CaptureInputs exit does not name its reason"
    fb = body(FG, "void FrameBoundary() override")
    assert "captureMiss" in fb and "loggedMiss" in fb, "capture miss reason not logged from FrameBoundary"
    assert "captureMiss" in body(FG, "std::vector<std::string> StateLines() const"), "fg query does not show the miss reason"


def test_framebuffer_texture_from_rtv():
    # 0.30.2 in game: "engine kFRAMEBUFFER has no texture" every frame under the proxy (the engine keeps only the RTV
    # it made from GetBuffer), so the hudless copy never ran and frame generation never started
    b = body(read("D3D.cpp"), "Target GetTarget(")
    assert "GetResource(" in b, "GetTarget does not recover a missing texture from the RTV"


def test_one_token_per_present():
    # 0.30.3 in game: ~6% of frames "constants for frame N not found, using N-1" + missing tags + out-of-order presents:
    # a token per input poll drifts from presents when the poll runs twice or not at all in a frame (Bottled: one per frame)
    dl = read("FrameGen/DLSSG.cpp")
    assert "g_presentedSinceToken" in body(dl, "const sl::FrameToken* NewFrame("), "NewFrame advances on every call"
    assert "FrameGen::DLSSG::Presented()" in body(FG, "void OnPresent("), "present not reported to DLSSG"
    assert "FrameGen::DLSSG::NewFrame(" in body(FG, "void CaptureInputs()"), "capture does not ensure a fresh token"
    assert "fresh" in body(REFLEX, "void Sleep()"), "Reflex sleeps on a reused token"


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
