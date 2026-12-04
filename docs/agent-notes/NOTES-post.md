# NOTES-post: post-process port (per-weather grade, Heat Haze, sharpen check)

Worktree: D:\Modding\LiteShaders-wt-post. No version bump, no CHANGELOG/STATE edits (merge owner does those).

## (a) Per weather / place colour grading (ER Tonemap LUT)

Bottled finding: Bottled maps weathers to grades through its Scene Manager
(src/CSEditor/SceneManager/SceneSettingsWeather.cpp, WeatherTransition.cpp, SceneSettingsManager.h): per-weather
overrides of any *numeric* feature setting, keyed by form key `0x<local id>~<plugin>` (Utils/Form.cpp
FormIdToSpid), blended with the sky's `lastWeather -> currentWeather` by `currentWeatherPct`
(GetEffectivePreviousWeatherId). Bottled refuses LUTs in weather scenes: CustomSceneControls.cpp says
"LUTs cannot blend, so they can only be set for Interior Only and location sets without time of day".
CameraFX/WeatherLens is not grading (rain / ash / frost lens effects with hard-coded FormIDs).

Implemented (src/Features/ERTonemap.cpp, package/Shaders/LiteShaders/ERTonemap.hlsl):
- Data file `Data\Shaders\LiteShaders\LUTs\ColorGrading.json` (not shipped; the menu's Save creates it):
  `{ "TransitionSeconds": 5, "Interior": "<lut>.dds", "Places": { "<worldspace or cell EditorID>": "<lut>.dds" },
     "Weathers": { "0x<local id>~<plugin>" or "<EditorID>": "<lut>.dds" } }`
- Resolution: exterior = weather entry > worldspace entry > menu LUT; interior = cell entry > "Interior" > menu LUT.
  No file / no match = the menu LUT, i.e. the old single-LUT behaviour. Checkbox "Per weather / place LUTs" (on).
- Blend: weather change follows the sky blend (Bottled source of the weight); place change fades over
  TransitionSeconds (Bottled kDefaultLocationTransitionSeconds = 5); ResetHistory snaps.
- Shader: two LUTs (A = from, B = to) sampled and lerped; t5/t6 added for LUT B. These are ERTonemap's own
  per-pass bindings (bound only during its final draw, unbound after), not global slots.
- Menu (ER Tonemap > Colour LUT): shows current place / weather key / grade mix; pickers for "This weather",
  "This worldspace / interior cell", "All interiors", fade seconds; Save / Reload mapping.
- Log: `[ERTonemap] ...ColorGrading.json loaded: N weathers, M places`, `[ERTonemap] grade -> <lut> (place .., weather ..)`.
- Params cbuffer grew by one float4 (lutB); Lut.w now = "LUT A present".

Decision for the user: weather LUTs go beyond Bottled (it blocks them). Keep the 2-LUT crossfade (ER concept), or
restrict LUTs to places like Bottled and grade weathers with numeric ER Tonemap settings instead.

## (b) Heat Haze

Port of Bottled src/Features/HeatHaze.cpp/.h; HLSL unchanged (package/Shaders/HeatHaze/*, identical to Bottled
features/Heat Haze/Shaders/HeatHaze/*, already in the package). New src/Features/HeatHaze.cpp.
- Fire finder: Snow Cover's (Bottled SnowCover::IsWorldFireSource / CollectFireGeometry). SnowCover.cpp gained two
  forwarding functions `SnowCover_IsWorldFireSource` / `SnowCover_CollectFireGeometry` + friend declarations.
- Hook: detour at BSShaderAccumulator::RenderEffects entry, RelocationID(99940, 106585) (Bottled). Not hooked elsewhere
  in LiteShaders. Same gates as Bottled: not first person, main shadow scene node, not cubemaps, once per frame.
- Target: kMAIN (Bottled forwardRenderTargets[0]). Depth + b12 from SharedData::BindForPost (forward depth under
  Reverse-Z); PS compiled with TERRAIN_BLENDING when the depth view is R32_FLOAT (Reverse-Z mirror).
- Bindings only during its own draw (VS/PS b0, PS t0-t1, s0; b4-b6/b12/t17 via BindForPost). StateBackup + manual
  VS b0/b12 restore. No global slots.
- Shaders compile on the ShaderCompiler pool (no render-thread compile); hot reload aware.
- Defaults = Bottled: enabled, Strength 1.0, MaxDistance 2500. Settings key "HeatHaze".
- Log: `[HeatHaze] RenderEffects hook installed`, `[HeatHaze] shaders ready`.
- Not ported: dynamic resolution, GetNearestFireDistance (only Bottled Camera FX reads it).

## (c) Sharpen check (not implemented)

- Bottled: no post-process sharpen. Only RCAS (src/Features/Upscaling/RCAS/RCAS.cpp, features/Upscaling/Shaders/
  Upscaling/RCAS/RCAS.hlsl, FSR1 RCAS compute), run by Upscaling::ApplySharpening on DLSS output, HDR, before the tonemap.
  PostProcessing Composite has no sharpen.
- ER SharpenFilter_ppo (concept): 5-tap cross (centre + 4 neighbours) unsharp mask in the AA constant block.
- Place: in LiteShaders after ER AA (PostProcess::RunTonemap, LDR) before the UI; or HDR before the tonemap like Bottled.
- Cost: RCAS 5 taps / pixel, about 0.1-0.2 ms at 1440p on a mid GPU (one full-screen pass + a copy).
- Recommendation: port Bottled RCAS as a standalone compute pass after ER AA (LDR, so it does not sharpen bloom/HDR
  highlights twice), default off, strength slider. ER's 5-tap filter matches RCAS's footprint, so no extra ER code is needed.

## Tests

- compile_test: added PS_CASES HeatHaze/HeatHazePS.hlsl ([], [TERRAIN_BLENDING]) and new VS_CASES
  HeatHaze/HeatHazeVS.hlsl; `--only HeatHaze` 3/3, `--only ERTonemap` 7/7. No b6 change.
- Build: `xmake f -p windows -a x64 -m releasedbg -y` was needed first (the copy had no config: xmake picked mingw
  and failed on directxtk), then `xmake -y -j 4`: build ok, 0 warnings in project files (one in CommonLib's minhook).
- Untested in game: everything above.
