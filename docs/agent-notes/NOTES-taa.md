# ER Temporal AA (feature `ERTemporalAA`) - agent notes

Off by default. Menu group "Post-processing" (before ER Anti-Aliasing / ER Sharpen).

## Files
- new `src/Features/ERTemporalAA.cpp` - feature, hooks, resolve pass.
- new `package/Shaders/LiteShaders/ERTemporalAA.hlsl` - clean-room resolve (`main`) + debug views (`DebugMain`).
- `src/SharedData.cpp` - `GameTAA()` / `FrameCount` also report TAA on while ER TAA drives the engine jitter.
- `src/Menu.cpp` - `{ "ERTemporalAA", 5 }` in the group table.
- `tools/compile_test.py` - PS_CASES entry (`[]`, `ENTRY=DebugMain`).
No Bottled-derived shader touched, so no patch.

## Hooks (all from Bottled `src/Features/Upscaling.cpp` PostPostLoad :660-692)
| hook | address | Bottled | check before writing |
|---|---|---|---|
| Main_UpdateJitter (call site) | `RelocationID(75460, 77245) + Select(0xE5, GOG 0x133 / Steam 0xE2, 1.7.99+ 0x133)`; AE 1.7.104 = +0x133 | :667, thunk :1834-1839, ConfigureTAA :1042-1048 | in .text, E8, call target in .text |
| Main_PostProcessing (call site) | `RelocationID(100430, 107148) + Relocate(0x1F0, 0x1E7)` | :672-673, thunk :1857-1893 | in .text, E8, call target in .text |
| MenuManager::DrawInterfaceStart (entry detour) | `RelocationID(79947, 82084)` | :664, `src/Hooks.cpp:864-874`, :1373 | target in .text, Detours refuses what it cannot relocate |

Note: the brief said "Select(0xE5, GOG 0x133, AE 0xE2)". Bottled's `Util::VersionedRelocation::Select(se, ae, ae1799)`
(`src/Utils/VersionedRelocation.h:17-24`) is called as `Select(0xE5, isGOG ? 0x133 : 0xE2, 0x133)`: on AE 1.7.99+ (our 1.7.104)
the offset is 0x133 for both stores; 0xE2 is AE 1.6.x Steam only. LiteShaders' `hook::Select` has the same argument order.
All three are verified before anything is written; any mismatch throws -> feature fails, logged, nothing patched.
No other LiteShaders code hooks these IDs (grep 75460/77245/100430/107148/79947/82084: none).
Bottled has no call-target check for these sites, so "calls the expected target" is reduced to "calls into the game's code".

Engine flag: `ImageSpaceManager::GetRuntimeData().BSImagespaceShaderISTemporalAA->taaEnabled` (Bottled `Utils/Game.cpp:203-219`).
This project's CommonLibSSE-NG has the same `UNK_BSImagespaceShaderISTemporalAA { shader, _UI, _Water, bool taaEnabled @0x18 }`
at runtime-data 0x1F0 (`ImageSpaceManager.h:309-315, :439`). VR is not built.

Behaviour while disabled / failed: every thunk calls the original only. When the feature turns off (or fails) the
flag is restored at the next jitter update to the value it had before we took it over.
Inactive also in Main Menu / Loading Menu, and when the post-process master switch is off.

## Pipeline order (one frame)
1. Main_UpdateJitter: `taaEnabled = true` -> engine jitters the projection, renders motion vectors / TAA mask.
2. World pass: opaque + decals -> (ERVolumetricFog composite at RenderWorld->BlendedDecals, SSGI, deferred composite,
   ER deferred lights, ER AO, ER Reflections) -> water / alpha / effects (Heat Haze at RenderEffects).
3. Image-space before post: vanilla volumetric lighting apply ("in between volumetric lighting and post processing").
4. **Main_PostProcessing thunk: ER Temporal AA resolve on kMAIN**, then `taaEnabled = false`, original called (vanilla
   ISTemporalAA skipped), `taaEnabled = false` afterwards.
