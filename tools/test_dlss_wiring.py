# Source-structure checks for the DLSS / ER TAA glue that cannot run outside the game (0.29.0 whole-branch review):
# each test pins one ordering or guard the review found missing. Run: python -I tools/test_dlss_wiring.py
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


DLSS = (SRC / "Features" / "DLSS.cpp").read_text(encoding="utf-8")
TAA = (SRC / "Features" / "ERTemporalAA.cpp").read_text(encoding="utf-8")
HOST = (SRC / "TemporalHost.h").read_text(encoding="utf-8")


def test_create_inside_state_backup():
    # review I2: NGX feature creation binds D3D11 state too; it must run under the backups
    b = body(DLSS, "bool NvidiaDLSS::Resolve(")
    assert b.index("D3D::StateBackup") < b.index("Recreate("), "Recreate runs before the state backup"


def test_dlss_reports_missing_plumbing():
    # review I1: DLSS must not sit at "ready" while ER TAA's plumbing cannot run
    assert re.search(r"bool\s+Available\(\)", HOST), "TemporalHost::Available() not declared"
    assert "TemporalHost::Available()" in body(DLSS, "void FrameBoundary() override"), "DLSS FrameBoundary ignores Available()"


def test_unresolved_frame_keeps_vanilla_taa():
    # review I4: when nothing resolved, the vanilla TAA resolve must not be switched off
    b = body(TAA, "void Main_PostProcessing::thunk(")
    assert re.search(r"if\s*\(\s*resolved\s*\)\s*\n?\s*SetTemporal\(false\)", b), "SetTemporal(false) not guarded by resolved"


def test_dlss_drives_halton_jitter():
    # review I3: while DLSS owns the resolve, the jitter is the spec's Halton sequence (phase_count, 8 at native)
    b = body(TAA, "void Main_UpdateJitter::thunk(")
    assert "JitterOffset(" in b and "a_state->projectionPosScaleX =" in b, "engine jitter not replaced for the resolver"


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
