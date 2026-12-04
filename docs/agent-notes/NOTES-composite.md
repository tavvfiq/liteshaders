# NOTES-composite: deferred phase B, composite part

Worktree D:\Modding\LiteShaders-wt-composite (from 0.15.0). No version bump, no CHANGELOG / STATE / PLAN / VALIDATION /
CURRENT / DECISIONS edits, no commits. Nothing was run in game. Parallel worktree: LiteShaders-wt-sss (SSS pass before
the composite in Deferred.cpp Composite, Lighting skin path).

## Task 1: SSGI on the composite (done)

Bottled source. LiteShaders' SSGI is the pre-NRD CS port (AO, IL Y, IL CoCg textures). Its matching Bottled is
bottled-shaders a4085e248^ (the commit before "new SSGI and SSR + NRD"):
- src/Deferred.cpp DeferredPasses: depth copy, then `ssgi.DrawSSGI()`, then the composite reads `ssgi.GetOutputTextures()`.
- src/Features/ScreenSpaceGI.cpp DrawSSGI: radiance = `rts[forwardRenderTargets[0]]` (the diffuse-only kMAIN before the
  composite), normals = `rts[NORMALROUGHNESS]`.
- package/Shaders/DeferredCompositeCS.hlsl: SampleSSGI plus the SSGI block (AO / vertex AO, MultiBounceAO, ambient
  rebuilt from MASKS.z, `+= ssgiIl * linAlbedo`).
Current Bottled reads NRD-packed SH, and LiteShaders has no NRD, so the pre-NRD composite is the matching code.

| Piece | LiteShaders |
|---|---|
| Order | Deferred.cpp Composite: depth copy, `ScreenSpaceGI_Deferred::Draw` (SSGI), `DynamicCubemaps::Update`, composite dispatch |
| Radiance | kMAIN before the composite = Lighting DEFERRED diffuse. It has no specular and no IL, so there is one bounce and no feedback (DECISIONS 20 feedback is forward-only). |
| Normals | G-buffer NORMALROUGHNESS replaces normalFromDepth for prefilterNormal t0 and blur t1. The encoding is the same: GBuffer::EncodeNormal in .xy. normalFromDepth is skipped. |
| Apply | DeferredCompositeCS.hlsl `LS_SSGI` block: the a4085e248^ SSGI block (non-IBL ambient), with LiteShaders' AO / IL amounts from b13 LiteParams.SSGI.y/.z (the same as the forward SSGIApply). Unbound textures (SSGI idle this frame) mean the block is skipped. Bottled's own GetDimensions==0 trick is used. |
| Specular occlusion | Inside the DYNAMIC_CUBEMAPS block: current Bottled `GetSpecularOcclusionFromAmbientOcclusion(NdotV, ssgiAo, roughness)`. When SSGI is idle, ssgiAo = 1 gives no change. |
| PS apply off under DEFERRED | ScreenSpaceGI Prepass does not set ExtraShaderDescriptor bit 31 while `Deferred::InPass()`. There is no shader change, and patch 30 stays as it is for the forward fallback. |
| Forward fallback | Deferred off, or not started this frame (for example while the composite compiles): AfterOpaque runs SSGI as before. The next frame's Prepass then sets the bit as before. |
| Composite variant | `LS_SSGI` when SSGI is enabled, not failed, and ER AO is off (`ScreenSpaceGI_Deferred::CompositeWanted`). Toggling recompiles the composite on the pool, and deferred is forward for those frames. |

ER AO vs SSGI under deferred (DECISIONS 27 / 0.6.0 rule: never both):
- ER AO on: SSGI stands down in every mode. There is no LS_SSGI composite variant, no SSGI pass, and no forward bit.
  - ER AO is applied in the Lighting PS (patch 61) to direct light, ambient and indirect specular. In deferred, those terms land in kMAIN, SPECULAR and REFLECTANCE (`indirectLobeWeights.specular *= ...` before `psout.Reflectance`), so the composite carries ER AO through unchanged.
- ER AO off and SSGI on: the composite applies SSGI AO to the rebuilt ambient, and specular occlusion when Dynamic Cubemaps is on. It also adds IL. Vanilla SAO is suppressed as before.

## Task 2: Dynamic Cubemaps (done; untested in game)

Bottled source: src/Features/DynamicCubemaps.cpp/.h, with shaders unchanged in package/Shaders/DynamicCubemaps (already in the
replica). defaultcubemap.dds is copied byte-identical from features/Dynamic Cubemaps/Shaders/DynamicCubemaps.
New: src/Features/DynamicCubemaps.cpp/.h.

