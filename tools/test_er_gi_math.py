# ER GI Volume math self-check (docs/ER_GI_VOLUME_DESIGN.md).
# What: a plain-Python reference of LiteShaders/ERGI/ERGIVolume.hlsli (same names, same formulas) plus asserts on it.
# Why: the HLSL cannot be unit-run offline; this pins the formulas the shader must match. Run with
#   python -I tools/test_er_gi_math.py
import math
import pathlib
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


# ---- sun ground bounce (ERGIInjectCS.hlsl LS_ERGI_SUN) ----
SUN_SAMPLES = 8
SUN_DISK_CELLS = 3.0


def vogel(i, n, angle):
    """Vogel (golden-angle) disk point i of n on the unit disk, rotated by angle."""
    r = math.sqrt((i + 0.5) / n)
    a = i * 2.39996323 + angle
    return r * math.cos(a), r * math.sin(a)


def sun_bounce(cell, height, sun_dir, sun_color, shadow, albedo, cell_size, angle):
    """Sunlight bounced off the ground around a cell, as L1 SH per colour channel (0.32.8). The ground is a lit lower
    hemisphere: its radiance is the weighted mean of 8 ground samples on a disk of radius 3 cells (sun x shadow x
    max(N.L, 0) x albedo / pi, weight 1 / (1 + d^2 / R^2)), its axis the weighted mean ground normal. A sample outside
    the capture (None) is left out; one above the cell counts as unlit (the cell is under the ground or an overhang).
    The SH of a uniform hemisphere of radiance L below axis a: L1 = L x Y1 x pi x -a, L0 = L x Y0 x 2 pi, so a flat
    lit ground of exitance E gives E to a down-facing surface, E / 2 to a vertical one and 0 to an up-facing one."""
    R = SUN_DISK_CELLS * cell_size
    wsum = 0.0
    lsum = [0.0, 0.0, 0.0]
    axis = [0.0, 0.0, 0.0]
    for i in range(SUN_SAMPLES):
        dx, dy = vogel(i, SUN_SAMPLES, angle)
        x, y = cell[0] + dx * R, cell[1] + dy * R
        h = height(x, y)
        if h is None:
            continue
        hx0, hx1, hy0, hy1 = height(x - cell_size, y), height(x + cell_size, y), height(x, y - cell_size), height(x, y + cell_size)
        if None in (hx0, hx1, hy0, hy1):
            continue
        d2 = (x - cell[0]) ** 2 + (y - cell[1]) ** 2 + (h - cell[2]) ** 2
        w = 1.0 / (1.0 + d2 / (R * R))
        wsum += w
        if h >= cell[2]:
            continue
        n = (-(hx1 - hx0) / (2 * cell_size), -(hy1 - hy0) / (2 * cell_size), 1.0)
        ln = math.sqrt(sum(c * c for c in n))
        n = tuple(c / ln for c in n)
        for k in range(3):
            axis[k] += n[k] * w
        ndl = max(0.0, sum(a * b for a, b in zip(n, sun_dir)))
        if ndl <= 0.0:
            continue
        vis = shadow((x, y, h))
        for ch in range(3):
            lsum[ch] += sun_color[ch] * vis * ndl * albedo[ch] / math.pi * w
    la = math.sqrt(sum(c * c for c in axis))
    if wsum <= 0.0 or la <= 0.0 or sum(lsum) <= 0.0:
        return tuple((0.0, 0.0, 0.0, 0.0) for _ in range(3))
    a = tuple(c / la for c in axis)
    out = []
    for ch in range(3):
        L = lsum[ch] / wsum
        out.append((-a[0] * L * Y1 * math.pi, -a[1] * L * Y1 * math.pi, -a[2] * L * Y1 * math.pi, L * Y0 * 2.0 * math.pi))
    return tuple(out)


# ---- phase 2: ground colour map (LiteShaders/ERGI/ERGIGroundCS.hlsl, ERGIInjectCS.hlsl GroundAlbedoAt) ----
GROUND_BLEND = 0.1  # per-frame moving-average weight


def ground_seen(pixel_ms, ground_ms, albedo):
    """A projected ground point counts as seen when the pixel the camera shows there is that point (within 48 units
    + 2% of the distance) and the G-buffer albedo there was written (not black)."""
    dist = math.sqrt(sum(g * g for g in ground_ms))
    gap = math.sqrt(sum((a - b) ** 2 for a, b in zip(pixel_ms, ground_ms)))
    lum = 0.2126 * albedo[0] + 0.7152 * albedo[1] + 0.0722 * albedo[2]
    return gap < 48.0 + 0.02 * dist and lum > 0.002


