# HiZ Occlusion Culling + water cubemap throttle (Bottled Shaders ports)

Status: implemented 2026-12-01 (unreleased, untested in game). Foundation ports (plumbing, no visible look), allowed
under the "CS ports only as foundations" rule. Source: D:\Modding\bottled-shaders (commit 61f728aab),
GPL-3.0. Why: the user's Bottled install is faster in the same wilderness spot; its SettingsUser.json has HiZ
Occlusion on (threshold 30, bias 0.035, motion margin 8), Throttle Water Cubemap on, plus DLSS / grass optimisations
(ported separately or not at all).

## 1. HiZ Occlusion Culling (`src/Features/HiZOcclusion.cpp`, `package/Shaders/LiteShaders/HiZOcclusion/*`)

### Ported

| Bottled | LiteShaders |
|---|---|
| `Hooks.cpp` BSAccumProcess_RegisterObject call thunk | `HiZOcclusionFeature::RegisterObject` (feature InstallHooks) |
| thread-local pending lists + mutex registry | same (raw pointers, merged + deduplicated in Prepass) |
| `InitHiZResources` (R32_FLOAT full mip chain from kPOST_ZPREPASS_COPY) | `EnsureResources` + `BuildPyramid` (no fused mip-1 variant) |
| `HiZBuildLevel0CS`, `HiZDownsampleCS` | same, farthest-depth reduction in `HiZCommon.hlsli` |
| `HiZTestCS` v3.0 | camera path only (no sweep, no debug overlay) |
| triple-buffered staging + event queries, newest-ready read | same (`ReadResults`, never waits) |
| `ProcessVisibilityResults` (consecutive counter, keep state on unprocessed) | `Process` |
| `UpdateCameraMotion` (camera cut 1000 units / 30 deg, motion margin) | same |
| `IsPlayerAttachedGeometry` (player 1st/3rd, grabbed object) | `PlayerAttached` |
| occluded flag bit 30 on NiAVObject flags | same, set/cleared with atomic_ref |

### Hook

- Call site `REL::RelocationID(74809, 76558) + REL::Relocate(0x73, 0xD3)` (AE: 76558+0xD3), target
  `REL::RelocationID(99923, 106567)`, both IDs from Bottled. Verified at install: E8 opcode (`hook::IsCall`, the usual
  `expected E8 call ... ABORTED` line) and the rel32 destination must be the target. Otherwise it logs
  `expected call to base+..., found base+...; ABORTED` and the feature fails (vanilla path, nothing culled).
- Collects and culls only when: feature enabled and not failed, the Prepass of the last frame ran, render mode
  `kNormal`, accumulator camera = `Main::WorldRootCamera()`, not InReflection (cubemaps), geometry owned by a
  reference (terrain / LOD never), not the player, the player's 1st/3rd person 3D or the grabbed object.
  First person (0x16), shadow maps, water reflections (0x15), local map are other render modes: never touched.

### Depth convention

One define, `REVERSE_Z`, in `HiZCommon.hlsli` (`FarthestDepth`) and HiZTestCS (`NearPlaneZ`, `FrameBuffer::FarPlaneDepth`).
The C++ picks it from the z-prepass depth copy's SRV format: a float copy (R32_FLOAT_X8X24 / R32_FLOAT) only exists
while the Reverse-Z port converted the depth targets, and then the engine PerFrame (bound directly at b12, not via
`SharedData::BindForCompute`, which may hand out the forward-convention copy) holds the reversed main projection.
Changing the convention recompiles the three shaders.

### Shared pyramid decision: not shared

The Grass Optimizations port's `HiZPyramid` is 1/4 resolution, capped at 7 mips, and built from the live main
depth at grass draw time. The HiZ test needs the full mip chain down to 1x1 (a large object's rect must fit 2x2
texels of some level, else the 4-corner test is not conservative) and the z-prepass copy at Prepass time. Bottled
keeps two pyramids as well. Cost of the second one: one full-res copy + ~11 small reductions per frame.

### Defaults