| Bottled | LiteShaders |
|---|---|
| UpdateCubemap state machine (capture+infer+irradiance A / BA / BB+publish, reflections cycle when active) | `Step()`, same 6 tasks, same splits (1-2, 2-8, 8-9) |
| UpdateCubemapCapture / Inferrence / Irradiance | `Capture` / `Infer` / `Irradiance`: same bindings and dispatch sizes |
| CompressToBC6H | publish copy (`CopyResource(env*, envFiltered)` + valid flag) only; BC6H encode not ported (shortcut, bandwidth only) |
| PostDeferred PS t30/t31 | same slots (Common DynamicCubemaps.hlsli), bound in `Update` |
| DeferredPasses order (SSGI, SSS, UpdateCubemap, composite) | Deferred.cpp Composite calls `DynamicCubemaps::Update()` after SSGI. The SSS agent's pass goes before it. |
| Composite t5 REFLECTANCE, t6 env, t7 env-reflections, s0 linear | same; s0 = PostProcess::LinearClamp |
| GetComputeMainCompositeInterior (INTERIOR) | no second shader. INTERIOR only swaps EnvReflectionsTexture for EnvTexture in the non-skylighting branch (formulas identical), so interiors bind the env cube at t7 |
| Reset(): activeReflections from ReflectionsPrepasses | `Hooks::LastCubemapFrame().calls > 0` (the same BSCubeMapCamera::RenderCubemap hook, reused, last frame) + kHideSky -> fake, exterior forced |
| MenuOpenClose LoadingMenu reset, calendar jump reset | FrameBoundary poll (as ScreenSpaceGI does), Step |
| HasShaderDefine true (all classes), IsCore | `DYNAMIC_CUBEMAPS` on every replaced class (Utility excluded as for every feature), on by default |
| Util::CompileShader defines | COMPUTESHADER + ENABLE_LL (Linear Lighting), compiled on the ShaderCompiler pool; never REVERSE_Z: depth = forward-convention main depth (D3D::DepthSRV), as in every LiteShaders compute pass |
| DirectXTex DDS load | validated manual DXT1 cube loader (32x32, 6 mips) |
| ENABLESSR, Cubemap Creator | not ported (LiteShaders does not replace ISReflectionsRayTracing; editor) |

Forward path: Bottled has none, but LiteShaders keeps forward as a fallback. With DYNAMIC_CUBEMAPS on, the forward
Lighting / Water read t30/t31, so the BlendedDecals call site (ScreenSpaceGI.cpp thunk) calls `DynamicCubemaps::Update()`
after `Deferred::End()`. It is a no-op when the composite already ran it this frame. It unbinds the render targets first,
because the capture reads kMAIN.

Patch 81 fold retirement: this is already Bottled's way, because the fold sits under `#if !defined(DYNAMIC_CUBEMAPS)`.
- DC on: Lighting DEFERRED writes REFLECTANCE with no fold, and the composite adds `reflectance * DC irradiance`.
- DC off or failed: there is no define, so the fold is back.
  - Feature::Fail clears the shader cache because the feature had defines.
  - The composite variant follows `DynamicCubemaps::Active()`.

Interactions:
- Water-cubemap throttle (Hooks.cpp BSCubeMapCamera_RenderCubemap): DC's Infer reads kREFLECTIONS. With the throttle, one
  face refreshes per frame (6-frame cycle), and DC's own cycle is 3 frames per cube (6 with reflections). Stale faces only
  delay inferred texels. activeReflections still sees >= 1 render call per frame (the held first call is merged into the
  last one).
- IBL (opt-in, forward): with DYNAMIC_CUBEMAPS the replica keeps IBL natively (patch 20's LS_IBL_FORWARD lift is not
  needed). Forward specular uses DynamicCubemaps.hlsli's IBL branch, with EnvIBL t76 unbound (DALCMode 2 as pinned). The
  composite is built without IBL/SKYLIGHTING (non-IBL Bottled branch), so with IBL on the deferred ambient specular and
  the forward ambient specular use different Bottled branches. The follow-up is to bind IBL/Skylighting inputs to the composite.
- ER Reflections: unchanged (additive Fresnel post pass after the composite). With DC on, it adds over DC ambient specular,
  as it already added over the forward ambient-specular term / patch 81 fold. See task 3.

## Task 3: SSR on the composite (stopped: user decision)

Evidence:
- Bottled's composite-side SSR is src/Features/ScreenSpaceReflections.cpp DrawSSR. It needs:
  - an NRD REBLUR_SPECULAR denoiser (`nrdReblurSpecular`, texNRDSpecInput);
  - the NRD guide service;
  - NRD-packed output (`REBLUR_BackEnd_UnpackRadianceAndNormHitDist` in the composite);
  - extern/NRD built by CMake (CMakeLists.txt "NRD — NVIDIA Real-time Denoisers").
