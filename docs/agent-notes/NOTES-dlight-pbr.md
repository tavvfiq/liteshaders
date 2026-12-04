# NOTES-dlight-pbr: deferred lights (phases 1 sun + 2 point / spot) on True PBR pixels

Worktree D:\Modding\LiteShaders-wt-dlpbr. Builds on NOTES-dlight.md (phases 1-2, vanilla materials). No version bump, no
CHANGELOG / STATE / PLAN / VALIDATION / CURRENT / DECISIONS edits, no commits. Nothing was run in game.

**Default: OFF.** New checkbox "Include True PBR" under the "Deferred lights (sun, point lights)" feature (Settings key
`DeferredLights.truePBR`, default false). Off = b13 bit clear, no G-buffer UAVs, the light pass keeps its old variant, the
Lighting PS keeps True PBR forward (verdict ReasonMaterial, grey): today's frame. The Lighting shader text changed, so the
shader cache recompiles once.

## The data problem, and the answer

The forward True PBR direct light (Common/PBR.hlsli `GetDirectLightInput`, standard lobe) needs per pixel: base colour,
F0 (rgb), roughness, material AO (micro shadows, on by default), N, V, and the multiscatter factor (from F0 / roughness /
N.V). Bottled's G-buffer does **not** carry base colour or F0 for True PBR:

- ALBEDO = `indirectLobeWeights.diffuse * vertexColor` = base colour x (1 - specular directional albedo) x MultiBounceAO x
  PBRLightingScale (bottled-shaders package/Shaders/Lighting.hlsl:3588, :3850; Common/PBR.hlsli:405 GetIndirectLobeWeights)
- REFLECTANCE = `indirectLobeWeights.specular` = directional albedo x multiscatter x specular occlusion x horizon occlusion
  (Lighting.hlsl:3861) - read by Dynamic Cubemaps (composite t5) and ER Reflections
- NORMALROUGHNESS = view normal + `1 - roughness` (Lighting.hlsl:3862) - roughness is there
- MASKS = (SSS mask, SSS profile, ambient luma) (Lighting.hlsl:3881-3894), MASKS2 = vertex AO (+ LiteShaders SSR mask,
  deferred-lit weight)

Inverting ALBEDO / REFLECTANCE back to base colour / F0 is not possible (AO and horizon occlusion unknown, 6-bit mantissa).
All 8 render targets are in use and every target's alpha is the blend factor, so there is no free channel either.

**Answer (gated repack, Include True PBR only):** an owned True PBR pixel writes its *raw material* into ALBEDO /
REFLECTANCE; the light pass, which runs before SSGI / SSS / Dynamic Cubemaps / ER Reflections / the composite (Deferred.cpp
Composite order, unchanged), lights the pixel and then writes the real lobe weights back through UAVs. Every later reader
sees exactly what forward wrote. Contract (LiteShaders/ERDeferredLights.hlsli header):

| Channel | Owned True PBR pixel (PS) | After the light pass |
|---|---|---|
| ALBEDO.rgb (10-bit unorm) | C = linear base colour x PBR vertex colour | indirect diffuse weight x PBRLightingScale (forward value) |
| REFLECTANCE.rgb (R11G11B10) | material AO, metallic, specular level | indirect specular weight x ER AO spec weight (forward value) |
| NORMALROUGHNESS.xyz | normal + 1 - roughness, written as exact unorm values | unchanged |
| MASKS2.z | W x sun self-shadow (the one owned weight, as vanilla) | 0 (so the composite's vanilla REFLECTANCE zeroing and ER Reflections' `Masks2.z <= 0` test leave it alone) |
| MASKS.y | `PbrMarker` = 64 (MASKS.x stays 0) | unchanged |

Base colour / F0 come back by the material setup's own expressions: F0 = lerp(specular level, C, metallic), base colour =
LinearToPBRMaterial(C) x (1 - metallic) (Lighting.hlsl material setup; PBRColorPow / UndoEnbColorPow are identity outside
EFFECTS11). The PS checks this per pixel: if base colour or F0 no longer equal that (anything changed the material after
setup: snow cover, packed snow ...) the pixel stays forward.

