# Tests for the release gates: tools/package_release.py layout gate must require the shipped NVIDIA DLL, and
# tools/snapshot_release.py must call dist stale when its NVIDIA files differ from the pinned third_party/ copies.
# Run: python -I tools/test_release_layout.py
import pathlib
import shutil
import sys
import tempfile
import traceback

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))
import package_release as pr  # noqa: E402
import snapshot_release as sr  # noqa: E402

ROOT = pathlib.Path(__file__).resolve().parent.parent
NV = "Shaders/LiteShaders/NVIDIA/nvngx_dlss.dll"


def test_layout_requires_nvngx():
    missing, stray = pr.layout_problems(ROOT / "releases" / "0.28.2" / "LiteShaders")
    assert NV in missing, missing
    assert not stray, stray


def test_layout_passes_with_nvngx():
    with tempfile.TemporaryDirectory() as d:
        tree = pathlib.Path(d) / "LiteShaders"
        for r in pr.REQUIRED:
            (tree / r).parent.mkdir(parents=True, exist_ok=True)
            (tree / r).write_bytes(b"x")
        assert pr.layout_problems(tree) == ([], [])


def test_stale_flags_changed_nvidia_dll():
    pinned = ROOT / "third_party" / "nvidia" / "dlss" / "bin" / "nvngx_dlss.dll"
    with tempfile.TemporaryDirectory() as d:
        src = pathlib.Path(d) / "LiteShaders"
        (src / NV).parent.mkdir(parents=True)
        (src / NV).write_bytes(b"not the pinned dll")
        assert NV in sr.stale_nvidia(src)
        shutil.copy2(pinned, src / NV)
        assert NV not in sr.stale_nvidia(src)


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