5. Inside the original: ISHDR hook -> `PostProcess::Run` (ER Atmosphere 50, ER Light Shafts 100) -> `RunTonemap`
   (ER Tonemap incl. bloom) -> ER Anti-Aliasing -> ER Sharpen. (Bottled shows ISHDR runs inside this call: it redirects
   kFRAMEBUFFER around it, Upscaling.cpp:1880-1889.)
6. MenuManager::DrawInterfaceStart: flag false during the menu draw, then restored.

## Conventions (evidence: vanilla replica `package/Shaders/ISTemporalAA.hlsl`)
- Motion vector: UV-space offset from this pixel to its position last frame, `prevUV = uv + mv` (:277); length compared
  against `128 * TexelSize` (:446-447), so UV units. Read at the closest-depth pixel of the 3x3 (:177-236).
- Depth: `FrameBuffer::ToStandardDepth` (only flips under `REVERSE_Z`). `D3D::DepthSRV()` already returns the forward
  mirror under Reverse-Z, so the resolve reads standard depth (0 near, 1 far) without the define.
- t4 maskTex `.xy`: kTEMPORAL_AA_MASK (inferred: Bottled reads `renderTargets[kTEMPORAL_AA_MASK]` as `float2 TAAMask`,
  Upscaling.cpp:1557, EncodeTexturesCS.hlsl:9/97 `reactive = x * 0.1 + y`). Vanilla rejects history when `.y` is above
  `ThresholdParams.w` (:437-440), `.x` gates its alpha-aware output. Meaning: per-pixel "do not trust history" written by
  effects/particles; y strong, x weak. Used here exactly as Bottled's reactive mask: weight *= 1 - saturate(x*0.1 + y).
- t5 alphaTex `.z`: the normal target's TAA-mask channel (kNORMAL_TAAMASK_SSRMASK, Bottled reads `.z` of
  `forwardRenderTargets[2]` as the transparency/composition mask, Upscaling.cpp:1558). Not used: under LiteShaders
  Deferred slot 2 is replaced by the normal-roughness target, and vanilla only uses it for an output-path switch.
  The slot bindings t4/t5 of the vanilla pass are inferred from formats and Bottled's use, not observed in a capture.
- Pre-exposure: kMAIN is NOT pre-exposed. LiteShaders never writes `PreExposure` / `PreExposureHistoryRatio`
  (only defaults 1.0, `SharedData.h:63-66`), so no history rescale. kMAIN holds Skyrim's gamma-ish HDR, or linear under
  Linear Lighting; the log2 blend and YCoCg range work on either.

## Resolve (ERTemporalAA.hlsl, pixel shader, full-res, kMAIN-shaped history)
3x3 load: YCoCg box and cross min/max averaged (rounded box) + closest depth -> dilated velocity -> prevUV.
History: Catmull-Rom 5-tap (or bilinear). Off-screen prevUV -> weight 0. History limited to the range by clip toward the
box centre (default) or per-channel clamp. Weight = historyWeight x motion agreement
`(1px + min(|v|,|vPrev|)) / (1px + max(...))` (ER compares current and previous motion at the reprojected point) x
(1 - engine mask). Blend `exp2(lerp(log2(cur), log2(hist), w))` (ER blends log2 colour). NaN/Inf -> current colour.
Writes history[cur]; copied to kMAIN; kMOTION_VECTOR copied for next frame. History weight default 0.9 (no value in
ER/Bottled; ~10 frame memory).
Reset: first frame after takeover, resize / format change, `Feature::ResetHistory`, leaving a loading screen
(new cell / teleport), any frame without a resolve, texture recreation. Debug views use a separate texture, so the
real history is not polluted.
Cost: 1 full-screen PS (9 colour + 9 depth loads, 5 history taps, 1 prev-motion tap) + 2 copies. Perf scope "Post/ERTemporalAA".

