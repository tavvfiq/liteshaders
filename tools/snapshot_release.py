# Copies the built mod folder (dist/LiteShaders) into releases/<version>/ as the known-good snapshot for
# rollback, refusing to overwrite an existing snapshot, and writes SHA-256 hashes of every file.
#
# usage: python -I tools/snapshot_release.py   (version is read from CURRENT.txt)
import hashlib
import pathlib
import shutil
import sys

ROOT = pathlib.Path(__file__).resolve().parent.parent
# shipped NVIDIA files (dist path under the mod root) and the pinned third_party/ file each must equal (DECISIONS 78)
NVIDIA = {"Shaders/LiteShaders/NVIDIA/nvngx_dlss.dll": "third_party/nvidia/dlss/bin/nvngx_dlss.dll",
          "Shaders/LiteShaders/NVIDIA/DLSS-LICENSE.txt": "third_party/nvidia/dlss/LICENSE.txt",
          "Shaders/LiteShaders/NVIDIA/NVAPI-LICENSE.txt": "third_party/nvidia/nvapi/License.txt",
          # Streamline runtime for frame generation (0.30.0), from the pinned SDK zip (files_in_extract pins)
          "Shaders/LiteShaders/NVIDIA/sl.interposer.dll": "third_party/nvidia/streamline/sdk/bin/x64/sl.interposer.dll",
          "Shaders/LiteShaders/NVIDIA/sl.common.dll": "third_party/nvidia/streamline/sdk/bin/x64/sl.common.dll",
          "Shaders/LiteShaders/NVIDIA/sl.dlss_g.dll": "third_party/nvidia/streamline/sdk/bin/x64/sl.dlss_g.dll",
          "Shaders/LiteShaders/NVIDIA/sl.reflex.dll": "third_party/nvidia/streamline/sdk/bin/x64/sl.reflex.dll",
          "Shaders/LiteShaders/NVIDIA/sl.pcl.dll": "third_party/nvidia/streamline/sdk/bin/x64/sl.pcl.dll",
          "Shaders/LiteShaders/NVIDIA/nvngx_dlssg.dll": "third_party/nvidia/streamline/sdk/bin/x64/nvngx_dlssg.dll",
          "Shaders/LiteShaders/NVIDIA/STREAMLINE-LICENSE.txt": "third_party/nvidia/streamline/sdk/license.txt",
          "Shaders/LiteShaders/NVIDIA/REFLEX-LICENSE.txt": "third_party/nvidia/streamline/sdk/bin/x64/reflex.license.txt"}


def stale_nvidia(src: pathlib.Path) -> list[str]:
    """Shipped NVIDIA files missing from src or differing from their pinned third_party/ copy."""
    return [d for d, p in NVIDIA.items()
            if not ((src / d).is_file() and (ROOT / p).is_file() and (src / d).read_bytes() == (ROOT / p).read_bytes())]


def main() -> int:
    version = (ROOT / "CURRENT.txt").read_text(encoding="utf-8").strip()
    src = ROOT / "dist" / "LiteShaders"
    dst = ROOT / "releases" / version
    if not (src / "SKSE" / "Plugins" / "CommunityShaders.dll").is_file():
        print(f"no build in {src}; run xmake first")
        return 1
    if dst.exists():
        print(f"{dst} already exists; bump CURRENT.txt instead of overwriting a snapshot")
        return 1
    # dist is filled at build time: shaders edited after the last xmake would ship stale (0.12.0 did: every Lighting
    # shader failed in game). Refuse unless every package/Shaders file is byte-identical in dist.
    stale = [f.relative_to(ROOT / "package").as_posix() for f in sorted((ROOT / "package" / "Shaders").rglob("*"))
             if f.is_file() and not ((src / f.relative_to(ROOT / "package")).is_file() and
                                     (src / f.relative_to(ROOT / "package")).read_bytes() == f.read_bytes())]
    stale += stale_nvidia(src)
    if stale:
        print(f"dist is stale ({len(stale)} files differ from package/ or third_party/nvidia, e.g. {stale[:3]}); run xmake first")
        return 1
    # symbols go to a separate folder (ship-gate rule: no .pdb inside the mod tree); keep them for crash logs
    shutil.copytree(src, dst / "LiteShaders", ignore=shutil.ignore_patterns("*.pdb"))
    (dst / "symbols").mkdir()
    for pdb in (src / "SKSE" / "Plugins").glob("*.pdb"):
        shutil.copy2(pdb, dst / "symbols" / pdb.name)
    lines = []
    for f in sorted(dst.rglob("*")):
        if f.is_file() and f.name not in ("SHA256SUMS.txt", "VERSION.txt"):
            lines.append(f"{hashlib.sha256(f.read_bytes()).hexdigest()}  {f.relative_to(dst).as_posix()}")
    (dst / "SHA256SUMS.txt").write_text("\n".join(lines) + "\n", encoding="utf-8")
    (dst / "VERSION.txt").write_text(f"{version}\n", encoding="utf-8")
    print(f"snapshot {dst} ({len(lines)} files)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
