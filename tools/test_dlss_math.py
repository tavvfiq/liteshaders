# DLSS (NGX on D3D11) math and rules self-check (docs/DLSS_FRAMEGEN_DESIGN.md, plan 2026-12-04-dlss-phase1 Task 4).
# What: a plain-Python reference of the rules src/Features/DLSS.cpp and src/Reflex.cpp implement (same names), plus asserts.
# Why: the plugin cannot be unit-run outside the game; this pins the conversions, flags and state rules the C++ must match.
#   python -I tools/test_dlss_math.py
import sys
import traceback

# ---- NGX constants (third_party/nvidia/dlss/include/nvsdk_ngx_defs.h, DLSS SDK 310.9.16) ----
FLAG_IS_HDR, FLAG_MV_LOW_RES, FLAG_DEPTH_INVERTED, FLAG_AUTO_EXPOSURE = 1 << 0, 1 << 1, 1 << 3, 1 << 6
NGX_FAIL = 0xBAD00000
PRESETS = (0, 10, 11, 12, 13)  # Default, J, K, L, M (NVSDK_NGX_DLSS_Hint_Render_Preset_*)
REFLEX_OFF, REFLEX_ON, REFLEX_BOOST = 0, 1, 2


# ---- reference ----
def jitter_px(pos_scale_x, pos_scale_y, w, h):
    """Engine projectionPosScale (clip units) -> NGX jitter in render pixels; x is mirrored."""
    return (-pos_scale_x * w / 2, pos_scale_y * h / 2)


def phase_count(render_w, display_w):
    """Jitter sequence length: 8 at native, scaled by the pixel-area ratio when upscaling."""
    return round(8 * (display_w / render_w) ** 2)


def halton(index, base):
    f, r = 1.0, 0.0
    while index > 0:
        f /= base
        r += f * (index % base)
        index //= base
    return r


def jitter_offset(index, phases):
    """Bottled GetJitterOffset: Halton(2,3) at (index % phases) + 1, centred on 0 (render pixels)."""
    i = index % phases + 1
    return (halton(i, 2) - 0.5, halton(i, 3) - 0.5)


def mv_scale(w, h):
    """InMVScaleX/Y: engine motion vectors are UV deltas, NGX wants render pixels."""
    return (w, h)


def create_flags(reverse_z):
    flags = FLAG_IS_HDR | FLAG_MV_LOW_RES | FLAG_AUTO_EXPOSURE
    return flags | FLAG_DEPTH_INVERTED if reverse_z else flags


def needs_recreate(old, new):
    return any(old[k] != new[k] for k in ("width", "height", "flags", "preset", "quality"))


def reset_rule(was_loading, loading, camera_cut):
    """History reset on the first frame after a loading screen, or on a camera cut."""
    return camera_cut or (was_loading and not loading)


def resolver_choice(taa_enabled, dlss_ready):
    if not taa_enabled:
        return "none"
    return "dlss" if dlss_ready else "taa"


FAILURES = {1: "DLSS not supported on this GPU / driver", 2: "graphics platform error (see log)",
            4: "DLSS DLL not found (Shaders/LiteShaders/NVIDIA/nvngx_dlss.dll)", 5: "invalid parameter (see log)",
            7: "NGX not initialized", 11: "DLSS feature failed to initialize (see log)",
            12: "NVIDIA driver too old for this DLSS version", 13: "out of GPU memory"}


def failure_status(ngx_result):
    if ngx_result & 0xFFF00000 != NGX_FAIL:
        return "ok"
    return FAILURES.get(ngx_result & 0xFFFFF, f"NGX error 0x{ngx_result:08X}")


def sanitize(settings):
    return {"modelPreset": settings["modelPreset"] if settings["modelPreset"] in PRESETS else 0,
            "reflex": settings["reflex"] if settings["reflex"] in (REFLEX_OFF, REFLEX_ON, REFLEX_BOOST) else REFLEX_OFF,
            "debugView": min(max(settings["debugView"], 0), 2)}


