# NOTES-dlight-shadows: LLF local shadow cache + deferred lights phase 3 (shadowed point / spot lights)

Worktree D:\Modding\LiteShaders-wt-dl3. Builds on NOTES-dlight.md (phases 1-2) and NOTES-dlight-pbr.md. No version bump, no
CHANGELOG / STATE / PLAN / VALIDATION / CURRENT / DECISIONS edits, no commits. **Nothing was run in game.**
B = D:\Modding\bottled-shaders at commit 61f728aab (src/Features/LightLimitFix.cpp unless another file is named).

**Defaults: both OFF.**
- Light Limit Fix > "(Experimental) Enable Local Light Shadows" (LLF Settings key `EnableLocalShadows`, as Bottled). Needs a
  restart: the hooks are installed at startup only when it is on (B :581-584). Off = no hook, no cache, LLF's light list is
  built exactly as before (same branches, same counts), PerFrame local-shadow fields 0: today's frame.
- Deferred lights > "Shadowed lights" (key `DeferredLights.shadowedLights`). Off = b13 bit clear = `OwnsLight` is the phase-2
  function, bit for bit.

## 1. The cache (Bottled port)

Upstream: Community Shaders PR #2757 "feat(llf): cache local light shadows" (merged into `dev` 2026-10-12); its author
described it as **not built or tested in game**; Bottled labels it "(Experimental)". This port reproduces Bottled's code,
so it inherits that status.

