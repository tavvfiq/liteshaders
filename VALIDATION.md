# Validation — 0.3.0 (older sections below kept)

Evidence level: **tool-validated** (build + offline shader compile + two static reviews). NOT runtime-verified in game.

| Check | Command | Result |
|---|---|---|
| Clean rebuild (MSVC 14.44, releasedbg, SE+AE) | `xmake -r -y LiteShaders` | build ok; 0 warnings/errors in src/ |
| Exports | `dumpbin /exports CommunityShaders.dll` | SKSEPlugin_Load, SKSEPlugin_Query, SKSEPlugin_Version |
| Replica + LiteShaders HLSL | `python -I tools/compile_test.py` (fxc 10.0.26100, /O3) | 202/202 passed (all 8 replaced classes, ER passes, LS_ER_* variants) |
| Patch round-trip | `python -I tools/sync_cs_shaders.py` then cmp vs edited files | "patched 10-er-materials.patch"; Lighting.hlsl / LightingEval.hlsli / RunGrass.hlsl byte-identical |
| Patch off-path | review 2: diff vs bottled-shaders | only #if LS_ER_* additions; pristine behaviour with features off |
| Static review 1 (core) | subagent vs CS source | 17 findings; 14 fixed, rest deferred (listed in CHANGELOG/STATE) |
| Static review 2 (classes, ER, new hooks) | subagent vs CS source | 15 findings; all fixed except #12 (PS t17 per-draw rebind, latent) and #14 (sampling density) |

Hook sites / IDs (from D:\Modding\bottled-shaders @ 61f728aab5a7):
- InitD3D call 75595/77226 +0x50/+0x2BC; PollInputDevices call 67315/68617 +0x7B; BeginTechnique 101341/108328
  (+0xC3/0xD5 set VS, +0xD7/0xEB set PS); SetDirtyStates 75580/77386; Renderer::ResetState 75570/77371;
  ISHDR call 99023/105674 +0x1EA/+0x178 (SE +0x230); Main::Render 35560/36559 RenderWorld +0x831/0x841/0x85E,
  FirstPerson +0x944/0x954/0x971; BSLightingShader/BSSkyShader SetupGeometry vfunc 6; Lighting defines fn 101631/108698;
  render-space patch 100565/107300 +0x71 (AE: 41 83 E7 01->00, verified 41 83 E7 before write); PerFrame CB 524768/411384;
  camera near/far 517032/403540 +0x40/+0x44; context Map/Unmap vtable 14/15; swap chain Present 8 / ResizeBuffers 13.
- Call sites are checked for E8 before patching; failures log and skip.

Not verified: anything in game; replica visual parity; ER look/tuning; AE 1.7.104 render-space byte value
(checked at runtime, refuses if unexpected); interaction with ENB/ReShade/other renderer mods.

## Packaging (2026-11-30)
- `python -I tools/package_release.py` -> `releases/0.2.0/LiteShaders-0.2.0.zip` (353 files, root SKSE/ + Shaders/)
  sha256 1acf89bf80ace06b3808a16d4d9839ee13b60cb0e4cff0873592351730c945a4;
  `LiteShaders-0.2.0-symbols.zip` (pdb only) sha256 51cb9e1eb0ef92b9781cf5b91bf642f378d1148a597dac8670b13b8fc20b387c.
- Read-back CRC ok; extracted DLL sha256 = build 2225a615...; validate_release_tree.py on extracted archive: PASS.

## 0.10.6 (2026-12-02)
- Source read: Bottled src/Features/SkySync.{h,cpp} (1344 lines), Hooks.cpp:414-433 (Sky_UpdateColors order), Utils/Moon.h,
  Utils/Climate.h. workingLightColors is only assigned by PhysicalSky.cpp:1795-1932, so Bottled SetLighting always takes
  the ClearSunlightColor branch without Physical Sky: no colour override to port; skyColor[kSunlight] stays the vanilla
  sRGB value LiteShaders' Linear Lighting converts downstream (no double conversion).
- Profile INIs (TLP Default): no fSunShadowUpdateTime / fSunUpdateThreshold (vanilla values apply).
- `xmake -y`: build ok, 0 warnings (0.10.6). No shader change.
- Not verified: Sky::Update prologue on 1.7.104 (detour by address library; a leading E9 is logged as another hook).
- Untested in game.

## 0.10.5 (2026-12-02)
- Evidence: user log 11:41-11:42: "compiled on the render thread (10002 ms, still compiling)", then 962 / 4391 / 4996 /
  6951 ms. Video 11-37-57 frames 22 vs 24: overlay identical except "cubemap: ... faces 10" (dark) / "faces 04" (bright).
- xmake build ok, 0 warnings. No shader change.
- USER-CONFIRMED 2026-12-02: "YES THATS FIXES IT".

## 0.11.0 (2026-12-02)
- ER AA design evidence: D:\Modding\eldenring-shaders\gxposteffect.shaderbnd.dcx: FXAA, FXAA3, FXAA3HQ, DLAA (single
  SourceTex, no history); no DLSS / FSR / TAA resolve. User INI: bUseTAA=0, bFXAAEnabled=0.
- compile_test --only ERAntiAliasing: pass (ps_5_0). xmake build ok, 0 warnings.
- Untested in game.

## 0.10.12 (2026-12-02)
- Evidence: 0.10.11 log 14:24, 300 "[LinearLighting] sun jump" lines: inputs constant, written value alternates
  1.1787 / 0.5611; 0.2126*0.605+0.7152*0.529+0.0722*0.528 = 0.545 x 2.162 = 1.178 (sRGB) and the sRGB->linear luminance
  0.259 x 2.162 = 0.560. Only branch that returns the colour unconverted: LightColor -> LLFIsLinearLight. Bottled
  LinearLighting.cpp LightColorToWorking: netimmerse_cast<RE::NiPointLight*> before RuntimeLightDataExt::Get.
- xmake build ok, 0 warnings. No shader change.

## 0.10.4 (2026-12-02)
- Evidence: video 11-24-23 (414 frames): mean luma 149 steady / 160-180 pulsing, period ~35 capture frames; diff of
  frames 48 vs 64: radial glare rings centred on the sun, +22 mean. Sky.hlsl = Bottled (no diff); cause specific to the
  bound-projection test with the engine camera alternation (0.8.6 probe: 9 uploads, 2 cameras per world pass).
- Not proven per frame (no glare probe). compile_test --only Sky 98/98; xmake build ok.

## 0.10.3 (2026-12-02)
- Evidence: user log 0.10.2 "cannot open Data\Shaders\..." for all replicas; unzip -l: 0.9.9 / 0.10.0 = SKSE + 380 Shaders/,
  0.10.1 / 0.10.2 = shader files at the archive root. dist rebuilt: SKSE/Plugins/{CommunityShaders.dll,.pdb,
  LiteShaders/FogVolumes/Example.json}, Shaders/... (384 files).
- Gate hole: validate_release_tree PASSed the flattened tree (it does not check the Shaders\ root). New check below.

## 0.10.2 (2026-12-02)
- ER Reflections: PS t0 scene copy, t1 kNORMAL_TAAMASK_SSRMASK (or _SWAP, whichever is bound as RT2), t2 engine
  reflection cube, t17 depth, b0 own CB, b4-b6/b12/b13 via BindForPost (main-camera snapshot). Normal decode derived
  from the replica encode (Lighting.hlsl:4032-4040): n.xy = f * sqrt(1 - |f|^2/4), n.z = |f|^2/2 - 1, f = 4(e - 0.5).
- Not proven: that RT2 holds the opaque normals at BlendedDecals in the user's setup, and the cube orientation
  (world axes, as Water.hlsl samples it). Off by default.
- `python -I tools/compile_test.py`: 4326/4326. `xmake -y`: build ok, 0 warnings (clean dist rebuild).
- snapshot 384 files; validate_release_tree PASS. LiteShaders-0.10.2.zip sha256
  96c2c0b6b443998fa1d02500460f2ab0c551c3e492a0ea07f7f58ad56a896621; symbols a64540502707dbbeaa05ad35b850a72184542f56683f6448b82c205038af2a52.
- Untested in game.

## 0.10.1 (2026-12-02)
- ER local fog volumes: inject CS t3 StructuredBuffer (64 B x 32), ERFogCB 10 x float4 (C++ static_assert). t3 is free in
  the inject pass (t0 none, t1 shadow map, t2 history, t98 light data).
- Auto matching uses model paths only (no FormIDs / EditorIDs listed); Example.json ships with an empty "volumes"
  array and placeholder IDs under "_examples" (parsed with python json: valid).
