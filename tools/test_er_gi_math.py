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


def trilinear_taps(uvw, dims):
    """The 8 texels and weights of a manual trilinear read (no sampler slot is free in the replica PS): texel centres at
    (i + 0.5) / dims, indices wrapped (toroidal volume)."""
    base, frac_ = [], []
    for u, d in zip(uvw, dims):
        x = u * d - 0.5
        b = math.floor(x)
        base.append(b)
        frac_.append(x - b)
    taps = []
    for i in (0, 1):
        for j in (0, 1):
            for k in (0, 1):
                o = (i, j, k)
                w = 1.0
                for a in range(3):
                    w *= frac_[a] if o[a] else 1.0 - frac_[a]
                taps.append((tuple((base[a] + o[a]) % dims[a] for a in range(3)), w))
    return taps


def edge_fade(p_rel_centre, size, cell):
    """1 inside, 0 at the volume edge, linear over the last 4 cells (p relative to the volume centre)."""
    inside = min(si * 0.5 - abs(pi) for pi, si in zip(p_rel_centre, size))
    return min(1.0, max(0.0, inside / (4.0 * cell)))


# ---- CPU state (mirror of src/Features/ERGIVolume.cpp) ----
DEFAULTS = {
    "strength": 1.0, "pointBounce": 0.35, "ambientShare": 0.5, "sunBounce": 1.0, "groundAlbedo": (0.25, 0.25, 0.25),
    "ambientReplace": 0.0, "updateSlices": 8, "debugView": 0,
}
RANGES = {
    "strength": (0.0, 4.0), "pointBounce": (0.0, 4.0), "ambientShare": (0.0, 1.0), "sunBounce": (0.0, 4.0),
    "ambientReplace": (0.0, 1.0), "updateSlices": (1, 64), "debugView": (0, 4),
}


def origin_cell(eye, dims, cell):
    """World cell index of the volume's min corner: the volume is centred on the eye's cell."""
    return tuple(math.floor(e / cell) - d // 2 for e, d in zip(eye, dims))


def exposed_count(old, new, dims):
    """Cells inside the new volume that were outside the old one (recomputed this frame, no temporal blend)."""
    overlap = 1
    for o, n, d in zip(old, new, dims):
        overlap *= max(0, min(o, n) + d - max(o, n))
    return dims[0] * dims[1] * dims[2] - overlap


def needs_clear(old, new, dims):
    """A jump of more than half the volume on any axis is treated as a teleport: clear everything."""
    return any(abs(n - o) > d // 2 for o, n, d in zip(old, new, dims))


def sanitize(settings):
    out = dict(DEFAULTS)
    for k, v in settings.items():
        if k not in DEFAULTS:
            continue
        if k == "groundAlbedo":
            out[k] = tuple(min(1.0, max(0.0, c)) if math.isfinite(c) else d for c, d in zip(v, DEFAULTS[k]))
            continue
        if isinstance(v, float) and not math.isfinite(v):
            continue  # NaN / inf: keep the default
        lo, hi = RANGES[k]
        out[k] = type(DEFAULTS[k])(min(hi, max(lo, v)))
    return out


def input_status(llf, sun):
    """Input bits (1 point lights via LLF, 2 sun bounce) and the menu status."""
    bits = (1 if llf else 0) | (2 if sun else 0)
    if bits == 3:
        return bits, "active"
    if bits == 1:
        return bits, "point lights only"
    if bits == 2:
        return bits, "sun only"
    return bits, "inactive: no Light Limit Fix lights and no sun bounce input"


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


def test_trilinear_taps():
    dims = (128, 128, 64)
    taps = trilinear_taps((0.5 / 128, 0.25, 0.999), dims)  # texel centre in x, between texels in y, at the wrap seam in z
    assert len(taps) == 8
    assert abs(sum(w for _, w in taps) - 1.0) < 1e-9
    assert all(0 <= c[i] < dims[i] for c, _ in taps for i in range(3))  # wrapped into the texture
    assert max(w for _, w in taps) <= 0.5 + 1e-9  # y sits exactly between two texels


DIMS, CELL = (128, 128, 64), 32.0


def test_toroidal_exposed_slab():
    old = origin_cell((1000.0, -500.0, 300.0), DIMS, CELL)
    new = (old[0] + 1, old[1], old[2])
    assert exposed_count(old, new, DIMS) == 1 * 128 * 64
    new_z = (old[0], old[1], old[2] - 1)
    assert exposed_count(old, new_z, DIMS) == 128 * 128 * 1
    assert exposed_count(old, old, DIMS) == 0
    assert not needs_clear(old, new, DIMS)


def test_teleport_clears():
    old = origin_cell((0.0, 0.0, 0.0), DIMS, CELL)
    assert needs_clear(old, (old[0] + 70, old[1], old[2]), DIMS)  # more than half the volume (64 cells)
    assert not needs_clear(old, (old[0] + 64, old[1], old[2]), DIMS)


def test_origin_centres_eye():
    eye = (12345.6, -777.7, 4321.0)
    o = origin_cell(eye, DIMS, CELL)
    centre = tuple((oi + d / 2) * CELL for oi, d in zip(o, DIMS))
    assert all(abs(c - e) <= CELL for c, e in zip(centre, eye)), (centre, eye)


def test_sanitize():
    s = sanitize({"strength": -1.0, "updateSlices": 0, "ambientShare": 2.0, "sunBounce": float("nan")})
    assert s["strength"] == 0.0
    assert s["updateSlices"] == 1
    assert s["ambientShare"] == 1.0
    assert s["sunBounce"] == DEFAULTS["sunBounce"]
    assert sanitize({"updateSlices": 100})["updateSlices"] == 64
    assert sanitize({}) == DEFAULTS


def test_missing_inputs_bind_zero():
    assert input_status(llf=True, sun=True) == (3, "active")
    assert input_status(llf=True, sun=False) == (1, "point lights only")
    assert input_status(llf=False, sun=True) == (2, "sun only")
    assert input_status(llf=False, sun=False)[0] == 0
    assert input_status(llf=False, sun=False)[1].startswith("inactive")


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
