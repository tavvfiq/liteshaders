# Grass Optimizations port (Bottled Shaders → LiteShaders)

Status: implemented 2026-12-01. Unreleased and untested in game. Default **on**.

## What it does

Vanilla grass issues one instanced draw per engine instance group. Dense wilderness grass therefore costs thousands of
draw calls per frame, so it is CPU- and draw-call-bound at 1440p. This port replaces that with GPU-driven drawing:

1. **Capture.** Every engine grass group is copied when the engine adds it. A worker thread packs each instance into
   16 bytes (a quaternion plus halves). Captured data goes into a bucket per mesh + material.
2. **Upload.** On the render thread, captured instances are uploaded to the bucket's GPU buffer within a per-frame
   byte budget. Removal gaps are compacted (defrag).
3. **CPU cull.** Once per frame, at the first main-view grass `SetupGeometry`:
   - Each bucket's cell runs are culled with SSE against the frustum and the grass distance.
   - The visible group ranges go into a shared slice table.
4. **GPU cull.** `GrassCullingCS` runs per instance:
   - Frustum and distance.
   - Projected size, with density thinning toward Minimum density and a mesh-cost bias.
   - Edge fade and fade-in.
   - Hi-Z occlusion.
   - Survivors are compacted into a record buffer, and the instance count goes into the indirect args.
5. **Draw.**
   - Each bucket issues one `DrawIndexedInstancedIndirect` through a proxy shape the engine culls and sorts like any
     other.
   - Native shapes the buckets fully cover draw nothing.
   - Grass not yet captured keeps the engine path.

## Ported pieces

Source: `D:\Modding\bottled-shaders` @ 61f728aab.

| Bottled | LiteShaders |
|---|---|
| `src/Features/GrassOptimizations.{h,cpp}` | `src/Features/GrassOptimizations.{h,cpp}`, rewritten onto LiteShaders' `Feature` (settings, menu, hooks, frame boundary) |
| `GrassOptimizations/GrassBucket.h`, `GrassBucketStore.{h,cpp}`, `GrassBucketBuffers.cpp`, `GrassBucketCulling.cpp`, `HiZPyramid.{h,cpp}` | same names under `src/Features/GrassOptimizations/`, near-verbatim |
| `GrassOptimizations/GrassMeshLibrary.{h,cpp}` | reduced: mesh identity and bucket proxy only |
| Bottled framework (`Buffer.h`, `winrt::com_ptr`, `BS::thread_pool`, `DX::ThrowIfFailed`, globals) | `src/Features/GrassOptimizations/Compat.h`, minimal equivalents |
| `Util::ComputeFrustumPlanes` | copied into `GrassBucketCulling.cpp` |
| `features/Grass Optimizations/Shaders/*` | already synced (`package/Shaders/GrassOptimizations/*`) |
| `RunGrass.hlsl` `GRASS_OPTIMIZATIONS` paths | already in the synced replica; adjusted by patch 67 |

## Hooks (AE 1.7.99+ only)

- All sites were checked offline against SkyrimSE 1.7.104 with `versionlib-1-7-104-0.bin`, using a scratch capstone
  script.
- Every call site is E8-checked at runtime, and the draw loop is byte-checked. All checks run before anything is written.
- A mismatch throws, so the feature is disabled and grass stays vanilla. The log line is `hook site … ABORTED`.

| Hook | Site (AE ID + 1.7.99 offset) | Verified on 1.7.104 |
|---|---|---|
| AddQueuedGroup (GID buffer) | call 15373 + 0x768 | E8 → 0xfe31b0 |
| AddQueuedGroup (GID file) | call 15374 + 0x384 | E8 → 0xfe3610 |
| AddGroup (GID buffer) | call 15373 + 0x76F | E8 → 0xfe2ae0 |
| AddGroup (GID file) | call 15374 + 0x38B | E8 → 0xfe2ff0 |
| LoadGrassType ×3 | calls 15372 + 0x305, 15373 + 0x590, 15374 + 0x25C | E8 → 0x209c60 (all three) |
| AttachQueuedGroups | detour 76335 | 0xfe3b80 |
| BSMultiStreamInstanceTriShape vtable | slots 0 (dtor), 0x3A DoneAddingInstances, 0x3C AddGroup, 0x3D RemoveGroup | slots → 0xfe4280 / 0xfe28b0 / 0xfe2c80 / 0xfe37a0 |
| NiNode vtable | slot 0x34 OnVisible (grass root only) | — |
| BSGrassShader vtable | slot 6 SetupGeometry (= 106685), slot 4 SetupMaterial (= 106683) | read from the exe vtable |
| Draw loop | 107637 + 0x648 (13 bytes) | see below |

