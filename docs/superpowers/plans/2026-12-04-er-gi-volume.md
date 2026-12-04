# ER GI Volume Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** Camera-following L1 irradiance volume giving point-light bounce (interiors, dungeons, exteriors) and sun ground bounce (exteriors), read by the replaced Lighting / RunGrass pixel shaders.

**Architecture:** New feature `ERGIVolume` (src/Features/ERGIVolume.cpp). Compute passes in `Feature::Prepass` (after LLF) fill a 128x128x64 static volume (time-sliced, toroidal by world cell) and a 64x64x32 moving-light volume (every frame), gated by a room-mask volume built from the engine's room bounds. Patch 93 adds `GI(P, N) x albedo x AO` to the diffuse ambient in Lighting.hlsl / RunGrass.hlsl.

**Tech Stack:** C++23 / CommonLibSSE-NG / xmake, D3D11 compute, HLSL SM5 (fxc), Python 3.10 tools.

**Spec:** `docs/ER_GI_VOLUME_DESIGN.md` (approved 2026-12-04). Read it first; this plan does not repeat its reasoning.

## Global Constraints

- Feature id `ERGIVolume`, define `LS_ER_GI`, default `enabled = false`.
- Static volume: 128 x 128 x 64 cells, 32 units per cell (4096 x 4096 x 2048), 3 x Texture3D RGBA16F (R, G, B channels; each texel = L0, L1x, L1y, L1z).
- Moving-light volume: 64 x 64 x 32 cells, 64 units per cell (same extent), 3 x Texture3D RGBA16F, rebuilt every frame, max 16 lights, nearest first.
- Room mask: R32G32B32A32_UINT volume on the static grid (128 room bits = LLF `roomFlags`).
- Defaults: Strength 1.0, PointBounce 0.35, BounceAmbientShare 0.5, SunBounce 1.0, GroundAlbedo (0.25, 0.25, 0.25), AmbientReplace 0.0, UpdateSlices 8, debug view Off.
- Point falloff: `window(d / radius) x 1.4 / (d / 32 + 1.4)`, zero at `d >= radius`. SH L1 basis 0.4886, L0 basis 0.2821.
- Sun bounce: 8 ground samples on a disk of radius 3 cells, `sunColour x sunlit x GroundAlbedo / pi`, distance weight `1 / (1 + d^2 / R^2)`.
- Sampling: normal bias 0.5 cell, edge fade over the last 4 cells, temporal blend 0.5 for re-updated static cells, newly exposed cells written without blend.
- Portal-strict lights: inject only into cells whose room mask overlaps the light's `roomFlags`; if room bounds cannot be read, skip portal-strict lights (logged once).
- Skip lights flagged Disabled (bit 9), Lightning (bit 5), or with fade 0.
- Not first person (FrameParams.y == 0), only `inWorld && !inReflection`. GI never written to MASKS.z.
- Budget 0.5 ms GPU; if missed: UpdateSlices 8 -> 16, then light cap 256 -> 128, then 48-unit cells.
- Every replica edit lives in a `tools/patches/*.patch` behind `LS_ER_GI` (DECISIONS 11); with the feature off the replica is byte-identical in behaviour.
- File header + section comments on every new file (BUILD HYGIENE). Log through `logger::` with the `[ERGIVolume]` prefix.
- Commit after each task on master (user rule).

## Review Focus

- Camera crossing a cell boundary every frame (walking): newly exposed slab must be recomputed that frame, no stale far-side light showing at the edge. Test: Task 3 `test_toroidal_exposed_slab`.
- Teleport / load door / fast travel: whole volume cleared, no light from the previous cell for a frame. Test: Task 3 `test_teleport_clears`.
- Cell with more than 128 rooms or more than 256 lights: lights / rooms past the cap dropped by brightness / index, counted in the menu, never an out-of-range bit or buffer write. Test: Task 2 `test_room_cap` and Task 4 `test_light_cap`.
- LLF off, Skylighting off, interior (no sun capture): each missing input turns only its own term off and the menu says why; the PS never reads an unbound volume (bind 1x1x1 zero textures). Test: Task 3 `test_missing_inputs_bind_zero`.
- Settings.json missing the `ERGIVolume` block or holding out-of-range values: defaults load, `Sanitize` clamps. Test: Task 3 `test_sanitize`.

