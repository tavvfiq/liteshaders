# ER GI Volume in the Deferred Composite Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** For pixels written in the deferred pass, add the ER GI Volume bounce in `DeferredCompositeCS` (once per pixel, with the ambient's AO and without double counting SSGI) instead of in the Lighting / RunGrass pixel shaders.

**Architecture:** A composite variant `LS_ER_GI` samples the six GI volumes at CS t30-t35 and ER AO at t36. A runtime bit (`LiteParams::GIParams.w & 4`, "the composite owns the bounce this frame") is set by `ERGIVolume` when the deferred pass runs with that variant and no GI debug view is on; the Lighting PS (DEFERRED variants) and both RunGrass GI paths skip `LsERGIApply::Apply` when it is set. No shader define is stripped: the skip is a uniform branch, so toggling the path never rebuilds shaders.

**Tech Stack:** HLSL (fxc cs_5_0 / ps_5_0), C++23 SKSE plugin (CommonLibSSE-NG, xmake), Python 3 source-structure tests.

**Spec:** Claude doc "LiteShaders: two Elden Ring frame takeaways", Proposal 1 (https://claude.ai/artifact/2xWvhgLgZuzJf5dU4nvzo8), with the user's decisions of 2026-12-06: SSGI replaces the volume where SSGI has data; True PBR question resolved below. Sun test and energy fix: VALIDATION.md 0.32.7-0.32.9.

## Global Constraints

- Version 0.33.0 (minor: deferred pixels change how the bounce is occluded and combined). Semver files: CURRENT.txt, xmake.lua `set_version`, README.md line 3.
- Every replica shader edit (Lighting.hlsl, RunGrass.hlsl, DeferredCompositeCS.hlsl) is recorded with `python -I tools/make_patch.py 97-er-gi-composite DeferredCompositeCS.hlsl Lighting.hlsl RunGrass.hlsl`. LiteShaders-owned files (package/Shaders/LiteShaders/...) need no patch.
- Comments: a plain note at the top of each new file and above each new section (what and why), as the codebase does.
- Never touch game Data, MO2 staging, saves. Commit after each task on branch `er-gi-phase2`, trailer `Co-Authored-By: Claude Opus 5.5 <noreply@anthropic.com>`.
- Forward draws (no DEFERRED, alpha-blended, reflections, first person through `MainView()`) keep the PS bounce unchanged.

## Rulings carried in from the spec

- **True PBR:** the spec's decision ("composite path for PBR pixels only with Include True PBR") rested on "check what ALBEDO holds". ALBEDO holds the indirect diffuse lobe weight x vertex colour for every pixel by the time the composite runs (Lighting.hlsl `outputAlbedo = indirectLobeWeights.diffuse * vertexColor`; ERDeferredLights.hlsli: the light pass rewrites raw PBR material back to lobe weights before SSGI / composite). So PBR pixels take the composite path always; no per-pixel PBR routing.
- **"SSGI replaces the volume where it has data":** SSGI has no confidence channel. Rule: `w = saturate(lum(ssgi) / max(lum(gi), 1e-6))`, `il = lerp(gi, ssgi, w)` (linear radiance). SSGI at or above the bounce wins outright; where SSGI is dark (off-screen, disocclusion) the volume fills in; the sum is never counted twice.
- **Debug views:** stay on the PS path. While `debugView != 0` the ownership bit is cleared, so the existing PS views (and Lighting's `ReasonView` / zeroed MASKS.z) work unchanged. The spec's "move the debug views into the composite" is not needed.
- **Grass root occlusion:** the normal-grass path (`LS_ER_GRASS_LIGHT`) writes `Masks2.x = 1 - erGrassOcclusion` (which already contains vertex AO through `GrassLight.z`); the composite multiplies the bounce by `1 - Masks2.x`. The ambient there already carries `erGrassOcclusion` (MASKS.z is written after it), so the SSGI AO division by `1 - Masks2.x` stays consistent.
- **Vertex AO on Lighting pixels:** the composite bounce takes `1 - Masks2.x` (vertex AO) like the ambient does; the PS bounce never did. Intended (spec: "the same AO as the rest of the ambient").

## Review Focus

1. A frame where the bit is set but the composite does not run with `LS_ER_GI` (variant swapped mid-frame, deferred pass aborted): deferred pixels lose the bounce for that frame; never twice. Verify the bit is computed after `Deferred::Start` (Start runs before `Feature::PrepassAll`) from `Deferred::InPass()` and the compiled variant.
2. ER AO never enabled: the t36 view is null; the composite must read AO 1 (GetDimensions width 0), never 0 (black bounce).
3. Pixels written in the deferred pass by shaders that never had the bounce (DistantTree, deferred Effect, first person): they now get `gi x albedo`. Acceptable where albedo is 0 or the volume is out of range; flag anything else.
4. Without Linear Lighting the PS added the bounce in scene space; the composite adds it as linear radiance. Check the non-LL variant compiles and the difference is a colour-space conversion, not a missing one.
5. Ambient replace > 0 with SSGI off: the composite rebuilds the ambient to scale it; kMAIN must not go negative (the existing `maxScale` clamp).

---

### Task 1: Composite shader applies the bounce

**Files:**
- Create: `package/Shaders/LiteShaders/ERGI/ERGIComposite.hlsli`
- Modify: `package/Shaders/DeferredCompositeCS.hlsl` (LS_SSGI branch ~228-266, the no-SSGI path before `float3 color = linDiffuseColor + specularColor;` ~346)
- Modify: `tools/compile_test.py:532-537` (composite sets)
- Test: `tools/test_er_gi_composite.py` (new)

**Interfaces:**
- Produces (HLSL, namespace `LsERGIComposite`):
  - textures `LsERGICStaticR/G/B` at t30-t32, `LsERGICMovingR/G/B` at t33-t35 (`Texture3D<float4>`), `LsERGICAO` at t36 (`Texture2D<float4>`, ER AO x = AO).
  - `bool Owns()` = `(((uint)LiteParams::GIParams.w) & 4u) != 0 && LiteParams::GIParams.x > 0.0`
  - `float3 Sample(float3 a_posMS, float3 a_n)`: static + moving volume (`LsERGI::SampleGI`, moving only when `GIMisc.w > 0.5`) x `GIParams.x`; same arguments as `LsERGIApply::Apply` uses (`CentreMS`, `StaticDims` 128x128x64, `MovingDims` 64x64x32).
  - `float AOAt(uint2 a_px)`: `lerp(1, LsERGICAO[a_px].x, LiteParams::ERAO.x)`, 1 when t36 is unbound (width 0).
  - `float3 CombineIL(float3 a_giLin, float3 a_ssgiLin)`: the ruling above.
- Consumes: `LiteParams::GIParams/GIEyeMod/GIDynEyeMod/GIMisc/ERAO/RigMisc` (b13, already bound by `Composite()`).

- [ ] **Step 1: Write the failing tests** in `tools/test_er_gi_composite.py` (header comment; same runner block as `tools/test_grass_solid.py`):

```python
def combine_il(gi, ssgi):
    """Reference for LsERGIComposite::CombineIL (linear rgb tuples)."""
    lum = lambda c: 0.2126 * c[0] + 0.7152 * c[1] + 0.0722 * c[2]
    w = min(max(lum(ssgi) / max(lum(gi), 1e-6), 0.0), 1.0)
    return tuple(g + (s - g) * w for g, s in zip(gi, ssgi))

def test_combine_il():
    assert combine_il((0.2, 0.2, 0.2), (0.0, 0.0, 0.0)) == (0.2, 0.2, 0.2)      # no SSGI data: volume
    assert combine_il((0.2, 0.2, 0.2), (0.5, 0.4, 0.3)) == (0.5, 0.4, 0.3)      # SSGI brighter: SSGI only
    assert combine_il((0.0, 0.0, 0.0), (0.1, 0.1, 0.1)) == (0.1, 0.1, 0.1)
    r = combine_il((0.4, 0.4, 0.4), (0.1, 0.1, 0.1))                           # never the sum
    assert 0.1 < r[0] < 0.4

def test_composite_include_and_registers():
    inc = read(SHADERS / "LiteShaders" / "ERGI" / "ERGIComposite.hlsli")
    for t in range(30, 37):
        assert f"register(t{t})" in inc
    assert "float3 CombineIL(" in inc and "bool Owns()" in inc and "float ERAO(" in inc
    cs = read(SHADERS / "DeferredCompositeCS.hlsl")
    assert '#	include "LiteShaders/ERGI/ERGIComposite.hlsli"' in cs
    assert cs.count("LsERGIComposite::Sample(") == 1        # one sample per pixel
    assert "LsERGIComposite::CombineIL(" in cs               # SSGI branch: replace, not add
    assert "LsERGIComposite::Owns()" in cs

def test_compile_sets_cover_er_gi():
    ct = read(TOOLS / "compile_test.py")
    i = ct.index('"DeferredCompositeCS.hlsl":')
    assert "LS_ER_GI" in ct[i:i + 2500]
```

- [ ] **Step 2: Run, expect FAIL.** `python -I tools/test_er_gi_composite.py` → `test_combine_il` passes (reference only), the two source tests fail (file missing).

- [ ] **Step 3: Implement `ERGIComposite.hlsli`** (includes `LiteShaders/LiteParams.hlsli`, `LiteShaders/ERGI/ERGIVolume.hlsli`; guard macro; its own `CentreMS` copy of ERGIApply's, as ERGIApply needs `Permutation` / `FrameBuffer` the CS lacks).

- [ ] **Step 4: Implement the composite blocks** in `DeferredCompositeCS.hlsl` under `#if defined(LS_ER_GI)`, for non-sky pixels (`abs(depth - FarPlaneDepth()) > 1e-6`) when `Owns()`:
  - `gi = Sample(positionWS.xyz, normalWS)` (positionWS is camera-relative: the same space the PS passes as `input.WorldPosition`; confirm against `CentreMS` use).
  - occlusion `occ = (1 - Masks2Texture[px].x) * lerp(1, ERAO(px), LiteParams::RigMisc.x)`.
  - giLin = `ColorManagement::SceneToLinear(gi * albedo) * occ` (albedo is the scene-space lobe weight, as the ambient rebuild uses it).
  - LS_SSGI branch (SSGI ran): `giLin *= multiBounceSSGIAo`; replace `linDiffuseColor += ssgiIl * linAlbedo;` by `linDiffuseColor += CombineIL(giLin, ssgiIl * linAlbedo)` under LS_ER_GI (unchanged otherwise).
  - SSGI not run (no LS_SSGI, or `lsSsgiSize.x == 0`): `linDiffuseColor += giLin`.
  - Ambient replace (`GIParams.y > 0`): scale the rebuilt ambient by `lerp(1, saturate(1 - lum(gi * albedo) / max(lum(ambient), 1e-4)), GIParams.y)` before its AO. With SSGI off this needs the ambient rebuild (DALC chroma x albedo, luma MASKS.z, `maxScale` clamp): factor the LS_SSGI branch's rebuild into one function both paths call; run it only under `[branch] if (GIParams.y > 0)` when SSGI is off.

- [ ] **Step 5: compile_test sets.** Every existing `DeferredCompositeCS.hlsl` set is also compiled with `LS_ER_GI` (add `for e in ([], ["LS_ER_GI"])` to both comprehensions).

- [ ] **Step 6: Run tests and compile.**
  `python -I tools/test_er_gi_composite.py` → all pass.
  `python -I tools/compile_test.py --only DeferredCompositeCS` → all sets pass (count doubles from the current number).

- [ ] **Step 7: Commit** (`feat(er-gi): composite LS_ER_GI variant applies the bounce for deferred pixels`).

### Task 2: C++ wiring (variant, bindings, ownership bit)

**Files:**
- Modify: `src/SharedData.h:119-126`, `src/SharedData.cpp:405-420` (getters)
- Modify: `src/Deferred.h` (declaration), `src/Deferred.cpp` (Variant ~499, ShadersReady defines + log ~523-560, Composite() binds ~404-430)
- Modify: `src/Features/ERGIVolume.cpp` (`ERGIVolume_CompositeWanted`, `PushParams` ~720)
- Test: `tools/test_er_gi_composite.py`

**Interfaces:**
- Consumes: Task 1's registers (t30-t35 GI, t36 ER AO), bit 4 of `GIParams.w`.
- Produces (C++):
  - `std::array<ID3D11ShaderResourceView*, 6> SharedData::ERGIViews();` (the PS t24-t29 set as last bound)
  - `ID3D11ShaderResourceView* SharedData::ERAOView();`
  - `bool ERGIVolume_CompositeWanted();` (free function in ERGIVolume.cpp: `enabled && !failed`)
  - `bool Deferred::CompositeAppliesGI();` (`Enabled() && InPass()` and the ready composite has `erGI`)
  - `constexpr UINT kERGICompositeSlot = 30; constexpr UINT kERAOCompositeSlot = 36;` in Deferred.cpp

- [ ] **Step 1: Failing source tests** appended to `tools/test_er_gi_composite.py`:

```python
def test_cpp_variant_and_bindings():
    d = read(SRC / "Deferred.cpp")
    assert "bool          erGI = false;" in d and 'emplace_back("LS_ER_GI", "")' in d
    assert "kERGICompositeSlot = 30" in d and "kERAOCompositeSlot = 36" in d
    assert d.count("kERGICompositeSlot") >= 3   # constant, bind, unbind
    assert "bool CompositeAppliesGI()" in d and "bool CompositeAppliesGI();" in read(SRC / "Deferred.h")
    sd = read(SRC / "SharedData.h")
    assert "ERGIViews();" in sd and "ERAOView();" in sd

def test_ownership_bit():
    g = read(SRC / "Features" / "ERGIVolume.cpp")
    assert "bool ERGIVolume_CompositeWanted()" in g
    i = g.index("void PushParams(bool a_active)")
    body = g[i:i + 1500]
    assert "Deferred::CompositeAppliesGI()" in body and "s.debugView == 0" in body and "4u" in body
```

- [ ] **Step 2: Run, expect FAIL** on both new tests.
- [ ] **Step 3: Implement.** Variant flag `erGI = ERGIVolume_CompositeWanted()`; define `LS_ER_GI`; log line names it. In `Composite()`: when `ready.erGI`, bind `SharedData::ERGIViews()` at t30 (6) and `SharedData::ERAOView()` at t36 (may be null), unbind both after the dispatch next to the other explicit unbinds (outside StateBackup's t0-t17). `PushParams`: `GIParams.w = inputBits | (a_active && s.debugView == 0 && Deferred::CompositeAppliesGI() ? 4u : 0u)`; keep `inputBits` itself unchanged (status text and `kInputSun` tests read it).
- [ ] **Step 4: Run tests + build.** `python -I tools/test_er_gi_composite.py` pass; `xmake -y` 0 warnings.
- [ ] **Step 5: Commit** (`feat(er-gi): bind the volumes to the composite and publish the ownership bit`).

### Task 3: Pixel shaders hand the bounce over

**Files:**
- Modify: `package/Shaders/LiteShaders/ERGI/ERGIApply.hlsli` (add `bool CompositeOwns()`)
- Modify: `package/Shaders/Lighting.hlsl:3733-3740` (Apply gate), `RunGrass.hlsl` ~833 (PBR grass) and ~1608 (normal grass) Apply gates, `RunGrass.hlsl` ~1658 (`psout.Masks2`)
- Create: `tools/patches/97-er-gi-composite.patch` (make_patch, covers Task 1's composite edit too)
- Test: `tools/test_er_gi_composite.py`

**Interfaces:**
- Consumes: bit 4 of `GIParams.w` (Task 2), `1 - Masks2.x` occlusion contract (Task 1).
- Produces: `bool LsERGIApply::CompositeOwns()` = `(((uint)LiteParams::GIParams.w) & 4u) != 0`.

- [ ] **Step 1: Failing source tests:**

```python
def test_ps_skip_when_composite_owns():
    a = read(SHADERS / "LiteShaders" / "ERGI" / "ERGIApply.hlsli")
    assert "bool CompositeOwns()" in a
    l = read(SHADERS / "Lighting.hlsl")
    i = l.index("// ER GI Volume: one bounce")
    assert "defined(DEFERRED)" in l[i:i + 1200] and "LsERGIApply::CompositeOwns()" in l[i:i + 1200]
    g = read(SHADERS / "RunGrass.hlsl")
    assert g.count("LsERGIApply::CompositeOwns()") >= 2       # PBR grass + normal grass

def test_grass_writes_occlusion_for_composite():
    g = read(SHADERS / "RunGrass.hlsl")
    assert "psout.Masks2 = float4(1.0 - erGrassOcclusion" in g

def test_patch_recorded():
    p = read(ROOT / "tools" / "patches" / "97-er-gi-composite.patch")
    for f in ("DeferredCompositeCS.hlsl", "Lighting.hlsl", "RunGrass.hlsl"):
        assert f in p
    assert "CompositeOwns" in p and "LsERGIComposite" in p
```

- [ ] **Step 2: Run, expect FAIL.**
- [ ] **Step 3: Implement.** Lighting: inside `#if defined(LS_ER_GI)`, `lsGI = 0` without calling Apply when `defined(DEFERRED)` and `CompositeOwns()` (uniform `[branch]`); the vanilla ambient is then left unscaled (the composite does ambient replace). RunGrass: the same gate at both Apply sites (no DEFERRED define exists there: gate on `CompositeOwns()` alone; grass always writes the G-buffer). Normal-grass `psout.Masks2` under `LS_ER_GRASS_LIGHT`: `float4(1.0 - erGrassOcclusion, 0, 0, 0)`; unchanged without it. `erGrassOcclusion` must be in scope there (hoist if needed).
- [ ] **Step 4: Record the patch** `python -I tools/make_patch.py 97-er-gi-composite DeferredCompositeCS.hlsl Lighting.hlsl RunGrass.hlsl`.
- [ ] **Step 5: Run.** `python -I tools/test_er_gi_composite.py`; `python -I tools/compile_test.py --only RunGrass` (1208/1208); `python -I tools/compile_test.py --only Lighting` (>10 min: run in background, expect 2846/2846); full suite `for t in tools/test_*.py`.
- [ ] **Step 6: Commit** (`feat(er-gi): Lighting / RunGrass skip the bounce when the composite owns it`).

### Task 4: Release 0.33.0

**Files:** CURRENT.txt, xmake.lua, README.md (line 3), CHANGELOG.txt, STATE.md, VALIDATION.md, DECISIONS.md (#91: composite ownership bit, rulings above), releases/0.33.0 (snapshot).

- [ ] **Step 1:** Bump to 0.33.0; CHANGELOG entry (what moved, the SSGI rule, grass occlusion, vertex AO, PBR ruling; install line: shader + DLL change, restart).
- [ ] **Step 2:** `xmake -y` (0 warnings), `python -I tools/snapshot_release.py`, `python -I tools/package_release.py`, ship gate `validate_release_tree.py releases/0.33.0/LiteShaders` → PASS, `python -I tools/test_release_layout.py` → pass.
- [ ] **Step 3:** STATE (version, untested in game, next: in-game checks below), VALIDATION (test counts, compile counts), commit (`feat(er-gi): bounce in the deferred composite - 0.33.0`).

**In-game checks after release (user):** GI debug view "GI only" unchanged; strength 0 / 2 A/B on shadowed walls at the sun spot (bounce still visible, no doubling with SSGI on); perf overlay "Deferred composite" vs before (0.19-0.23 ms) and total frame in a grass field; torch interior: bounce on walls next to the torch.
