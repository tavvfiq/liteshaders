# STATE — LiteShaders

Recovery note: read this first after a lost session. Version history and per-version test steps live in
CHANGELOG.txt; reasons in DECISIONS.md; build/tool evidence in VALIDATION.md. This file holds only what is true now.

**Goal:** personal, simpler Community-Shaders-style framework (SKSE, CommonLibSSE-NG, xmake) + Elden Ring features.

**Version:** 0.33.1 (CURRENT.txt). Snow Cover on grass-system pebbles / non-PBR grass (untested in game). Parent 0.33.0: ER GI bounce moved into the deferred composite (once per pixel; SSGI replaces it where it has light; untested in game). Parent 0.32.9: Solid grass objects skip the ER grass root darkening (confirmed in game). 0.32.7: solid objects' skylighting sample lifted (confirmed in game). 0.32.8: ER GI sun bounce 15-35x too dark fixed (hemisphere estimator; checked in game, near physical). 0.32.9: Sun bounce default 2.0 (user pick). `grass` query on top of 0.32.3. Terrain LOD blend faded near the camera (fix untested in game) on top of 0.32.2. `gi dump` query (ground colour map) on top of 0.32.1. ER Reflections no longer mirrors rough skin (in-game A/B found it; fix untested in game) on top of 0.32.0. ER GI Volume phase 2 (ground colour from the screen, particles / effects read GI; off by default, untested in game) on top of 0.31.2. FG cap on shown frames + Output pace on top of 0.31.0 Terrain Shadows (see CHANGELOG). Review round E (LIGHT-1) on top of 0.30.9 (see CHANGELOG). Review round D (FX-2, ER-6) on top of 0.30.8 (see CHANGELOG). Review batch C on top of 0.30.7 (see CHANGELOG). Review batch A + ISWaterBlend replica on top of 0.30.6 (see CHANGELOG). Water tiles from the main camera (downview water fix) on top of 0.30.5. Six review fixes on top of 0.30.4 (see CHANGELOG). NVIDIA Frame Generation (DLSS Phase 3: D3D12 proxy + Streamline DLSS-G, off by
default, untested in game; branch dlss-phase3; 0.30.1 = whole-branch review fixes). Parent 0.29.1 (DLSS Phase 1: DLAA + Reflex, runs in game, user: "works
fine"; motion-vector view confirmed). Parent 0.28.2 (ER GI Volume: runs in game since the path fix; one room-box
mismatch warning; look / cost unchecked). 0.27.7 (CS contact shadows removed) and 0.27.5 (water history RGBA16F) are
untested in game.

**Last known good:**
- Whole build, user-confirmed: `releases/0.15.0/` (deferred main path, 2026-12-03). Oldest snapshot kept is 0.13.0;
  the earlier rollback (`releases/0.4.2/`) no longer exists.
- Ran in game later, specific fixes user-confirmed 2026-12-03/04: 0.21.1 (outdoor deferred lights), 0.22.0 (LLF
  contact shadows), 0.23.2/0.23.3 (first-person arms, grass), 0.24.0 (debug query channel), 0.24.7 (hands),
  0.24.9 (local-shadow flicker gone), ER AO + ER contact shadows (2026-12-04). Not a whole-build confirmation.
- Untested in game: most features added since 0.6.0 (see CHANGELOG "untested"); 0.25.1 removed the 0.23.x
  first-person Reverse-Z workarounds (hands need a re-check).

**User setup:** AE 1.7.104 (Grass replacement needs 1.7.99+). Second modlist `D:\Modlists\The Last Prophet` is built
for CS True PBR (30 mods with textures\pbr, PBR Landscapes of Vyn).

## Open bugs
- Hang 2026-12-05 on 0.30.7: Havok broadphase spin (3 hkCpuJobThreadPool workers, main waits via FSMP hook). Not
  LiteShaders code; delegated. docs/HANG-2026-12-05-havok-broadphase.md.
None known. Closed 2026-12-05 (user, on 0.30.6: no longer seen in game): watery grey layer flipping with camera
movement (likely the first-draw-camera water tiles fixed in 0.30.6), ER fog distant-ridge flicker (ER-1, 0.30.5),
world-map flicker + Tab, grey-green faces, terrain holes, hang ~1 s after load with a cold cache. Remaining review
findings (37, Medium / Low, none tied to a seen bug): docs/REVIEW-2026-12-05-features.md.

## Next step
- 0.33.1 in game (untested): same snowy spot; pebbles and grass blades show snow like the rocks beside them.
- 0.33.0 in game (untested): GI debug view "GI only" unchanged; strength 0 / 2 A/B on shadowed walls at the
  Vyn sun spot (bounce visible, no doubling with SSGI on); perf "Deferred composite" vs 0.19-0.23 ms and frame
  time in a grass field; torch interior: bounce on walls next to the torch. Rollback: releases/0.32.9.
