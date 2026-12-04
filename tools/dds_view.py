# Converts LiteShaders DebugQuery texture dumps (<SKSE log dir>/LiteShaders_dumps/*.dds, raw texels behind a DX10
# header) into PNGs for viewing: colour targets tonemapped (HDR -> x / (1 + x), then sRGB-ish gamma), depth and
# single-channel data stretched between their 1st and 99th percentile, two-channel data (motion vectors, masks) as
# red / green around mid grey. Prints per-channel min / max / mean too.
# usage: python tools/dds_view.py <file.dds> [<file.dds> ...]   (writes <file>.png next to each)
import pathlib
import struct
import sys

import numpy as np
from PIL import Image


def decode_r11g11b10(raw: np.ndarray) -> np.ndarray:
    v = raw.view(np.uint32)

    def f(bits, mbits):
        e = (bits >> mbits).astype(np.int32)
        m = (bits & ((1 << mbits) - 1)).astype(np.float32)
        out = np.where(e == 0, m / (1 << mbits) * 2.0 ** -14, (1 + m / (1 << mbits)) * 2.0 ** (e - 15))
        return out.astype(np.float32)

    r = f(v & 0x7FF, 6)
    g = f((v >> 11) & 0x7FF, 6)
    b = f((v >> 22) & 0x3FF, 5)
    return np.stack([r, g, b], -1)


def load(path: pathlib.Path):
    data = path.read_bytes()
    assert data[:4] == b"DDS ", "not a DDS file"
    h = struct.unpack("<31I", data[4:128])
    height, width = h[2], h[3]
    fmt = struct.unpack("<I", data[128:132])[0]
    px = np.frombuffer(data, np.uint8, offset=148)
    n = width * height
    if fmt == 10:  # R16G16B16A16_FLOAT
        a = px.view(np.float16).reshape(height, width, 4).astype(np.float32)
        return fmt, "colour", a[..., :3]
    if fmt in (2,):  # R32G32B32A32_FLOAT
        return fmt, "colour", px.view(np.float32).reshape(height, width, 4)[..., :3]
    if fmt == 26:  # R11G11B10_FLOAT
        return fmt, "colour", decode_r11g11b10(px[: n * 4]).reshape(height, width, 3)
    if fmt in (27, 28, 29):  # R8G8B8A8
        return fmt, "ldr", px.reshape(height, width, 4)[..., :3].astype(np.float32) / 255
    if fmt in (87, 90, 91):  # B8G8R8A8
        return fmt, "ldr", px.reshape(height, width, 4)[..., 2::-1].astype(np.float32) / 255
    if fmt in (23, 24):  # R10G10B10A2
        v = px.view(np.uint32).reshape(height, width)
        return fmt, "ldr", np.stack([(v >> s) & 1023 for s in (0, 10, 20)], -1).astype(np.float32) / 1023
    if fmt in (19, 20, 21):  # R32G8X24 / D32_FLOAT_S8X24: depth float in the low 4 bytes of 8
        return fmt, "scalar", px.view(np.float32).reshape(height, width, 2)[..., 0]
    if fmt in (39, 40, 41):  # R32 float
        return fmt, "scalar", px.view(np.float32).reshape(height, width)
    if fmt in (44, 45, 46):  # R24G8 / D24S8: 24-bit unorm depth
        return fmt, "scalar", (px.view(np.uint32).reshape(height, width) & 0xFFFFFF).astype(np.float32) / 0xFFFFFF
    if fmt in (33, 34):  # R16G16_FLOAT
        return fmt, "vector", px.view(np.float16).reshape(height, width, 2).astype(np.float32)
    if fmt in (35, 36):  # R16G16_UNORM
        return fmt, "vector", px.view(np.uint16).reshape(height, width, 2).astype(np.float32) / 65535
    if fmt == 37:  # R16G16_SNORM
        return fmt, "vector", px.view(np.int16).reshape(height, width, 2).astype(np.float32) / 32767
    if fmt in (53, 54, 56):  # R16
        return fmt, "scalar", px.view(np.uint16 if fmt != 54 else np.float16).reshape(height, width).astype(np.float32)
    if fmt in (60, 61):  # R8
        return fmt, "scalar", px.reshape(height, width).astype(np.float32) / 255
    raise SystemExit(f"{path.name}: DXGI format {fmt} not handled")


def main() -> int:
    for arg in sys.argv[1:]:
        path = pathlib.Path(arg)
        fmt, kind, a = load(path)
        flat = a.reshape(-1, a.shape[-1]) if a.ndim == 3 else a.reshape(-1, 1)
        stats = ", ".join(f"c{i} min {flat[:, i].min():.6g} max {flat[:, i].max():.6g} mean {flat[:, i].mean():.6g}" for i in range(flat.shape[1]))
        print(f"{path.name}: {a.shape[1]}x{a.shape[0]} format {fmt} ({kind}) {stats}")
        if kind == "colour":
            img = a / (1 + a)
            img = np.clip(img, 0, 1) ** (1 / 2.2)
        elif kind == "ldr":
            img = np.clip(a, 0, 1)
        elif kind == "scalar":
            lo, hi = np.percentile(a, [1, 99])
            img = np.repeat(np.clip((a - lo) / max(hi - lo, 1e-12), 0, 1)[..., None], 3, -1)
        else:  # vector: red / green around grey, scaled to the 99th percentile magnitude
            s = max(np.percentile(np.abs(a), 99), 1e-12)
            img = np.concatenate([np.clip(0.5 + 0.5 * a / s, 0, 1), np.full(a.shape[:2] + (1,), 0.5, np.float32)], -1)
        Image.fromarray((np.nan_to_num(img) * 255).astype(np.uint8)).save(path.with_suffix(".png"))
        print(f"  -> {path.with_suffix('.png')}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
