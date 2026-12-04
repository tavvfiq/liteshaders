# Writes tools/patches/<name>.patch = diff of edited replica files in package/Shaders against the pristine
# Community Shaders copy (bottled-shaders package/Shaders or features/*/Shaders), with a/ b/ paths relative to
# package/Shaders so sync_cs_shaders.py can re-apply it after a refresh.
# The base is the pristine copy plus every tools/patches/*.patch that sorts before <name> (sync applies them in
# name order), so several patches can edit the same file without repeating each other's hunks.
# shortcut: the edited side is the whole working file, so regenerating an earlier patch picks up later patches'
# edits too; to change an earlier patch, sync first (pristine + patches), edit, then regenerate in name order.
#
# usage: python -I tools/make_patch.py <name> <relative file> [<relative file> ...] [--cs PATH]
import argparse
import pathlib
import shutil
import subprocess
import sys
import tempfile

ROOT = pathlib.Path(__file__).resolve().parent.parent
SHADERS = ROOT / "package" / "Shaders"


def pristine(cs: pathlib.Path, rel: str) -> pathlib.Path | None:
    for tree in [cs / "package" / "Shaders"] + sorted(cs.glob("features/*/Shaders")):
        if (tree / rel).is_file():
            return tree / rel
    return None


def base_copy(src: pathlib.Path, rel: str, name: str, tmp: pathlib.Path) -> pathlib.Path | None:
    """Pristine file plus the patches sync applies before <name> (same git apply flags as sync)."""
    out = tmp / rel
    out.parent.mkdir(parents=True, exist_ok=True)
    shutil.copy2(src, out)
    for patch in sorted((ROOT / "tools" / "patches").glob("*.patch")):
        if patch.stem >= name:
            continue
        r = subprocess.run(["git", "-c", "core.autocrlf=false", "apply", "--whitespace=nowarn", f"--include={rel}", str(patch)],
                           cwd=tmp, capture_output=True, text=True)
        if r.returncode != 0:
            print(f"{patch.name} does not apply to pristine {rel}: {r.stderr.strip()}")
            return None
    return out


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("name")
    ap.add_argument("files", nargs="+")
    ap.add_argument("--cs", default=str(ROOT.parent / "bottled-shaders"))
    a = ap.parse_args()
    cs = pathlib.Path(a.cs).resolve()
    out = []
    tmp = pathlib.Path(tempfile.mkdtemp())
    for rel in a.files:
        rel = rel.replace("\\", "/")
        src = pristine(cs, rel)
        if src is None:
            print(f"no pristine copy of {rel} in {cs}")
            return 1
        src = base_copy(src, rel, a.name, tmp)
        if src is None:
            return 1
        r = subprocess.run(["git", "diff", "--no-index", "--no-color", str(src), str(SHADERS / rel)], capture_output=True, text=True)
        if r.returncode not in (0, 1):
            print(r.stderr)
            return 1
        text = r.stdout
        if not text:
            print(f"{rel}: unchanged")
            continue
        # rewrite absolute paths to a/<rel> b/<rel>
        lines = []
        for line in text.splitlines(keepends=True):
            if line.startswith("diff --git"):
                line = f"diff --git a/{rel} b/{rel}\n"
            elif line.startswith("--- "):
                line = f"--- a/{rel}\n"
            elif line.startswith("+++ "):
                line = f"+++ b/{rel}\n"
            lines.append(line)
        out.append("".join(lines))
    shutil.rmtree(tmp, ignore_errors=True)
    patch = ROOT / "tools" / "patches" / f"{a.name}.patch"
    patch.write_text("".join(out), encoding="utf-8", newline="\n")
    print(f"wrote {patch} ({len(out)} files)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