# ---- tests ----
def test_jitter_px():
    # engine projection offset is in clip units (2 per screen width), x mirrored (Bottled Upscaling.cpp:1087-1089)
    assert jitter_px(0.001, 0.002, 1920, 1080) == (-0.96, 1.08)
    assert jitter_px(0.0, 0.0, 1920, 1080) == (0.0, 0.0)
    x, y = jitter_px(-0.5 / 960, 0.5 / 540, 1920, 1080)  # half a pixel each way stays half a pixel
    assert abs(x - 0.5) < 1e-9 and abs(y - 0.5) < 1e-9
    assert mv_scale(1920, 1080) == (1920, 1080)  # engine MVs are UV deltas, NGX wants render pixels


def test_jitter_sequence():
    # Bottled GetJitterOffset (Upscaling.cpp:1033-1036): Halton(2,3) at (index % phases) + 1, centred on 0
    assert jitter_offset(0, 8) == (0.0, 1 / 3 - 0.5)
    assert jitter_offset(1, 8) == (-0.25, 2 / 3 - 0.5)
    assert jitter_offset(8, 8) == jitter_offset(0, 8)  # wraps at the phase count
    seq = [jitter_offset(i, 8) for i in range(8)]
    assert len(set(seq)) == 8 and all(-0.5 <= x < 0.5 and -0.5 <= y < 0.5 for x, y in seq)
    # written into the engine as projectionPosScale (Upscaling.cpp:1080-1082), read back by jitter_px unchanged
    w, h = 1920, 1080
    for jx, jy in seq:
        x, y = jitter_px(-2 * jx / w, 2 * jy / h, w, h)
        assert abs(x - jx) < 1e-9 and abs(y - jy) < 1e-9


def test_phase_count():
    assert phase_count(1920, 1920) == 8
    assert phase_count(1280, 1920) == 18
    assert phase_count(960, 1920) == 32


def test_create_flags():
    assert create_flags(False) == FLAG_IS_HDR | FLAG_MV_LOW_RES | FLAG_AUTO_EXPOSURE == 0x43
    assert create_flags(True) == 0x4B


def test_needs_recreate():
    base = {"width": 1920, "height": 1080, "flags": 0x4B, "preset": 11, "quality": 5}
    assert not needs_recreate(base, dict(base))
    for k, v in (("width", 2560), ("height", 1440), ("flags", 0x43), ("preset", 10), ("quality", 1)):
        assert needs_recreate(base, {**base, k: v}), k


def test_reset_rule():
    assert reset_rule(True, False, False)       # first frame after a loading screen
    assert reset_rule(False, False, True)       # camera cut (teleport, view switch)
    assert not reset_rule(False, False, False)
    assert not reset_rule(True, True, False)    # still loading: nothing evaluates, reset waits for the first frame


def test_resolver_choice():
    assert resolver_choice(True, True) == "dlss"
    assert resolver_choice(True, False) == "taa"
    assert resolver_choice(False, True) == "none"   # DLSS replaces the ER TAA resolve; no TAA pass, nothing to replace
    assert resolver_choice(False, False) == "none"


def test_failure_status():
    assert "not found" in failure_status(NGX_FAIL | 4)       # spike: no nvngx_dlss.dll reachable -> 0xBAD00004
    assert "not supported" in failure_status(NGX_FAIL | 1)
    assert "driver" in failure_status(NGX_FAIL | 12)         # OutOfDate
    assert "memory" in failure_status(NGX_FAIL | 13)
    assert "0xBAD00011" in failure_status(NGX_FAIL | 17)    # unmapped codes show the hex value
    assert failure_status(1) == "ok"


def test_sanitize():
    assert sanitize({"modelPreset": 11, "reflex": 1, "debugView": 2}) == {"modelPreset": 11, "reflex": 1, "debugView": 2}
    assert sanitize({"modelPreset": 5, "reflex": 7, "debugView": 9}) == {"modelPreset": 0, "reflex": 0, "debugView": 2}
    assert sanitize({"modelPreset": 13, "reflex": -1, "debugView": -3}) == {"modelPreset": 13, "reflex": 0, "debugView": 0}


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