- Packaging fix: xmake.lua after_build copied package/* AFTER the DLL; with package/SKSE (new FogVolumes folder) the
  copy replaced dist/SKSE and dropped CommunityShaders.dll (snapshot refused). Order swapped; dist rebuilt clean.
- `python -I tools/compile_test.py`: 4325/4325. `xmake -y`: build ok, 0 warnings.
- snapshot 383 files; validate_release_tree PASS. LiteShaders-0.10.1.zip sha256
  e545b8a04bccb75fa40217781a5dd141d239606abafb88ee6590437561332fa6; symbols 62f8abfef2b8e31e8ade20523ae19a933b71bea8817148ca77819b52a5ac6961.
- Untested in game.

## 0.10.0 (2026-12-02)
- Patch-site bytes read from the user's AE 1.7.104 SkyrimSE.exe (read-only) through versionlib-1-7-104-0.bin (format 5,
  dense; scratch addrlib.py): 107023+0x406 = FF 50 10 (call [rax+10h], BSComputeShader::Dispatch), 107023+0x4A9 =
  0F 82 F3 FE FF FF (jb loop), 77329 entry 48 89 5C 24 08 ... (detourable), 26233 entry 40 53 48 83 EC 70 ...
  The DLL checks FF 50 10 / 0F 82 before writing and aborts the feature otherwise.
- fxc bindings: Generate CS t0-t3, u0, b0 (engine), b5, b6; Blur CS t0-t1, u0, b1 (VLData, this feature), b5. No clash
  with LiteShaders slots. FeatureData.volumetricLightingSettings offset 2320 (16 B), added to the compile_test guard.
- Shaders: the 7 Bottled VL files were already byte-identical in package/Shaders (CS_SOURCE sync); no shader edits.
- `python -I tools/compile_test.py`: 4325/4325 (adds 4 CS + 8 PS VL cases). `xmake -y`: build ok, 0 warnings.
- snapshot 382 files; validate_release_tree PASS. LiteShaders-0.10.0.zip sha256
  cd76b787a43283021ac72f0393774bd9b9c8b2ee6b8b51bd2eb6baef5e73eaa3; symbols 6b0cfc5c5faca82e2cb352c87bbe21ce840b6e6a7a7509df6de03cf7aba59d5c.
- Untested in game; flicker fix unproven.

## 0.9.9 (2026-12-02)
- User: 0.9.8 still flickers (shadow-capture reuse not the cause, or not the only one).
- `xmake -y`: build ok, 0 warnings. No shader change. Diagnostic release.

## 0.9.8 (2026-12-02)
- Evidence: video 10-21-31 (521 frames): per-frame mean luma (overlay masked) stable, then bursts alternating
  ~93/105 and ~107/120; sky, mid and ground move together; least squares bright = 0.886 x dark + 20.4. Overlay:
  ER Atmosphere standing down (ER fog runs). ShadowCapture.cpp valid only when captured this frame; sole consumer
  ERVolumetricFog.cpp:399 (shadowsOn). Bottled Deferred capture is never invalidated.
- Not proven: that shadowsOn actually flipped in those frames (no per-frame log). 0.9.7 terrain fix user-confirmed.
- `xmake -y`: build ok, 0 warnings (0.9.8). No shader change.
- Untested in game.

## 0.9.7 (2026-12-02)
- Evidence: user: black quads follow which cell the player stands in. 0.9.6 log: no "terrain probe" / seams warnings;
  PBR terrain PS compiled only for technique 0x08 (08000009, 08010009, 08000029, 08010029); every log since 0.8.x has
  technique-0x10 PS only as non-PBR (10000001, 10100001) = Eye. LiteShaders TruePBR.cpp:44 MTLandLODBlend = 16 vs
  Bottled src/ShaderCache.h:684 MTLandLODBlend = 19 (TreeAnim 11 vs 12).
- `xmake -y`: build ok, 0 warnings (0.9.7).
- Untested in game.

## 0.9.6 (2026-12-02)
- Evidence: user 0.9.5 screenshot: one terrain quad black (fog only) with objects on it, correct after a while; log
  09:58 "shader Lighting PS 08000009 / 08010009 / 08000029 / 08010029: compiled on the render thread (2-5 ms, ready)"
  -> not the compile. No static difference found vs Bottled in seams Bind, TruePBR extended binding, TerrainHelper
  binding, quad keys. ExtendedMaterials height blend normalises from the incoming weights (cannot zero them).
- Cause not proven; the two guards cover the zero-weight path, the probe names the alternative (unbound textures).
- `xmake -y`: build ok, 0 warnings (0.9.6). compile_test --only Lighting 1824/1824.
- snapshot 382 files; validate_release_tree PASS. LiteShaders-0.9.6.zip sha256
  a957c590696a8038b63a8db40f19d10614cfd70871c1cfb082dbacdb28b65f45; symbols 82475b3b9f4ca7c65ed683af3a908f960867960855932b63a621f30d38e721ba.
- Untested in game.

## 0.9.5 (2026-12-02)
- Evidence: video 09-42-38 frame 3 s: terrain quad flat grey under NPCs with a straight quad edge to textured ground;
  user: not in Bottled. Shader diff Lighting.hlsl vs Bottled: no LANDSCAPE / LOD_LAND_BLEND difference. GetRenderPasses
  PBR bit logic = Bottled (TruePBR.cpp:384-411 vs Bottled TruePBR.cpp:941-971). Only LiteShaders-specific path: Hooks.cpp
  BeginTechnique returns false for PBR land (tech 8/16) until GetPSObject + GetVS exist; compiled on demand (0.9.4
  precompile covers vanilla-table descriptors only). Bottled Hooks.cpp:115-176 precompiles incl. feature permutations.
- Not proven at runtime: that the skipped quad is the grey one (no per-draw probe). New log lines identify it.
- `xmake -y`: build ok (0.9.5). No shader change; compile_test 4313/4313 (0.9.2) stands.
- snapshot 382 files; validate_release_tree PASS. LiteShaders-0.9.5.zip sha256
  bb95e28cc4b11e3aea8e902cc383b9c5f370d1e65c8220706355690d64c013cf; symbols 95739c05df114886d72e3ae9611f5f76926cb4ba0e38906374b5589a0ced851a.
- Untested in game.

## 0.9.4 (2026-12-02)
- Evidence: user log 08:56-09:05 (0.9.2, after cache wipe): 1478 "ready" lines spread over 9 minutes of play (lazy
  compile). Cache folders (TLP overwrite, read-only): ShaderCache\DDC 13,598 files / 998 MB (Bottled),
  ShaderCache\LiteShaders 1,992 / 75 MB. Bottled src/Hooks.cpp:115-176 BSShader_LoadShaders precompiles both tables.
- `xmake -y`: build ok (0.9.4). No shader change; compile_test 4313/4313 (0.9.2) stands.
- snapshot 382 files; validate_release_tree PASS. LiteShaders-0.9.4.zip sha256
  a7a92f8024a696bd3409b0798a2fa26c83139daa438d87d2bac9485f27ea9792; symbols fd5e8bd87eb6fe0ab61d942410ee1b39282f4afda09e04c97ce91011358415a9.
- Not verified: permutation counts per class, first-run precompile duration, FPS cost while it runs. Untested in game.

## 0.9.3 (2026-12-02)
- Evidence: video 08-36-19 per-pixel single-frame spike map (static-camera frames 200-379): specks only on sunlit
  foliage. User: contact shadows off = still, ER Materials off = still; 0.9.2 purple rocks fixed (user-confirmed).
  TLP profiles/Default/EnderalPrefs.ini: bUseTAA=0, iShadowFilter=3. Per-frame noise consumers: Utility.hlsl:495
  (shadow-mask PCF rotation), Lighting.hlsl:1146, RunGrass.hlsl:647/996/1431, DistantTree.hlsl:260, Effect.hlsl:610.
- `xmake -y`: build ok (0.9.3). No shader change; compile_test 4313/4313 (0.9.2) stands.
- snapshot 382 files; validate_release_tree PASS. LiteShaders-0.9.3.zip sha256
  592ccad5c8b7b9a842af7cc9d29644db28ad794c581c680d2d962ba0ca2545be; symbols 112933277a469795970d47938435c7e8d932360683be857592fd38609a829802.
- Untested in game.

## 0.9.2 (2026-12-02)
- Cause evidence: user 0.9.1 in game: terrain fixed, ground rocks still flat blue-purple, unselectable (grass), fine under
  Bottled. Scan of TLP grass NIFs (scratch grasstex.py): "Rock Grass for ENB Complex Grass SE" rockgrass*.nif ->
  textures\johnskyrim\complexgrass
ocksgrass01.dds; "Tamrielic Grass for ENB Complex Grass" tg_dirt_pebbles.nif.
  Complex atlas decoding exists only under RunGrass GRASS_LIGHTING; LiteShaders non-PBR grass is not GRASS_LIGHTING.
  Log 08:30: no PBR grass permutation compiled (these are not PBR grass).
- `python -I tools/compile_test.py --only RunGrass`: 928/928; full `python -I tools/compile_test.py`: 4313/4313.
- `xmake -y`: build ok, DLL 0.9.2. snapshot 382 files; validate_release_tree PASS.
- LiteShaders-0.9.2.zip sha256 1a61141e6a7166021d71523604af50046f94b3230083b353733c1b13682f80ee (381 files);
  symbols b465b9f59fca46dc7b94b6c14cb00a90f1117473ae0cf3306bd939af451a896d.
- Also seen in the user log (08:30, 0.9.1): `[HiZOcclusion] InstallHooks failed: RegisterObject call site calls something
  else` (destination below the module base = another trampoline); HiZ is disabled in that session. Not addressed here.
- Untested in game.

## 0.9.1 (2026-12-02)
- Scope: True PBR grass port + PBR terrain parity diff. Evidence level: tool-validated only.
- `xmake -y` build ok, 0 warnings; DLL version 0.9.1.
- `python -I tools/compile_test.py`: 4313/4313 passed, FeatureData offset guard passed (new guard: grassLightingSettings @0).
  RunGrass: 928/928 incl. 4 PBR-grass sets (TRUE_PBR GRASS_LIGHTING, + alpha test, + ER grass wind/light, + every feature)
  x LLF / Reverse-Z / Grass Optimizations / Grass Collision / ENABLE_LL. First run: 16 failures, all
  `Skylighting::Sample: no matching 3 parameter function` (RunGrass.hlsl PBR path assumes SKYLIGHTING_SHADOW_VIS);
  fixed by patch 72.
- Hook sites: BSGrassShaderProperty ctor call 15214/15383 + 0x45B/0x4F5/0x4FD (Bottled Hooks.cpp:1379), E8-checked at
  install (abort = PBR grass off, other True PBR hooks kept). Vtables: BSGrassShaderProperty 0x2A (Bottled
  TruePBR.cpp:2004), BSGrassShader 0x2 / 0x4 (TruePBR.cpp:2007-2008), 0x6 (Hooks.cpp:1380); chained with
  GrassCollision (0x2) and Grass Optimizations (0x4, 0x6), each thunk calls the previous owner. The ctor thunk reads the
  caller's stack slot (AE +0x68) only after checking it is committed memory holding a BSLightingShaderProperty vtable.
- Slot audit: PS t2-t6 / s2-s6 and PS b1 are unused by vanilla grass (t0 base, t1 shadow mask, b2 PerGeometry, b11 alpha
  ref); LiteShaders binds t17, t35-t37, t42-t49, t55, t80-t97, t104-t121 (none in t2-t6); Grass Optimizations' t2-t5
  are VS-stage.
- PBR terrain diff vs Bottled (D:\Moddingottled-shaders, same CS replica):
  1. Lighting.hlsl landscape blocks identical: LandBlendParams packoffset c7 (LS 141 = Bottled 141), LandBlendWeights2.w
     (LS 333 = Bottled 333), LOD_LAND_BLEND blend (LS 1906-1944 = Bottled 1890-1928, lodLandBlendFactor LS 1936 /
     Bottled 1920), TRUE_PBR lod-land lighting (LS 3675-3684). Whole-file diff = only LiteShaders patch hunks (IBL
     forward, Skylighting no shadow vis, SSGI / ER rig / ER AO / ER fog includes and calls, SSS forward): none touches
     LANDSCAPE / LOD_LAND_BLEND / LODTexParams.
  2. TESObjectLAND_SetupMaterial (LS TruePBR.cpp:916 vs Bottled TruePBR.cpp:1433): same textures, flags
     (kMultiTextureLandscape / ReceiveShadows / CastShadows / NoLODLandBlend from terrainManager[0x36] / kVertexLighting),
     unk108 = 0 when bEnableLandFade (LS 958 vs Bottled 1480). Differences: property created with
     BSLightingShaderProperty::Create() (LS 929) vs MemoryManager::Allocate + Ctor (Bottled 1448) - same object;
     LS returns false early when loadedData / mesh[0] is null - same result.
  3. BSLightingShader_SetupMaterial MTLand / MTLandLODBlend (LS TruePBR.cpp:982-1067 vs Bottled 1016-1114): same
     textures, PBRFlags, PBRParams, glint params, LODTexParams = {offsetX, offsetY, 1, terrainTexFade} (LS 1066 / Bottled
     1108-1113). LS additionally requires the PBR PS object to be bound (Hooks::PBRTechniqueActive) and the material
     vtable to be the PBR landscape one - fail-safe guards only.
  4. BSLightingShaderMaterialPBRLandscape .h/.cpp: identical apart from accessor renames.
  5. BSLightingShader SetupGeometry (LS TruePBR.cpp:423 vs Bottled 1330): LS toggles AmbientSpecular / AnisoLighting
     only while the PBR object is bound; GetPixelTechnique (LS 443 vs Bottled 1351): LS strips bits 3-5 while PBR cannot
     render - both only matter when PBR is off / compiling.
  6. Hooks.cpp:233: PBR MTLand / MTLandLODBlend draws wait for the replica (draw skipped while compiling) - Bottled
     equivalent (no vanilla PBR permutation, shaderFound = false).
  7. Constant tables: both keep the vanilla VS object current (Bottled Hooks.cpp:997 `*currentVertexShader =
     a_vertexShader`), so LandBlendParams reaches the replica the same way.
  Conclusion: no PBR-terrain code difference explains the pale near-camera ground; the remaining difference is the
  renderer itself (Bottled deferred, LiteShaders forward: the opaque fog is applied by the replica ISSAOComposite from
  depth, Lighting.hlsl:3790 FrameParams test; Bottled's deferred composite instead). Next evidence needed: the user's
  toggles (ER Atmosphere / Linear Lighting / Reverse-Z) at the spot.
- `validate_release_tree.py releases/0.9.1/LiteShaders`: PASS (382 files). Archive sha256 9641d1d72dbc14baede4b0e5688bf908998584e22db0d1cf08c05a45cc2c63cc.
- Not verified: anything in game (PBR grass look, the stack-slot read on AE 1.7.104, bucket PBR draws).
## 0.9.0 (2026-12-02)
- Scope: ER fog completion (water fog, ER Atmosphere hand-off). Evidence level: tool-validated only.
- `xmake -y` build ok, 0 warnings; DLL version resource 0.9.0.
- `python -I tools/compile_test.py`: 4185/4185 passed (112 new Water jobs incl. 7 LS_ER_FOG sets x LLF / Reverse-Z /
  ENABLE_LL), FeatureData offset guard passed.
- Slot audit: Water declares t0-t11 (+ feature includes); PS t42/t43 (ER fog volumes) unused by Water before; bound
  globally by SharedData::Bind. No new binding, hook or b13 field.
- `validate_release_tree.py releases/0.9.0/LiteShaders`: PASS (382 files). Archive sha256
  f8746c98e4296ab6aee20c4b424a03969b629c22b0c3a4fb4c2ce5376c9a684b.
- Not verified: anything in game (water fog match at the shore, hand-off popping).
## 0.2.1 (2026-11-30)
- In-game report on 0.2.0: interior lit surfaces near black, fog/glow/effects visible. Log clean (hooks ok, shaders ready).
- Root cause found by reading Common/ColorManagement.hlsli: light terms * SharedData::linearLightingSettings.*Mult,
  b6 zeroed. fxc /Fc reflection over all 202 permutations: b6 members read = linearLightingSettings (all classes),
  lodBlendingSettings (Lighting, Grass), postProcessingSettings (Effect), enbSettings (Water). Neutral values taken
  from bottled-shaders src/FeatureBuffer.cpp + Features/LinearLighting.cpp, LODBlending.h, PostProcessing.cpp, Effects11.cpp.
- `xmake -r -y`: build ok, no warnings in src/. compile_test 202/202 + b6 offset guard (proved to fail on a wrong offset).
- `releases/0.2.1/LiteShaders-0.2.1.zip` sha256 ef429cb83eb594640d8c5cffefa43cd499a16e2bd67a6409f72825250a544be2
  (DLL 9dff0805b601e26afa2f53e0bb211269514e3e0fc1655cfce36f95fb17c4c927, matches dist); validate_release_tree PASS.
- Runtime: tool-validated only.

## 0.2.2 (2026-11-30)
- 0.2.1 user-tested in game (log: loads clean, no errors; no visual report captured).
- t17 audit: fxc /Fc over all 202 permutations, t17 bound only by Sky PS (IsSun path) and Sky VS (TEX DITHER);
  both covered by BindSunGlareVS per draw. No code change.
- `xmake -r -y`: build ok. compile_test 202/202 + b6 offset guard. sync_cs_shaders round-trip byte-identical.
- `releases/0.2.2/LiteShaders-0.2.2.zip` sha256 5556a965d6964753f30a101bed92ae92f7137315d4adf2de849bdec93e2403b0
  (DLL 1546cfc613b4f2e7d43e32e167a90a04aa3575ce36ba6420aa8d6e7dcb00432e = dist); validate_release_tree PASS.
- Runtime: tool-validated only.

## 0.3.0 (2026-11-30)
- Reviews: Linear Lighting (no crash/hook defects; RenderToUI passthrough, all-classes gate, exposure reset fixed),
  Skylighting/IBL (no crash defects; failure-define clear, hook ordering, dead setting, reflection fallback, PS unbind,
  dead shadow work fixed), SSGI (no crash defects; previous-camera reprojection, IL gain cap, grass vertex AO, SAO
  gating, stale history, lazy compile, guards fixed). Unfixed items recorded in DECISIONS 24-25 and STATE.
- BlendedDecals call site checked offline against installed 1.7.104 SkyrimSE.exe + address library (E8 -> ID 106587).
- `xmake -r -y`: build ok, 0 warnings in src/. compile_test 724/724 (every set with/without ENABLE_LL, SKYLIGHTING,
  IBL, LS_SSGI, all compute shaders) + b6 offset guard (LOD 736, LL 944, PostProcessing 2640, Skylighting 496, IBL 864).
- sync_cs_shaders round-trip byte-identical (patches 10, 20, 21, 22, 30).
- `releases/0.3.0/LiteShaders-0.3.0.zip` sha256 52d7aecae7b9a1574771dcc38e4f91540ef7a7500aa88cb3b32863d715001b1f
  (DLL a18fb62fe193606366bd5f0b1c7ba97a073b2e44a9f8833991c0d701e1e64fa0 = dist, version string present);
  validate_release_tree PASS.
- Runtime: tool-validated only.

## 0.3.1 (2026-12-01)
- Input: user log (Documents/My Games/Skyrim Special Edition/SKSE/LiteShaders.log, 0.3.0): no SSGI error line, no
  `[ScreenSpaceGI] textures` line; UI text gated on `!shadersOk` which is false before the lazy first compile.
- `xmake -r -y` build ok. No HLSL change (compile_test not rerun).
- DLL strings: `0.3.1` x3, `LiteShaders-0.3.1` x1, `0.3.0` x0, new status strings present.
- releases/0.3.1 snapshot 366 files; LiteShaders-0.3.1.zip sha256 c65d7eed6197d93db33616c3915b8651f331d7261e8bf8fc9e18e271f86f161d;
  symbols zip f5952fef8198eefed501f055f34c78a795023834a742f9a7a77dff1a6afdf635. validate_release_tree.py PASS.
- Runtime: untested. If SSGI still does not run, the menu Status line / `[ScreenSpaceGI] status:` log line names the gate.

## 0.4.0 (2026-12-01)
- Evidence for the fog bug: replica Lighting.hlsl skips PS fog unless FrameParams.y&&z (composite applies it);
  CS ISSAOComposite.hlsl:186 converts FogNear/FarColor with SRGBToWorking, vanilla does not; ImageSpace was
  never replaced (DECISIONS 5). Vanilla constant names (FogFarColor, CameraNearFar, EyePosition, Sparkles*,
  APPLY_SAO/APPLY_FOG) found in SkyrimSE.exe strings; vanilla bytecode in shaders011.fxp is stripped (no RDEF),
  so offsets can only be checked at runtime (ImageSpaceShaders Verify).
- Offline replica reflection (fxc /Fc): ISSAOComposite uses b2 PerGeometry c0-c10 (packoffset), b12 PerFrame,
  b5 SharedData; textures t0-t6 only.
- `xmake -r -y` build ok, 0 warnings in src/ (vendored bend_sss_cpu.h C4244 suppressed locally).
- compile_test 780/780 (ISSAOComposite x3, contact-shadow Lighting/RunGrass/DistantTree sets, RaymarchCS x3,
  DenoiseCS x2) + FEATURE_OFFSETS ok. sync_cs_shaders round-trip byte-identical with patch 40.
- Hostile review (subagent): 2 real defects (SSS failure = no sun; t45 use-after-free on resize) + 2 minor
  (InReflection never set; stale near/far) + 1 hardening (ImageSpace re-verify) - all fixed. Verified correct:
  CommonLib layouts (constantTable, psConstantNames 0x150, VertexShader byteCodeSize 0x10 / rawBytecode 0x68),
  OSGN parser, threading, cache invalidation, config migration, RaymarchCB layout, light projection math.
- Runtime: untested. Needs: '[ImageSpace] ... replica pixel shader active' in the log; contact shadow Status
  'running'; whether vanilla ISSAOComposite VS TEXCOORD0 is DRS-scaled (harmless with DRS off).
- releases/0.4.0 snapshot 366 files; LiteShaders-0.4.0.zip sha256 a3754320aa0fb4703360b83ca37dc4457ad50275d39069b498e28e382115ecc9;
  symbols 140e3c7c217244b04b70a64899f2f18ba7d113a0189bac4ea7b3220b05457a54. DLL strings 0.4.0 x3, 0.3.1 x0; zip holds
  ISSAOComposite.hlsl, ScreenSpaceShadows/*, patched Lighting.hlsl (LS_SSS_FORWARD). validate_release_tree.py PASS.

## 0.4.1 (2026-12-01)
- Runtime evidence (0.4.0 log 01:07-01:10): '[ImageSpace] BSImagespaceShaderISSAOCompositeFog / ...SAOFog: replica
  pixel shader active (10 constants + 1 inputs verified)'; '[ScreenSpaceShadows] status: running'; 'vfunc
  BSCubeMapCamera::RenderCubemap hooked'. 18542 '[ScreenSpaceGI] status' lines = the spam fixed here.
- `xmake -r -y` build ok; no HLSL change.

## 0.4.2 (2026-12-01)
- Input: user screenshots 0.4.0 (veil with AE on, 01:13) and AE off (ScreenShot278: grey vanilla-like fog, clear near field).
- compile_test ERTonemap 7/7; `xmake -r -y` build ok, 0 warnings.

## 0.5.0 (2026-12-01)
- Evidence: vanilla GetPixelTechnique (AE 108700) disassembled from SkyrimSE.exe via the versionlib-1-7-104 table:
  clears descriptor bits 3-8 (so the CS TruePbr bit never reaches a vanilla lookup); BeginTechnique (108328) has no
  current-shader caching (both set-shader calls always run). Relocations 411377/411379/411381/411448 resolve.
- `xmake -r -y` build ok, 0 warnings in src/. compile_test 844/844 + FEATURE_OFFSETS (truePBRSettings 1792).
- sync_cs_shaders round-trip byte-identical with patch 50.
- Hostile review (subagent): no crash defects; 2 visual (PBR terrain stale textures when PBR cannot render;
  missing Specular-stripped vanilla base) + 3 minor - all fixed. Verified: constant table vs CS, buffer IDs, VS
  lookup drops bit 3, vfunc 6 chain order, material copies, Last Prophet JSON (199 texture sets) parses like CS.
- releases/0.5.0 snapshot 370 files; LiteShaders-0.5.0.zip sha256 7a942e1e0eff0266b1475cedfd38a816bed4dbfbad5aaa7bda2b04ef19c057c7;
  symbols 3aef84fce6d0627302c3c202ea8bb3e251f25785c4fa8b5a0f7e0337b87b69af. validate_release_tree.py PASS.
- Runtime: untested.

## 0.5.1 (2026-12-01)
- Evidence: PGLite.log (0.5.0 run) "Shader frameworks: Community Shaders no, ENB no" then "PGLite is disabled because
  neither Community Shaders nor ENB is loaded"; PGLite.dll holds UTF-16 "CommunityShaders.dll". Better Deformation,
  RELight, Faster Shadows, Faster Objects, TRP, GPU SMP Physics also reference it (strings scan of mods/*.dll).
- `xmake -r -y` build ok, 0 warnings. Output CommunityShaders.dll: InternalName/ProductName LiteShaders, FileVersion
  0.5.1.0, exports SKSEPlugin_Version/Load/Query present.
- Our replica VS never binds b8 (DetailMaps b8 is PSHADER-only), so Better Deformation's Skinned.hlsli (VS b8) fits: compile_test with it swapped in (scratch copy) 844/844.
- releases/0.5.1 snapshot 370 files; LiteShaders-0.5.1.zip sha256 3294c22af98e259a3083d0425853fb71262d5f1aae63a05a9366e091b12608db
  (SKSE/Plugins holds only CommunityShaders.dll); symbols 93e941e82e9af35bbfdd61bb4e86f40218e8975f420470522f6d64a566231f5c.
- Runtime: untested.

## 0.5.2 (2026-12-01)
- Runtime evidence (user): white PBR armour fixed by ticking Utility in the menu (0.5.1).
- `xmake -y` build ok, 0 warnings; compile_test 844/844 (Utility cases included); FileVersion 0.5.2.0.
- releases/0.5.2 snapshot 370 files; LiteShaders-0.5.2.zip sha256 543acb7967412db3ded9e94ec61139c4af9225abd223df5c6b3525de2a7e514e;
  symbols 9fad597243ffd36ba0867345d8a4413f970b5e974509db996d776370e030f900. validate_release_tree.py PASS.
- Runtime of the new default + settings migration: untested.

## 0.6.0 (2026-12-01)
- Light Limit Fix + ISL (fork), ER steps 2-4 + ER particle lighting (fork), built in parallel under tools/locked.py.
- Hostile review LLF: no crash/slot/layout defects; 4 visual fixed (b6 cluster size in Prepass, b3 bound from
  SetupResources, ISL linear lights in LinearLighting::LightColor, doc correction); open minor: b3/Light stride only
  static_assert-checked.
- Hostile review ER 2-4: no crash defects; 10 visual/minor all fixed (fog composite moved after opaque, alpha/effect
  fog at own depth, Lighting PS fog gate, fog Sanitize, rig fills energy-conserving + occluded, t44 white fallback,
  phase cap, zero sun guard, interior particle fog weight, AO off-screen pairs, fog history reset on near/far).
- `xmake -r -y` build ok, 0 warnings; compile_test 1655/1655; sync round-trip (scratch) byte-identical, patches 10-65.
- releases/0.6.0 snapshot 377 files; LiteShaders-0.6.0.zip sha256 4e3ae535ff8a5942441dc8f64ab2b0d78eea6e45cfe73fd31a6944ae00b161c0
  (SKSE/Plugins holds only CommunityShaders.dll, FileVersion 0.6.0.0); symbols 96b6b9d6eb1dc7f31b03ffd455e61eb48431eb120c550b1f4f1dccdd823d77fc.
  validate_release_tree.py PASS.
- Runtime: untested.

## 0.8.7 (2026-12-02)
- Scope: Bottled ports Terrain Blending, Landscape Seams, LOD Blending, Terrain Helper, Extended Materials, Horizon Fix
  (source D:\Moddingottled-shaders src/Features/*.cpp, features/*/Shaders). Evidence level: tool-validated only.
