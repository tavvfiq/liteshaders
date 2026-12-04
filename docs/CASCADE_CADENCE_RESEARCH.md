# Far-cascade cadence: engine facts (sun cascade reuse every Nth frame)

Scope: SkyrimSE 1.7.104 (AE). Offsets re-checked on 1.6.1170 and 1.5.97 where marked. Research only, nothing is built. 2026-12-04.
User setup: `iNumSplits` 2 (far cascade = index 1), `fShadowDistance` 8000, `iShadowMapResolution` 2048. CPU-bound.

Citation keys (same as `INSTANCING_RESEARCH.md`):
- `D` = `D:\Modding\skyrim_re\ghidra\export\decomp\` (Ghidra export of 1.7.104). `015.c:N` = line of the function header.
- `Q` = `skyrim_re\re\q.py` disassembly (`CR_TARGET=v17` 1.7.104, `ae` 1.6.1170, `se` 1.5.97). Offsets marked Q come from real instructions.
- `CL` = `D:\Modding\commonlibsse-xmake\CommonLibSSE-NG\include\RE\`. `LS` = `D:\Modding\LiteShaders\`. `B` = `D:\Modding\bottled-shaders\`.
- `RR` = `skyrim_re\RENDER_RE.md`. `LSS` = `skyrim_re\engine\LIGHTS_SHADOWS_SKY.md`.
- Tags: **C** = read in code, **L** = likely, **U** = unknown.

---------------------------------------------------------------------------------------------------------------------------------

## 0. Recommended implementation

### 0.1 Why it can work

1. **Own texture.** Sun cascades render only into `kSHADOWMAPS_ESRAM` (depth target 2), slice = cascade index.
   - That array is created with `arraySize = iNumSplits` (§3.1).
   - Local and focus shadows use `kSHADOWMAPS` (target 4, 8 slices), which is a different target.
   - Nothing else selects target 2 (§3.3). A slice that is not re-rendered keeps last frame's depth. C (runtime: L).
2. **The clear is per cascade.** It happens inside the per-cascade render function `107604`. If that call is skipped, there is no clear and no bind for that slice (§1.3). C.
3. **The matrix is written in only one place.** `desc.lightTransform` (descriptor +0x00) is written only at the end of `107604` (§4.1).
   - Every consumer builds its camera-relative matrix from it plus the *current* eye position: shadow mask `107764`, vanilla volumetric lighting `107027`, LS `ShadowCapture` and the shaders that use it (§4).
   - So if the far cascade's `107604` is skipped, its slice and its matrix both stay at the render frame. All readers stay consistent with no posAdjust correction. C.

### 0.2 Hooks (all E8 call sites, verified Q on 1.7.104; other runtimes noted)

| # | Site | Original call | Role | Runtimes |
|---|---|---|---|---|
| H1 | `RelocationID(101498, 108492)` entry: **detour** | `DirShadowLightCulling(BSShadowDirectionalLight*, BSTArray<BSTArray<NiPointer<NiAVObject>>>& jobArrays, BSTArray<NiPointer<NiAVObject>>& nodes)` | **Per-frame decision point.** It runs once per frame, only when the sun casts shadows, after `UpdateCamera` and before any cascade work. | B detours the same entry: `B/src/Features/InteriorSun.cpp:68`, signature `:125` |
| H2 | `RelocationID(101494, 108488)` + `Select(0xB2, 0xA8, 0xA8)` | `107602(BSShadowLight*, ShadowmapDescriptor*, uint32_t* slotCounter, BSTArray<NiPointer<BSCullingProcess>>* fullCull, uint32_t)` | Per-cascade accumulate (cull into the cascade accumulator) | Q: SE 101494+0xB2 → 100818; 1.6.1170 and 1.7.104 108488+0xA8 → 107602 |
| H3 | `RelocationID(101495, 108489)` + `0x6F` | `107604(BSShadowLight*, ShadowmapDescriptor*, uint32_t* counter, uint32_t flags)` | Volumetric-lighting cascade render. Only when `iEnableShadowCastingFlag == 2`. | Q: +0x6F on all three |
| H4 | `RelocationID(101495, 108489)` + `0xC6` | same | **Main cascade render** | Q: +0xC6 on all three; B/CS/PIXL hook this same site (`B/src/EngineFixes/ShadowmapCascadeRasterizerFix.cpp:6`) |

Do not touch `108489+0x12B`, which renders the focus shadows.

### 0.3 Logic

**H1, decision.** Set `g_skipFar = false` by default. Set it to `true` only if all of these hold:
- the feature is on;
- `sun->shadowMapCount >= 2`;
- a far render exists from fewer than `N` frames ago;
- none of the refresh triggers in §0.4 fired.

Clear the latch at Present as well (LS `Hooks.cpp:106` already has the frame boundary).
Optional, phase 2 (§2.3): on a skip frame, copy cascade 0's `customCullPlanes` into the full-frustum cull processes before calling the original. This shrinks the shared cull.

**H2, accumulate.**
```
if (g_skipFar && desc == &descs[count-1]) { ++*slotCounter; return; }   // 107602 does exactly one ++*param_3 (D 015.c:57372)
return orig(...);
```

**H3 and H4, render.**
```
if (g_skipFar && desc == &descs[count-1]) { ++*counter; return; }   // 107604 does exactly one ++*param_3 (Q +0xAF)
orig(...);
if (desc == &descs[count-1] && from H4) save renderState{frame, sunVector, eye, splits, cam box}
```

**Why both increments are mandatory.**
- H2: the counter is the global shadow slot counter `data 415036`. `107137` hands it to the next shadow lights (`106365(..., id415036, 1)`, D 015.c:35049).
- H4: the counter is the shadow-accum slot index that the inlined loop in `107133` passes to `106366(ssn, idx)` to fetch the next light (D 015.c:34767).
- Missing either increment shifts every later shadow light's slot.

**Skip accumulate and render together, in the same frame.** `107602` starts with `106596(accumulator)`, which is a 3-byte no-op (D 015.c:19108). So it does not reset the accumulator.
- Accumulate without render leaves registered passes.
- Render without accumulate submits an empty accumulator but clears the slice.
- Skipping both is equivalent to "far cascade had no geometry and was not cleared".

### 0.4 Force a far refresh (do not skip) when any of these holds

All values are read in H1 and compared with the values saved at the last far render:
- **Coverage guard** (the main one, §5.1). The current far split box is not inside the stale box with a tolerance.
  - Simple form: camera forward rotated more than X° since the far render, or the eye moved more than Y units.
  - Exact form: project the 8 current far-split corners with the stale `lightTransform`; the result must stay inside `[ε, 1-ε]²` in uv.
- **Sun vector moved.** `dot(sunVector_now, sunVector_saved) < cos(θ)`. `sunVector` is SSN+0x210 → +0x560 (CL `BSShadowDirectionalLight.h`). Use θ ≈ 0.25° to start.
- **Splits changed.** `startSplitDistances[1]` or `endSplitDistances[1]` changed (+0x598 / +0x5A4).
  - They depend on camera near/far and the settings (LSS §4.3). A near-plane change, for example first person, moves them.
- **Big jump.** Eye jump > ~1000 units (teleport, fast travel, cell load), or a big time skip (caught by the sun check).
- **Light changed.** A new `sunShadowDirLight` pointer, interior/exterior switch (data 415040), first frame after a load, or the feature was just enabled.
- **Age.** `frame - lastFarRender >= N`.

### 0.5 Expected gain and honest limits

- **RenderShadowMaps (107133).** The far cascade's SubmitAccumulator plus its VL copy are skipped on reuse frames. With 2 splits the far cascade (551..8100 units) very likely holds most of the 3300-5800 shadow draws (L). Measure first (§7, U1).
- **Shadow lights + cull (107132).** Only the far cascade's mode-2 cull pass in `107602` is saved, unless phase 2 (§2.3) also shrinks the jobbed full-frustum cull.
- **Frame pacing.** The gain is an **average**. At N = 2 every other frame still pays full cost, so frame-time variance rises and the 1%-lows barely move. Report both in PerfOverlay.

### 0.6 Risks

| Risk | Effect | Mitigation |
|---|---|---|
| Fast camera turn | The stale far box no longer covers the lateral edges of the current far split. Those pixels sample outside `[0,1]` uv. | Coverage guard. The far end is mostly faded anyway: `fadeFactor = 1 - (d²/D²)^8`, so about 0.56 at 95 % of D (LS `package/Shaders/Utility.hlsl:486`). |
| Sun movement | The far map uses the old direction and the near map the new one; the blend band shows a tiny mismatch. Sun motion is slow (LSS §5.2, `sunVector` hysteresis §4.4). | Sun-angle refresh trigger |
| Moving objects in the far cascade (NPCs, dragons, wind-animated trees) | Far shadow lags by up to N-1 frames | Keep N small (2-3). Optionally force a refresh while combat or a dragon is near (not researched). |
| Shadow mask "using the stale matrix" | **Correct by construction.** The stale `lightTransform` is exactly the matrix the stale slice was rendered with (§4). It breaks only if something rewrites `lightTransform` without rendering; only `107604` writes it (§4.1). | none needed |
| LLF local shadows / focus shadows sharing slices | Not shared. Different depth target (§3.1). LS LLF copies only `kSHADOWMAPS` (LS `src/Features/LightLimitFixLocalShadows.cpp:765,820`). | none |
| iEnableShadowCastingFlag == 2 | Each cascade also renders into `kVOLUMETRIC_LIGHTING_SHADOWMAPS_ESRAM`. Skipping only H4 would refresh the VL slice and rewrite `lightTransform` from the current camera, so the main slice would be stale and the matrix new: **broken far shadows**. | Always skip H3 and H4 together |
| Bottled-style cascade rasterizer fix (if ever ported, `B/src/EngineFixes/ShadowmapCascadeRasterizerFix.cpp:13-38`) | Hooks the same +0xC6 site and counts calls with a static cascade counter. A skip would desync its counter. | Chain it after the skip thunk, or give it the cascade index from `desc->shadowmapIndex` |
| ReverseZ | Not affected. Ortho cameras and non-converted targets are excluded (LS `src/Features/ReverseZ.cpp:824-827`). | none |

---------------------------------------------------------------------------------------------------------------------------------

## 1. Cascade rendering

### 1.1 Frame order (main thread)

From `Main::RenderPlayerView` 36559 (RR §8.1, offsets for 1.7.104):
1. **+0x1C4: `107132`** (shadow-light cull and setup, "Shadow lights + cull"):
   - +0xA5 `sun->UpdateCamera(viewCam)` (vslot 0x80 = 108496);
   - +0x126 `108492` = DirShadowLightCulling (full-frustum cull, jobbed);
   - +0x3B1 `107137` (AccumulateShadowLights). In it, +0x75 is the sun `Accumulate` (vslot 9 = 108488), then the local shadow lights.
   - Q (call list of 107132 and 107137).
2. **+0x30A: `107133`** = RenderShadowMaps. Its inlined loop: `light = 106366(ssn, idx); while (light) { light->Render(&idx) /*vslot 0x50*/; light = 106366(ssn, idx); }` (D 015.c:34767).
   - The only caller of 107133 is 36559+0x30A. 107132 is called only from 36559+0x1C4 (Q xref). 107138, the standalone loop, has no direct callers (Q xref).
3. **+0x3BA: `107140` → `107141`**: the shadow mask, which reads the cascades (§4.2).

### 1.2 `BSShadowDirectionalLight::RenderShadowmaps` 108489 (D 015.c:81255, Q)

It runs three loops over the descriptors. `desc_i = light+0x148 (BSTArray data) + i*0xF0` (`CL/B/BSShadowLight.h`, `sizeof(ShadowmapDescriptor) == 0xF0`).

| Loop | Condition | Per i | Call |
|---|---|---|---|
| A (+0x30..+0x7C) | `iEnableShadowCastingFlag:Display == 2` (Q +0x19: the cmp is annotated as that GMST; the exe default value is 2) | `desc.renderTarget = 3` (kVOLUMETRIC_LIGHTING_SHADOWMAPS_ESRAM), `shadowmapIndex = i` | +0x6F `107604(light, desc, &localZero, 0x100)` |
| B (+0x90..+0xD3) | `i < shadowMapCount` (+0x140) | `renderTarget = 2` (**kSHADOWMAPS_ESRAM**), `shadowmapIndex = i` | +0xC6 `107604(light, desc, a_index, 0)` |
| C (+0xF0..+0x138) | `drawFocusShadows` (+0x558) and `i < iNumFocusShadow` (data 414625) | `focusShadowmapDescriptors[i]` (light+0x160), `renderTarget = 4` (kSHADOWMAPS), `clearRenderTarget = 1`, `shadowmapIndex = data 255253 + i` | +0x12B `107604(light, focusDesc, &localZero, 0)` |

The enum values come from `CL/B/BSShaderRenderTargets.h` (`kMAIN` 0, `kMAIN_COPY` 1, `kSHADOWMAPS_ESRAM` 2, `kVOLUMETRIC_LIGHTING_SHADOWMAPS_ESRAM` 3, `kSHADOWMAPS` 4).

**No split-count knob per frame.** Both loops read `shadowMapCount` (+0x140) live. Lowering it for one frame would also change:
- the accum slot reservation (`106365(..., shadowMapCount)` in 107132);
- the shadow-mask cascade loop (`107764`);
- VL (`107027`);
- the pass light-slot walk (LSS §3.1).

So **do not touch the count**. Skip per descriptor at H2, H3 and H4.

### 1.3 Per-cascade function `107604` (D 015.c:57623, Q)

Signature (from the call sites and the register use): `void 107604(BSShadowLight* light, ShadowmapDescriptor* desc, uint32_t* counter, uint32_t flags)`.
Body in order:
1. Release `light->sceneAccumArray` (+0x528, count +0x538) (Q +0x61..+0xA8).
2. `++*counter` (Q +0xAF).
3. If `desc.renderTarget == -1`: set `renderTarget = 4` (kSHADOWMAPS) and take the lowest free bit of data 391715 as `shadowmapIndex` (Q +0xB3..+0xE5). This is the **local-light** slice allocator; the sun never takes this path, because 108489 sets 2 or 3 first.
4. `77249(Renderer, 1,1,1,...)` (L: push clear colour; paired with `77250` after the submit).
5. **If `desc.clearRenderTarget` (+0xE8)** (Q +0x10F):
   - `77454 SetCurrentDepthStencilTarget(desc.renderTarget, mode 1 = SRTM_CLEAR_DEPTH, desc.shadowmapIndex)`;
   - `77453 SetCurrentRenderTarget(0, -1, 3 = SRTM_RESTORE, true)`;
   - `77247 ApplyState`.
   - Mode names: `CL/R/RendererShadowState.h:50-59`.
6. `106436(desc.camera (+0x40), desc.shaderAccumulator (+0x48), flags | 0x400)` (Q +0x157..+0x167). Ghidra labels it `Renderer::SubmitAccumulator`. This **is the BSBatchRenderer draw of the cascade**.
7. `77250` (pop).
8. Build `desc.lightTransform` (+0x00..+0x3F) from the cascade camera's world rotate (+0x7C..+0x9C), world translate (+0xA0) and frustum (+0x150..+0x168, ortho flag +0x168).
   - The viewport port (+0xD0..+0xDC) rescales the frustum when the port is not full (Q +0x178..; D body end).

Viewport: the cascade camera's port (+0x174..+0x180) and `desc.port` are written by `UpdateCamera` (§1.4). With `bDirShadowMapFullViewPort` = 1 (data 391860; exe default 1) the port is the full map. C.

**Clean per-cascade skip point.** Yes: calls H3 and H4 to `107604`, and H2 to `107602`. All are E8 calls, so `hook::call<T>` works (`LS/src/Hook.h`).

### 1.4 `UpdateCamera` 108496 (D 015.c:81413), what changes every frame

Per frame, also on frames where the cascade is reused (C, field writes listed from the D body):
- `startSplitDistances[i]` +0x598 and `endSplitDistances[i]` +0x5A4 (formula LSS §4.3).
- **Each cascade camera.** Light rotation; translation = texel-snapped centre minus `15000·lightDir`; frustum; port (+0x174).
- **Descriptor fields** written: `clipPlanes` (+0x5C..+0x7B), `unitsPerTexel` (+0xCC), `port` (+0xD0..+0xDC).
  - Cascade cull planes: `desc.cullingProcess->customCullPlanes` (+0xAC) and `doCustomCullPlanes` (+0x11F), built by `108499`. B hooks that call at +0x1C12 (`B/src/EngineFixes/ShadowmapCascadeCullingFix.cpp:10`).
- Full-frustum cull planes go into every `fullFrustumCullingProcessArray[i]` (+0x580) the same way (+0xAC, +0x11F).
- **Never written by 108496:** `lightTransform` (+0x00..+0x3F). This was checked with a grep for descriptor writes in the body; the only descriptor writes are +0x5C..+0x78, +0xCC and +0xD0..+0xDC.

**Fit.** The far box is fitted from the 8 split corners projected to light space (a corner loop with `70639`, then min/max). `unitsPerTexel` seems to have hysteresis: it is kept unless the fitted extent outgrows `res·unitsPerTexel`. That would leave some slack around the split. **L, unverified**; it decides how tight the coverage guard can be (U6).

## 2. Culling

### 2.1 Where

All sun culling happens in `107132`, before RenderShadowMaps. Nothing is culled inside 108489. C.
- **`108492` DirShadowLightCulling** (107132+0x126; D 015.c:81302).
  - One cull against the **full** shadow frustum, `fullFrustumCamera` (+0x578), split over `data 415016` jobs. Each job uses `fullFrustumCullingProcessArray[i]` and the job arrays `data 415017`.
  - Then a final `BSCullingProcess::Process(ctx0, 1, 1)` over a root list (`*(...+0x10)+0x58`).
- **`108488` Accumulate** (vslot 9, called at 107137+0x75; D 015.c:81219). For each cascade:
  - write `accumulator +0x160 = slot+1`, `+0x164 = 1<<slot`, `+0x168 = i`, `+0x12E = 1`;
  - then `107602(light, desc_i, slotCounter, &fullFrustumCullingProcessArray, i+0xB)`.
- **`107602`** (D 015.c:57372). Builds a CullingContext with camera = `desc.camera` and accumulator = `desc.shaderAccumulator`.
  - If `desc.cullingProcess->doCustomCullPlanes`, it uses the cascade's own planes (+0xAC).
  - Then, for each full-cull process `k`: `BSCullingProcess::Process(ctx, 2)` over that process's visible set. This re-tests the full-cull results against the cascade's planes and fills its accumulator.
  - Ends with `++*slotCounter`.

### 2.2 Skipping the far cull

H2 skips the far cascade's mode-2 pass entirely. Remember `++*slotCounter`. The full-frustum cull (108492) still runs at full distance.

### 2.3 Phase 2: shrink the shared cull on reuse frames (L)

In H1, before calling the original 108492, copy `descs[0].cullingProcess->customCullPlanes` (0x70 bytes at +0xAC, `CL/N/NiCullingProcess.h:80`) into each `fullFrustumCullingProcessArray[k]->customCullPlanes`. `doCustomCullPlanes` is already 1.

**Why cascade 0 is unchanged.** Cascade 0's volume is inside the full volume, and 107602 re-tests cascade 0's own planes. `108496` rewrites these planes every frame, so there is no restore to do (restoring is still cheap insurance).

**Validate.** Cascade-0 draw counts must be identical with and without this. Shadow pop-in near the split must be absent. U11 covers the unknown use of the final root-list Process.

## 3. Clears and lifetime

### 3.1 Targets: separate textures (D 015.c:37293-37307 inside `107175` 015.c:36833; property layout `CL/R/RenderTargetProperties.h:24-31`)

| Target | Created with | Used by |
|---|---|---|
| 2 `kSHADOWMAPS_ESRAM` | `width = height = data 415268`, **`arraySize = iNumSplits:Display`** (data 391727 = the GMST value, Q `id 0x20d9050`), `use16BitsDepth` from data 391292 | **sun cascades only**, slice `i` |
| 3 `kVOLUMETRIC_LIGHTING_SHADOWMAPS_ESRAM` | `res >> 3` square, `arraySize = iNumSplits` | sun cascades, loop A (VL) |
| 4 `kSHADOWMAPS` | `res`, `arraySize = 8` | focus shadows (slice `data 255253 + i`), local frustum/parabolic lights (slice from the free mask `data 391715`, §1.3) |

These are three separate `CreateDepthStencilTarget` calls with different array sizes, so they are three D3D textures (L; runtime check U3). LS LLF already assumes 8 engine slices for `kSHADOWMAPS` (`LS/src/Features/LightLimitFixLocalShadows.cpp:36`).
**So sun cascades and local or focus lights never share a slice.**

### 3.2 Clear

Each sun cascade is cleared every frame it is rendered:
- in `107604` with `SRTM_CLEAR_DEPTH` on `(renderTarget, shadowmapIndex)` (§1.3);
- `clearRenderTarget = 1` is set for every cascade descriptor in the constructor `108485` (D 015.c:80979: `+0xE8 = 1`, `+0x54 = -1`, `+0x58 = i`);
- no later write to +0xE8 was found for sun descriptors.

`77454` only records target, mode and slice in the shadow state and sets the dirty bit (D 010.c, `RenderTargetManager__SetCurrentDepthStencilTarget`). The actual `ClearDepthStencilView` on the slice's DSV (`DepthStencilData::views[8]`, `CL/R/RenderTargetData.h:20-27`) happens in `ApplyState 77247`. **L** (the ApplyState body was not traced).

### 3.3 Lifetime of a skipped slice

The slice keeps last frame's depth if nothing else binds target 2.
- A search of D for `renderTarget = 2` finds only `108489` (015.c:81280).
- The other `SetCurrentDepthStencilTarget(..., 2, ...)` hit is mode 2 (clear stencil) on the current target (`106617`, 015.c:19737), not target 2.
- **Static C; confirm at runtime (U2).**

## 4. Consumers and matrices

### 4.1 Convention of `lightTransform`

`lightTransform` is row-major `XMFLOAT4X4` (`CL/B/BSShadowLight.h`), row-vector convention:
`[u v z w] = [x y z 1]_absWorld · M`, where (u, v) is the shadow-map **uv** (0..1), z is the depth compare value, and w = 1 (orthographic).

Evidence:
- The shadow mask samples `float3(positionLS.xy, cascade)` directly (LS `package/Shaders/Utility.hlsl:530-533`).
- LS and CS shaders apply `ShadowProj` (the same bytes uploaded column-major) to **absolute** positions:
  - `positionWS + CameraPosAdjust` (`package/Shaders/ExponentialHeightFog/VolumetricFogLighting.hlsli:47-48`, `LiteShaders/ERFog/ERFogInjectCS.hlsl:67-68`);
  - `PhysicalSky/ApShadow.hlsli:62` projects `CameraPosAdjust` itself.

Only `107604` writes it (§1.3 step 8, §1.4).

### 4.2 Engine consumers: all rebuild from `lightTransform` and the current eye every draw (C)

- **Shadow mask, `107764`** (BSUtilityShader shadow-light constants; D 015.c:65414; caller 107762 SetupGeometry 015.c:64844).
  - For the sun (not frustum, not parabolic), each cascade `i < shadowMapCount` whose bit is set in the pass mask gets
    `ShadowMapProj[i] = M_i` with row 3 replaced by `row3 + e.x·row0 + e.y·row1 + e.z·row2`.
  - `e = eye (data 388909-388911)`, minus `SSN.lightingOffset` (+0x2E8) in modes 0x11/0x16 when data 390933 is 0.
  - Stored as `float4x3` (transpose `109814`) in PS b2 `ShadowMapProj[3]` c16 (LS `package/Shaders/Utility.hlsl:322`).
  - Focus matrices are built the same way.
  - The bias (`AlphaTestRef.y/.z`) comes from `light+0x540` (shadowBiasScale), not from per-frame cascade data.
  - The mask binds the depth SRV of `descs[0].renderTarget` (`107763`, `&data411421 + rt*0x98` = `DepthStencilData` stride).
- **Vanilla volumetric lighting, `107027`** (D 015.c:30588):
  - same `M_i` plus eye fold-in for `min(shadowMapCount, 2)` cascades;
  - depth thresholds from `endSplitDistances` (+0x5A4 / +0x5A8).
- **Split distances.** `Start/EndSplitDistances` come from +0x598 / +0x5A4, which are rewritten each frame by 108496. They do not depend on the camera position, only on near/far and the settings, so they are the same on render and reuse frames. They are read in the mask PS (`Utility.hlsl:505-557`, cascade pick and the 0/1 blend band).

### 4.3 LiteShaders consumers

- **`src/ShadowCapture.cpp`.**
  - Captures PS t4, the cascade array, at the first `RenderShadowmask` Utility draw of the frame (`:81-91`).
  - Copies `descs[i].lightTransform`, its inverse and the split distances into t98 (`:53-78`).
  - On reuse frames it copies the stale far matrix, which matches the stale slice. Correct.
  - Used by `src/Features/ERVolumetricFog.cpp:437-470` (ERFogInjectCS) and `kMaxAge` reuse (`:32`), both unaffected.
- **DeferredLights / Deferred** use the engine `kSHADOW_MASK` (`src/Features/DeferredLights.cpp:12,237`, `src/Deferred.cpp:368`), which is produced per frame from the consistent pair. Correct.
- **ERAOShadows / ScreenSpaceShadows** use the depth buffer `kPOST_ZPREPASS_COPY` (`ERAOShadows.cpp:248`, `ScreenSpaceShadows.cpp:288`), not cascades.
- **Skylighting** dropped cascade visibility (`src/Features/Skylighting.cpp:13`).
- **VolumetricLighting** (CS port) runs the vanilla VL path (`107023` → `107027`). It is consistent only if H3 is skipped together with H4 (§0.6).

### 4.4 Correcting a camera-relative matrix (only for code that caches one)

Write `R` for rows 0..2 of `M` and `t` for row 3.
- The camera-relative matrix the engine uses is `M_rel(e) = [R ; t + e·R]`, where `e·R = e.x·R0 + e.y·R1 + e.z·R2`.
- To move a cached `M_rel(e_old)` to the current eye: keep `R` and set `row3_new = row3_old + (e_new − e_old)·R`. In HLSL column-major terms, add `mul((float3x4)ShadowProj, ...)` of the delta to the translation column.
- No engine or LS path needs this today. They all keep `M` absolute and fold in the current eye (§4.2-4.3).

## 5. Coverage guard math

### 5.1 Exact form

1. Corners of the current far split. Use the view camera that 107132 gives to `UpdateCamera` (`*(data 415032 + 0x128)`; U12: is it the same as `Main::WorldRootCamera()`?) and depths `d ∈ {start[1], end[1]}`:
   `c = eye + d·(fwd + x·right + y·up)`, with (x, y) from the camera `NiFrustum` left/right/top/bottom (tangents at unit depth, L).
   108496 builds its split points as `eye + s·dir` (`local_348 = s*dir + camPos`), so the distances lie along the view direction (L).
2. Compute `[u v] = [c 1]·M_far_stale`. Refresh if any u or v leaves `[ε, 1-ε]`.
3. For an ortho map, receivers covered in uv also have their casters in the map, because a caster and its receiver share light-space xy.

### 5.2 Cheaper form

Refresh when the camera forward turned more than about 1-2° since the far render, or the eye moved more than about 64 units.
A pure forward move exposes only a thin strip at the faded far end (§0.6). Tune against U6/U7.

## 6. Prior art (local trees)

- **Bottled.** No sun-cascade cadence or reuse: the search for `cadence|throttl|cached shadow|skip.*cascade` in `B/src`, `B/features` found none.
  - Related throttles: LLF local-shadow cache `LocalShadowUpdatesPerFrame` (`B/src/Features/LightLimitFix.cpp:41,81,1608`), Terrain Shadows `ShadowUpdate.cs.hlsl`.
  - Cascade hooks: `ShadowmapCascadeRasterizerFix` (108489+0xC6, per-cascade raster states), `ShadowmapCascadeCullingFix` (108496+0x1C12, plane fix), `InteriorSun` (108492 detour, replaces the job arrays).
- **CS / bottled-tlp / PIXL** contain the same `ShadowmapCascadeRasterizerFix` site (`skyrim-community-shaders/src/EngineFixes/ShadowmapCascadeRasterizerFix.cpp:6`, `PIXL-Renderer/engine/EngineFixes/...:6`). No cadence.
- **ENB** (`NAT.ENB` presets): only `EnableDetailedShadow` / `DetailedShadowQuality`. No cascade-interval setting in the local ini files. ENB's binary was not inspected.
- **LS.** `LLFLocalShadows` budget and cache (`src/Features/LightLimitFixLocalShadows.cpp:236-240,466`) is the in-house reuse precedent for local lights.

## 7. Unknowns, and what would settle each

| # | Unknown | Settle by |
|---|---|---|
| U1 | Share of shadow draws and CPU in cascade 1 versus cascade 0 | Time each H4 call (QPC) and count draws while `depthStencil == 2`, per `shadowmapIndex` (LS InstancingProbe/PerfOverlay already classify shadow passes) |
| U2 | Nothing else writes target 2 between frames (static search only) | Debug build: log every `SetCurrentDepthStencilTarget` with target 2 / DSV bind of that texture; or checksum slice 1 on a reuse frame |
| U3 | `depthStencils[2].texture != depthStencils[4].texture` at runtime | Pointer compare once at load |
| U4 | Meaning of SubmitAccumulator flags 0x100 / 0x400, and whether submit clears the accumulator's passes | Trace `106436` → `FinishAccumulating` dispatch (RR §8.2, handler for modes 0x0C-0x11) |
| U5 | Live `iEnableShadowCastingFlag` (loop A on or off) | Read the GMST at runtime |
| U6 | Tightness of the far box fit and the `unitsPerTexel` hysteresis (guard tolerance) | Log the far camera frustum and position each frame while turning and walking |
| U7 | What the shadow-mask sampler returns outside `[0,1]` uv (s3/s4 address mode) | Read the sampler desc at the mask draw (`PSGetSamplers`) |
| U8 | Side effects of the skipped mode-2 Process on geometry state (fade or LOD flags) | Diff the far geometry flags on skip and non-skip frames; look for visual pops |
| U9 | Readers of the far `desc.clipPlanes` (+0x5C) outside its own render (vslots 0xE / 0xF) | xref vslot 0xF (`TransformClipSpacePlanes`) callers |
| U10 | Value of data 255253 (focus slice base) | Read at runtime (not needed for the sun) |
| U11 | Effect of phase 2 (shrunk full cull) on the final root-list `Process` in 108492 and on InteriorSun-style job arrays | Draw-count diff of cascade 0 with phase 2 on and off |
| U12 | Is `*(data 415032 + 0x128)` the same as `Main::WorldRootCamera()`? | Pointer compare in H1 |
| U13 | Whether `ApplyState` clears exactly `views[slice]` | Covered by the U2 checksum test |

Not done: no runtime test. The ApplyState clear, the 0x100/0x400 flags and the SE/1.6 offset of `107132+0x126` were not verified. Use the H1 detour on the 108492 entry instead of that offset.
