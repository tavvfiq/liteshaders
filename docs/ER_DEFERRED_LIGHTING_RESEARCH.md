# ER-style fully deferred lighting on top of Bottled's hybrid deferred: research

Status: research only, no code (decision 62, DECISIONS.md:303-309). Written 2026-12-03.
It assumes Bottled's hybrid deferred (src/Deferred.cpp/.h, DeferredCompositeCS) has already been ported to LiteShaders.
That port has not happened yet: LiteShaders is still forward-only (decision 4, DECISIONS.md:11-12).

**Path abbreviations**
- **BS** = `D:\Modding\bottled-shaders` (commit 61f728aab).
- **LS** = `D:\Modding\LiteShaders`.
- **ER** = `D:\Modding\eldenring-shaders\gxrenderershader.shaderbnd.dcx`.
- **ERF** = `D:\Modding\eldenring-shaders\gxflvershader.shaderbnd.dcx`.
- **CL** = `D:\Modding\commonlibsse-xmake\CommonLibSSE-NG\include\RE`.
- **SR** = `D:\Modding\skyrim_re`.
- **LLFsh** = `BS\features\Light Limit Fix\Shaders\LightLimitFix`.

**Evidence marks**
- *seen*: read in the source.
- *inferred*: follows from the data flow.
- *unverified*: not checked, or not checkable without running the game.

The ER files are decompiled FromSoftware shaders. They are used for concepts only and nothing is copied (decision 8).

---

## 0. Verdict

**Feasible, with limits.** Full deferred lighting for *everything* is impractical in Skyrim's engine. The practical target is:

- **Geometry:** opaque, non-skin, non-hair, non-eye world geometry drawn inside Bottled's deferred window (`StartDeferred` .. `EndDeferred`). That is architecture, statics, landscape, trees, grass, and basic True PBR.
- **Lights:** the sun, global point/spot lights, and shadowed point/spot lights.
- **Method:** all of it evaluated in **one compute pass** that reuses LLF's existing clusters. The pass slots in *before* SSGI/SSS/composite, so everything downstream of it is unchanged.

Everything else stays on the forward path, which has to stay anyway as the fallback (decision 62).

The four constraints that shape the design, none of which is a total blocker:

1. **No free render target.** All 8 D3D11 MRT slots are already used (BS src/Deferred.cpp:293-302). New per-pixel inputs must fit by changing formats (section 2.4).
2. **Per-object light rules have no screen-space equivalent.**
   - Portal-strict room filtering (LLFsh LightLimitFix.hlsli:63-80).
   - Per-draw `ShadowBitMask` (same file, :65-67).
   - Strict per-draw lights (:14-22).

   Interiors with portal-strict lights therefore keep those lights forward.
3. **Light-dependent material effects can't be evaluated from a G-buffer.** These are per-light parallax / normal-map shadows (BS package/Shaders/Lighting.hlsl:3206-3243), clear-coat refraction (:3197-3204), rim/soft/back-light textures (:2010-2013), hair, eyes and skin SSS ordering. Draws that need them stay forward-lit.
4. **The vanilla shadow mask (t14) only covers 4 channels, and only for receivers the engine picked** (section 3.3). Shadowed local lights in screen space should use Bottled's LLF local-shadow cache (LLFsh LightLimitFix.hlsli:28-37), not the mask.

---

## 1. Elden Ring's deferred lighting pipeline (from the dump)

### 1.1 G-buffer: 5 targets (seen, ERF GXFlver_ColDifSpcBumpEmiIbl_Gbuf_ppo.hlsl:198-202, outputs :258-277)

| RT | Contents | Evidence |
|---|---|---|
| 0 | World normal stored as `n*0.5 + 0.500489`. The 0.5/1023 bias points to a 10-bit target, so likely RGB10A2 (*inferred*). `.w` = coverage. | :258-261 |
| 1 | `.x` metallic; `.y` gloss (bump map blue channel); `.z` translucency / wrap scalar (Tr variants, ERF GXFlver_ColDifSpcBumpTrIbl_Gbuf_ppo.hlsl:176); `.w` occlusion (vertex colour R) | :262-265 |
| 2 | `.rgb` base colour; `.w` = instance `envData`/255, which selects one of 2 directional light sets | :266-269 |
| 3 | 0 except for Slod billboards | :270-273 |
| 4 | Emissive accumulation, initial value | :274-277 |

- Legacy spec/gloss materials are converted to metallic in the G-buffer shader. Metal is solved against F0 = 0.04 and albedo is divided by (1 - metal) (*seen*, :239-246).
- The instance data also carries a `dynamicLightDisable` field next to `envData` (:269). How it is consumed is *unverified*.
- **There is no material-ID channel.** The only per-material lighting inputs are RT1.z (one translucency scalar that serves foliage, skin and cloth) and RT2.w (light-set index).
- **"CMask" is not material classification.** GXLightCMaskArrange (ER GXLightCMaskArrange_ppo.hlsl:54-75) reads AMD GCN fast-clear metadata. GXLightComposite_CMaskDecode (:31-60) uses it to skip the emissive fetch on still-cleared 4x4 blocks. It is a bandwidth optimisation with no D3D11-on-PC equivalent, and LiteShaders has no reason to copy it.

### 1.2 Light accumulation: two paths with identical outputs

**Inputs.** Each light shader reads (*seen*, ER GXLightAcc_DPointLight1_ppo.hlsl:133-137):

| Register | Contents |
|---|---|
| t0 | GBuffer0 |
| t1 | depth |
| t3 | GBuffer1 |
| t4 | GBuffer2 |
| t32 | shadow/AO mask |

**Outputs** (*seen*, :251-258):
- SV_Target0 = diffuse irradiance **without albedo**.
- SV_Target1 = specular with F0 already applied.
- Both are multiplied by pre-exposure.
- Additive blending is *inferred*; blend states are not in the HLSL.

**Path (a): batched light draws.** 34 `GXLightAcc_*` variants, each fully unrolled:
- `DPointLight1..12`, `DPointLightShadowed1..4`
- `DSpotLight1..4`, `DSpotLightShadowed1..4`
- `DLineLight1..4`
- `DDirLight1`, `DDirLightShadowed1`, `DDirLightShadowed1_Cloud`
- `SpotLightMask1`, `SpotLightMaskShadowed1`