- `xmake -y` build ok, 0 warnings (new + touched TUs rebuilt). DLL strings 0.8.7.
- `python -I tools/compile_test.py`: 4073/4073 passed, FeatureData offset guard passed (extendedMaterialSettings 48,
  lodBlendingSettings 736, terrainBlendingSettings 1488, horizonFixSettings 2336, fxc listing). 781 jobs carry the new
  defines (TERRAIN_BLENDING / LANDSCAPE_SEAMS / HORIZON_FIX / OFFSET_DEPTH / DepthBlend). A first run had 8 failures, all
  from an invented TRUE_PBR + PARALLAX set (SampParallaxSampler redefinition; CS never generates it), and that set was removed.
- Hook sites (E8-checked at install, abort = feature failed): Main::Render -> RenderDepth 35560/36559
  +0x395/0x395/0x3B3 (Bottled TerrainBlending.h); BSBatchRenderer -> RenderPassImmediately 100852/107642 +0x29E/0x28F.
  No other LiteShaders hook on either site (Skylighting uses 35560 +0x3A1/0x3BF; grass draw loop is 107637 +0x648).
- PS slot audit: t55, t92-t97, t104-t121 are declared elsewhere only by PhysicalSky / TreeWind / ViewMedium, which
  LiteShaders never defines. No overlap with t17, t35-t37, t42-t49, t80-t91 or VS t100.
- Replica patch: tools/patches/70-terrain-blending-forward.patch (forward alpha = blend factor), made with make_patch.py.
- `validate_release_tree.py releases/0.8.7/LiteShaders`: PASS (382 files).
- User installs (read-only check): TLP profile plugins.txt has TerrainHelper.esp, and mods hold HorizonFix.dll.
- Not verified: anything in game, Terrain Blending visuals or alpha blend state, seams rebuild under cell streaming,
  TH binding with real height maps, HorizonFix exports.

## 0.8.6 (2026-12-02)
- Runtime evidence (user video 03-27-48, 0.8.5): 16 consecutive frames, far-mountain region (1480,190 380x230)
  luma 98.6-98.8 <=> overlay "post camera DIFFERS from first, uploads 8"; 95.7-95.9 <=> "= first, uploads 9";
  1:1, age 0 throughout. 0.8.5 cause (skipped frames) contradicted; camera alternation confirmed.
- `xmake -y` build ok, 0 warnings. No HLSL change.

## 0.8.5 (2026-12-02)
- Runtime (user, 0.8.4): ER Atmosphere off = LOD flicker gone -> cause is ER Atmosphere. Code: PostProcess::Run
  returned early on !CameraValidThisFrame (no snapshot this frame) -> haze missing on those frames. Inference, not
  yet runtime-proven (overlay camera line not captured).
- `xmake -y` build ok, 0 warnings. No HLSL change.

## 0.8.4 (2026-12-02)
- Runtime (user, 0.8.3): character flicker gone with vanilla character light off -> 0.8.3 cause user-confirmed.
  Character too dark / backlit by the moon; LOD flicker persists.
- LOD evidence: video 02-50-19 frames 95-114, far-mountain region luma 97.2 <-> 94.5 in two states, castle / trees
  / left LOD constant, not correlated with cubemap face (faces 08/10 appear in both states).
- Grass Collision (fork agent): compile_test 3588/3588; hook sites as CHANGELOG; runtime untested (AE 0xC38 site
  E8-checked only at install).
- Character fill: compile_test Lighting 1488/1488, Effect 392/392, Particle 208/208.
- `xmake -r -y` build ok, 0 warnings.

## 0.8.3 (2026-12-02)
- Evidence: user video 2026-12-02 02-50-19 (0.8.2 probe). Frames 97-111: dark frames 99/101/108/110 all show
  "cubemap: 1 calls, faces 20"; bright frames faces 01/02/04/08/10. LL line constant (DALC main 1, +X 0.239 0.373
  0.427, cubemap 0, lit draws 1420, no sun 0, sun scale 0.80). Character light: replica Lighting.hlsl:3333-3336
  (t11 SampleLevel mip 16), engine binding as in Bottled TruePBR.cpp:1298-1310, Bottled default off
  SubsurfaceScattering.cpp:451. CommonLib BSShaderManager::State characterLightEnabled (+0x046).
- Cause inferred (face 5 <-> dark is exact in 15 sampled frames); the t11 texture's link to the cubemap face is not
  read from the engine. Proof = user toggles "Vanilla character light" with the throttle on.
- `xmake -y` build ok, 0 warnings. No HLSL change. Runtime: untested.

## 0.8.2 (2026-12-02)
- Evidence: user toggles 2026-12-02 - throttle off: character flicker gone, LOD flicker stays; replace shaders off:
  LOD flicker stays; replace shaders on + LL off: gone. Bottled Deferred.cpp:943-979 throttle and LinearLighting.cpp
  SetDirectionalAmbientColors are identical to ours (same bug likely there with LL + throttle).
- `xmake -r -y` build ok, 0 warnings. No HLSL change. Runtime: untested (probe only).

## 0.8.1 (2026-12-02)
- Evidence: user video 2026-12-02 00-00-34 (2560x1440, 48 fps capture, 21 s), frames from 8 s: character near-black
  in ~1 of 4-6 frames, irregular; overlay 79.6 FPS, 5275 draws, grass no cull yet 0. Bottled reference
  LightLimitFix.cpp:791-806 (shadow casters), 1366-1376 (IsShadowMapRendered).
- `xmake -y` build ok, 0 warnings. No HLSL change. Runtime: untested; cause not yet confirmed by the overlay line.
- Runtime 2026-12-02 (user): flicker persists; overlay `LLF: 5 lights, 0 shadow casters (0/0/0/0)`, eye snapshot. Shadow-caster cause contradicted. Frames: whole actor near-black incl. ambient, environment unchanged.
- Isolation 2026-12-02 (user): replace shaders off = still flickers; LiteShaders disabled = no flicker; Linear Lighting off = no flicker. Video frames 378-393: dark frames (actor 28 -> 5 luma, LOD mountain -7%, trees/grass/house/sky unchanged) all show overlay `CUBEMAP_REFLECTIONS=70` (one face of the throttled water-cubemap rotation). Suspect: water cubemap throttle (active even with replace shaders off). Pending user toggle test.

## 0.8.0 (2026-12-01)
- ER grass lighting: RunGrass non-GRASS_LIGHTING path only (LiteShaders never defines GRASS_LIGHTING); VS output
  LsBladeHeight TEXCOORD11 (unused slot) on both VanillaVertex and the instanced path; PS reads b13 via
  LiteParams.hlsli. tools/patches/68-er-grass-light.patch; sync_cs_shaders round trip content-identical
  (line endings aside).
- `xmake -y` build ok, 0 warnings; compile_test 3539/3539.
- Runtime: untested (brightness / root shading defaults untuned).

## 0.7.3 (2026-12-01)
- Runtime evidence (user screenshot, 0.7.2 overlay, same spot): 9.6 FPS; before world 96.78 ms / 85705 draws;
  grass 84216 replaced, 84387 left = no cull yet 84216, vanilla technique 0, uncaptured 171; depth MAIN=84346,
  CUBEMAP_REFLECTIONS=41.
- Bottled reference: GrassOptimizations.cpp:517-521 updates on `!cam || IsMainCameraPerFrame(...)` with
  frameBufferCached (latest upload), no world-pass condition.
- `xmake -y` build ok, 0 warnings. No HLSL change.
- Runtime: user-confirmed 2026-12-01 ("ok it fixes the fps"). Pop-in, Reverse-Z, HiZ visuals not reported.

## 0.7.2 (2026-12-01)
- Runtime evidence (user screenshot, 0.7.1 overlay): 10.0 FPS, CPU-bound 100 %, before world pass 93.37 ms / 85841
  draws, world pass 5.74 ms / 2002, post + UI 0.71 ms, Present 0.17 ms; LiteShaders passes 0.09 ms CPU / 0.72 ms GPU;
  grass 141 indirect, 84216 replaced, 84389 engine draws left, 206704 of 4836738 instances drawn.
- Added breakdown; `xmake -y` build ok, 0 warnings. Runtime: untested.

## 0.7.1 (2026-12-01)
- Performance overlay: src/PerfOverlay.{h,cpp}; scopes in Feature::PrepassAll / FrameBoundaryAll (CPU only),
  PostProcess::Run / RunTonemap; marks in Main_RenderWorld and ImageSpace_HDRTonemap; Present hook Before/After.
  Context vtable slots used for counters (12 DrawIndexed, 13 Draw, 20 DrawIndexedInstanced, 21 DrawInstanced,
  39/40 indirect draws, 41 Dispatch, 42 DispatchIndirect) per d3d11.h ID3D11DeviceContext order (14/15 Map/Unmap
  already hooked at those slots and working since 0.2.x); duplicate-slot guard before detouring.
- `xmake -y` build ok, 0 warnings. No HLSL changed (compile_test not re-run).
- Runtime: untested.

## 0.7.0 (2026-12-01)
- Diagnosis: user video (2560x1440, 48 fps capture) frame-stepped: one mid-distance LOD mountain alternates between
  two flat fog shades every 1-2 frames; user: flicker pre-dates LiteShaders features, absent with Bottled Shaders
  (Reverse-Z on); lag persists with replacement + post off (all LiteShaders GPU passes are gated by replaceShaders).
  User's Bottled SettingsUser.json (MO2 overwrite, read-only): DLSS qualityMode 2 (Balanced), Reflex, HiZ 30/0.035/8,
  Reverse-Z near 7.5, Throttle Water Cubemap true.
- Ports by three parallel forks under tools/locked.py; hook IDs from Bottled, checked against 1.7.104 address library.
- Hostile review: 9 findings, all fixed (HiZ per-frame list clear; FailedFrameBoundary for HiZ + grass; grass Hi-Z
  sized from the depth target; grass patch kept off after RunGrass compile failure; Reverse-Z viewport pass-through
  while inactive, no DSV raw-pointer cache for unknown views, standardized post PerFrame fallback, hidden-sky log).
  Not re-reviewed after the fixes.
