# ER GI Volume: design (roadmap: ER-style GI, replaces CS SSGI's indirect light)

Status: design APPROVED by the user 2026-12-04, not built. Author: Claude Code for tavvfiq, 2026-12-04. Feature id `ERGIVolume`, define `LS_ER_GI`.

## Intent

Skyrim has no bounce light beyond the flat DALC ambient. CS SSGI (the only bounce source in LiteShaders) stands down
while ER AO runs, so in practice there is none. Elden Ring lights every surface from a world-space **irradiance
volume** (`GXGiVolume_*`, read by flver models, speedtree, particles and the deferred `GXGiVolume_Lighting_Iv` pass).
This feature builds the same structure on Skyrim data, clean-room (DECISIONS 8 / 10: concepts, no ER code):

- **Outdoors:** sunlit ground bounces light back up: shaded undersides, eaves, the shadow side of rocks and buildings
  get a soft lift from the lit ground around them.
- **Interiors and dungeons:** torches, fireplaces, candles add a soft bounce glow around themselves.

User scope (2026-12-04): exteriors, interiors, dungeons included.

## What ER does (reference, concepts only)

Source `D:\Modding\eldenring-shaders\gxrenderershader.shaderbnd.dcx`.

- Storage: 4 RGBA 3D textures per volume = L1 spherical harmonics per colour, shared exponent in `.w`
  (`exp2((w - 0.5) * 20) * 2 * (rgb - 0.5)`).
- Read: world position -> volume space through an inverse box matrix, offset one texel along the normal
  (`SafeVoxelJacobian`, against wall leaks), `max(dot(float4(N, 1), SH), 0)` per colour = diffuse irradiance.
- Fill: `IVInjPointLight` adds each point light per voxel with a soft falloff `1.4 / (d + 1.4)`, SH direction toward
  the light, and **marches a voxelized geometry volume** (`g_GeometryVolumeSh0`) to block light at walls.
  `Vct_Bounce` cone-traces a bounce through that geometry volume; `LPV_*` injects the sun via a reflective shadow map.
  `g_giSliceIndex` suggests the volume is updated a slice at a time.
- Skyrim has no geometry volume. That is the main difference and the main limitation of this design.

## Goals

1. One camera-following irradiance volume, read by the replaced Lighting / RunGrass pixel shaders (every opaque and
   alpha pixel, deferred or forward), added to diffuse ambient: `IL(N, P) x albedo x AO`.
2. Point-light bounce from the LLF light list (every interior / dungeon / exterior local light).
3. Sun ground bounce outdoors from Skylighting's top-down height map and the captured sun shadow cascades.
4. Stable: no screen-edge or disocclusion artifacts (the reason to prefer a volume over SSGI).
5. Cheap: target <= 0.5 ms GPU per frame at 1440p, no extra mesh drawing (Skyrim is draw-call bound on the user's
   wilderness spots).

## Non-goals (v1)

- Real geometry voxelization or cone tracing (ER `Vct_Bounce`).
- Multi-bounce, specular GI, sky bounce (Skylighting already darkens sky ambient by visibility).
- Particles / Effect / DistantTree reading the volume (phase 2).
- Light blocking at walls for unshadowed lights (phase 3, bounding-box occluders).

## Anti-goals (fails even if it "works")

- Visible probe grid, blocky light, or popping when the camera moves or the volume scrolls.
- Brightening everything: interiors that already look right under vanilla DALC turning washed out.
- Bounce light reaching places the light itself does not (beyond its radius, or in another cell).
- A frame-time hit in the wilderness spots the user already fights for FPS.

## Constraints and existing pieces (verified in the code)

