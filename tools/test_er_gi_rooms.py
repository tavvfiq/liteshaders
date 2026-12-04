# ER GI Volume room / light selection self-check (docs/ER_GI_VOLUME_DESIGN.md, src/Features/LightLimitFix.cpp LLFGI,
# src/Features/ERGIVolume.cpp, LiteShaders/ERGI/*CS.hlsl).
# What: plain-Python reference of the room-box containment, the room-size interpretation check, the 128-room cap, the
# moving-light hysteresis and (later tasks) light selection / portal-strict gating, with asserts.
# Why: the engine data and compute passes cannot be unit-run offline; these pin the rules the C++ / HLSL must follow.
# Run with: python -I tools/test_er_gi_rooms.py
import math
import os
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from test_er_gi_math import Y0, Y1, eval_l1 as eval_sh, falloff  # noqa: E402  (the shared SH / falloff reference)

# ---- reference ----
MAX_ROOMS = 128  # LLF roomFlags: 4 x 32 bits
DYNAMIC_HOLD_FRAMES = 30  # a light stays "moving" this many frames after its last move (no flip while standing still)
DYNAMIC_ANCHOR_DIST = 32.0  # one static cell: flicker jitter (LIGH movement amplitude) around a fixed spot stays below it


def obb_contains(box, p):
    """Point p inside the oriented box (rot columns = box axes in world space, half = half extents)."""
    r, d = box["rot"], tuple(pi - ci for pi, ci in zip(p, box["center"]))
    for axis in range(3):
        local = d[0] * r[axis] + d[1] * r[3 + axis] + d[2] * r[6 + axis]
        if abs(local) > box["half"][axis]:
            return False
    return True


def room_bits(room_indices):
    """Room bit per room node, first come first served; rooms past 128 are dropped and counted."""
    bits = [i for i in room_indices if i < MAX_ROOMS]
    return bits, len(room_indices) - len(bits)


def pick_half_extent(stored_size, within):
    """Runtime check of what BSMultiBoundAABB::size stores: the candidate (size, size / 2) whose +-0.95 points along every
    axis are inside the engine's room test and whose +-1.05 points are outside. None = neither fits (unverified)."""
    for cand in (tuple(stored_size), tuple(s * 0.5 for s in stored_size)):
        ok = True
        for axis in range(3):
            for sign in (-1.0, 1.0):
                for scale, want in ((0.95, True), (1.05, False)):
                    p = [0.0, 0.0, 0.0]
                    p[axis] = sign * scale * cand[axis]
                    if within(tuple(p)) != want:
                        ok = False
        if ok:
            return cand
    return None


def transpose(r):
    return (r[0], r[3], r[6], r[1], r[4], r[7], r[2], r[5], r[8])


def pick_box(center, stored_size, rot, within):
    """Runtime check of a BSMultiBoundOBB: tries size / size-halved x rotation / its transpose and keeps the one whose
    +-0.95 points along every box axis are inside the engine's room test and +-1.05 points outside (pick_half_extent
    along the candidate axes). Returns (half extents, rotation with box axes as columns) or None (unverified)."""
    for r in (tuple(rot), transpose(rot)):
        def local_within(q, r=r):  # q in box-local coordinates -> world, then the engine test
            return within(tuple(center[i] + q[0] * r[3 * i] + q[1] * r[3 * i + 1] + q[2] * r[3 * i + 2] for i in range(3)))
        half = pick_half_extent(stored_size, local_within)
        if half is not None:
            return half, r
    return None


def is_dynamic(state, key, pos, frame, actor):
    """Moving-light flag: attached to an actor, or left its anchor (> 32 units, one cell) within the last 30 frames. The anchor
    is where the light last settled, so per-frame flicker jitter around a fixed spot never counts as movement."""
    prev = state.get(key)
    anchor, last_move = prev if prev else (pos, -(10**9))
    if math.dist(anchor, pos) > DYNAMIC_ANCHOR_DIST:
        anchor, last_move = pos, frame
    state[key] = (anchor, last_move)
    return actor or frame - last_move < DYNAMIC_HOLD_FRAMES


FLAG_PORTAL_STRICT, FLAG_LIGHTNING, FLAG_GI_DYNAMIC, FLAG_DISABLED = 1 << 0, 1 << 5, 1 << 6, 1 << 9
MAX_STATIC_LIGHTS = 256