Up to 12 point lights share one draw. GXLightAcc_vpo (:39-49) passes a screen quad with a depth value (*seen*); using that depth to reject pixels is *inferred*. GXLightAccTransform_vpo (:3-6) transforms volume geometry, and spot shaders divide by w (DSpotLight1:165-166), so spots are light volumes (*inferred*).

**Path (b): tiled light lists evaluated in a full-screen pixel shader, not compute** (GXRend_TileBasedLighting_ppo.hlsl).
- Buffers: t59 indices, t60 per-tile lookup, t61 point lights, t62 spot lights (:126-129).
- Tile size is `FC_LightTile_Width` px (:166-170). Each tile stores 3 uints: offset, then point count and spot count packed 16/16.
- Empty tiles are discarded (:187-189).
- The `Sdw` variant adds shadowed lights.
- The shader that builds the tile lists is not in the dump. No min/max depth is computed in this pass.

**Light parameters** (*seen*):
- **Point:** position + 1/R², diffuse colour, specular colour, translucency params, type. The shadowed version adds 6 viewport scale/offsets, one per cube face in an atlas (DPointLight1:1-9, DPointLightShadowed1:9-11).
- **Spot:** a view-to-light matrix with a round cone falloff (DSpotLight1:237). An optional cookie texture is read at t24 (SpotLightMask1:235).
- **Directional** (`FC_DirLight[2]`, DDirLightShadowed1:102):
  - 4 directions, colours and specular colours per set.
  - Lights 3 and 4 are half-Lambert-squared fills (:351-352). This is the ER "light rig" LiteShaders already imitates in ERLightRig.hlsli.
  - Each light has its own SSAO weight (:232-233).

### 1.3 Shadows

- **Sun:** GXScreenSpaceCascadedShadow_{PCF4,PCF9,Soft} draws 4 cascades from one atlas (`ProjSpaceToShadowMatrix[4]`, PCF4:85) into a screen-space mask.
  - Cascade borders are dithered (:132,137).
  - `.w` holds the shadow (:160). `.xyz` holds depth packed into 3x8 bits for a later blur (:157-159).
- **Mask composite:** GXRend_CompositeShadowMask (:36-39) writes `.x` = SSAO and `.y/.z` = remapped GBuffer1.w material AO.
  - CompositeSeparatedShadowMask (:41) and its BlendPass1/2 (:53, :62) cross-fade a separately rendered near-field shadow into `.w` by camera distance.
  - Only **one sun shadow channel** exists. Local lights never use the mask.
- **Use:** every light multiplies by `min(mask.x, mask.y)` (DPointLight1:192). The sun also uses `.w` tinted by a shadow colour (DDirLightShadowed1:209-215). The cloud variant multiplies two cloud-shadow textures (`_Cloud`:218).
- **Local shadows:** one 2D atlas (t7) with 2x2 hardware PCF.
  - Spot: projection plus atlas viewport (DSpotLightShadowed1:246-255).
  - Point: a cube unrolled into 6 atlas viewports, face picked by the major axis (DPointLightShadowed1:241-248).

### 1.4 BRDF in the light pass (*seen*)

- **Specular:** GGX D with height-correlated Smith V, `0.5/(NL(NV(1-a)+a) + NV(NL(1-a)+a))` (DPointLight1:241,247).
  - Roughness = 1 - sqrt(gloss), widened by light size (:230-232).
  - Local lights have no Fresnel term (F0 only). The sun uses Schlick (DDirLightShadowed1:304-309).
- **Diffuse:** Lambert/pi with a distance-dependent wrap (DPointLight1:211-214,250). The sun uses `(N.L + 10t)/(1 + 20t)` when t > 0 (DDirLightShadowed1:251-252).
- **Translucency:** `Trans.x * ((1 - N.V)/2)^2 * sat(L.V)^(32 Trans.y) * t/(t+1)` (DPointLight1:220-222). One term serves foliage, skin and cloth.

### 1.5 Composite and ambient

- **GXEnvMapRegion\*:** box volumes (stencil pre-pass, [Stencil]:150-154) that alpha-blend ambient into the accumulation targets.
  - Diffuse comes from a 4-texture irradiance volume (t27-30).
  - Specular comes from a box-projected cubemap (`[Box][DiffSpcPcc]`:225-241, :300-369).
- **GXLightDeferredAO:** applies AO to the ambient terms and the split-sum ambient BRDF LUT `F0*A + B` (t39) to probe specular (:65-104). The `WithSsr` variant mixes in SSR (:103-112).
- **GXLightCmbAlbedo:** outputs `base * (1 - metal)` (:22-26). It is multiply-blended onto irradiance (*inferred*).
- **GXLightComposite:** `max(irradiance + specular + emissive, 0)`, plus a second target with emissive × a as the glow source (:28-41).

### 1.6 ER pass order (*inferred* from the data flow)

1. G-buffer.
2. ScreenSpaceCascadedShadow writes mask.w.
3. Separated-shadow blends into mask.w, then CompositeShadowMask writes mask.xyz.
4. EnvMapRegion volumes write ambient irradiance and specular.
5. DeferredAO(+SSR) applies AO and the ambient BRDF.
6. DDirLight(Shadowed/Cloud), full screen, additive.
7. Local lights, either batched GXLightAcc draws or TileBasedLighting(+Sdw), additive.
8. CmbAlbedo multiplies diffuse irradiance by albedo.
9. LightComposite writes the HDR scene and the glow target.

**What LiteShaders takes from ER:**
- Diffuse and specular are accumulated *separately*, with albedo applied once.
- One translucency scalar instead of material IDs.
- AO weighted per light term.
- The sun shadow is resolved to a screen-space mask first.
- Local shadows come from one shared map store addressed per light.
- ER itself moved to tile lists for many lights.

---

## 2. What Bottled's hybrid provides, and what is missing

### 2.1 Targets (BS src/Deferred.h:9-14, created in Deferred.cpp:144-155, bound in Deferred.cpp:293-306)