**The draw-loop patch** (107637 + 0x648 … 0x655):

- The patched code is `mov rdx, r14` / `call DrawInstanceTriShape` (through the trampoline) / `jmp +0x73A` (the
  function epilogue).
- The original bytes it checks are `45 8B AE 70 01 00 00 33 FF 41 0F B7 86` (the per-group loop start). The epilogue
  must start with `4C 8B 6C 24 48`.
- The patched and original bytes are both kept. `SyncDrawPatch` swaps them at Present, the same way as the Lighting
  render-space patch:
  - Applied only while the feature is active: enabled, not failed, and Grass shaders replaced.
  - Otherwise the vanilla loop runs, and it sets the per-group fade index (cb7) the vanilla shader needs.
- Bottled applies it permanently.

**Runtime gating.** Every thunk passes through while inactive, and capture keeps running so re-enabling needs no cell
reload. Hooks are installed only when the feature is enabled at startup.

## Deviations from Bottled

- **Bucket constant window at VS b3, not b13.** b13 is LiteParams here, used by ER grass wind, ER AO and SSGI.
  Patch 67 moves it, then drops the `!defined(GRASS_OPTIMIZATIONS)` guards on the LiteShaders paths. As a result, ER
  gust wind, ER AO + contact shadows, SSGI, LLF and Skylighting all apply to instanced grass.
- **ER gusts on the instanced path.** Patch 67 adds `ERMaterials::GrassGust` at the instance's absolute world XY
  (instance + group origin), the same field as the engine path.
  - WindTimer / PreviousWindTimer for the window come from the cull time base. Bottled leaves them at 0;
    `UploadCullBucketConstants` fills c17.w / c18.w.
  - Assumption: `timerValues[4]·2π/600` equals the engine's grass WindTimer. Bottled uses it for the same instances'
    sway, so the gusts stay continuous across the native-to-bucket switch.
- **Fade-buffer skip patch (106685 + 0x6A2 → 0x7D6) not ported.** It lies inside `BSGrassShader::SetupGeometry`,
  which optimized and covered passes skip entirely. It only saves CPU on native passes.
- **Not ported:**
  - Mesh LOD (`meshes\LOD\Grass\*_LOD0/1.nif`). It needs authored files, and Bottled has it off by default. Tier 0 only.
  - Complex-grass texture probe (`DetectComplexCS`). Only `GRASS_LIGHTING` reads it, and LiteShaders has no Grass
    Lighting.
  - PBR grass. LiteShaders' TruePBR does not convert grass.
  - Grass collision.
  - Dynamic resolution.
  - Profiler passes and translations.
- **Hi-Z source and Reverse-Z.** The source is `D3D::DepthSRV()`, fetched after the depth target is unbound. Under
  Reverse-Z this is the forward-convention mirror, and the SharedData PerFrame snapshot used for the cull matrix is
  standardized. So the grass compute shaders always compile without `REVERSE_Z` and compare forward-Z (Hi-Z = farthest
  = max). `GrassHiZCS` reads `Texture2D<float>` (patch 67) so the R32_FLOAT mirror and the R24 UNORM view both bind
  cleanly.
- **Scalar deleting destructor thunk.** It keeps the flags argument (`void* thunk(T*, uint32_t)`). Bottled drops it.
- **Main-camera check.** It uses LiteShaders' main-world PerFrame snapshot (`SharedData::PerFrameSnapshot`) instead of
  Bottled's cached frame buffer.
- **Vanilla-shader fallback.** It covers the replica still compiling, and depth-only passes without a PS:
  - Bucket proxies draw nothing, and native shapes draw all their groups through the engine path
    (`Hooks::ReplacedTechnique()`).
  - Known transient: the draw loop is patched but the vanilla shader is bound, so cb7 (the fade index) is not set for
    those native draws. Grass fade may look wrong for the few frames while RunGrass compiles.

## Shared Hi-Z pyramid (for the HiZ Occlusion / water fork)

`GrassOptimizationsAPI::Get().HiZ()` returns `const HiZPyramid&` (`src/Features/GrassOptimizations/HiZPyramid.h`):

- **Build:** `Build(device, ctx)`, once per frame.
  - Grass calls it from the first main-view grass `SetupGeometry`, mid opaque pass, when Occlusion culling is on.
  - It reads the live main depth with OM unbound, and restores OM afterwards.
- **Validity:**
  - `IsValid()`.
  - `GetBuildFrame()` returns `GrassGlobals::Frame()` of the last successful build, or 0. A consumer must check that
    it equals `GrassGlobals::Frame()`.