- `xmake -r -y` build ok, 0 warnings; compile_test 3411/3411; sync_cs_shaders round-trip byte-identical (380 files,
  patches 10-65, 67).
- releases/0.7.0 snapshot 382 files; LiteShaders-0.7.0.zip (381 files) sha256
  2fc76de21201445a2acd8117ff882e9e3cfadbe9ad2c8e92cf85228b45bad442 (SKSE/Plugins holds only CommunityShaders.dll,
  FileVersion 0.7.0.0); symbols a2e4c8125ea2a1d0fb73723c27b374e5f25d4e58e1be3fbf088d905a953e4d5b.
  validate_release_tree.py PASS.
- Runtime: untested.

## 0.11.7 (2026-12-02)
- User: 3rd-person distant fog flicker "still" after 0.11.7 (player-z base height). Not fixed; deferred by user. Untested: toggle "Base height follows the player" off, Temporal 0.

## 0.12.0 (2026-12-02)
- `xmake -y`: build ok (ERDetailMaps.cpp new, ERMaterials.cpp, Hooks.cpp), CommunityShaders.dll 0.12.0.
- Patch round-trip (pristine + all patches vs working files, make_patch base_copy): Lighting.hlsl, LightingEval.hlsli,
  PBR.hlsli byte-identical.
- compile_test (full run): 844/844 ok, 0 FAIL, then the run was stopped by Claude Code for low system memory (not a
  compile failure); 196 of the passed sets carried LS_ER_WEATHER (63 True PBR). After the last edit (no snow on
  FACEGEN): 5 direct fxc sets (facegen, vanilla, PBR landscape + glint, PBR tree, PBR glint + rig) 0 errors.
  Full run not repeated.
- First compile attempt: 436 FAIL "undeclared identifier LiteParams::Snow" (fxc qualified-lookup clash with
  Permutation::LightingFlags::Snow); fixed by the ER prefix.
- package_release + validate_release_tree: PASS. LiteShaders-0.12.0.zip sha256
  2590aa5320b06404a2d1611ec196a87ac223576b7d6fc323658f3abae8184c6e (384 files).
- In game: untested.

## 0.12.1 (2026-12-02)
- User: 0.12.0 hangs (crashed before). LiteShaders.log 19:47: every Lighting PS FAILED, "undeclared identifier
  'LiteParams::Snow'" = the pre-rename ERMaterials.hlsli; the 0.12.0 zip contained it (dist copied at build time,
  rename made after the build). 0.12.0 VALIDATION above checked package/, not the zip: that gap is closed by the
  snapshot_release.py dist-vs-package check.
- 0.12.1: xmake -y ok; zip 382/382 shader files byte-identical to package/Shaders; fxc with the log's exact failing
  define set: succeeded. validate_release_tree PASS. LiteShaders-0.12.1.zip sha256
  d3a5cc074a5c39177b550f022b1f3daac7f8acfdf3ea92a69565d40dd5a579f4. In game: untested.

## 0.12.2 (2026-12-02)
- User: 0.12.1 hang with ER Detail Maps off; 0.11.7 fine (cold cache run 19:54-20:00 per ShaderCache timestamps).
  cdb -pv stacks of the hung 0.12.1: Havok job thread (same chain as both crash logs, 80482/64231/61417/77851/18870/
  69378) spinning, main thread waiting via hdtsmp64's main-loop hook; no CommunityShaders frames on either.
- 0.12.2: opt-ins off. fxc /Fc instruction streams vs 0.11.7 with the user's defines: vanilla, PBR terrain, PBR glint
  skinned, PBR tree identical (facegen set not comparable: 0.11.7 tree rejected that define mix). xmake ok; snapshot
  dist check ok; validate_release_tree PASS; LiteShaders-0.12.2.zip sha256
  6d9c9685e7b712492860a76f1e69d6292a6a85dacfda74d0bf9a8b9c6fe1aeec. In game: untested.

## 0.12.3 (2026-12-02)
- Rework on Bottled base (DECISIONS 60). xmake -y ok (WetnessEffects.cpp new; ERDetailMaps / ERMaterials / ERLightRig /
  Hooks / ShaderDefines / SharedData changed).
- compile_test --jobs 6: 4872/4872 passed (new sets: WETNESS_EFFECTS on Lighting / RunGrass / Sky / Water / Effect /
  Particle / DistantTree, WETNESS_RAIN_FLOW, LS_ER_THIN_GLINT); FeatureData offset guard incl. wetnessEffectsSettings
  256: no problems.
- Patches 79-er-detail, 80-er-thin-glint: round-trip byte-identical. Lighting.hlsl differs from 0.11.7 only by the
  detail-overlay hunk.
- snapshot dist check ok; validate_release_tree PASS; LiteShaders-0.12.3.zip sha256
  c49b40d3ba17a407f004cb06c394830dc3b3349bf3ed74e912102c8471d3d1b5. In game: untested.

## 0.13.0 (2026-12-03)
- Snow Cover port (DECISIONS 61). xmake -y ok, first build, no warnings (SnowCover.cpp new; Hooks / ShaderDefines /
  SharedData changed).
- compile_test --jobs 6: 5184/5192 on the first full run; the 8 failures were one unrealistic test set (LODLANDNOISE
  without MODELSPACENORMALS: the noise path, identical in Bottled, lives under MODELSPACENORMALS). Set fixed; Lighting
  rerun 2460/2460; other classes unchanged since the full run. FeatureData offset guard incl. snowCoverSettings 1984:
  no problems.
- Vyn.json grounded: Vyn = WRLD 0x1D3C in Enderal's Skyrim.esm (NAM0/NAM9 bounds); 14378 LAND records scanned
  read-only (land z>0 p85 20632, p95 35792, max 55240). Snow textures resolve to TomatoRim PBR - Landscapes in the
  user's modlist; Bottled default set shipped as fallback.
- snapshot dist check ok; validate_release_tree PASS; LiteShaders-0.13.0.zip sha256
  902eaf234fda833154f2bae110a85c1fe296d92fe1b54534150feb9777641284. In game: untested.

## 0.13.1 (2026-12-03)
- User log (0.13.0): "shader: cannot open Data\Shaders\LiteShaders\LiteShaders\ERReflections.hlsl", feature disabled.
  Cause: doubled prefix in ERReflections.cpp vs PostProcess::EffectPath; grep: no other caller does it.
- compile_test --only ERReflections: 1/1 (C++-only fix otherwise; no other shader touched). xmake -y ok.
- snapshot dist check ok; validate_release_tree PASS; LiteShaders-0.13.1.zip sha256 374d59e520cda5b91a591475e1d34f22385baec73bdd5443b5ecf6a3826ad665. In game: untested.
- User 2026-12-03: 0.13.1 ER Reflections works in game (USER-CONFIRMED).

## 0.14.0 (2026-12-03)
- Merge: post copy (ERTonemap.cpp/.hlsl, HeatHaze.cpp, SnowCover.cpp forwarders, compile_test) + water copy (SharedData.cpp/.h,
  WaterEffects.cpp, watercaustics.dds, compile_test, vyn_water_scan.py); compile_test.py 3-way merged (git merge-file,
  base = main) with 0 conflicts; DECISIONS.md untouched by agents (diff checked).
- Agents' shader tests (in their copies, files byte-identical after merge): HeatHaze 3/3, ERTonemap 7/7, WATER_EFFECTS
  Water / RunGrass / Lighting 268/268. No other shader file changed; no full suite (user rule).
- xmake -y ok on the merged tree, no project warnings. FeatureData offset guard: ok.
- snapshot dist check ok; validate_release_tree PASS; LiteShaders-0.14.0.zip sha256 1b7e086fdbd969b9aa7cf12db0aeeca0e87c914cd632f1ee23ea0454a0d6383e. In game: untested.

## 0.14.1 (2026-12-03)
- ER Sharpen (Bottled RCAS). compile_test --only ERSharpen 2/2; xmake -y ok; no other shader touched.
- snapshot dist check ok; validate_release_tree PASS; LiteShaders-0.14.1.zip sha256 aa42a065b485930a881107ed8ce4f08cd8753296baf9ec2a4197414cba5eb7de. In game: untested.

## 0.15.0 (2026-12-03)
- Deferred phase A merged from the agent copy (straight copy-over: main unchanged since the copy except the research doc).
- Reviewed: 4 render-target call sites = Bottled Hooks.cpp:1333-1338 offsets exactly; thunk signature + modify/restore =
  Bottled CreateRenderTarget_Main; installed at kPostPostLoad (before render targets exist).
- Agent compile tests on the merged (identical) files: Lighting 2632/2632, Effect 436/436, DistantTree 112/112,
  DeferredCompositeCS 4/4, offset guard clean. Patches round-trip on pristine Bottled: Lighting.hlsl and
  DeferredCompositeCS.hlsl byte-identical. xmake -y ok.
- snapshot dist check ok; validate_release_tree PASS; LiteShaders-0.15.0.zip sha256 abb8650660b92a00bd7406c3c2d9c6837a336d426c1aa14cb06114a6a2968f71. In game: untested.
- User 2026-12-03: 0.15.0 deferred main path works in game (USER-CONFIRMED).

## 0.16.0 (2026-12-03)
- Merge: composite + sss copies; overlap Deferred.cpp (1 conflict, resolved: SSGI, SSS, cubemap update, composite =
  Bottled DeferredPasses order) and compile_test.py (clean). Agents' shader tests on identical files: composite 16/16,
  DynamicCubemaps 16/16, DYNAMIC_CUBEMAPS Lighting 96/96 + other classes 104/104; SubsurfaceScattering 10/10, Lighting
  2660/2660 (sss copy). Merge-only combination (DEFERRED + SSS + DYNAMIC_CUBEMAPS + ER defines, 8 Lighting sets PS+VS):
  16/16. Offset guard ok. Patches round-trip on pristine Bottled: Lighting.hlsl, DeferredCompositeCS.hlsl,
  Common/LightingEval.hlsli byte-identical. xmake -y ok.
- snapshot dist check ok; validate_release_tree PASS; LiteShaders-0.16.0.zip sha256 61eb55f532e611776f2ac38871483b5dc7606908b391a7ebf589f0043c537165. In game: untested.

## 0.17.0 (2026-12-03)
- Merge: dlight copy over main (main unchanged since the copy; trees identical after copy, NOTES moved to docs/agent-notes).
- Review: b13 bytes 352..367 inside kLiteCBSize 512 and documented in LiteParams.hlsli; MASKS2 widened only while a
  phase is on (G-buffer re-made on change); t28 unbound after the composite; no new hooks.
- Agent shader tests on the merged (identical) files: DeferredCompositeCS 32/32, ERDeferredLightsCS 8/8, Lighting.hlsl
  2772/2772, other LiteParams includers 26/26. Offset guard []. Patches round-trip on pristine Bottled: Lighting.hlsl,
  DeferredCompositeCS.hlsl byte-identical. xmake -y ok.
- snapshot dist check ok; validate_release_tree PASS; LiteShaders-0.17.0.zip sha256 9d3fc64ca85fb48e3c6bcbefa4eb2ea38d10f561e8a661d0f6cddef374adf5a1. In game: untested.

## 0.18.0 (2026-12-03)
- Shader tests (scoped): LiteShaders/ERReflections.hlsl 2/2 (main, TraceMain); DeferredCompositeCS.hlsl 48/48 (adds
  DYNAMIC_CUBEMAPS + LS_ER_REFLECTIONS sets); Lighting PS with SSS + DEFERRED + LS_ER_RIG: True PBR sets 6/6, FaceGen
  sets 3/3. Offset guard []. Patches round-trip on pristine Bottled: Lighting.hlsl, DeferredCompositeCS.hlsl
  byte-identical. xmake -y ok.
- snapshot dist check ok; validate_release_tree PASS; LiteShaders-0.18.0.zip sha256 5faea42ec85b2c8266f76d21cd31b489c1a3a1c785da75fa8da86e99f405449c. In game: untested.

## 0.18.1 (2026-12-03)
- Evidence: LiteShaders.log 0.18.0 run, line 453 (512x512 x6 cube rejected). Bottled source: assert only
  (src/Features/DynamicCubemaps.cpp:702), dispatches from envCaptureTexture->desc.Width (361, 416). Port shaders size-agnostic
  (DetectCaptureLighting / InferCubemap / SpecularIrradiance GetDimensions). C++ only: no shader test needed. xmake -y ok.
- snapshot dist check ok; validate_release_tree PASS; LiteShaders-0.18.1.zip sha256 9424466ea2229113bd62c95c8105e7215c6d5b8a4125b64c82b2a7bd40e86f3f. In game: untested.

## 0.19.0 (2026-12-03)
- Evidence: Bottled src/Deferred.cpp DeferredPasses (t8 / t11 / t12 / t18 / t19 bindings) and GetComputeMainComposite
  (SKYLIGHTING / IBL defines while loaded); Skylighting.hlsli Sample / SampleNoBias InInterior early-out (interior =
  full visibility); skylighting reads by Load (no sampler).
- compile_test --only DeferredCompositeCS 66/66 (48 previous + 18 SKYLIGHTING / IBL sets). Offset guard []. No shader
  file changed (no patch). xmake -y ok.
- snapshot dist check ok; validate_release_tree PASS; LiteShaders-0.19.0.zip sha256 5e442bdde39e4c00124ad66e7ba3a6d166352660a622c30bde40ba49c8560a90. In game: untested.

## 0.19.1 (2026-12-03)
- C++ only (PerfOverlay.cpp; dxgi / dxguid already linked). xmake -y ok. No shader change: no compile test.
- snapshot dist check ok; validate_release_tree PASS; LiteShaders-0.19.1.zip sha256 2194f155c3bf4a91183fb86265a1f8516411b7b174b2f127dd14a5d61a4fa7f0. In game: untested.

## 0.20.0 (2026-12-03)
- Merge: dlpbr copy; Deferred.cpp + compile_test.py 3-way (git merge-file, base = reconstructed copy-start), 0 conflicts;
  other agent files copied (main untouched since the copy: Lighting.hlsl, ERDeferredLights*, LiteParams.hlsli,
  DeferredLights.cpp/.h). Reviewed: typed-UAV format check before the box takes effect; G-buffer rebuilt on toggle;
  composite untouched; ER Reflections trace runs after the pass restores REFLECTANCE.
- Agent tests on identical shader files: Lighting scoped subset 32/32 (14 PBR deferred, 6 PBR forward + LLF, 12 non-PBR
  deferred); R11G11B10 snap helper self-check ok. Post-merge: compile_test --only ERDeferredLightsCS 12/12; patches
  round-trip byte-identical (Lighting.hlsl, DeferredCompositeCS.hlsl, Effect.hlsl); offset guard []; xmake -y ok.
- snapshot dist check ok; validate_release_tree PASS; LiteShaders-0.20.0.zip sha256 fe0c366998b1c32dddc7e747fa3a7f60b1f874da2fcc2d11e770a33fc68c4e16. In game: untested.

## 0.21.0 (2026-12-03)
- Merge: dl3 copy over main (main unchanged since the copy). Reviewed: 4 hooks = Bottled InstallLocalShadows
  (LightLimitFix.cpp:2158-2166) IDs / vtable slots exactly; install guard resolves IDs and checks targets in the game
  code segment, logs + leaves the cache off on failure; installed only with the cache setting on.
