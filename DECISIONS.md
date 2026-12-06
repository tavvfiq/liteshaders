# Decisions

1. **Reuse CS replica HLSL instead of writing vanilla shader replicas.** Thousands of lines of research;
   personal use, GPL-3.0 compatible. Synced by tools/sync_cs_shaders.py; source commit in package/Shaders/CS_SOURCE.txt.
2. **D3D shader objects only, vanilla BSGraphics objects stay "current".** Same path CS uses when vanilla has the
   permutation: engine keeps writing constants with vanilla constant tables (replica keeps vanilla cbuffer layouts),
   so no reflection/constant-table/buffer-pool code is needed. Consequence: CS-only descriptor bits (TruePBR,
   Deferred, LandscapeSeams, FurShells, Reflections, DetailMaps) are never set, because vanilla has no object for them.
3. **FeatureData (b6) = zeroed 64 KB buffer.** With every CS feature off, its contents only need to be zero;
   64 KB (D3D11 max) covers any layout, so the CS feature struct list never has to be mirrored.
4. **Forward rendering only.** CS deferred path (Deferred.cpp) is not ported; the replica's forward branches are used.
   SUPERSEDED 2026-12-03 by 62: forward was a starting shortcut, never a reasoned choice.
5. **0.1.0 replaced Lighting only; 0.2.0 adds every forward class** whose replica reads nothing beyond vanilla slots +
   b4/b5/b6/b12/t17 (audited from fxc binding tables). Utility (shadows) ships off by default: a wrong permutation
   there breaks every shadow. Grass only on AE 1.7.99+ (older runtimes need CS's PerGeometry PS rebinding hook).
   **ImageSpace not supported**: per-shader files/name-resolved descriptors, and the replica assumes 1.7 constant
   layouts that CS fixes for older runtimes with ~10 vtable hooks.
6. **Menu input from engine InputEvents** (DirectInput), like CS; WndProc is not hooked.
7. **Tonemap owner skips vanilla ISHDR** (CS Effects11 approach) and is disabled on main/loading menus.
   Consequence: vanilla imagespace modifiers that ISHDR applies (cinematic tint/fade, vanilla bloom) are not shown
   while the owner is enabled; the ER feature provides its own exposure/bloom/grading.
8. **ER content = clean-room techniques**, never decompiled FromSoftware code (eldenring-shaders repo is reference only).
9. **No VR.** VR needs stereo paths in replica HLSL + different offsets.
10. **Elden Ring code that cannot be ported is imitated, not ported.** ER shaders depend on ER vertex formats,
    bindless instance data and matbin parameters. Concepts are re-built on Skyrim data: skin = Facegen/FacegenRGBTint
    techniques, foliage = TREE_ANIM, grass wind on top of vanilla wind, light shafts/haze/LUT as post passes.
11. **Replica edits as patches** (tools/patches) so CS re-syncs never lose them; every edit sits behind an LS_ER_*
    define, so the replica is byte-identical in behaviour with the feature off.
12. **b13 = LiteShaders tunables** for replica shaders (free in every class LiteShaders compiles).
13. **Post passes use a main-camera PerFrame snapshot** (first-person rendering overwrites the engine buffer after the world pass).

## Skylighting + IBL (forward-only CS ports)

14. **Skylighting ported without shadow-cascade visibility.** Probe volume, height-map capture (zenith every 7th),
    UpdateProbesCS, PS t50-t52 and CS's four engine hooks are ported as-is (src/Features/Skylighting.cpp). Dropped:
    CopyShadowLightData / CaptureShadowCascadeSRV (CS Deferred) and the ShadowBitmask/ShadowVisibility volumes. Without
    them the probe shadow visibility is always 1 and SKYLIGHTING_SHADOW_VIS would light every soft/rim/back-lit
    (foliage) surface fully, so tools/patches/21-skylighting-forward.patch skips that define under
    LS_SKYLIGHTING_NO_SHADOW_VIS: foliage keeps its vanilla shadow. The vanilla rain/snow mask is the engine's own
    RenderOcclusion (called first, unchanged) instead of CS's re-implementation; the occluder filter only replaces
    vanilla while the skylighting map renders. The alpha-group pool guard is always installed (it only acts where
    vanilla would overrun the pool); the pool is grown to 1024 only when Skylighting is enabled at game start.
15. **IBL pinned to DALC + Sky.** No Dynamic Cubemaps and no DDS assets: DALCMode 2, UseStaticIBL 0, EnvIBL (t76)
    never built and left unbound, EnableReflectionFallback 0 (it fades a dynamic env capture that does not exist here,
    and with DALC as "env" it would drop vanilla ambient past 1024 units). One DiffuseIBLCS dispatch per frame over
    the engine's sky reflections cubemap -> t77. The replica's `!DYNAMIC_CUBEMAPS -> #undef IBL` guard is lifted by
    tools/patches/20-ibl-forward.patch under LS_IBL_FORWARD (the forward IBL paths compile and read nothing from DC).
16. **Framework additions for them:** Feature::InstallHooks (kPostPostLoad, only with shader-replacement hooks),
    Feature::Prepass (CS Main_RenderWorld_Start call site, before the first opaque batch, once per main world pass;
    unbinds OM like CS PrepassPasses), Feature::FrameBoundary (Present, after the menu),
    SharedData::BindForCompute (uploads a dirty b6 immediately so the dispatch and this frame's draws agree, binds
    CS b4-b6 + engine PerFrame b12). Hook helpers IsCall/CallSite/Select moved to Hook.h.
17. **make_patch.py diffs against pristine + earlier patches**, so several patches can touch one file (Lighting.hlsl,
    RunGrass.hlsl carry 10/20/21). Both features are opt-in (enabled=false by default) until tested in game.

## Screen Space GI (forward CS port)

18. **SSGI = CS's pre-NRD Screen Space GI (bottled-shaders a4085e248^), applied one frame late.** HEAD's version needs
    NRD. The compute passes (package/Shaders/LiteShaders/SSGI, our files, not synced) run at CS's
    Main_RenderWorld_BlendedDecals call site (RelocationID(99938, 106583) + 0x319/0x308, E8-verified; opaque + decals
    done, water not started) on kMAIN depth/colour + kMOTION_VECTOR. Without a deferred composite, the replaced
    Lighting/RunGrass PS apply the result to ambient in the NEXT frame (tools/patches/30-ssgi-forward.patch, LS_SSGI):
    reproject by the pixel's motion vector, reject when the stored view Z differs by more than 4% (setting), then
    ambient * (SSGI visibility / vertex AO) + IL, in linear (CS DeferredCompositeCS math). ExtraShaderDescriptor bit 31
    (LiteShaders-only, CS stops at 22) is set from the first opaque batch to the decal call, and only when the previous
    frame produced a result, so first person, water, alpha, menus and the frame after a reset keep vanilla ambient.
19. **SSGI normals come from depth**, not the engine normal target (mixed encodings, may hold SSR colour):
    normalFromDepth.cs.hlsl, best-of-neighbours cross product on the full-precision kMAIN depth.
20. **SSGI radiance is the forward kMAIN**, which already holds last frame's IL: bounces accumulate (CS's deferred
    radiance does not). GI strength is clamped to <= 1 (CS allows 6) to keep the loop gain below 1.
