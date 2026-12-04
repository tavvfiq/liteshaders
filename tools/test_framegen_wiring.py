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
