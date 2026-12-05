# Source-structure checks for ER Reflections (src/Features/ERReflections.cpp, LiteShaders/ERReflections.hlsl).
# 0.32.1 (in game 2026-12-05): skin looked wet and shiny in any weather. The classic additive pass weighted its mirror
# reflection by the vanilla SSR mask only, which skin normal maps carry (alpha = specular mask), so rough skin got a
# mirror image of the sky / scene in hard-edged patches. With the deferred G-buffer the pass now fades by roughness the
# way TraceMain does (none at 0.2, gone at 0.5).
# Run: python -I tools/test_er_reflections.py
import pathlib
import sys
import traceback

ROOT = pathlib.Path(__file__).resolve().parent.parent
CPP = (ROOT / "src" / "Features" / "ERReflections.cpp").read_text(encoding="utf-8")
HLSL = (ROOT / "package" / "Shaders" / "LiteShaders" / "ERReflections.hlsl").read_text(encoding="utf-8")


def body(text, signature):
    i = text.index("{", text.index(signature))
    depth = 0
    for j in range(i, len(text)):
        depth += {"{": 1, "}": -1}.get(text[j], 0)
        if depth == 0:
            return text[i:j + 1]
    raise AssertionError(f"unbalanced block after {signature}")


def test_classic_pass_fades_by_roughness():
    m = body(HLSL, "float4 main(PSIn i)")
    assert "GBufferNormalRoughness" in m and "smoothstep(0.2, 0.5" in m, "classic pass ignores roughness"
    assert "Params3.y" in m, "roughness fade not gated on the G-buffer being bound"
    assert m.index("smoothstep(0.2, 0.5") < m.index("weight <= 1e-3"), "fade applied after the early-out"


def test_gbuffer_roughness_bound():
    r = body(CPP, "void Run()")
    assert "kRAWINDIRECT_DOWNSCALED" in r, "G-buffer NORMALROUGHNESS not bound to the classic pass"
    assert "PSSetShaderResources(0, 6," in r, "t5 not bound"
    assert "roughness ? 1.0f : 0.0f" in r, "Params3.y not set from the bind"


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
