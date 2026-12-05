# NVIDIA Frame Generation (DLSS-G through Streamline, docs/DLSS_FRAMEGEN_DESIGN.md Phase 3) rules self-check.
# What: a plain-Python reference of the rules src/Features/FrameGeneration.cpp, src/FrameGen/*.cpp and src/Reflex.cpp
#   implement (same names; the C++ carries a "// tools/test_framegen_math.py <name>" comment), plus asserts.
# Why: the proxy / DLSS-G glue cannot be unit-run inside the game; this pins the modes, caps, VSync, state machine and
#   VRAM rules the C++ must match. Run: python -I tools/test_framegen_math.py
import sys
import traceback

MODES = ["off", "2x", "3x", "4x", "dynamic"]  # settings index 0..4 (plan Task 4), default "2x"
MULT = {"2x": 2, "3x": 3, "4x": 4}


# ---- reference ----
def offered_modes(max_gen, dynamic_ok):
    """Menu list: fixed multipliers up to numFramesToGenerateMax + 1 (never above 4x), Dynamic only when supported."""
    out = ["off"] + [m for m in ("2x", "3x", "4x") if MULT[m] - 1 <= max_gen]
    return out + ["dynamic"] if dynamic_ok else out


def dlssg_options(mode, max_gen, dynamic_ok):
    """(DLSSGMode, numFramesToGenerate); a mode the GPU / driver cannot do maps to eOff."""
    if mode not in offered_modes(max_gen, dynamic_ok) or mode == "off":
        return ("eOff", 0)
    return ("eDynamic", 0) if mode == "dynamic" else ("eOn", MULT[mode] - 1)


# Streamline's Reflex limiter caps the SHOWN rate while DLSS-G runs, and overshoots it by 16/15 (PresentMon + frame tokens,
# 0.31.1 on 144 Hz 2x: 27778 us -> 38.4 shown / 19.2 real; 13889 us -> 77 shown)
REFLEX_OVERSHOOT = 16 / 15


def frame_limit_us(refresh_hz, mode, divisor=1):
    """Reflex frameLimitUs while DLSS-G runs: shown frames capped at refresh / divisor (divisor 2 = half refresh, every
    shown frame exactly 2 refreshes under fixed-refresh VSync), stretched by the limiter's overshoot; Dynamic and off = 0."""
    if mode not in MULT or refresh_hz <= 0:
        return 0
    return round(1e6 / (refresh_hz / max(1, min(divisor, 4))) * REFLEX_OVERSHOOT)


def sync_interval(fg_running, game_interval, vsync_ok):
    """Real swap chain SyncInterval: forced 1 while frame generation runs and DLSS-G supports app VSync."""
    return 1 if fg_running and vsync_ok else game_interval


def fg_state(mode, proxy_active, plumbing_ran, paused, loading, failed):
    """off (user off / no proxy) > failed > suspended (paused menu / loading) > needs-taa (no plumbing) > running."""
    if mode == "off" or not proxy_active:
        return "off"
    if failed:
        return "failed"
    if paused or loading:
        return "suspended"
    return "running" if plumbing_ran else "needs-taa"


def free_on_transition(prev_mode, new_mode):
    """slFreeResources only when the user picks off; paused menus keep memory (eRetainResourcesWhenOff)."""
    return prev_mode != "off" and new_mode == "off"


def vram_warning(warned, usage, budget, margin=0.05):
    """(warned, log_now): warn above budget, clear below budget * (1 - margin), log only on the rising edge."""
    if budget <= 0:
        return (False, False)
    if usage > budget:
        return (True, not warned)
    return (warned and usage >= budget * (1 - margin), False)


def reflex_mode(dlss_reflex, fg_running):
    """Effective Reflex mode: DLSS-G requires Reflex, so at least 1 (on) while frame generation runs."""
    return max(dlss_reflex, 1) if fg_running else dlss_reflex


def proxy_bytes(w, h):
    """Proxy-owned full-size 4-byte textures: shared backbuffer, 3 real buffers, hudless, depth R32F, MV RG16F."""
    return 7 * 4 * w * h