---

### Task 1: GI math header + Python self-check

**Files:**
- Create: `package/Shaders/LiteShaders/ERGI/ERGIVolume.hlsli`
- Create: `tools/test_er_gi_math.py`
- Modify: `tools/compile_test.py` (include the header via a tiny CS test entry in Task 3; nothing here)

**Interfaces:**
- Produces (HLSL, namespace `LsERGI`):
  - `float4 ProjectL1(float3 dir, float value)` -> (L0, L1x, L1y, L1z) with bases 0.2821 / 0.4886.
  - `float EvalL1(float4 sh, float3 n)` -> `max(0, dot(float4(n, 1), sh x basisScale))` (ER evaluation form).
  - `float PointFalloff(float d, float radius)` per Global Constraints.
  - `float3 VolumeUVW(float3 posMS, float3 eyeMod, float3 volumeSize)` -> `frac((posMS + eyeMod) / volumeSize)`.
  - `float EdgeFade(float3 posMS, float3 volumeSize, float cellSize)` -> 1 inside, 0 at the edge, linear over 4 cells.
  - `float3 SampleGI(Texture3D<float4> r, g, b, SamplerState wrapLinear, float3 posMS, float3 n, float3 eyeMod, float3 volumeSize, float cellSize)`.
- `tools/test_er_gi_math.py` mirrors these in Python (numpy-free, `math` only) and is the reference both must match.

- [ ] **Step 1: Write the failing test** `tools/test_er_gi_math.py`:
  - `test_project_eval_roundtrip`: `eval(project(d, 1), d) > eval(project(d, 1), -d)` and `eval(project(d,1), -d) >= 0` for 6 axis directions.
  - `test_falloff`: `falloff(0, 256) == 1.0` (window 1, 1.4 / 1.4), `falloff(256, 256) == 0.0`, monotonic decreasing on 0..256 step 8.
  - `test_uvw_wraps`: `uvw(p) == uvw(p + volumeSize)` within 1e-6 for p in a 5-point grid, all components in [0, 1).
  - `test_edge_fade`: 1.0 at the centre, 0.0 at the edge, 0.5 two cells inside the edge.
- [ ] **Step 2: Run** `python -I tools/test_er_gi_math.py` -> FAIL (functions missing).
- [ ] **Step 3: Implement** the Python reference functions, then the HLSL header with the same formulas and names.
- [ ] **Step 4: Run** `python -I tools/test_er_gi_math.py` -> `4 passed`.
- [ ] **Step 5: Commit** `feat(gi): ER GI volume math header + self-check`.

### Task 2: Engine data: prepass order, LLF light/room accessors, moving-light flag

**Files:**
- Modify: `src/Feature.h` (add `virtual int PrepassOrder() const { return 0; }`), `src/Feature.cpp` (`PrepassAll` iterates a copy stable-sorted by `PrepassOrder`, built once)
- Create: `src/Features/LightLimitFix.h` (or extend the existing LLF namespace declarations if one exists)
- Modify: `src/Features/LightLimitFix.cpp` (`UpdateLights`, accessors)
- Test: `tools/test_er_gi_rooms.py` (OBB rasterization reference, used again in Task 4)

