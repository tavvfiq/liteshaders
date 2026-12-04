# STATE — LiteShaders

**Goal:** personal, simpler Community-Shaders-style framework (SKSE, CommonLibSSE-NG, xmake) + Elden Ring features.

**Version:** 0.27.5 (CURRENT.txt): FIX water history targets RGBA16F (water over geometry) + TerrainBlending startup; untested in game. 0.27.4: water SRV report (riverbank water turns opaque some frames, captured). 0.27.3: query screenshot xN; third-person flicker under investigation. 0.27.2: Bottled SunShadowMaskFix + ShadowmapCascadeCullingFix (far-ground shadow flashes while turning), untested. 0.27.1: cascade hooks removed (far-ground haze while turning: hooks vs fShadowDistance 5000 under test). 0.27.0: Shadow Cascade Cadence (off by default, untested) + per-cascade timing. 0.26.2: hook-overhead profiler (query prof). 0.26.1: instancing removed (no CPU gain, depth mismatch flashes); perf overlay stage split + query perf. 0.26.0: Instancing milestone 1 (depth + shadow, off by default, untested). 0.25.2: instancing probe per-list (realistic) savings; research in docs/INSTANCING_RESEARCH.md. 0.25.1: 0.23.x first-person Reverse-Z workarounds removed (needs hands re-check). 0.25.0: instancing Step 0 probe (query `instancing`). 0.24.9: FIX local shadow cache copy point (Bottled RenderShadowMaps hook); USER-CONFIRMED: local-shadow flicker gone (2026-12-04). 0.24.8: query llf + consecutive captures for the local shadow flicker (still open). 0.24.7: FIX stale pixel shader on depth-only techniques (hands prepass discarded by leftover alpha-test PS); DropFirstPersonPrepass default off. USER-CONFIRMED: first-person hands fixed (2026-12-04). 0.24.6: PrepassDepthFunc debug override + bound shader pointers. 0.24.5: draws show GPU-bound state; RebindFirstPersonPrepass test switch. Hands prepass: rasterizes, 0 samples pass depth. 0.24.4: draws add GPU pipeline stats / occlusion per draw + bound b12 copy; hands prepass writes 0 px even with hands on screen (skin draws fine). 0.24.3: draws detail (VS b12, viewProj, stencil, raster). 0.24.2: DropFirstPersonPrepass setting (measure prepass vs colour). 0.24.1: query draws show blend / RTs, drawN dumps. 0.24.0: live debug query channel (CONFIRMED working in game) (LiteShaders_query.txt in the SKSE log dir while the debug log is on; `help` lists commands; dumps -> tools/dds_view.py). 0.23.5: first person under Reverse-Z: prepass dropped, colour pass self-depth-tested; ER AO / forward SSS off first person; untested in game. 0.23.4: ER fog off first person (did not fix the fade). Local shadow flicker: gone with local shadows off (user), cause open. 0.23.3: Reverse-Z EQUAL tolerance first person only, grass USER-CONFIRMED 2026-12-04. 0.23.2: first-person arms visible, USER-CONFIRMED 2026-12-04. Shadow flicker (also with TAA off) still open. 0.23.1: diagnostic first-person draw probe (user: first-person arms invisible + shadow flicker, both with ER TAA off too; not TAA). 0.23.0: ER Temporal AA (Bottled Upscaling plumbing, ER-style resolve; off by default); untested in game. 0.22.0: LLF contact shadows ported (Bottled parity, off by default; user had them on in Bottled), USER-CONFIRMED working 2026-12-03; sidebar menu untested. 0.21.1: deferred lights own outdoor lights (portal-strict flag cleared in frames without rooms); USER-CONFIRMED working 2026-12-03. 0.21.0: deferred lights phase 3 (shadowed lights) + Bottled LLF local-shadow cache, both off; untested in game. 0.20.0: deferred lights Include True PBR (off by default); untested in game. 0.19.1: VRAM line on the perf overlay; untested in game. 0.19.0: deferred composite with Skylighting + IBL; untested in game. 0.18.1 (Dynamic Cubemaps on the 512 cube: log-confirmed running 2026-12-03): Dynamic Cubemaps runs on the user's 512 reflection cube (was disabled); untested in game. 0.18.0: ER Reflections material-aware in the composite (SSR option B, checkbox on) + rig wrap off on SSS pixels; untested in game. 0.17.0: fully deferred lighting phases 1 (sun) + 2 (point lights), both off by default (Deferred lights menu); untested in game. 0.16.0: deferred phase B (SSGI on composite, Dynamic Cubemaps, skin SSS); untested in game. 0.15.0: DEFERRED main path phase A (Bottled hybrid; switch Deferred rendering, on; off = forward, no restart); USER-CONFIRMED working 2026-12-03. Last good = releases/0.15.0. 0.14.1: ER Sharpen (Bottled RCAS, off by default). 0.14.0: per-weather / per-place LUT grading, Heat Haze, b5 WaterData (shore wetness), Water Effects caustics; untested in game. NEXT: deferred main path (DECISIONS 62). 0.13.1: ER Reflections shader path fix (it never loaded); ER Reflections USER-CONFIRMED working 2026-12-03. 0.13.0: Bottled Snow Cover port, Vyn config as data (Data\Shaders\SnowCover\Vyn.json, snow line from Vyn terrain heights); untested in game. 0.12.3: 0.12 reworked on Bottled base: Wetness Effects port, Detail Maps on Bottled variant scheme (+ ER overlay), ER glint/thin BRDF; from-scratch weather removed; snow pending (no Enderal Snow Cover config). 0.12.2: 0.12 additions opt-in (0.12.0/0.12.1 hung / crashed in Havok; trigger unknown, 0.11.7 fine). 0.12.1: 0.12.0 rebuilt (its zip had a stale ERMaterials.hlsli, every Lighting shader failed). 0.12.0: ER materials: weather wetness + snow cover (ER Materials > Weather), ER Detail Maps (Detail Maps Pack, overlay blend), ER BRDF on glint / thin-surface lobes; untested in game. 0.11.7: ER fog base height follows the player, not the orbiting 3rd-person camera. 0.11.6: ER fog history reprojects with its own previous main camera (motion flicker); 0.11.5 ReverseZ change reverted. 0.11.5: own passes get a fresh reverse-Z depth mirror (stale mirror = distant fog pumping; untested). 0.11.4: ER fog sky cutoff at the far plane (far mountains were fogged as sky). 0.11.3: god-ray soft shadow test (block squares; 0.11.2 softening alone did not fix). 0.11.2: god-ray volume read softened (squares without TAA; vanilla has them too). 0.11.1: ER fog on blended geometry samples bilinear (blocky moonlit squares; untested). 0.11.0 ER AA user-confirmed. 0.11.0: ER Anti-Aliasing, single-frame edge AA after the tonemap (on, untested). 0.10.12: ROOT CAUSE sun flicker - LLFIsLinearLight read point-light flags off the sun (directional); colour randomly unconverted under LL (probe-proven; USER-CONFIRMED FIXED 2026-12-02). 0.10.11: LL sun jump probe (flicker: LL off / post off fix it; 0.10.9-10 ER AO fixes did not). 0.10.10: ER AO apply matches its own stored depth (t17 draw-order flicker; untested). 0.10.9: ER AO reprojection uses LiteShaders' own previous camera (motion flicker; ER AO off fixed it, user). Sun-haze pulse gone with Sky Sync (user video 12-39-38). 0.10.8: ER AO noise held still with TAA off (thin-edge flashes; untested). 0.10.7: Sky Sync hang trace. User 2026-12-02: 0.10.6 hung twice ~1 s after load (cold shader cache, compile burst); Sky Sync off = no hang; trace run: Sky Sync completed every traced update, render thread alive, then all threads silent; later run with Sky Sync on did not hang (cache warm). Unresolved, intermittent: on recurrence take a Task Manager dump (cdb available). Last good: 0.10.5 (untested in game) / 0.10.3 user-confirmed loading. 0.10.6: Bottled Sky Sync port (shadow direction steps; sunset shadow flicker; untested). 0.10.5: no render-thread shader compile (hang after IBL toggle). Sun-haze flicker follows the throttled water-cubemap face (IBL / throttle test pending). 0.10.4: sun glare on/off flicker fix under Reverse-Z (untested). 0.10.3 user-confirmed working (shaders load). 0.10.3: packaging fix (0.10.1/0.10.2 zips flattened Shaders\ to the root). 0.10.2: ER Reflections (SSR + camera cubemap probe, off by default; untested). 0.10.1: ER local fog volumes (auto mist/fog references + JSON; untested). 0.10.0: Bottled Volumetric Lighting ported (game god rays replaced; untested). 0.9.9: ER fog flicker probe on the overlay (0.9.8 did not fix the sun haze flicker). 0.9.8: sun-light haze flicker - ER fog reuses sun shadow capture up to 8 frames (untested). 0.9.7 terrain user-confirmed. 0.9.7: black PBR terrain fix - TruePBR technique numbers (MTLandLODBlend 19, TreeAnim 12) (untested). 0.9.6: black terrain quads - seams empty-weight guard + terrain draw probe (untested). 0.9.5 did not fix it (quads black, not missing). 0.9.5: PBR terrain compiles on the render thread instead of being skipped (flat quads; untested). 0.9.4: background precompile of all vanilla shader permutations (untested). 0.9.3: shader noise held still with game TAA off (foliage specks; untested). 0.9.2 purple rocks user-confirmed. 0.9.2: ENB complex grass decoded on the non-PBR grass path (purple ground rocks; untested). 0.9.1: True PBR grass (port; untested) + PBR terrain parity diff (no difference found). 0.9.0: ER fog completion (untested). ER fog completion: water fogs from the ER volume, ER Atmosphere hands off automatically (untested). 0.8.7: Bottled terrain ports (untested). Bottled terrain ports (Terrain Blending, Landscape Seams, LOD Blending, Terrain Helper, Extended Materials, Horizon Fix; untested). 0.8.6: post passes use the world pass's first camera (far-LOD haze flicker). 0.8.5: post chain keeps the last camera up to 2 frames. 0.8.4: ER character fill, Grass Collision, LOD camera probe. 0.8.3: vanilla character light off (actor flicker fix, user-confirmed). 0.8.2: actor-flicker probe (overlay LL line). 0.8.1: LLF shadow-light check + LLF overlay line. 0.8.0: ER grass lighting + shader compile progress bar. 0.7.3: grass cull also covers the pre-world main pass (84k draws -> buckets). 0.7.2: grass draw breakdown. 0.7.1: performance overlay (Home). 0.7.0: Reverse-Z (off, restart), Grass Optimizations, HiZ occlusion culling, water cubemap throttle. Last good (user-confirmed) build: `releases/0.10.12/` (sun flicker fix). Previous tool-validated build: `releases/0.10.2/` (previous: `releases/0.10.1/`; `releases/0.10.0/`; `releases/0.9.9/`; `releases/0.9.8/`; `releases/0.9.7/`, terrain user-confirmed; `releases/0.9.6/`; `releases/0.9.5/`; `releases/0.9.4/`; `releases/0.9.3/`; `releases/0.9.2/`, purple rocks user-confirmed; `releases/0.9.1/`; 0.9.1 terrain user-confirmed; `releases/0.8.6/` LOD flicker fix user-confirmed; `releases/0.7.3/` user-confirmed FPS fix); last runtime-confirmed: 0.5.1/0.5.2 (PBR armour with Utility). 0.4.x ran in game (fog fix
active, contact shadows running). User's second modlist (D:\Modlists\The Last Prophet) is built for CS True PBR
(30 mods with textures\pbr, PBR Landscapes of Vyn): 0.5.0 ports True PBR for it. Rollback: `releases/0.4.2/`.

