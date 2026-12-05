# Source-structure checks for review round D (docs/REVIEW-2026-12-05-features.md: FX-2, ER-6). One test per finding.
# Run: python -I tools/test_batch_d.py
import pathlib
import re
import sys
import traceback

SRC = pathlib.Path(__file__).resolve().parent.parent / "src"


def body(text, signature):
    """Text of the brace block that follows the first occurrence of signature."""
    i = text.index(signature)
    i = text.index("{", i)
    depth = 0
    for j in range(i, len(text)):
        depth += {"{": 1, "}": -1}.get(text[j], 0)
        if depth == 0:
            return text[i:j + 1]
    raise AssertionError(f"unbalanced block after {signature}")


def read(rel):
    return (SRC / rel).read_text(encoding="utf-8")


# FX-2: until the first publish (compiling, waiting for the engine cube) PS t30 / t31 and the composite's t6 / t7 were
# null (black ambient specular / interior water reflections); they get a fallback cube, and t7 falls back to env as the
# PS path does
def test_fx2_cubemap_fallback_before_first_publish():
    s = read("Features/DynamicCubemaps.cpp")
    fb = body(s, "ID3D11ShaderResourceView* Fallback() const")
    assert "defaultCubemap" in fb and "kREFLECTIONS" in fb, "no default / engine cube fallback"
    up = body(s, "void Update()")
    assert "Fallback()" in up, "PS t30 / t31 still null before the first publish"
    assert up.index("EnsureResources()") < up.index("ShadersReady()"), "the default cube is only loaded after the compile"
    assert "Fallback()" in body(s, "ID3D11ShaderResourceView* EnvSRV() const"), "composite t6 null before the first publish"
    assert "EnvSRV()" in body(s, "ID3D11ShaderResourceView* EnvReflectionsSRV() const"), "composite t7 does not fall back to env"


# ER-6: ERFogVanilla (b13) and Running() were decided from the previous frame: one unfogged frame when the fog stops
# (map, rebuild, missing target) and one double-fogged frame when it starts. Decide and upload in the frame it runs.
def test_er6_fog_flag_decided_in_the_same_frame():
    s = read("Features/ERVolumetricFog.cpp")
    fbd = body(s, "void FrameBoundary() override")
    assert "PushLite(false)" in fbd and "lastFrame + 1 == frame" not in fbd, "b13 still predicted from the previous frame"
    ao = body(s, "void AfterOpaque()")
    assert ao.count("SharedData::FlushLite()") >= 2, "the run / idle decision is not uploaded before ISSAOComposite (both paths)"
    assert re.search(r"bool Running\(\) const \{[^}]*lastFrame == frame", s), "Running() still true one frame after the fog stopped"
    sd = read("SharedData.cpp")
    assert "Upload(g_liteCB.Get(), g_liteMirror)" in body(sd, "void FlushLite()"), "no immediate b13 upload"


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