21. **b13 has one HLSL declaration** (LiteShaders/LiteParams.hlsli): fxc rejects two cbuffers on b13 in one shader,
    so ERMaterials (bytes 0..111) and SSGI apply params (112..127, SharedData::SetLiteParams offset) share it.
    PS t46-t49 (free in Lighting, RunGrass and all their includes) carry AO / IL Y / IL CoCg / view depth, bound
    by SharedData::Bind and nulled before the compute passes write them. Dropped vs CS: NRD, composite, cubemap /
    Skylighting / IBL fallbacks, Effects 11, terrain blending, reverse-Z, GI specular, dynamic resolution. Vanilla
    SAO is switched off while the feature runs and restored after. Opt-in (enabled=false) until tested in game.

## Linear Lighting (0.3.0)

22. **Linear Lighting ported with CS's CPU-side colour conversion.** The engine uploads colours already multiplied by
    linear scalars (fade, LOD dimmer, emissive/specular scale, water lighting), so decoding on the GPU would apply the
    sRGB curve to those scalars too (a half-faded light would drop to ~22%). The six Unmap call sites, the DALC colours
    (converted before the engine builds its ambient matrix) and the UI3DSceneManager RenderToUI flag follow CS
    exactly; every site is byte-verified first, any mismatch leaves Linear Lighting unavailable (logged).
23. **Linear Lighting is active only when it cannot mix colour spaces:** feature on, shader replacement on, every scene
    class replaced (Lighting, Grass, Sky, Water, BloodSplatter, Effect, Particle, DistantTree) and a tonemap owner
    running (ER Tonemap). CS has the same "own tonemapper" requirement. A switch clears the shader cache, the
    reflections cubemap and temporal history (auto exposure). Main/loading menus and RenderToUI scenes get a
    passthrough instead of the tonemap (CS replica ISHDR behaviour).
24. **Not ported from CS Linear Lighting:** ACEScg, Effects11/ENB, game-gamma override (shader default 1.6 = CS
    default), Light Limit Fix linear-light flag, SkySync sun override, and the ImageSpace volumetric-lighting colour
    conversion (CS only does it when ImageSpace is replaced; LiteShaders keeps vanilla ImageSpace, so god rays add an
    sRGB colour to the linear buffer).
25. **SSGI reprojection goes through the previous camera.** The apply step projects the pixel's previous-frame position
    with CameraPreviousViewProjUnjittered (same as the motion vectors) and compares the stored depth with that previous
    view depth; comparing with the current view depth rejected most of the screen whenever the camera moved.
    IL amount and source brightness are capped at 1 because the forward radiance input already contains last frame's
    IL (loop gain must stay <= 1). Grass passes vertex AO 1 (CS composite). Known deviations from CS's deferred
    composite: no multi-bounce AO term or sqrt(AO) on non-ambient diffuse, IL added before the gamma-space albedo
    multiply, radiance includes specular and fog. Bit 31 is cleared at the decal call; a reflection draw inside
    RenderWorld before decals (unverified) would reproject with the wrong camera.

## Fog fix + contact shadows (0.4.0)

26. **ImageSpace is replaced per shader, pixel shader only, after a runtime layout proof** (src/ImageSpaceShaders.cpp).
    Under Linear Lighting the vanilla ISSAOComposite blended the raw sRGB fog colour into the linear scene (a white
    veil; the replicated Lighting PS leaves fog to that composite whenever the engine says so, Lighting.hlsl
    FrameParams test). Full ImageSpace support (CS: ~100-entry name table + rebuilt constant tables) is still not
    ported. Instead a whitelist (ISSAOComposite) gets the CS replica pixel shader with the engine's own macros
    (BSImagespaceShader::GetShaderMacros) + ENABLE_LL, only while Linear Lighting is active. The vanilla VS, objects
    and constant tables stay; the swap is accepted only if every used b2 variable sits at the vanilla constant-table
    offset of the same name (psConstantNames), no other per-shader cbuffer is used, and every PS input is a vanilla
    VS output (OSGN parsed from VertexShader::rawBytecode). Vanilla bytecode in shaders011.fxp is stripped (no
    RDEF), so the check can only run in game; a failure keeps vanilla and logs the reason once.
27. **Settings: classesVersion 2.** ImageSpace was saved as false while unsupported; older files ignore that one
    value so the new default (on) applies once. Saved files from 0.4.0 keep the user's choice.
28. **Contact shadows run in Feature::Prepass and are applied forward** (REMOVED 0.27.7, see 75) (src/Features/ScreenSpaceShadows.cpp,
    tools/patches/40-sss-forward.patch). CS computes them at the same point (PrepassPasses -> PostPrepass) from the
    z-prepass depth copy, but applies them in its deferred composite (forward CS only uses them on hair). The patch
    enables the deferred block in the forward Lighting PS (LS_SSS_FORWARD), weighted by a depth match against the
    z-prepass copy at t17 (same test CS uses for hair) and zero outside the main world / reflections, so fragments
    that are not the prepass surface keep their shadow. Grass and distant trees use CS's own forward code. Dropped:
    shadow-mask filter, reverse-Z, terrain-blending depth, dynamic resolution. A contact-shadow setup or compile
    failure throws (Feature::Fail drops the define): an unbound t45 reads 0 = no sun on every exterior surface.