## Done
- 0.9.1: True PBR grass port (TruePBRGrass.cpp; technique 9 via the vanilla FlatLit stand-in, PS b1 per draw, Grass
  Optimizations PBR buckets) + PBR terrain diff vs Bottled (VALIDATION 0.9.1: identical LOD-land path). Untested.
  Test: TLP grass / ground clutter that rendered flat blue-purple; True PBR menu "PBR grass: active, N converted";
  log `[TruePBR] PBR grass hooks installed`.
- 0.9.0: ER fog completion (roadmap step 4): water surface ER fog, automatic ER Atmosphere hand-off. Build 0 warnings,
  compile_test 4185/4185. Untested in game. Test: tick ER Volumetric Fog; ER Atmosphere menu should say "Standing
  down"; look at a lake shore for a fog seam between water and ground.
- 0.8.7: terrain ports (user request): Terrain Blending, Landscape Seams, LOD Blending, Terrain Helper (needs
  TerrainHelper.esp - in the TLP profile), Extended Materials (PGLite complex materials now render), Horizon Fix (needs
  HorizonFix.dll - in TLP). Build 0 warnings, compile_test pass. Untested in game. The terrain-hole video (03-34-31)
  is a separate open issue (draw count drops; user toggle tests pending), not addressed by this release.
