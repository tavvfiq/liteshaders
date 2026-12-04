# NOTES-dlight: fully deferred lighting, phases 1 (sun) and 2 (point / spot lights)

Worktree D:\Modding\LiteShaders-wt-dlight (from 0.16.0). No version bump, no CHANGELOG / STATE / PLAN / VALIDATION /
CURRENT / DECISIONS edits, no commits. Nothing was run in game. Design: docs/ER_DEFERRED_LIGHTING_RESEARCH.md.
Phase 3 (shadowed local lights) is not built.

**Defaults: both phases OFF** (feature "Deferred lights (sun, point lights)", Settings key `DeferredLights`, `sun` /
`points` false) until the user confirms them in game. Off = MASKS2 stays R16G16, the composite keeps its old variant,
no pass runs, b13 stays 0: the frame is the 0.16.0 frame (pixel-identical by construction; Lighting.hlsl itself changed,
so the shader cache recompiles once).

## What runs

| Step | Where | Reuses |
|---|---|---|
| Per-frame switches -> b13 LiteParams.DeferredLights (352..367) | DeferredLights::BeginFrame from Deferred::Start | SharedData::SetLiteParams |
| Per-pixel verdict, skip owned lights, write MASKS2.z / REFLECTANCE / NORMALROUGHNESS.z | Lighting.hlsl DEFERRED (patch 86) + LiteShaders/ERDeferredLights.hlsli | the replica's own sun block and LLF loop |
| Light pass: sun + owned clustered lights into kMAIN (diffuse x albedo) and a specular texture | LiteShaders/ERDeferredLightsCS.hlsl, dispatched in Deferred.cpp Composite right after the final depth copy, before SSGI / SSS / Dynamic Cubemaps / composite | Bottled G-buffer + Composite slotting; LLF t35-t37 + GetClusterIndex / GetAttenuation (unchanged); PS t45 contact shadows, t59 ER AO, engine kSHADOW_MASK |
| Composite adds the pass specular (t28), zeroes REFLECTANCE on deferred-lit pixels | DeferredCompositeCS.hlsl `LS_DEFERRED_LIGHTS` (patch 86) | Bottled composite |
| Debug views painted over the frame, stats to log / overlay | ERDeferredLightsCS.hlsl `LS_DL_DEBUG_OUT`, after the composite (Deferred.cpp Restore) | - |

Lighting math: eligible materials are vanilla (non True PBR) Lighting materials, whose forward direct light is Lambert x
BRDFScale + Blinn-Phong `exp2(shininess log2 H.N)` x SpecularColor x Glossiness (Common/LightingEval.hlsli). The pass
evaluates exactly that (ERDeferredLights.hlsli `Evaluate`), with the same Color::DirectionalLight / PointLight /
BRDFScale under the same ENABLE_LL, and the same ER pieces the forward sun gets: ER AO key weight (RigKey.y) and ER contact
shadow (RigKey.z) from t59. The ER light rig (opposite light, fills, character fill) is not a scene light and stays in the
PS (research section 5). ERBRDF's GGX lobe only enters vanilla materials through LS_ER_SPEC (default off): such pixels stay
forward (no channel for glossiness apart from the tint).

Sun shadow in the pass = engine mask .x x contact shadows (t45, DEFERRED branch: no surface test, lit side) x stored
self-shadow (parallax x NMS, MASKS2.z) x ER contact shadow. Mask UV: Bottled's screen transform (FootstepParticlePS.hlsl:
VPOS x DynamicResolutionParams2 x 1/buffer size -> GetDynamicResolutionAdjustedScreenPosition). The PS compares its own
PerTechnique VPOSOffset with (1/buffer size, 0) and keeps the pixel forward when they differ (eligibility reason 9), so
the forward transform is enforced, not assumed. Cloud / terrain shadows: LiteShaders defines neither CLOUD_SHADOWS nor
TERRAIN_SHADOWS, so GetWorldShadow is 1; if anything ever changes the sun colour after its base value (world shadow,
caustics) the pixel stays forward.

## Double counting: prevention and checks

- One verdict per pixel in the PS, one weight in MASKS2.z. The PS skips the sun / an owned light only when it also
  writes W > 0; the pass adds only where W > 0, scaled by W. Owned lights: clustered, not PortalStrict, not Shadow, not
  LocalShadow, not Lightning (`OwnsLight`, the same function in both shaders). Strict per-draw lights are never owned.
- Blending: MASKS2 blends with the draw's alpha like every G-buffer target, so a forward-lit decal over a deferred-lit
  wall leaves (1 - a) of the wall's deferred light (MASKS2.w is the blend alpha and cannot carry data).