def ground_blend(texel, seen_albedos, k=GROUND_BLEND):
    """texel = (r, g, b, a), rgb premultiplied by a. No seen point this frame: unchanged (off screen keeps its colour)."""
    if not seen_albedos:
        return texel
    n = len(seen_albedos)
    mean = [sum(s[i] for s in seen_albedos) / n for i in range(3)]
    return tuple(texel[i] + (mean[i] - texel[i]) * k for i in range(3)) + (texel[3] + (1.0 - texel[3]) * k,)


def ground_albedo(texel, constant):
    """Albedo the sun bounce uses: the seen colour, the constant setting for the unseen share."""
    return tuple(texel[i] + constant[i] * (1.0 - texel[3]) for i in range(3))


def ground_map_inside(column, map_origin, valid, dims=128):
    """The ground column lies in the map the last gather wrote (else the constant: the texel holds another column)."""
    return bool(valid) and all(o <= c < o + dims for c, o in zip(column, map_origin))


# ---- CPU state (mirror of src/Features/ERGIVolume.cpp) ----
DEFAULTS = {
    "strength": 1.0, "pointBounce": 0.35, "ambientShare": 0.5, "sunBounce": 2.0, "groundAlbedo": (0.25, 0.25, 0.25),
    "ambientReplace": 0.0, "updateSlices": 8, "debugView": 0, "groundFromScreen": True,
}
RANGES = {
    "strength": (0.0, 4.0), "pointBounce": (0.0, 4.0), "ambientShare": (0.0, 1.0), "sunBounce": (0.0, 4.0),
    "ambientReplace": (0.0, 1.0), "updateSlices": (1, 64), "debugView": (0, 4), "groundFromScreen": (False, True),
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


def test_sun_bounce_flat_ground():
    ground = lambda x, y: -64.0  # flat ground 64 units below the cell
    lit = lambda p: 1.0
    sh = sun_bounce((0.0, 0.0, 0.0), ground, (0.0, 0.0, 1.0), (1.0, 1.0, 1.0), lit, (0.25, 0.25, 0.25), 32.0, 0.0)
    r = sh[0]
    assert r[3] > 0.0  # L0: some bounce arrives
    assert r[2] < 0.0 and abs(r[0]) < 0.05 * -r[2] and abs(r[1]) < 0.05 * -r[2]  # L1 points down (8 Vogel taps: small xy residue)
    assert eval_l1(r, (0.0, 0.0, -1.0)) > eval_l1(r, (0.0, 0.0, 1.0))  # a downward-facing surface gets more
    below = sun_bounce((0.0, 0.0, 0.0), ground, (0.0, 0.6, -0.8), (1.0, 1.0, 1.0), lit, (0.25, 0.25, 0.25), 32.0, 0.0)
    assert below[0] == (0.0, 0.0, 0.0, 0.0)  # sun below the horizon
    dark = sun_bounce((0.0, 0.0, 0.0), ground, (0.0, 0.0, 1.0), (1.0, 1.0, 1.0), lambda p: 0.0, (0.25, 0.25, 0.25), 32.0, 0.0)
    assert dark[0] == (0.0, 0.0, 0.0, 0.0)  # fully shadowed ground
    buried = sun_bounce((0.0, 0.0, -100.0), ground, (0.0, 0.0, 1.0), (1.0, 1.0, 1.0), lit, (0.25, 0.25, 0.25), 32.0, 0.0)
    assert buried[0] == (0.0, 0.0, 0.0, 0.0)  # cell under the ground: every sample is above it
    nomap = sun_bounce((0.0, 0.0, 0.0), lambda x, y: None, (0.0, 0.0, 1.0), (1.0, 1.0, 1.0), lit, (0.25, 0.25, 0.25), 32.0, 0.0)
    assert nomap[0] == (0.0, 0.0, 0.0, 0.0)  # outside the zenith capture


# 0.32.8: in game (Vyn, clear noon) the bounce was 1-3% of the scene; the estimator summed radiance x cosine x weight / 8
# with no solid angle, 15-35x below the physical irradiance. A lit flat ground of exitance 1 (sun 1, albedo 1) gives a
# down-facing surface 1.0, a vertical one 0.5 and an up-facing one 0, at any height (the ground hemisphere).
def test_sun_bounce_energy():
    ground = lambda x, y: 0.0
    lit = lambda p: 1.0
    for h in (4.0, 16.0, 48.0, 112.0):
        r = sun_bounce((0.0, 0.0, h), ground, (0.0, 0.0, 1.0), (1.0, 1.0, 1.0), lit, (1.0, 1.0, 1.0), 32.0, 0.3)[0]
        assert abs(eval_l1(r, (0.0, 0.0, -1.0)) - 1.0) < 0.05, f"h={h}: down {eval_l1(r, (0.0, 0.0, -1.0)):.3f}, want 1.0"
        assert abs(eval_l1(r, (1.0, 0.0, 0.0)) - 0.5) < 0.05, f"h={h}: side {eval_l1(r, (1.0, 0.0, 0.0)):.3f}, want 0.5"
        assert eval_l1(r, (0.0, 0.0, 1.0)) < 0.05, f"h={h}: up-facing gets ground bounce"
    # a 30 degree sun lights the ground at N.L 0.5; albedo scales it
    r = sun_bounce((0.0, 0.0, 16.0), ground, (0.0, 0.866, 0.5), (1.0, 1.0, 1.0), lit, (0.2, 0.2, 0.2), 32.0, 0.3)[0]
    assert abs(eval_l1(r, (0.0, 0.0, -1.0)) - 0.1) < 0.01


def test_shader_sun_bounce_matches_reference():
    """ERGIInjectCS.hlsl AddSunBounce is the hemisphere model above (0.32.8), not the per-sample radiance sum."""
    s = (pathlib.Path(__file__).resolve().parent.parent / "package" / "Shaders" / "LiteShaders" / "ERGI" / "ERGIInjectCS.hlsl").read_text(encoding="utf-8")
    i = s.index("void AddSunBounce(")
    body = s[i:s.index("#endif", i)]
    assert "radiance /= wsum;" in body and "LsERGI::Y0 * 2.0 * 3.14159265" in body and "LsERGI::Y1 * 3.14159265" in body
    assert "ProjectL1" not in body and "8.0 * 3.14159265" not in body, "old per-sample sum still in the shader"


def test_cpp_defaults_match():
    """ERGIVolume.cpp Settings defaults = DEFAULTS. 0.32.9: sun bounce 2.0, picked in game (Vyn, clear noon) after the
    0.32.8 energy fix left the physical bounce at ~5% on shadowed walls under the strong vanilla ambient."""
    cpp = (pathlib.Path(__file__).resolve().parent.parent / "src" / "Features" / "ERGIVolume.cpp").read_text(encoding="utf-8")
    for key in ("strength", "pointBounce", "ambientShare", "sunBounce", "ambientReplace"):
        assert f"float {key} = {DEFAULTS[key]}f;" in cpp or f"float {key} = {DEFAULTS[key]:g}f;" in cpp, f"{key} default differs"


def test_ground_seen():
    g = (0.0, 1000.0, -100.0)
    assert ground_seen(g, g, (0.3, 0.4, 0.2))
    assert ground_seen((0.0, 1060.0, -100.0), g, (0.3, 0.4, 0.2))  # 60 < 48 + 20
    assert not ground_seen((0.0, 1100.0, -100.0), g, (0.3, 0.4, 0.2))  # a tree in front: another surface
    assert not ground_seen(g, g, (0.0, 0.0, 0.0))  # albedo never written there


def test_ground_blend_converges_and_holds():
    t = (0.0, 0.0, 0.0, 0.0)
    for _ in range(200):
        t = ground_blend(t, [(0.1, 0.5, 0.1), (0.1, 0.3, 0.1)])
    assert abs(t[3] - 1.0) < 1e-6 and abs(t[1] - 0.4) < 1e-6  # mean of the seen points, fully seen
    assert ground_blend(t, []) == t  # off screen this frame: kept


def test_ground_albedo_falls_back():
    c = (0.25, 0.25, 0.25)
    assert ground_albedo((0.0, 0.0, 0.0, 0.0), c) == c  # never seen: the setting
    full = ground_albedo((0.1, 0.4, 0.1, 1.0), c)
    assert full == (0.1, 0.4, 0.1)  # always seen: the real colour
    half = ground_blend((0.0, 0.0, 0.0, 0.0), [(0.1, 0.4, 0.1)], k=0.5)
    assert all(abs(x - y) < 1e-9 for x, y in zip(ground_albedo(half, c), (0.175, 0.325, 0.175)))  # partly seen: in between


def test_ground_map_inside():
    assert ground_map_inside((10, 10), (0, 0), True)
    assert not ground_map_inside((128, 10), (0, 0), True)  # one past the map: that texel holds column 0
    assert not ground_map_inside((-1, 10), (0, 0), True)
    assert not ground_map_inside((10, 10), (0, 0), False)  # no gather (Deferred off, setting off)


def test_sanitize_ground_from_screen():
    assert sanitize({})["groundFromScreen"] is True
    assert sanitize({"groundFromScreen": False})["groundFromScreen"] is False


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