- Agent tests on identical files: Lighting subset 42/42 (15 DEFERRED + LLF incl. 5 True PBR / 3 skinned, +-ENABLE_LL;
  4 DEFERRED-only, 4 forward LLF, 4 LLFDEBUG). Post-merge: --only ERDeferredLightsCS 12/12, --only LocalShadowCopyCS 1/1;
  patches round-trip byte-identical (Lighting, DeferredCompositeCS, Effect); offset guard []; xmake -y ok.
- snapshot dist check ok; validate_release_tree PASS; LiteShaders-0.21.0.zip sha256 774653624ddeb5884ffc160ad63807ac08a679dc425861a879c2e367d6d41ac8. In game: untested.

## 0.21.1 (2026-12-03)
- Evidence: LightLimitFix.cpp SetupGeometryBefore (RoomIndex -1 unless the draw's parent room is in roomNodes; roomNodes
  built only in UpdateLights from PortalStrict lights' rooms / portal nodes); LightLimitFix.hlsli IsLightIgnored (the
  only shader use of PortalStrict besides ERDeferredLights.hlsli OwnsLight; grep of package/Shaders). So with roomNodes
  empty the flag is inert in forward and clearing it is output-identical there.
- xmake -y ok. compile_test --only ERDeferredLightsCS 12/12 (hlsli comment only). Offset guard [].
- snapshot 396 files; validate_release_tree PASS; LiteShaders-0.21.1.zip sha256 902e7e6475594eff2186bbc7f0b77d0f1d8de6cac092017808cb03f6de6b2aee. In game: untested.

## 0.22.0 (2026-12-03)
- Evidence: Bottled src/ShaderCache.cpp:233-234 (LLF_CONTACT_SHADOWS), src/Features/LightLimitFix.cpp:137-175 (settings UI),
  :248-272 (latch, GetCommonBufferData clamps), LightLimitFix.h:258-268 (PerFrame), :490-496 (defaults); Bottled
  package/Shaders/Lighting.hlsl:3131 / :3187. User's Bottled SettingsUser.json (MO2 overwrite, read-only):
  EnableContactShadows true. Local shadow cache diffed against Bottled by a review agent: no other difference.
- xmake -y ok. compile_test --only ERDeferredLightsCS 12/12; Lighting LLF_CONTACT_SHADOWS sets 24/24 (6 sets x VS/PS x
  ENABLE_LL). Offset guard [] (PerFrame still 80 B at 176). Lighting.hlsl unchanged (no patch).
- snapshot 396 files; validate_release_tree PASS; LiteShaders-0.22.0.zip sha256 42f3fb6ae0c49bb35ad9fe51df1a71ed1c3ec04cd9d7129d5c5a1e98b1e904f6. In game: untested.

## 0.23.0 (2026-12-03)
- Evidence: Bottled src/Features/Upscaling.cpp:660-692 (hook sites), :1042-1048 ConfigureTAA, :1834-1839 Main_UpdateJitter,
  :1857-1893 Main_PostProcessing; src/Hooks.cpp:864-874 (menu interface TAA off); Utils/Game.cpp:205-219 SetTemporal;
  Utils/VersionedRelocation.h:17-24 (Select(SE, AE, AE 1.7.99+): 1.7.104 jitter site +0x133). Motion convention from
  package/Shaders/ISTemporalAA.hlsl:277 / :446. ER reference read only (TempAA_ppo.hlsl), resolve written clean-room.
- Review: hooks pass through while off / failed; flag restored on deactivate; call-site E8 + in-text target checks.
- xmake -y ok. compile_test --only ERTemporalAA 2/2. Offset guard []. No Bottled shader touched (no patch).
- snapshot 397 files; validate_release_tree PASS; LiteShaders-0.23.0.zip sha256 ff164cb3da49cc2b66f4106b80234bf2dac33a2d5e56d4ce23ca42dddd8d1313. In game: untested.

## 0.23.1 (2026-12-04)
- Evidence: Ghidra decomp/015.c:34376 id107129 (RenderFirstPersonView: depth target 7 restore, viewport range id77511(0,
  id388994 / id388997)); RENDER_RE.md 8.1 rows 7 / 14. User log 0.23.0: ER TAA / Deferred / DeferredLights / ERAOShadows toggled.
- Diagnostic only: no shader touched. xmake -y ok. Offset guard [].
- snapshot 397 files; validate_release_tree PASS; LiteShaders-0.23.1.zip sha256 2badf36f228b4eb334420146dfc17280c605c6cde4065c4a9d85e89d6f669cc0. In game: untested.

## 0.23.2 (2026-12-04)
- Evidence: LiteShaders.log 0.23.1 `[ReverseZ] probe draw` lines (prepass type 8 target 0 func 4 -> 7; in-view type 6
  target 3 req func 3 EQUAL); Utility.hlsl:160-162 (CameraViewProj), Lighting.hlsl:239-243 (ViewProj).
- xmake -y ok. Offset guard []. No shader touched.
- snapshot 397 files; validate_release_tree PASS; LiteShaders-0.23.2.zip sha256 3d2e967af11718e7a8359c04ac3e75dea09b43efe3b8cd351d10ece3be0ba3a2. In game: untested.

## 0.23.3 (2026-12-04)
- Evidence: user screenshot (grass cards, finger holes) after 0.23.2; grass colour pass relies on EQUAL vs the
  alpha-tested prepass. Tolerance gated on Hooks.cpp g_inFirstPersonView (Main_RenderFirstPersonView call site).
- xmake -y ok. Offset guard []. No shader touched.
- snapshot 397 files; validate_release_tree PASS; LiteShaders-0.23.3.zip sha256 54c5d9d686bb18c8f77df19090cac816e73a8fe1ea2165be4673edc4d867ca58. In game: untested.

## 0.23.4 (2026-12-04)
- Evidence: LiteShaders.log 0.23.3 (`[ERVolumetricFog] status: running`, `[ERAtmosphere] standing down`); Lighting.hlsl
  LS_ER_FOG block; Hooks.cpp Main_RenderFirstPersonView sets kExtraInWorld; NOTES-dlight.md (first person FrameParams.y 0).
- xmake -y ok. compile_test --only Effect.hlsl 460/460, --only Lighting.hlsl 2812/2812. Offset guard []. Patch 91 written.
- snapshot 397 files; validate_release_tree PASS; LiteShaders-0.23.4.zip sha256 e515a445c5411217a844499a4de0140f8974b9e2929f1933bff3fd9deb318542. In game: untested.

## 0.23.5 (2026-12-04)
- Evidence: user screenshots (fern print on forearm, finger shards, lime shell); 0.23.1 probe (prepass target 0 viewport
  [0, 0.1]; colour EQUAL on target 7 inside RenderFirstPersonView).
- xmake -y ok. Lighting: 6 targeted variants (SSS forward + ER AO, skinned, Reverse-Z + LLF, VS/PS) 6/6; full Lighting run
  stopped (user: too slow for a two-line change). Effect untouched since 0.23.4 (460/460). Offset guard []. Patch 92.
- snapshot 397 files; validate_release_tree PASS; LiteShaders-0.23.5.zip sha256 90267c79bffec7fa9dc62d9b8526932c9ea942d96972a6349199b1f0121a2197. In game: untested.

## 0.24.0 (2026-12-04)
- xmake -y ok (C++ only, no shader touched). tools/dds_view.py self-test on synthetic R16G16B16A16_FLOAT and
  D32_FLOAT_S8X24 files: decoded values match. Offset guard [].
- snapshot 397 files; validate_release_tree PASS; LiteShaders-0.24.0.zip sha256 5767da8f7b2189064bd66ed75155b23762e4754cf570f2847d9095be6bdd0189. In game: untested.