29. **InReflection is set around cubemap renders** (BSCubeMapCamera vtable 0x35, as CS Deferred.h). Before 0.4.0
    LiteShaders never set it, so cubemap faces ran the main-view paths (fog left to the composite, screen-space
    inputs read at face pixels). Now the replica's reflection branches run as in CS.
30. **ER Tonemap auto exposure is partial and asymmetric** (0.4.2). Full auto (adapted average -> 0.18) lifted
    dim authored weathers (Whiterun fog under Linear Lighting: ~+1.5 EV) into a flat white veil; with auto exposure
    off the same frame looked like vanilla fog (user screenshot 2026-12-01). The EV correction is now
    (log2(key) - adapted) x strength, clamped to [-max darkening, +max brightening]; defaults 0.5, -2 EV, +0.5 EV.

## True PBR (0.5.0)

31. **LiteShaders now creates engine shader objects, but only for PBR pixel shaders.** DECISIONS 2/5 ("D3D shaders
    only; never set CS-invented descriptor bits") held because every replica permutation had a vanilla object. The
    CS TruePbr bit (Lighting bit 3) has none. Instead of CS's full custom-object cache, BeginTechnique hands the
    engine the same descriptor without TruePbr/AnisoLighting (it binds the matching vanilla technique: vanilla VS
    object, input layout, constant tables), and SetPixelShader replaces the pixel object with a LiteShaders-owned
    BSGraphics::PixelShader (ShaderCache::GetPSObject: CS CreatePixelShader - replica reflection, CS's Lighting PS
    name->index table, the engine's per-size constant buffers). The engine's SetupTechnique/Geometry and our
    SetupMaterial write through that object's table. Objects are pinned for the process lifetime (the engine keeps
    them as "current" across frames; cache clears and hot reloads never free them). Until a PBR object is compiled
    the draw uses the vanilla shaders (no invisible meshes), as everywhere else in LiteShaders.
32. **GetPixelTechnique is replaced (CS) but stays vanilla while PBR cannot render** (feature off, Lighting replacement
    off): the TruePbr bit then never reaches a lookup, and GetRenderPasses does not set it. NIF/decal/landscape
    conversion to PBR materials happens whenever the hooks are installed; a PBR landscape material is never passed to
    the vanilla SetupMaterial (its layout differs); standard PBR materials fall back to the vanilla material path.
    The byte check before replacing GetPixelTechnique fails the feature if another plugin already patched it.
    Landscape quads become PBR only while PBR renders, and a PBR landscape draw waits (skipped) until its pixel
    object and VS are compiled. A PBR draw whose Specular-stripped vanilla permutation is missing retries with
    Specular (the engine only needs a vanilla technique to bind; the PBR object replaces its PS).
33. **Not ported from CS TruePBR:** PBR grass (BSGrassShader hooks + RunGrass TruePbr technique + the grass-from-
    lighting-property hook), local-map PBR (Utility TruePbr, BSLightingShaderProperty 0x2C: Utility is not replaced
    by default), the texture-set / material-object editors and JSON save, verbose JSON logging, Interior Sun,
    Subsurface Scattering hand-off, Landscape Seams / Snow Cover / Terrain Blending interactions.
    Forward-path fixes in tools/patches/50-truepbr-forward.patch: ER Materials are not compiled into TRUE_PBR
    permutations (PBR keeps CS shading; ERMaterials.hlsli does not compile against PBR MaterialProperties) and the
    thin-surface contact-shadow branch gets the forward depth-match weight (DECISIONS 28).

## DLL name (0.5.1)

34. **Shipped as CommunityShaders.dll, plugin name LiteShaders.** PGLite 2.4.0 checks for a loaded module named
    `CommunityShaders.dll` (UTF-16 string beside "TruePBR is off: it needs Community Shaders") and otherwise disables
    itself. Only the file name changes (xmake `set_basename`); version-resource InternalName/ProductName and the SKSE
    plugin name stay LiteShaders so log/settings/cache paths are stable. Side effect: every mod that probes
    `CommunityShaders.dll` now takes its CS branch (Better Deformation, RELight, Faster Shadows, Faster Objects, and
    if enabled Theo's Render Pipeline / GPU SMP Physics, which hook or call into real CS and must stay off). Our own
    CS guard compares the module handle with this DLL's.

35. **Utility on by default (0.5.2).** Reverses the opt-in part of decision 5 after the user's runtime A/B: PBR
    armour drew white with vanilla Utility and correctly with the replica. classesVersion 3 drops a saved Utility
    value from older files once, as classesVersion 2 did for ImageSpace.

## 0.6.0

36. **Light Limit Fix ported forward with ISL (CS parity).** Foundation port allowed by the ER-style rule. Vanilla
    point-light setup skipped only for replica techniques; ValidLight/GetLuminance/skipped-setup act only while LLF is
    enabled, not failed and Lighting replaced. Known (= CS): vanilla fallback draws get no global point lights; lists
    persist until cell reload after turning LLF off. Details: docs/LLF_PORT.md.
37. **CS particle lights not ported (user).** ER particles receive light (rig, local lights, froxel volume) and do not
    emit it; effects that should light the world use real lights (LIGH / NIF), now uncapped by LLF.
38. **ER rig + BRDF on by default, True PBR included.** Opposite light off in interiors (fake interior sun); glints
    and thin-surface PBR keep CS shading. docs/ER_MATERIALS_DESIGN.md.
39. **ER AO + contact shadows replace the CS ports at runtime**, applied per rig light (ER FC_SsaoWeight idea), not
    as a final multiply. CS SSGI / ScreenSpaceShadows stay in the tree (patches 30/40) and stand down while the ER
    versions run; removal after in-game confirmation. Own sun march, not the Bend sweep. docs/ER_AO_SHADOWS_DESIGN.md.
    ER AO + ER contact shadows USER-CONFIRMED 2026-12-04; CS contact shadows removed in 0.27.7 (75), SSGI kept (75).
40. **ER fog off by default** until water fog is suppressed and ER Atmosphere is coordinated; it runs only with
    Linear Lighting + the ISSAOComposite replacement (the place vanilla fog is dropped).

## Reverse-Z + performance ports (0.7.0)

41. **Reverse-Z ported from Bottled as a boot-latched foundation, off by default.** Fixes distant LOD z-fighting
    (24-bit depth: ~90 units of resolution at 150k units with near 15; terrain LOD vs object LOD tie and TAA jitter
    flips the winner each frame; Bottled, which has it on, does not flicker - user-confirmed). Off until in-game
    checks of the forward mirror: draws outside SetDirtyStates and vanilla ImageSpace constants derived from the
    camera are unverified. Near-plane override and viewport bias not ported. docs/REVERSEZ_PORT.md.
42. **Forward mirror instead of REVERSE_Z replicas for vanilla readers.** LiteShaders replaces one ImageSpace shader,
    so non-replica draws/dispatches get a `1 - depth` R32_FLOAT copy plus an un-reversed PerFrame, switched per draw
    from SetDirtyStates; LiteShaders' own passes request the same views. Forward classes are forced replaced while
    active; the sky waits for its replica (logged once per permutation).
43. **Grass Optimizations ported as a foundation (Bottled), on by default.** Bucket code near-verbatim behind
    Compat.h; bucket CB at VS b3 (b13 is LiteParams) so ER wind / ER AO / LLF / rig stay on instanced grass. The
    13-byte draw-loop patch is applied only while active, swapped at Present, reverted on failure
    (FailedFrameBoundary) and kept off after any RunGrass compile failure (vanilla needs the per-group fade CB). No
    mesh LOD, complex probe, PBR grass. Its Hi-Z is forward-convention from the depth target's own size.
    docs/GRASS_OPT_PORT.md.
44. **HiZ occlusion culling ported (Bottled), on by default; second pyramid, not shared.** Full mip chain from the
    z-prepass copy at Prepass (the grass pyramid is quarter-res, 7 mips, built at grass time). REVERSE_Z chosen
    from the depth-copy format. Collection lists cleared every frame (raw pointers); references and NiAVObject flag
    bit 30 released on disable/menus/no Prepass/failure. User's Bottled values 30 / 0.035 / 8.
    docs/HIZ_WATER_PORT.md.
45. **Water reflection cubemap throttle (Bottled), core setting, on by default.** Reflections refresh over 6 frames
    instead of 3; works with shader replacement off.
46. **Wilderness FPS gap vs Bottled is mostly DLSS Balanced** (user's Bottled settings: qualityMode 2, Reflex),
    plus HiZ / grass culling / water throttle. LiteShaders with replacement + post off still lagged, so the cost is
    the load order's draw calls, not our passes. DLSS: separate later release, after Reverse-Z is confirmed.
47. **Feature::FailedFrameBoundary.** A failed feature gets one cheap idempotent call per Present to undo code
    patches and drop held engine references (FrameBoundary no longer runs once failed).
48. **Performance overlay draws counted by d3d11 detours installed lazily.** Engine draw counts are the main
    evidence for a CPU-bound wilderness; detours go in only the first time the overlay is shown (Present, render
    thread), so sessions that never open it keep untouched draw calls. GPU timing via timestamp queries read back
    6 frames late without flushing: incomplete frames are dropped, never waited on.
49. **Grass lighting is ER-style clean-room, not the CS Grass Lighting port** (user choice 2026-12-01). Lives in
    ERMaterials (LS_ER_GRASS_LIGHT) on the replica's vanilla-grass path; GRASS_LIGHTING stays undefined. Grass
    Collision not ported (effect, not a fix; per-frame compute cost).
50. **Grass Collision ported after all** (user request 2026-12-02, reverses the "not ported" part of 49). Bottled
    port, hooked at BSGrassShader SetupTechnique instead of SetupGeometry so it also binds for Grass Optimizations'
    instanced batches.
51. **Vanilla character light off under the ER rig, replaced by an ER character fill** (2026-12-02). The engine
    light's strength comes from a texture that followed the throttled water cubemap's last face (user-confirmed:
    flicker gone with it off). The fill is camera-side, scaled by the ambient, stable; the throttle stays on.

52. **Bottled terrain ports** (user request 2026-12-02: Terrain Blending, Landscape Seams, LOD Blending, Terrain Helper,
    Extended Materials, Horizon Fix; ports, not clean-room, like 50). All on by default as in Bottled; Terrain Helper
    / Horizon Fix self-gate on TerrainHelper.esp / HorizonFix.dll, Landscape Seams on True PBR's hooks. One hook per
    engine site: Terrain Helper and Landscape Seams ride True PBR's LAND / SetupMaterial / GetRenderPasses hooks and
    Hooks.cpp's SetupGeometry / SetDirtyStates; Terrain Blending's deferred terrain rides ScreenSpaceGI's BlendedDecals
    call site. Terrain Blending in the forward renderer: the replica writes the blend factor as alpha
    (patch 70), kMAIN is copied into the z-prepass copy after the deferred terrain, and it stands down under Reverse-Z
    (the forward mirror does not cover the blended copy). New PS slots t55, t92-t97, t104-t121: audited free against
    every LiteShaders binding (t17, t35-t37, t42-t49, t80-t91, t100 VS); the only other declarations are in CS
    features LiteShaders never defines (PhysicalSky, TreeWind, ViewMedium).
53. **ER fog completion (0.9.0).** Water takes the ER fog at its own depth like the other blended classes; ER
    Atmosphere stands down while the fog composited this or the last frame (one frame of slack against popping)
    instead of needing a manual toggle. Defaults unchanged (fog off, atmosphere on). Clean-room; no CS/ER code.
54. **True PBR grass ported** (user request 2026-12-02, roadmap step 1 foundation, port like 50 / 52). LiteShaders has
    no CS technique objects: the vanilla FlatLit grass technique stands in for CS technique 9 and Hooks.cpp swaps the
    replica (TRUE_PBR + GRASS_LIGHTING) in; PerMaterial goes to PS b1 from a LiteShaders buffer per draw. CS Grass
    Lighting stays unported as a feature; its b6 block gets Bottled's defaults because PBR grass reads it. On by
    default with True PBR (no separate toggle); a failed ctor-site check leaves grass vanilla.
55. **Bottled Volumetric Lighting ported** (user request 2026-12-02 "just port bottled volumetric lighting", CS port like
    50 / 52 / 54; context: whole-screen sun haze flicker not caused by any ER pass). Replicas: Generate / Raymarch / Blur
    compute shaders through a Renderer::DispatchCSShader swap (named BSComputeShader only), Apply + composite pixel shaders
    through ImageSpaceShaders (verified layouts; now also without Linear Lighting, ENABLE_LL only under it). The raymarch
    loop patch (2 sites, exact AE 1.7.104 bytes verified) is applied only while the replica raymarch is compiled, and
    the replica raymarch is only swapped in while the patch is on (either alone would mis-sum the slices). Default on,
    Bottled defaults (High quality, strength 1, focus 1, definition 0). Not ported: Custom sizes, Effects 11 priority,
    weather-transition brightness correction (needs CS WeatherTransition / SkySync), dynamic-resolution blur bounds.
    The composite colour conversion under Linear Lighting (Bottled LinearLighting) rides this feature's enable switch.
56. **ER local fog volumes inside the ER froxel fog** (0.10.1, user request "port the local fog volumes too", Auto +
    JSON). Clean-room; Elden Ring's GXFogVolume shaders were not read for code. Volumes are density sources in the
    existing inject pass, not a second renderer (ER renders them separately at low resolution; here the froxel volume
    already is that low-resolution pass). Auto matching is by model path (base EditorIDs are not kept at runtime) and
    lists no FormIDs. Hiding the original mist billboards is off by default: they carry the authored look; the volume
    adds depth and shafts. Shipped Example.json places nothing. Max 32 per frame.
57. **ER Reflections (0.10.2, roadmap step 5), off by default.** Clean-room (ER shaders: concept only). Material data
    comes from what the forward replica already writes (view normal + the vanilla glossy/SSR mask in
    kNORMAL_TAAMASK_SSRMASK); no authored probes exist in Skyrim, so the "local probe" is the engine's camera-centred
    water reflection cubemap (no invented placements), with the DALC ambient as fallback. CS IBL is kept for now (diffuse
    sky ambient; absorbing it needs in-game A/B) and Skylighting stays (the ER rig reads it). No Bottled code used
    (SSR / DynamicCubemaps / IBL not ported). No temporal accumulation or per-frame jitter (user plays with TAA off).
58. **Bottled Sky Sync ported** (0.10.6, user-requested CS port after the sunset flicker survived every ER toggle and
    Linear Lighting off left a shadow flicker). Core in Bottled (on by default here too). The colour hook rides
    VolumetricLighting's Sky::UpdateColors detour (one hook per site; without that detour only the light direction is
    steered). Physical Sky / Effects 11 / LL sunlight-colour paths and the moon phase intensity settings are dropped:
    they only feed features LiteShaders does not have. Somnium shadow steps kept at the user's Bottled defaults.


59. **ER Anti-Aliasing is single-frame, on by default (0.11.0).** Elden Ring's post AA is single-frame (decompiled
    gxposteffect: FXAA / FXAA3 / FXAA3HQ and DLAA = directionally localized AA, one source texture, no history; no
    DLSS / FSR / TAA resolve shaders in the dump). LiteShaders follows that: a clean-room edge-directed AA (Sobel edge
    direction, taps along the edge, long stair-step taps clamped to the local luma range, sub-pixel term) on the
    tonemapped image, run from PostProcess::RunTonemap before the UI. No history / jitter = no ghosting and nothing that
    breaks without the game's TAA (user bUseTAA=0, bFXAAEnabled=0). On by default (cheap, the user had no AA at all);
    the menu warns when vanilla FXAA is also on. DLSS stays a separate future option (roadmap step 7).
    CORRECTION 2026-12-03: the dump DOES have a temporal AA: gxposteffect TempAA_ppo / TempAA[StencilMask]_ppo
    (current + previous frame, current + previous motion texture, current + previous stencil) and
    Outline_TempAAResolvePS. ER = TAA + single-frame DLAA/FXAA. A LiteShaders TAA would need jitter + motion vectors
    (same groundwork as DLSS, roadmap step 7; Bottled base: Upscaling, which has a TAA mode).
60. **0.12 material items are built on Bottled's working code, ER shading on top (0.12.3, user 2026-12-02).** The
    0.12.0 from-scratch weather and detail binding hung / crashed the game (Havok) and were removed. Rule: when Bottled
    has a working feature, its plumbing (hooks, binding, variants, FeatureData, game-state reads, shader hook points) is
    the base; the ER look is added on top; nothing invented where Bottled shows what works (also agent memory).
    Wetness Effects = Bottled C++ on the replica's WETNESS_EFFECTS path. Detail Maps = Bottled's variant + per-draw
    binding with an ER overlay blend. Glint / thin-surface ER BRDF = ER shading on CS PBR (no Bottled equivalent).
    Snow: Bottled Snow Cover needs a per-worldspace config; Enderal (Vyn) has none, so it waits.
61. **Snow Cover = Bottled port; world configs are data, never code (0.13.0, user 2026-12-02: "dont hardcode the
    config").** Everything per worldspace lives in Data\Shaders\SnowCover\<EditorID>.json, editable / savable in the
    menu; the DLL holds only Bottled's generic defaults. Vyn.json is grounded in game data: bounds from the Vyn WRLD
    record, snow lines from Vyn LAND height percentiles (summer p95, winter p85), material from Bottled's Tamriel.json.
    No altitude map: none exists for Vyn, so MapZscale 0 (altitude + season + weather only).
62. **Deferred is the main path (user 2026-12-03).** Bottled's hybrid deferred (src/Deferred.cpp/.h: opaque pass
    writes albedo / normal-roughness / masks next to the forward-lit colour, then a deferred composite adds ambient +
    SSGI, reflections, specular, SSS) is ported as LiteShaders' main path; forward remains only as a fallback switch until
    deferred is proven in game. Started after the 0.14.0 merge (post chain, water) on the merged tree, so the two do not
    collide. Forward-only LiteShaders work (forward SSGI / SSS / IBL patches, ER material + rig hooks, ER fog on
    particles) is re-validated against the replica's DEFERRED branches. Fully deferred lighting (direct lights in screen
    space, ER GXLightAcc / tile lighting style) is a research track first: docs/ER_DEFERRED_LIGHTING_RESEARCH.md.