- **LLF light buffer:** `StructuredBuffer<Light> lights : register(t35)`, `LightLimitFix/Common.hlsli` (colour, fade,
  radius, invRadius, positionWS camera-relative = world - eye, roomFlags, lightFlags, shadowLightIndex,
  localShadowIndex). Count: `LightCullingCB::LightCount` (src/Features/LightLimitFix.cpp:98). Lights are built per
  frame; LLF must be on (it is in the user's TLP profile). Without LLF: no point-light bounce, logged.
- **LLF local shadow cache:** t102 / t103 (`LightLimitFix::GetLocalShadow`), shadowed point / spot lights.
- **Skylighting:** exterior only (`Exterior()`), 256x256x128 probes over 10000x10000x5000, zenith height map every 7th
  capture over `kZenithExtent = 4096` units (static occluders only), `SampleZenith` in Skylighting.hlsli, composite
  t19 / PS t52. Opt-in feature; on in the user's TLP and STD profiles.
- **Sun shadow cascades:** `ShadowCapture::ShadowMap()` / `LightData()` (t98, DirectionalShadowLightData), captured on
  the shadow-mask draw, valid up to 8 frames old, nullptr in interiors.
- **Deferred composite:** `DeferredCompositeCS.hlsl` builds `linDiffuseColor` in linear; the SSGI block is the model
  (`linDiffuseColor += ssgiIl * linAlbedo`). Composite slots in use: t0-t7, t9, t10, t13-t16, t25-t29 (+ t8, t18, t19
  for Skylighting).
- **b13 LiteParams:** 512 bytes, used up to `DeferredLights` at 352..367: 144 bytes free.
- **Linear Lighting** is on in the user's profile; all GI math is linear.
- Feature framework: `Feature::Prepass` (before the first opaque batch), `ShaderDefines`, `FrameBoundary`,
  `SharedData::BindForCompute`, PS binding via `SharedData::Bind`, patches under `tools/patches` behind `LS_ER_*`.

## Design

### Volume

- Camera-centred, 128 x 128 x 64 cells of 32 units (4096 x 4096 x 2048 units, matches the zenith extent).
- 3 x `Texture3D` RGBA16F, one per colour channel: (L0, L1x, L1y, L1z). 1M cells x 24 B = 24 MB.
  (ER packs 4 x RGBA8 with a shared exponent; RGBA16F is simpler and the memory is acceptable.)
- Toroidal addressing like Skylighting (`ArrayOrigin` wrap): when the camera crosses a cell, only the newly exposed
  slab is cleared and re-filled; nothing is copied.
- Time-sliced update: each frame recomputes 1/8 of the Z slices (ER `g_giSliceIndex` idea) plus every newly exposed
  slab, with temporal blend `lerp(old, new, 0.5)` so light changes settle in about 16 frames.
- Cleared on cell change, loading screen, and teleport (camera jump > half the volume).

### Point-light bounce (all cells)

Per cell, for every LLF light whose sphere touches the cell's slice band (CPU or a small CS pre-pass builds a
per-slice light list; max 256 lights per band, the rest dropped by brightness, logged when it happens):