def room_mask(rooms):
    m = [0, 0, 0, 0]
    for r in rooms:
        m[r // 32] |= 1 << (r % 32)
    return tuple(m)


def portal_gate(light, cell_mask, verified):
    """Inject a light into a cell? Portal-strict lights only where the cell's room mask overlaps the light's rooms, and
    not at all when the room boxes could not be verified (no bounce rather than a leak into the next room)."""
    if not light["flags"] & FLAG_PORTAL_STRICT:
        return True
    if not verified:
        return False
    return any(a & b for a, b in zip(light["rooms"], cell_mask))


def luminance(c):
    return 0.2126 * c[0] + 0.7152 * c[1] + 0.0722 * c[2]


def make_light(i, pos, radius, lum):
    return {"id": i, "pos": pos, "radius": radius, "color": (lum, lum, lum), "fade": 1.0, "flags": 0}


def select_static_lights(lights, vmin, vmax):
    """Static-volume lights: not disabled / lightning / moving, fade > 0, sphere touching the volume box; brightest
    (luminance(color x fade) x radius^2) first, at most 256; returns (uploaded, dropped)."""
    def touches(l):
        d2 = sum(max(lo - p, 0.0, p - hi) ** 2 for p, lo, hi in zip(l["pos"], vmin, vmax))
        return d2 < l["radius"] ** 2
    cand = [l for l in lights if not l["flags"] & (FLAG_DISABLED | FLAG_LIGHTNING | FLAG_GI_DYNAMIC) and l["fade"] > 0.0 and touches(l)]
    cand.sort(key=lambda l: luminance(tuple(c * l["fade"] for c in l["color"])) * l["radius"] ** 2, reverse=True)
    return cand[:MAX_STATIC_LIGHTS], max(0, len(cand) - MAX_STATIC_LIGHTS)


MAX_DYNAMIC_LIGHTS = 16


def select_dynamic_lights(lights, eye):
    """Moving-light volume: lights flagged GI-dynamic (not disabled / lightning, fade > 0), nearest to the eye first, at
    most 16; returns (uploaded, dropped). The 64-unit volume is rebuilt every frame, so no brightness ranking."""
    cand = [l for l in lights if l["flags"] & FLAG_GI_DYNAMIC and not l["flags"] & (FLAG_DISABLED | FLAG_LIGHTNING) and l["fade"] > 0.0]
    cand.sort(key=lambda l: math.dist(l["pos"], eye))
    return cand[:MAX_DYNAMIC_LIGHTS], max(0, len(cand) - MAX_DYNAMIC_LIGHTS)


def texel_world_cell(texel, origin, dims):
    """World cell held by a texel of the toroidal volume whose min corner is world cell `origin`."""
    return tuple(o + (t - o) % d for t, o, d in zip(texel, origin, dims))


def cell_update(texel, world, old, dims, frame, slices, cleared):
    """write: recompute without blend (after a clear, or a cell the volume just scrolled onto); blend: this frame's
    slice of texel z planes (temporal 0.5); skip: keep last value."""
    if cleared or any(not (o <= w < o + d) for w, o, d in zip(world, old, dims)):
        return "write"
    return "blend" if texel[2] % slices == frame % slices else "skip"


def inject_point(light, cell_pos, point_bounce, ambient_share):
    """One light's bounce into a cell, per colour channel as (L1x, L1y, L1z, L0): ProjectL1 toward the light, its L1
    band scaled by (1 - ambient share) (the share becomes direction-less ambient)."""
    d = tuple(lp - cp for lp, cp in zip(light["pos"], cell_pos))
    dist = math.sqrt(sum(c * c for c in d))
    f = falloff(dist, light["radius"])
    if f <= 0.0:
        return tuple((0.0, 0.0, 0.0, 0.0) for _ in range(3))
    n = tuple(c / dist for c in d) if dist > 1e-4 else (0.0, 0.0, 1.0)
    out = []
    for c in light["color"]:
        v = point_bounce * c * light["fade"] * f
        out.append((v * Y1 * n[0] * (1 - ambient_share), v * Y1 * n[1] * (1 - ambient_share), v * Y1 * n[2] * (1 - ambient_share), v * Y0))
    return tuple(out)


# ---- tests ----


def rot_z(deg):
    c, s = math.cos(math.radians(deg)), math.sin(math.radians(deg))
    return (c, -s, 0.0, s, c, 0.0, 0.0, 0.0, 1.0)  # row-major, columns = box axes in world space


def test_obb_contains():
    box = {"center": (100.0, 0.0, 0.0), "half": (50.0, 10.0, 20.0), "rot": rot_z(45.0)}
    axis_x = (math.cos(math.radians(45.0)), math.sin(math.radians(45.0)), 0.0)
    inside = tuple(c + 40.0 * a for c, a in zip(box["center"], axis_x))
    outside = tuple(c + 60.0 * a for c, a in zip(box["center"], axis_x))
    assert obb_contains(box, inside)
    assert not obb_contains(box, outside)


def test_room_cap():
    bits, dropped = room_bits(list(range(130)))
    assert dropped == 2
    assert all(b < 128 for b in bits)
    assert len(bits) == 128


def test_size_interpretation():
    true_half = (50.0, 30.0, 20.0)
    within = lambda p: all(abs(pi) <= hi for pi, hi in zip(p, true_half))  # engine QPointWithin around centre 0
    assert pick_half_extent((50.0, 30.0, 20.0), within) == (50.0, 30.0, 20.0)  # stored size is the half extent
    assert pick_half_extent((100.0, 60.0, 40.0), within) == (50.0, 30.0, 20.0)  # stored size is the full extent
    assert pick_half_extent((10.0, 10.0, 10.0), within) is None  # neither fits: unverified


def test_rotation_interpretation():
    true_box = {"center": (10.0, 20.0, 0.0), "half": (50.0, 10.0, 20.0), "rot": rot_z(30.0)}
    within = lambda p: obb_contains(true_box, p)
    transposed = rot_z(-30.0)  # what the engine matrix would hold if its rows (not columns) were the box axes
    got = pick_box((10.0, 20.0, 0.0), (100.0, 20.0, 40.0), transposed, within)
    assert got is not None
    half, rot = got
    assert half == (50.0, 10.0, 20.0)
    assert all(abs(a - b) < 1e-9 for a, b in zip(rot, true_box["rot"]))
    assert pick_box((10.0, 20.0, 0.0), (100.0, 20.0, 40.0), rot_z(75.0), within) is None  # wrong angle: unverified


def test_dynamic_hysteresis():
    st = {}
    assert not is_dynamic(st, "torch", (0, 0, 0), frame=0, actor=False)
    assert is_dynamic(st, "torch", (40, 0, 0), frame=1, actor=False)  # moved past the anchor threshold
    assert is_dynamic(st, "torch", (40, 0, 0), frame=30, actor=False)  # still within 30 frames of the move
    assert not is_dynamic(st, "torch", (40, 0, 0), frame=31, actor=False)
    assert is_dynamic(st, "carried", (0, 0, 0), frame=0, actor=True)  # attached to an actor: always dynamic


def test_flicker_jitter_stays_static():
    # LIGH flicker "movement amplitude" jitters a placed torch every frame around its spot: it must stay static
    st = {}
    jitter = [(8, 0, 0), (-8, 3, 0), (0, -8, 5), (6, 6, -6), (-7, 0, 2)] * 20
    assert not any(is_dynamic(st, "sconce", p, frame=f, actor=False) for f, p in enumerate(jitter))
    # a slow carry (1 unit per frame) still turns dynamic once it leaves its anchor
    assert any(is_dynamic(st, "cart", (f, 0, 0), frame=f, actor=False) for f in range(40))


def test_portal_strict_gating():
    rooms3 = room_mask([3])
    light = {"flags": FLAG_PORTAL_STRICT, "rooms": rooms3}
    assert not portal_gate(light, room_mask([4]), verified=True)
    assert portal_gate(light, room_mask([3, 70]), verified=True)
    assert not portal_gate(light, room_mask([3]), verified=False)  # unverified rooms: no bounce from portal-strict lights
    free = {"flags": 0, "rooms": rooms3}
    assert portal_gate(free, room_mask([4]), verified=False)  # not portal-strict: rooms never matter


def test_light_cap():
    lights = [make_light(i, (0.0, 0.0, 0.0), radius=100.0, lum=float(i + 1)) for i in range(300)]
    up, dropped = select_static_lights(lights, (-2048.0, -2048.0, -1024.0), (2048.0, 2048.0, 1024.0))
    assert len(up) == 256 and dropped == 44
    assert min(l["id"] for l in up) == 44  # the 44 dimmest are dropped


def test_light_skip():
    vmin, vmax = (-2048.0, -2048.0, -1024.0), (2048.0, 2048.0, 1024.0)
    keep = make_light(0, (0.0, 0.0, 0.0), 100.0, 1.0)
    skipped = [
        dict(make_light(1, (0.0, 0.0, 0.0), 100.0, 1.0), flags=FLAG_DISABLED),
        dict(make_light(2, (0.0, 0.0, 0.0), 100.0, 1.0), flags=FLAG_LIGHTNING),
        dict(make_light(3, (0.0, 0.0, 0.0), 100.0, 1.0), flags=FLAG_GI_DYNAMIC),
        dict(make_light(4, (0.0, 0.0, 0.0), 100.0, 1.0), fade=0.0),
        make_light(5, (3000.0, 0.0, 0.0), 100.0, 1.0),  # sphere outside the volume
    ]
    up, dropped = select_static_lights([keep] + skipped, vmin, vmax)
    assert [l["id"] for l in up] == [0] and dropped == 0


def test_texel_world_cell():
    dims, origin = (128, 128, 64), (-70, 5, 1000)
    for t in [(0, 0, 0), (127, 127, 63), (57, 3, 40)]:
        w = texel_world_cell(t, origin, dims)
        assert all(origin[i] <= w[i] < origin[i] + dims[i] for i in range(3)), (t, w)
        assert all(w[i] % dims[i] == t[i] for i in range(3))


def test_update_rule():
    dims = (128, 128, 64)
    old, new = (0, 0, 0), (1, 0, 0)
    assert cell_update(texel=(0, 5, 3), world=(128, 5, 3), old=old, dims=dims, frame=0, slices=8, cleared=False) == "write"  # exposed
    assert cell_update(texel=(1, 5, 3), world=(1, 5, 3), old=old, dims=dims, frame=3, slices=8, cleared=False) == "blend"  # its slice
    assert cell_update(texel=(1, 5, 3), world=(1, 5, 3), old=old, dims=dims, frame=4, slices=8, cleared=False) == "skip"
    assert cell_update(texel=(1, 5, 3), world=(1, 5, 3), old=old, dims=dims, frame=4, slices=8, cleared=True) == "write"


def test_point_injection():
    light = {"pos": (0.0, 0.0, 0.0), "radius": 256.0, "color": (1.0, 0.5, 0.0), "fade": 1.0}
    sh = inject_point(light, (64.0, 0.0, 0.0), point_bounce=1.0, ambient_share=0.0)
    from_light = eval_sh(sh[0], (-1.0, 0.0, 0.0))  # normal facing the light
    away = eval_sh(sh[0], (1.0, 0.0, 0.0))
    assert from_light > away >= 0.0  # L1 clamps the far side to 0
    flat = inject_point(light, (64.0, 0.0, 0.0), point_bounce=1.0, ambient_share=1.0)
    assert abs(eval_sh(flat[0], (-1.0, 0.0, 0.0)) - eval_sh(flat[0], (1.0, 0.0, 0.0))) < 1e-9  # pure ambient
    assert sh[2] == (0.0, 0.0, 0.0, 0.0)  # blue channel of an orange light
    assert inject_point(light, (300.0, 0.0, 0.0), 1.0, 0.0)[0] == (0.0, 0.0, 0.0, 0.0)  # beyond the radius


def test_dynamic_select():
    eye = (100.0, 200.0, 0.0)
    moving = [dict(make_light(i, (eye[0] + 10.0 * (20 - i), eye[1], eye[2]), 100.0, 1.0), flags=FLAG_GI_DYNAMIC) for i in range(20)]
    static = [make_light(100 + i, eye, 100.0, 50.0) for i in range(5)]  # brighter and nearer, but static
    off = dict(make_light(200, eye, 100.0, 1.0), flags=FLAG_GI_DYNAMIC | FLAG_DISABLED)
    up, dropped = select_dynamic_lights(moving + static + [off], eye)
    assert len(up) == 16 and dropped == 4
    assert sorted(l["id"] for l in up) == list(range(4, 20))  # the 16 nearest (ids 4..19 sit 160..10 units away)
    assert math.dist(up[0]["pos"], eye) <= math.dist(up[-1]["pos"], eye)  # nearest first


def main():
    tests = [v for k, v in sorted(globals().items()) if k.startswith("test_") and callable(v)]
    failed = 0
    for t in tests:
        try:
            t()
        except Exception as e:  # report every failure
            failed += 1
            print(f"FAIL {t.__name__}: {type(e).__name__}: {e}")
    print(f"{len(tests) - failed} passed, {failed} failed")
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