# ---- tests ----
def test_offered_modes():
    assert offered_modes(5, True) == MODES
    assert offered_modes(1, False) == ["off", "2x"]
    assert offered_modes(3, False) == ["off", "2x", "3x", "4x"]
    assert offered_modes(0, False) == ["off"]


def test_dlssg_options():
    assert dlssg_options("2x", 5, True) == ("eOn", 1)
    assert dlssg_options("4x", 5, True) == ("eOn", 3)
    assert dlssg_options("dynamic", 5, True) == ("eDynamic", 0)
    assert dlssg_options("4x", 1, True) == ("eOff", 0)
    assert dlssg_options("dynamic", 5, False) == ("eOff", 0)
    assert dlssg_options("off", 5, True) == ("eOff", 0)


def test_frame_limit_us():
    # shown frames at the refresh, whatever the multiplier (0.31.2: was refresh / multiplier, which capped shown frames)
    assert [frame_limit_us(144, m) for m in ("2x", "3x", "4x")] == [7407, 7407, 7407]
    assert frame_limit_us(144, "dynamic") == 0 and frame_limit_us(144, "off") == 0
    assert frame_limit_us(0, "2x") == 0  # unknown refresh: no cap


# output pace (0.31.1): 144 Hz half refresh = 72 shown = 36 real at 2x, 24 real at 3x; third = 48 shown
def test_frame_limit_us_output_divisor():
    assert frame_limit_us(144, "2x", 1) == frame_limit_us(144, "2x")
    assert [frame_limit_us(144, m, 2) for m in ("2x", "3x", "4x")] == [14815, 14815, 14815]
    assert frame_limit_us(144, "2x", 3) == 22222
    # measured: 27778 us gave 38.4 shown, so the cap for 72 shown must be 27778 * 38.4 / 72 (within 1 %)
    assert abs(frame_limit_us(144, "2x", 2) - 27778 * 38.4 / 72) / frame_limit_us(144, "2x", 2) < 0.01
    assert frame_limit_us(144, "dynamic", 2) == 0  # the driver paces Dynamic to the refresh
    assert frame_limit_us(144, "2x", 0) == frame_limit_us(144, "2x", 1) and frame_limit_us(144, "2x", 9) == frame_limit_us(144, "2x", 4)


def test_sync_interval():
    assert sync_interval(True, 0, True) == 1 and sync_interval(True, 1, True) == 1
    assert sync_interval(False, 0, True) == 0 and sync_interval(False, 1, True) == 1
    assert sync_interval(True, 0, False) == 0


def test_fg_state():
    assert fg_state("2x", True, True, False, False, False) == "running"
    assert fg_state("off", True, True, False, False, False) == "off"
    assert fg_state("2x", False, True, False, False, False) == "off"       # no proxy (startup switch off / fallback)
    assert fg_state("2x", True, True, False, False, True) == "failed"
    assert fg_state("2x", True, False, False, False, False) == "needs-taa"  # neither DLSS nor ER TAA ran the plumbing
    assert fg_state("2x", True, True, True, False, False) == "suspended"   # paused menu
    assert fg_state("2x", True, True, False, True, False) == "suspended"   # loading screen
    assert fg_state("2x", True, False, True, False, False) == "suspended"  # menus first: plumbing is off in menus


def test_free_on_transition():
    assert free_on_transition("2x", "off") and free_on_transition("dynamic", "off")
    assert not free_on_transition("off", "off") and not free_on_transition("2x", "3x") and not free_on_transition("off", "2x")


def test_vram_warning():
    w, log = vram_warning(False, 10.1, 10.0)
    assert w and log
    w, log = vram_warning(True, 10.2, 10.0)
    assert w and not log                       # still over: no second log line
    w, log = vram_warning(True, 9.9, 10.0)
    assert w and not log                       # 99%: inside the margin, stays warned
    w, log = vram_warning(True, 9.4, 10.0)
    assert not w and not log                   # 94%: cleared
    assert vram_warning(False, 9.9, 0.0) == (False, False)  # no budget known


def test_reflex_mode():
    assert reflex_mode(0, True) == 1 and reflex_mode(2, True) == 2
    assert reflex_mode(0, False) == 0 and reflex_mode(1, False) == 1


def test_proxy_bytes():
    assert proxy_bytes(2560, 1440) == 103_219_200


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
