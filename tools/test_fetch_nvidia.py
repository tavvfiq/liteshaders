# Tests for tools/fetch_nvidia.py: the pinned NVIDIA SDK fetch (DLSS SDK, NVAPI, Streamline) must refuse any file whose
# SHA-256 differs from tools/nvidia_pins.json, keep every destination under third_party/nvidia/, and report what is missing.
# Run: python -I tools/test_fetch_nvidia.py
import hashlib
import json
import pathlib
import sys
import tempfile
import traceback

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))
import fetch_nvidia as fn  # noqa: E402

ROOT = pathlib.Path(__file__).resolve().parent.parent


def test_hash_mismatch_rejected():
    with tempfile.TemporaryDirectory() as d:
        tmp = pathlib.Path(d) / "dl.part"
        tmp.write_bytes(b"not the pinned bytes")
        dest = pathlib.Path(d) / "out" / "file.dll"
        good = hashlib.sha256(b"pinned bytes").hexdigest()
        assert not fn.verify(tmp, good)
        assert not fn.install(tmp, dest, good)  # refused: nothing moved into place
        assert not dest.exists()
        right = hashlib.sha256(tmp.read_bytes()).hexdigest()
        assert fn.verify(tmp, right) and fn.install(tmp, dest, right) and dest.is_file()


def test_pins_schema():
    pins = json.loads((ROOT / "tools" / "nvidia_pins.json").read_text(encoding="utf-8"))
    assert pins["files"], "no pinned files"
    for p in pins["files"]:
        assert p["url"].startswith("https://"), p
        assert len(p["sha256"]) == 64 and all(c in "0123456789abcdef" for c in p["sha256"]), p
        dest = (ROOT / p["dest"]).resolve()
        assert (ROOT / "third_party" / "nvidia").resolve() in dest.parents, p


def test_check_reports_missing():
    pins = {"files": [{"url": "https://example.invalid/a", "dest": "third_party/nvidia/x/a.h", "sha256": "0" * 64},
                      {"url": "https://example.invalid/b", "dest": "third_party/nvidia/x/b.lib", "sha256": "0" * 64}]}
    with tempfile.TemporaryDirectory() as d:
        missing = fn.check(pins, root=pathlib.Path(d))
        assert sorted(missing) == ["third_party/nvidia/x/a.h", "third_party/nvidia/x/b.lib"], missing


def test_extracted_file_hash_mismatch_fails():
    # files shipped out of an extracted zip are pinned one by one (Phase 3 ships Streamline's runtime DLLs)
    with tempfile.TemporaryDirectory() as d:
        root = pathlib.Path(d)
        z = root / "third_party/nvidia/s/sdk.zip"
        z.parent.mkdir(parents=True)
        z.write_bytes(b"zip")
        inner = root / "third_party/nvidia/s/sdk/bin/x64/sl.interposer.dll"
        inner.parent.mkdir(parents=True)
        inner.write_bytes(b"pinned dll")
        pins = {"files": [{"url": "https://example.invalid/z", "dest": "third_party/nvidia/s/sdk.zip",
                           "sha256": hashlib.sha256(b"zip").hexdigest(), "extract": "third_party/nvidia/s/sdk",
                           "files_in_extract": [{"path": "bin/x64/sl.interposer.dll",
                                                 "sha256": hashlib.sha256(b"pinned dll").hexdigest()}]}]}
        assert fn.check(pins, root=root) == []
        inner.write_bytes(b"altered dll")
        assert fn.check(pins, root=root) == ["third_party/nvidia/s/sdk/bin/x64/sl.interposer.dll"]


def test_marker_hash_mismatch_reextracts():
    # a re-pinned zip must be extracted again: the marker holds the zip hash it was extracted from
    with tempfile.TemporaryDirectory() as d:
        root = pathlib.Path(d)
        p = {"dest": "third_party/nvidia/s/sdk.zip", "sha256": "a" * 64, "extract": "third_party/nvidia/s/sdk"}
        assert fn.needs_extract(p, root)  # no marker
        (root / p["extract"]).mkdir(parents=True)
        (root / p["extract"] / ".extracted").write_text("b" * 64, encoding="utf-8")
        assert fn.needs_extract(p, root)  # extracted from another zip
        (root / p["extract"] / ".extracted").write_text("a" * 64, encoding="utf-8")
        assert not fn.needs_extract(p, root)


def test_zip_slip_rejected():
    import zipfile
    with tempfile.TemporaryDirectory() as d:
        z = pathlib.Path(d) / "evil.zip"
        with zipfile.ZipFile(z, "w") as w:
            w.writestr("../escape.txt", "x")
        assert not fn.extract(z, pathlib.Path(d) / "out")
        assert not (pathlib.Path(d) / "escape.txt").exists()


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