- A pixel stays fully forward (all lights) when: permutation excluded (LS_DL_MATERIAL), not the main view (reflection,
  first person FrameParams.y 0), sun on and no DefShadow+ShadowDir or another mask transform, rim / soft / back lighting,
  additive layer, LS_ER_SPEC with specular, normal changed after the G-buffer normal (snow), sun colour changed (caustics),
  wet (waterRoughnessSpecular < 1), the draw's PerGeometry sun differs from the frame sun (b5), point lights on and the
  loop would ray-march per-light parallax / NMS, sun self-shadow 0.
- Checks (debug views, menu "Debug view"):
  - **Double-count probe**: both paths light owned lights; eligible pixels must exactly double, nothing else changes.
  - **Light-count check**: the PS writes how many owned lights (+ sun) it skipped into MASKS2.x, the pass compares with
    what it applied; red = applied twice, blue = missing; log / overlay: pixel counts and max mismatch.
  - **Difference view**: the PS evaluates the owned lights forward (not added) into kMAIN / SPECULAR, the pass compares
    in the stored encoding in ulps of R11G11B10 (6-bit mantissa); black 0, blue ~1 ulp, red >= 4 ulp; log: mean / max ulp.
  - **Eligibility**: colour per reason (green deferred-lit, pale partial weight, grey material, blue view, purple no
    sun shadow flags, pink mask transform, orange rim/soft/back/additive/ER spec, cyan wet/snow/caustics, red sun mismatch,
    yellow per-light self-shadow); log: % deferred-lit.
  - **Heat map**: owned point lights per pixel (0..32 Turbo), log: mean / max / pixels at the 256 cluster cap.
  - Stats: read back 2 frames late, overlay line + `[DeferredLights] <view>: ...` log every ~120 frames.
  - Debug views need a phase on. Views 1, 2 and 4 replace kMAIN / MASKS2 data on Lighting pixels, so the frame under
    them is not real (the backdrop is the dimmed G-buffer albedo).

## Material exclusions (stay forward for every light)

True PBR (all of it: F0 / metallic / coat / fuzz / glint have no channel), SKINNED, SKIN / FACEGEN / FACEGEN_RGB_TINT,
HAIR, EYE, ENVMAP, MULTI_LAYER_PARALLAX, complex material (EMAT_ENVMAP), SNOW, SPARKLE, ANISO_LIGHTING, LOD / LODLANDSCAPE /
LODOBJECTS(HD), WORLD_MAP, fur shells, CS hair / skin shading, VANILLA_FRESNEL, NIGHT_EYE, PHYSICAL_SKY, EXP_HEIGHT_FOG,
VOLUMETRIC_SHADOWS, TREE_ANIM with LS_ER_FOLIAGE, CUBEMAP_REFLECTIONS; per pixel the list above. Not touched at all:
RunGrass (grass keeps its own ER grass lighting; it is outside both phases), DistantTree, Effect, everything after the
decals (water, alpha, particles).

## Hooks

None new. Reused: the Bottled RenderWorld -> BlendedDecals End call site (ScreenSpaceGI.cpp) and the first-opaque-batch
Start site, already verified (hook::CallSite / IsCall). No engine data patched; the engine's per-object light lists are
untouched (research 3.4: skipping in the PS is enough).

## Resources

| Resource | Owner / use |
|---|---|
| b13 LiteParams bytes 352..367 `DeferredLights` (x sun, y points, z debug view, w input bits) | DeferredLights.cpp; LiteParams.hlsli layout comment updated |
| MASKS2 R16G16_UNORM -> R16G16B16A16_UNORM while a phase is on (+4 B/px, +14 MB at 1440p); .z = W x sun self-shadow, .x / .y debug payloads | Deferred.cpp EnsureTargets (re-made when the switch flips) |
| REFLECTANCE.rgb = specular tint, NORMALROUGHNESS.z = encoded shininess on deferred-lit pixels (both 0 there in forward; the composite zeroes REFLECTANCE again) | Lighting.hlsl |
| Pass specular R11G11B10_FLOAT (14.7 MB at 1440p); debug payload R16G16B16A16_FLOAT (29.5 MB, debug views only); 16 B stats buffer + 3 staging | DeferredLights.cpp |
| Light pass CS: t0 albedo, t1 normal-roughness, t2 reflectance, t3 masks2, t4 depth, t8 specular, t14 shadow mask, t35-t37 LLF, t45 contact, t59 ER AO, s0 linear clamp, u0 kMAIN, u1 specular, u2 debug, b4-b6 + b12 (BindForCompute), b13 | inside its own StateBackup; t35+ unbound by hand |
| Debug-out CS: t0 debug, t1 albedo, u0 kMAIN, u1 stats, b4-b6 + b12, b13 | same |
| Composite CS t28 = pass specular (`kDeferredLightsSlot`) | Deferred.cpp |
| PS slots, cbuffers, b6 offsets, descriptor bits, permutation bits | none new (runtime flag in b13, as the research recommends; Lighting pixel bits 3-8 / 24-31 are taken, verified in research 3.4 and Deferred.h / ShaderDefines.h) |