**Interfaces:**
- Produces (C++, namespace `LightLimitFix`):
  - `struct GILight { float position[3]; float radius; float color[3]; float fade; std::uint32_t flags; std::uint32_t roomFlags[4]; std::int32_t localShadowIndex; };` world-space position (not camera-relative).
  - `std::span<const GILight> GILights();` this frame's list (valid after LLF Prepass; empty when LLF is off or failed).
  - `struct GIRoom { std::uint32_t index; float center[3]; float halfExtents[3]; float rotation[9]; };`
  - `std::span<const GIRoom> GIRooms();` + `bool GIRoomsVerified();` (false = fallback: skip portal-strict lights).
  - `constexpr std::uint32_t kLightFlagGIDynamic = 1u << 6;` set on lights whose world position moved > 1 unit since last frame or whose parent chain holds an `RE::Actor` (userData); stays set for 30 frames after the last move (hysteresis).
  - `int ERGIVolume::PrepassOrder() == 10` (runs after LLF, order 0).
- Room bounds: `BSMultiBoundRoom::multiBound->data` cast to `BSMultiBoundOBB` (center, size, rotation) or `BSMultiBoundAABB` (rotation = identity). Whether `size` is a full or half extent is unverified: verify at runtime by testing 6 points at `center +- 0.95 x candidate halfExtent` along each axis with `room->QPointWithin`; pick the interpretation where all 6 are inside and `+-1.05 x` are outside. If neither fits for any room, `GIRoomsVerified() = false`, log once with the room's values.
- Room index = the existing `roomNodes` map index (< 128); rooms past 128 dropped and counted.

- [ ] **Step 1: Write the failing test** `tools/test_er_gi_rooms.py`: `test_obb_contains` (rotated 45 degrees about Z, point inside / outside), `test_room_cap` (130 rooms -> 128 bits set, 2 counted as dropped, no index >= 128).
- [ ] **Step 2: Run** `python -I tools/test_er_gi_rooms.py` -> FAIL.
- [ ] **Step 3: Implement** the Python reference, then the C++ accessors, flag, prepass order. Keep `kLightFlagGIDynamic` mirrored in `LightLimitFix/Common.hlsli` through `tools/patches/93-er-gi.patch` (`static const uint GIDynamic = (1 << 6);`).
- [ ] **Step 4: Run** the Python test -> pass; `xmake -y` -> `build ok`, no new warnings.
- [ ] **Step 5: Commit** `feat(gi): LLF light/room accessors, prepass order, moving-light flag`.

### Task 3: Feature skeleton, volumes, settings, menu, PS binding

**Files:**
- Create: `src/Features/ERGIVolume.cpp`, `src/Features/ERGIVolume.h`
- Create: `package/Shaders/LiteShaders/ERGI/ERGIClearCS.hlsl`
- Modify: `src/SharedData.h/.cpp` (`kERGISlot`, `SetERGIViews(std::array<ID3D11ShaderResourceView*, 6>)`, bound in `Bind()` like the other views; getter `LLFLocalShadowViews()`), `package/Shaders/LiteShaders/LiteParams.hlsli` (4 float4 at offset 368: `GIEyeMod` xyz eye mod volume size, w cell size; `GIParams` x strength, y ambient replace, z debug view, w input bits; `GIDynEyeMod`; `GIMisc` x point bounce, y ambient share, z sun bounce, w unused), `src/Menu.cpp` (group 1 "Lighting"), `src/DebugQuery.cpp` (`gi` command: status line, inputs, origin cell, lights injected / dropped, rooms verified), `tools/compile_test.py`
- Test: `tools/test_er_gi_math.py` (add cases)

**Interfaces:**
- Consumes: Task 1 header, Task 2 accessors.
- Produces:
  - `namespace ERGIVolume { bool Active(); }`
  - PS slots `kERGISlot .. kERGISlot + 5`: static R/G/B then moving R/G/B. Pick 6 contiguous slots free in **every** Lighting / RunGrass permutation: audit with fxc binding tables (`fxc /Fc` on the ALLF sets of compile_test) and record the audit in DECISIONS (as DECISIONS 52 did). A 1x1x1 zero texture is bound in each slot whenever the feature is off, failed, or an input is missing.
  - `kERGIParamsOffset = 368` in `SharedData::SetLiteParams`.
  - CPU state: `int3 originCell` (world cell index of the volume min corner), `uint sliceCursor`, `bool clearPending`.
