# ER GI Volume math self-check (docs/ER_GI_VOLUME_DESIGN.md).
# What: a plain-Python reference of LiteShaders/ERGI/ERGIVolume.hlsli (same names, same formulas) plus asserts on it.
# Why: the HLSL cannot be unit-run offline; this pins the formulas the shader must match. Run with
#   python -I tools/test_er_gi_math.py
import math
import sys

# ---- reference (mirror of LsERGI in ERGIVolume.hlsli) ----
# SH layout per colour channel texel: (L1x, L1y, L1z, L0), so evaluation is one dot with float4(n, 1) (ER form).
Y0, Y1 = 0.2821, 0.4886  # real SH basis constants, L0 / L1
A0, A1 = math.pi, 2.0 * math.pi / 3.0  # clamped-cosine convolution (irradiance) per band


def project_l1(d, v):
    """Radiance v arriving from unit direction d, as L1 SH coefficients (L1x, L1y, L1z, L0)."""
    return (v * Y1 * d[0], v * Y1 * d[1], v * Y1 * d[2], v * Y0)


def eval_l1(sh, n):
    """Diffuse irradiance for unit normal n: max(0, dot(float4(n * A1 * Y1, A0 * Y0), sh))."""
    return max(0.0, A1 * Y1 * (n[0] * sh[0] + n[1] * sh[1] + n[2] * sh[2]) + A0 * Y0 * sh[3])


def falloff(d, radius):
    """ER injection falloff 1.4 / (d_cells + 1.4) (32-unit cells), windowed to 0 at the light radius."""
    if d >= radius:
        return 0.0
    window = (1.0 - (d / radius) ** 4) ** 2
    return window * 1.4 / (d / 32.0 + 1.4)


def volume_uvw(p, eye_mod, size):
    """Toroidal texture coordinate of camera-relative p: frac((p + eye mod size) / size)."""
    return tuple(((pi + ei) / si) % 1.0 for pi, ei, si in zip(p, eye_mod, size))


def edge_fade(p_rel_centre, size, cell):
    """1 inside, 0 at the volume edge, linear over the last 4 cells (p relative to the volume centre)."""
    inside = min(si * 0.5 - abs(pi) for pi, si in zip(p_rel_centre, size))
    return min(1.0, max(0.0, inside / (4.0 * cell)))


# ---- tests ----


def test_project_eval_roundtrip():
    for d in [(1, 0, 0), (-1, 0, 0), (0, 1, 0), (0, -1, 0), (0, 0, 1), (0, 0, -1)]:
        sh = project_l1(d, 1.0)
        toward = eval_l1(sh, d)
        away = eval_l1(sh, tuple(-c for c in d))
        assert toward > away, (d, toward, away)
        assert away >= 0.0
        assert abs(toward - 0.75) < 1e-3, toward  # L1 approximation of max(0, cos): 0.25 + 0.5 cos


def test_falloff():
    assert falloff(0.0, 256.0) == 1.0
    assert falloff(256.0, 256.0) == 0.0
    assert falloff(300.0, 256.0) == 0.0
    vals = [falloff(d, 256.0) for d in range(0, 257, 8)]
    assert all(a >= b for a, b in zip(vals, vals[1:])), vals


def test_uvw_wraps():
    size = (4096.0, 4096.0, 2048.0)
    eye_mod = (123.0, 4000.0, 17.5)
    for p in [(0, 0, 0), (100, -200, 50), (-2047, 2047, 1023), (3000, 10, -900), (-4095, -4095, -2047)]:
        a = volume_uvw(p, eye_mod, size)
        b = volume_uvw(tuple(pi + si for pi, si in zip(p, size)), eye_mod, size)
        assert all(0.0 <= c < 1.0 for c in a), a
        assert all(abs(x - y) < 1e-6 or abs(abs(x - y) - 1.0) < 1e-6 for x, y in zip(a, b)), (a, b)


def test_edge_fade():
    size, cell = (4096.0, 4096.0, 2048.0), 32.0
    assert edge_fade((0, 0, 0), size, cell) == 1.0
    assert edge_fade((2048, 0, 0), size, cell) == 0.0
    assert abs(edge_fade((0, 0, 1024 - 2 * cell), size, cell) - 0.5) < 1e-6


def main():
    tests = [v for k, v in sorted(globals().items()) if k.startswith("test_") and callable(v)]
    failed = 0
    for t in tests:
        try:
            t()
        except Exception as e:  # report every failure, not just the first
            failed += 1
            print(f"FAIL {t.__name__}: {type(e).__name__}: {e}")
    print(f"{len(tests) - failed} passed, {failed} failed")
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