| Slot | Engine target reused | Format | Written by the Lighting PS (BS Lighting.hlsl) |
|---|---|---|---|
| SV0 | kMAIN | engine (*unverified*) | **forward-lit diffuse**: ambient × albedo + direct diffuse (sun + lights) + emissive and other extras (:3831-3834, encoded :3933) |
| SV1 | kMOTION_VECTOR | engine | motion vectors (:3838-3848) |
| SV2 | NORMALROUGHNESS = kRAWINDIRECT_DOWNSCALED | R10G10B10A2_UNORM | octahedral view-space normal (Common/GBuffer.hlsli:14-21); `.z` = 1 - roughness; `.w` = stochastic 0/1 coverage (:3862, :3901-3904) |
| SV3 | ALBEDO = kINDIRECT | R10G10B10A2_UNORM | `indirectLobeWeights.diffuse * vertexColor` (:3588, :3850) |
| SV4 | SPECULAR = kINDIRECT_DOWNSCALED | R11G11B10_FLOAT | forward specular: direct lights + vanilla env specular (:3556, :3849, :3935) |
| SV5 | REFLECTANCE = kRAWINDIRECT | R11G11B10_FLOAT | `indirectLobeWeights.specular` (+ wetness) (:3853, :3861) |
| SV6 | MASKS = kRAWINDIRECT_PREVIOUS | R11G11B10_FLOAT | x/y = SSS strength and class (skin/beast, PBR foliage 2 / subsurface 3); z = ambient luminance in YCoCg (:3874-3895) |
| SV7 | MASKS2 = kRAWINDIRECT_PREVIOUS_DOWNSCALED | R16_UNORM | 1 - vertexAO (:3897-3899; Deferred.cpp:154-155) |

**When they are written:**
- `Main_RenderWorld_Start` (the first opaque batch) calls StartDeferred. It binds the targets, clears them, runs the feature prepasses and swaps in G-buffer blend states (Deferred.cpp:276-323, 897-905).
- `Main_RenderWorld_BlendedDecals` runs terrain blending and fur shells, then the blended decals into the G-buffer, then EndDeferred, then DeferredPasses (Deferred.cpp:907-941).
- Water renders after that (comment at :940).
- Which draws are in the window is decided by the `Deferred` descriptor bit while `deferredPass` is set (BS src/State.cpp:1426-1427). The Effect, DistantTree and Sky shaders get the same bit (:1466-1479). Grass is always DEFERRED (RunGrass.hlsl:14).
- **Blending:** RT1..7 inherit RT0's blend state. Normals (RT2) and motion vectors (RT1) are forced to SRC_ALPHA blending (Deferred.cpp:567-589). Every other target therefore blends exactly like the colour target.

**DeferredPasses order** (Deferred.cpp:325-515):
1. Copy the final depth (:351-353).
2. SSGI (:377-380), then SSR (:382-383), then SSS blur of Main (:391-393).
3. Dynamic cubemaps update (:395-397), then capsule shadows (:401-403).
4. **DeferredCompositeCS** (:410-483), then post (:508-514).

**What the composite does** (BS package/Shaders/DeferredCompositeCS.hlsl):
- Reads Main as `diffuseColor` (:154) and Specular (:155).
- With SSGI, it removes the ambient share using Masks.z (:216-254). What remains (direct light) is multiplied by `sqrt(multiBounceSSGIAo)` (:255), and the AO-weighted ambient is added back (:260-261).
- Adds `reflectance * (cubemap / IBL / SSR)` (:275-390).
- Converts to scene space, then aerial perspective (:394-399).
- Writes Main and the vanilla-encoded normal (:471-472).

### 2.2 Sun shadow inputs Bottled already has

- **Engine screen-space shadow mask** kSHADOW_MASK (CL B/BSShaderRenderTargets.h:28). The Lighting PS samples it at t14 through a VPOS/dynamic-resolution transform (BS Lighting.hlsl:2087-2094). Channel 0 is the sun (SR RENDER_VANILLA.md:604; CL B/BSShadowLight.h:86).
- **Bottled's mask filter:** a depth-aware filter that runs in `PostPrepass` when the mask was rendered this frame (BS src/Features/ScreenSpaceShadows.cpp:429-434). Mask detection is in BS src/State.cpp:228-235.
- **Cascade data for compute use:** `Deferred::CaptureDirectionalShadowMap` keeps the engine's sun shadow array (Deferred.cpp:679-706), and `CopyShadowLightData` uploads the cascade matrices to t98 (:646-677).
- **Screen-space contact shadows** (bend) as a screen texture (Lighting.hlsl:2905-2925).

### 2.3 What full deferred lighting is missing

| Missing | Why | Proposed source |
|---|---|---|
| **A "deferred-lit" bit per pixel** | Forward-lit and deferred-lit draws share the window, and the light pass must skip forward-lit pixels or lights are counted twice | flag bits in the repacked Masks2 (2.4) |
| **Specular F0 / tint** | Reflectance is `indirectLobeWeights.specular` (an environment-BRDF weight that includes envMask and MaterialData scaling, Lighting.hlsl:3478-3483), not F0 | scalar specular intensity in Masks2 + tint from Reflectance's chroma (approximation, prototype) |
| **Pure albedo** | ALBEDO = the indirect diffuse weight. For ENVMAP / MULTI_LAYER_PARALLAX / EYE it includes `envColor` (Lighting.hlsl:3549-3557) and the PBRLightingScale (:3581). Lighting it directly would brighten envmapped materials | route ENVMAP/MLP/EYE draws to forward in phases 1-2, or stop adding envColor to the stored albedo (changes SSGI/IBL; needs its own A/B) |
| **Wrap / translucency scalar** | ER RT1.z. LiteShaders' rig and materials use `wrap` (ERLightRig.hlsli:99; Lighting.hlsl:3489-3500 in LS) | Masks2 channel |
| **Sun self-shadow** (parallax, normal-map shadows, terrain parallax, VSM detail) | Needs material textures and tangent-space UVs. For the *one* sun direction it can be precomputed forward and stored | Masks2 channel (sun only; point lights lose per-light parallax shadow, section 4) |
| **Skinned flag** | LLF local shadows offset skinned receivers (`localShadowSkinned`, Lighting.hlsl:3120-3124); the ER character fill is SKINNED-only | flag bit |
| **Room index** | Portal-strict lights are filtered per draw by `RoomIndex` (LLFsh LightLimitFix.hlsli:17, 70-80) | **no channel left**: portal-strict lights stay forward (3.2) |
| **Light accumulation buffer** | Not needed: one compute pass that loops over all lights per pixel can write `diffuse*albedo` and specular straight into Main / Specular | no new target |

