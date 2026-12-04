# ER local fog volumes (0.10.1) - design

Clean-room. Elden Ring places fog shapes in its maps (`GXFogVolume_*` shaders in `gxrenderershader.shaderbnd.dcx`:
shadowed and unshadowed variants, rendered at low resolution and upscaled bilaterally). Only that concept is used;
no ER code. LiteShaders already has a froxel fog (ER Volumetric Fog, `src/Features/ERVolumetricFog.cpp`), so volumes
are not a second renderer: each one adds density (and an albedo tint) inside its shape in the inject pass. Volumes
then get the fog's sun cascade shadows, temporal smoothing, composite, analytic tail and blended-geometry fogging for
free, and cost one loop over at most 32 shapes per froxel.

## Skyrim data

Skyrim has no authored fog volumes. Two sources:

1. **Auto** - placed mist / fog effect references in the loaded cells. Vanilla and most mods place billboard mist as
   statics / movable statics / activators whose model lives under `meshes\effects\` with `mist` or `fog` in the file
   name (e.g. `effects\fxmistlow01.nif`, `effects\fxfogsmall01.nif`). Base-object EditorIDs are not kept at runtime
   (no po3 Tweaks dependency), so matching is by **model path**: `effects\` + `mist` (density 1.0, height 0.35 x
   radius) or `effects\` + `fog` (density 1.0, height 0.5 x radius). No FormIDs are listed anywhere. Every matched
   model path is logged once with its count. Shape: ellipsoid from the 3D's world bound (centre, radius; z radius from
   the pattern). Rescanned every 60 frames and on cell change, within the fog's far distance.
   Hiding the original billboard (AppCulled on its 3D) is a setting, **off by default**: the billboards carry the
   authored look and wind animation; the volume adds depth and sun shafts around them. Turning it on is a user choice.
2. **JSON** - `Data\SKSE\Plugins\LiteShaders\FogVolumes\*.json`:
   `{ "volumes": [ { "worldspace": "Tamriel" | "cell": "<EditorID>" | "cellFormID": "0x...", "plugin": "X.esp",
   "shape": "box" | "sphere", "center": [x,y,z], "extents": [x,y,z] | "radius": r, "rotationZ": deg, "density": d,
   "color": [r,g,b], "edgeFalloff": 0..1, "heightFalloff": 1/units } ] }`. Worldspace / cell EditorIDs are kept by
   the game at runtime. The shipped `Example.json` has an empty `volumes` array (its sample sits under
   `_examples`, which is ignored). Files are re-read once a second while the menu is open.

## Passes / bindings

- CPU (`src/Features/ERFogVolumes.cpp`, render thread, from the fog's `Run`): gather (auto list + JSON for the
  current worldspace / cell), cull by distance (fog far distance + radius) and behind-camera plane, sort nearest
  first, keep 32, upload a dynamic structured buffer (64 B per volume).
- GPU: `ERFogInjectCS` CS t3 `StructuredBuffer<FogVolume>`, count in `ERFogCB.Volumes.x` (new 10th float4; the
  composite shares the cbuffer and ignores it). Per froxel: `density += sum(volume density x edge x height)`,
  albedo blended by density share. Slot t3 is free in the inject pass (t0 none, t1 shadow map, t2 history, t98 data).
- Shape: rotate into the volume frame (z rotation only), box = max of |local| / extents, ellipsoid = length(local /
  radii); weight = saturate((1 - d) / edgeFalloff); height = exp(-heightFalloff x height above the shape bottom).

## Reverse-Z / Linear Lighting / TAA off

No depth reads, nothing new for Reverse-Z. Colours are sRGB in JSON and converted with `LinearLighting::ToWorking`.
No new per-frame jitter: volumes ride the fog's existing slice jitter and its own temporal history (works without
game TAA).

## Defaults

Volumes on, auto on, density scale 1, hide billboards off, max 32. Works only while ER Volumetric Fog runs (it is off
by default); the menu says so.

## Risks

Auto shapes are a guess (bound sphere): a long mist strip becomes a round blob. Mods that name non-mist meshes
`*fog*` under `effects\` match too (the log lists every match). Large world coordinates in float: fine within a few
cells (camera-relative error < 1 unit at 100k).