- Toroidal rule: texel = world cell index mod dims (no copy on scroll). Each frame: compute `newOriginCell` from the eye; cells inside the new bounds but outside the old bounds are "exposed" and get recomputed this frame; a jump > half the volume, a cell change or a loading screen sets `clearPending` (whole volume cleared by `ERGIClearCS`).
- Settings load / save / Sanitize per Global Constraints; menu: enable, sliders, debug view combo, status line (active / point only / sun only / inactive + reason), lights injected / dropped, rooms verified, GPU ms (PerfOverlay scope `ERGIVolume`).
- Log at setup: version, resolved settings, volume sizes and MB, inputs.

- [ ] **Step 1: Write the failing tests** (Python reference of the CPU scroll logic, in `tools/test_er_gi_math.py`): `test_toroidal_exposed_slab` (move +1 cell in X -> exactly one 1x128x64 slab exposed; move -1 in Z -> one 128x128x1 slab), `test_teleport_clears` (move 70 cells -> clear), `test_sanitize` (negative strength -> 0, UpdateSlices 0 -> 1, 100 -> 64), `test_missing_inputs_bind_zero` (input bits: no LLF -> point bit 0, interior -> sun bit 0, both -> GI status "inactive").
- [ ] **Step 2: Run** -> FAIL.
- [ ] **Step 3: Implement** the Python reference, then the C++ (same logic, same names), `ERGIClearCS.hlsl`, slot audit, LiteParams, menu.
- [ ] **Step 4: Verify:** Python tests pass; `xmake -y` build ok; `python -I tools/compile_test.py` passes with the new `ERGIClearCS.hlsl` entry.
- [ ] **Step 5: Commit** `feat(gi): ERGIVolume feature skeleton, volumes, settings, PS binding`.

### Task 4: Room mask + static point-light injection

**Files:**
- Create: `package/Shaders/LiteShaders/ERGI/ERGIRoomMaskCS.hlsl`, `package/Shaders/LiteShaders/ERGI/ERGIInjectCS.hlsl`
- Modify: `src/Features/ERGIVolume.cpp`, `tools/compile_test.py`, `tools/test_er_gi_rooms.py`

**Interfaces:**
- Consumes: `GILights()`, `GIRooms()`, `GIRoomsVerified()`, local shadow views (t102 / t103, `LightLimitFix::GetLocalShadow`), Task 1 functions.
- Produces: static volume filled (point term); `ERGIInjectCS` entry `main`, numthreads(4, 4, 4), defines `LS_ERGI_SUN` (Task 6 adds the sun term to the same pass).
- CPU: upload up to 256 static lights (`!(flags & kLightFlagGIDynamic)`, sphere intersects the volume, sorted by `luminance(color x fade) x radius^2`) into a `StructuredBuffer<GILight>`; count dropped. Room mask rebuilt on cell change or room-list change (`RoomMaskCS`: one thread per cell, loop over <= 128 OBBs).
- Per cell (only cells with `worldZ % UpdateSlices == frame % UpdateSlices` or exposed or after a clear): sum `PointBounce x color x fade x PointFalloff(d, radius)` as `lerp(ProjectL1(dirToLight, v), (v x 0.2821 / 0.2821, 0, 0, 0), BounceAmbientShare)`; skip by room mask (portal-strict + mask overlap, or skip all portal-strict when not verified); skip by local shadow when `localShadowIndex >= 0` and the cache says occluded; temporal blend 0.5 unless exposed / cleared.

