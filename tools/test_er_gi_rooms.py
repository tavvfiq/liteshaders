# ER GI Volume room / light selection self-check (docs/ER_GI_VOLUME_DESIGN.md, src/Features/LightLimitFix.cpp LLFGI,
# src/Features/ERGIVolume.cpp, LiteShaders/ERGI/*CS.hlsl).
# What: plain-Python reference of the room-box containment, the room-size interpretation check, the 128-room cap, the
# moving-light hysteresis and (later tasks) light selection / portal-strict gating, with asserts.
# Why: the engine data and compute passes cannot be unit-run offline; these pin the rules the C++ / HLSL must follow.
# Run with: python -I tools/test_er_gi_rooms.py
import math
import sys

# ---- reference ----
MAX_ROOMS = 128  # LLF roomFlags: 4 x 32 bits
DYNAMIC_HOLD_FRAMES = 30  # a light stays "moving" this many frames after its last move (no flip while standing still)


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
    """Moving-light flag: attached to an actor, or moved more than 1 unit within the last 30 frames."""
    prev = state.get(key)
    last_move = prev[1] if prev else -(10**9)
    if prev and math.dist(prev[0], pos) > 1.0:
        last_move = frame
    state[key] = (pos, last_move)
    return actor or frame - last_move < DYNAMIC_HOLD_FRAMES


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
    assert is_dynamic(st, "torch", (5, 0, 0), frame=1, actor=False)  # moved
    assert is_dynamic(st, "torch", (5, 0, 0), frame=30, actor=False)  # still within 30 frames of the move
    assert not is_dynamic(st, "torch", (5, 0, 0), frame=31, actor=False)
    assert is_dynamic(st, "carried", (0, 0, 0), frame=0, actor=True)  # attached to an actor: always dynamic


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
