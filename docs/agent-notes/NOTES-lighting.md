# NOTES - lighting worktree (SSS + soft sun shadows)

No code changed in this worktree. No new slots, render targets, b13 ranges, descriptor bits or b6 offsets.
No Lighting.hlsl patch for the merger.

## (a) Skin subsurface scattering: BLOCKED (needs deferred infrastructure)

### What Bottled's SSS consumes (bottled-shaders)
- Runs in `Deferred::DeferredPasses` (src/Deferred.cpp ~393), after the opaque G-buffer pass and BEFORE the deferred
  composite adds specular / reflections. At that point the main target holds diffuse light only.
- Compute passes (src/Features/SubsurfaceScattering.cpp `DrawSSS`): t0 main colour (diffuse only), t1 depth,
  t2 `MASKS` (kRAWINDIRECT_PREVIOUS, R11G11B10), t3 `ALBEDO` (kINDIRECT, R10G10B10A2), t4 `NORMALROUGHNESS`
  (kRAWINDIRECT_DOWNSCALED). Prepass `DiffuseExtractionCS` divides albedo out; `SeparableSSSCS` (H+V) or Burley
  writes the result back into main via UAV. Default = Burley (SSMode 1), which always does albedo remove/reapply.
- Mask source: Lighting.hlsl (Bottled ~3880) under `DEFERRED && SSS && SKIN`:
  `Masks = (baseColor.a skin amount, profile human/beast, ...)` to SV_Target6; Albedo SV_Target3, Specular SV_Target4.
  `HasSoftLighting()` is turned off for those pixels (Bottled Lighting.hlsl 1010).
- Per draw: `BSLightingShader_SetupSkin` (SetupGeometry vfunc 6) only acts when `deferred->deferredPass`; sets
  `validMaterials` and the IsBeastRace extra bit.
- The G-buffer exists only because `Deferred::StartDeferred` swaps shadowState renderTargets[2..7] to Bottled-created
  targets (SRTM_CLEAR) at Main_RenderWorld_Start, overrides blend states, and `EndDeferred` restores them at
  Main_RenderWorld_BlendedDecals.
- Bottled has NO forward SSS variant. ER reference agrees on the shape: GXSssBlurX/Y read g_LightAccTexture (light
  accumulation without specular) + g_SSSTexture (profile id in .y) + depth, i.e. also deferred.

### What LiteShaders has
- Forward only: Lighting writes SV_Target0-2 (main, motion vectors, vanilla normal/TAA/SSR mask). `DEFERRED` is
  stripped (src/ShaderDefines.cpp header). No render-target swap anywhere (grep `setRenderTargetMode`: only the
  tonemap redirect, Hooks.cpp 571-575).
- Main colour already contains specular + fog; no albedo, no skin mask, no profile id.
- The dispatch point exists: RenderWorld -> BlendedDecals call site (ScreenSpaceGI.cpp 328, shared with ER fog / ER
  Reflections).
- ER skin (`LS_ER_SKIN`, ERMaterials.hlsli SkinDiffuse) already does wrapped diffuse + red scatter band in forward.

### Options (user decision)
1. Bottled-faithful partial G-buffer. Port StartDeferred/EndDeferred RT swap + OverrideBlendStates for the opaque
   window, create ALBEDO / SPECULAR / MASKS targets, add a forward variant of the DEFERRED outputs to Lighting, and
   split diffuse/specular (either main - specular on skin pixels, or a composite pass that re-adds specular + fog =
   Bottled's DeferredComposite). Every other opaque shader in the window (Grass, DistantTree, LOD, terrain, vanilla
   non-replaced draws) must write Masks = 0 or an occluder in front of a face inherits the skin mask.
   Cost: 3 full-screen targets (~44 MB at 1440p, ~100 MB at 4K) + 12 B/px extra MRT bandwidth on every opaque pixel;
   SSS compute itself is skin pixels only. Risk: high (this is most of a deferred renderer; touches LL, Reverse-Z,
   SSGI/ER fog ordering, cubemap and first-person passes, TAA mask target). Not done: the task forbids it.
2. Skin-only MRT bound per draw from the SetupGeometry hook + "main minus specular" in the SSS prepass. Cheaper, but
   NOT Bottled plumbing (Bottled binds the G-buffer for the whole pass), needs an invented occluder test (store skin
   depth, compare with final depth) and blurs fog into skin. Invented design: not done without approval.