### 2.4 Fitting it into 8 MRTs

All 8 slots are used (Deferred.cpp:293-302) and dual-source blending can't be combined with MRT. So the only free room is a format change. Proposal (+2 B/px):

**MASKS2: R16_UNORM → R8G8B8A8_UNORM**

| Channel | Contents |
|---|---|
| x | 1 - vertexAO (as now; 8 bits instead of 16, *verify banding*) |
| y | sun self-shadow (parallax × NMS × terrain-parallax) |
| z | wrap / translucency (ER RT1.z analogue) |
| w | flags × (1/255): bit0 DeferredLit, bit1 Skinned, bit2 Foliage, bit3 SpecIntensityIsMetal, … |

Specular intensity has no channel left in this layout. Two options:

- **(a)** Steal Masks.x/y on non-SSS pixels. Masks.y is already a class code (2 = foliage, 3 = subsurface, Lighting.hlsl:3891), so class codes 4+ can mean "deferred lit, x = spec intensity".
- **(b)** Widen Masks2 to RGBA16_UNORM (+6 B/px instead of +2).

Prototype (a) first: it keeps VRAM flat.

**Blending hazard:** Masks2.w goes through RT0's blend state (Deferred.cpp:567-577). Flags interpolated by alpha-blended decals turn into garbage. Two rules address it:
- Every blended draw inside the deferred window must be DeferredLit (decals then blend albedo/normal and get lit by the light pass, the way ER lights decals inside the G-buffer).
- Forward-lit draws in the window must be opaque or alpha-tested.

That way flags only ever blend 1-over-1 or are overwritten.

---

## 3. Engine side

### 3.1 Getting every light Skyrim would apply

**ShadowSceneNode** (CL S/ShadowSceneNode.h):
- `activeLights` +0x130 (:52), `activeShadowLights` +0x148 (:53).
- `sunLight` / `cloudLight` / `sunShadowDirLight` (:62-64).
- `shadowLightsAccum` +0x230 (:72), holding this frame's shadow-map owners. The sun takes the first slots (SR engine/LIGHTS_SHADOWS_SKY.md:89).

**LLF already gathers lights.**
- LS src/Features/LightLimitFix.cpp:461-535 (`UpdateLights`) walks `activeLights` and `activeShadowLights`, filters hidden / zero lights, applies `lodDimmer` and ISL, sets room bits for portal-strict lights, and sets a shadow-mask channel only when the light is in `shadowLightsAccum` (the stale `maskIndex` guard, :498-517). It uploads up to 1024 `LightData` to PS t35.
- Bottled's version (BS src/Features/LightLimitFix.cpp `UpdateLights` ~726, walks at 821/824) also adds particle lights, lightning and the local-shadow index.
- **The light struct** is LLFsh Common.hlsli:38-52: colour, fade, radius, fade zone, size bias, positionWS, room flags, light flags, shadow mask index, local shadow index, source radius.
- **Culling:**
  - ClusterBuildingCS / ClusterCullingCS on a (W/64)×(H/64)×32 log-depth grid (LS LightLimitFix.cpp:7-8, 112-113; LLFsh LightLimitFix.hlsli:43-61).
  - Lists are at t36, the grid at t37.
  - Per-cluster cap is 256 in the shader (Common.hlsli:8) with an average budget of 128 in C++ (LS LightLimitFix.cpp:113).

**The deferred light pass needs no new gathering.** It binds t35-t37 to CS and calls the same `GetClusterIndex` + `lightGrid` / `lightList` walk the forward PS uses (BS Lighting.hlsl:3110-3147).

The vanilla per-draw path, for comparison:
- `BSRenderPass::SetLights` puts the directional light first, then shadow lights, then point lights, unsorted (SR engine/LIGHTS_SHADOWS_SKY.md:187-204).
- The PS reads `min(7, NumLightNumShadowLight.x)` point lights and 4 shadowed lights from PerGeometry b2 (BS Lighting.hlsl:662-676, 2016-2017).
- **LLF already removes that path in the world:** `NumStrictLights = 0` in the world, the vanilla loop is compiled out under LIGHT_LIMIT_FIX (Lighting.hlsl:3046), and global lights are dropped from per-object lists by the ValidLight hooks (LS docs/LLF_PORT.md).

### 3.2 What screen space loses: per-object light rules

`LightLimitFix::IsLightIgnored` (LLFsh LightLimitFix.hlsli:63-80) uses two per-draw constants from b3:
- `ShadowBitMask`: is this shadowed light enabled for this object?
- `RoomIndex`: is this portal-strict light in this object's room?

A compute pass has no object identity.

- **Portal-strict lights** must stay in the forward loop: the CS skips lights with `PortalStrict`, and the forward PS keeps evaluating only those. In exteriors almost all lights are global, so this costs little. In interiors it means only part of the lighting moves. Storing a per-pixel room index would remove the limit but needs ≥ 7 bits that the layout in 2.4 doesn't have.
- **ShadowBitMask** goes away once shadowed lights use the local-shadow cache (3.3). The shadow map itself then decides visibility for every pixel.

### 3.3 Shadowed point / spot lights in screen space