- **Views and sizes:**
  - `GetSRV()` returns the R32_FLOAT full mip chain, or null when invalid.
  - `GetWidth()` / `GetHeight()` give the valid base size, 1/4 of the screen (`kDownsampleFactor`). The texture is
    padded to 64-texel tiles; padding reads as far.
  - `GetMipCount()` is at most 7. It is 1 when SPD failed.
- **Convention:** forward depth (0 near, 1 far). Each texel is the farthest depth of its footprint (max). Under
  Reverse-Z it is still forward, built from the mirror. Occluded means the object's nearest depth > the texel.
- **Lifetime:** `ClearShaderCache()` and `Invalidate()` exist. The texture is sized at the first build and on
  resolution change.

## Menu and defaults

- **Controls:**
  - Enabled.
  - Occlusion culling (Hi-Z) and Occlusion bias.
  - Render distance (0 = INI `fGrassStartFadeDistance + fGrassFadeRange`).
  - Edge fade start.
  - Full-detail / Min pixel size.
  - Minimum density.
  - Mesh cost bias and its start distance.
  - Invisible fade cull.
  - Simple shading below.
- **Stats:**
  - Buckets and captured instances.
  - From the last cull: visible buckets and instances submitted. Drawn and GPU-culled counts come from an args
    readback every 30 frames.
  - Per frame: indirect draws vs engine group draws replaced and left.
- **Default on.** It builds, and it falls back cleanly in every failure path:
  - The hook checks throw, so the feature is disabled and grass stays vanilla.
  - The draw patch is reverted whenever the feature is inactive.
  - No D3D11.1 context, or no cull CS, leaves only engine draws.
  - Uncaptured grass uses the engine path.
- **Restart:** turning it on at runtime needs a restart if it was off at startup, because hooks install only then.

## Risks

- Untested in game. The hooks are byte-verified but their behaviour is only proven in Bottled.
- The `NiNode` vtable slot 0x34 is hooked for every NiNode. The fast path is one pointer compare.
- Fade transient while RunGrass recompiles (see Deviations).
- The bucket VS reads PerFrame b12 directly (`FrameBuffer::CameraViewProj`). Bucket proxies are only queued for the
  main view, as in Bottled.
- Proxies keep the first captured shape's property. Shapes that differ only in property state the bucket key ignores
  share a bucket, as in Bottled.
- Memory: about 16 B per captured instance plus cull output pages. These grow with grass density and are trimmed
  after 600 idle frames.

## In-game test

1. Install, delete `ShaderCache\LiteShaders`, and load an exterior save. The log should show:
   - `[GrassOptimizations] hooks installed: 8 call sites, 7 vfuncs, 1 detour, draw-loop patch at base+0x155f698 (applied while active)`
   - `[GrassOptimizations] grass draw-loop patch applied (optimized)`
2. **FPS A/B** in the same dense-grass wilderness spot and view, after 10 s of standing still. Untick Grass
   Optimizations (the patch reverts at once), note FPS, tick it again. Menu stats: indirect draws should be tens, and
   engine group draws left should be near 0 once cells are captured.
3. **Popping.** Walk and turn quickly. Grass should not blink at screen edges or behind rocks. If it does, turn off
   Occlusion culling, or raise Occlusion bias.
4. **ER wind:** gusts still travel across the grass, with no seam or jump where buckets take over.
5. **ER AO:** contact shadows and ambient darkening still on grass (AO view).
6. **LLF:** torches and candles still light grass.
7. **Edge cases:** grass at the render-distance edge, in fast travel, after cell loads, and in interiors (no grass). Bad
   signs: `ABORTED`, `feature disabled`, `failed to compile`.

## DECISIONS (draft entries)

- **D-GO1 — Grass Optimizations ported as a foundation (Bottled, GPL-3.0).** Allowed under er-style-over-cs-ports: it
  is performance plumbing with no look of its own. The bucket code is kept near-verbatim behind a small `Compat.h` so
  future Bottled syncs stay diffable.
- **D-GO2 — Bucket constant window moved to VS b3.** b13 is LiteParams. Moving the bucket window lets every LiteShaders
  grass path (ER wind, ER AO, SSGI) work on instanced grass instead of being compiled out.
- **D-GO3 — Draw-loop patch applied only while active, swapped at Present.** This keeps the vanilla per-group fade path
  intact whenever the Grass replica is not in use. The fade-buffer skip patch is not ported (CPU-only saving).
- **D-GO4 — No mesh LOD, no complex probe, no PBR grass.** Each needs content or features LiteShaders does not have.
- **D-GO5 — Hi-Z in forward convention, also under Reverse-Z.** The source is the forward mirror and the cull matrix is
  the standardized snapshot, so no `REVERSE_Z` compile is needed. The pyramid is exposed read-only for other features.
- **D-GO6 — Default on, hooks installed only if enabled at startup.**