## Deviations from the research

- MASKS2 -> RGBA16_UNORM, not RGBA8: vertex AO keeps 16 bits (the research flagged 8-bit banding); +4 B/px instead of +2.
- Spec intensity: REFLECTANCE (free on eligible vanilla pixels, F0 = 0) instead of stealing MASKS.xy; tint = full RGB.
- Wrap / Skinned / Foliage flags not stored: their materials stay forward, so no channel needed.
- Pixels without DefShadow + ShadowDir stay forward instead of sampling cascades in the pass.
- The difference view compares within one frame (the PS evaluates the owned lights forward into a payload) instead of
  toggle -> capture -> diff over two frames, so camera motion does not pollute it.
- True PBR stays forward in both phases (research allowed "basic True PBR"; there is no F0 / metallic channel without
  changing what SSGI / Dynamic Cubemaps read). This is the biggest coverage gap for a PBR-heavy load order.

## Files

- New: src/Features/DeferredLights.cpp/.h, package/Shaders/LiteShaders/ERDeferredLights.hlsli,
  package/Shaders/LiteShaders/ERDeferredLightsCS.hlsl, tools/patches/86-deferred-lights.patch, NOTES-dlight.md.
- Changed: src/Deferred.cpp, package/Shaders/Lighting.hlsl and DeferredCompositeCS.hlsl (patch 86),
  package/Shaders/LiteShaders/LiteParams.hlsli, tools/compile_test.py (composite LS_DEFERRED_LIGHTS x existing sets, the new
  CS, 4 Lighting DEFERRED + LLF sets for the self-shadow tests).

## Tests

- Build `xmake f -p windows -a x64 -m releasedbg -y`, `xmake -y -j 4`: build ok (only the third-party minhook C4701).
- compile_test `--only DeferredCompositeCS` 32/32, `--only ERDeferredLightsCS` 8/8, `--only Lighting.hlsl` once at the end
  2772/2772 (scratch subset 74/74 while iterating), LiteParams includers scratch subset (RunGrass / Effect / Particle / ISSAOComposite) 26/26,
  offset guard [].
- Round-trip pristine Bottled + tools/patches/* (base_copy '99-zz'): Lighting.hlsl, DeferredCompositeCS.hlsl IDENTICAL.

## In game (user)

1. Deferred rendering on, Light Limit Fix on. Menu "Deferred lights": tick Phase 1. Log: `[DeferredLights] sun on, ...`,
   `[DeferredLights] light pass ready (...)`, `[Deferred] composite ready (..., deferred lights true)`,
   `[Deferred] G-buffer made: ..., masks2 R16G16B16A16_UNORM`, `[DeferredLights] active`.
2. Debug view Eligibility in exterior daylight: most architecture / landscape green; note what is red (sun mismatch) or
   pink (mask transform): either means the assumption failed and those pixels are safely forward.
3. Difference view, standing still and moving: expect black / blue; red patches = a real mismatch (send the log line).
4. Light-count check: no red / blue. Double-count probe: lit areas exactly brighter, shadows unchanged.
5. Phase 2 at night in a town and in an interior: heat map, light-count check; interiors with portal-strict lights keep
   those forward (rooms must not leak).
6. Perf overlay: "Deferred lights" line under World, before / after.
Any problem: untick both phases (no restart).

## Risks (ranked)

1. Untested in game; the shadow-mask sampler is LinearClamp (Bottled FootstepParticles) while the PS uses the engine's s14
   state: identical at full-resolution texel centres, not if the mask is lower resolution (iShadowMaskQuarter). The
   difference view shows it as edges along shadow borders.
2. Inputs taken from the PS bindings at pass time (t35-t37, t45, t59): if something unbinds them between the opaque pass
   and the composite, that term is skipped (logged once).
3. Coverage: True PBR, grass, skinned meshes stay forward; on a PBR-heavy list the visible gain is limited to vanilla
   architecture and terrain.
4. Blended draws in the window: deferred-lit blended draws are lit at the depth-buffer surface with blended albedo /
   normal (ER's behaviour); a forward decal over a deferred wall lights the wall share with the blended albedo.
5. Cost: one more full-screen CS (~52 B/px read-modify-write, research 6 C) and +4 B/px MASKS2; frame rate not measured.