**How the engine stores them:**
- **Types:** FOV < π → `BSShadowFrustumLight` (spot); π ≤ FOV < 2π → hemisphere parabolic; ≥ 2π → omni dual-paraboloid with 2 maps (SR engine/LIGHTS_SHADOWS_SKY.md:128-134, 236).
- **Shadow storage:** depth target kSHADOWMAPS (CL B/BSShaderRenderTargets.h:178), a Texture2DArray (BS Utility.hlsl:293-296; CL R/RenderTargetData.h:20-27). Both paraboloid halves sit in one slice, split at v = 0.5 (LLFsh LightLimitFix.hlsli:157-172).
- **Projection:** `BSShadowLight::shadowmapDescriptors[i].lightTransform` / `.shadowmapIndex` (CL B/BSShadowLight.h:24-49, 84).
- **Budget:** `AccumulateShadowLights` accepts at most 4 shadow lights, including the sun (SR engine/LIGHTS_SHADOWS_SKY.md:33-36, 230). That leaves 3 local shadowed lights outdoors and 4 indoors (BS LightLimitFix.cpp:1393-1396).

**Vanilla's screen-space form already exists: the 4-channel shadow mask.**
- One channel per shadowed light, sun = 0 (SR RENDER_VANILLA.md:604).
- It is written by Utility RENDER_SHADOWMASK / SPOT / PB / DPB (BS Utility.hlsl:8, 701; SR RENDER_RE.md:111).
- Whether the mask pass is full-screen or a re-draw of receiver geometry per light is *unverified*. RENDER_VANILLA says full-screen, but the mask VS takes `PositionMS` and alpha-test inputs (Utility.hlsl:60-66), which points to a re-draw. If it is a re-draw, mask channels are only valid on receivers. That is why the forward shader also needs `ShadowBitMask`.

**Recommendation: use Bottled's LLF local-shadow cache, not the mask, for shadowed local lights in the CS.**
- It copies engine shadow slices into a persistent Texture2DArray (LLFsh LightLimitFix.hlsli:28-37, t102/t103), with spot / hemisphere / omni projection and rotated PCF (`GetLocalShadow`, :127-187).
- It is world-position based, so it works unchanged in screen space.
- It keeps shadows for lights that lost an engine slot this frame.

This matches ER's design: one shared shadow store, addressed per light (1.3).

Upstream context: CS PR #2757 "feat(llf): cache local light shadows" was merged 2026-10-12 into `dev`. Its author described it as "not built or tested in game" (https://github.com/community-shaders/skyrim-community-shaders/pull/2757, read 2026-12-03). LiteShaders has not ported it yet (LS src/Features/LightLimitFix.cpp:19). **This is a prerequisite for phase 3.**

The sun in screen space is easier:
- The mask's channel 0 is already screen-space and gets Bottled's filter.
- For pixels whose draw lacks `DefShadow|ShadowDir` (Lighting.hlsl:2892), the forward path samples the cascades directly (VSM / `ShadowSampling::GetLightingShadow`, :2880-2887). The CS can do the same from world position using t98 + the captured array (Deferred.cpp:646-706).
- **Risk:** sample t14 with exactly the forward UV transform, VPOSOffset + dynamic resolution (Lighting.hlsl:2090-2092), and `iShadowMaskQuarter` (SR RENDER_VANILLA.md:609). Otherwise shadows will be misaligned.

### 3.4 Stopping the forward shader from also lighting (no double counting)

**No new permutation bit is available.** Lighting pixel-descriptor bits 3-8 are taken by Bottled (TruePbr, Deferred, LandscapeSeams, FurShells, FurShellsDepth, Reflections), bits 9-23 are vanilla, the technique uses 24-28, and 29-31 are taken (BS src/ShaderCache.h:687-719).

Recommended: **a runtime flag, not a permutation.**
- Add an `ExtraShaderDescriptor` bit, `DeferredLights`. Bottled already routes runtime flags this way (InWorld, IsReflections, IsBeastRace, AdditiveLighting; BS Deferred.cpp:889, 955; Lighting.hlsl:3881, 3902).
- The C++ side sets it per draw when the draw is in the deferred window, in the main world (not reflections, not first person), and eligible (section 4).
- In the DEFERRED variant the PS then `[branch]`es on it:
  - skip the directional light's diffuse / specular / transmission;
  - skip the cluster loop, except for `PortalStrict` lights;
  - write the Masks2 flags.

  A uniform branch costs nearly nothing and adds no new shader-cache entries.
- The vanilla 7-light loop is already gone under LIGHT_LIMIT_FIX (:3046).

**The directional light still arrives through PerGeometry c0/c1.** Skipping it in the PS is enough; nothing in the engine needs patching. Engine-side alternatives: clamp `n` in `BSRenderPass::SetLights` 107490 (SR engine/LIGHTS_SHADOWS_SKY.md:179), or zero `NumLightNumShadowLight`. Both are global and hit forward draws too, so they are not recommended.

**Additive extras stay forward** (sun only): wetness film specular, clear-coat, glint, rim/sheen. Direct specular is a sum, so a lobe that needs material data can stay in the PS while the CS adds the base lobe. Point lights cannot do this split per light, which is why those draws stay forward-lit for point lights in phase 2.

---

## 4. What stays forward, and how the two paths coexist

