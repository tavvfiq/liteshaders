# Light Limit Fix port (forward): notes for DECISIONS / CHANGELOG

Source: bottled-shaders `src/Features/LightLimitFix.{cpp,h}`, `LightLimitFix/Common.h`, `Hooks.cpp`
(GeometrySetupConstantPointLights). LiteShaders file: `src/Features/LightLimitFix.cpp` (one file, on by default).
The replica HLSL (`LightLimitFix/*.hlsl*`, LIGHT_LIMIT_FIX blocks in Lighting / RunGrass / Effect / Particle / Water)
was already synced; no shader patch.

## What runs

- **Prepass** (main world, first opaque batch):
  - Gathers every light of the main ShadowSceneNode into a structured buffer (max 1024).
    - Colour goes through `LinearLighting::LightColor`.
    - Position is relative to the PerFrame CameraPosAdjust snapshot.
    - Portal-strict lights get room bits.
    - Shadow lights get their mask channel; shadow lights without a channel are dropped, as in CS.
  - ClusterBuildingCS and ClusterCullingCS run on a (W/64) x (H/64) x 32 grid, 128 indices per cluster.
- **Per draw:** the Lighting / Effect / Water SetupGeometry hooks (vtable 6) fill PS b3 StrictLightData:
  - room index;
  - shadow bit mask;
  - outside the main world only, the pass's own point lights.
- **Replaced Lighting techniques:** the vanilla GeometrySetupConstantPointLights call is skipped.
  - Vanilla techniques keep it. These are the compile fallback, or any draw when Lighting replacement is off.
- **ValidLight (3 call sites):** while LLF is active, per-object light lists keep only portal-strict and shadow lights.
- **iMagicLightMaxCount:** set to INT_MAX while active, re-applied if a plugin resets it.
- **ISL** (part of LLF in the fork):
  - The CreatePointLight detour writes CS's extension data into the NiLight's unused ambient colour:
    - LIGH DATA flags 1<<14 → inverse square; 1<<15 → linear colour;
    - falloff exponent → cutoff override;
    - FOV → size.
  - ProcessLight applies the ISL radius / fade / fadeZone / sizeBias.
  - The BSLight::GetLuminance detour ranks ISL lights by their inverse-square luminance.

## Slots and offsets

| Item | Value |
|---|---|
| PS t35 / t36 / t37 | lights / lightList / lightGrid (`SharedData::SetLLFResources`, rebound by `SharedData::Bind`) |
| PS b3 | StrictLightData, 1232 B (fxc: 32 + 15 x 80) |
| b6 FeatureData.lightLimitFixSettings | offset 176, 80 B (compile_test FEATURE_OFFSETS) |
| Cluster compute | b0 cbuffer, t0-t1, u0-u2, engine PerFrame at b12 via `SharedData::BindForCompute` |

## Hooks

Call sites are E8-checked at runtime and verified on 1.7.104 with the address library.

| Hook | Site |
|---|---|
| GeometrySetupConstantPointLights | 100565/107300 + 0x523 / 0xB0E / 0xB30 → 107313 |
| ValidLight 1 | 100994/107781 + 0x92 → 105550 |
| ValidLight 2 | 100997/107784 + 0x139/0x12A → 105550 |
| ValidLight 3 | 101296/108283 + 0xB7/0x7E → 105550 |
| CreatePointLight | detour 17208/17610 |
| BSLight::GetLuminance | detour 101303/108292 |
| BSLightingShader / BSEffectShader / BSWaterShader SetupGeometry | vfunc 6 |

## Not ported

| Item | Why |
|---|---|
| Particle lights | 4 RenderPassImmediately hooks + BSGeometry destroy + config store |
| Light-attach gate | Optimisation only |
| Local shadow cache (EnableLocalShadows) | Ported (default off, experimental as Bottled): src/Features/LightLimitFixLocalShadows.cpp, docs/agent-notes/NOTES-dlight-shadows.md |
| LLF contact shadows | DEFERRED-only in CS |
| Light editor overrides | Not needed |
| Lightning lights | PhysicalSky not ported |
| Effects11 colour override | Not ported |

## DECISIONS-ready

**Light Limit Fix ported forward, ISL included (CS parity).** The vanilla point-light constant setup is skipped only
when the bound technique is a LiteShaders replica, but ValidLight already removed global lights from the per-object
lists, so vanilla fallback draws (permutations still compiling or failed) get no global point lights (CS behaves the
same). The lists persist: after turning LLF or Lighting replacement off, static meshes regain global lights only when
their cell reloads. The engine-behaviour hooks
(ValidLight, GetLuminance, the skipped setup) act only while LLF is enabled, not failed, and Lighting is replaced. The ISL
extension data is always written at light creation, as CS does: it lives in an unused field.

## CHANGELOG-ready

- Light Limit Fix (new, on): CS port, forward.
  - Point lights are culled into screen clusters, so every replaced Lighting / Effect / Water / Grass / Particle shader
    sees all lights in range, not the vanilla 4 to 8 per object.
  - Includes Inverse Square Lighting (LIGH flags 1<<14 / 1<<15).
  - Debug lights visualisation (LLFDEBUG).
  - Unlocks iMagicLightMaxCount.
  - Not ported: particle lights, light editor (LLF contact shadows ported 0.22.0, deferred light pass included) (the local shadow cache was ported later: NOTES-dlight-shadows.md).

## Review fixes (main thread, after hostile review)
- ClusterSize written to b6 in Prepass right after EnsureResources (was FrameBoundary only: stale dims for one frame).
- b3 strict-light CB created in SetupResources and kept bound (UI 3D scenes before the first main-world Prepass and
  after a resize had a null b3: no strict point lights in inventory/main menu).
- ISL "linear" lights skip sRGB->linear in LinearLighting::LightColor itself (vanilla constant paths converted them
  twice when LLF was off/failed); gated on the LLF hooks being installed.
- Open (minor): compile_test checks only the b6 offset; b3 StrictLightData and the Light stride are checked by C++
  static_asserts only.