- 0.32.3 terrain fix (untested): where the grid has not re-centred yet the cell next to the player must show its
  gravel / grass, not flat dark colour; distant terrain edge (1-2 cells out) may show a texture seam when off-centre.
- Dark pebbles (2026-12-06): grass-system objects lit as thin blades (RunGrass non-PBR path: grassOpacity 0.5 from
  SSS amount 1, canopy occlusion 0.5). User chose: detect solid objects (low, wide meshes) and light them as solid.
  0.32.5 edited dead code (technique 2 = LS_ER_GRASS_LIGHT path); 0.32.6 fixes that path. Confirmed in game.
- 0.32.1 skin fix (untested): restart, face close-up outdoors; the hard-edged grey patches on face / neck / chest
  should be gone with ER Reflections on; wet stone / metal should still reflect.
- 0.32.0 in game 2026-12-05 (interior, 35 LLF lights): ER GI point bounce +4% frame / +6.5% walls, warm and smooth,
  GI-only view plausible, no grid; inject 0.12 ms GPU (overlay). Ground colour and particle cost still untested.
- 0.32.0 ER GI phase 2 (untested; GI v1 look / cost also still unchecked): enable ER GI Volume; outdoors midday on
  grass, debug view "Sun only", toggle "Ground colour from the screen" (expect green vs grey bounce; gi query line
  "ground colour map: filling"); torch-lit inn with smoke / dust, GI on vs off; perf overlay "ER GI Volume", "ER GI
  ground colour" and the frame time in dense smoke (review: ApplyOmni 24-48 Loads per particle pixel; if costly, nearest
  tap or VS evaluation). Deferred minors: NaN-unsafe seen test (ERGIGroundCS), uvDR bounds under engine dynres, R2 jitter
  float precision after ~2^22 frames, deferred lit Effect pixels counted as ground albedo, map held (not constant) with
  Deferred off (doc updated), ground gather counted inside "Deferred composite"; groundCS compile failure fails all of GI.
- 0.31.2 FG cap: user-confirmed in game 2026-12-05 ("no microstutter even with full refresh"); ~62 game FPS from frame
  tokens (was capped at 38.5). Not re-captured with PresentMon; Half refresh not re-tested. 3x / 4x untested.
- 0.31.1 FG Output pace (untested): set Half refresh, fg query shows "real-frame cap 27778 us" on 144 Hz 2x; PresentMon
  capture (scratchpad presentmon\PresentMon-2.6.1-x64.exe, elevated, --process_name SkyrimSE.exe --timed 30) should show
  ~all display intervals at 13.9 ms. Baseline (Full refresh): 1/2/3-refresh mix 24/66/9 %.
- 0.31.0 Terrain Shadows: runs in game (2026-12-05, Vyn: 5 heightmaps active, map 3936x5728 loaded, "running", no
  errors); visual check pending (user: later). No Tamriel heightmap is active (14 in disabled "Bottled Shaders V2").
  Test: clear weather, sunset, high ground, fixed camera, on/off screenshots; or add a `terrain` query that dumps the
  shadow-height map. A town / fog A/B was inconclusive.
- 0.30.10 in game (untested): normal load (HiZ / LLF / SSGI / Skylighting / IBL status "running", nothing stuck on
  "compiling"); cold cache: delete Data\ShaderCache\LiteShaders (in the MO2 overwrite / mod that holds it), start, load a
  save: no ~1 s freeze after the loading screen. Review findings are all handled after this round (deferred minors in
  VALIDATION.md).
- 0.30.9 confirmed in game (user, 2026-12-05: map open / close, load; log shows the expected order); was: log line "[ERVolumetricFog] ISSAOComposite draws after the fog call site" (a warning
  instead means the other order: report it); open / close the world map with ER fog on (no fog flash); first seconds
  after loading a save (no black reflections / water). Then: LIGHT-1.
- 0.30.8 confirmed in game (user, 2026-12-05); was: exterior day / night with sun and moons (no sun-disc or moon change; LLF contact
  shadows / hair shadows after the sky look right); toggle Terrain Blending off and on (land fade comes back, log
  "bEnableLandFade restored"); several define-changing toggles in a row (no growth, no crash); HiZ occlusion with
  Reverse-Z (no vanishing objects). Then: FX-2 + ER-6 round, LIGHT-1 last.
- 0.30.7 confirmed in game (user, 2026-12-05); was: log line "[ImageSpace] ISWaterBlend...: replica pixel shader active"; shorelines / moving
  water while turning (no dark fringes, no ghost trails); 1st / 3rd person toggle and kill cams (no TAA ghost frame).
0. 0.30.5 review fixes (untested in game): Terrain Blending prepass draws halved, Settings.json type-safe load, ER
   Atmosphere / Light Shafts sky threshold, Reverse-Z contact shadows on deferred lights, ER fog main camera (watch
   the distant-ridge flicker in third person), shader cache pruned at start (log "shader cache: removed ...").
