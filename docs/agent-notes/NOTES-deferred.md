# NOTES-deferred: Bottled hybrid deferred as LiteShaders' main path, phase A

Worktree: D:\Modding\LiteShaders-wt-deferred (from 0.14.1). No version bump, no CHANGELOG / STATE / PLAN / VALIDATION /
CURRENT edits, no commits. Nothing was run in game.

## What was ported (Bottled source -> LiteShaders file)

| Piece | Bottled | LiteShaders |
|---|---|---|
| G-buffer slots + formats | src/Deferred.h defines, Deferred::SetupResources / SetupRenderTarget | src/Deferred.cpp `kGBuffer`, `EnsureTargets` (made on the first deferred frame, re-made on a kMAIN size change) |
| Slot swap 2-7, SRTM_CLEAR | Deferred::StartDeferred | `DeferredFeature::Start` (called from Hooks.cpp Main_RenderWorld_Start) |
| Prepass between swap and blend override | StartDeferred -> PrepassPasses -> OverrideBlendStates | Hooks.cpp Main_RenderWorld_Start: `Deferred::Start`, `Feature::PrepassAll`, `Deferred::OverrideBlendStates` |
| Blend-state table override / reset | Deferred::OverrideBlendStates / ResetBlendStates, BlendStates (RelocationID 524749 / 411364) | `DeferredFeature::OverrideBlendStates`, `Restore` |
| End + composite | Main_RenderWorld_BlendedDecals -> EndDeferred -> DeferredPasses | ScreenSpaceGI.cpp BlendedDecals thunk -> `Deferred::End` -> `Restore(true)` -> `Composite` |
| Final opaque depth -> z-prepass copy | DeferredPasses (`sceneDepthFinal` copy) | `Composite` (CopyResource kMAIN -> kPOST_ZPREPASS_COPY) |
| Composite dispatch + bindings | DeferredPasses (t0-t4, t14, u0-u2, CS b12), GetComputeMainComposite | `Composite`, `ShadersReady` (pool compile, COMPUTESHADER like Bottled Util::CompileShader) |
| Deferred descriptor bit per draw | State::ModifyShaderLookup (`deferredPass`) | Hooks.cpp BSShader_BeginTechnique: `g_lookupPixel |= Deferred::PixelBit(...)` while `Deferred::InPass()` |
| DEFERRED define | ShaderCache.cpp Get{Lighting,Effect,DistantTree}ShaderDefines | src/ShaderDefines.cpp LightingDefines / EffectDefines / DistantTreeDefines |
| UAV on kMAIN / normals / normals swap / motion vectors | Hooks.cpp CreateRenderTarget_Main / _Normals / _NormalsSwap / _MotionVectors + State::ModifyRenderTarget | Deferred.cpp `CreateRenderTarget<>` (InstallHooks) |
| Typed UAV load check | State::CheckTypedUAVLoadSupport | `EnsureTargets` (kMAIN format, Fail -> forward) |
| Restore on safety paths | - (Bottled has none) | `Deferred::Abort` at Main_RenderWorld return, `FailedFrameBoundary` |

Not ported: Main_RenderShadowMaps / EarlyPrepasses / CopyShadowLightData (ShadowCapture.cpp already owns t98),
PostWater_SetCamera (View Atmosphere), the INTERIOR composite variant (INTERIOR changes only the Dynamic Cubemaps branch),
debug views, NRD guides, SSS, Capsule Shadows, Physical Sky, Sky's deferred bit (Sky.hlsl DEFERRED only removes the
CLOUD_SHADOWS output and a PHYSICAL_SKY sun path; LiteShaders has neither, so the Sky variant would compile identical code).

## Switch

