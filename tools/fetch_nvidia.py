# Fetches the NVIDIA SDK files LiteShaders builds against (DLSS SDK / NGX, NVAPI, Streamline) into third_party/nvidia/,
# each pinned by SHA-256 in tools/nvidia_pins.json. Official, unmodified files only; nothing is committed to git.
#   python -I tools/fetch_nvidia.py            download what is missing or wrong, verify every file
#   python -I tools/fetch_nvidia.py --check    exit 0 only if every pinned file is present with its hash (xmake before_build)
#   python -I tools/fetch_nvidia.py --pin      (maintainer) download every URL and write its hash into the pins file
# A download goes to <dest>.part, is hashed, and only then renamed into place; zips extract only inside their folder.
import hashlib
import json
import pathlib
import shutil
import subprocess
import sys
import zipfile

ROOT = pathlib.Path(__file__).resolve().parent.parent
PINS = ROOT / "tools" / "nvidia_pins.json"


# ---- hashing / install: a file reaches its destination only with the pinned hash ----
def sha256(path: pathlib.Path) -> str:
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def verify(path: pathlib.Path, expected: str) -> bool:
    return path.is_file() and sha256(path) == expected


def install(tmp: pathlib.Path, dest: pathlib.Path, expected: str) -> bool:
    if not verify(tmp, expected):
        return False
    dest.parent.mkdir(parents=True, exist_ok=True)
    tmp.replace(dest)
    return True


# ---- zip extraction that refuses entries leaving the target folder ----
def extract(zip_path: pathlib.Path, target: pathlib.Path) -> bool:
    target = target.resolve()
    with zipfile.ZipFile(zip_path) as z:
        names = z.namelist()
        if any(target not in (target / n).resolve().parents and (target / n).resolve() != target for n in names):
            return False
        z.extractall(target)
    return True


# ---- pins ----
def load_pins() -> dict:
    return json.loads(PINS.read_text(encoding="utf-8"))


def check(pins: dict, root: pathlib.Path = ROOT) -> list[str]:
    """Pinned files that are missing or whose hash differs."""
    return [p["dest"] for p in pins["files"] if not verify(root / p["dest"], p["sha256"])]


# curl (Windows 10+ ships curl.exe): this machine's Python 3.10 cannot verify GitHub's certificate chain through urllib;
# the SHA-256 pin, not the transport, is what makes a file trusted
def download(url: str, tmp: pathlib.Path) -> None:
    tmp.parent.mkdir(parents=True, exist_ok=True)
    curl = shutil.which("curl") or shutil.which("curl.exe")
    if not curl:
        sys.exit("curl not found (needed to download the NVIDIA SDK files)")
    subprocess.run([curl, "-fsSL", "--retry", "3", "-A", "fetch_nvidia", "-o", str(tmp), url], check=True)


def fetch(pins: dict) -> int:
    bad = 0
    for p in pins["files"]:
        dest = ROOT / p["dest"]
        if not verify(dest, p["sha256"]):
            tmp = dest.with_name(dest.name + ".part")
            download(p["url"], tmp)
            if not install(tmp, dest, p["sha256"]):
                print(f"HASH MISMATCH {p['url']} (expected {p['sha256']}, got {sha256(tmp)}); not installed")
                tmp.unlink(missing_ok=True)
                bad += 1
                continue
            print(f"ok {p['dest']}")
        if p.get("extract") and not (ROOT / p["extract"] / ".extracted").is_file():
            if not extract(dest, ROOT / p["extract"]):
                print(f"REFUSED zip with paths outside {p['extract']}: {dest}")
                bad += 1
                continue
            (ROOT / p["extract"] / ".extracted").write_text(p["sha256"], encoding="utf-8")
            print(f"extracted {p['dest']} -> {p['extract']}")
    return bad


def pin(pins: dict) -> None:
    for p in pins["files"]:
        tmp = ROOT / (p["dest"] + ".part")
        download(p["url"], tmp)
        p["sha256"] = sha256(tmp)
        tmp.unlink()
        print(f"{p['sha256']}  {p['dest']}")
    PINS.write_text(json.dumps(pins, indent=2) + "\n", encoding="utf-8")


if __name__ == "__main__":
    pins = load_pins()
    if "--pin" in sys.argv:
        pin(pins)
        sys.exit(0)
    if "--check" in sys.argv:
        missing = check(pins)
        for m in missing:
            print(f"missing or wrong hash: {m}")
        sys.exit(1 if missing else 0)
    sys.exit(1 if fetch(pins) else 0)