63. **Per-weather LUTs go beyond Bottled (0.14.0).** Bottled's Scene Manager blends numeric settings per weather but
    keeps LUTs to interiors / locations ("LUTs cannot blend", CustomSceneControls.cpp). LiteShaders uses Bottled's
    weather keys and transition progress, and blends two LUTs in the shader, so a grade can follow the weather (ER grades
    per area / mood). Reversible: an empty "Weathers" map gives Bottled's behaviour. USER-CONFIRMED 2026-12-03 (keep per-weather LUTs).
64. **SSR = ER Reflections as the composite's traced term (option B, 0.18.0).** Bottled's composite SSR needs NRD (not in
    LiteShaders); the ER trace takes its place in Bottled's formula (lerp cube -> trace by availability, x REFLECTANCE)
    for reflective materials; the classic additive pass stays for vanilla glossy pixels and as the menu fallback
    ("Material-aware" off). Option C (Bottled SSR + NRD) not taken. USER-CONFIRMED 2026-12-03.
65. **ER rig wrap off on deferred-SSS pixels (0.18.0).** SSS diffuses those pixels itself; the rig wrap / transmission
    would double it (same rule as patch 82's ER skin band, Bottled's soft-lighting off). USER-CONFIRMED 2026-12-03.
66. **ER AA = ER Temporal AA + the single-frame ER AA, not DLAA (0.23.0, user 2026-12-03: "lets do ER TAA").** Matches
    Elden Ring's chain (TempAA then FXAA/DLAA-directional, gxposteffect dump). Plumbing is Bottled Upscaling's FSR / DLSS
    path (engine jitter + motion vectors from the forced TAA flag, own resolve at Main_PostProcessing, vanilla resolve
    skipped); the resolve is clean-room. DLSS / FSR can later be added as other resolve modes on the same plumbing.
