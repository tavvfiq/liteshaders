# Packs releases/<CURRENT.txt>/ into MO2/Vortex-installable zips.
#   LiteShaders-<ver>.zip          archive root = Data root (SKSE/, Shaders/)
#   LiteShaders-<ver>-symbols.zip  the .pdb only, for crash logs; never installed
# Deterministic (sorted entries, fixed timestamps) and refuses to overwrite an existing archive.
import hashlib, pathlib, sys, zipfile

root = pathlib.Path(__file__).resolve().parent.parent
ver = (root / "CURRENT.txt").read_text(encoding="utf-8").strip()
rel = root / "releases" / ver
BANNED = {"meta.ini", "__folder_managed_by_vortex", "__folder_managed_by_vortex.json"}


def pack(src: pathlib.Path, out: pathlib.Path, allow_pdb: bool):
    if out.exists():
        sys.exit(f"refusing to overwrite {out}")
    files = sorted(p for p in src.rglob("*") if p.is_file())
    for p in files:
        if p.name in BANNED or p.suffix == ".meta" or (p.suffix == ".pdb" and not allow_pdb):
            sys.exit(f"forbidden file in release tree: {p}")
    with zipfile.ZipFile(out, "w", zipfile.ZIP_DEFLATED, compresslevel=9) as z:
        for p in files:
            info = zipfile.ZipInfo(p.relative_to(src).as_posix(), date_time=(2026, 1, 1, 0, 0, 0))
            info.compress_type = zipfile.ZIP_DEFLATED
            info.external_attr = 0o644 << 16
            z.writestr(info, p.read_bytes())
    with zipfile.ZipFile(out) as z:  # read back: CRC check + entry count
        assert z.testzip() is None and len(z.namelist()) == len(files)
    digest = hashlib.sha256(out.read_bytes()).hexdigest()
    print(f"{out.name}  files={len(files)}  sha256={digest}")
    return f"{digest}  {out.name}\n"


# layout gate (0.10.1 / 0.10.2 shipped Shaders\ flattened to the root and every replica failed to open; 0.29.0 adds the
# DLSS DLL that NGX loads from Shaders/LiteShaders/NVIDIA, DECISIONS 78; 0.30.0 the Streamline interposer + DLSS-G runtime)
REQUIRED = ["SKSE/Plugins/CommunityShaders.dll", "Shaders/Lighting.hlsl", "Shaders/Utility.hlsl", "Shaders/LiteShaders/ERTonemap.hlsl",
            "Shaders/LiteShaders/NVIDIA/nvngx_dlss.dll", "Shaders/LiteShaders/NVIDIA/sl.interposer.dll",
            "Shaders/LiteShaders/NVIDIA/nvngx_dlssg.dll"]


def layout_problems(tree: pathlib.Path) -> tuple[list[str], list[str]]:
    """(missing required files, unexpected entries at the tree root)"""
    missing = [r for r in REQUIRED if not (tree / r).is_file()]
    stray = sorted(p.name for p in tree.iterdir() if p.name not in ("SKSE", "Shaders"))
    return missing, stray


if __name__ == "__main__":
    tree = rel / "LiteShaders"
    missing, stray = layout_problems(tree)
    if missing or stray:
        sys.exit(f"bad release layout: missing {missing}, unexpected at root {stray}")
    sums = pack(tree, rel / f"LiteShaders-{ver}.zip", allow_pdb=False)
    sums += pack(rel / "symbols", rel / f"LiteShaders-{ver}-symbols.zip", allow_pdb=True)
    (rel / "ARCHIVES.sha256").write_text(sums, encoding="utf-8")