1. Frame generation 2x works in game on 0.30.4 (2026-12-05, user: smooth, no input lag felt, no HUD smear; 0 SL errors).
   Remaining checks: 3x / 4x / Dynamic, inventory / map / loading / fast travel, VRAM warning, Steam overlay (below).
   History: frame generation did NOT run in 0.30.1 (log 2026-12-05 06:24: state stuck at "needs ER Temporal AA or DLSS" with
   ER TAA + DLSS on). Install `releases/0.30.2/`, enable 2x, load a save, walk 10 s, then send the log lines
   `[FrameGeneration] inputs not captured: ...` (or DebugQuery `fg`, line "capture:"). That names the failing step.
   Then continue with the checks below. Install `releases/0.30.2/` (no replaced shader changed; no shader-cache rebuild). Frame generation checks (plan
   Task 9), menu Post-processing > NVIDIA Frame Generation (needs ER Temporal AA or NVIDIA DLSS on), enable, restart:
   a. Log: `[FrameGeneration] Streamline loaded`, `D3D11CreateDeviceAndSwapChain hooked (previous target in <module>)`,
      `frame generation proxy active: WxH ...`, shared texture sizes, `DLSS-G state: status 0x0`, `[Reflex] Streamline
      backend`; no refused-IID spam. Menu: offered modes, Dynamic present or not. Debug query `fg`.
   b. Grass: DLSS menu debug view "Motion vectors" while wind moves grass (colour on blades = ok).
   c. Debug query `fg dump` in a lit exterior with the HUD up: `LiteShaders_dumps/fg_hudless.dds` tonemapped and
      sharpened like the screen, with no HUD / compass / crosshair.
   d. 2x / 3x / 4x / Dynamic: menu "Frames shown per game frame" 2 / 3 / 4 / varies; no tearing; HUD clean.
   e. Inventory, map, console, loading screen, fast travel: no warped frames entering / leaving, no hitch on close.
   f. Fast camera turns, FG off vs 2x: memory line, over-budget warning, stutter felt; Off frees memory (restart
      removes the proxy).
   g. Steam overlay and ShadowPlay still work (or note which does not).
   Not yet done from 0.29.1: ghosting A/B, camera-pan smear check, perf-overlay DLSS ms. Results decide fixes and
   the Phase 2 (upscaling) plan. If the game fails to start with frame generation on: delete the
   "FrameGeneration" entry in `Data\SKSE\Plugins\LiteShaders\Settings.json` (or set its enabled false) and report
   the log.
2. ER GI Volume (menu Lighting > Elden Ring GI Volume, enable; needs Light Limit Fix, sun bounce also Skylighting):
   debug view "GI only" in a torch-lit inn, a dungeon with rooms (no bounce behind a wall), Vyn at midday (shaded side
   of a house), carry a torch (bounce follows), walk 1000 units (no pop); perf overlay "ER GI Volume" <= 0.5 ms.
   Log: `[ERGIVolume]` lines (setup, volumes created, room box warning). Debug query `gi` prints the state: in a
   static torch-lit inn "moving injected" should be ~0 (0.28.1 flicker fix); otherwise placed torches count as moving.
   PS cost is not in the "ER GI Volume" scope: A/B total frame time with the feature on / off.
3. Check the riverbank water / grey layer (0.27.5 fix) and first-person hands (0.25.1).
4. Then performance: measure per-cascade cost, INI fShadowDistance 5000 after restart.

## Known gaps
- 0.10.0 Volumetric Lighting: untested; flicker cause still unproven (ER passes ruled out by user toggles). Not
  ported: Custom sizes, weather-transition brightness correction, dynamic-resolution blur bounds. Check log lines
  "[VolumetricLighting] hooks installed", "... replica ready" (x4), "raymarch loop patch applied".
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
  BlendedDecals call-site hook and on ISSAOComposite running after it (confirmed in game 0.30.9: "ISSAOComposite draws after the fog call site").
- LLF: vanilla fallback draws (compiling/failed permutations) get no global point lights (= CS); lists persist until
  cell reload after turning LLF off; iMagicLightMaxCount not restored when LLF off.
- User's Settings.json has CS SSGI on: it shows Inactive while ER AO runs (its ScreenSpaceShadows entry is ignored
  since 0.27.7).
- Visual result of the fog fix and contact shadows not yet reported by the user (log shows both active).
- World map flicker (dark brown top-down frames, irregular) - suspect Skylighting occlusion pass in the map; untriaged.
- LL: the volumetric-lighting composite colour is converted only while the Volumetric Lighting feature runs (0.10.0).
- Skylighting: no shadow-cascade visibility (foliage keeps vanilla shadows); SetViewFrustum site checked for E8 only.
- IBL: sky only (no Dynamic Cubemaps env, no static DDS).
- SSGI: one frame late (ghosting on fast cuts), radiance includes specular/fog, no multi-bounce AO term.
- Contact shadows: ER only since 0.27.7 (Lighting + RunGrass); distant trees get none.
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