67. **Replica PS bound even when the engine passes no PS (0.24.7).** Matches Bottled BeginTechnique_SetPixelShader.
    Depth-only techniques otherwise inherit the previous draw's PS (runtime: hands prepass discarded by a foliage
    alpha-test depth PS). Measured with the 0.24.x query channel (GPU occlusion + pipeline statistics, ALWAYS depth).
68. **LLF local shadow copy at Bottled's RenderShadowMaps call site (0.24.9).** The 'nothing changes until the first
    opaque batch' shortcut was wrong at runtime (no light passed the rendered check there). Plumbing follows Bottled's
    hook points even when an existing hook looks equivalent, unless runtime evidence says otherwise.
69. **Instancing: depth + shadow first, per engine pass list, engine-built World (0.26.0).** Measured gate first
    (InstancingProbe). Groups only inside one engine list (no cross-list reordering). Per-instance World comes from the
    engine's own builder (106462) so camera-relative translation and float math match the non-instanced path. TREE_ANIM
    waits for a verified per-instance TreeParams. Off by default until confirmed in game.
70. **Instancing dropped (0.26.1).** Milestone 1 saved ~1600 draws / frame with no frame-time change, and the instanced
    depth prepass broke the colour pass's EQUAL test in motion. The pre-world main-thread time is not draw submission;
    profile the engine stages first, then optimise the stage that costs the time.
