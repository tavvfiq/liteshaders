# STATE — LiteShaders

Recovery note: read this first after a lost session. Version history and per-version test steps live in
CHANGELOG.txt; reasons in DECISIONS.md; build/tool evidence in VALIDATION.md. This file holds only what is true now.

**Goal:** personal, simpler Community-Shaders-style framework (SKSE, CommonLibSSE-NG, xmake) + Elden Ring features.

**Version:** 0.29.1 (CURRENT.txt). NVIDIA DLSS Phase 1: DLAA via NGX + NVAPI Reflex + review fixes (off by default,
merged to master; runs in game: NGX + DLAA + Reflex start clean, user reports higher FPS; image checks pending). Parent 0.28.2 (ER GI Volume: runs in game since the path fix; one room-box mismatch warning; look / cost unchecked). Parent 0.27.7 (CS contact shadows removed) and 0.27.5 (water history RGBA16F) are untested in game.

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
- Watery grey layer over the ground that flips on camera movement (paused by the user 2026-12-04). Engine Water draws
  write 0-9 px in 18 recorded frames; 6/10 captured frames show the layer. 0.27.5 targets the related water sheet
  (kWATER_1/2 RGBA16F). If still present: per-feature A/B while turning with no-recompile toggles (ERTemporalAA,
  ERReflections, ERAtmosphere, Deferred, DeferredLights, VolumetricLighting, HiZOcclusion, ERLightShafts); also
  0.27.2 sun-shadow fixes and fShadowDistance 8000.
- ER fog distant-ridge flicker in third person (video 17-26-57; 0.11.6 / 0.11.7 did not fix; deferred 2026-12-02).
- World-map flicker + Tab (untriaged).
- Grey-green faces (needs A/B).
- Terrain holes (video 03-34-31, draw count drops; toggle tests pending).
- Intermittent hang ~1 s after load with a cold shader cache (0.10.6, Sky Sync on); on recurrence take a Task Manager
  dump (cdb available).

## Next step
1. Install `releases/0.29.1/` (no shader-cache rebuild needed for 0.29.x; 0.28.x changed Lighting / RunGrass, so
   delete `ShaderCache\LiteShaders\` if coming from 0.27.x). DLSS Phase 1 checks (plan Task 9), menu
   Post-processing > NVIDIA DLSS, enable:
   a. Log: `[DLSS] NVIDIA adapter`, `[DLSS] NGX ready`, `[DLSS] loaded ...\Shaders\LiteShaders\NVIDIA\nvngx_dlss.dll`
      (a warning means another mod's nvngx_dlss.dll in the Skyrim folder won), `[DLSS] DLAA WxH ...`; a menu status
      "waiting: ..." names what blocks the ER TAA plumbing,
      `[Reflex] NVAPI ready ... G-SYNC <state>`, `[Reflex] mode on`; no `[error]`. Debug query `dlss`.
   b. Debug view "Motion vectors": third person, run and swing a weapon (character + blade coloured, still background
      black), grass shows wind motion. Pan the camera with the view off: trails / smear = wrong jitter or MV sign
      (DECISIONS 79), report it.
   c. Ghosting A/B on the two user cases (character swing, running through grass): DLSS vs ER TAA vs Bottled DLAA.
   d. Perf overlay: "DLSS" GPU ms (spike: ~0.7 ms at 1080p), VRAM line with DLSS off / on.
   e. Reflex on vs off at the same FPS: feel, no stutter.
   Results decide the Phase 2 (upscaling) plan.
2. ER GI Volume (menu Lighting > Elden Ring GI Volume, enable; needs Light Limit Fix, sun bounce also Skylighting):
   debug view "GI only" in a torch-lit inn, a dungeon with rooms (no bounce behind a wall), Vyn at midday (shaded side
   of a house), carry a torch (bounce follows), walk 1000 units (no pop); perf overlay "ER GI Volume" <= 0.5 ms.
   Log: `[ERGIVolume]` lines (setup, volumes created, room box warning). Debug query `gi` prints the state: in a
   static torch-lit inn "moving injected" should be ~0 (0.28.1 flicker fix); otherwise placed torches count as moving.
   PS cost is not in the "ER GI Volume" scope: A/B total frame time with the feature on / off.
3. Check the riverbank water / grey layer (0.27.5 fix) and first-person hands (0.25.1).
4. Then performance: measure per-cascade cost, A/B Shadow Cascade Cadence, INI fShadowDistance 5000 after restart.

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
  BlendedDecals call-site hook and on ISSAOComposite running after it (unverified in game).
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