- `d` = distance cell centre -> light, skip if `d >= radius` (bounce never travels beyond the light's own reach).
- Intensity = `colour x fade x BounceStrength x window(d / radius) x 1.4 / (d / 32 + 1.4)` (ER falloff in cells,
  windowed to 0 at the radius like the vanilla attenuation).
- Encoded as L1 SH with direction toward the light (ER `IVInj` basis 0.4886), plus a non-directional share
  (`BounceAmbientShare`, default 0.5) because bounced light arrives from all lit surfaces, not only from the light.
- Shadowed lights in the LLF local shadow cache: the cell tests `GetLocalShadow` and drops occluded cells (no leak
  through walls for those lights). The cache is on in the user's TLP profile with 8 slots (4 updates / frame), so
  only the 8 most important shadowed lights get this; the rest are unshadowed.
- Unshadowed, non-room lights leak within their radius, as their direct light already does in vanilla Skyrim.
- **Room-bound (portal-strict) lights** (LLF `PortalStrict`, `roomFlags` = rooms the light belongs to): their direct
  light is culled per room (`StrictLightData.RoomIndex`), so a summed volume would leak them into neighbouring rooms.
  Plan (Claude's call): a per-cell room mask. The engine's room bounds (BSMultiBoundRoom OBBs in the current cell) are
  rasterized on the GPU into an R32G32B32A32_UINT room-mask volume (same grid, rebuilt on cell change: a few dozen
  boxes, no mesh drawing). A portal-strict light injects only into cells whose mask overlaps its `roomFlags`.
  The room-bound reading is unverified engine data: verify against LLF's room list before relying on it.
  Fallback if room bounds cannot be read: **skip portal-strict lights** in the volume (user 2026-12-04): less bounce
  in those rooms, never a leak into the next one. Logged once with the reason.
- **Moving lights** (carried torches, magic light, spells; detected on the CPU as an LLF light whose world position
  changed since last frame, or that is attached to an actor): kept out of the time-sliced volume and injected every
  frame into a small separate additive pass (max 16, nearest first), so their bounce never trails behind them.
- Lights flagged `Disabled` or with zero fade are skipped. `Lightning` lights skipped (one-frame flashes).

### Sun ground bounce (exterior, Skylighting zenith valid, sun shadow captured)

Per cell, 8 ground samples on a disk (radius 3 cells) below the cell:

- Ground point = zenith height map at that XY (`SampleZenith` math), skipped if the sample is above the cell or
  outside the zenith extent.
- Ground normal from the height-map gradient (central differences).
- Sunlit = sun shadow cascades at the ground point (DirectionalShadowLightData), x `max(N_ground . L_sun, 0)`.
- Bounced radiance = `sunColour x sunlit x GroundAlbedo / pi`, arriving at the cell from the ground point's direction,
  weighted by cosine at the ground and `1 / (1 + d^2 / R^2)` with distance.
- `GroundAlbedo`: v1 is one setting (default 0.25 grey, colour picker). Real ground colour (green bounce near grass)
  is phase 2: accumulate the G-buffer ALBEDO of visible ground into a top-down colour map.
- Sun colour = `SharedData::DirLightColor` (already linear under Linear Lighting) so Sky Sync and weather follow.
- Night / no sun: the term goes to 0 with the sun colour.

### Applying it (Claude's call: forward pixel shader, not the composite)

- `GI(P, N) = max(0, dot(float4(N, 1), SH_rgb))`, sampled trilinearly at `P + N x 0.5 cell` (normal bias against
  self-light and leaks, ER SafeVoxelJacobian idea). Faded to 0 over the last 4 cells at the volume edge.
- **Lighting.hlsl / RunGrass.hlsl** (patch `93-er-gi.patch`, LS_ER_GI, PS slots picked from the audited free range as
  DECISIONS 52 did): GI is added to the diffuse ambient term, in both the DEFERRED and forward branches, through the ER
  rig's ambient AO weight (RigMisc.x x ER AO .x), the same weighting the vanilla ambient already gets. Only
  `inWorld && !inReflection`, not first person.
- Why not the composite: the forward PS already writes diffuse + ambient to kMAIN on the deferred path and already
  applies ER AO per term; the composite does not bind ER AO, and the PS also covers alpha-blended pixels and the
  Deferred-off fallback with one code path.
- GI is **not** written into MASKS.z (the ambient luminance the composite Skylighting / SSGI blocks strip and re-add),
  so the composite never scales or removes it a second time.
- **Ambient balance:** `AmbientReplace` setting (default 0): 0 = pure add on top of DALC; 1 = DALC ambient scaled down
  by the GI luminance where GI is present, for interiors that get too bright. Exposed so the user can tune in game.

### Settings (menu "Lighting > ER GI Volume", Settings.json)

`enabled` (default **off** until tested in game), `Strength` (1.0), `PointBounce` (0.35), `BounceAmbientShare` (0.5),
`SunBounce` (1.0), `GroundAlbedo` (0.25 grey), `AmbientReplace` (0.0), `UpdateSlices` (8), debug view
(Off / GI only / point only / sun only / volume slice).

### Interactions

- **CS SSGI:** keeps standing down while ER AO runs; ER GI Volume is the bounce source. Once ER GI is confirmed in game,
  SSGI can be removed (the BlendedDecals call site it hosts for Terrain Blending must move first; DECISIONS 52).
- **Skylighting:** required for sun bounce only; without it the sun term is off (menu status says so).
- **LLF:** required for point bounce only.
- **Deferred Lights / ER light rig:** unaffected (GI is ambient only).
- **Reverse-Z:** positions come from the composite's existing reconstruction; volume is world space.
- **First person:** forward patch skips first person (FrameParams.y == 0, as patch 92) to avoid world GI on the hands
  at the wrong depth; composite pixels are world pixels.

### Performance (Claude's call)

Budget 0.5 ms GPU at the user's resolution, measured with the perf overlay scope. If v1 misses it, give up in this
order: update rate (UpdateSlices 8 -> 16), then the per-band light cap (256 -> 128), then resolution (32 -> 48-unit
cells). The moving-light pass and the room mask are not cut.

### Observability

- Log at startup: feature version, resolved settings, volume size and memory, inputs available (LLF, Skylighting,
  shadow capture). Each failure with its cause (texture creation, shader compile, missing input), once.
- Menu status: active / point only / sun only / inactive (reason), lights injected last frame, lights dropped, GPU ms.
- Debug query channel: `gi` prints the same plus the volume origin; `rt` dumps of the debug views.
- Perf overlay scope `ERGIVolume`.

## Phases

1. **v1 (this doc):** volume, point bounce, sun ground bounce with constant albedo, composite + forward apply, menu,
   debug views. Off by default.
2. Ground colour from the G-buffer; particles / Effect / DistantTree read the volume (ER reads it everywhere).
3. Bounding-box occluders: mark object bounds (`NiAVObject` world bounds of static kit pieces) into an occupancy
   grid and march it during point injection, cutting through-wall leaks in kit interiors and dungeons.
4. Remove CS SSGI after ER GI is confirmed.

## Phase 2 (0.32.0; user 2026-12-05: ground colour + particles / effects, DistantTree skipped)

### Ground colour map (Claude's call: gather, not splat)

- `Texture2D` RGBA16F 128 x 128, one texel per 32-unit world column, toroidal like the static volume's XY
  (`texel = world cell mod 128`). `rgb` = moving average of linear ground albedo already multiplied by `a`,
  `a` = moving average of "seen" (0 never seen, 1 always seen). Read: `albedo = rgb + GroundAlbedo x (1 - a)`, so a
  never-seen column is the constant setting and a seen one is the real colour, with no hard switch.
- Filled by `LiteShaders/ERGI/ERGIGroundCS.hlsl`, one thread per texel, run from the deferred composite
  (`Deferred.cpp` Composite, right after its dispatch: this frame's ALBEDO and finished depth). Per texel: the world
  column from the map origin (exposed / cleared texels zeroed first, the inject pass's rule); 4 points jittered inside
  the column per frame; the top surface height from the Skylighting zenith map (the same `GroundHeight` the sun bounce
  uses, moved to `ERGIGround.hlsli`); projected with `CameraViewProj` into the screen (the composite's uv mapping
  inverted); the pixel's own position rebuilt from depth; the point counts as seen when the two are within
  `48 + 0.02 x distance` units and the albedo is not black (unwritten). Mean of the seen points blended in at 0.1.
- Gather instead of a splat: one thread per map texel (16K) and no atomics; a splat from every screen pixel would hit
  the same few cells near the camera thousands of times per frame.
- Runs only when ER GI ran this frame with the sun input, the deferred composite ran, and the setting
  `GroundFromScreen` (default on) is on. Setting off: the sun bounce reads the constant (`MapOrigin.z = 0`). Deferred
  off (no gather): the map keeps the colours it already saw for this place, not updated (status "held"), and the
  constant everywhere else; a new place clears it.
- The sun inject pass reads it at t4 for each ground sample whose column lies inside the map (its own origin in the
  constant buffer, `MapOrigin`), the constant otherwise.
- Cleared with the volume (new interior / worldspace, teleport, debug-term switch).

### Particles and effects (ER reads the volume everywhere)

- `Particle.hlsl` (weather particles) and lit `Effect.hlsl` (smoke, dust, lit magic) under `LS_ER_GI`
  (tools/patches/94-er-gi-particles.patch): `LsERGIApply::ApplyOmni` samples the static + moving volumes without a
  normal (plain trilinear, no tangent weight) and returns the non-directional part (L0 irradiance), added to the
  ambient before the ER light rig splits it; "ambient replace" applies as on surfaces. Effect scales it by
  `Color::EffectLightingScale` like its point lights; Particle adds it as is (its ambient carries no light multiplier).
  Same gates as surfaces (main world, not reflections, not first person). Slots t24-t29 are free there (DECISIONS 76).
- DistantTree: skipped (user). LOD trees sit mostly beyond the volume's 2048-unit half extent, where it fades to 0.

## Validation

- `compile_test.py`: new CS passes (inject / sun / clear) and the composite + Lighting + RunGrass sets with `LS_ER_GI`,
  alone and with ALLF.
- Python self-check of the SH encode / evaluate math (projection of a known direction round-trips; sum of bounce energy
  bounded by the light's energy x strength).
- Re-sync check: pristine bottled-shaders + all patches apply.
- In game (user, Enderal / TLP profile): debug view "GI only" in a torch-lit house or inn interior, a dungeon with
  rooms (check no bounce in the room behind a wall), outdoors at midday in Vyn (shaded side of a house); carry a
  torch (bounce follows without lag); no brightness pop when walking 1000 units; perf overlay `ERGIVolume` <= 0.5 ms.

## Left to the builder

Exact free slots, light-list culling method (CPU vs CS), thread-group sizes, edge-fade width, temporal blend constant,
and the debug-view encoding, as long as the goals and anti-goals hold.