- 0.8.1: LLF stale shadow-mask check + unshadowed omni fallback (user video: character black single frames). User ran it 2026-12-02: still flickers, overlay LLF = 5 lights, 0 shadow casters -> shadow theory disproved. Dark frames black out the whole actor (ambient too), terrain/grass unchanged. Toggles: replace shaders off = still, LS disabled = gone, LL off = gone. Dark frames match one throttled cubemap face (overlay CUBEMAP_REFLECTIONS=70); LOD dims too. User: throttle off = character fixed, LOD still flickers; replace shaders off = LOD still flickers; LL off (throttle on) = gone. Cause = throttle x Linear Lighting, mechanism unknown. User wants a real fix, not default-off. 0.8.2 adds overlay probe; next: user records a video with overlay at the spot, read LL line in dark frames.
- 0.8.2: overlay probe for the actor flicker. Probe video: dark frames = cubemap face 5 rendered alone; DALC/sun constant.
- 0.8.3: ER Light Rig "Vanilla character light" (default off). User-confirmed: character flicker gone; character too dark (moon behind).
- 0.8.4: ER "Character fill", Grass Collision port, overlay camera-upload probe for the far-LOD flicker (suspect post camera snapshot). Untested. User: ER Atmosphere off = LOD flicker gone.
- 0.8.5: post chain uses the last main-world camera up to 2 frames old instead of skipping. User: still flickers, age 0 -> not the cause.
- 0.8.6: camera snapshot = first world-pass upload (video: brightness 1:1 with "last differs from first"). Untested.
- 0.8.0: ER grass lighting (root occlusion, vertex AO back, sun transmission) + compile progress bar. Untested.
- 0.7.3: grass pre-world main pass culled (user 0.7.2 overlay: no cull yet 84216, depth MAIN). User-confirmed 2026-12-01:
  fixes the wilderness FPS. 0.7.1 overlay also runs in game.
