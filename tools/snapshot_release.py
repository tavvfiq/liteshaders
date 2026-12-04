# Copies the built mod folder (dist/LiteShaders) into releases/<version>/ as the known-good snapshot for
# rollback, refusing to overwrite an existing snapshot, and writes SHA-256 hashes of every file.
#
# usage: python -I tools/snapshot_release.py   (version is read from CURRENT.txt)
import hashlib
import pathlib
import shutil
import sys

ROOT = pathlib.Path(__file__).resolve().parent.parent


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
    if stale:
        print(f"dist is stale ({len(stale)} shader files differ from package/, e.g. {stale[:3]}); run xmake first")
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