## Settings
`enabled` (false), `historyWeight` 0.9 [0.5..0.98], `clipMode` 1 (0 clamp / 1 clip), `sharpHistory` true,
`debugView` 0 (1 velocity, 2 history weight / rejection, 3 clamp amount). Tooltips on all.

## bUseTAA / DisableVanillaTAA
Bottled sets `bUseTAA:Display = false` at DataLoaded (Upscaling.cpp:593, "Fix screenshots fix from Engine Fixes") so its
own `taaEnabled` writes are the only driver. Not needed here: the user's INI already has bUseTAA=0, and Bottled's own
kTAA mode proves the engine jitters on `taaEnabled` alone with bUseTAA=0. With bUseTAA=1 the feature still works (the
vanilla resolve is skipped each frame; flag restored when ER TAA is turned off), so we do not write the user's INI.
Vanilla FXAA: no hook; the menu warns when bFXAAEnabled is on (as ER Anti-Aliasing does).

## SharedData (noise animation)
`SharedData.cpp` now: `temporalAA = bUseTAA || ERTemporalAA_Active()`. Consumers: `data.FrameCount` (shadow PCF rotation
ShadowSampling.hlsli, IGN dithers in Lighting/Effect/RunGrass/Water/Sky/DistantTree, ISApplyVolumetricLighting dither,
SSS, SSGI gi.cs / diffuseGI / specularGI, ERDeferredLightsCS, ViewAtmosphere, ExponentialHeightFog) and
`SharedData::GameTAA()` (ERAOShadows.cpp:359 noise index). All want "animate when a TAA averages it" - correct now.
FrameCountAlwaysActive unchanged.

## Jitter and LiteShaders' own passes (grep CameraViewProj vs Unjittered)
- Same-frame screen traces with the jittered `CameraViewProj` against this frame's (jittered) depth: ERAO contact shadows
  (ERAOResolveCS:58), ER Reflections (:119), ERFog particle lookup (ERFogParticle.hlsli:30). Correct as is.
- Position reconstruction with `CameraViewProjInverse` from jittered depth (ERDeferredLightsCS, ERFog, ERAO, ERAtmosphere,
  ER Reflections): correct.
- Temporal reprojection (ERAO, ERVolumetricFog): previous = snapshot of `CameraViewProjUnjittered` (c12), current
  reconstructed with the jittered inverse -> up to 0.5 px offset; negligible at half-res AO / froxel fog. Not changed.
- SSGI uses `CameraPreviousViewProjUnjittered` (Bottled). Unchanged.
- ER Light Shafts projects the sun with jittered `CameraViewProj` and runs after the resolve: the ray origin wobbles by
  <= 0.5 px per frame under a wide radial blur. Not clearly wrong; not changed.
Nothing found that is clearly wrong.

## Ghosting risks (no motion vectors)
Particles, effects, water surface, sky / clouds, precipitation: their motion vectors are the background's (or zero).
Effects that write kTEMPORAL_AA_MASK lose their history (mask). Everything else relies on the neighbourhood clip: a
moving bright particle over a dark background is pulled back within a frame or two, but faint translucent layers can
smear slightly. Raise "Neighbourhood limit" to Clip and lower History weight if trails show.
Menus: Bottled's interface-draw hook turns the flag off; whether all UI3D renders (inventory model) happen inside
MenuManager::DrawInterfaceStart is not verified here. The resolve also skips RenderToUI calls and runs once per frame.

## Not verified (needs the game)
- Runtime: hooks installing on 1.7.104 (log lines "[ERTemporalAA] Main::UpdateJitter at base+..."), the engine actually
  jittering with bUseTAA=0, kTEMPORAL_AA_MASK contents, visual quality. Never launched.
- When the resolve is skipped while forcing (camera snapshot older than 2 frames), that frame is shown jittered and
  unresolved and the next frame resets history.
