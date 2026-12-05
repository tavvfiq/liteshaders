# Checks for the terrain LOD blend near the camera (Lighting.hlsl LOD_LAND_BLEND, 0.32.3).
# What: the engine blends the outer ring of loaded cells (MTLandLODBlend) into the distant-terrain colour by the distance
# from the cell grid centre. Until the grid re-centres on the player (user 2026-12-06: ~100 m walk fixed it) a cell next to
# the player can be in that ring and drew flat, dark distant-terrain colour under their feet. The blend now also fades in
# with the distance from the camera (none within one cell, full from two), so a correctly centred grid is unchanged
# (its blended vertices are 6963+ units away). The PBR branch's indirect diffuse took vertexColor, which outputAlbedo
# multiplies again.
# Run: python -I tools/test_terrain_lod_blend.py
import pathlib
import re
import sys
import traceback

ROOT = pathlib.Path(__file__).resolve().parent.parent
LIGHTING = (ROOT / "package" / "Shaders" / "Lighting.hlsl").read_text(encoding="utf-8")


def lod_near_camera(cam_dist, grid_weight):
    """Reference: the blend factor's camera fade (shader: saturate((length(xy) - 4096) / 4096))."""
    return grid_weight * min(max((cam_dist - 4096.0) / 4096.0, 0.0), 1.0)


def test_reference_math():
    assert lod_near_camera(100.0, 1.0) == 0.0  # under the player's feet: no distant-terrain colour
    assert lod_near_camera(8192.0, 1.0) == 1.0  # two cells away: the engine's own weight
    # a centred grid: the engine weight is 0 below 6963 units, the camera fade is >= 0.7 there; at 9625 (weight 1) it is 1
    assert lod_near_camera(9625.6, 1.0) == 1.0


def test_blend_factor_fades_by_camera_distance():
    i = LIGHTING.index("float lodLandBlendFactor")
    line = LIGHTING[i:LIGHTING.index(";", i)]
    assert "input.WorldPosition.xy" in line and "4096.0" in line, "LOD blend not faded by the distance from the camera"


def test_pbr_lod_indirect_diffuse_single_vertex_colour():
    i = LIGHTING.index("indirectLobeWeights.diffuse = lerp(indirectLobeWeights.diffuse * Color::PBRLightingScale")
    line = LIGHTING[i:LIGHTING.index(";", i)]
    assert not re.search(r"vertexColor\s*\*\s*lodLandColor", line), "vertexColor applied twice (outputAlbedo multiplies it)"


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