Feature "Deferred rendering" (Settings key `Deferred`, `enabled` default true). Off = forward, no restart: the switch is
read at Main_RenderWorld_Start each frame; G-buffer slots are only created on the first deferred frame. The UAV flags on
kMAIN / normals / motion vectors are added at render-target creation whatever the switch says (resource flag only, no
rendering change), so turning deferred on later works without a restart.
Deferred stays forward (status in the menu, log line) when: the BlendedDecals hook or the render-target hooks did not
verify, Lighting / Grass / DistantTree / Effect replacement is off, the composite is still compiling or failed, the GPU
cannot typed-load kMAIN through a UAV, or a forward target has no UAV.
Log: `[Deferred] ON at start ...; G-buffer: albedo R10G10B10A2_UNORM, ...`, `[Deferred] render target N created with UAV
access` (x4), `[Deferred] composite ready`, `[Deferred] G-buffer made: WxH, 6 targets, X MB`, `[Deferred] blend-state
table: N deferred copies made`, `[Deferred] active`, `[Deferred] switched ...`.

## Hooks

| Hook | Status | Verification |
|---|---|---|
| Main::Render -> RenderWorld (35560 / 36559 + 0x831 / 0x841 / 0x85E) | reused (Hooks.cpp) | existing CallSite; now also calls `Deferred::Abort` |
| RenderWorld -> RenderBatches first opaque (99938 / 106583 + 0x8E / 0x84) | reused (Hooks.cpp) | existing CallSite |
| RenderWorld -> BlendedDecals (99938 / 106583 + 0x319 / 0x308) | reused (ScreenSpaceGI.cpp) | existing CallSite; sets `Deferred::SetEndHookInstalled` only after it verified |
| BSShader::BeginTechnique detour (101341 / 108328) | reused | existing detour; adds the lookup bit |
| BSShaderRenderTargets::Create call sites (100458 / 107175 + 0x3F0/0x3F3, 0x458/0x45B, 0x46B/0x46E, 0x4F0/0x4EF) | NEW, Bottled's sites | `hook::IsCall` (E8) at all four, all four rel32 targets must be the same function, the thunk only touches the properties when the target argument is the expected RT. ReverseZ detours the same function's entry (different bytes). |
| Blend-state table (data 524749 / 411364) | NEW data reference, Bottled's | not a hook; null entries skipped |

## G-buffer

| Bottled name | Engine slot | Format | Bytes/px |
|---|---|---|---|
| ALBEDO | kINDIRECT | R10G10B10A2_UNORM | 4 |
| SPECULAR | kINDIRECT_DOWNSCALED | R11G11B10_FLOAT | 4 |
| REFLECTANCE | kRAWINDIRECT | R11G11B10_FLOAT | 4 |
| NORMALROUGHNESS | kRAWINDIRECT_DOWNSCALED | R10G10B10A2_UNORM | 4 |
| MASKS | kRAWINDIRECT_PREVIOUS | R11G11B10_FLOAT | 4 |
| MASKS2 | kRAWINDIRECT_PREVIOUS_DOWNSCALED | R16G16_UNORM (Bottled R16_UNORM) | 4 |

1440p (2560x1440): 24 B/px = 88.5 MB (84.4 MiB). 4K: 199 MB.
Slots taken: no new PS slot, cbuffer, b13 range or b6 offset. Composite (CS, bound and unbound inside the dispatch,
StateBackup): t0-t4, t14, u0-u2, CS b4-b6 + b12. Descriptor bits (LiteShaders lookup only): Lighting 1<<4, Effect 1<<27,
DistantTree 1<<8 (Bottled values; no collision with Lighting 1<<31 detail maps, 1<<3 PBR, 1<<5 seams).
t98: not taken by Deferred (ShadowCapture.cpp already binds it; unchanged).

## Shader changes (tools/patches/81-deferred.patch, made with tools/make_patch.py, applies after 80)

- Lighting.hlsl (DEFERRED, `!DYNAMIC_CUBEMAPS`): Specular output = `specularColor + indirectLobeWeights.specular *
  ambientIrradiance`. Why: Bottled's composite adds indirect specular only through Dynamic Cubemaps (a core, always-loaded
  feature in Bottled); LiteShaders has none, and the forward path adds exactly this term (Lighting.hlsl `#if !DEFERRED`,
  `color.xyz += indirectLobeWeights.specular * ambientIrradiance`). Without it PBR metals and every glossy surface lose
  their ambient reflection under deferred. Computed before the wetness reflectance is added to the lobe (forward adds
  wetness reflection only with Dynamic Cubemaps too).