71. **Far-cascade cadence over more draw-level work (0.27.0).** LiteShaders' own per-draw code is ~1 ms of a 21 ms frame;
    the shadow cost is engine work per caster. Skipping the far cascade's cull + render on reuse frames removes that
    work outright. Off by default; refresh guards for turns, movement, sun, splits, light changes.
72. **Port Bottled's engine fixes when a symptom matches one (0.27.2).** LiteShaders had none of Bottled src/EngineFixes;
    the sun-shadow flash while turning matched SunShadowMaskFix / ShadowmapCascadeCullingFix. Remaining Bottled engine
    fixes (ShadowmapRasterizerFix, LODBlendRingFix, CullPoolExhaustionFix, ...) are candidates for the next mismatch.
73. **Bottled's render-target replacements come with its shaders (0.27.5).** Replica shaders assume Bottled's target
    formats (kWATER_1/2 RGBA16F); audit Bottled SetupResources / CreateRenderTarget hooks against LiteShaders when a
    replica misbehaves.
74. **Measurement hooks leave with the feature they measured (0.27.6).** The instancing probe outlived instancing by
    two releases while still installing an engine thunk; a probe whose decision is made is deleted in the same cleanup.
75. **CS contact shadows removed, CS SSGI kept (0.27.7).** User confirmed ER AO + ER contact shadows in game
    (2026-12-04), which was DECISIONS 39's removal condition. Gone: ScreenSpaceShadows.cpp (+ Bend CPU dispatch),
    SharedData t45, the Deferred Lights t45 input (bit 1 now unused), patch 40 and the hunks of patches 50 / 92 that
    only touched its forward block (re-sync verified against bottled-shaders 61f728aab5a7). The CS ScreenSpaceShadows
    HLSL stays in package/Shaders: it is synced CS content and compiles out without SCREEN_SPACE_SHADOWS. Lost with it:
    contact shadows on distant trees (ER contact shadows cover Lighting + RunGrass only); they were already off
    whenever ER contact shadows ran. SSGI stays: it is the only indirect-light (bounce) source, it hosts the
    BlendedDecals call site Terrain Blending uses, and the user asked about an ER-style GI before deciding.
76. **ER GI Volume PS binding: t24-t29, Load-based trilinear, no sampler (0.28.0, branch er-gi-volume).** Audit: fxc
    `/Fc` binding tables over every compile_test PS permutation (Lighting + RunGrass 993, Sky / Water / BloodSplatter /
    Effect / Particle / DistantTree / Utility 429). t24-t29 are unused in all of them (only PhysicalSky / deferred
    composite compute shaders use them, another stage). All 16 PS sampler slots are taken in the Lighting / RunGrass
    union, so `LsERGI::SampleGI` reads 8 texels with `Load` and weights them itself (tools/test_er_gi_math.py
    `trilinear_taps`), the way Skylighting reads its probe array. Off / failed / no input: a 1x1x1 zero texture sits in
    all six slots. b13 368..431 holds the GI parameters; the feature uploads b13 right after its Prepass
    (`SharedData::FlushLiteParams`) because the eye offset must match this frame's camera, not last frame's.
