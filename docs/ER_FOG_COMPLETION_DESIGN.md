# ER volumetric fog completion: design notes (roadmap step 4, release 0.9.0)

Status: implemented 2026-12-02 (untested in game). Files: src/Features/ERVolumetricFog.{h,cpp},
src/Features/ERAtmosphere.cpp, package/Shaders/Water.hlsl, tools/patches/71-er-fog-water.patch.

Step 4 (0.6.0) left two gaps: the water surface kept the vanilla distance fog, and ER Atmosphere had to be turned off
by hand while the volumetric fog ran (both haze the scene).

## ER concept

ER fogs every surface, water included, from one participating medium: the froxel volume is the single source of
distance haze. There is no second screen-space haze on top of it.

## Skyrim data it maps to

- The water surface is drawn after the fog composite (RenderWorld -> BlendedDecals runs before water / alpha /
  effects), so it can read this frame's integrated volume, the same way Effect / Particle / alpha Lighting already do
  (PS t42, `LsERFog::VanillaEquivalent`, b13 `ERFogVanilla.x`).
- Water's surface fog is the vanilla `FogParam` factor / near-far colour (VS for the refraction path, PS for the
  vertex-colour path). Both are swapped for the volume's equivalent (`lerp(c, colour, factor) = c * T + S`).
- The underwater murk (refraction depth fog) is water, not air: unchanged.

## Passes, bindings, hooks

- No new pass, binding or hook. Water.hlsl includes `LiteShaders/ERFog/ERFogParticle.hlsli` under `LS_ER_FOG`
  (already a define on every replaced class while the fog is enabled); t42 / t43 are bound globally by
  SharedData::Bind and no Water register uses them (Water declares t0-t11 plus feature slots t17+ that LiteShaders
  does not bind at t42/t43).
- Hand-off: `ERVolumetricFog_Running()` = the fog composited this frame or the previous one. ERAtmosphere's post
  pass returns false (the chain keeps its input) while it is true, logs each change, and shows it in the menu and
  the performance overlay. One frame of slack avoids haze popping on a single skipped fog frame.

## Defaults

- Unchanged: ER Volumetric Fog off, ER Atmosphere on. With the fog off, nothing changes (no define, no hand-off).

## Risks

- Water fog applies only in the main view (InWorld && !InReflection); cubemap / reflection water keeps vanilla fog.
- In the first frame the fog runs, ERFogVanilla is still 0 (pushed at the frame boundary), so water shows vanilla
  fog for that one frame while ER Atmosphere already stands down.
- IBL fog tint is applied before the swap, so with ER fog the water fog colour is the volume's, not the sky IBL's
  (matches Lighting / Effect).