- 0.7.2: overlay grass line names the pass drawing the ~84k leftover engine grass draws (user's 10 FPS spot).
- 0.7.1: performance overlay (frame split + draw calls, per-pass CPU/GPU, CPU/GPU-bound hint). Untested in game.
- 0.7.0: Bottled ports for wilderness FPS + LOD flicker: Reverse-Z (off by default), Grass Optimizations, HiZ occlusion,
  water cubemap throttle. Hostile review: 9 findings (1 crash, 4 visual, 4 minor) all fixed. compile_test 3411/3411.
- Replacement of Lighting, Grass, Sky, Water, BloodSplatter, Effect, Particle, DistantTree (+ Utility, on since 0.5.2) from CS
  replica HLSL; AE 1.7.99+ only (user runs 1.7.104). Post effects work on every runtime.
- ER features: Tonemap (+LUT), Light Shafts, Atmosphere, Materials (skin, foliage, grass wind, GGX spec opt-in).
- 0.6.0: LLF+ISL (CS port), ER rig + BRDF (True PBR incl.), ER AO + contact shadows (CS SSGI/contact shadows stand down),
  ER volumetric fog integrated (off), ER particle lighting. compile_test 1655/1655. Two hostile reviews, all findings fixed.
- 0.5.2: Utility on by default (fixes white PBR armour, user-confirmed with the box ticked); log shows real version.
- 0.5.1: DLL file renamed CommunityShaders.dll (plugin name still LiteShaders); CS guard ignores self.
- 0.5.0: True PBR (CS port; LiteShaders-owned PS objects for PBR permutations). compile_test 844/844.
- 0.4.0: LL fog fix (ImageSpace ISSAOComposite replica, pixel shader only, runtime-verified layout, LL only);
  Contact Shadows (CS ScreenSpaceShadows, forward, opt-in). compile_test 780/780.
- 0.3.1: SSGI false compile-failure text fixed; SSGI menu "Status:" + debug log naming why it idles.
- 0.3.0: Linear Lighting (on; active only with all scene classes replaced + ER Tonemap), Skylighting, IBL, SSGI+AO
  (all three opt-in). Three hostile reviews applied.

## Next step (user)
0. 0.15.0: install `releases/0.15.0/LiteShaders-0.15.0.zip`. Cold shader cache: Lighting / Effect / DistantTree recompile
   with DEFERRED (vanilla shaders draw until each variant is ready). Log: `[Deferred] render target N created with UAV
   access` x4 at boot, then the Deferred on line with G-buffer formats. Check: world colour / normals / specular look
   right; PBR metal reflections; fog on opaque geometry (relies on ISSAOComposite as in Bottled: if fog vanishes with
   deferred on, that is the cause). Any problem: untick Deferred rendering (forward, no restart) and send log.
0. 0.13.0: install `releases/0.13.0/LiteShaders-0.13.0.zip`. Log in Vyn: `[SnowCover] Vyn: config loaded (snow line
   summer 36000 / winter 20000, map none)`; `[SnowCover] snowfall started` in snow weather. Check: snow on high peaks
   and in snowing weather; Snow Cover menu shows "Current worldspace/cell: Vyn", status loaded. Tune snow lines in
   Snow Cover > Worldspace config > Weather and seasons and press Save (writes Vyn.json to MO2 overwrite).
0. 0.12.3: install `releases/0.12.3/LiteShaders-0.12.3.zip`. Tick Elden Ring Detail Maps (Settings.json has it false).
   Log: `[WetnessEffects] ripple hook installed`, `[WetnessEffects] rain started` in rain; `[ERDetailMaps] N detail sets`.
   Check: Wetness Effects menu "Now:" follows the rain; wet ground / puddles; ER Detail Maps "draws last frame" > 0
   near stone / wood (detail shows a moment after the variant compiles).
0. 0.9.1: install `releases/0.9.1/LiteShaders-0.9.1.zip`, delete `ShaderCache\LiteShaders\`. Log:
   `[TruePBR] PBR grass hooks installed`, `hook [TruePBR] grass property ctor at base+...`; bad: `PBR grass disabled`,
   `grass property: no lighting property at the expected stack slot`. Look at the TLP PBR grass / ground clutter (was flat
   blue-purple); True PBR menu shows "PBR grass: active, N grass properties converted" (N > 0 near PBR grass).
   ER fog (0.9.0): tick ER Volumetric Fog; ER Atmosphere menu says "Standing down"; check a lake shore for a fog seam.
   Pale-ground terrain: still open; VALIDATION 0.9.1 shows no PBR-terrain code difference from Bottled; next toggles
   at the spot: ER Atmosphere, Linear Lighting, Reverse-Z (restart).
0. 0.8.7: install `releases/0.8.7/LiteShaders-0.8.7.zip`, delete `ShaderCache\LiteShaders\` (every class recompiles).
   Log: `hook [TerrainBlending] Main::Render -> RenderDepth`, `hook [TerrainBlending] BSBatchRenderer -> RenderPassImmediately`,
   `[TerrainBlending] resources ready`, `[TerrainHelper] LandscapeDefault texture set found`, `[HorizonFix] HorizonFix plugin
   detected`. Bad: `[TerrainBlending] ... did not verify`, `terrain passes were still held back`, `ABORTED`.
   Check: rocks / trees meet the ground softly; no quad-border texture lines; terrain parallax (EM on); PGLite complex
   materials; far-water horizon; no missing / transparent terrain (if so: untick Terrain Blending, report).
1. Install `releases/0.8.6/LiteShaders-0.8.6.zip` over the LiteShaders mod; delete `ShaderCache\LiteShaders\`.
   Press Home in game for the performance overlay (log: `perf overlay: draw counters installed (8 context detours)`);
   screenshot it at the laggy wilderness spot.
2. Log: `[GrassOptimizations] hooks installed: 8 call sites, 7 vfuncs, 1 detour, draw-loop patch ...`, `grass draw-loop
   patch applied (optimized)`, `hook [HiZOcclusion] cull -> BSShaderAccumulator::RegisterObject ...`, `[HiZOcclusion]
   pyramid WxH, N mips`, `config: ... throttleWaterCubemap=true`, `[ReverseZ] inactive: off in the settings`.
   Bad: `ABORTED`, `feature disabled`, `failed to compile`.
3. FPS A/B at the same wilderness spot: Grass Optimizations on/off (menu stats: indirect draws tens, engine grass
   draws ~0), HiZ on/off; look for grass/object popping (raise HiZ bias / grass occlusion bias if so).
4. Reverse-Z: tick it, restart, check the log (`active`, `depth target N converted`, `forward mirror ...`), then the
   lake view (LOD flicker gone?), fog, water edges, soft particles, decals, sky, sun glare, AO, contact shadows.
   If anything looks wrong, untick + restart.
5. Still pending from 0.6.0: rig / AO / LLF visual checks. Then: DLSS (separate release, after Reverse-Z confirmed),
   Shadow Limit Fix, roadmap step 5.

- 0.10.0 Volumetric Lighting: untested; flicker cause still unproven (ER passes ruled out by user toggles). Not
  ported: Custom sizes, weather-transition brightness correction, dynamic-resolution blur bounds. Check log lines
  "[VolumetricLighting] hooks installed", "... replica ready" (x4), "raymarch loop patch applied".

## Known gaps
- 0.9.2 user video 08-36-19: single-frame light specks on sunlit foliage; suspect ER contact shadows (per-frame jittered
  binary march, ERAOResolveCS.hlsl, no temporal filter). Awaiting toggle test.
- HiZ Occlusion did not install in the user session 08:30 (RegisterObject call site already redirected by another
  trampoline); HiZ off until chained.
- 0.8.7 terrain ports untested. Terrain Blending: off under Reverse-Z; LiteShaders compute passes reading the
  z-prepass copy see the R32F blended depth through `unorm` declarations in a few CS files (SSS raymarch) - works on
  current drivers, debug-layer warning; vanilla terrain shader (still compiling) draws the deferred pass with its own
  alpha for a few frames. Landscape Seams needs True PBR's hooks (TruePBR failed = no seams). Terrain Helper without
  True PBR's hooks does nothing. Horizon Fix: no band hiding (no Exponential Height Fog in LiteShaders).
- 0.7.0 untested in game. Reverse-Z off by default: draws that bypass SetDirtyStates and vanilla ImageSpace constants
  derived from the reversed camera are unverified; vanilla fallbacks of still-compiling replicas get wrong depth for
  a few frames (sky hidden instead). HiZ: 1-3 frame pop-in when occluders move; NiAVObject flag bit 30 assumed free.
  Grass: no mesh LOD (PBR grass 0.9.1, collision 0.8.4); vanilla grass permutation that cannot be replaced (not a compile
  failure) would draw without per-group fade while the patch is on.
- Wilderness lag with replacement + post off = load order draw calls; the user's Bottled speed is mostly DLSS Balanced.
- Distant LOD flicker = vanilla 24-bit depth z-fighting (terrain LOD vs object LOD + TAA jitter); Reverse-Z fixes it.
- 0.6.0 untested in game. Untuned: rig brightness, AO strength, contact-shadow noise (no denoise; relies on TAA).
  Lighting shaders heavier (3 extra light evaluations) - first shader-cache build slower.
- ER fog: off by default; water keeps vanilla fog; ER Atmosphere must be turned off by hand; depends on the SSGI
  BlendedDecals call-site hook and on ISSAOComposite running after it (unverified in game).
- LLF: vanilla fallback draws (compiling/failed permutations) get no global point lights (= CS); lists persist until
  cell reload after turning LLF off; iMagicLightMaxCount not restored when LLF off.
- User's Settings.json has CS SSGI + contact shadows on: they now show Inactive while ER AO/shadows run.
- Visual result of the fog fix and contact shadows not yet reported by the user (log shows both active).
- World map flicker (dark brown top-down frames, irregular) - suspect Skylighting occlusion pass in the map; untriaged.
- LL: the volumetric-lighting composite colour is converted only while the Volumetric Lighting feature runs (0.10.0).
- Skylighting: no shadow-cascade visibility (foliage keeps vanilla shadows); SetViewFrustum site checked for E8 only.
- IBL: sky only (no Dynamic Cubemaps env, no static DDS).
- SSGI: one frame late (ghosting on fast cuts), radiance includes specular/fog, no multi-bounce AO term.
- Contact shadows: no dynamic resolution; distant trees / grass use CS's forward code without a depth-match test.
- Posing as CS (0.5.1): PGLite's complexmaterial patcher is on, but the replica never defines EXTENDED_MATERIALS, so
  Complex Material meshes draw as plain env-map meshes (turn it off in PGLite or port Extended Materials). RELight may
  treat lights as ISL (we have no ISL). Theo's Render Pipeline and GPU SMP Physics hook/call real CS: keep them off.
- True PBR: PBR grass untested (0.9.1); no local-map PBR, no editors; untested in game.
- No full ImageSpace replacement; no SE/AE 1.6 replacement.

## Build / run
```
xmake f -p windows -a x64 -m releasedbg -y
xmake -y                                   # -> dist/LiteShaders (mod folder)
python -I tools/compile_test.py            # offline HLSL check (844 cases)
python -I tools/sync_cs_shaders.py         # refresh replica HLSL + re-apply tools/patches
python -I tools/snapshot_release.py        # releases/<CURRENT.txt>/
python -I tools/package_release.py         # releases/<ver>/LiteShaders-<ver>.zip + -symbols.zip
```

## Paths
- Log: `Documents\My Games\Skyrim Special Edition\SKSE\LiteShaders.log` (menu "Debug log" for verbose)
- Settings: `Data\SKSE\Plugins\LiteShaders\Settings.json`; ImGui layout `Data\SKSE\Plugins\LiteShaders\imgui.ini`
- Shader cache: `Data\ShaderCache\LiteShaders\` (safe to delete)