| Piece | Bottled | LiteShaders |
|---|---|---|
| Settings (6 keys, defaults: off, 16 slots, Match Game, 8 samples, filter 1.0, 4 updates) | LightLimitFix.h:497-502, cpp :23-43 | LightLimitFixLocalShadows.h `Settings`, `.cpp` Load / Save / Sanitize |
| Constants, LocalShadowData (112 B), copy CB, caster bookkeeping | LightLimitFix.h:111-217 | `.cpp` top |
| Menu ("Local Light Shadows" section, MB per slot, restart note) | :59-109 | `DrawSettings` (under the LLF panel) |
| Stats line (tracked / cached / rendered, cache size) | :194-205 | `Stats` (LLF menu + perf overlay) |
| PerFrame EnableLocalShadows / Samples / FilterRadius (fPoissonRadiusScale) / TexelSize | :276-293 | `PerFrame` -> LightLimitFix.cpp WriteFeatureData (same b6 offsets, see 4) |
| UpdateLights: LOD dimmer for shadow lights, LocalShadow + slice, spot fade-in, engine-mask fallback | :767-808 | LightLimitFix.cpp UpdateLights (cache branch) |
| WorldEyePosition / FirstPerson (first-person eye) | :737-738, :434 | LightLimitFix.cpp UpdateEye, SetupGeometryBefore |
| ReadLocalShadowRenderInfo, typeless format | :1319-1351 | `ReadRenderInfo`, `TypelessCacheFormat` |
| GetLightLODDimmer (IDs 527668/414582, 527669/414583), IsShadowMapRendered, FindLocalShadowCaster | :1358-1391 | same names |
| GetEngineLocalShadowBudget (ID 528095/415040) | :1393-1397 | `EngineLocalShadowBudget` |
| ScheduleLocalShadowCasters (actors, frustum, scoring, admission, sweep, starvation) | :1399-1644 | `Schedule` (+ `LLFActive()` guard, see deviations) |
| FilterLocalShadowCaster | :1646-1673 | `FilterCaster` |
| Release / EnsureLocalShadowResources (R16_UNORM or R32_FLOAT, power-of-two downsample, slot halving on OOM, 600-frame retry) | :1675-1813 | `ReleaseResources` / `EnsureResources` |
| Slice acquisition / reclaim / in-view | :1815-1876 | `AcquireSlice`, `IsSliceReclaimable`, `IsCasterInView` |
| CopyLocalShadowMaps (direct CopySubresourceRegion or LocalShadowCopyCS, projection rebase on the eye, Params / Params2) | :1878-2067 | `CopyShadowMaps` |
| BindLocalShadowResources (PS t102 / t103) | :2069-2075 | SharedData::SetLLFLocalShadowViews (kept bound by SharedData::Bind) |
| EnsureLocalShadowCopyShader | :2077-2087 | `EnsureCopyShader` (+ hot-reload generation) |
| EarlyPrepass | :2089-2103 | `LLFLocalShadows::Prepass`, called from LLF Prepass |
| Frustum helper | src/Utils/Game.cpp:442-495 | GrassBucketCulling.cpp ComputeFrustumPlanes (made external), inline sphere test |
| LocalShadowCopyCS.hlsl, LightLimitFix.hlsli LocalShadowData / GetLocalShadow (:28-37, :95-189), Common.hlsli Light.localShadowIndex | features/Light Limit Fix/Shaders/LightLimitFix/* | already in the replica, **byte-identical to Bottled** (sync); nothing copied, nothing patched |
| Forward use (Lighting / Effect / Particle / Water / RunGrass LocalShadow branches) | package/Shaders/*.hlsl | replica unchanged: forward uses the cache exactly where Bottled's does |

### Hooks (installed only when EnableLocalShadows is on at startup)

| Hook | Bottled | Target | LiteShaders install |
|---|---|---|---|
| CalculateActiveShadowCasterLights: Schedule, original, `selecting = false` | thunk :2105-2111, install :2160, decl LightLimitFix.h:578-582 | detour of RelocationID(100419, 107137) = AccumulateShadowLights (skyrim_re engine/LIGHTS_SHADOWS_SKY.md:230; Ghidra export: function entry `15389b0 id107137`, 1354 B) | hook::detour (MS Detours) |
| Main_RenderFirstPersonView: FirstPerson flag around the original (bool, bool) | :2113-2119, :2163, h:584-588 | detour of RelocationID(100411, 107129) (RENDER_RE.md 8.1 row 14; Ghidra `1537b10 id107129`, 931 B) | hook::detour |
| BSShadowParabolicLight::UpdateCamera: FilterLocalShadowCaster(original result) | :2121-2125, :2161, h:590-594 | vtable VTABLE_BSShadowParabolicLight[0] slot 0x10 (CommonLib BSShadowLight.h `UpdateCamera // 10`; LIGHTS_SHADOWS_SKY.md:229 "vslot 0x80" = byte offset of slot 0x10) | write_vfunc(0x10) |
| BSShadowFrustumLight::UpdateCamera: same | :2127-2131, :2162, h:596-600 | VTABLE_BSShadowFrustumLight[0] slot 0x10 | write_vfunc(0x10) |

Verification before anything is written (`LLFLocalShadows::InstallHooks`): every address-library ID must resolve (an
exception = abort), both detour targets and both current vtable entries must lie inside the game's `.text` segment, and
MS Detours must accept both prologues (it decodes and refuses what it cannot relocate; there is no call instruction to
E8-check at a function entry). Any failure logs `[LLF] Local shadow hooks NOT installed: <reason>` and leaves the cache off;
LLF itself keeps working. Detours go first; the thunks are pass-through until `hooksInstalled` is set after all four, so a
refused second detour leaves nothing active. No relocation ID or offset outside Bottled's source is used.

### Deviations from Bottled (plumbing only)

- **Copy site:** Bottled copies in EarlyPrepass, behind its Main_RenderShadowMaps call-site hook (B src/Deferred.h:209,
  35560/36559 + 0x2EC/0x2EC/0x30A). LiteShaders copies at the start of its LLF Prepass (first opaque batch of RenderWorld),
  so no extra hook: Main::RenderPlayerView renders RenderShadowMaps, then RenderDepth, RenderShadowmasks (which read the
  maps), precipitation occlusion, then RenderWorld (skyrim_re RENDER_RE.md 8.1 rows 6-11); nothing writes kSHADOWMAPS in
  between. Same slices, same frame.
- `Schedule` also requires LLF active (hooks in, enabled, Lighting replaced): LiteShaders' LLF can be switched off; Bottled's
  is core. The cache is released when LLF is disabled or failed (FrameBoundary / FailedFrameBoundary).
- Errors that Bottled throws on (view / buffer creation, projection Map) release the cache instead (retried later), logged.
- Cache off: LiteShaders keeps its own behaviour of lighting an unshadowed omni caster without a mask (Bottled drops it only
  when the cache is off). With the cache on both behave as Bottled.
- `shadowMaskIndex` of a cached light carries the engine mask channel when the engine also rendered it this frame (else 255),
  for the debug view only. Every shader reads that field only under the `Shadow` flag, which a cached light never has
  (checked: Lighting, RunGrass x3, VolumetricFogLighting, LightLimitFix.hlsli IsLightIgnored). Bottled leaves 0.

### VRAM at default settings

16 slots x Match Game (= the engine shadow map width, iShadowMapResolution) x 2 B (R16_UNORM, when the engine map is 16-bit
and R16 typed UAV is supported) or 4 B (R32_FLOAT otherwise), + 16 x 112 B projections:

| iShadowMapResolution | R16_UNORM | R32_FLOAT |
|---|---|---|
| 1024 | 32 MB | 64 MB |
| 2048 | 128 MB | 256 MB |
| 4096 | 512 MB | 1024 MB |

The engine format is not known offline: the log line `[LLF] Local shadow cache: N slots ... (R16_UNORM|R32_FLOAT, X MB)` and
the slot slider show the real number. Allocation failure halves the slots down to 4 (Bottled). "Shadow Cache Resolution"
1024 cuts 4096-Ultra cost 16x (compute-copy min-downsample).

## 2. Phase 3: shadowed point / spot lights in the light pass

| | Lights | Who lights them on a deferred-lit pixel (MASKS2.z > 0) |
|---|---|---|
| LocalShadow (filled cache slot this frame) | box on + phase 2 + cache active | **the pass**, `GetLocalShadow` (world position) |
| LocalShadow | box off | forward, as Bottled |
| Shadow only (engine mask channel: no slot this frame, cache full / off / not copied yet) | always | forward, per-draw ShadowBitMask (unchanged) |
| Unshadowed omni caster (no slot, no map) | always | the pass (phase 2, as before) |
| PortalStrict, Lightning | always | forward |

- **One verdict, one weight:** `LsDeferredLights::OwnsLight` (ERDeferredLights.hlsli) is the single test both shaders call;
  it adds LocalShadow to the owned set only when b13 `.w` bit 16 (`InputShadowedLights`) and phase 2 are on. The PS skips
  exactly the lights the pass applies, under the same per-pixel weight. Lighting.hlsl needed no change for ownership.
- **CS evaluation** (ERDeferredLightsCS.hlsl point loop): after the attenuation test (as forward), `lightColor *=
  LightLimitFix::GetLocalShadow(LinearSampler, slice, positionWS, CameraPosAdjust, L, false, IGN(id + 0.5, FrameCount))` =
  the forward LocalShadow branch: depth-buffer surface position (forward DEFERRED uses GetVisibleSurfacePositionFromDepth),
  world eye (FirstPerson is 0 on owned pixels, main view only), **Skinned receiver offset = the forward `localShadowSkinned`
  = false**: owned materials are never SKINNED (LS_DL_MATERIAL / LS_DL_PBR_MATERIAL), so no G-buffer bit is needed; same
  screen noise. Vanilla (`Evaluate`) and True PBR (`EvaluatePbr`) models both take it.
- **Inputs:** CS t102 / t103 are the views the Lighting PS read (PSGetShaderResources, the pass's existing pattern), unbound
  after the dispatch. Missing views are logged once (the light would then light unshadowed).
- **Exclusions** stay as phases 1-2 (materials, views, per-light self-shadow ...), plus the table above.

### Debug views (menu "Debug view")

- New **"Local shadow: cache vs engine mask"** (view 6): on deferred-lit pixels, for each owned cached light whose map the
  engine also rendered this frame, |cache visibility - engine mask channel| (mask sampled with the sun's forward UV
  transform); Turbo 0..1, max over lights. Steel blue = only cache-only shadowed lights (their map is from an earlier frame:
  slot rotation working). Log / overlay: compared px, mean / max difference, px above 0.25, cache-only px. Expect colour
  along shadow edges (different PCF kernels) and during the 10-frame fade-in of a newly cached light; flat lit / shadowed
  areas must be dark.
- **Eligibility** gains reasons 13 olive (deferred-lit, a shadowed light reaching it stays forward) and 14 lime
  (deferred-lit, a cached shadowed light is lit by the pass, none forward); both count as deferred-lit. Stats add both counts.
- **Heat map:** magenta hatching where >= 1 owned shadowed light is in the cluster; stats add px / mean / max of them.
- Light-count, difference and double-count views include owned shadowed lights automatically (same OwnsLight on both sides).
- Stats buffer 16 -> 32 B (8 uints: [4..7] phase-3 extras).

## 3. Slots and bytes

| Resource | Use |
|---|---|
| b6 FeatureData.lightLimitFixSettings (offset 176, unchanged) | the 4 local-shadow fields Bottled's struct already had (were written 0); the C++ array `contactAndLocalShadows[10]` became named fields, size 80 unchanged. **No new b6 offset**; guard `[]`. |
| b13 LiteParams.DeferredLights.w bit 16 | phase 3 on. **No new bytes**; LiteParams.hlsli table updated (368..511 still free). |
| PS t102 / t103 | Bottled's slots (LightLimitFix.hlsli), free in LiteShaders (checked: GrassCollision t100 is VS, LandscapeSeams t104+). |
| CS t102 / t103 | light pass, phase 3 only |
| Cache texture + 112 B / slot structured buffer + 16 B copy CB | see VRAM |

## 4. Files

- New: src/Features/LightLimitFixLocalShadows.h/.cpp, tools/patches/90-deferred-lights-shadows.patch (Lighting.hlsl only),
  this file.
- Changed: src/Features/LightLimitFix.cpp, src/Features/DeferredLights.cpp, src/SharedData.h/.cpp (t102 / t103 binding),
  src/Features/GrassOptimizations/GrassBucketCulling.cpp (ComputeFrustumPlanes given external linkage, body unchanged),
  package/Shaders/Lighting.hlsl (patch 90: eligibility reasons 13 / 14 only), package/Shaders/LiteShaders/ERDeferredLights.hlsli,
  ERDeferredLightsCS.hlsl, LiteParams.hlsli (comments), tools/compile_test.py (LocalShadowCopyCS case), docs/LLF_PORT.md
  (status lines).
- Not touched: LightLimitFix/*.hlsli, LocalShadowCopyCS.hlsl, Common/*, DeferredCompositeCS.hlsl, every other replica.

## 5. Tests (all run here)

- Build: `xmake f -p windows -a x64 -m releasedbg -y`, `xmake -y`: **build ok** (only the third-party minhook C4701).
- `python -I tools/compile_test.py --only LocalShadowCopyCS`: **1/1**.
- `python -I tools/compile_test.py --only ERDeferredLightsCS`: **12/12** (light pass, LS_DL_PBR, LS_DL_DEBUG_OUT x
  TERRAIN_BLENDING x ENABLE_LL).
- Lighting.hlsl scoped subset (scratch script over compile_test.CASES['Lighting.hlsl']: all 15 DEFERRED + LIGHT_LIMIT_FIX
  sets (5 True PBR, 3 SKINNED) each with and without ENABLE_LL, 4 DEFERRED without LLF, 4 forward LLF, 4 LLFDEBUG; ps_5_0 +
  PSHADER via compile_one): **42/42**. The full Lighting suite was not run.
- Offset guard, from tools\: `python -c "import compile_test as c; print(c.check_feature_offsets(c.fxc_path(None)))"`: **[]**.
- Round trip, from tools\ (base_copy '99-zz' on pristine Bottled + tools/patches/*): Lighting.hlsl **True**.

## 6. Risks (ranked)

1. **Upstream untested in game** (PR #2757 author; Bottled "(Experimental)") and this port is untested in game too: the
   scheduler throttles which shadow lights the engine renders (UpdatesPerFrame, default 4 incl. the sun), so a scheduling
   bug shows as missing / stale shadows even in forward. Start with phase 3 off and check the cache alone.
2. **Detour targets on 1.7.104:** 107137 / 107129 are function entries in the Ghidra export, but Detours has to relocate
   their prologues at runtime; a refusal is logged and the cache stays off (safe). AccumulateShadowLights may run on a
   job thread (RE doc: "Then jobs"); Bottled has the same, unsynchronised.
3. **VRAM** at Match Game on Ultra (4096): up to 1 GB R32 for 16 slots (see the table).
4. **Exterior coverage:** `OwnsLight` never owns PortalStrict lights, and LLF flags every light without a `portalGraph`
   PortalStrict (Bottled IsGlobalLight). If exterior lights have no portal graph, phases 2 and 3 own nothing outdoors; check
   the heat map / eligibility (olive) outdoors. FIXED 0.21.1: LightLimitFix.cpp UpdateLights clears PortalStrict in
   frames with no room (RoomIndex is then -1 on every draw, so the flag filtered nothing); interiors with rooms unchanged.
5. **Engine mask vs cache in the debug view:** the mask channel for local lights may be valid only inside the light's
   projected rect / on receivers (research 3.3); differences outside the light radius are filtered by attenuation, but
   receiver-only masks can still show colour on non-receivers.
6. **Fade-in / slack:** the cache fades a newly cached light's shadow over 10 frames and offsets skinned receivers by a
   slack term; owned pixels are never skinned, so the slack never applies in the pass (it does in forward, as Bottled).
7. Missing t102 / t103 at the pass (logged once) would light owned shadowed lights unshadowed for that frame.
8. Cost: one GetLocalShadow (1-8 Gather PCF taps) per owned shadowed light per pixel in the pass; the copy is one
   CopySubresourceRegion or one CS dispatch per rendered map. Not measured.

## 7. In game (user)

1. LLF on, Deferred rendering on. LLF menu: tick "(Experimental) Enable Local Light Shadows", restart. Log:
   `[LLF] Installed local shadow hooks: AccumulateShadowLights base+..., RenderFirstPersonView base+...`, then
   `[LLF] Local shadow cache: 16 slots ... (R16_UNORM|R32_FLOAT, N MB), ... direct copy|compute copy` and once
   `[LLF] Local shadow slice mapping: ...`. A `NOT installed` line = the cache stays off (send it).
2. Forward first (Deferred lights phases off): perf overlay `LLF: ... shadow casters (N cached, ...)` and the `Shadow casters:
   tracked / cached / rendered` line. In a town at night and in an interior with many shadowed lights, shadows must stay on
   every lit area while the engine renders only 3-4 per frame.
3. Deferred lights: phase 2 on, tick "Shadowed lights". Status `active (shadowed lights)`; log `[DeferredLights] ...
   shadowed lights on`.
4. Eligibility view: deferred-lit pixels under shadowed lights turn lime; olive = a shadowed light kept forward (no slot this
   frame). Heat map: magenta hatching over areas with owned shadowed lights.
5. Local shadow view: flat areas dark, colour only along shadow edges; steel blue where only cached (rotated-out) lights
   reach. Log `[DeferredLights] Local shadow: cache vs engine mask: compared ... mean ..., max ...`.
6. **Slot rotation:** a cell with more than 3 shadowed lights outdoors / more than 4 indoors (e.g. a lit hall with several
   torches + a fireplace): walk through; no light may go black or jump when the engine's channels rotate (Light-count check
   no red / blue; Difference view black / blue). Lower "Shadow Updates Per Frame" to 1 to stress it.
7. **Spot cone edges:** a spot light (frustum) on a wall: the cone edge must match forward (toggle Shadowed lights on / off,
   Difference view along the edge).
8. **Paraboloid seam:** an omni shadowed light near a wall / floor crossing its horizontal plane (the v = 0.5 split of the
   dual paraboloid): no line or light leak at the seam, in forward and in the pass.
9. Any problem: untick Shadowed lights (no restart); for the cache, untick Enable Local Light Shadows (restart to remove the
   hooks; unticking alone stops the rotation and frees the cache immediately).

## 0.22.0: LLF contact shadows
Bottled's LLF contact shadows (LLF_CONTACT_SHADOWS, Lighting.hlsl DEFERRED light loop) are ported. The pass traces the
same contact shadow on owned lights (ERDeferredLightsCS.hlsl, runtime branch on lightLimitFixSettings.EnableContactShadows),
gate = forward's (steps > 0, shadowComponent > 0, N.L > 0, not Simple), marching SharedData::DepthTexture t17 (the PS's view).
Forward gates on the shading normal (hair: vertex normal); owned pixels are never hair.