| Stays forward-lit (for some or all lights) | Why (evidence) |
|---|---|
| Everything after EndDeferred: water, alpha-blended geometry, effects/particles (lit through LiteShaders' ER rig and LLF particle patches) | outside the G-buffer window (Deferred.cpp:927-940) |
| Hair | drawn twice, once alpha-tested deferred and once alpha-blended forward (open-shaders PR #1018 description, https://github.com/alandtse/open-shaders/pull/1018, read 2026-12-03); Marschner / CS_HAIR_SHADING lobes (Lighting.hlsl:3181-3184) |
| Eyes | EYE: env + special specular; ALBEDO contains envColor (Lighting.hlsl:3549-3557) |
| Skin (FACEGEN / SKIN / SSS) | SSS blurs **Main before the composite** (Deferred.cpp:391-393). The deferred light pass must run before DrawSSS, or skin direct light is not scattered. LiteShaders' ER skin model (ERMaterials.hlsli:65-96) is dual-lobe plus a scatter band: keep forward in phases 1-3; optional later |
| Fur shells | rendered in their own deferred step (Deferred.cpp:919-921); shell normals bent (Lighting.hlsl:2192-2195) |
| Vanilla rim / soft / back-lighting materials | need TexRimSoftLight per light (Lighting.hlsl:2010-2013) |
| True PBR coat / interlayer parallax / glint / fuzz / two-layer | coat terms per light (Lighting.hlsl:3071-3104, 3197-3204) |
| Parallax / complex-material / landscape parallax & NMS shadows **for point lights** | per-light tangent-space ray march (Lighting.hlsl:3206-3243). Sun: stored self-shadow. Points: either drop the term (visible loss on PBR parallax) or keep the draw forward |
| ENVMAP / MULTI_LAYER_PARALLAX until the albedo fix lands | albedo contaminated with envColor (2.3) |
| Portal-strict interior lights | room filter per draw (3.2) |
| Reflection cubemaps, inventory / menus, first person | outside the main world pass. Whether first person runs inside the deferred window is *unverified*: its hook only sets InWorld (Deferred.cpp:981-987) |
| LOD | no point lights in the forward path either (`!defined(LOD)`, Lighting.hlsl:3045). The sun on LOD could go deferred later; low priority |

**How they coexist visually.**

1. **Same BRDF code in both paths.** The CS includes the same functions the PS uses: `ERBRDF::*`, LLF `GetAttenuation` / `GetSphereLightRoughness`, the replica's direct-light evaluation. A forward-lit rock and a deferred-lit wall then differ only where the G-buffer quantises inputs: 8-bit F0, 10-bit normal, 10-bit gloss. ER's own normal precision is 10 bits too (1.1).
2. **Same inputs downstream.** The light pass writes exactly what the forward PS wrote: direct diffuse into Main, direct specular into Specular, in the same encoding (PreExposure::EncodeScene, Lighting.hlsl:3933-3935). SSGI, SSS, composite ambient subtraction, capsule shadows and aerial perspective then see the same inputs as today.
3. **Same shadows.** Both paths use the same cascades, mask, screen-space contact shadows and local-shadow cache.
4. **A parity debug view** (section 6) shows the per-pixel difference while toggling the runtime flag.

---

## 5. Mapping the ER BRDF / light rig onto a screen-space pass

| LiteShaders piece | Inputs it needs | Available in screen space? |
|---|---|---|
| `ERBRDF::SpecularLobe`, `WidenRoughness`, `Vis_Hammon`, `WrapDiffuse`, `Transmission` (LS package/Shaders/LiteShaders/ERBRDF.hlsli:13-57) | N, V, L, roughness, NdotX, wrap | **Yes, include as is.** The file declares no resources or cbuffers (:4). `LightWiden` is a static the caller sets per light (:16), so the CS sets it around the sun exactly as Lighting.hlsl does (LS Lighting.hlsl:3064-3069) |
| `ERMaterials::GGXSpecular` (vanilla, ERMaterials.hlsli:116-125) | shininess → roughness, SpecularColor, Glossiness, `LiteParams::Spec` | Partly. The G-buffer has 1 - roughness (NR.z). F0 = Spec.z × SpecularColor × Glossiness must be precomputed in the PS and stored as spec intensity + tint (2.3). The function itself takes `DirectContext` / `MaterialProperties` from Lighting.hlsl (:50-51), so the CS needs a small adapter that builds those from the G-buffer |
| `ERMaterials::FoliageDirect` (:102-111) | N, L, V, vertexColor (tree AO), Foliage params | Yes, if Masks2.z = wrap and the Foliage flag are set. The tree-AO thickness can be folded into the stored wrap value |
| `ERMaterials::SkinDiffuse/SkinSpecular` (:65-96) | shininess, spec colour, glossiness, detailed vs soft shadow split | Stays forward (section 4) |
| `ERRig::Evaluate`: opposite light (ERLightRig.hlsli:166-173) | N, V, F0, roughness, wrap, ao, occlusion, key light colour | Possible, but **stays in the PS**. It is not a scene light, so it cannot be double counted. It depends on Skylighting diffuse visibility and vertex AO that the forward pass already has (LS Lighting.hlsl:3503-3519). Moving it gains nothing in phases 1-3 |
| Rig fills (ERLightRig.hlsli:175-181) | reshape the *ambient* term | Must stay forward: the composite reasons about ambient through Masks.z (DeferredCompositeCS.hlsl:216-261) |
| Character fill (ERLightRig.hlsli:183-189) | SKINNED only | Forward (actors are skin / forward-heavy anyway) |

**AO per light, the ER way.** ER multiplies every light by `min(SSAO, materialAO)` and the sun by a per-light SSAO weight (1.2). Bottled currently applies `sqrt(multiBounceSSGIAo)` to whatever direct light is in Main (DeferredCompositeCS.hlsl:255), and LiteShaders' rig uses per-light AO weights (ERLightRig.hlsli:109-113). With the light pass before the composite, Bottled's behaviour is unchanged by default. A per-light AO weight (`LiteParams`) can then be applied inside the CS, which the forward path could not do cheaply for clustered lights.

---

## 6. Candidate architectures (D3D11), costs at 2560×1440

Pixels: 3,686,400. One 4 B/px target = 14.7 MB. **All cost figures are estimates** from data size, bandwidth and instruction counts. None is measured. The real numbers come from LiteShaders' performance overlay and GPU timestamps on the user's machine.

### A. Light volumes / batched quads (ER path a)

- **How:** draw a sphere / cone, or a quad batch of up to N lights, per light, with additive blending into diffuse and specular accumulation targets, then multiply by albedo.
- **Cost:** each light re-reads the G-buffer (~24 B/px) and does a read-modify-write on two accumulation targets (~16 B/px) per covered pixel. Example: 20 lights each covering 30% of the screen gives 6 overlapping layers × 3.69 Mpx × 40 B ≈ **0.9 GB/frame, about 2 ms at ~500 GB/s**, plus a draw per light or batch. ER reduces this by batching up to 12 lights per draw.
- **New resources:** 2 accumulation targets (+29.5 MB).
- **Rejected:** most bandwidth, new geometry and draw plumbing, and Bottled has nothing like it to follow.

### B. Tiled compute with per-tile depth bounds (ER path b, Wicked's 32 px tiles, SR RENDER_WICKED.md:92)

- **How:** one CS reads depth into 16×16 tiles, computes min/max depth, culls lights into groupshared memory, and shades each pixel once.
- **Cost:** G-buffer read once. Culling is ~0.05-0.1 ms.
- **Drawback:** duplicates LLF's culling, and tiles that span a depth edge (foliage against sky) bloat their lists. The clustered paper reports clustered shading has better worst-case behaviour at depth discontinuities (Olsson, Billeter, Assarsson, "Clustered Deferred and Forward Shading", HPG 2012, https://www.cse.chalmers.se/~uffe/clustered_shading_preprint.pdf; summary via search, the PDF text was not extracted, read 2026-12-03).

### C. Clustered compute reusing LLF's clusters (recommended)

- **How:** one `DeferredLightingCS`, 8×8 threads, as the composite uses (DeferredCompositeCS.hlsl:140). Per pixel:
  1. Read the G-buffer.
  2. Skip pixels without the DeferredLit flag.
  3. Evaluate the sun.
  4. Walk `lightGrid` / `lightList` (t36/t37) for this pixel's cluster, skipping PortalStrict lights.
  5. Read-modify-write Main and Specular.
- **Culling:** none new; LLF already runs it every frame for the forward path (LS LightLimitFix.cpp:537-560).
- **Prior art:** this is also what Bottled / CS LLF does for forward ("clustered over deferred", LLF Nexus page https://www.nexusmods.com/skyrimspecialedition/mods/99548, read 2026-12-03). The deferred CS just moves the existing loop.
- **Weakness:** clusters are 64 px, so lights per pixel can be overestimated in dense towns. If profiling shows that, add a per-tile depth-bounds refinement or drop to 32 px clusters (an LLF setting).
- **Read-modify-write budget per pixel:**

| Resource | Bytes |
|---|---|
| depth | 4 |
| NR | 4 |
| Albedo | 4 |
| Reflectance | 4 |
| Masks | 4 |
| Masks2 | 4 |
| shadow mask | 4 |
| Main read+write | 16 (RGBA16F; Main format *unverified*) |
| Specular read+write | 8 |
| **Total** | **≈ 52 B/px ≈ 192 MB/frame ≈ 0.4 ms at ~500 GB/s** (floor; caches and early-outs help) |

- **ALU estimate:**
  - Sun with cascade PCF ≈ 200-300 instr/px ≈ 0.1-0.2 ms.
  - Point lights ≈ 80-120 instr per light-pixel; an average of 4 lights/px ≈ 0.1-0.3 ms.
  - The worst case grows linearly with lights per cluster (cap 256).
- **VRAM:** +7.4 MB (Masks2 R16 → RGBA8). No accumulation buffers.
- **What it saves:** the forward PS stops running the light loop for every *shaded fragment*, including overdraw. Alpha-tested geometry is not in the z-prepass (Deferred.cpp:347-349), so foliage and grass overdraw is where the savings are. How much is *unverified*; Skyrim is often CPU / draw-call bound, and deferred lighting does not reduce draw calls.
- **Real gains:**
  - The same BRDF for all lights.
  - Point lights on every deferred-lit surface, including grass. Vanilla does not light grass with point lights; for that community note, see the ENB Light Nexus page https://www.nexusmods.com/skyrimspecialedition/mods/22574, read 2026-12-03.
  - Per-light AO.
  - A base for ER-style light shaping later.

**Where it runs:** in `Deferred::DeferredPasses` right after the final depth copy (Deferred.cpp:352-353) and **before** SSGI (:365-380) and SSS (:391-393). Every later pass then sees exactly what forward lighting produced before. Folding it into DeferredCompositeCS would be smaller, but it would skip SSS and change SSGI inputs, so it is rejected.

Bindings:
- PerFrame at CS b12, already bound (Deferred.cpp:333-336).
- LLF t35-t37: today they are PS-bound by SharedData; they must also be bound on the CS.
- Local shadows t102 / t103.
- Sun data t98, which today is only PS-bound (Deferred.cpp:675-676).
- Main and Specular as UAVs. Specular currently has only RTV + SRV bind flags (Deferred.cpp:147), so it needs UNORDERED_ACCESS added.

---

## 7. Phased plan

Prerequisites:
- Bottled hybrid deferred ported (decision 62).
- LLF in LiteShaders on Bottled's version.
- For phase 3, the local-shadow cache.

Each phase ships behind its own toggle, off by default, with the forward path untouched.

### Phase 1: sun only

**Scope:**
- Eligible draws: DEFERRED variant, main world, not reflections. Not SKIN / FACEGEN / HAIR / EYE / fur. No rim / soft / back lighting. Not ENVMAP / MLP. True PBR without coat / fuzz / glint / two-layer. Landscape is included: terrain parallax goes into the stored self-shadow.
- PS (DeferredLights runtime flag): skip the directional light's diffuse and specular (keep its wetness / coat extras as additive forward lobes); write Masks2 (vertexAO, sunSelfShadow, wrap, flags) and spec intensity.
- CS: sun = shadow (mask channel 0, or cascades when the draw lacked DefShadow|ShadowDir) × screen-space contact shadows × cloud shadows × self-shadow × PhysSky transmittance. Same BRDF functions; LightWiden set as in LS Lighting.hlsl:3064-3069.

**Verification:**
- (a) A parity debug view: a developer debug CS computes |Main_forward - Main_deferred| for the same frame (toggle → capture → diff), logs the mean / max error per frame in the LiteShaders log, and shows a heat map. Target: mean < 1/255 on eligible pixels, with differences only at G-buffer quantisation.
- (b) A DeferredLit-flag view, checked in exterior daylight, dusk, overcast and under trees.
- (c) A double-count probe: force both paths on and confirm the sun-lit brightness exactly doubles on eligible pixels and nowhere else.
- (d) Timing from the perf overlay, before and after.
- The user runs the game; never launch it from tooling.

### Phase 2: point and spot lights (global, unshadowed)

**Scope:**
- CS walks the LLF cluster list and skips `PortalStrict` and shadowed lights.
- PS skips the same set in the cluster loop.
- Point lights on deferred-lit draws lose per-light parallax / NMS shadows. Either accept that (listed in the changelog) or exclude parallax PBR draws.

**Verification:**
- A lights-per-pixel heat map, which also catches cluster overflow at the 256 cap.
- A parity diff in a night exterior town (torches, braziers) and in an interior with portal-strict lights. Rooms must not leak: portal-strict lights are still forward.
- The double-count probe from phase 1, applied to the clustered loop.
- A grass check: grass now receives point lights (the expected change).
- Timing in a dense-light cell.

### Phase 3: shadowed point and spot lights

**Scope:**
- Port Bottled's LLF local-shadow cache (t102 / t103, LocalShadowCopyCS).
- CS evaluates shadowed lights with `GetLocalShadow` (LLFsh LightLimitFix.hlsli:127-187), using the Skinned flag for receiver offset.
- `ShadowBitMask` gating is dropped for deferred pixels.

**Verification:**
- A debug view comparing CS local-shadow visibility to the engine mask channel for a light that has a slot.
- A cell with more than 3 shadowed lights outdoors / 4 indoors: no light goes black or jumps when engine slots rotate. This tests the stale-`maskIndex` history (LS LightLimitFix.cpp:498-517, and the 0.10.12 sun flicker in STATE.md).
- Spot cone edges and the paraboloid seam at v = 0.5.

### Later, optional

- Skin direct light in the CS before DrawSSS.
- Per-pixel room index, which needs a channel.
- The ER opposite light in the CS.
- Albedo without envColor, so ENVMAP draws can join.
- Tile depth bounds.

---

## 8. Risks and hard blockers

| Risk | Severity | Mitigation |
|---|---|---|
| MRTs full (Deferred.cpp:293-302) | **hard constraint** | format repack (2.4). If repacking fails, the only alternative is a second geometry pass, which is not worth it |
| Per-object light rules (rooms, ShadowBitMask, strict lights) | **hard limit for interiors** | portal-strict lights stay forward; shadowed lights move to the local-shadow cache |
| Per-light material effects (parallax / NMS per light, coat, rim / soft / back, hair, eyes, skin) | limits coverage | those draws stay forward; sun-only extras stay as forward additive lobes |
| ALBEDO is not albedo for ENVMAP / MLP / EYE (Lighting.hlsl:3549-3557) | wrong brightness | keep those draws forward until stored albedo is fixed with its own A/B |
| Colour spaces: Main is pre-exposed scene space, and the PS mixes scene and linear (Lighting.hlsl:3602, 3933; DeferredCompositeCS.hlsl:154, 184). The sun-flicker history under Linear Lighting (STATE.md, 0.10.12) | subtle mismatch, flicker | the CS reuses the PS's ColorManagement calls in the same order; parity diff in phase 1 |
| t14 UV transform (VPOSOffset, dynamic resolution, iShadowMaskQuarter) | misaligned sun shadows | copy Lighting.hlsl:2090-2092; check in the diff view |
| Blended decals blending flag bytes | double or missing light under decals | rule: every blended draw in the window is DeferredLit (2.4) |
| Mask pass is a receiver re-draw (*unverified*) | unshadowed light on non-receivers if the mask were used | phase 3 uses the local-shadow cache, not the mask |
| First person inside or outside the deferred window (*unverified*) | first-person arms lit twice or not at all | the DeferredLights flag is never set for first-person draws until checked |
| LiteShaders not yet on Bottled deferred; local-shadow cache not ported (LS LightLimitFix.cpp:19); upstream cache is new (merged 2026-10-12, "not tested in game" per its PR) | schedule | phases gated on those ports |
| GPU savings unproven; Skyrim often CPU-bound | the feature may cost more than it saves | measure in phase 1; keep the forward toggle; justify by look and grass point lights, not frame rate |

**Plainly: is it impractical?** Fully deferred for *all* geometry and *all* lights, yes. Hair, eyes, skin SSS, per-light parallax, blended geometry, water, effects, reflection cubemaps, menus and portal-strict interiors all resist it, and Skyrim's per-object light rules have no per-pixel equivalent without G-buffer room that does not exist.

Deferred sun + global lights + cached local shadows for opaque world geometry is practical. It reuses Bottled plumbing that already runs: G-buffer, composite slotting, LLF clusters, the local-shadow cache, cascade capture, and the shadow mask filter. It is also how ER itself splits the work: deferred opaque, forward transparent.

---

## 9. Prior art (web, read 2026-12-03)

- **CS Light Limit Fix:** clustered forward chosen over deferred for scalability; credits pezcode/Cluster, Adria-DX11 and "Practical Clustered Shading". https://www.nexusmods.com/skyrimspecialedition/mods/99548 (page marked "Pre-1.4 Only").
- **CS PR #2757**, LLF local shadow cache: Texture2DArray, one slice per cached light, rotated PCF, t102 / t103, merged 2026-10-12. https://github.com/community-shaders/skyrim-community-shaders/pull/2757
- **CS PR #2969**, depth-aware shadow-mask filter, "ported from Bottled-Shaders". https://github.com/community-shaders/skyrim-community-shaders/pull/2969
- **open-shaders PR #1018**, hair sun shadow from the deferred pass, stored in Masks.y. https://github.com/alandtse/open-shaders/pull/1018
- **ENBSeries:** its "deferred" mode drives ENB's own effects and particle / fire lights (the changelog lists complex particle / fire lights and their shadows; v0.361 / v0.364). No source; internal design *unverified*. http://enbdev.com/mod_tesskyrim_v0479.htm
- **Olsson & Assarsson, "Tiled Shading"** (JGT 2011): tiled deferred reads the G-buffer once, so it is compute-bound rather than bandwidth-bound. https://www.cse.chalmers.se/~uffe/tiled_shading_preprint.pdf
- **Olsson, Billeter, Assarsson, "Clustered Deferred and Forward Shading"** (HPG 2012): better worst case than tiled at depth discontinuities. https://www.cse.chalmers.se/~uffe/clustered_shading_preprint.pdf
- **No public Skyrim project** was found that moves direct (sun / point) lighting to a screen-space pass on top of CS / Bottled deferred (search 2026-12-03).