Feature on (falls back cleanly: no hook = Fail, no Prepass = nothing collected and all flags cleared).
consecutiveOccludedThreshold 30, conservativeBias 0.035, motionMarginFrames 8 (the user's Bottled values).
Menu: enable (base), the three values, status, "Tested / occluded / culled this frame".

### Deviations

- Gated by shader replacement: LiteShaders' Feature::Prepass only runs while "Replace vanilla shaders" is on.
- No shadow-caster sweep culling (Bottled default off: `cullRenderMode` defaults to World only), no mode 12 (shadow
  mask) culling, no debug overlay / Hi-Z viewer / GPU timers, no LLF particle-light-emitter exclusion (LiteShaders
  has no particle lights), no Terrain Blending depth source.
- Camera-relative bounds use `FrameBuffer::CameraPosAdjust` from the bound b12 instead of a CPU eye position, so
  the test always matches the camera it projects with.
- When a frame has no Prepass (menus, shader replacement off, disabled) or the main/loading menu is open, every
  culled flag is cleared and collection stops (Bottled only clears on main/loading menu).

### Risks

- Popping: an object behind an occluder that moves away (door, walking around a corner) stays hidden 1-3 frames
  until a fresh result arrives. Mitigations: motion margin, threshold 30, camera-cut reset.
- Occluders must be in the z-prepass. Things drawn only after it (alpha-blended, some effects) never occlude, which
  is safe; nothing culls on their behalf.
- Flag bit 30 of NiAVObject flags is assumed unused by the engine and other mods (Bottled ships the same).
- Geometry is held by NiPointer while pending (up to 3 frames) or culled; releasing the last reference happens on
  the render thread.
- With the Reverse-Z port: correctness depends on the engine PerFrame holding the reversed projection at Prepass
  time (that port's OnPerFrameUnmap design). If the culling looks wrong only with Reverse-Z on, check this first.

## 2. Throttle water reflection cubemap (`src/Hooks.cpp`, core setting `throttleWaterCubemap`)

- Bottled `Deferred.cpp` BSCubeMapCamera_RenderCubemap logic inside LiteShaders' existing vtable hook
  (`VTABLE_BSCubeMapCamera` slot 0x35, already installed for InReflection). The engine draws the water reflection
  cubemap in two calls per frame (`a4` = last call): the first is held back; the last draws a single face, rotating
  through faces 0, 1, 4, 2, 3, 5. Any other call pattern renders the held faces and then the call as asked.
- Default on (Bottled default). Settings.json `throttleWaterCubemap`; menu "Throttle water reflection cubemap"
  under the core switches; logged in the startup `config:` line.
- Only installed with the shader-replacement hooks (AE 1.7.99+), but works whether replacement is ticked or not.
- Risk: water reflections of fast changes (lightning, moving sun at timescale) update over 6 frames instead of 3.

## In-game tests

1. FPS A/B in the same wilderness spot (the lake from the capture): HiZ Occlusion on/off, then the throttle on/off.
   Expect the HiZ gain mostly when CPU bound (GPU usage < 95 %).
2. Popping: walk and turn quickly around buildings and rocks in a town and in the forest; look for objects
   appearing late. If seen, raise "Consecutive occluded frames" or "Motion margin" and report.
3. Teleport (coc / fast travel), open the map, load a save: nothing should stay missing afterwards.
4. Water: reflections still update (sky / mountains move with the camera) with the throttle on.
5. Log lines:
   - `hook [HiZOcclusion] cull -> BSShaderAccumulator::RegisterObject at base+0x...`
   - `[HiZOcclusion] pyramid 2560x1440, 12 mips`
   - debug: `[HiZOcclusion] status: running` (or `running (reverse-Z depth)`)
   - `config: ... throttleWaterCubemap=true ...`
   - Bad: `expected E8 call ... ABORTED`, `expected call to base+...; ABORTED`, `[HiZOcclusion] ...; feature disabled`.

## DECISIONS draft

- **HiZ Occlusion ported as a foundation (camera pass only).** Bottled's default culls only the World render mode;
  sweep-based shadow-caster culling and debug tooling are left out. Defaults are the user's tuned Bottled values
  (30 / 0.035 / 8), more conservative than Bottled's own.
- **Separate Hi-Z pyramid from Grass Optimizations.** Different source timing, resolution and mip count; sharing
  would make one of the two tests non-conservative.
- **Depth convention from the depth copy's format.** Float copy = Reverse-Z active = compile with REVERSE_Z and bind
  the engine PerFrame directly. Keeps HiZ independent of how the Reverse-Z port wraps LiteShaders' own passes.
- **Clear all culled flags whenever a frame runs without Prepass.** Prevents objects staying hidden while the pyramid
  is stale (shader replacement unticked, menus).
- **Water cubemap throttle as a core setting, default on**, inside the existing RenderCubemap hook.