**Exact inputs:** on an owned PBR pixel the PS snaps C (10-bit unorm), AO / metallic (11-bit float), specular level (10-bit
float), roughness and the normal (10-bit unorm) to the stored values *before* any light is evaluated, and lights every
forward light (and the indirect weights) with them. So forward and pass evaluate identical inputs; what remains is V /
light vectors from the interpolated position vs depth reconstruction (sub-ulp, `shortcut:` comment) and the stored sun
self-shadow (W x self-shadow in 16-bit unorm, as vanilla). SnapSmallFloat was self-checked against an exhaustive table of
R11G11B10 values (random + edge inputs: exactly representable and nearest).

**Why MASKS.y = 64, binary:** MASKS.y is the SSS profile id (0..3) and is only read by SSS where MASKS.x > 0
(features/Subsurface Scattering/Shaders/SubsurfaceScattering/SSSCommon.hlsli:30-38; Effects11 PrepassGBufferPS reads it only
with x > 0 as well). SSS skin (y = 1) and PBR subsurface (y = 2 / 3, x may be 0) are never owned. The pass reads "raw PBR
material present" as `MASKS.x <= 0 && MASKS.y > 3.5`. 64 stays above 3.5 under alpha decals (64 (1 - a) for a < 0.945)
and under multiplicative effect decals (Bottled Effect.hlsl:1189-1190 writes MASKS = luma, MASKS2 = 0; the exact engine
blend for MULTBLEND could not be confirmed offline, so Effect.hlsl is **not** changed). Where such a decal zeroed MASKS2.z,
the pass still rewrites ALBEDO / REFLECTANCE (no raw material reaches the composite), it just lights nothing there.

## What runs