## 0.24.1 (2026-12-04)
- Runtime (0.24.0 query channel, user's game): help / features / get answered; dumps rt_main_fp, depth_7_fp, depth_0_fp,
  screenshot; draws fp recorded 15 draws. dds_view converted all four.
- xmake -y ok (C++ only). snapshot 397 files; validate_release_tree PASS; LiteShaders-0.24.1.zip sha256 e77d06fcec18ed7f726578def856d846fedeab4bed59f3bbd10d52430e989522.

## 0.24.2 (2026-12-04)
- Runtime (0.24.1 channel): drawN dumps show background inside the hands after draws 3-4 (blend 0); rt 18 (shadow
  mask) at fp holds world shadows under the hands. xmake -y ok. validate_release_tree PASS; zip sha256 c4279b0a894f43908a63b5dd3d5e4a4a730d52d5f10f5d4f39535c2998fd4f76.

## 0.24.3 (2026-12-04)
- xmake -y ok (C++ only). validate_release_tree PASS; zip sha256 e71039eeb635e585e8b4bf180d27a46b967e926dc9cad296a40fedbd44c04f9f.
- Runtime: loaded in game (log 0.24.3.0); draws fp shows VS b12 engine, stencil off, cull back / ccw / clip on, same
  viewProj for prepass and colour draws.

## 0.24.4 (2026-12-04)
- Runtime (0.24.3 channel): screenshot-confirmed hands on screen; rt main draw3->draw5 changed 268798 px, depth_7 same
  px at 0.914-0.923; depth_0 draw1 vs draw3: 0 px changed, 0 px >= 0.9 (DropFirstPersonPrepass false, HiZ on and off).
- xmake -y ok (C++ only, no shader touched). snapshot 397 files; validate_release_tree PASS;
  LiteShaders-0.24.4.zip sha256 f8e7389692fad13ccb50edb54b8590acd942bafae10456b4356d517baeacc24e. Query stats: untested.

## 0.24.5 (2026-12-04)
- Runtime (0.24.4 channel, hands on screen): gpu draw 1 clipper 2788/2788, PS 340205, samples 0; draw 3 PS 282334 =
  samples 282334; draws 5-15 samples = PS. Bound b12 GPU copy identical for prepass and colour draws.
- xmake -y ok (C++ only). snapshot 397 files; validate_release_tree PASS;
  LiteShaders-0.24.5.zip sha256 0df97cc75a22dbb906e12b44c141d6666fc7e5743d5e22ae2a20cabe0dd6d2a0. In game: untested.

## 0.24.6 (2026-12-04)
- Runtime (0.24.5 channel): GPU-bound at draw 1: dsv target 0, depth enable 1 write 1 func 7, stencil 0, vp [0.9, 1]
  2560x1440, cull 3, clip 1, bias 0; samples 0. RebindFirstPersonPrepass true: samples 0. TerrainBlending off: 0.
  Whole-frame stats: world PS 00002000 draws pass 13.2M of 16.3M samples.
- xmake -y ok (C++ only). snapshot 397 files; validate_release_tree PASS;
  LiteShaders-0.24.6.zip sha256 d69f44d052272f652374c855245c1e278b620fbfc54913fc7a10ca8d2dd17b4f. In game: untested.

## 0.24.7 (2026-12-04)
- Runtime (0.24.6 channel, hands on screen): PrepassDepthFunc 8 (ALWAYS): gpu draw 1 PS 345235, samples 0. Bound PS
  0x1f0768f55f8 = PS of the preceding draws 1696-1698 (PS 04002083 alpha-test depth); whole frame: 514 depth draws with
  descriptor 00002000 use PS 0x1ec0e3b1678 (13.5M samples pass).
- Evidence: Bottled src/Hooks.cpp:1014-1042 (replica bound whenever the cache has it, regardless of a_pixelShader).
- xmake -y ok (C++ only). snapshot 397 files; validate_release_tree PASS;
  LiteShaders-0.24.7.zip sha256 85792ad307bbeb2c8d5cff5a128fcc72022d992deb77acb5ee89b3b2e3cef536. In game: untested.
- Runtime (0.24.7, user's game): user: "yeah that fixes it" (hands). Query: hands prepass draws 1778 / 1779 pass
  275544 / 88905 samples (were 0). Local-shadow flicker with LLF local shadows: not yet re-checked.

## 0.24.8 (2026-12-04)
- Runtime (0.24.7 channel): 6-frame series ~0.5 s apart, static camera: local shadows on2 23973 px median change >0.02
  vs off 51372 (no flicker caught); an earlier series had camera motion (discarded).
- xmake -y ok (C++ only). validate_release_tree PASS; LiteShaders-0.24.8.zip sha256 7160d3d1edd44842ca66104079d44762c05f468851cd09093e40dfb363ed2d12. In game: untested.

## 0.24.9 (2026-12-04)
- Runtime (0.24.8 llf 120 frames): casters 4, cached 0, unshadowed-omni 4 except frames 2654 (masked 1) and 2682
  (masked 2), each for one frame; every caster reject true streak 4, rendered never. LiteShaders.log: no 'Local shadow
  slice mapping' line in the session.
- Evidence: Bottled src/Deferred.h:209 (call site 35560/36559 + 0x2EC/0x2EC/0x30A), Deferred.cpp:878-884,
  LightLimitFix.cpp:2089-2103 EarlyPrepass, :2041 eye from frameBufferCached.
- xmake -y ok (C++ only). snapshot 397 files; validate_release_tree PASS;
  LiteShaders-0.24.9.zip sha256 f3da09a52280f9260f988e00b483f3068d118260c807dfbd815fc9f0a61a6d87. In game: untested.
- Runtime (0.24.9, user's game): user: "it no longer flicker". Log: RenderShadowMaps hook at base+0x65716a, 'Local
  shadow slice mapping' logged (renderTarget 4 = kSHADOWMAPS). llf 60 frames: cached 3 / unshadowed 1 (the one never
  on screen) on all 60 frames, no masked flips; copy skips: active 4, not rendered 1.

## 0.25.0 (2026-12-04)
- Evidence: site = TerrainBlending's (src/Features/TerrainBlending.cpp:91), CommonLib BSRenderPass shader / shaderProperty /
  geometry, BSGeometry runtime rendererData / skinInstance, RendererShadowState depthStencil / depthStencilSlice.
- xmake -y ok (C++ only). snapshot 397 files; validate_release_tree PASS;
  LiteShaders-0.25.0.zip sha256 ba9392ac6c4a95ca559bebf3d423e1764ea6098cd62b405fd129d2a988ebd43b. In game: untested.

## 0.25.1 (2026-12-04)
- Runtime (0.25.0 query): instancing probe, forest exterior, 5 frames: main 7066 passes, 6220 saved instanced (88%),
  1131 adjacent; shadow 2271 passes, 1976 saved (87%). Overlay: 44 FPS, 7455 draw calls, CPU-bound main thread 99%.
- xmake -y ok (C++ only). snapshot 397 files; validate_release_tree PASS;
  LiteShaders-0.25.1.zip sha256 20cfdb242405b9fac45553836d33203a7092aea25d4b5d5de04401731f8ab4bf. In game: untested.

## 0.25.2 (2026-12-04)
- Evidence: docs/INSTANCING_RESEARCH.md (pass-list walk 100852/107642 via passGroupNext +0x30; Utility SetupTechnique
  107759 technique - 0x2B; CommonLib BSRenderPass LODMode / accumulationHint, BSGeometry alphaProperty).
- xmake -y ok (C++ only). snapshot 397 files; validate_release_tree PASS;
  LiteShaders-0.25.2.zip sha256 dc82e1c4aad97e80e69c8de2c24f8af42124fbf4bcdb661f94aabc989027206c. In game: untested.

## 0.26.0 (2026-12-04)
- Runtime (0.25.2 probe, forest exterior, 5 frames): depth 2640 passes / 1762 saved per list; shadow 2792 / 1947;
  colour 6170 / 2463.
- Evidence: docs/INSTANCING_RESEARCH.md §0 (Hook A / B sites, 77263 replica sequence), §3.2 (World = transpose(106462(world))),
  §3.4 (key), §7 (filter); GrassOptimizations.cpp:655-726 (replica pattern).
- Compile: Utility.hlsl vs_5_0 INSTANCED + REVERSE_Z: shadow, depth, alpha+TREE_ANIM, TREE_WIND, PB variants 5/5; plain depth
  1/1. Offset guard []. Patch tools/patches/93-instancing-utility-vs.patch.
- xmake -y ok. snapshot 397 files; validate_release_tree PASS;
  LiteShaders-0.26.0.zip sha256 87157d13421c4fc27226590f921db35f3683afb06ce1f067b9e1f4ef8714197b. In game: untested.

## 0.26.1 (2026-12-04)
- Runtime (0.26.0, user's game, same spot, query toggles ~1 s apart): rt main post on/off mean diff 0.0117 vs on/on
  0.0152 (noise); overlay off 9626 draws / 21.13 ms, on 9082 draws / 22.10 ms; feature: 158 groups, 1729 instances,
  1571 saved, 0 fallbacks. User video (Recording 2026-12-04 084102.mp4): rocks flash white in motion with it on.
- Utility.hlsl byte-identical to Bottled after removal (diff). Offset guard []. xmake -y ok. snapshot 397 files;
  validate_release_tree PASS; LiteShaders-0.26.1.zip sha256 8565e0ec2b5451d9d7045dffc93eec6d49fd315a89acf72596fe4afaef77abf0.
  In game: untested.

## 0.26.2 (2026-12-04)
- Runtime (0.26.1 query perf x3, user moving): stage rows as in CHANGELOG 0.26.2; hooks logged at base+0x65716a /
  base+0x657213.
- xmake -y ok (C++ only). snapshot 397 files; validate_release_tree PASS;
  LiteShaders-0.26.2.zip sha256 baf41412577ac85882edc65e492ff74071c8b6a1f95f73c9c7ec260d3d8685d2. In game: untested.

## 0.27.0 (2026-12-04)
- Runtime (0.26.2 query prof 120 frames): LiteShaders hook code 1.48 ms / frame (timers incl.), engine inside hooks
  12.55 ms; perf same spot x2: frame 21.4 ms, shadow maps 3.9 ms / 6200 draws, depth 2.5 / 2900, world 6.8 / 4160.
  fShadowDistance 5000 via setini: no change (6550 draws). EnableLocalShadows off: no change (0 casters there).
- Evidence: docs/CASCADE_CADENCE_RESEARCH.md §0.2 (sites / targets), §0.3 (one ++*counter per skipped call), §0.4
  (refresh triggers), CommonLib BSShadowDirectionalLight sunVector / start / endSplitDistances, BSShadowLight
  shadowmapDescriptors.
- xmake -y ok (C++ only). snapshot 397 files; validate_release_tree PASS;
  LiteShaders-0.27.0.zip sha256 c5a32542cf3850bf49ab47450afa4cea7d0867a11a3f88737b7e50ee7b00d0f8. In game: untested.

## 0.27.1 (2026-12-04)
- Runtime (0.27.0): cadence N=2 standing: 21.4 -> ~17.3 ms (with fShadowDistance 5000). User video 094012: far-ground
  haze band flickers while turning with cadence off. 10-frame capture (rt main + rt 18) caught no change (camera still).
- xmake -y ok (C++ only). validate_release_tree PASS; LiteShaders-0.27.1.zip sha256
  2e6f4b7f98c11ce3a2e0de82c1569e389b55e0d7296c380a547ee5134d3d6acd. In game: untested.

## 0.27.2 (2026-12-04)
- Runtime (0.27.0 query, rt main + rt 18 x30 while turning): mask top-half lit fraction 0.67-0.88 frame to frame,
  black far-ground polygons; depth at black px 93-285 units (inside shadow distance).
- Evidence: Bottled src/EngineFixes/SunShadowMaskFix.{h,cpp}, ShadowmapCascadeCullingFix.{h,cpp}, EngineFix.cpp:22-24,
  State.cpp:379 (Update per frame).
- xmake -y ok (C++ only). validate_release_tree PASS; LiteShaders-0.27.2.zip sha256
  0432c2b4300c0931701aa4cbba195f4d8de984e8192d0b945485a9c7e9965411. In game: untested.

## 0.27.3 (2026-12-04)
- Runtime (0.27.1): rt main post x20 + rt 18 post x20 in third person: HDR scene smooth (40 px block alternation 0 of
  2304 blocks); mask has PCF / foliage noise only. rt framebuffer: no texture.
- xmake -y ok (C++ only). validate_release_tree PASS; LiteShaders-0.27.3.zip sha256
  a09f1043ea36c0b9f4d85b5b7bf1195c56d884783fbc2a26059c8fa0cfc8162a. In game: untested.

## 0.27.4 (2026-12-04)
- Runtime (0.27.3): draws all x4 + screenshot: water draws 1468 (0x5000, RTs 4 7, depth func 7 write 1), 1513 (0x1A /
  0x11E, RT 88), 1514 (LOD 0x4800 / 0x4904); screenshot 4 opaque river over the bank.
- xmake -y ok (C++ only). validate_release_tree PASS. In game: untested.

## 0.27.5 (2026-12-04)
- Runtime (0.27.4): rt main draw2900 clean vs rt main post water sheet; rt 88 stale streaks; rt 89 format 24. Water draws:
  184 stencil (0x5000, RTs 4 7), 178 LOD (0x4904, RT 88), 6 main (0x11E, RT 88, t7 = depth 7).
- Log 11:37: TerrainBlending X3501 + cannot open LiteShaders\TerrainBlending\DepthBlend.hlsl.
- fxc: Utility.hlsl vs_5_0 VSHADER SHADOWSPLITCOUNT=3 RENDER_DEPTH OFFSET_DEPTH ok; TerrainBlending/DepthBlend.hlsl cs_5_0 ok.
- Evidence: Bottled src/Deferred.cpp:157-159.
- xmake -y ok. validate_release_tree PASS; LiteShaders-0.27.5.zip sha256
  2e165eee1b19ea45284f7ebcf9636d4e3bff54448bfd7f55e8c14deed7ef6d6e. In game: untested.

## 0.27.6 (2026-12-04)
- Cleanup only: InstancingProbe removed (src/InstancingProbe.cpp/.h, Hooks.cpp install, DebugQuery `instancing`).
  `git grep InstancingProbe -- src`: no hits. DLL has no "instancing probe" string.
- xmake -y ok (DebugQuery.cpp, Hooks.cpp recompiled; no warnings). Plugin version { 0, 27, 6, 0 }.
- Release tree vs 0.27.5: same 396-file list; only CommunityShaders.dll differs (no shader change, cache stays valid).
- validate_release_tree PASS; LiteShaders-0.27.6.zip sha256
  1100130733b5539cc2658e22e9ce5a3b73b0daf40e02895d28f98d4052c8f6c9. In game: untested.

## 0.27.7 (2026-12-04)
- User 2026-12-04: ER AO + ER contact shadows work in game (removal condition of DECISIONS 39).
- Patch re-sync (scratch copy, bottled-shaders 61f728aab5a7, patches without 40 + trimmed 50 / 92): every patch applies;
  regenerated Lighting.hlsl copied in (no sssSurfaceMatch left). `git grep ScreenSpaceShadows|SSSView|ShadowsActive -- src`:
  only the LLF contact-shadow names remain.
- xmake -y ok; DLL has no "ScreenSpaceShadows" / "contact shadows {}" strings. compile_test 5924/5924 passed.
- Release tree vs 0.27.6: same file list; DLL, Lighting.hlsl, ERDeferredLights.hlsli, ERDeferredLightsCS.hlsl differ.
- validate_release_tree PASS; LiteShaders-0.27.7.zip sha256
  a5bfeea55ed1c1e030ffa8076560abd557b1c1adc8e2f0584a0123d3ac6580a1. In game: untested.

## 0.28.0 (2026-12-04) - ER GI Volume
- Evidence level: tool-validated. NOT run in game (feature off by default).
- Python references: tools/test_er_gi_math.py 11/11, tools/test_er_gi_rooms.py 12/12 (SH project/eval, falloff,
  toroidal addressing, edge fade, trilinear taps, scroll / exposed slab / teleport clear, settings sanitize, input
  bits, room box size + rotation verification, room cap, moving-light hysteresis, portal-strict gating, 256-light cap,
  16 moving lights, update rule, point injection, sun ground bounce).
- PS slot audit (fxc /Fc over every compile_test PS permutation): t24-t29 free in all replaced classes; all 16
  samplers used in Lighting / RunGrass (DECISIONS 76).
- compile_test 5998/5998 (ERGIInjectCS x4, ERGIDynamicCS x2, Lighting / RunGrass LS_ER_GI sets) + check_gi_slots
  (t24-t29 bound with LS_ER_GI: 0 failures with patch 93, 5 without).
- Patch 93: scratch re-sync from bottled-shaders 61f728aab5a7 reproduces Lighting.hlsl / RunGrass.hlsl (CRLF only);
  fxc /Fc of 5 Lighting / RunGrass permutations without LS_ER_GI identical before and after the patch.
- xmake -y build ok, no new warnings; DLL version resource 0.28.0.
- Release tree vs 0.27.7: +4 files (Shaders/LiteShaders/ERGI/*); DLL, Lighting.hlsl, RunGrass.hlsl, LiteParams.hlsli differ.
- validate_release_tree PASS; LiteShaders-0.28.0.zip sha256
  7b892bdfbcda929a40a2b062a70b4fc852db311ab6718e2f1e1ce5cdae93c9ec. In game: untested.
- Not verified: room-box size / rotation convention (checked at runtime against QPointWithin; log warns if no match),
  GPU cost (budget 0.5 ms, perf overlay "ER GI Volume"), visual look / tuning, typed UAV load support on the user GPU
  (checked at startup; feature fails with a reason if missing).

## 0.28.1 (2026-12-04) - ER GI Volume review fixes
- Fresh whole-branch review (88192c3..d4a6b31): 0 Critical, 4 Important (all fixed), 7 Minor (deferred, CHANGELOG / STATE).
- tools/test_er_gi_rooms.py 13/13 (new test_flicker_jitter_stays_static: failed before the anchor fix, passes after);
  tools/test_er_gi_math.py 11/11.
- LLF gate, moving-volume skip, deferred debug opt-out: build + compile only (no C++ / PS unit harness).
- compile_test 5998/5998; check_gi_slots 0 failures; patch 93 re-sync from bottled-shaders 61f728aab5a7 reproduces
  Lighting.hlsl / RunGrass.hlsl; fxc /Fc of 5 Lighting / RunGrass permutations without LS_ER_GI identical to pre-patch.
- xmake -y build ok; DLL version resource 0.28.1. Release tree: same file list as 0.28.0.
- validate_release_tree PASS; LiteShaders-0.28.1.zip sha256
  0701c54739d42f83c57d9ba018c2de6e686389d1503e0ccc3bec1b95c7ce8fc0. In game: untested. PS cost unmeasured.

## 0.28.2 (2026-12-04) - ER GI shader path fix
- User log: "shader: cannot open Data\Shaders\LiteShaders\LiteShaders\ERGI\ERGIInjectCS.hlsl" (feature failed at setup).
- tools/compile_test.py check_cs_paths: 3 failures before the fix (the three ERGIVolume CompileCS calls, the exact
  runtime path), 0 after; every other feature's CompileCS path already resolved.
- xmake -y build ok; DLL version resource 0.28.2, holds "ERGI\ERGIInjectCS.hlsl" and no "LiteShaders\ERGI".
  test_er_gi_rooms 13/13, test_er_gi_math 11/11. No shader changed since 0.28.1's compile_test 5998/5998.
- validate_release_tree PASS; LiteShaders-0.28.2.zip sha256
  f7ec100827af58a13bb79869c8565c016badeaaa03f1ca97d78d8220f369257e. In game: untested.

## 0.29.0 (2026-12-04) - NVIDIA DLSS Phase 1 (DLAA + Reflex)
- tools/nvspike REPORT.md (RTX 5070, driver 617.42): NGX D3D11 DLAA create + 120/120 evaluates (R24G8 and R32G8X24 +
  DepthInverted); Streamline DLSS-G 2x/3x/4x presented 2/3/4 frames while NGX evaluated every frame (eUseDXGIFactoryProxy);
  default SL DXGI mode segfaults at a D3D11 swap chain; NVAPI Reflex + G-SYNC calls NVAPI_OK; no DLL -> 0xBAD00004.
- tests: test_fetch_nvidia 4/4, test_release_layout 3/3, test_dlss_math 8/8, test_er_gi_rooms 13/13, test_er_gi_math 11/11.
- compile_test --only DLSS: DLSSEncodeCS cs_5_0 + DLSSDebug ps_5_0 2/2; check_cs_paths (now CompilePS + single-backslash
  rule; RED 2 FAIL on "DLSS\DLSSEncodeCS.hlsl" before the fix) clean over all src. Full run not repeated: no replaced
  shader changed since 0.28.1's 5998/5998.
- xmake -y build ok, 0 warnings; fetch_nvidia --check gates the build (verified failing with a pinned file moved away).
- DLL version resource 0.29.0.0. Release tree NVIDIA/nvngx_dlss.dll sha256 d00b5b0a...6123e = pin (Authenticode NVIDIA).
- validate_release_tree PASS; LiteShaders-0.29.0.zip sha256
  00d0548cd11e221af609ef68d92d84694b8dd01694f72392c6c131b8b26aed94 (405 files). In game: untested.

## 0.29.1 (2026-12-04) - DLSS review fixes
- Whole-branch review (fresh reviewer, opus): 0 Critical, 4 Important (all fixed), 8 Minor (deferred, DECISIONS 81 /
  ledger). RED -> GREEN: test_dlss_wiring 0/4 -> 4/4 (create inside backup, plumbing availability, unresolved frame
  keeps vanilla TAA, Halton jitter for the resolver); test_dlss_math test_jitter_sequence FAIL -> 9/9.
- Suite: test_dlss_math 9/9, test_dlss_wiring 4/4, test_fetch_nvidia 4/4, test_release_layout 3/3, test_er_gi_rooms 13/13,
  test_er_gi_math 11/11, compile_test --only DLSS 2/2 + path checks. xmake -y ok, 0 warnings. No shader change.
- DLL version resource 0.29.1.0; NVIDIA/nvngx_dlss.dll = pin. validate_release_tree PASS; LiteShaders-0.29.1.zip sha256
  a6003a5b539d3a2330c7e61c268eec8c1f72a9850038b5a35a0acb3bf622de55. In game: untested.

## 0.29.1 in game (2026-12-04, user, RTX 5070, driver 617.42, 2560x1440, AE 1.7.104)
- DLSS enabled ~8 min (LiteShaders.log 23:50-23:59): NVIDIA adapter, NGX ready, DLAA 2560x1440 format 10 flags 0x4b
  preset 0, own Data\Shaders\LiteShaders\NVIDIA\nvngx_dlss.dll loaded (no foreign-DLL warning), Reflex NVAPI ready,
  mode on then on + boost, G-SYNC not available. No error / warning lines. User: "seems working", higher FPS.
- Crashes that night judged unrelated: 23:39 Havok int3 in the physics step during cell load with DLSS never enabled
  (nvngx_dlss.dll not loaded); 23:59 access violation through a garbage pointer on a physics thread (37308, not the
  render thread 28080), CrashLogger output truncated. Physical RAM 29.8 / 31.4 GB at crash time.
- Not yet checked: motion-vector debug view, camera-pan smear (jitter / MV signs), ghosting A/B, perf-overlay DLSS ms.
- ER GI Volume in the same 0.29.1 session (first run since the 0.28.2 path fix): setup ok (static 128x128x64 @ 32,
  moving 64x64x32 @ 64; 24 + 3 MB), "volumes created", status active / point lights only by area. One warning 23:51:19:
  room '' OBB centre 1070,-3232,2042 size 598,558,598 did not match the engine room test (portal-strict lights get no
  GI bounce there). Look, cost and tuning not reported yet.
- User 2026-12-05: "tested DLSS and it works fine"; motion-vector debug view: character and weapon coloured, background
  black when still and coloured while the camera moves (camera motion), as expected. Grass wind not reported.

## 0.30.0 (2026-12-05) - NVIDIA Frame Generation (branch dlss-phase3)
- Suite: test_framegen_math 9/9, test_framegen_wiring 12/12, test_dlss_math 9/9, test_dlss_wiring 4/4, test_fetch_nvidia 6/6,
  test_release_layout 4/4, test_er_gi_rooms 13/13, test_er_gi_math 11/11; compile_test --only FrameGen 1/1 (+ path
  check: RED "FGDepthCS.hlsl does not exist" before the file), --only DLSS 2/2. xmake -y ok, 0 warnings.
- tools/fgharness (no game, RTX 5070, driver 617.42): proxy create / 300 frames / ResizeBuffers 1600x900 + 100 frames /
  GetBuffer refcount / IDXGISwapChain1 refused / GetDevice: PASS; --fail-at sl-load, d3d11, d3d12, swapchain, interop:
  E_FAIL, stage named, nothing written: PASS; --dlssg: 2x / 3x / 4x presented 2 / 3 / 4, status ok, 0 tag / constant /
  Present failures, DLSS-G VRAM estimate 127 / 131 / 136 MB at 1280x720; Dynamic status ok (presented 1: harness renders
  above refresh). Output recorded in tools/fgharness/README.md.
- Found with Streamline's verbose log while getting --dlssg to generate: SL hooks fire without a device if a queue is
  created before slSetD3DDevice (fixed: set right after D3D12CreateDevice); DLSS-G stays at 1 frame for an unfocused
  window ("DLSS-G disabled: window not focused").
- Streamline pins: the 8 shipped files (6 DLLs + 2 licences) hashed inside the pinned zip and byte-compared with the zip
  entries; release tree NVIDIA files = pins (stale_nvidia == []). Authenticode via PowerShell unavailable on this
  machine; sl::security::verifyEmbeddedSignature checks sl.interposer.dll at load (harness: "signed by NVIDIA and the
  signature was verified" for every SL plugin).
- DLL version resource 0.30.0.0. validate_release_tree (skyrim-ship-gate script) PASS. LiteShaders-0.30.0.zip sha256
  df005d92a89ddbff944329f6e2430a547bd2a18550cde1d8f65da5686c257440 (414 files). In game: untested.

## 0.30.1 (2026-12-05) - frame generation review fixes
- Whole-branch review (fresh reviewer, opus): 0 Critical, 2 Important, 12 Minor. RED -> GREEN: test_framegen_wiring
  12/17 -> 17/17 (test_reflex_on_while_mode_on, test_bad_status_needs_sustained_run, test_state_changes_logged,
  test_depth_srv_unbinds_om, test_present_without_backbuffer_safe).
- Review Important 2 (flip chain then legacy chain on the same HWND): fgharness --fail-at now creates the game's D3D11
  DISCARD chain on the same window after the failed Create and presents 10 frames: PASS at sl-load, d3d11, d3d12,
  swapchain, interop on the unchanged Create order (no code change; DECISIONS 85).
- Suite: test_framegen_math 9/9, test_framegen_wiring 17/17, test_dlss_math 9/9, test_dlss_wiring 4/4, test_fetch_nvidia 6/6,
  test_release_layout 4/4, test_er_gi_rooms 13/13, test_er_gi_math 11/11. xmake -y ok, 0 warnings. fgharness PASS;
  --dlssg 2x/3x/4x presented 2/3/4 (one earlier run presented 1 at every mode with the harness window unfocused,
  DLSS-G's focus rule; rerun with focus PASS).
- DLL version resource 0.30.1.0; NVIDIA files = pins. validate_release_tree PASS; LiteShaders-0.30.1.zip sha256
  09387c24eb5c18dbdcca58e6fa51d5950601b8fccbd48c388b0f7ce4528e61aa (414 files). In game: untested.

## 0.30.1 in game + 0.30.2 (2026-12-05)
- 0.30.1 log (user, 06:24-06:34, Reverse-Z on, ER TAA + DLSS DLAA on, FG 2x): Streamline loaded, IAT hook previous
  target system d3d11, proxy active 2560x1440 (56.2 MB), Reflex Streamline backend on + boost, DLSS-G status ok (max
  generated 5, dynamic, VSync), 144 Hz. State "suspended" in menus and "needs ER Temporal AA or DLSS" in the world;
  0 "state running" lines: frame generation never generated. User: "feels not working".
- 0.30.2: capture misses named (test_capture_misses_named RED -> GREEN, wiring 18/18). xmake -y ok, 0 warnings.
  In game: pending (the reason line decides the fix).
- 0.30.2 in game (06:40, DLSS off, ER TAA on, FG 2x): log + DebugQuery fg "capture: engine kFRAMEBUFFER has no texture",
  inputs 0x0, presented 0. 0.30.3: D3D::GetTarget recovers the texture from the RTV (test_framebuffer_texture_from_rtv
  RED -> GREEN, wiring 19/19); xmake -y ok, 0 warnings. In game: pending.
- 0.30.3 in game (06:43, ER TAA + DLSS on, FG 2x, 144 Hz): fg "state running, presented 2, capture: ok"; options mode 1,
  Reflex frame limit 13889 us, DLSS-G VRAM estimate 394 MB, proxy 98 MB. Streamline errors steady 4-9/s (610 in ~2 min):
  missing 'common' constants for frame N (using N-1), missing depth / MV tags, out-of-order presents, RSYNC drops.
- 0.30.4: one token per present (test_one_token_per_present RED -> GREEN, wiring 20/20); fgharness --dlssg 2/3/4 PASS;
  xmake -y ok, 0 warnings. In game: pending.
- 0.30.4 in game (06:49-06:52, ER TAA on, DLSS toggled on/off by the user in the menu, FG 2x, 144 Hz): fg "state
  running, presented 2, capture ok"; frame tokens 12788, repeat calls in a frame 3567 (~28% of frames poll input twice:
  the 0.30.3 cause), presents without a new token 2; 0 Streamline errors / skipped presents (0.30.3: 610 in ~2 min).
  DLSS on/off while generating: DLAA rebuilt cleanly, Reflex on <-> on + boost. User: "smooth, no input lag at 2x,
  no HUD smear so far". Not yet: 3x / 4x / Dynamic, menus / loading / fast travel, VRAM warning, overlays.

## 0.30.5 (2026-12-05) - six feature-review fixes
- Findings docs/REVIEW-2026-12-05-features.md (TERR-1, CORE-3, ER-2, LIGHT-2, ER-1, CORE-1). tools/test_review_fixes.py
  0/6 -> 6/6 before the fixes; fresh review (opus): 0 Critical, 2 Important (CORE-3 non-object root then Save throws in
  the Present hook; CORE-1 exception escaping the detached prune thread), both fixed RED -> GREEN; minors fixed: failed
  delete logged, unsigned range check, test order check (stamp before prune), LIGHT-2 test pinned to ForwardDepth.
  Deferred minors: ER fog snapshot up to 2 frames old on frames without a world camera upload; double g_frameCB fill.
- Suite: test_review_fixes 6/6, test_framegen_math 9/9, test_framegen_wiring 20/20, test_dlss_math 9/9,
  test_dlss_wiring 4/4, test_fetch_nvidia 6/6, test_release_layout 4/4, test_er_gi_rooms 13/13, test_er_gi_math 11/11.
  xmake -y ok, 0 warnings.
- In game (user, 2026-12-05, on 0.30.6): "the fixes are working". user-confirmed-runtime.

## 0.30.6 (2026-12-05) - water tiles from the main camera
- In game 0.30.5 (DebugQuery draws all, Riverwood downview): first-draw camera = water reflection (eye z 301 vs main 634);
  kRAW_WATER written by 4 draws; screenshot shows caustics over cobblestones. test_water1 RED -> GREEN.
- Suite all green (review_fixes 7/7 + 8 other files), xmake 0 warnings.
- In game (user, 2026-12-05): downview over Riverwood no longer shows the water effect on dry ground. user-confirmed-runtime.

## Open bugs closed (2026-12-05, 0.30.6)
- User, in game on 0.30.6: grey watery layer, ER fog ridge flicker, terrain holes, cold-cache hang, world-map flicker,
  grey-green faces no longer seen. user-confirmed-runtime (observation, not a targeted repro of each; reopen with a
  capture if one comes back).

## 0.30.7 (2026-12-05) - review batch A + ISWaterBlend replica
- tools/test_batch_a.py 0/10 -> 10/10 (ER-7, ER-8, ER-9, ER-10, CORE-2, CORE-6, FX-7, TERR-9, FX-1a, FX-5).
- Fresh review (opus): Important: history clear also ran under vanilla ISWaterBlend; clear target not whitelisted; no
  compile-test case. Fixed RED -> GREEN (ReplicaActive gate, kWATER_1 / kWATER_2 only, compile_test ISWaterBlend.hlsl).
  Minors fixed: ResizeBuffers !g_ready guard, Tonemap non-finite / exposure clamp, camera-state cut, both water slots
  checked, fog released when failed, tests tightened. Deferred: Reverse-Z + failed swap-chain detour (vanilla readers
  would see reversed depth; needs opt-in Reverse-Z plus a rare detour failure).
- Suite all green (batch_a 10/10, review_fixes 7/7, 8 more files); compile_test 6003/6003 incl. ISWaterBlend (PSHADER, + ENABLE_LL); xmake 0 warnings.
  In game: untested.
- In game 0.30.7 (2026-12-05, shoreline, DLSS + FG + ER TAA + LL + Reverse-Z on): log "[ImageSpace]
  BSImagespaceShaderISWaterBlend: replica pixel shader active (1 constants + 1 inputs verified)"; Render hook installed;
  both water targets RGBA16F; kWATER_1 / kWATER_2 at post hold premultiplied coverage (alpha 0..1 on exactly the water
  surface, 49.6% of the frame, 0 elsewhere: the clear works; on 0.30.5 both were all zero). runtime-evidenced; visual
  check (turning, 1st / 3rd toggle, kill cams) pending.
- In game (user, 2026-12-05, 0.30.7): "the fixes works" — water while turning, 1st / 3rd person toggle, ER fog off / on
  look right. user-confirmed-runtime. (The Havok broadphase hang seen in the same session is unrelated:
  docs/HANG-2026-12-05-havok-broadphase.md.)

## 0.30.8 (2026-12-05) - review batch C
- tools/test_batch_c.py 0/9 -> 9/9 (CORE-4, CORE-7, LIGHT-4, LIGHT-5, FX-3, ER-12, TERR-6, FX-4, Reverse-Z abandon).
- Fresh review (opus): Important I-1: the t17 restore ran at BeginTechnique while the sky's z-prepass DSV was still
  bound (D3D nulls the SRV). Fixed RED -> GREEN: restore in SetDirtyStates before Reverse-Z's swap, retry when nulled.
  Minors fixed (re-graded): land fade restore keyed on !Running() + on failure (M-1), bLandSpecular on failure (M-2),
  Abandon clears g_latched (M-3). Deferred: M-4 "device not captured" exit skips Abandon (speculative); M-5 VL
  retired compute objects can point at a released shader (pre-existing); M-6 g_pairPSObject raw pointer if
  SetPixelShader ever runs without SetVertexShader (speculative); M-7 ERDetailMaps boundView now unused.
- Checked by reading: kPOST_ZPREPASS_COPY is a Reverse-Z target (HiZ stays reversed), FrameBoundary runs for disabled
  features (TERR-6 restore reachable), PrewarmStep (ReleaseRetired) runs at Present on the render thread.
- Suite all green (batch_c 9/9, batch_a 10/10, review_fixes 7/7, 8 more files); xmake 0 warnings. No shader change
  (compile_test not rerun). In game: user-confirmed 2026-12-05 ("fixes works").

## 0.30.9 (2026-12-05) - review round D (FX-2, ER-6)
- In-game queries before the fix (0.30.8, user session): DynamicCubemaps compiling -> running in 0.47 s at load; the
  valid[] flags are never cleared, so FX-2's window is load -> first publish only. Toggling Dynamic Cubemaps rebuilds
  every replaced shader (>= 20 frames vanilla look), which masks the window. ER fog went idle 11:11:35.5 -> running
  11:11:46.9 across that rebuild (an ER-6 transition, logged). One-frame effects not captured on screen.
- tools/test_batch_d.py 0/2 -> 2/2, then review pass 0/3 -> 3/3.
- Fresh review (opus): Important I-1: the same-frame flag relies on ISSAOComposite drawing after the fog call site,
  never verified. Fixed: the order is detected and logged once; composite-first frames get the previous frame's
  decision. Minors fixed: dead engine-cube fallback removed (M-3), FlushLiteParams reused (M-5). Deferred: M-1
  non-blended Effect draws before the call site now get vanilla fog (speculative, none confirmed); M-2 the grey default
  cube shows on absolute-value reads (interior water mip 0, particle refraction) during the start-up window; M-4 a
  failed cubemap compute compile keeps DYNAMIC_CUBEMAPS compiled in (pre-existing; should Fail()).
- Suite all green (batch_d 3/3 + 11 files); xmake 0 warnings. No shader change.
- In game (user session 2026-12-05 11:45): log "[ERVolumetricFog] ISSAOComposite draws after the fog call site
  (same-frame fog flag)" (expected order, runtime-evidenced); DynamicCubemaps "resources made" before "compiling",
  "running" 0.47 s later; no LiteShaders warnings / errors (Streamline FG warnings only). User: world map open / close
  and load fine ("ok works").

## 0.30.10 (2026-12-05) - review round E (LIGHT-1)
- tools/test_batch_e.py 0/4 -> 4/4, review pass 4/7 -> 7/7 (helper, no render-thread compile in the five features,
  compile started from FrameBoundary, Skylighting / IBL setup no longer compiles; HiZ single key, throwing job
  publishes, Skylighting / IBL fail early).
- Fresh review (opus): Important I-1 HiZ FrameBoundary (predicted key) and Prepass (identity key) could cancel each other
  every frame through the set's single ready slot -> FrameBoundary polls Prepass's last key. I-2 a throwing pool job left
  busy set (feature "compiling" forever) -> caught, published as failed. Minor M-4 re-graded and fixed: Skylighting / IBL
  compile failure now fails the feature in FrameBoundary (main menu), not mid-session. Deferred: M-3 LLF not ready by the
  first world frame leaves world point lights off and LLF behaviours on (needs the compile to outlast the main menu);
  M-5 HiZ drops culling during a hot-reload compile while the others keep the old set; M-6 SSGI variant change shows
  vanilla SAO while compiling (correct); M-7 pool compile-failure log has no feature id; M-8 jobs capture `this`
  (static owners; exit-time destruction order, pre-existing pattern).
- Suite all green (batch_e 7/7 + 12 files); xmake 0 warnings. No shader change. In game: untested.

## 0.31.0 (2026-12-05) - Terrain Shadows (Bottled port)
- Evidence: Bottled src/Features/TerrainShadows.cpp read in full (heightmap parse, sweep math, b6 PerFrame); the
  package already shipped TerrainShadows/ShadowUpdate.cs.hlsl + TerrainShadows.hlsli and ShadowSampling.hlsli reads
  them under TERRAIN_SHADOWS. t60: only other declaration is PhysicalSky/CloudVoxel.hlsli (never compiled). User data
  (read-only): 14 heightmaps in MO2 "Bottled Shaders V2" (disabled), e.g. Tamriel.Terrain.HeightMap.-57.-43.61.50.-4629.4924.dds,
  3808x3008 BC4U, 1 mip; 5 in "PenguLOD Terrain" (disabled).
- tools/test_terrain_shadows.py 0/6 -> 6/6 (one assertion loosened to case-insensitive: the parser compares lower-case
  on purpose), review pass 6/7 -> 7/7. compile_test 6004/6004 (516 with TERRAIN_SHADOWS; offset 128 verified by fxc).
- Fresh review (opus): no Critical / Important; Bottled math matches line for line (Scale / Offset half-texel,
  LightPxDir / LightDeltaZ, StartPxCoord, dispatch count, BlendWeight, CB layouts). Minor M-3 re-graded by effect and
  fixed: one unreadable filename ended the scan (all later maps lost). Deferred: M-1 b6 stays enabled with the last
  map's transform in a worldspace without a map (t60 null reads as lit; one wasted sample); M-2 waits that move the sun
  < 2 degrees blend over 2-3 sweeps instead of snapping; M-4 from_chars accepts "50abc"; M-5 Bottled-style zblack >=
  zwhite not rejected; M-6 heightmap DDS (up to ~23 MB) read on the render thread at a worldspace change (as Bottled);
  M-7 god rays (VL compute) do not get terrain shadows (Bottled binds CS t60 too).
- Suite all green (14 files); xmake 0 warnings. In game: untested.

## 0.31.1 (2026-12-05) - FG Output pace
- Evidence (user session, 0.31.0): PresentMon 2.6.1 (official GameTechDev release, sha256 809c3396... matches the
  release digest), 30 s, SkyrimSE.exe, Hardware: Independent Flip, SyncInterval 1, no tearing: 1998 presents, 77 FPS,
  display intervals quantized to 6.94 ms (144 Hz, no VRR): 1 refresh 485, 2 refreshes 1315, 3 refreshes 181, 4-5 16;
  real frames ~26 ms (38.5 FPS, present pairs); one 90 ms CPU hitch (game side). FG state running, status ok.
- tools/test_framegen_wiring.py 20/21 -> 21/21 (divisor reaches the cap, saved, clamped); test_framegen_math +1
  (Python rule). Suite all green; xmake 0 warnings. In game: untested.
- Review (cavecrew-reviewer): 0 problems, 2 minor deferred: the Output pace preview shows "(72 FPS)" while the
  mode is Dynamic / off (no cap then); with the refresh unknown (0) the pace is silently ignored.

## 0.31.2 (2026-12-05) - FG cap on shown frames
- Evidence (0.31.1 in game, 144 Hz, 2x, Half refresh, cap 27778 us): PresentMon 791 presents in 20.6 s = 38.4 shown,
  display intervals 4 refreshes (27.8 ms) 636 of 791; frame tokens 7108 -> 7298 in 9.88 s = 19.2 game FPS (2 shown per
  token: DLSS-G generating). 0.31.0 Full refresh (cap 13889 us): 76.9 shown. Same ratio both: shown = 1.067 x 1e6 / cap,
  i.e. Streamline's limiter caps the presented rate, 16/15 above. Not stated in sl_reflex.h / ProgrammingGuideDLSS_G.md
  (DLSS-G guide only says Dynamic MFG is designed for the Reflex limiter). Measured at 2x only.
- test_framegen_wiring 21/22 -> 22/22 (no multiplier in the C++ rule, overshoot compensated); math rule updated
  (7407 us at 144 Hz full, 14815 us half). Suite all green; xmake 0 warnings. In game: untested.
- In game 2026-12-05 (0.31.2, 2x, Full refresh, cap 7407 us): user-confirmed "no microstutter even with full refresh".
  Frame tokens 9977 -> 10596 in 10.0 s = ~62 game FPS (window included a 5 s menu / loading stretch, so a lower bound
  of the running rate is not exact); before: 38.5 capped. Half refresh and 3x / 4x not re-tested; no PresentMon re-capture.

## 0.32.0 (2026-12-05) - ER GI Volume phase 2 (ground colour, particles / effects)
- TDD: tools/test_er_gi_phase2.py 0/10 before the code (each for the missing piece), 10/10 after; one test renamed its
  expected member (`groundMap` -> `ground.srv.Get()` + the 3-SRV bind at t2) to the name the code uses, same check.
  tools/test_er_gi_math.py 11 -> 16 (ground_seen / ground_blend / ground_albedo / ground_map_inside / sanitize).
- Suite: 15 files all green. xmake 0 warnings (0.32.0). compile_test 6042/6042 (new: ERGIGroundCS x2, Effect / Particle
  LS_ER_GI sets; Lighting / RunGrass recompiled for the SampleGI signature).
- Patch 94 written by tools/make_patch.py against pristine bottled-shaders + patches 00..93.
- Fresh whole-branch review (opus): no Critical. Verified column / toroidal addressing round trip, composite uv inverse
  (DynamicResolutionParams2 = 1), albedo space = composite linAlbedo, StateBackup nesting, L0 math, slots.
  Important (perf, ruled keep): ApplyOmni = 24 Loads per particle / effect pixel (+24 with moving lights); lit Effect
  already pays the same pattern for Skylighting. Measure in game in dense smoke. Six minors deferred (CHANGELOG / STATE).
- In game: untested.

## 0.32.1 (2026-12-05) - ER Reflections roughness fade in the classic pass
- In game (0.32.0, outdoors, face / chest close-up, query A/B on one held frame): ER Reflections strength 1 -> grey
  hard-edged patches; 0 -> gone; 1 -> back; Glossy mask strength 0 -> gone. ERMaterials skinSpecIntensity 0 and
  ERLightRig fillSpecular 0 did not remove them. So the classic pass (weight = SSR mask x mask strength) is the source.
  G-buffer dumps at the "post" point were not usable (targets reused by then).
- tools/test_er_reflections.py 0/2 -> 2/2. Suite 16 files green, xmake 0 warnings, compile_test --only ERReflections 2/2.
- 0.32.0 in game (interior): GI on vs strength 0 on one held frame: mean luma +4.3% (walls +6.5%); inject 0.12 ms GPU.

## 0.32.3 (2026-12-06) - terrain LOD blend near the camera
- In game (0.32.2, Enderal Vyn, night): hard-edged dark flat cell beside the player. draws: lit cell VS 08000001 /
  PS 08006009 (MTLand), dark cell VS 13000001 / PS 13006029 (MTLandLODBlend). LODBlending LODTerrainBrightness changed
  the dark cell only (flat, no gravel detail): LOD blend weight ~1. Landscape Seams off: still dark (PS 13006009).
  User: walking ~100 m away and back fixed it (grid re-centred). uGridsToLoad=5 (profile Skyrim.ini).
- tools/test_terrain_lod_blend.py 1/3 -> 3/3. Suite 17 files green, xmake 0 warnings.
- 0.32.1 outdoors GPU (overlay): GI inject 0.094 ms, ground gather < 0.001 ms, deferred composite 0.257 ms.

## 0.32.4 (2026-12-06) - grass query; dark pebbles identified
- In game (0.32.2, Enderal, noon): main target before / after the RunGrass technique-2 draws (1223-1249): those draws
  wrote exactly the dark stones (and the grass). Lit colour mean 0.026 vs ground 0.064.
- Lighting compile_test (0.32.3 terrain change): 2846/2846. xmake 0 warnings.

## 0.32.5 (2026-12-06) - solid grass objects
- `grass` query in game (0.32.4): 172 meshes; centre z / radius: RockGrass01 -0.02, Rocks_Generic_01 0.00, Rocks_Snowy
  0.05, Leafpile_Aspen_Large -0.04, Leafpile_Pineforest_03 0.04, _01 0.10, Clovers3D 0.14, tg_coast_grasspatch 0.21,
  grass 0.21-0.71. Cut-off 0.12.
- tools/test_grass_solid.py 1/3 -> 3/3. Suite 18 files green. compile_test --only RunGrass 1208/1208. xmake 0 warnings.
- 0.32.3 terrain fix: user back in game on 0.32.4, no dark cell reported (not specifically re-tested).

## 0.32.6 (2026-12-06) - ER grass light path for solid objects
- In game (0.32.5, noon): pebbles still black. Ruled out by live A/B: ER contact shadows / AO strength (noise),
  ER Light Rig fills (2%), ERGIVolume strength 0 (none); Skylighting minDiffuseVisibility 1.0 partial (black share
  12% -> 8%). ERMaterials grassRootLight 0.35 -> 1.0: path pebbles black -> light grey (camera moved between shots,
  judged visually). G-buffer: pebble albedo 0.098 vs ground 0.073 (texture not dark).
- Root cause of 0.32.5 miss: GRASS_LIGHTING only for technique 9; technique 2 = `#else` path (RunGrass.hlsl ~1414).
- tools/test_grass_solid.py 3/4 -> 4/4. Suite green. compile_test --only RunGrass 1208/1208. xmake 0 warnings.
- In game 0.32.6 (2026-12-06, noon): pebbles brown-grey with sun-side shading, no longer black. grassRootLight
  0.35 -> 1.0 -> 0.35 no longer changes the pebbles (solid objects skip root occlusion); it still changes grass roots
  (lower-half near-black share 0.084 / 0.047 / 0.082). Confirmed in game.

## 0.32.7 (2026-12-06) - solid grass skylighting sample
- In game 0.32.6, night, camera held (ground 0.0116-0.0119 across shots): pebble / ground linear 0.46; grassVertexAO 0
  -> 0.76; Skylighting minDiffuseVisibility 1.0 -> 0.71; both -> 1.20; restored -> 0.53. Settings restored.
- tools/test_grass_solid.py 4/5 -> 5/5. Suite green. compile_test --only RunGrass 1208/1208.
- In game 0.32.7 (2026-12-06, 12:02 AM, a different pebble patch, fog): loaded clean. Dark stones read reddish-brown
  (their texture) instead of navy-black. Pebble / ground linear 0.52-0.61 (two base shots; the dark mask also takes
  ground crevices, 14% of the lower frame). Skylighting minDiffuseVisibility 1.0 now adds 8% (0.61 -> 0.66) where it
  added 34% on 0.32.6 (0.53 -> 0.71): the in-ground skylighting sample is fixed. Remaining darkness = baked vertex AO
  + darker albedo, as intended. Confirmed in game.

## Deferred Lights cost, interior (2026-12-06, 0.32.7, for the ER frame takeaways doc, proposal 2 step 1)
- Tavern interior, candles / wall sconces, 2560x1440, Deferred Lights sun + points + shadowed + True PBR on.
  Three `perf` reads: frame 21.3-21.6 ms; "Deferred lights" GPU 0.173 ms (all three); "Deferred composite" 0.19-0.23;
  ER GI Volume 0.080; LightLimitFix prepass 0.020. LLF clusters 40x23x32 for 2560x1440 (64 px, log).
- The whole light pass (sun included) is 0.8% of the frame, so per-tile culling could save at most ~0.17 ms here.
  City and open exterior still to measure.
- City tavern interior (3:41 PM, many candles, 1934 draws): frame 20.1-20.7 ms; "Deferred lights" 0.174-0.189 ms;
  composite 0.19-0.21; ER GI Volume 0.120; ER Reflections trace 0.46-0.48 (largest LiteShaders pass here).
  Decision: proposal 2 (tiled light culling) not worth building; noted in the doc. Revisit above ~0.5 ms.

## ER GI Volume sun test (2026-12-06, 0.32.7, Vyn ruins, forced clear weather, 12:00, held still)
- `gi dump`: active, inputs point + sun; ground colour map filling (37% of 128x128 texels), colours match the place
  (brown dirt, green grass / leaves, grey stone). Debug view 3 (sun only): the bounce irradiance is olive-brown and
  0.30-0.40 x the scene's final luminance (wall in shadow 0.30, shadowed ground 0.40). Phase 2 works as designed.
- Final image, strength 1 -> 0 -> 1 (linear MAIN, region means): wall -0.6%, shadowed ground -0.4%, lit ground +0.7%,
  inside frame noise (~1%). Tonemapped screenshots identical to 0.5 / 255. The bounce does not show in game.
- Why: the PS adds albedo x bounce; the G-buffer albedo here is 0.03-0.08 (rt 68), so the expected add is 1.3-2.6%
  of the scene, too small to see. Grass (blades and pebbles) draws black in the GI debug views (no debug output on
  the technique 2 path). Open: is the stored albedo that dark, or is the bounce under-scaled? Decide before proposal 1.

## 0.32.8 (2026-12-06) - ER GI sun bounce energy
- Reference check, cell over flat lit ground (exitance 1), old estimator: down-facing 0.028 / 0.070 / 0.067 at
  h = 16 / 48 / 112 (exact 1.0), wall 0.016-0.030 (exact 0.5). New: within 5% of 1.0 / 0.5 / 0 at h = 4..112.
- tools/test_er_gi_math.py 16/17 -> 18/18 (energy test RED first; mirror test fails on the 0.32.7 shader).
- compile_test --only ERGI 8/8. Suite green. Untested in game.
- In game 0.32.8 (same spot, clear noon): loaded clean. Sun-only debug bounce irradiance 0.0675 frame mean (0.32.7:
  0.0302), wall 0.034. Strength is live (debug x4 at strength 4). Final image, wall in shadow: strength 1 -> 4 = 0.0326
  -> 0.0374 (+15%), so ~+5% per unit; on/on frame noise ~3% (camera sway), so strength 1 vs 0 was not resolvable.
- Physical check: lit vs shadowed ground gives sun irradiance ~1.4; ground map albedo ~0.06 -> exact wall bounce
  0.5 x 1.4 x 0.06 = 0.042 vs 0.034 measured. The bounce is now about right. It stays small because the receiver
  albedo is 0.03-0.08 and the vanilla ambient irradiance here is ~0.6 (~40% of the sun): the bounce is ~6% of it.

## 0.32.9 (2026-12-06) - Sun bounce default 2.0
- User dragged Sun bounce 1 -> 4 in game at the test spot; 2 looked good. tools/test_er_gi_math.py 18/19 -> 19/19
  (cpp default test RED on 1.0f first). Suite green. xmake 0 warnings.

## 0.33.1 (2026-12-06) - Snow Cover on non-PBR grass
- In game 0.33.0 (screenshot, snowy ground): grass-system pebbles dark and snow-free next to snowed rocks; Snow Cover
  enabled (query: EnableExpensiveFoliage 1). Cause: no SNOW_COVER code in the non-GRASS_LIGHTING RunGrass main.
- tools/test_grass_solid.py 5/7 -> 7/7 (both new tests RED first). compile_test --only RunGrass 1208/1208 (sets
  include SNOW_COVER without TRUE_PBR). Untested in game.

## 0.33.0 (2026-12-06) - ER GI bounce in the deferred composite
- tools/test_er_gi_composite.py (new): 12/12; each test RED first (Tasks 1-3, then the 4 review fixes).
- compile_test: DeferredCompositeCS 132/132 (every set with and without LS_ER_GI), RunGrass 1208/1208, Lighting
  2846/2846. Suite 19/19 files green. xmake 0 warnings.
- Whole-branch review (fresh reviewer, opus): 0 Critical, 4 Important (fixed, RED -> GREEN), 5 Minor (deferred:
  deferred Effect bounce, variant toggle recompile, string-level tests, duplicated volume dims).
- Untested in game. Checks: GI debug view "GI only" unchanged; strength 0 / 2 A/B on shadowed walls at the sun spot
  (bounce still visible; with SSGI on no doubling); perf "Deferred composite" vs 0.19-0.23 ms and frame time in a
  grass field; torch interior: bounce on walls next to the torch.