- Lighting.hlsl (DEFERRED): `Masks2.y` = the vanilla SSR mask the forward path writes to the normal target's w
  (`SSRParams.w * smoothstep(SSRParams.x - 1e-5, SSRParams.y, normal.w)`).
- DeferredCompositeCS.hlsl: Masks2 read as float2; the vanilla normal target's w = `Masks2.y` (Bottled writes 0). Keeps
  vanilla SSR and ER Reflections' glossy mask working under deferred.
- If the replica is re-synced: run `python -I tools/make_patch.py 81-deferred Lighting.hlsl DeferredCompositeCS.hlsl`
  (the current file is already consistent; the generated patch holds only these hunks).

## Per-feature decisions under DEFERRED

| Feature | What it does in the opaque window | Under DEFERRED | Decision / file:line |
|---|---|---|---|
| ER light rig (LS_ER_RIG, patch 60) | rig diffuse into `diffuseColor`, rig specular into `specularColor` | diffuse -> kMAIN, specular -> SPECULAR -> composite adds it | survives unchanged; no gate (Lighting.hlsl 3477-3523) |
| ER materials (LS_ER_SKIN / FOLIAGE / SPEC, patch 10/65/80) | BRDF lobes in LightingEval / ERMaterials | same lobes, split diffuse / specular as above | survives unchanged |
| ER AO + contact shadows (LS_ER_AO, patch 61) | AO on direct, ambient and indirect specular | same; indirect specular scaling now also reaches the folded ambient specular and Reflectance | no gate (Lighting.hlsl 3019, 3075, 3568) |
| ER Volumetric Fog | post pass at BlendedDecals; PS fog for blended geometry after the fog pass | composite runs first (Deferred::End before ERVolumetricFog_AfterOpaque), opaque PS fog block is skipped under DEFERRED (Bottled) | order: ScreenSpaceGI.cpp BlendedDecals thunk |
| ER Reflections | reads kNORMAL normal + SSR mask (w) after the opaque pass | composite rewrites normal + mask (patch 81); target choice falls back to the shadow-state slot 2 when nothing is bound | ERReflections.cpp NormalTarget (deferred-only fallback) |
| ER Detail Maps | Bottled detail variant, lookup bit 1<<31 | variant is looked up from the deferred lookup, so it is DEFERRED + DETAIL_MAPS (Bottled's detail maps are deferred-first) | no change needed (ERDetailMaps.cpp BeginTechnique gets `g_lookupPixel`) |
| ScreenSpaceGI (forward, patch 30) | IL / AO applied in the PS next frame | apply stays in the PS (no composite SSGI input yet); Bottled's `ReplaceAmbient` reads b6 = 0 | phase B: Bottled order is SSGI before the composite with diffuse-only radiance; here radiance = composited kMAIN (same as forward, DECISIONS 20) |
| ScreenSpaceShadows (patch 40) | contact shadows with a surface-match test (forward) | Bottled DEFERRED branch: no surface test (main-view opaque only); DistantTree DEFERRED now also takes contact shadows | follow Bottled (Lighting.hlsl 2925-2940, DistantTree.hlsl 265) |
| IBL (LS_IBL_FORWARD, patch 20) | diffuse IBL in the PS, fog colour in ISSAOComposite | same in the PS; composite IBL needs Dynamic Cubemaps | no gate |
| Skylighting (patch 21/22) | PS sample | DEFERRED samples unconditionally (inWorld = true there) | follow Bottled |
| Light Limit Fix | clustered lights in the PS | DEFERRED shadows local lights at the visible depth (t17) | follow Bottled; LLF contact shadows not ported (needs LLF_CONTACT_SHADOWS) |
| Terrain Blending (patch 70) | held-back terrain at BlendedDecals, alpha 0..1 | Bottled DEFERRED alpha path (same value) + objects bend normals where buried | follow Bottled; terrain draws inside the window use the overridden blend table (alphaBlendMode 1) |
| Landscape Seams | seams variant per pass | seams + deferred lookup | no change |
| Snow Cover / Wetness / Water Effects | PS paths | identical code; DEFERRED wetness ripples use world position (Bottled) | follow Bottled |
| True PBR | LiteShaders-owned PS object per descriptor | the object is built from the DEFERRED compile (same constant layout) | no change |
| True PBR grass / RunGrass | RunGrass.hlsl always `#define DEFERRED` | its Specular / Albedo outputs were dropped in forward (RT3+ unbound); now composited | behaviour change = Bottled's |
| Linear Lighting | ENABLE_LL | composite compiled with ENABLE_LL when active | Deferred.cpp ShadersReady |
| Reverse-Z | REVERSE_Z on replicas | composite uses the forward mirror + forward PerFrame, TERRAIN_BLENDING type switch for the R32 mirror | Deferred.cpp ShadersReady / Composite |
| Vanilla fog | PS fog only when `FrameParams.y && z` or reflections; otherwise ISSAOComposite | DEFERRED never fogs in the PS (Bottled) | UNVERIFIED for this setup: if fog disappears on opaque geometry with deferred on, that is the cause |
| Cubemaps, first person, water, alpha / effects after decals | forward | forward (outside the window) | Bottled |

## Phase B plan

1. SSGI on the composite (Bottled order: draw SSGI after End's slot restore and before the composite, radiance = diffuse
   only; composite SSGI branch). LiteShaders' SSGI is the pre-NRD port with AO / IL Y / IL CoCg textures, Bottled's
   composite reads NRD-packed SH; either port Bottled's NRD SSGI or add a LiteShaders composite branch for the pre-NRD
   output and drop the forward apply (patch 30) under DEFERRED.
2. Dynamic Cubemaps (Bottled core feature): then the composite does indirect specular from REFLECTANCE, the Lighting
   specular fold is compiled out (`!DYNAMIC_CUBEMAPS`), IBL / Skylighting composite branches become reachable.
3. ER Reflections / SSR onto the composite: trace from NORMALROUGHNESS, weight by REFLECTANCE (Bottled SSR).
4. Skin SSS: Bottled SubsurfaceScattering (deferred-only) at DeferredPasses before the composite; MASKS.xy from
   `SSS && SKIN`, soft lighting off on SSS pixels, LS_ER_SKIN wrap / scatter reduced there (NOTES-lighting.md).
5. Fully deferred lighting: research track (docs/ER_DEFERRED_LIGHTING_RESEARCH.md).
6. Precompile: the deferred variants are queued next to the forward ones (ShaderCache QueueTables) only when deferred
   is on at first sight of a class; a later switch compiles on demand.

## Risks (ranked)

1. In-game behaviour unproven: the RT slot swap and blend-table override are Bottled's, but nothing ran here. A wrong slot
   or blend state shows as wrong colour / normals, not as a Havok hang (no gameplay code touched). Off switch = forward.
2. New render-target hooks at boot (four call sites in BSShaderRenderTargets::Create). Verified beyond E8 (same callee,
   runtime target check). If they do not verify, the feature fails and the game stays forward.
3. Opaque vanilla fog under deferred relies on ISSAOComposite (Bottled assumption, unverified on this profile).
4. Cold shader cache: Lighting / Effect / DistantTree pixel permutations double; until a deferred variant compiles the
   vanilla PS draws in the window (vanilla-encoded normals in NORMALROUGHNESS for those pixels, no specular split).
5. Blended decals write the G-buffer with blending (Bottled).
6. VRAM +88 MB at 1440p.

## Decisions for the user

- None blocking. The two LiteShaders-only shader changes (ambient specular fold, SSR mask in MASKS2.y) keep the forward
  look; both disappear naturally when Dynamic Cubemaps / an SSR composite (phase B) arrive.
- SSGI under deferred keeps today's forward apply (radiance includes specular). Bottled's diffuse-only radiance is phase B.

## Tests

- Build: `xmake f -p windows -a x64 -m releasedbg -y`, `xmake -y -j 4`: build ok, 0 warnings in LiteShaders sources
  (one third-party minhook C4701).
- compile_test (only changed files; DEFERRED sets added: Lighting 27, Effect 7, DistantTree 4, DeferredCompositeCS 4):
  `--only Lighting.hlsl` 2632/2632, `--only Effect` 436/436, `--only DistantTree` 112/112, `--only DeferredCompositeCS`
  4/4. Offset guard `check_feature_offsets`: [] (clean).
