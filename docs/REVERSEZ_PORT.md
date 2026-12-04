# Reverse-Z port (unreleased, untested in game)

Goal: stop distant LOD z-fighting (the light/dark flip of mountains seen in the user's 2026-12-01 capture). Vanilla
uses a 24-bit UNORM depth buffer with the standard projection, so nearly all precision sits near the camera and
overlapping terrain LOD / object LOD resolve to the same depth far away; TAA jitter picks a new winner each frame.
Reversed projection (near = 1, far = 0) + 32-bit float depth spreads precision evenly over the view distance.

Source: Bottled Shaders `src/Features/ReverseZ.{h,cpp}` (GPL-3.0, CS fork), commit in package/Shaders/CS_SOURCE.txt.
Foundation port (allowed by the ER-style rule: nothing visible of its own).

## What was ported

| Bottled piece | LiteShaders |
|---|---|
| Depth targets kMAIN, kMAIN_COPY, kDECAL_OCCLUSION, kPOST_ZPREPASS_COPY, kPOST_WATER_COPY: R24G8 -> R32G8X24 (texture, 8 DSVs, 8 read-only DSVs, depth + stencil SRVs) | same, but all-or-nothing (all new objects are built first, then swapped) |
| `BSShaderRenderTargets::Create` detour (100458 / 107175) | same; also compiles the mirror CS there (may run inside InitD3D) |
| `BSGraphics::State::BuildCameraStateData` (75711 / 77520): reverse proj / viewProj (+ unjittered) of the world camera | same |
| `BSGraphics::State::SetCameraData` (75694 / 77503): flip state per published camera, reverse non-world cameras that render into a converted target | same (cubemap pass = ExtraFlags InReflection) |
| Context hooks: OMSetRenderTargets(+UAVs), OMSetDepthStencilState, RSSetState, RSSetViewports, ClearDepthStencilView, read-backs OMGetDepthStencilState / RSGetState / RSGetViewports; cubemap-face DSV substitution | same |
| PerFrame fixup on Unmap (standard projection uploaded for a reversed pass) | same (SharedData::OnContextUnmap -> ReverseZ::OnPerFrameUnmap) |
| Sky skipped while its replica is not ready; sky / effect sky-object depth bias cleared | same (BeginTechnique, BSSkyShader + BSEffectShader SetupGeometry) |
| `REVERSE_Z` define on every replaced class (Utility too) | ShaderCache BuildDefines |
| Shader cache forced on | ShaderCache::Enabled ignores the switches of the forward classes while active |
| Near-plane override, viewport-bias setting, camera trace log | **not ported** (bias scale fixed at 1) |
| REVERSE_Z-aware replicas of ~11 vanilla ImageSpace shaders + engine compute shaders | **replaced by the forward mirror below** |

Hook IDs checked against `versionlib-1-7-104-0.bin` + the 1.7.104 exe (D:\Modding\skyrim_re): 77520 ->
base+0x101e4e0, 77503 -> base+0x101c660, 107175 -> base+0x153b680, all in .text with normal prologues (control:
77386 SetDirtyStates resolves to base+0x1010de0, as in the user's log). D3D11 vtable indices checked against the SDK
d3d11.h (7, 8, 16, 25, 33, 34, 36, 43, 44, 46, 47, 53, 67, 71, 92, 94, 95).

## LiteShaders addition: the forward view

Bottled replaces every vanilla depth reader with a REVERSE_Z replica. LiteShaders replaces only ISSAOComposite (PS only,
layout-verified), so instead every converted target gets a **forward mirror**: R32_FLOAT, `1 - depth`
(LiteShaders/ReverseZ/ForwardDepthCS.hlsl), refreshed on demand when the target was written (draw with its writable DSV
bound, clear, CopyResource / CopySubresourceRegion into it). A **standardized PerFrame** copy (projection rows and
inverse columns un-reversed) is kept from every engine PerFrame Unmap.

- Engine draws / dispatches (SetDirtyStates hook -> `ReverseZ::BeforeDraw`): replica techniques keep the reversed
  depth SRVs and PerFrame b12; every other technique gets the mirrors in the same slots and the standardized b12 when
  it is a compute dispatch, an ImageSpace technique, or a draw that is not rasterizing into reversed depth. Bound SRVs
  and b12 are tracked through the VS/PS/CS SetShaderResources / SetConstantBuffers hooks; swaps happen only on change.
- LiteShaders' own passes ask explicitly: `D3D::DepthSRV()` and `ReverseZ::ForwardDepth` (ERAO, SSS) return the
  mirror; `SharedData::BindForCompute` / new `BindPerFramePS` bind the standardized PerFrame; the PerFrame snapshot
  (BindForPost, CPU readers) is standardized. None of LiteShaders' own shaders changed; no patch 66 was needed
  (the synced replica tree already carries Bottled's REVERSE_Z code).

## Depth-consumer inventory

| Consumer | Reads | Status |
|---|---|---|
| Replica Lighting / RunGrass / DistantTree / Effect / Particle / BloodSplatter / Water / Sky / Utility | native reversed depth + reversed b12, REVERSE_Z | Bottled code, forced replaced |
| ERAOApply, SSS forward, LLF contact shadows, ER fog particles (inside replicas) | GetScreenDepth (runtime IsReverseProjection) / xy-w only | OK under REVERSE_Z |
| Vanilla ImageSpace: ISSAOCameraZ, ISSAOComposite (fog), DoF / DistantBlur, TAA, WaterBlend, SnowSSS, ApplyVolumetricLighting, ReflectionsRayTracing, SimpleColor, WorldMap | mirror + standardized b12 | covered generically (Bottled's replicas only add `ToStandardDepth` = 1 - d) |
| ISSAOComposite replica (Linear Lighting) | compiled without REVERSE_Z -> treated as vanilla | mirror |
| Engine compute (volumetric lighting, HiZ pre-tests) | mirror + standardized b12 | covered if dispatched through SetDirtyStates |
| ERAO, SSS (CS ports), SSGI, ER fog inject/integrate/composite, ER Atmosphere, ER light shafts, ER tonemap, LLF clusters, IBL, Skylighting | mirror + standardized b12 / snapshot | unchanged shaders |
| Shadow maps, precipitation occlusion, Skylighting height map, cubemap reflections | own unconverted targets, standard projection | unchanged (as Bottled) |
| ShadowCapture (sun cascades for ER fog) | shadow map + engine light data | unaffected |

## Default: OFF

Not fully provable offline, so opt-in (Settings.json `features.ReverseZ.enabled`, restart required):
- engine draws that bypass SetDirtyStates are not switched (they keep native reversed depth);
- vanilla ImageSpace constants the engine derives from the reversed ViewData (if any) are not un-reversed — Bottled's
  replicas show only depth samples needed flipping, but this was not verified on the vanilla bytecode;
- vanilla forward shaders still draw while their replica compiles: wrong fog / soft-particle depth for those frames
  (sky is skipped instead, as in Bottled);
- Grass Optimizations (parallel port): its Hi-Z / culling compute must read depth through `D3D::DepthSRV()` or
  `ReverseZ::ForwardDepth` (forward convention) — reading the engine SRV directly gets reversed depth.

## Log lines

- `[ReverseZ] latched on: depth targets convert when the renderer creates them` (or `inactive: <reason>`)
- `[ReverseZ] detour BSGraphics::State::BuildCameraStateData at base+0x101e4e0: ok` (and SetCameraData, Create)
- `[ReverseZ] 17 context hooks installed ...`
- `[ReverseZ] depth target 0 converted to D32_FLOAT_S8X24_UINT` (x up to 5), `[ReverseZ] active: ...`
- `[ReverseZ] world camera projection reversed (z axis ...)`, `[ReverseZ] forward mirror for depth target N: WxH`
- bad: `[ReverseZ] inactive: ...`, `context hook ... FAILED`, `forward mirror ... could not be created`

## In-game test

1. Enable Reverse Z-Buffer in the menu, restart, delete ShaderCache\LiteShaders (new REVERSE_Z permutations).
2. Check the log lines above.
3. The 2026-12-01 lake view: the mid-distance mountain must stop flipping light/dark.
4. Regressions to look for, A/B against off: sky / sun / moon, water edges and refraction, fog distance (vanilla and
   ER Atmosphere), DoF, TAA ghosting while turning, decals, first-person hands, inventory / map 3D, interiors,
   ER AO / contact shadows, particles' soft edges, world map.

## DECISIONS draft

41. **Reverse-Z ported from Bottled as a boot-latched, opt-in foundation.** Same conversion and hooks; near-plane
    override and viewport-bias setting dropped.
42. **Forward mirror instead of REVERSE_Z replicas for vanilla readers.** LiteShaders replaces one ImageSpace shader,
    so non-replica draws/dispatches get a `1 - depth` R32_FLOAT copy plus an un-reversed PerFrame, switched per draw
    from SetDirtyStates; LiteShaders' own passes request the same views. Cost: up to 5 x R32 full-res textures and one
    full-screen CS per target per write-then-read.
43. **Forward classes forced replaced while active** (as Bottled forces its shader cache): the class switches are
    ignored, the sky waits for its replica.