77. **ER GI Volume engine data and update rules (0.28.0).** Room boxes come from BSMultiBoundRoom -> BSMultiBoundOBB /
    AABB, whose size convention (half or full extent) and matrix orientation are undocumented: each frame every
    candidate (size or size / 2, rotation or its transpose) is tested against the engine's own QPointWithin (+-0.95
    inside, +-1.05 outside on every axis) and only a match is used; any unmatched room makes all portal-strict lights
    skip the bounce (user 2026-12-04: no bounce rather than a leak through a wall). The room test runs inline in the
    inject pass (no room-mask volume to keep in step with the scroll). Moving lights (moved > 1 unit within 30 frames,
    or under an actor) go to a small volume rebuilt every frame instead of the time-sliced one. The volume clears on a
    loading screen, a teleport (> half the volume), a new interior or worldspace; exterior cell crossings keep it.
    Point and sun colours pass Color::PointLight / DirectionalLight with ENABLE_LL as the Lighting PS, so the bounce
    is in the colour space it is added to.
78. **NVIDIA SDKs are fetched and pinned, never committed; Step 0 spike verdicts (2026-12-04, branch dlss-phase1).**
    `tools/fetch_nvidia.py` downloads DLSS SDK v310.9.16, NVAPI R620 (commit 51e5aae4) and Streamline v2.14.16 into
    git-ignored `third_party/nvidia/`, each file checked against its SHA-256 in `tools/nvidia_pins.json` (hashes made
    2026-12-04 with `python -I tools/fetch_nvidia.py --pin`; Streamline zip matches GitHub's asset digest, nvngx_dlss.dll
    is Authenticode-signed by NVIDIA Corporation). Downloads use curl.exe: this machine's Python 3.10 urllib fails
    GitHub's certificate chain, and the pin, not the transport, is the trust anchor. `tools/nvspike/REPORT.md` (RTX 5070,
    driver 617.42): DLSS-G is D3D12/Vulkan only (Phase 3 proxy stays); NGX DLAA on D3D11 and Streamline DLSS-G 2x/3x/4x
    on D3D12 run together in one process (R1 pass) **only with** `PreferenceFlags::eUseDXGIFactoryProxy`, since SL's
    default DXGI v-table patching crashes a later D3D11 swap chain; tagging needs `eUseFrameBasedResourceTagging`;
    Reverse-Z R32G8X24 + DepthInverted is accepted (no depth copy, R7 pass); DLAA costs ~0.7 ms at 1080p; NVAPI Reflex
    and G-SYNC queries answer on D3D11 (the G-SYNC answer stays advisory beside the manual choice); NGX init succeeds
    with no DLSS DLL reachable, so availability is read from `SuperSampling_Available`, and NGX also searches the exe
    folder (Skyrim root), so the plugin logs which nvngx_dlss.dll it loaded.
79. **TemporalHost: ER Temporal AA owns the temporal plumbing, a resolver may own the resolve (0.29.0).** DLSS does not
    hook the engine itself. ER TAA's Main::UpdateJitter / Main_PostProcessing / DrawInterfaceStart hooks run while ER TAA
    is enabled or a resolver is registered (TemporalHost::SetResolver, set each frame by the DLSS FrameBoundary); at the
    resolve site the resolver runs first and ER TAA's own resolve only when it is enabled and the resolver did not write
    kMAIN. The resolver's history continuity is tracked apart from ER TAA's textures, and a resolver frame invalidates
    ER TAA's history, so switching back never blends stale frames. DLSS inputs: kMAIN (HDR, before bloom), raw engine
    depth + DepthInverted under Reverse-Z (D3D::DepthSRV is a forward mirror and is not used), kMOTION_VECTOR scaled
    by the render size, jitter = engine projection offset in pixels negated (Bottled passes -jitter to Streamline);
    the jitter / MV signs are unverified until the in-game motion-vector check. NGX starts lazily (first enabled
    frame); DLAA output goes to an own texture in kMAIN's format and is copied back.
80. **Reflex through NVAPI on D3D11 until the frame-generation proxy (0.29.0).** Phase 1 has no Streamline in the
    process, so Reflex uses NvAPI_D3D_SetSleepMode / Sleep / SetLatencyMarker on the game's device (spike: all
    NVAPI_OK). Sleep + SIMULATION_START at the input poll, SIMULATION_END + RENDERSUBMIT_START at Main::UpdateJitter,
    RENDERSUBMIT_END + PRESENT_START / END around Present (render submission continues past the resolve). Runs only
    while DLSS runs; a SetSleepMode failure turns Reflex off and leaves DLSS running. Phase 3 moves Reflex to
    Streamline (DLSS-G requires SL Reflex). The G-SYNC query is advisory (the manual choice stays).
81. **DLSS review fixes (0.29.1).** While a resolver owns the resolve, ER TAA writes the 8-phase Halton(2,3) jitter
    into projectionPosScale after Main::UpdateJitter (Bottled ConfigureUpscaling), so DLAA gets the spec's sample
    pattern whatever the engine's own sequence is; ER TAA's own resolve keeps the engine jitter. Resolve() reports
    whether the vanilla TAA resolve must stay off: a frame nothing resolved keeps taaEnabled and vanilla TAA resolves it.
    DLSS runs (resolver, Reflex) only while TemporalHost::Available() and shows the reason otherwise. The four rules are
    pinned by tools/test_dlss_wiring.py (source structure: the glue cannot run outside the game).