| Step | Where |
|---|---|
| b13 `DeferredLights.w` bit 4 = True PBR on (pass variant ready + G-buffer UAVs), bit 8 = LS_ER_RIG active (no new bytes; LiteParams.hlsli table updated, 368..511 still free) | DeferredLights.cpp BeginFrame |
| ALBEDO / REFLECTANCE / MASKS2 made with `D3D11_BIND_UNORDERED_ACCESS` + a UAV in the engine slot while Include True PBR is usable (re-made when it flips, as MASKS2's width) | Deferred.cpp EnsureTargets (not Composite) |
| GPU check once: typed UAV load + store for R10G10B10A2_UNORM, R11G11B10_FLOAT, R16G16B16A16_UNORM; missing = True PBR stays forward, warning in the log, note in the menu | DeferredLights.cpp GBufferUAVFormatsSupported |
| Verdict + snapping + raw write | Lighting.hlsl (patch 89), ERDeferredLights.hlsli `LS_DL_PBR_MATERIAL`, `PbrMaterial`, `Snap*` |
| Light pass variant `LS_DL_PBR`: ALBEDO u3, REFLECTANCE u4, MASKS2 u5 (read + write, never also as SRVs), MASKS t5; lights the PBR model (`EvaluatePbr`) and/or the vanilla one, then rewrites the three targets | ERDeferredLightsCS.hlsl, ERDeferredLights.hlsli `EvaluatePbr`, `PbrLobeWeights` |

PBR lighting in the pass mirrors, in the same order: PBR::GetDirectLightInput (standard lobe), PBR::SpecularMicrofacet
(LS_ER_RIG: ERBRDF::WidenRoughness with LightWiden = RigKey.x for the sun, 0 for point lights, + Vis_Hammon; else
Vis_SmithJoint), `x material.SpecularMultiScatter` (from the sun context's N.V), kD = 1 - F, micro shadows, the forward
loop's sphere-light roughness, ER key AO / contact shadow on the sun, then x base colour x PBRLightingScale (diffuse) and x
PBRLightingScale (specular). Lobe weights mirror PBR::GetIndirectLobeWeights (+ LS_ER_AO specular weight).

## Double counting

Unchanged mechanism: one verdict per pixel, one owned weight (MASKS2.z), the same `OwnsLight` on both sides. A True PBR
pixel is lit by the pass only where it carries the marker *and* MASKS2.z > 0, with that weight; the PS skipped exactly
those lights there. The vanilla model gets the weight only where the marker is absent. A pixel is never lit by both models
(the earlier fractional split was dropped, see risks). The light-count / double-count / difference / heat-map views work on
PBR pixels; the difference view's forward reference for PBR is `owned diffuse x base colour x PBRLightingScale` and
`owned specular x PBRLightingScale`.

## Exclusions (True PBR stays forward), all with an eligibility colour

- Compile time (`LS_DL_PBR_MATERIAL` 0, grey): SKINNED, TREE_ANIM (foliage BRDF: other kD / N.L), GLINT (glint NDF; also
  landscape glint), LOD_LAND_BLEND (LOD colour lerp), and everything excluded for vanilla (SKIN, FACEGEN*, HAIR, EYE, ENVMAP,
  MULTI_LAYER_PARALLAX, SNOW, SPARKLE, ANISO_LIGHTING, LOD*, WORLD_MAP, FUR_SHELLS, CS hair / skin, VANILLA_FRESNEL, EMAT_ENVMAP,
  NIGHT_EYE, PHYSICAL_SKY, EXP_HEIGHT_FOG, VOLUMETRIC_SHADOWS, SKYLIGHTING_SHADOW_VIS, CUBEMAP_REFLECTIONS without LANDSCAPE).
- "Include True PBR" off: grey (ReasonMaterial), as before.
- New reason 10 **brown** `ReasonPbrLobe`: PBRFlags Subsurface, TwoLayer (coat), ColoredCoat, InterlayerParallax (refracted
  view / light), CoatNormal, Fuzz, HairMarschner, Glint, ProjectedGlint, Foliage, ThinSurface. Not tested on LANDSCAPE, where
  PBRFlags holds the terrain tile bits (TruePBR.cpp: LandTile*), and landscape has none of these lobes.
- New reason 11 **teal** `ReasonPbrHorizon`: horizon occlusion on (default) and < 1 for this pixel (needs the vertex normal;
  happens at grazing views on strong normal maps). Per pixel, both paths give the same result next to each other.
- New reason 12 **white** `ReasonPbrRange`: C outside 0..1, AO or specular level < 0 (cannot be stored).
- Cyan `ReasonSurface` also for True PBR: material changed after setup (base colour / F0 mismatch), wetness albedo darkening
  (`glossinessAlbedo > 0` or ripple shade != 1), besides the vanilla wet / snow-normal / caustics tests.
- Per-light parallax: the True PBR branch of the loop's test (`parallaxShadowsEnabled && PBRParallax`) added to
  `lsPerLightSelfShadow` (yellow), as for vanilla parallax / terrain.
- Not excluded for True PBR (the PBR lobe ignores them, Common/PBR.hlsli): rim / soft / back lighting flags, LS_ER_SPEC.
  Additive layers stay forward (orange).

## Files

- New: tools/patches/89-deferred-lights-pbr.patch (Lighting.hlsl only), this file.
- Changed: package/Shaders/Lighting.hlsl (patch 89), package/Shaders/LiteShaders/ERDeferredLights.hlsli,
  package/Shaders/LiteShaders/ERDeferredLightsCS.hlsl, package/Shaders/LiteShaders/LiteParams.hlsli (comment table only),
  src/Features/DeferredLights.cpp/.h, src/Deferred.cpp (EnsureTargets + one member; **Composite() untouched**),
  tools/compile_test.py (light pass `LS_DL_PBR` x existing variants; 4 Lighting DEFERRED + LLF True PBR sets).
- Not touched: DeferredCompositeCS.hlsl, Effect.hlsl, Common/*.hlsli.

## Tests (all run here)

- Build: `xmake f -p windows -a x64 -m releasedbg -y`, `xmake -y`: build ok (no new warnings).
- `python -I tools/compile_test.py --only ERDeferredLightsCS`: 12/12.
- Lighting.hlsl scoped subset (scratch script over compile_test.CASES: every TRUE_PBR + DEFERRED set = 14, 6 forward
  TRUE_PBR + LLF sets, 12 non-PBR DEFERRED sets; ps_5_0 + PSHADER via compile_one): 32/32. The full 2772 set was not run.
- Round trip (from tools\, base_copy '99-zz'): Lighting.hlsl True, DeferredCompositeCS.hlsl True, Effect.hlsl True.
- Offset guard `python -c "import compile_test as c; print(c.check_feature_offsets(c.fxc_path(None)))"`: [].
- SnapSmallFloat self-check (numpy mirror of the bit ops vs a full R11G11B10 value table): ok.

## Risks (ranked)

1. Untested in game. The rewrite design means a frame where the PS wrote raw material but the pass did not run (pass
   creation failed mid-frame) shows raw values in ALBEDO / REFLECTANCE for that frame (the feature then fails and goes
   forward). The pass is gated on the same b13 bit, so normally both or neither run.
2. Blended pixels are lit by one model with the blended material: a decal over a deferred-lit True PBR wall uses the PBR
   model with decal-mixed C / AO / metallic and gets PBR lobe weights from them (vanilla has the analogous tint mix). Under a
   multiplicative effect decal (blood) the weight drops with Bottled's MASKS2 = 0 output, so the wall's deferred light dims
   or vanishes under the decal - **pre-existing for vanilla phases 1-2 as well** (worth a separate fix in Effect.hlsl once the
   MULTBLEND engine blend state is confirmed: writing MASKS2.z as the blend's identity would keep the weight).
3. A blended deferred-lit True PBR draw over an SSS surface (MASKS.x > 0) is lit with the vanilla model and not rewritten
   (rare: owned PBR draws are non-skinned).
4. Precision: the sun self-shadow weight (16-bit unorm), V / light vectors from depth, and fxc's per-shader instruction
   choice (mad vs mul+add) differ at float-ulp level; expected black / blue in the difference view. Normal / roughness /
   material inputs are the same stored values on both sides (up to one float32 ulp from unorm decode).
5. GPU support: typed UAV loads of R10G10B10A2_UNORM / R11G11B10_FLOAT / R16G16B16A16_UNORM are optional in D3D11 (widely
   present on D3D12-class GPUs); without them the box does nothing (logged).
6. Cost: +3 UAV read-modify-writes per owned PBR pixel in the pass; G-buffer memory unchanged (UAV flag only).

## In game (user)

1. Deferred rendering + Light Limit Fix on; Deferred lights: Phase 1 (and 2). Tick **Include True PBR**. Log:
   `[DeferredLights] sun on, point lights ..., True PBR on`, `[Deferred] G-buffer made: ..., albedo / reflectance / masks2 UAVs true`,
   `[DeferredLights] light pass ready (..., True PBR true)`, `[DeferredLights] active (True PBR included)`.
   If instead `True PBR stays forward: the GPU cannot rewrite the G-buffer`, the GPU lacks the typed UAV formats.
2. Debug view Eligibility, exterior daylight, a True PBR town: PBR architecture should turn green; brown = lobes kept
   forward (cloth / coat / foliage), teal = grazing horizon pixels, white = out-of-range material, cyan = wet / snow.
3. Difference view, standing and moving: black / blue on PBR too; red = send the log line and a screenshot.
4. Light-count check: no red / blue. Double-count probe: lit PBR exactly brighter, nothing else.
5. Toggle Include True PBR on / off: reflections (Dynamic Cubemaps / ER Reflections) and SSGI on PBR surfaces must look the
   same both ways (they read the rewritten ALBEDO / REFLECTANCE). Watch blood decals on PBR walls in daylight (risk 2).
6. Perf overlay "Deferred lights" before / after. Any problem: untick Include True PBR (no restart).
