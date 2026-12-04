# NOTES - water port (worktree D:\Modding\LiteShaders-wt-water)

Base: Bottled Shaders (D:\Modding\bottled-shaders). No ER HLSL used; no shader file changed.

## 1. b5 SharedDataCB.WaterData (done)

Bottled layout: `float4 WaterData[25]`, tile `(i + 2) + (k + 2) * 5` = the cell at eye + (i, k) * 4096 (i = x, k = y).
xyz = water colour (cell water form, else worldspace water: (deep + shallow) / 2 / 255 x weather kWaterMultiplier),
w = cell water height - eye z; no loaded cell = (1, 1, 1, -FLT_MAX).

- Source: Bottled `State::UpdateSharedData` (src/State.cpp, the `a_inWorld` loop) + `Util::TryGetWaterData`
  (src/Utils/Game.cpp). It is **runtime only**: `TES::GetCell(eye + offset)` on the loaded grid,
  `TESObjectCELL::GetExteriorWaterHeight()`, `ExtraCellWaterType`, `TESWorldSpace::worldWater`, `Sky::skyColor`.
  No precache is involved. The 5x5 grid = uGridsToLoad 5; cells outside the loaded grid give "no water".
- Bottled's `Tamriel_precache.wpc` (sheson extended Tamriel data) belongs to Unified Water's LOD-water cache
  (`WaterCache::BuildDiskCache`), not to WaterData. Non-Tamriel worldspaces (Vyn) build that cache at runtime from
  the plugin records; the precache is only a fallback for Tamriel cells without data. **No Vyn data file is needed.**
- Port: src/SharedData.cpp `TryGetWaterData` + the fill in `UpdateShared` (was: every tile w = -inf).
  Adaptation: LiteShaders fills once per frame on the first draw, not on a world pass, so the grid is read only when
  TES has an exterior worldspace and no interior cell (Bottled's interior result is "no water" for every tile too).
  Log: `shared data: water tiles N of 25 (exterior)` when the count changes.
- Shader side unchanged: package/Shaders/Common/SharedData.hlsli GetWaterTile / BlendWaterData / GetWaterData are
  byte-identical to Bottled's. Consumers that now get real data: Wetness Effects shore band (MaxShoreWetness /
  ShoreRange, Lighting.hlsl), Snow Cover / skylight water tests (RunGrass, DistantTree), caustics (below).

### Vyn evidence (read-only scan, tools/vyn_water_scan.py)
`python -I tools/vyn_water_scan.py "<TLP>\Stock Game\Data\Skyrim.esm" Vyn`:
- WRLD Vyn 0x1D3C: DNAM default water height 0.0, NAM2 water 0x18.
- 14811 exterior cells, all flagged HasWater; 221 with their own XCLW (most common 1280 x101, 3345 x15,
  7032 x10, 1200 x10), 103 with an XCWT water-form override. The engine resolves these per cell at runtime.

## 1b. Water Effects (done; Bottled core feature, always on there)

- src/Features/WaterEffects.cpp (new): Bottled src/Features/WaterEffects.cpp/.h. Loads
  `Data\Shaders\WaterEffects\watercaustics.dds` (Bottled's file, copied to package/Shaders/WaterEffects/), binds it at
  PS t65, defines WATER_EFFECTS (every class but Utility, as all LiteShaders feature defines).
  Shader paths already in the replica: Lighting / RunGrass caustics (WaterEffects/WaterCaustics.hlsli, byte-identical to
  Bottled), Water.hlsl WATER_PARALLAX (WaterParallax.hlsli, identical). Caustics only appear under a WaterData height.
- Missing texture = feature fails (an unbound t65 would zero sunlight under water).
- Default on (Bottled IsCore). New define = one-time shader recompile.

## Slots / offsets
- New: PS t65 water caustics (SharedData::kWaterCausticsSlot, bound in SharedData::Bind like the other slots).
- No new b6 / b13 offsets. b5 layout unchanged (WaterData was already declared, now filled).

## Tests
- tools/compile_test.py: WATERFX = ["WATER_EFFECTS"] added to ALLF; explicit Lighting / RunGrass / Water WATER_EFFECTS sets.
- Run: `python -I tools/water_compile_test.py` (WATER_EFFECTS sets of Water / RunGrass / Lighting, no REVERSE_Z / GRASS_OPTIMIZATIONS
  duplicates, VS+PS, +/- ENABLE_LL): 268/268 passed, FeatureData offsets ok. Full suite not run.
- Build: `xmake -y -j 4` ok (configured `xmake f -p windows -a x64 -m releasedbg`; the copy had defaulted to mingw).
  Only warning: CommonLib minhook hde64.c C4701 (third party).

## 2. Unified Water: phase-2 plan (not ported)

What it is (Bottled src/Features/UnifiedWater.cpp 857 lines + UnifiedWater/WaterCache.cpp 933 + Flowmap.cpp 358,
meshes/water/WaterMesh.nif, SKSE/Plugins/CommunityShaders/UnifiedWaterCache/Tamriel_precache.wpc): replaces distant
LOD water tiles with LOD0 water meshes (one water surface look at every distance) and generates world flowmaps.
It does NOT feed WaterData, flow on near water, or character ripples (those are vanilla water + Wetness Effects).

Plumbing it needs (all from Bottled, AE IDs there):
- detours: TES::SetWorldSpace (13315), TES::DestroySkyCell (20463), BGSTerrainBlock Attach/Detach (31737/31739),
  BGSTerrainNode::UpdateWaterMeshSubVisibility (31846 / 523588 by version), TESWaterSystem::UpdateDisplacementMeshPosition (32175);
- call thunk: TESWaterSystem::InitializeWater SetWaterShaderMaterialParams (32179 + 0x3BC);
- vfuncs: BSWaterShaderMaterial::ComputeCRC32 (0x4), BSWaterShader::SetupGeometry (0x6) - must be checked against
  LiteShaders' Water technique replacement (Hooks.cpp) before wiring;
- code patches: NOP x3 in 36560 (+0x1F7/+0x22A/+0x242), loop patches in 31737 +0x109 and 31751 +0xEA;
- engine globals: water LOD node, flowmap size / source texture, displacement cell offsets;
- WaterCache: async per-worldspace disk cache `<EditorID>_cache.wc` built from plugin records (Vyn: runtime build,
  no precache), load-order-change detection; Flowmap generation;
- shader: define UNIFIED_WATER (Water.hlsl paths already present: TexCoord4 flowmap dimensions, normal texcoords).

Order: (a) port WaterCache + Flowmap as-is (pure data, testable offline by logging the Vyn cache), (b) the world /
terrain-block hooks + WaterMesh.nif, (c) SetupGeometry + UNIFIED_WATER define after confirming the replaced Water VS
receives the TexCoord4 Bottled writes. Each step needs an in-game load test (hooks are the 0.12.0 crash class).