82. **Frame generation through a D3D12 proxy swap chain (0.30.0).** DLSS-G is D3D12/Vulkan only (spike fact 1), so
    when the feature is enabled at startup, SKSE::PatchIAT replaces the game's D3D11CreateDeviceAndSwapChain: the game
    gets a system-d3d11 device and a proxy IDXGISwapChain whose backbuffer is a D3D11 texture shared (NT handle) with
    D3D12; each Present signals a shared fence, a D3D12 queue copies the frame into a 3-buffer FLIP_DISCARD swap chain
    created through Streamline's interposer factory, and D3D11 waits for that work (Bottled DX12SwapChain order).
    Streamline flags: eUseDXGIFactoryProxy (spike R1: SL's default DXGI patching breaks the D3D11 chain),
    eUseFrameBasedResourceTagging, eDisableCLStateTracking; no OTA. slSetD3DDevice must follow D3D12CreateDevice
    before any queue is created (else SL's hooks run without a device). DLSS-G does not generate while the window
    lacks focus (alt-tab pauses it). QueryInterface for IDXGISwapChain1+ is refused (the proxy implements v0 only).
    Every creation failure unwinds to the original D3D11 call. Inputs (hudless colour, motion vectors, R32F depth) are
    captured at MenuManager::DrawInterfaceStart through TemporalHost, so frame generation reuses the ER TAA plumbing.
83. **Frame-generation pacing (0.30.0).** Reflex moves to Streamline under the proxy (DLSS-G reports
    eFailReflexNotDetectedAtRuntime otherwise); Reflex::Request(source, mode) takes the highest request (DLSS setting;
    1 while frame generation runs). Real frames are capped through Reflex frameLimitUs at refresh / multiplier (no VRR
    margin); Dynamic is uncapped (NVIDIA: Dynamic MFG is designed for the Reflex limiter, frameLimitUs 0 lets it pick).
    SyncInterval is forced to 1 while frame generation runs and DLSS-G reports app VSync support (user choice (a));
    NVCPL settings still override. Paused menus / loading screens set mode off with eRetainResourcesWhenOff; only the
    user's Off frees DLSS-G memory. Three consecutive non-zero DLSS-G status frames fail the feature with the reason.
84. **VRAM: measure and warn only (0.30.0, user decision).** The stutter the user saw with Bottled's frame generation
    came from VRAM pressure, so LiteShaders reports DLSS-G's own estimate (eRequestVRAMEstimate, only on enable / mode
    change / resize: NVIDIA calls it too expensive per frame) and the proxy's bytes, and warns (menu, overlay, one log
    line per episode) when DXGI usage exceeds the process budget, clearing below 95 %. It never changes a setting.
85. **Frame generation review fixes (0.30.1).** Supersedes the 3-frame rule in 83: Reflex is requested while a frame
    generation mode is chosen (not only while generating), and a non-zero DLSS-G status fails the feature only after
    60 consecutive running frames; outside running the count restarts. A failed proxy Create falling back to the
    game's legacy DISCARD chain on the same window was checked in fgharness at every stage (works on RTX 5070 / 617.42),
    so the flip chain stays where it is in Create. Present without a shared backbuffer presents the last frame.

86. **Terrain Shadows = Bottled port (0.31.0, user 2026-12-05: "lets do terrain shadows").** Another user-chosen
    exception to the ER-style clean-room rule, like Volumetric Lighting, Sky Sync and the terrain ports (58, 61). Opt-in
    until tested in game. Time jumps come from the sun direction (> 2 degrees between sweeps), not Bottled's event sinks
    plus console / Papyrus GameHour hooks: no new engine hook, and any cause of a jump (mods included) is covered.
87. **FG FPS cap is on shown frames, set from measurement (0.31.2).** Supersedes the cap rule in 83: Streamline's Reflex
    frameLimitUs limits the presented rate while DLSS-G runs, 16/15 above the set rate (PresentMon + frame tokens). The cap
    is refresh / Output pace (user setting, 0.31.1) on shown frames. The 16/15 is empirical (2x, 144 Hz); re-measure if a
    Streamline update or another multiplier shows a different ratio.
88. **ER GI phase 2 scope and shape (0.32.0, user 2026-12-05: ground colour + particles / effects, DistantTree out).**
    Ground colour is a gather (one thread per 32-unit map column projecting jittered top-surface points into the screen
    and keeping the G-buffer albedo the camera actually shows there), not a splat (every pixel atomically adding into a
    column: thousands of hits on the few columns near the camera). Albedo needs the deferred G-buffer, so with Deferred off
    the sun bounce keeps the constant setting, which also fills every unseen column. Particles / lit effects take only the
    non-directional part (L0) of the volume, as ER lights particles from its GI volume; Effect scales it like its point
    lights (EffectLightingScale), Particle adds it as is (its ambient has no light multiplier). DistantTree is skipped:
    LOD trees sit mostly beyond the volume's 2048-unit half extent, where it fades to 0.

## 89. Solid grass objects (2026-12-06, 0.32.5 / 0.32.6)
Grass-system meshes resting on the ground (model bound centre z < 0.12 x radius: rocks, flat leaf piles) get
ExtraFlags::GrassSolid and skip blade lighting (ER grass root occlusion, sun scale, transmission; CS SSS / canopy in the
PBR path). Chosen by the user over global grass sliders. Cut-off from the in-game `grass` query (rocks <= 0.05, leaf
piles <= 0.10, grass >= 0.21). Risk: a grass mesh authored with its origin at mid-height could be misread as solid.
Lesson: check which shader path a technique compiles (ShaderDefines.cpp) before editing; 0.32.5 edited dead code.

## 90. ER GI sun bounce as a lit ground hemisphere (2026-12-06, 0.32.8)
The 0.29-0.32.7 estimator treated each of 8 ground samples as radiance from one direction without its solid angle,
15-35x below the exact irradiance (found by the clear-noon A/B: under 1% visible). Chosen: the ground as a uniform lit
lower hemisphere with the samples' weighted mean radiance and mean normal; exact for flat ground at any height, keeps
the colour map, shadows and slopes as averages. Lost: the per-sample direction (a lit patch on one side no longer
lights that side more). Rejected: per-sample solid angle (dA / d^2): 8 samples are too few under a low cell (5-30% of
the exact value at h 4-16). Unchanged: no occlusion between the cell and the ground; point lights still a fill.

## 91. ER GI bounce in the deferred composite, owned by a per-frame bit (2026-12-06, 0.33.0)
The PS applied the volume per shaded fragment (overdraw) and outside the ambient, so SSGI and the volume summed.
Chosen: the deferred composite applies it once per pixel; LiteParams GIParams.w bit 4 (ERGIVolume PushParams, after
Deferred::Start) tells Lighting DEFERRED variants and RunGrass to skip it. Off with a GI debug view (views stay in the
PS). SSGI replaces the volume where it has light (user, 2026-12-06), never adds. Occlusion travels in ALBEDO (vertex
colour; ER grass root occlusion), not MASKS2, so the SSGI AO division is unchanged. Plain add in scene space (PS
parity without Linear Lighting); the SSGI branch combines in linear, like SSGI's own IL. Rejected: a compile-time
PS split (the PS cannot know per frame whether the composite runs); MASKS2.x as the bounce occlusion (Lighting's
albedo already holds vertex AO: it darkened the bounce twice, found in review).
