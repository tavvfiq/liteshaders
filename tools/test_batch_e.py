# Source-structure checks for review round E (docs/REVIEW-2026-12-05-features.md LIGHT-1): no compute-shader compile on
# the render thread. HiZ Occlusion, Light Limit Fix, SSGI, Skylighting and IBL queue theirs on the ShaderCompiler pool
# (PostProcess::AsyncComputeSet), start it from FrameBoundary (main menu on), and idle until the set is ready.
# Run: python -I tools/test_batch_e.py
import pathlib
import re
import sys
import traceback

SRC = pathlib.Path(__file__).resolve().parent.parent / "src"

FEATURES = ["HiZOcclusion", "LightLimitFix", "ScreenSpaceGI", "Skylighting", "IBL"]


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


# the shared helper: pool compile, render-thread hand-over, enqueue outside its own lock
def test_light1_async_compute_set_helper():
    h = read("PostProcess.h")
    assert "class AsyncComputeSet" in h and "Poll(" in h, "no AsyncComputeSet helper"
    poll = body(read("PostProcess.cpp"), "AsyncComputeSet::State AsyncComputeSet::Poll(")
    assert "ShaderCompiler::Enqueue(" in poll, "the helper does not compile on the pool"
    assert "CreateComputeShader" in poll, "the helper does not build the shader objects on the pool"
    # Enqueue after the lock scope closes: the job takes the same lock when it finishes
    i = poll.index("ShaderCompiler::Enqueue(")
    assert "scoped_lock" in poll[:i] and poll[:i].count("{") > poll[:i].count("}") and "}\n" in poll[poll.index("scoped_lock"):i], "Enqueue under the helper's lock"


def test_light1_no_render_thread_compile_in_features():
    for f in FEATURES:
        s = read(f"Features/{f}.cpp")
        assert "ShaderCompiler::Compile(" not in s, f"{f} still calls ShaderCompiler::Compile on the render thread"
        assert "PostProcess::CompileCS(" not in s, f"{f} still calls PostProcess::CompileCS on the render thread"
        assert ".Poll(" in s, f"{f} does not use the async compute set"


def test_light1_compile_started_from_frame_boundary():
    for f in FEATURES:
        s = read(f"Features/{f}.cpp")
        fb = body(s, "void FrameBoundary() override")
        assert "PollShaders(" in fb, f"{f}: the compile is not started before the first world frame"


def test_light1_setup_no_longer_compiles():
    for f in ("Skylighting", "IBL"):
        setup = body(read(f"Features/{f}.cpp"), "void SetupResources() override")
        assert "CompileCS()" not in setup, f"{f}: SetupResources still compiles on the render thread"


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