3. Port Bottled's Skin feature (src/Features/Skin.cpp, features/Skin/Shaders/Skin/Skin.hlsli `CS_SKIN_SHADING`):
   forward, per-light Jimenez transmittance (`SSSSTransmittance`) + Burley diffuse + dual GGX. The replica already
   carries the CS_SKIN paths (Lighting.hlsl 598, 1757, 2415; LightingEval.hlsli 147, 218); needs Skin.cpp (SkinData
   in SharedData, b7 per-geometry, t71/t72/t74/t75/t99, _sk texture lookup). It REPLACES the skin BRDF, so it collides
   with LS_ER_SKIN (pick one or layer ER on top), and thickness comes from _sk maps (vanilla skins have none).
   No screen-space diffusion (shadow terminators stay sharp). Medium size, low runtime cost.
4. Keep LS_ER_SKIN wrap/scatter band as the forward SSS approximation (current state). If 1 or 2 is ever done, the
   wrap / band must be reduced on SSS pixels (Bottled turns soft lighting off there) or the scatter is counted twice.

## (b) Soft sun shadows: CHECK ONLY

### Current filtering
- Lighting replica does not filter: it point-reads the screen-space shadow mask, Lighting.hlsl:2113
  `shadowColor = TexShadowMaskSampler.Sample(...)`, used at 2913 (`dirDetailedShadow *= shadowColor.x`).
- The filter is in the Utility replica shadow-mask pass (RENDER_SHADOWMASK), byte-identical to Bottled's Utility.hlsl:
  Utility.hlsl:521-534 picks by SHADOWFILTER (engine descriptor bits 17-20, ShaderDefines.cpp:337-343):
  0 = single point test, 1 = one HW 2x2 PCF, 2 = 3x3 HW PCF (359), 4 = 8-tap spiral, 8 = 16-tap Poisson
  (`SampleShadowPCF`, 348), radius `ShadowSampleParam.z` (engine: fPoissonRadiusScale / iShadowMapResolution, 302),
  per-pixel rotation from IGN (495-499). Cascade 0->1 blend 538-557. Focus (actor) shadows 562-574.
- TLP profile: EnderalPrefs.ini iShadowFilter=3, iShadowMapResolution=2048, fShadowBiasScale=0.15, bUseTAA=0.
  iShadowFilter 3 most likely maps to SHADOWFILTER 8 (16-tap Poisson); the mapping is not verified.
- With TAA off SharedData FrameCount = 0 (SharedData.cpp:188), so the rotation pattern is static: no flicker, fixed
  grain in penumbrae.

### Bottled elsewhere
- Volumetric Shadows (not ported here): downsampled + Gaussian-blurred VSM of the cascades; Lighting uses it only for
  dirSoftShadow (soft / rim / back light) and for draws without the shadow mask, not for the main opaque shadow.
- ScreenSpaceShadows: contact shadows, no penumbra widening. TerrainShadows: heightmap upper/lower penumbra for
  terrain beyond the cascades. CapsuleShadows: actor capsules, ambient + strongest non-shadowing light (not the sun).
  Skylighting: sky visibility. LLF: local-light shadow filter scale only. No PCSS / blocker search anywhere.
- ER: CascadedShadow_PCF4 = 1 HW PCF tap, PCF9 = 4 dither-rotated HW PCF taps, plus a depth-aware screen-space blur
  (GXScreenSpaceShadow_Blur, ~13 depth taps). The _Soft variants are 0-byte files in the dump: no reference.

### Recommendation
None needed to match ER's sampling: 16-tap rotated Poisson already exceeds ER's 4 taps. If wider shadows are wanted,
the only Bottled-grounded route is the same Utility PCF: a radius multiplier on `ShadowSampleParam.z` in the
RENDER_SHADOWMASK path, normalised per cascade in world units (otherwise the softness jumps at the cascade seam).
Cost: zero extra taps (wider radius) or 2x mask-pass cost if taps go to 32. Risks: acne on sloped receivers as the
kernel grows (needs more slope bias, which then peter-pans), undersampled grain at large radii that TAA-off cannot
hide (static, not flickering), cascade seams. ER's depth-aware screen-space mask blur has no Bottled base: invented
plumbing, user decision.