- [ ] **Step 1: Write the failing tests** in `tools/test_er_gi_rooms.py`: `test_portal_strict_gating` (light in room 3, cell mask room 4 -> 0; cell mask room 3 -> > 0; unverified rooms -> 0), `test_light_cap` (300 lights -> 256 uploaded, 44 dropped, brightest kept).
- [ ] **Step 2: Run** -> FAIL.
- [ ] **Step 3: Implement** the Python reference, then both compute shaders and the C++ dispatch.
- [ ] **Step 4: Verify:** tests pass; build ok; compile_test passes with `ERGIRoomMaskCS` and `ERGIInjectCS` (with and without `LS_ERGI_SUN`, with and without `ENABLE_LL`).
- [ ] **Step 5: Commit** `feat(gi): room mask and static point-light bounce injection`.

### Task 5: Moving-light volume

**Files:**
- Create: `package/Shaders/LiteShaders/ERGI/ERGIDynamicCS.hlsl`
- Modify: `src/Features/ERGIVolume.cpp`, `tools/compile_test.py`

**Interfaces:**
- Consumes: `GILights()` with `kLightFlagGIDynamic`, room mask (sampled at the coarser cell centre), Task 1 functions.
- Produces: moving volume (PS slots +3..+5), rebuilt every frame without temporal blend; `GIDynEyeMod` in LiteParams.
- CPU: up to 16 dynamic lights, nearest to the eye first; dropped counted.

- [ ] **Step 1: Write the failing test** in `tools/test_er_gi_rooms.py`: `test_dynamic_select` (20 dynamic lights at distances 1..20 -> the 16 nearest selected, static lights never selected).
- [ ] **Step 2: Run** -> FAIL.
- [ ] **Step 3: Implement** reference, CS, dispatch.
- [ ] **Step 4: Verify:** tests pass; build ok; compile_test passes for `ERGIDynamicCS`.
- [ ] **Step 5: Commit** `feat(gi): moving-light bounce volume`.

### Task 6: Sun ground bounce

**Files:**
- Modify: `package/Shaders/LiteShaders/ERGI/ERGIInjectCS.hlsl` (`LS_ERGI_SUN` branch), `src/Features/ERGIVolume.cpp`, `tools/test_er_gi_math.py`, `tools/compile_test.py`

**Interfaces:**
- Consumes: `Skylighting_CompositeSRVs()[2]` (zenith depth) + b6 `skylightingSettings` (`ZenithViewProj`, `ZenithValid`; projection math = `Skylighting::SampleZenith`), `ShadowCapture::ShadowMap()` / `LightData()` (t98) with `ShadowSampling::GetWorldShadow(positionWS, offset)`, `SharedData::DirLightColor` / `DirLightDirection`.
- Produces: sun term added to static cells in the same pass; input bit "sun" in `GIParams.w`.
- Per cell: 8 disk samples (radius 3 cells, fixed Vogel pattern rotated by world cell hash), ground height from the zenith map, normal from central differences (1-cell step), skip samples above the cell or outside the zenith extent, `sunColour x GetWorldShadow x max(dot(Ng, L), 0) x GroundAlbedo / pi`, direction cell -> ground point, cosine at the ground toward the cell, distance weight per Global Constraints, sum / 8.
- Term is 0 when Skylighting is not compositing, zenith not valid, interior, or no shadow capture this frame (menu status says which).

- [ ] **Step 1: Write the failing test** in `tools/test_er_gi_math.py`: `test_sun_bounce_flat_ground` (flat ground 64 units below, sun straight down, albedo 0.25, unshadowed -> L0 > 0 and the L1 direction points down; sun below the horizon -> 0; fully shadowed -> 0).
- [ ] **Step 2: Run** -> FAIL.
- [ ] **Step 3: Implement** reference and HLSL branch, bind inputs in the dispatch.
- [ ] **Step 4: Verify:** tests pass; build ok; compile_test passes.
- [ ] **Step 5: Commit** `feat(gi): sun ground bounce from the Skylighting height map`.

### Task 7: Apply in Lighting / RunGrass + debug views

