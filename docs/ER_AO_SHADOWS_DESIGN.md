# ER AO + screen-space shadows: design notes (roadmap step 3)

Status: implemented 2026-12-01: src/Features/ERAOShadows.cpp, LiteShaders/ERAO/*, tools/patches/61-er-ao-shadows.patch.
USER-CONFIRMED in game 2026-12-04. CS contact shadows removed in 0.27.7; CS SSGI kept (indirect light; DECISIONS 75).

These replace the Community Shaders ports SSGI+AO (`src/Features/ScreenSpaceGI.cpp`) and contact shadows
(`src/Features/ScreenSpaceShadows.cpp`), following the rule that visible features are ER-style and clean-room.

## ER AO, from the reference (concepts only)

Source: `D:\Modding\eldenring-shaders\gxposteffect.shaderbnd.dcx\ScreenSpaceAO2*.hlsl`.

- Depth-only, computed at reduced resolution, view-space positions taken from the inverse projection.
- 8 symmetric sample pairs on a disk:
  - The radius is `sampleRange / viewZ`, clamped to [min, max] in screen space.
  - The disk is rotated per pixel by a 4x4 random-rotation texture.
- Per pair: a horizon-style term from the two directions to the samples, with a range check
  `saturate(10/z * (0.9 z - sampleZ))` so distant occluders do not darken.
- A depth-based fade toward 1, then scale/offset.
- Beyond a distance, blends toward an "external" AO source. Skyrim has none; use Skylighting-free 1.0 or the vanilla
  SAO there.
- Passes: `_ReProj` (temporal reprojection with a strength factor) and `_BilateralUpScale` (depth-aware upsample).
- `ScreenSpaceDirectionalAO`: a directional variant, to inspect when implementing.

## How ER uses it

In the light-accumulation shaders, AO and shadow are applied **per light term** through `FC_SsaoWeight` (key diffuse,
back/opposite, fills, specular), not as one multiply on the final colour. The ER light rig (roadmap step 2) exposes
those weights.

## Plan

- **ER AO pass:**
  - Half resolution, 8 pairs, random rotation (generated in code), temporal reprojection, bilateral upsample.
  - Output at a PS slot read by the replaced Lighting / RunGrass shaders.
  - Applied through the light-rig weights: ambient and fills full, opposite partial, direct only a little, specular via
    a specular-occlusion term.
- **ER screen-space shadows:**
  - A short screen-space ray-march toward the sun from depth, in the style of ER's `GXScreenSpaceShadow`. The Bend
    sweep is an acceptable low-level technique.
  - Result multiplied into the key light's shadow term, via the rig weight, not the final colour.
- **Removal:** ScreenSpaceGI and ScreenSpaceShadows (CS ports), their patches (30-ssgi-forward, 40-sss-forward) and
  their compile_test sets go once the ER versions work in game.

## Validation

- compile_test for the new passes.
- In game:
  - AO view: debug output of the AO texture.
  - Contact shadows on characters and grass.
  - No halos at depth edges after the bilateral upsample.

## Implementation notes (2026-12-01)

- **Passes** (Feature::Prepass, z-prepass depth copy): ERAOCS half-res AO + temporal into a R16G16F ping-pong
  (AO, view depth); ERAOResolveCS full-res bilateral upsample + contact-shadow march into R8G8 (AO, shadow) at PS
  t44 (SharedData::SetERAOView, kERAOSlot).
- **AO:** 8 symmetric pairs, rotation = interleaved gradient noise per pixel and frame (generated, no texture),
  radius 40 units / view depth capped at 80 px, crease term `(1 + dot(v1, v2)/|v1||v2|) / 2` when the pair is
  concave toward the camera, range check fades samples beyond 2x the radius. Temporal 0.85 through
  CameraPreviousViewProjUnjittered with a 5 % view-depth match. Bilateral: 4 half-res taps, bilinear x exp depth.
- **Contact shadows:** own per-pixel march (16 steps over 40 units, IGN-jittered start, hit when the step is behind
  the depth buffer by < 20 units), not the Bend sweep. Exteriors with a full sky only; fades out by 3000 units.
- **Apply** (LS_ER_AO, ERAOApply.hlsli): z-prepass surface match (2 % depth) like the CS forward port; strengths
  in b13 ERAO are 0 unless the pass ran in the frame just finished. Lighting: key light shadow x contact shadow
  (RigKey.z), key diffuse/spec/transmission x AO (RigKey.y), rig lights x their AO weights, ambient x AO
  (RigMisc.x), indirect specular x AO (RigMisc.y). RunGrass: contact shadow on the sun + AO on the ambient.
- **Exclusion:** ERAOShadows::AOActive() / ShadowsActive(); ScreenSpaceGI and ScreenSpaceShadows drop their
  defines, skip their passes and unbind their views while the ER part runs. Vanilla SAO through VanillaSAO.h
  (one saved original for both owners).
- **Removal of the CS ports** (and patches 30/40) is still pending in-game confirmation.

