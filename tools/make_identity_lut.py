# Writes the neutral (identity) colour LUT for ERTonemap's LUT grade:
# package/Shaders/LiteShaders/LUTs/Identity16.dds, a 16x16x16 uncompressed R8G8B8A8_UNORM volume
# texture with a DX10 header (red = x, green = y, blue = z). Use it as a starting point in a grading
# tool, or to check that the LUT path is a no-op.
#
# usage: python -I tools/make_identity_lut.py [size]
import pathlib
import struct
import sys

ROOT = pathlib.Path(__file__).resolve().parent.parent


# ---- DDS header (DDS_HEADER + DDS_HEADER_DXT10), layout per the DirectX DDS programming guide ----
def dds_header(n: int) -> bytes:
    flags = 0x1 | 0x2 | 0x4 | 0x8 | 0x1000 | 0x800000  # CAPS HEIGHT WIDTH PITCH PIXELFORMAT DEPTH
    pixelformat = struct.pack("<II4s5I", 32, 0x4, b"DX10", 0, 0, 0, 0, 0)  # DDPF_FOURCC
    caps, caps2 = 0x1000 | 0x8, 0x200000  # TEXTURE | COMPLEX, VOLUME
    header = struct.pack("<7I44x", 124, flags, n, n, n * 4, n, 1) + pixelformat + struct.pack("<4I4x", caps, caps2, 0, 0)
    dx10 = struct.pack("<5I", 28, 4, 0, 1, 0)  # R8G8B8A8_UNORM, TEXTURE3D, misc 0, array 1, alpha unknown
    return b"DDS " + header + dx10


# ---- identity texels: channel = index / (n - 1) ----
def texels(n: int) -> bytes:
    q = [round(i * 255 / (n - 1)) for i in range(n)]
    return bytes(v for b in q for g in q for r in q for v in (r, g, b, 255))


def main() -> int:
    n = int(sys.argv[1]) if len(sys.argv) > 1 else 16
    if not 2 <= n <= 256:
        sys.exit("size must be 2..256")
    out = ROOT / "package" / "Shaders" / "LiteShaders" / "LUTs" / f"Identity{n}.dds"
    out.parent.mkdir(parents=True, exist_ok=True)
    data = dds_header(n) + texels(n)
    assert len(data) == 4 + 124 + 20 + n * n * n * 4
    out.write_bytes(data)
    print(f"wrote {out} ({len(data)} bytes)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
