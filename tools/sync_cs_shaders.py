# Copies the Community Shaders (Bottled Shaders fork) HLSL tree into package/Shaders, merged the way
# CS's AIO package is (core package/Shaders + every features/*/Shaders), minus the per-feature .ini
# descriptors which LiteShaders does not use. Records the source commit in package/Shaders/CS_SOURCE.txt.
# The LiteShaders-owned effects live in package/Shaders/LiteShaders and are never touched.
# LiteShaders' own edits to replica files are kept as unified diffs in tools/patches/*.patch
# (paths relative to package/Shaders, a/ b/ prefixes) and re-applied in name order after every sync,
# so refreshing from CS never loses them. Make a patch with tools/make_patch.py (diffs the edited file
# against the pristine CS copy).
#
# usage: python -I tools/sync_cs_shaders.py [path-to-bottled-shaders]
import pathlib
import shutil
import subprocess
import sys

ROOT = pathlib.Path(__file__).resolve().parent.parent
DEST = ROOT / "package" / "Shaders"
OWN = {"LiteShaders"}  # LiteShaders' own folders under Shaders/, preserved


def main() -> int:
    src = pathlib.Path(sys.argv[1] if len(sys.argv) > 1 else ROOT.parent / "bottled-shaders").resolve()
    if not (src / "package" / "Shaders").is_dir():
        print(f"not a CS checkout: {src}")
        return 1

    # clear previously synced content, keep our own folders
    if DEST.exists():
        for child in DEST.iterdir():
            if child.name in OWN:
                continue
            if child.is_dir():
                shutil.rmtree(child)
            else:
                child.unlink()
    DEST.mkdir(parents=True, exist_ok=True)

    trees = [src / "package" / "Shaders"] + sorted(p for p in (src / "features").glob("*/Shaders") if p.is_dir())
    copied = 0
    for tree in trees:
        for f in tree.rglob("*"):
            if not f.is_file():
                continue
            rel = f.relative_to(tree)
            if f.suffix.lower() not in (".hlsl", ".hlsli", ".h"):
                continue  # only shader source: feature textures/LUTs/ini descriptors are CS runtime data
            out = DEST / rel
            out.parent.mkdir(parents=True, exist_ok=True)
            shutil.copy2(f, out)
            copied += 1

    failed = apply_patches()

    commit = subprocess.run(["git", "-C", str(src), "rev-parse", "HEAD"], capture_output=True, text=True).stdout.strip()
    (DEST / "CS_SOURCE.txt").write_text(
        "HLSL in this folder (except LiteShaders/) is copied from Community Shaders / Bottled Shaders,\n"
        "GPL-3.0-or-later, https://github.com/community-shaders/skyrim-community-shaders\n"
        f"source: {src}\ncommit: {commit}\nfiles: {copied}\n",
        encoding="utf-8",
    )
    print(f"synced {copied} files from {src} @ {commit[:12]}")
    return 1 if failed else 0


def apply_patches() -> int:
    """Apply tools/patches/*.patch onto package/Shaders. Returns the number that failed."""
    patches = sorted((ROOT / "tools" / "patches").glob("*.patch"))
    failed = 0
    for patch in patches:
        # autocrlf off: patched files must keep the CS tree's LF endings (Windows git would write CRLF)
        r = subprocess.run(["git", "-c", "core.autocrlf=false", "apply", "--whitespace=nowarn", f"--directory=package/Shaders", str(patch)],
                           cwd=ROOT, capture_output=True, text=True)
        if r.returncode != 0:
            failed += 1
            print(f"PATCH FAILED {patch.name}: {r.stderr.strip()}")
        else:
            print(f"patched {patch.name}")
    return failed


if __name__ == "__main__":
    sys.exit(main())