**Files:**
- Modify: `package/Shaders/Lighting.hlsl`, `package/Shaders/RunGrass.hlsl` (through `tools/make_patch.py 93-er-gi Lighting.hlsl RunGrass.hlsl LightLimitFix/Common.hlsli`), `src/Features/ERGIVolume.cpp` (`ShaderDefines` emits `LS_ER_GI` while enabled and not failed), `tools/compile_test.py`

**Interfaces:**
- Consumes: PS slots from Task 3, `LsERGI::SampleGI`, LiteParams `GIParams`, `GIEyeMod`, `GIDynEyeMod`.
- Produces: in both DEFERRED and forward branches, after the vanilla ambient is formed and before MASKS.z is written from it: `giDiffuse = (SampleGI(static) + SampleGI(moving)) x GIParams.x x lerp(1, erAO.x, RigMisc.x)`; vanilla ambient scaled by `lerp(1, saturate(1 - luminance(giDiffuse) / max(luminance(ambient), 1e-4)), GIParams.y)`; `diffuse += giDiffuse x albedo` (linear under ENABLE_LL, same colour handling as the ambient it sits next to). MASKS.z keeps the pre-GI ambient luminance.
- Gates: `inWorld && !inReflection && FrameBuffer::FrameParams.y != 0`.
- Debug views (`GIParams.z`): 1 GI only (output = giDiffuse), 2 point only, 3 sun only (sun bit from the static volume is not separable: use a second debug-only dispatch flag `LS_ERGI_DEBUG_SPLIT` in Task 4's pass that writes only the chosen term while this view is active), 4 volume slice (cells coloured by L0 at the eye's Z slice).

- [ ] **Step 1: Write the failing check:** add compile_test sets: Lighting `[] + ["LS_ER_GI"]`, `["VC","SPECULAR"] + ALLF + ["LS_ER_GI"]`, DEFERRED + `LS_ER_GI` + `ENABLE_LL`, RunGrass `["DO_ALPHA_TEST","LS_ER_GI"]`; run compile_test -> FAIL (`LS_ER_GI` code missing / slot undefined).
- [ ] **Step 2: Implement** the HLSL, regenerate patch 93, verify a scratch re-sync (copy `tools` + `package/Shaders/LiteShaders` to a scratch dir, `python -I tools/sync_cs_shaders.py D:/Modding/bottled-shaders`, diff against package/Shaders: only `CS_SOURCE.txt` and non-HLSL data differ).
- [ ] **Step 3: Verify:** compile_test passes in full (prior count + the new sets); build ok; with `LS_ER_GI` undefined the patched files compile to the same set of instructions as before (compile one Lighting permutation with and without the patch applied, compare `fxc /Fc` output).
- [ ] **Step 4: Commit** `feat(gi): apply ER GI in Lighting/RunGrass, debug views`.

### Task 8: Release 0.28.0

**Files:**
- Modify: `CURRENT.txt`, `xmake.lua`, `README.md` (version line, feature list), `CHANGELOG.txt`, `DECISIONS.md` (76: ER GI volume decisions incl. slot audit and room-bound verification), `STATE.md` (Version, Next step: in-game GI checks from the spec's Validation), `VALIDATION.md`, `PLAN.md` (Next item 2 done)

- [ ] **Step 1:** Bump to 0.28.0; write the docs.
- [ ] **Step 2:** `xmake -y` (build ok), `python -I tools/compile_test.py` (all pass), all `tools/test_er_gi_*.py` pass.
- [ ] **Step 3:** `python -I tools/snapshot_release.py`, `python -I tools/package_release.py`, `python -I "C:/Users/taufiq/.claude/skills/skyrim-ship-gate/scripts/validate_release_tree.py" releases/0.28.0/LiteShaders` -> `RESULT: PASS`; record the zip SHA-256 in VALIDATION.
- [ ] **Step 4:** Completeness hook passes; commit `0.28.0: ER GI Volume (off by default, untested in game)`.