- The composite consumes it only inside the DYNAMIC_CUBEMAPS block: `finalIrradiance = lerp(cubemap * SpecCubemapMult, traced, availability)`, weighted by REFLECTANCE.
- LiteShaders has no NRD (xmake, no package).
- ER Reflections (USER-CONFIRMED) is clean-room. It adds `reflection * Schlick(0.04) * SSR mask` onto kMAIN after the composite and does not read REFLECTANCE / roughness.

Options:
- A. Keep ER Reflections as it is (recommended until A/B in game). It costs nothing and is confirmed. Its one known overlap is that on glossy pixels it adds to the composite's ambient specular, as it did in forward.
- B. Make ER Reflections the composite's reflection term.
  - Its trace runs inside DeferredPasses before the composite (Bottled ssr.DrawSSR position) and outputs radiance + hit availability.
  - The composite uses Bottled's SSR formula in the DC block (lerp with the cube, times REFLECTANCE). This removes the overlap and makes reflections material-aware (F0 / roughness).
  - Costs: the trace sees the pre-composite kMAIN (no specular in reflections, like Bottled), and the look changes from the confirmed one.
- C. Port Bottled SSR with NRD. This adds a new third-party native dependency (NRD SDK into xmake) and the NRD guide service. It is the largest option, and without REBLUR the output is the raw noisy trace.

## Resources

| Resource | Owner |
|---|---|
| PS t30 (env-reflections cube), t31 (env cube) | DynamicCubemaps (Bottled PostDeferred slots; free in every replaced class) |
| Composite CS t5 REFLECTANCE, t6 env, t7 env-refl / env (interior), s0 | Deferred.cpp (Bottled slots) |
| Composite CS t25-t27 SSGI AO / IL Y / IL CoCg | Deferred.cpp kSSGISlot (past every Bottled composite slot t0-t24) |
| Composite CS b13 | LiteParams (SharedData::LiteCB), read-only |
| DC compute: CS t0-t2, u0-u3, b0, s0 + b4-b6/b12 | inside its own StateBackup |
| New b6 offsets / b13 bytes / render targets / descriptor bits | none (offset guard: []) |
| GPU memory | 6 R16G16B16A16 (about 4.2 MB each) + 4 R11G11B10 (about 2.1 MB each) 256x256 cubes with 9 mips, about 33 MB |

## Files

- src/Deferred.cpp (Variant ssgi + dynamicCubemaps, SSGI + DC calls, t5-t7 / t25-t27 / b13 / s0 binds)
- src/Features/ScreenSpaceGI.cpp/.h (Run / DrawForComposite, G-buffer normals, Prepass gate; header new)
- src/Features/DynamicCubemaps.cpp/.h (new)
- src/SharedData.cpp/.h (LiteCB(), InInterior())
- package/Shaders/DeferredCompositeCS.hlsl, tools/patches/85-deferred-composite.patch (new, after 81)
- package/Shaders/DynamicCubemaps/defaultcubemap.dds (Bottled asset, sync_cs_shaders.py copies only .hlsl/.hlsli/.h)
- tools/compile_test.py (composite LS_SSGI x DYNAMIC_CUBEMAPS sets, DC compute cases, DYNAMIC_CUBEMAPS sets for Lighting / RunGrass / Water / Effect / DistantTree)

Merge note: if the SSS worktree adds a composite patch numbered below 85, regenerate 85 after the merge
(`python -I tools/make_patch.py 85-deferred-composite DeferredCompositeCS.hlsl`) and re-run the round-trip check.

## Tests

- Build: `xmake f -p windows -a x64 -m releasedbg -y`, `xmake -y -j 4`: build ok, no errors or warnings outside minhook.
- `--only DeferredCompositeCS`: 16/16. `--only DynamicCubemaps`: 16/16.
- DYNAMIC_CUBEMAPS sets only (scratch subset of compile_test CASES, VS+PS, with and without ENABLE_LL):
  - RunGrass / Water / Effect / DistantTree: 104/104.
  - Lighting: 96/96.
  - The full Lighting suite was not run: Lighting.hlsl is unchanged.
- Offset guard: [].
- Round-trip (pristine Bottled + all patches via make_patch.base_copy '99-zz'): DeferredCompositeCS.hlsl IDENTICAL, Lighting.hlsl IDENTICAL.

## In-game checks (when the user runs it)

Log lines:
- `[DynamicCubemaps] resources made: 256x256 cubes, 9 mips`
- `[DynamicCubemaps] running`
- `[Deferred] composite ready (..., SSGI x, Dynamic Cubemaps true)`

What to look at:
- PBR metal / glossy ambient reflections with DC on and off. Off must look like 0.15.0.
- SSGI on (ER AO off): AO/IL in deferred against forward.
- Water with DC.
- Interior / exterior transitions.
