# LiteShaders feature review — 2026-12-05 (findings only, no code changed)

Scope: every feature except ER GI Volume, NVIDIA DLSS and NVIDIA Frame Generation (recently reviewed). Five read-only
reviewers (opus), one per area: core framework, deferred + lighting, Elden Ring features, terrain / grass / materials,
effects / water / sky. Base: branch dlss-phase3 at 0.30.1. Nothing was run in game; every finding is from reading the
code against Bottled Shaders / Community Shaders. Confidence is stated per finding. The High findings were re-checked
against the source by the merger (TERR-1, FX-1, CORE-1 confirmed; ER-1 stays "likely").

Totals: 43 findings: 0 Critical, 5 High, 14 Medium, 24 Low.

## Fix order (recommended)

| # | ID | Sev | One line | Confidence |
|---|---|---|---|---|
| 1 | TERR-1 | High | Terrain Blending: missing braces, every z-prepass draw is issued twice (CPU + GPU cost) | confirmed |
| 2 | CORE-3 | Med | One wrongly typed core key in Settings.json discards all settings; Save then makes it permanent; Save not atomic-checked | confirmed |
| 3 | FX-1 | High | 0.27.5 RGBA16F water history without Bottled's ISWaterBlend replica + stale-coverage clear (grey layer lead) | mismatch confirmed, causality unproven |
| 4 | ER-1 | High | ER Volumetric Fog shades with the engine PerFrame instead of the main-camera snapshot (ridge flicker lead) | likely |
| 5 | TERR-2 | High | PBR terrain quads skipped until (or forever if) their replica permutation compiles (terrain holes lead) | confirmed code path, link unproven |
| 6 | CORE-1 | High | On-disk shader cache never pruned (TLP overwrite: 12,147 files / 418 MB) | confirmed |
| 7 | LIGHT-1 | Med | 5 features compile compute shaders on the render thread on the first world frame (cold-cache hang lead) | likely |
| 8 | LIGHT-2 | Med | Reverse-Z: deferred light pass reads reversed depth as forward (LLF contact shadows wrong) | confirmed |
| 9 | ER-2 | Med | ER Atmosphere / Light Shafts still on sky threshold 0.9999 (fog moved to 0.999999 in 0.11.4) | confirmed |
| 10 | TERR-3 | Med | PBR landscape off the replica path draws with the previous draw's textures (grey-green patches) | likely |
| 11 | ER-4 | Med | Without Linear Lighting, menu 3D renders (inventory etc.) run the tonemap / exposure / post chain | likely |
| 12 | CORE-2 | Med | A failed Present / ResizeBuffers detour leaves replacement on with per-frame updates dead | confirmed, rare |
| 13 | CORE-4 | Med | Sun / moon sky draw leaves VS + PS t17 bound to kMAIN depth for the rest of the frame | leak confirmed, visibility unproven |
| 14 | FX-2 | Med | DYNAMIC_CUBEMAPS compiled in while the cubemaps are still null: black ambient spec / water reflections for seconds | likely |
| 15+ | rest | Med/Low | see the area sections below | — |

## Open-bug leads (STATE.md "Open bugs")

- **Watery grey layer flipping with camera movement:** FX-1 (strongest), FX-5 (uninitialised water history), ER-5
  (forward ER Reflections may read last frame's normals), TERR-6 (weak). Test: dump kWATER_1/2 + water mask in a bad
  frame, or a one-line clear before ISWaterBlend; or revert 0.27.5.
- **ER fog distant-ridge flicker (third person):** ER-1 (strongest), ER-2, ER-3, CORE-4 (weak).
- **Terrain holes with draw-count drops:** TERR-2 (strongest on the PBR modlist; grep the log for `quad skipped` /
  `FAILED`), TERR-4, TERR-5, LIGHT-4 (latent). Fastest A/B: Terrain Blending off, then HiZOcclusion off.
- **Grey-green faces:** TERR-3 only touches landscape; nothing found for faces. Still needs the A/B.
- **World-map flicker + Tab:** ER-4, core note that the post chain has no world-map check (Bottled skips it there).
- **Hang ~1 s after load, cold cache:** LIGHT-1 (render-thread compiles), core note on 14 compile threads through MO2
  VFS. Test: Precompile all shaders off / fewer threads; or the cdb dump on recurrence.

## Not covered

ERDeferredLights shaders and ERFogVolumes only skimmed; LLF local-shadow slot rotation, SSGI / Skylighting / IBL shader
internals, RunGrass.hlsl internals, Grass Optimizations bucket-store threading (near-verbatim Bottled, trusted), Snow
Cover beyond per-draw binding; CameraFX / CapsuleShadows / CloudShadows / ExponentialHeightFog / Effects11 have no C++
owner (their code sits behind defines LiteShaders never sets).

---

# LiteShaders core framework review (origin/master 0831b7c + dlss-phase3 working tree, read-only)

Scope: main.cpp, Hooks.cpp, Hook.h, Feature.*, D3D.*, Config.*, Menu.cpp, ShaderCache.*, ShaderCompiler.*, ShaderDefines.*,
SharedData.*, PostProcess.*, ImageSpaceShaders.*, PerfOverlay.*, DebugQuery.cpp, Profiler.h, ShadowCapture.*,
EngineFixes.cpp, VanillaSAO.cpp, Log.cpp, Common/SharedData.hlsli, Common/FrameBuffer.hlsli, Common/Permutation.hlsli.

Counts: Critical 0, High 1, Medium 3, Low 4. Plus 3 open-bug hypotheses (speculative, not counted).

---

## High

### CORE-1: The on-disk shader cache is never pruned, so it grows on every shader change, release or define combination
- **Where:** src/ShaderCompiler.cpp:68-76 (CachePath), 94-106 (StoreCached). There is no deletion anywhere in src (`grep remove_all|ShaderCache` finds only CachePath).
- **What's wrong:** the cache key hashes the whole Data\Shaders tree (`g_newestStamp` = hash of path/size/mtime of every .hlsl/.hlsli) plus the define list. Each LiteShaders release, hot-reload edit or MO2 priority swap changes the tree hash, so every permutation gets a new file name. Each distinct set of feature defines does the same. Old `<hash>.bin` files are never removed. With `precompileShaders` on (the default), each new key set is a full table walk of about 13.6k permutations. Every menu toggle that changes a define calls `ShaderCache::Clear`, which sets `g_prewarmRestart` and re-queues all tables.
- **Trigger:** any update of the shader files, or turning a define-contributing feature on or off.
- **Player effect:** disk use grows without limit in the MO2 overwrite folder (or Data). Lookups get slower as the folder grows. **Evidence on this machine:** `D:\Modlists\The Last Prophet\overwrite\ShaderCache\LiteShaders` holds 12,147 files (418 MB). STD holds 2,066 files (49 MB).
- **Confidence:** confirmed by reading and by the disk contents.
- **Fix direction:** put the tree hash (or plugin version + tree hash) in a subfolder name and delete sibling folders at Start. Or write a manifest and delete files not touched in the current generation.

## Medium

### CORE-2: A failed Present or ResizeBuffers detour leaves shader replacement running with its per-frame machinery dead
- **Where:** src/Hooks.cpp:184-196 (Renderer_InitD3D). It logs `Present FAILED`, then still sets `g_ready = true`. Shader replacement stays on.
- **What's wrong:** everything per-frame runs only from `SwapChain_Present`:
  - `SyncRenderSpacePatch` (Hooks.cpp:100)
  - `SharedData::OnFrameEnd` (`++g_frame`)
  - `Feature::FrameBoundaryAll`
  - `ShaderCache::PrewarmStep`
  - `EngineFixes::FrameBoundary`
  - Menu rendering

  Without Present:
  - `g_frame` stays 0, so `SharedData::OnDraw` uploads b5 exactly once (`g_sharedFrame != g_frame` is false forever). Sun direction, colours, timer and water tiles freeze.
  - The render-space patch is never applied while the replica Lighting VS expects world-space eye and light constants (Hooks.cpp:67-70).
  - Pending `Feature::Fail` cache clears never happen.
- **Trigger:** Detours cannot patch Present. This can happen with another overlay or proxy that has already rewritten the prologue in an unpatchable way. ResizeBuffers failing alone only breaks resize.
- **Player effect:** wrong lighting on every replaced non-skinned Lighting mesh, frozen sun and ambient lighting, and no menu.
- **Confidence:** confirmed by reading (the trigger is rare). Decisive lines: `const bool present = hook::detour_vfunc<8, SwapChain_Present>(...)` followed by unconditional `g_ready = true;`.
- **Fix direction:** if the Present detour fails, set `Config::Get().replaceShaders = false` (or leave `g_ready` false) and log a critical error, the same way the other "every piece or nothing" gates in Install work.

### CORE-3: One wrongly typed core key in Settings.json wipes every feature's settings, and the next Save makes the loss permanent
- **Where:** src/Config.cpp:42-75.
- **What's wrong:** `j.value("menuKey", ...)` and the other value() calls throw `type_error` when the stored type does not match. Examples: `"menuKey": "0xCF"`, or `"postProcess": 1` for a bool. The catch block then runs `g_raw = nlohmann::json::object(); g_core = {};`, which throws away the whole parsed document, including the `features` sub-objects. `Feature::LoadAll` then sees no features, so every feature runs on defaults. When the user next clicks "Save settings", `Config::Save` writes the empty document plus defaults over the file. `Config::Save` (lines 99-103) also never checks the ofstream. On a write failure, a truncated .tmp is renamed over the good file, and the next Load fails to parse and falls back to defaults again.
- **Trigger:** a hand edit or tool edit with a type mistake in any core key, or a disk-full or AV-blocked write.
- **Player effect:** every feature setting silently reverts to its default and is lost after the next save.
- **Confidence:** confirmed by reading.
- **Fix direction:** read each core key with a type check (`if (j.contains(k) && j[k].is_boolean())`), or catch per key, and keep `g_raw` on a type error. In Save, check `out.good()` after the flush before renaming.

### CORE-4: The sun and moon sky draw leaves PS and VS t17 bound to kMAIN depth for the rest of the frame
- **Where:** src/SharedData.cpp:567-578 (BindSunGlareVS), called from src/Hooks.cpp:415-416.
- **What's wrong:** the function binds `VSSetShaderResources(17, kMAIN depth)` and also `PSSetShaderResources(17, kMAIN depth)` for SO_SUN, SO_SUN_GLARE and SO_MOON passes. Nothing restores either slot. The default t17 (POST_ZPREPASS_COPY, or the TerrainBlending unorm depth) only comes back at the next `Renderer::ResetState` or the next frame's first draw (SharedData::Bind). Bottled (VanillaBinding.cpp:25-41) binds only VS t17 and only for SO_SUN_GLARE. The PS bind is a LiteShaders addition.
- **Trigger:** every exterior frame with a sun or moon pass.
- **Player effect (speculative):** later replica draws in the same frame read a different depth than the one they were written against. These include clouds, stars, alpha-blended and first-person Lighting (LLF contact shadows, LightLimitFix.hlsli:271/379; forward hair SCREEN_SPACE_SHADOWS, Lighting.hlsl:2965) and rain Particle refraction (Particle.hlsl:456). If kMAIN is later bound as a writable DSV, D3D nulls the SRV and those reads return 0. That gives wrong or dark contact shadows on transparent and first-person geometry, and broken raindrop refraction.
- **Confidence:** the leak is confirmed by reading. The visible effect is speculative; it depends on which depth is the DSV after the sky. One DebugQuery `rec` of the post-sky draws would settle it.
- **Fix direction:** rebind the default t17 (and clear VS t17) on the next Sky SetupGeometry that has neither IsSun nor IsMoon, or right after the sun/moon pass. Or bind PS t17 only around those draws.

## Low

### CORE-5: Vanilla fallback Lighting draws get world-space constants while the render-space patch is on
- **Where:** src/Hooks.cpp:67-84, 100.
- **What's wrong:** the patch (`and r15d,0`) is applied whenever Lighting replacement is enabled. A permutation can still use the vanilla VS and PS when its replica is compiling (cold cache, or after any Clear) or has FAILED. In that case the vanilla VS receives world-space eye and light vectors that it reads as model space.
- **Player effect:** non-skinned objects drawn with vanilla shaders have wrong specular, rim and fog distance until their replica compiles. A failed permutation keeps the wrong values permanently. Bottled has the same behaviour (it patches unconditionally), so this is inherited.
- **Confidence:** likely.
- **Fix direction:** none needed beyond awareness. Optionally skip the vanilla draw for non-skinned Lighting while the patch is on, as is already done for PBR terrain.

### CORE-6: A corrupt or truncated cache blob becomes a permanent failure that never self-heals
- **Where:** src/ShaderCompiler.cpp:78-106. StoreCached does not check the write before `rename`. LoadCached returns any non-empty file. In ShaderCache.cpp:178-186 and ImageSpaceShaders.cpp:244-250, a CreateShader failure sets state 2 with no retry from source.
- **Player effect:** after a disk-full or interrupted write, that permutation stays vanilla for good. A True PBR terrain quad stays hidden for good, which is the "FAILED line means it stays hidden" path (Hooks.cpp:264-268). Only a manual cache wipe fixes it.
- **Confidence:** confirmed by reading (the trigger is rare).
- **Fix direction:** check `out.good()` before the rename. If CreateShader fails on cached bytes, delete the file and compile once from source.

### CORE-7: PBR PS objects pinned in ShaderCache are never freed and accumulate on every Clear
- **Where:** src/ShaderCache.cpp:89-90, 259-261.
- **What's wrong:** every `Clear()` (each define-changing toggle, Reload settings, class toggle, Linear Lighting flip) creates new PBR entries, and each one is pushed to `g_pinned` along with its ID3D11PixelShader.
- **Player effect:** small growth per toggle, documented as deliberate ("never freed"). It is listed only because it grows without bound in long menu sessions.
- **Confidence:** confirmed by reading.
- **Fix direction:** key pinned objects by (descriptor, generation) and reuse them, or free them after N frames once `ss.currentPixelShader` no longer points at them.

### CORE-8: Cheap per-frame allocations in hot paths
- **Where:** PostProcess.cpp:199 builds a `std::vector<Feature*> chain` on every Run. Menu.cpp:276-282 builds a vector per group and two `std::string` copies per feature per frame while the menu is open. Menu.cpp:78 builds a batch vector per frame.
- **Player effect:** negligible on its own. Listed only because the rest of the code avoids per-frame heap use.
- **Confidence:** confirmed.
- **Fix direction:** use static or reused vectors.

---

## Open-bug hypotheses (speculative, for the STATE.md list)

1. **Intermittent hang about 1 s after load with a cold cache.**
   - **Mechanism A:** `ShaderCompiler::Start` runs hardware_concurrency-2 workers (14 on a 16-thread CPU). The normal lane is uncapped (ShaderCompiler.cpp:193, 202-205). Each request probes, creates, writes and renames cache files through MO2's USVFS from many threads at once: `LoadCached` ifstream, `create_directories` on every store, ofstream, rename. Right after load, hundreds of draw-requested permutations arrive together, and USVFS serialises file calls. The main thread's own file I/O, and the driver's CreateShader lock, can stall behind this.
   - **Mechanism B:** some feature shaders compile synchronously on the render thread at first use, competing with the saturated pool: GrassCollision.cpp:250-257 `UpdateTexture`, LightLimitFixLocalShadows.cpp:538-545, and LightLimitFix.cpp:787.
   - **Test:** reproduce with precompileShaders off, and cap the workers at 4. If the hang is gone, cap the normal lane and create the cache directory once.
2. **World-map flicker.** `PostProcess::Run` gates only MainMenu and LoadingMenu (PostProcess.cpp:174). ERAtmosphere and ERLightShafts have no MapMenu check of their own (grep). Bottled gates its post pipeline on the flat world map when Linear Lighting is off (PostProcessing.cpp:54-57, 737). Haze and shafts on the map camera are a plausible flicker source. Test: turn ERAtmosphere and ERLightShafts off with the map open.
3. **Distant-ridge fog flicker and the depth-reading features.** See CORE-4 (t17 after the sky pass). b5 SharedData is also built once per frame at the frame's first draw (SharedData.cpp:416-418). Bottled rebuilds it at the reflections prepass, the early prepass and StartDeferred. This difference is low probability; record it only if A/B points at b5.

## Verified OK (no finding)
- **Hook IDs and offsets match Bottled exactly:** InitD3D 75595/77226 +0x50/0x2BC, PollInputDevices +0x7B, BeginTechnique 101341/108328 +0xC3/0xD5 and +0xD7/0xEB, SetDirtyStates 75580/77386, ResetState 75570/77371, Main::Render offsets with the 1.7.99 Select, RenderWorld_Start 99938/106583, HDR tonemap 99023/105674, render-space +0x71 bytes 41 83 E7, BSCubeMapCamera vfunc 0x35, EngineFixes IDs. The IsCall gating is correct.
- **DXGI and D3D11 vtable indices:** Present 8, ResizeBuffers 13, Map 14, Unmap 15, and the draw counters 12/13/20/21/39/40/41/42.
- **Constant buffer layouts:** b4 PermutationCB is 32 B and matches Permutation.hlsli. b5 SharedDataCB offsets match SharedData.hlsli; TonemapOwner at 604, AmbientSHR at 608, total 688. The PerFrame snapshot (45 registers) matches FrameBuffer.hlsli and Bottled's CacheFramebuffer. The ExtraFlags bits match.
- **Engine pools:** the GetPSObject constant-buffer pool indexing matches Bottled CreatePixelShader. The ModifyLookup and RuntimePixelBits tables match Bottled State.cpp.
- **Threading:** the ShaderCache entry lifetime (weak_ptr job, claimed and promoted flags) is sound. No lock-order inversion between the ShaderCache, ImageSpaceShaders and compiler queue locks.
- **Trampoline:** 326 of 1024 B used (LiteShaders.log).
- **StateBackup and ImGui:** StateBackup AddRef and Release pairs are balanced. ImGui's DX11 backend restores its own state, and StateBackup covers CS.

---

# LiteShaders review: deferred pipeline and lighting (read-only)

Base: branch dlss-phase3 (b68123b). Scope: src/Deferred.*, DeferredLights, LightLimitFix(+LocalShadows), Skylighting,
ScreenSpaceGI, LinearLighting, IBL, ReverseZ, HiZOcclusion and the HLSL they bind. DLSS / FrameGen / Reflex / ERGIVolume
not reviewed.

Summary: 0 Critical, 0 High, 2 Medium, 5 Low. Most of this area is a close port of Bottled / CS: the HiZ test shader is
line-for-line Bottled's, Deferred Start/End/blend table matches Bottled, and the ReverseZ clear/flip/inverse-matrix math
checks out (FlipUploadedInverse = oldInv * F is correct). The C++/HLSL cbuffer layouts I checked match: LLF PerFrame (80 B),
StrictLightData (1232 B), Light (80 B), LocalShadowData, HiZCB, SSGICB, SkylightingCB, IBLCB, and LiteParams.DeferredLights
at byte 352. I found no crash and no COM-lifetime bug.

---

## LIGHT-1 Medium: shaders compiled synchronously on the render thread in the first world frame after load (candidate for the "hang ~1 s after load, cold cache" open bug)

- Where:
  - src/Features/HiZOcclusion.cpp:268-276 (EnsureResources -> PostProcess::CompileCS x3, called from Prepass)
  - src/Features/LightLimitFix.cpp:773-777 (EnsureResources -> Compile x2, called from Prepass)
  - src/Features/ScreenSpaceGI.cpp:617-618 (Draw -> CompileShaders, 9 CS passes, AfterOpaque / composite)
  - src/Features/Skylighting.cpp (CompileCS, SetupResources and Prepass on a generation change)
  - src/Features/IBL.cpp (CompileCS, SetupResources and Prepass on a generation change)
- What: each path calls ShaderCompiler::Compile directly on the render thread. HiZ and LLF compare against
  `compiledGeneration = ~0u`, so they always compile on the first main-world Prepass, which is the first world frame after
  the loading screen. With a warm disk cache this is a file read. With a cold cache (first run, cache cleared, or any
  .hlsl mtime change: the tree stamp invalidates the whole cache, ShaderCompiler.cpp:66-67) it runs fxc on the render
  thread. The precompile pool is filling the cores at the same moment. Deferred (composite) and DeferredLights already
  use ShaderCompiler::Enqueue for this reason (0.10.5 "no render-thread compile"), but these five features do not.
- Trigger: cold shader cache, first world frame. HiZ and LLF are on by default. SSGI, Skylighting and IBL add more
  compiles when they are enabled; the 9 SSGI passes are the heaviest.
- Player effect: the game freezes for a second or more, about 1 s after the load finishes. It looks like a hang and only
  happens with a cold cache, which fits the open bug. It is a stall, not a deadlock: Compile takes no global lock
  (ShaderCompiler.cpp:97-111).
- Confidence: confirmed by reading that the compiles are synchronous and when they run. That they cause the reported hang
  is likely but not proven. A Task Manager dump during the hang would show fxc / D3DCompile frames on the render thread.
- Fix direction: queue these compiles with ShaderCompiler::Enqueue and take the result on the render thread, as
  Deferred::ShadersReady / TakeCompiled do. Leave the feature idle (status "compiling") until the shader is ready.

## LIGHT-2 Medium: under Reverse-Z the deferred light pass reads the PS's reversed depth at CS t17 (LLF contact shadows)

- Where: src/Features/DeferredLights.cpp:300-306
  ```
  ID3D11ShaderResourceView* sceneDepth = nullptr;
  c->PSGetShaderResources(kSceneDepthSlot, 1, &sceneDepth);
  ...
  c->CSSetShaderResources(kSceneDepthSlot, 1, &sceneDepth);
  ```
- What: PS t17 is kPOST_ZPREPASS_COPY's engine SRV (SharedData.cpp:336-339). Under Reverse-Z that target is converted:
  replica draws (REVERSE_Z-aware) keep the native reversed view bound, and the last PS draw before Deferred::End is a
  replica decal or Lighting draw. ERDeferredLightsCS is compiled without REVERSE_Z and gets the forward PerFrame
  (BindForCompute). LiteShaders' own Dispatch never goes through ReverseZ::BeforeDraw, so nothing swaps in the mirror.
  LightLimitFix::ContactShadows / GetContactShadowSceneDepths then pass the reversed values through the forward
  GetScreenDepth (SharedData.hlsli:854, `w / (-d*z + far)`). Near geometry (d close to 1) reads as far away and sky
  (d = 0) reads as the near plane.
- Trigger: Reverse-Z on, Deferred on, DeferredLights phase 2 on, LLF "Enable contact shadows" on. All four are opt-in.
- Player effect: deferred-lit pixels get missing or wrong contact shadows from point lights. Forward-lit pixels march
  correctly (PS REVERSE_Z), so a hard seam can appear between the two paths. The pass's "difference" debug view shows it.
- Confidence: confirmed by reading (the binding and the formula). Not observed in game.
- Fix direction: when ReverseZ::Active(), bind ReverseZ::ForwardDepth(sceneDepth), or simply a_in.depth, which is already
  the forward mirror. Keep the AddRef / Release pairing.

## LIGHT-3 Low: the DeferredLights b13 switches reach the GPU one frame late

- Where: src/Features/DeferredLights.cpp:262-265 (SetLiteParams in BeginFrame, called from Deferred::Start mid-frame);
  src/SharedData.cpp:414-421 (b13 is uploaded only at the first draw of a frame); FlushLiteParams is called only by
  ERGIVolume.cpp:466.
- What: BeginFrame runs at the first opaque batch. Shadow-map and sky draws have already passed SharedData::OnDraw's
  once-per-frame upload by then. The new b13 values reach the GPU only at the next frame's first draw. Meanwhile the C++
  side acts on them in the same frame: `frameActive` gates Dispatch, `pbr` picks UAVs, and the composite reads t28.
- Trigger: any change to the DeferredLights params (phase toggles, debug view, the True PBR or shadowed bits, a fallback
  that zeroes `p`), while ER GI Volume is off. ER GI's Prepass flush hides the lag when it is on.
- Player effect: on the frame a phase turns off, the DEFERRED Lighting PS still skips the sun / owned point lights
  (stale b13), but the pass does not run. Those pixels lose that light for one frame, a dark flash. On the frame a phase
  turns on, the pass runs against b13 = off and adds nothing (harmless).
- Confidence: confirmed by reading.
- Fix direction: call SharedData::FlushLiteParams() right after SetLiteParams in BeginFrame.

## LIGHT-4 Low: HiZ decides reversed depth from the format, against its own comment (latent false-occlusion risk)

- Where: src/Features/HiZOcclusion.cpp:260-263
  ```
  // ... Not from the format: Terrain Blending's R32F blended copy is forward.
  const bool wantReverse = ReverseZ::Active() && (sd.Format == DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS || sd.Format == DXGI_FORMAT_R32_FLOAT);
  ```
- What: the comment says R32_FLOAT means Terrain Blending's forward copy, yet R32_FLOAT is accepted as reversed. It is
  harmless today only because TerrainBlending stands down under Reverse-Z (TerrainBlending.cpp:129).
- Trigger: any future path that puts a forward R32_FLOAT view in kPOST_ZPREPASS_COPY.depthSRV while Reverse-Z is active.
- Player effect, if triggered: the pyramid's min-reduction keeps the nearest depth, and the reversed linearization is
  applied to forward depth. That produces massive false occlusion: objects vanish, holes, and the draw count drops.
- Confidence: confirmed by reading that the code contradicts the comment. Not active today.
- Fix direction: decide by identity. Reversed only if the SRV is the converted engine view (ReverseZ::DescribeSRV
  reports "native"), never by the format.

## LIGHT-5 Low: HiZ Collect pushes to its thread lists without a lock while Consolidate / ClearThreadLists iterate them under one

- Where: src/Features/HiZOcclusion.cpp:207-226 (Collect: `list->push_back(a_geo)` without listsLock) vs Consolidate:228-240
  and ClearThreadLists:221-226 (under listsLock).
- What: if any kNormal + WorldRootCamera RegisterObject call on a worker thread overlaps Prepass (Consolidate) or
  FrameBoundary (ClearThreadLists), a vector is reallocated while it is iterated or cleared. Bottled has the same
  pattern.
- Trigger: only if cull jobs for the main view can overlap the render thread's first opaque batch or Present. I could not
  confirm this from the code.
- Player effect: a rare crash inside std::vector, or an object tested against another frame's list.
- Confidence: speculative.
- Fix direction: swap each thread's vector under a per-list lock, or double-buffer per frame. Cheap, since contention is
  once per frame.

## LIGHT-6 Low: SSGI applies a deferred-mode result in forward the frame after deferred stops

- Where: src/Features/ScreenSpaceGI.cpp:364-370 (Prepass validity: `lastRunFrame + 1 == frame` only).
- What: when frame N ran SSGI inside the deferred composite (radiance = diffuse-only kMAIN, G-buffer normals) and frame
  N+1 falls back to forward (Deferred::Start returned early, for example while the composite variant recompiles after a
  settings change), the forward Lighting PS applies frame N's result as a forward result. The variant is not part of the
  validity check.
- Player effect: a one-frame AO / IL brightness pop when deferred toggles or recompiles.
- Confidence: likely.
- Fix direction: record whether the last run was deferred and require the same mode, or queue a reset when the mode
  changes.

## LIGHT-7 Low: an overflow of the cluster index list drops lights at random

- Where: package/Shaders/LightLimitFix/ClusterCullingCS.hlsl (InterlockedAdd of the unclamped count, then
  `visibleLightCount = min(visibleLightCount, capacity - min(offset, capacity))`); budget clusterCount x 128
  (LightLimitFix.cpp:91, 761).
- What: once the global budget is used up, the clusters that reach InterlockedAdd last get zero or truncated lists. Which
  clusters those are depends on GPU scheduling.
- Trigger: very light-heavy scenes, or large ISL radii (an average over 128 lights per cluster). Rare.
- Player effect: point lights flicker in random screen tiles from frame to frame.
- Confidence: confirmed by reading. Upstream CS has the same behaviour.
- Fix direction: raise the budget, or log / overlay when lightIndexCounter exceeds capacity (a cheap readback) so it can
  be diagnosed.

---

## Open-bug triage (area-specific)

- Hang ~1 s after load, cold cache: LIGHT-1 is the strongest candidate in this area: synchronous fxc on the render thread
  in the first world frame.
- Terrain holes with draw-count drops: HiZ is the natural suspect, but I found no active defect. Terrain chunks have no
  TESObjectREFR userData, so they are never collected. The test shader matches Bottled. The depth convention is right
  for every live combination (Terrain Blending is off under Reverse-Z). The only path that could produce exactly this
  symptom is LIGHT-4, and it is latent. An A/B with HiZOcclusion off (no recompile) while reproducing still settles it
  fastest. The per-frame "culled N" count on the perf overlay should match the drop.
- Grey layer over the ground / grey-green faces: no defect in this area that explains them. The deferred composite's
  ambient rebuild and SSGI IL are faithful ports. One side note: SSGI IL adds `ssgiIl * linAlbedo` (green from nearby
  foliage), which tints faces only when SSGI is on.

## Not reviewed / limits
- ReverseZ.cpp: reviewed fully for the flip / clear / mirror logic. The DebugQuery helpers were skimmed only.
- LightLimitFixLocalShadows.cpp: reviewed the copy, upload and rebase paths only, not the slot rotation and eviction
  bookkeeping (~600 lines, off by default).
- SSGI HLSL passes, UpdateProbesCS and DiffuseIBLCS were not read in depth; they are unmodified CS ports apart from paths.
- Nothing was run or tested in game. Everything above comes from reading the code.

---

# LiteShaders ER-feature review (read-only), base dlss-phase3 @ b68123b

Scope read: ERTemporalAA (own resolve only), ERTonemap, ERAntiAliasing, ERSharpen, ERAtmosphere, ERLightShafts,
ERVolumetricFog + ERFog/*.hlsl*, ERFogVolumes (skim), ERAOShadows + ERAO/*, ERReflections, ERMaterials, ERLightRig,
ERDetailMaps (binding path), ERBRDF, LiteParams.hlsli, LS_ER_FOG blocks in Lighting/Effect/Particle/Water.
Not reviewed in depth: ERDeferredLights.hlsli / ERDeferredLightsCS.hlsl (DeferredLights feature), LUT asset files.
Verified clean (no finding): b13 LiteParams offsets vs every C++ writer (0/112/128/224/240/256/304/336/352/368);
TAAParams / AAParams / ERAOCB (176) / FogCB (240) / tonemap Params layouts; LUT texel-centre math (3D and strip);
RCAS port; tonemap adapt NaN guard; fog slice <-> distance mapping (inject, integrate, composite, particle Fog/Light);
AO history ping-pong; TAA history ping-pong and resize handling.

Counts: Critical 0, High 1, Medium 5, Low 6.

---

## ER-1 (High) ER fog shades this frame with the engine PerFrame, not the main-camera snapshot
- Where: src/Features/ERVolumetricFog.cpp:411-412 (`SharedData::BindForCompute(); SharedData::BindPerFramePS();`),
  src/SharedData.cpp:496-503 (both bind `ReverseZ::ForwardPerFrame(EnginePerFrame())`), vs BindForPost
  src/SharedData.cpp:451-458 (binds the first-upload snapshot `g_frameCB` when CameraAge is fresh).
- What: inject CS (RayDirection, CameraPosAdjust, GetShadowDepth), integrate CS and the composite PS
  (CameraViewProjInverse depth reconstruction, OpticalDepth camera Z) read whatever camera the engine uploaded LAST
  before RenderWorld -> BlendedDecals. The reprojection's previous camera, however, is the first-upload snapshot
  (ERVolumetricFog.cpp:443-449). CHANGELOG 0.8.6 documents that a world pass makes 8-9 PerFrame uploads and the last
  can be another camera; that was fixed for post passes (BindForPost) and for the fog's *previous* matrices (0.11.6),
  but not for the fog's *current* camera.
- Trigger: any frame whose last PerFrame upload before the call site is not the main camera.
- Effect: composite reconstructs distance with the wrong inverse -> fog amount / analytic tail on far geometry jumps
  between frames; inject rays and the snapshot-based reprojection disagree -> history smear. Strong candidate for the
  open "ER fog distant-ridge flicker" (0.11.6 / 0.11.7 fixed only the previous-camera half).
- Confidence: likely. Binding confirmed by reading; whether the engine buffer is a different camera at this exact
  call site is not verified (the overlay "pass ends on another camera" line would show it).
- Fix: give the fog (and ER AO / ER GI, which also call BindForCompute) the same snapshot-first binding as
  BindForPost, e.g. BindForCompute/BindPerFramePS upload `g_frameCache` when CameraAge <= kMaxPostCameraAge.

## ER-2 (Medium) ER Atmosphere and ER Light Shafts still use the sky threshold fixed for ER fog in 0.11.4
- Where: src/Features/ERAtmosphere.cpp:67 and src/Features/ERLightShafts.cpp:97 (`skyDepth = 0.9999f`);
  ERAtmosphere.hlsl:41 `sky = depth >= Misc.x`; ERLightShafts.hlsl:63 `step(Mask.xxxx, d)`.
- What: CHANGELOG 0.11.4 (lines 758-762): forward depth 0.9999 is reached ~150k units out (1 - d ~ near / z), so
  distant LOD mountains count as sky. ER fog got 0.999999 plus a migration of saved 0.9999; the other two did not.
- Trigger: exteriors with LOD terrain past ~150k units, whenever ER fog is not running (ER Atmosphere only stands down
  while ER fog runs) and with ER Light Shafts on.
- Effect: farthest ridges get the reduced "sky amount" haze (crisp next to fully hazed nearer ridges); ridge pixels
  near the threshold toggle sky / not-sky as the camera moves (depth quantisation) = distant-ridge flicker. Light
  shafts treat bright far mountains as sky and emit rays from them.
- Confidence: confirmed-by-reading (same defect class the changelog already proved for the fog).
- Fix: default 0.999999 and the same "saved 0.9999 -> new default" migration in both LoadSettings.

## ER-3 (Medium) Post-chain haze / rays use jittered depth on the already temporally resolved image
- Where: ERTemporalAA.cpp:479-495 resolves kMAIN in Main_PostProcessing before ISHDR; src/Hooks.cpp:637 then runs
  PostProcess::Run (ERAtmosphere, ERLightShafts) with this frame's depth (t17) and jittered CameraViewProjInverse.
- What: depth and matrices still carry this frame's sub-pixel jitter while colour is the resolved (unjittered)
  history blend; both shaders make binary sky tests per pixel (ERAtmosphere.hlsl:41, ERLightShafts.hlsl:63).
- Trigger: ER Temporal AA (or the DLSS resolver) on, with ER Atmosphere or ER Light Shafts on.
- Effect: silhouette pixels (ridge vs sky, foliage vs sky) flip haze/sky classification every frame after the
  resolve, so the flicker is never averaged: shimmering haze outlines on far ridges and tree tops.
- Confidence: likely (ordering confirmed; visual magnitude untested).
- Fix: run these two effects before the resolve (from the Main_PostProcessing hook, ahead of Resolve) or soften the
  sky test (fraction of a 2x2 gather, as the light-shaft mask already does) so the post-resolve result is stable.

## ER-4 (Medium) Without Linear Lighting, menu 3D renders go through the full ER tonemap, auto exposure and post chain
- Where: RenderToUI is only set by LinearLighting's RenderMenuScene detour, and only when LL is active
  (src/Features/LinearLighting.cpp:576-583 `if (!g_active) return func(...)`). The guards that depend on it:
  PostProcess.cpp:177 and :282, ERTemporalAA.cpp:320. ERTonemap.cpp:473-482 always meters/adapts.
- What: PostProcess.cpp:281 notes UI3DSceneManager renders (inventory, barter, magic items) also hit ISHDR. With LL
  off they are not recognised: ERTonemap meters the item scene into the same `adaptTargets` ping-pong the world uses,
  and the shared `static auto last` delta (PostProcess.cpp:314-316) is split between the two calls; the post chain
  (ERAtmosphere, ERLightShafts) runs on the item scene with the main depth binding.
- Trigger: Linear Lighting off + ER Tonemap on + inventory/barter/magic menu with an item preview.
- Effect: exposure drifts toward the mostly empty item scene while the menu is open and pumps after closing; item
  preview gets ER bloom/vignette/haze. Possible (speculative) contributor to "world-map flicker + Tab" if the map/Tab
  menus also invoke ISHDR more than once per frame.
- Confidence: likely for the mechanism (confirmed the flag is LL-only); visual effect untested.
- Fix: set a UI3D flag in a detour that runs regardless of LL; skip metering/adaptation (or use separate state and
  delta time) for those calls and skip the post chain there.

## ER-5 (Medium) ER Reflections may read last frame's normal / SSR-mask target in forward mode
- Where: src/Features/ERReflections.cpp:229-243 `NormalTarget()`.
- What: forward mode picks kNORMAL_TAAMASK_SSRMASK_SWAP only if it is bound as RT2 at the call site; if RT2 is not
  bound it always falls back to kNORMAL_TAAMASK_SSRMASK. Deferred mode instead asks the shadow state
  (`renderTargets[2]`). If the engine ping-pongs the pair (it keeps the previous frame's for TAA; ER TAA forces the
  engine TAA flag on) and RT2 is not bound at RenderWorld -> BlendedDecals, every other frame reflects with the
  previous frame's normals and glossy mask.
- Trigger: forward path, ER Reflections on, normal-target swap active, RT2 unbound at the call site.
- Effect: reflections land on last frame's pixels; invisible when still, a grey/sky-coloured sheet on alternate
  frames while the camera moves. Matches the open "watery grey layer that flips on camera movement" (on the user's
  A/B list).
- Confidence: speculative (swap behaviour and RT2 binding at that call site not verified).
- Fix: resolve the current target from the shadow state in both modes; log which one was used once per change.

## ER-6 (Medium) ER fog leaves one frame with no fog, or double fog, at every start/stop
- Where: ERVolumetricFog.cpp:334 (`PushLite(... lastFrame + 1 == frame)` at FrameBoundary), early returns in Run
  :385-399; `Running()` :339 (`frame - lastFrame <= 1`) used by ERAtmosphere.cpp:170.
- What: vanilla-fog suppression (b13 ERFogVanilla.x) and ER Atmosphere's stand-down are decided from the previous
  frame. A frame where Run returns early (MapMenu opened, replica not seen, targets missing) still has ERFogVanilla=1
  and Running()=true: ISSAOComposite drops the vanilla fog, no ER composite runs, ER Atmosphere stands down. The first
  frame the fog runs again has ERFogVanilla=0 while the ER composite also runs (vanilla + ER fog).
- Trigger: opening/closing the world map, any frame the replica check or target lookup idles the fog.
- Effect: one-frame fog pop (unfogged flash, then a double-fogged flash) on those transitions.
- Confidence: confirmed-by-reading for the logic; one-frame visibility not observed.
- Fix: decide and flush the b13 vanilla flag in the same frame before ISSAOComposite (or keep compositing last
  frame's volume on idle frames), and base Running() on "ran this frame" when queried from post.

## ER-7 (Low) ER TAA history survives camera cuts
- Where: ERTemporalAA.cpp:283-292, 246 (resets only on loading-screen exit, resize, takeover).
- Trigger: 1st/3rd person toggle, dialogue / kill cams, same-worldspace teleports without a load screen.
- Effect: one or two frames of smeared ghosting (neighbourhood clip limits it).
- Confidence: confirmed-by-reading. Fix: reset when the main-camera snapshot jumps (translation / rotation threshold).

## ER-8 (Low) ER TAA can ship a raw jittered frame
- Where: ERTemporalAA.cpp:320-321 returns true (vanilla TAA kept off) when CameraAge > kMaxPostCameraAge.
- Effect: the jittered frame reaches the screen unresolved (one-frame shake) whenever the camera snapshot is stale.
- Confidence: confirmed-by-reading. Fix: return false there so vanilla TAA resolves, or resolve anyway.

## ER-9 (Low) ER Tonemap has no Sanitize; typed values can produce NaN/white frames
- Where: ERTonemap.cpp:192-239 (clamps only in LoadSettings), DrawSettings :279-364, shader Linearize
  ERTonemap.hlsl:59 `pow(max(c, 0), Exposure.w)`.
- Trigger: Ctrl+click typing Source gamma <= 0 (or other out-of-range values) in the menu.
- Effect: gamma 0 = white frame; negative = pow(0, -x) = inf -> NaN through bloom/exposure until restart.
- Confidence: confirmed-by-reading. Fix: override Sanitize with the LoadSettings clamps and call it from DrawSettings.

## ER-10 (Low) ER fog keeps its volumes after being turned off
- Where: ERVolumetricFog.cpp (no release path; EnsureResources :540-552 only allocates).
- Effect: 3 RGBA16F volumes + tail stay resident (~44 MB Medium, ~124 MB High) after disabling, unlike ER AO / ER TAA
  which drop their textures. Confidence: confirmed-by-reading. Fix: drop on !enabled in FrameBoundary.

## ER-11 (Low) Particle ER fog adds in-scatter regardless of blend mode
- Where: package/Shaders/Particle.hlsl:625-631 (`Color = Color * T + S`), contrast Effect.hlsl (ADDBLEND zeroes fog
  colour) and Lighting.hlsl (AdditiveLighting zeroes fogColor).
- Trigger: additively blended BSParticleShader draws (if any) inside the fog.
- Effect: each overlapping additive particle adds fog colour -> glowing fog-coloured quads/streaks at distance.
- Confidence: speculative (did not confirm which particle draws are additive). Fix: scale S by 0 for additive blends.

## ER-12 (Low) ER Detail Maps binding cache is only invalidated once per frame
- Where: src/Features/ERDetailMaps.cpp:335-348 (`bindingValid`), reset only at FrameBoundary :252 and Reload.
- What: PS t23 / b8 are assumed untouched between detail draws for the whole frame; any in-frame rebinding of those
  slots by other code without restore (t23 is also a PhysicalSky slot in Common.hlsli:569) leaves later detail draws
  reading foreign data.
- Confidence: speculative (no offending binder found in this pass). Fix: re-check the bound slot (or invalidate in
  the StateBackup-less passes) before skipping the bind.

---
Open-bug mapping: fog distant-ridge flicker -> ER-1 (best candidate), ER-2/ER-3 when ER Atmosphere is the haze;
grey layer flipping with camera -> ER-5 (speculative); world-map flicker + Tab -> ER-4/ER-6 (speculative);
grey-green faces and terrain holes -> no candidate found in the ER code read.

---

# LiteShaders review: landscape / grass / materials (read-only, base dlss-phase3 @ b68123b)

Scope read: TerrainBlending, TerrainHelper, LandscapeSeams (hooks, locking, sweep), LODBlending, HorizonFix, TruePBR.cpp
(hooks, LAND setup, SetupMaterial), TruePBR/* (diffed against Bottled: verbatim apart from accessor renames;
`textureSetLock` matches CommonLib offset 0x98), TruePBRGrass, GrassCollision, GrassOptimizations.cpp, GrassOptimizations/*
(diffed against Bottled: Culling/Store/Buffers/HiZ are near-verbatim), ExtendedMaterials, WetnessEffects (CB layout checked
against SharedData.hlsli), SnowCover (Bind only), the relevant Lighting.hlsl / DepthBlend / GrassCullingCS / GrassHiZCS
paths, plus the Hooks.cpp BeginTechnique code that decides whether a terrain quad draws.
Texture-slot audit: t20, t55, t80-t97, t100 (VS), t104-t121 do not collide with anything compiled in LiteShaders (the
t109-t116 declarations in PhysicalSky / ViewMedium are behind PHYSICAL_SKY / EXP_HEIGHT_FOG, never defined).
Latest LiteShaders.log (0.29.1) has no warnings or errors, but Reverse-Z was active in that session, so Terrain Blending
was off; it shows 196 PBR texture sets loaded.

Counts: Critical 0, High 2, Medium 3, Low 4.

---

## TERR-1 - High - Terrain Blending sends every z-prepass draw twice
- File: src/Features/TerrainBlending.cpp:192-194 (Immediate)
- What's wrong: the indentation suggests a braced block, but there are no braces:
  ```
  if (inTerrain)
      Prof::Scope engine(Prof::kEngine);
      RenderPassImmediately::func(a_pass, a_technique, a_alphaTest, a_renderFlags);  // first of two draws
  ```
  Only the `Prof::Scope` declaration belongs to the `if`. The `func` call runs for every pre-pass draw, and then
  control falls through to line 208-209, which calls `func` again. Near terrain should draw twice, and it does. Every
  other pre-pass pass (all objects, rocks, trees, grass, and far terrain) also draws twice. Bottled
  (TerrainBlending.cpp:333) braces the block and draws non-terrain passes once.
- Trigger: Terrain Blending running. That means Reverse-Z is off, Lighting replacement is on, and SSGI has not
  failed. It has only been able to run since 0.27.5, which fixed its startup.
- Player-visible effect: z-prepass draw calls and CPU submit cost roughly double. The user's 0.7.2 overlay measured
  about 84k grass draws in that pass. The draw counters also double. The image looks the same because the second
  depth-only draw is redundant. Grass Optimizations' `DrawInstanceTriShape` and the HiZ/stat paths also run twice per
  pass.
- Confidence: confirmed by reading (C++ if-statement scoping), with the upstream difference shown above.
- Fix direction: wrap lines 193-194 in braces so only terrain gets the extra first draw. Line 209 then stays the single
  draw for everything else.

## TERR-2 - High (strongest candidate for the open "terrain holes, draw count drops" bug, on the PBR modlist)
- File: src/Hooks.cpp:262-271 (BeginTechnique; called by the TruePBR / LandscapeSeams paths in this area)
- What's wrong: for a Lighting MTLand / MTLandLODBlend pass with the TruePbr bit, `BeginTechnique` returns false when
  the replica VS/PS for `g_lookupPixel` is not yet in the cache. The engine then skips the quad entirely. The lookup
  descriptor combines PBR, LandscapeSeams (bit 5), the DEFERRED bit (`Deferred::InPass()`) and AnisoLighting (glint).
  Each new combination therefore hides every quad that uses it until that permutation compiles, and forever if it
  fails ("a FAILED line for it means it stays hidden").
  LandscapeSeams makes this worse. Healing runs on load threads (LandSetup -> Rebuild) and switches a quad from
  non-seams to seams later. The quad then needs a new permutation, so it can vanish after it already drew. A shader
  generation bump, such as a feature toggle that changes defines, hides all PBR terrain at once.
- Trigger: PBR landscape textures (the second modlist: CS True PBR + PBR Landscapes, 196 PBR texture sets in the log)
  combined with a cold or invalidated shader cache, a new seams/deferred/glint combination, or a compile failure.
- Player-visible effect: whole 2048-unit terrain quads are missing. The draw count falls by the number of skipped
  quads. That matches "terrain holes + draw count drops". Holes appear as cells load and may persist.
- Confidence: the mechanism is confirmed by reading. The link to the video is likely but not proven, because the
  current log has no "replica not ready, quad skipped" lines (that session used Reverse-Z and may have had a warm
  cache).
- How to verify: grep LiteShaders.log from a hole session for `True PBR terrain VS ... quad skipped` and for
  `FAILED` compile lines. A/B with LandscapeSeams off and Deferred off.
- Fix direction: do not skip PBR terrain. Either block on (synchronously compile) that permutation the first time, or
  pre-compile the small MTLand PBR set (seams × deferred × glint) at load. Also add a permanent fallback, such as the
  non-seams / non-deferred PBR permutation, if the requested one failed.

## TERR-3 - Medium - PBR landscape draws with the previous draw's textures whenever PBR is not on the replica path
- File: src/Features/TruePBR.cpp:612-627 (LAND_SetupMaterial) and :629-647 (Lighting_SetupMaterial, lines 636-639)
- What's wrong: when a cell loads, its LAND material becomes a `BSLightingShaderMaterialPBRLandscape` if
  `Renderable()` was true at that moment. Later, `GetRenderPasses` sets the TruePbr bit only while `Renderable()` is
  true. Without the bit, the pass goes down the vanilla path, and `Lighting_SetupMaterial` sees the PBR land vtable
  and returns without binding anything (comment: "the quad keeps the last bound textures"). The same early return
  happens when the TruePbr bit is set but `Hooks::PBRTechniqueActive()` is false.
  The reverse case also exists: cells loaded while PBR was off keep vanilla materials after PBR is switched on.
- Trigger: True PBR toggled off at runtime, Lighting replacement switched off, the Lighting cache disabled after a
  failure (`ShaderCache::Enabled(Lighting)` false), or a PBR pass that did not get the PBR PS object.
- Player-visible effect: terrain quads tinted with the textures of whatever mesh drew before them (wrong colours, grey
  or green patches) until the cells reload. This can look like a material or face colour bug.
- Confidence: confirmed by reading. Partly documented as deliberate in the comment, but the visible result is wrong
  rather than a safe fallback.
- Fix direction: when PBR cannot draw, bind neutral defaults (`defaultTextureBlack` / normal map) into t0-t13 rather
  than leaving stale slots. Alternatively, skip the quad on that path as TERR-2 does, or rebuild LAND materials on a
  PBR state change.

## TERR-4 - Medium - Terrain Blending far terrain depends on exact depth equality between two vertex shaders
- File: src/Features/TerrainBlending.cpp:184-186, 247-249 and package/Shaders/Lighting.hlsl:973-985, 4150-4155
- What's wrong: every main-world terrain pass is held back and redrawn with alpha blending and a LESS_EQUAL depth test.
  Terrain farther than 1024 units is drawn once in the pre-pass, with the Utility depth VS and no offset. For those
  pixels `blendFactorTerrain = saturate((maskLin - pixelLin)/10)` is about 0. The pixel is opaque only when
  `input.Position.z == depthSampled` holds exactly. That requires the Utility depth VS (replica or vanilla, depending on
  what is compiled) and the Lighting replica VS (with the render-space patch) to be bit-identical. LiteShaders is
  forward-rendered, so alpha 0 shows whatever kMAIN colour sits there (no terrain colour was ever written). A slightly
  larger depth fails the LESS_EQUAL test outright. Bottled uses the same math, but on its own deferred path and
  shaders. LiteShaders has not checked in game that the two shaders produce identical depth.
- Trigger: Terrain Blending running (Reverse-Z off), and the depth VS and Lighting VS not bit-identical. Examples: the
  Utility permutation is still compiling and the vanilla VS is bound, or the replica VSs use different math.
- Player-visible effect: distant terrain holes or flicker beyond about 1024 units, showing background or uncleared
  colour.
- Confidence: speculative (the mechanism is read; equality in game is unverified). Cheap A/B: the holes should
  disappear with Terrain Blending off, or with Reverse-Z on, because Terrain Blending stands down there.
- Fix direction: hold back only terrain within kNearTerrain, matching the pre-pass split, and let far terrain draw
  normally. Alternatively, use a tolerance such as `abs(z - depthSampled) <= 1 ulp` / a linear epsilon instead of `==`.

## TERR-5 - Medium - Held-back terrain is silently dropped if BlendedDecals does not run in that world pass
- File: src/Features/TerrainBlending.cpp:195-200, 270-283 (WorldEnd)
- What's wrong: while `swapped`, every main-world MultiTextureLandscape pass is deferred to `BeforeDecals`. If
  RenderDepth ran but that world pass never reached the ScreenSpaceGI BlendedDecals call site, WorldEnd drops all held
  terrain (logged only once per session). `Running()` only checks that ScreenSpaceGI has not failed. It does not check
  that the call site fired this frame.
- Trigger: any world render path where RenderWorld skips BlendedDecals while the z-prepass ran.
- Player-visible effect: the whole terrain is missing for that frame (a one-frame hole or flash, plus a draw-count
  drop).
- Confidence: likely mechanism, rare trigger (documented as deliberate: "leftovers ... are dropped").
- Fix direction: at WorldEnd, draw the leftovers without blending (opaque, normal depth) instead of dropping them, and
  count the occurrences in the status line.

## TERR-6 - Low - INI settings changed by features are never restored
- Files: src/Features/TerrainBlending.cpp:108-115 (bEnableLandFade -> false), src/Features/ExtendedMaterials.cpp:131-143
  (bLandSpecular -> true)
- What's wrong: both features flip an engine INI setting once and never put it back when the feature or option is
  turned off. bEnableLandFade lives in the [Display] prefs section and may be written back to SkyrimPrefs.ini on exit.
- Effect: after the legacy terrain-parallax option is turned off, vanilla and replica landscape keep using diffuse alpha
  as a specular mask, which looks like a glossy, view-dependent sheen on terrain textures whose alpha is not
  specular. This is a weak, speculative contributor to "watery grey layer that changes with the camera", and only if
  Legacy Terrain was ever enabled. Land fade stays off after Terrain Blending is disabled.
- Confidence: confirmed by reading (restore missing); the visual link is speculative.
- Fix direction: save the original value and restore it when the feature or option goes off.

## TERR-7 - Low - Terrain Blending resources follow only OnResize, not the actual kMAIN size
- File: src/Features/TerrainBlending.cpp:298-350, 398, 405
- What's wrong: the size and format of terrainTex, blended and blended16 are captured once. If kMAIN is recreated
  without our OnResize (an engine target rebuild or another plugin), `CopyResource(terrainTex, kMAIN)` fails silently
  on a mismatch, and the CS dispatch covers the old size.
- Effect: a stale mask, wrong blend alpha, and possible terrain transparency until the next resize.
- Confidence: speculative.
- Fix direction: in EnsureResources, compare the kMAIN texture pointer and descriptor each frame and recreate on change.

## TERR-8 - Low - LandscapeSeams keeps a record for every quad ever visited
- File: src/Features/LandscapeSeams.cpp:788-791, 845-852
- What's wrong: Sweep clears the geometry, grid and resources of unloaded quads but keeps the `Quad` entry (about 0.6
  KB including the border). Entries are erased only on a worldspace change, and only those of other worldspaces.
- Effect: slow, bounded growth: up to the number of quads in the worldspace (tens of MB worst case for all of
  Tamriel). This is not a real leak, because neighbours heal against stored borders, but it is unbounded within a
  session.
- Confidence: confirmed by reading; impact is minor.
- Fix direction: drop entries more than 2 quads away from any loaded quad.

## TERR-9 - Low - SnowCover::Bind leaves stale per-draw ExtraFlags when it returns early
- File: src/Features/SnowCover.cpp:426-429
- What's wrong: when the feature is off or failed, the worldspace has no snow, or the pass has no geometry, the
  function returns without clearing kNoSnow / kNoFoliageTint / kSnowRooftop / kSnowLODTree. The previous draw's bits
  leak into the next draw.
- Effect: harmless while the shader also checks the world enable flag. It becomes latent wrong tint or no-snow per
  draw if another reader uses those bits.
- Confidence: confirmed by reading; impact is low or latent.
- Fix direction: clear the four bits before the early return.

---

## Checked and found OK (not findings)
- Grass HiZ under Reverse-Z: the pyramid reads D3D::DepthSRV (the forward mirror), the cull uses the standardized
  PerFrame, and REVERSE_Z is deliberately not defined, which is consistent. The Terrain Blending depth backup can't
  feed reversed depth because Terrain Blending stands down under Reverse-Z.
- TruePBR/* material classes: verbatim Bottled, layout-compatible with the CommonLib in use.
- WetnessEffects PerFrame/Settings (240/148 B) matches SharedData.hlsli field order. The reciprocal substitutions
  match Bottled.
- LandscapeSeams / TerrainHelper geometry ref-holding and Present-time release match Bottled. The shared_mutex use
  is consistent (generation guard between Heal passes).
- GrassCollision main-thread queue vs render-thread upload: same pattern as Bottled (Skyrim renders on the main
  thread).

---

# LiteShaders review: effects, water, sky (base dlss-phase3 @ b68123b; read-only)

Scope read: src/Features/{DynamicCubemaps,HeatHaze,SubsurfaceScattering,VolumetricLighting,WaterEffects,SkySync}.cpp,
Deferred.cpp EnsureWaterTargets (0.27.5), Hooks.cpp water-cubemap throttle, ImageSpaceShaders.cpp (replacement scope),
SharedData.cpp depth binds, D3D.cpp StateBackup, HLSL: Water.hlsl, ISWaterBlend.hlsl, Sky.hlsl (depth / sun reject),
DynamicCubemaps/*, HeatHaze/Common.hlsli, SubsurfaceScattering/SSSCommon.hlsli, SharedData.hlsli VL block.
Compared against Bottled (D:\Modding\bottled-shaders) and CS where the code is a port.

CameraFX, CapsuleShadows, CloudShadows, ExponentialHeightFog, Effects11: no C++ owner in LiteShaders. Their HLSL is
reached only behind defines that no LiteShaders feature sets (CLOUD_SHADOWS, EXP_HEIGHT_FOG, EFFECTS11, PHYSICAL_SKY).
That code is dead and has no runtime effect. Not reviewed further.

Counts: Critical 0, High 1, Medium 1, Low 5.

---

## FX-1 (High): the 0.27.5 water-history change is half of a Bottled pair; strongest lead for the grey watery layer
- Files: src/Deferred.cpp:626-684 (EnsureWaterTargets); src/ImageSpaceShaders.cpp:29 (`kSupported` lists only
  ISSAOComposite, ISApplyVolumetricLighting and ISCompositeLensFlareVolumetricLighting); package/Shaders/ISWaterBlend.hlsl.
  Bottled reference: src/Hooks.cpp:365-385 (`WaterBlendHistory::BSImagespaceShader_Render`, installed at Hooks.cpp:1353).
- What's wrong: Bottled makes kWATER_1 / kWATER_2 RGBA16F *for its own replaced ISWaterBlend*. That shader stores
  premultiplied coverage in alpha ("Store premultiplied history so transparent clears filter without dark outlines").
  It `discard`s non-water pixels, so Bottled also clears the history render target (renderTargets[1]) to 0 before every
  ISWaterBlend render ("Clear stale coverage left by discarded non-water pixels"). LiteShaders ports only the format:
  - ISWaterBlend is never replaced. ImageSpaceShaders only touches the 3 names in `kSupported`, so the game's own
    ISWaterBlend reads and writes the RGBA16F history. package/Shaders/ISWaterBlend.hlsl is never compiled.
  - The clear-before-render hook is missing.
  - The new RGBA16F textures are created with no initial data. Nothing clears them, so non-water texels keep whatever
    was written last, or whatever the allocation held.
  The CHANGELOG premise ("LiteShaders runs Bottled's water shaders without that replacement") is only half true. Water.hlsl
  is Bottled's, but the history consumer is vanilla.
- Trigger: any frame where ISWaterBlend runs (water mask > 1e-4 anywhere) and motion-vector reprojection samples a stale
  history texel. That is most likely while the camera turns or moves.
- Player-visible: water-coloured history blended over non-water pixels. This fits the open bug "watery grey layer over the
  ground that flips on camera movement": it comes from an image-space pass, not from Water draws, which matches "engine
  Water draws write 0-9 px". The 0.27.4 dump found "kRAW_WATER (88) full of stale streaks", consistent with nothing
  clearing the water targets between frames.
- Confidence: the mismatch is confirmed by reading (kSupported; no ISWaterBlend or clear hook anywhere in src: grep
  `WaterBlend` only hits a Deferred.h comment). That it causes the grey layer is speculative; vanilla ISWaterBlend's alpha
  semantics are not visible from source.
- Fix direction: pick one consistent path.
  (a) Bottled parity: add ISWaterBlend to the verified-layout replacement list (b2 NearFar_Menu_DistanceFactor, t0-t4,
      s0-s4) and port the clear-before-render hook on VTABLE_BSImagespaceShaderISWaterBlend[3] slot 1.
  (b) Revert 0.27.5 to the engine's own format.
  To confirm cheaply first: in a bad frame, dump kWATER_1, kWATER_2 and the water-mask target ISWaterBlend reads at t4,
  and A/B a one-line ClearRenderTargetView on the history RTV before ISWaterBlend.

## FX-2 (Medium): DYNAMIC_CUBEMAPS is compiled in while the cubes are still null, so ambient specular and water reflections go black
- Files: src/Features/DynamicCubemaps.cpp:151 (define always on while enabled), 187-191 (t30 / t31 = null until
  `valid[]`), 215-251 (pool compile); package/Shaders/Water.hlsl:913-925 (interior water samples `EnvTexture` only).
- What's wrong: the define comes from `enabled` alone. The cubes publish only after the 8 compute shaders compile on
  the pool and 3 state-machine steps run (6 for the reflections cube). Until then PS t30 / t31 are null and read 0.
  The define also compiles out patch 81's ambient-specular fallback ("drops patch 81's ambient-specular fold"). A
  compile failure is handled (Fail clears the shader cache), but the compiling window is not.
- Trigger: the first frames after load, every hot reload, and every Linear Lighting toggle (`Variant` change). On a cold
  shader cache the pool is busy with replaced shaders, so the window lasts seconds.
- Player-visible: forward Lighting loses ambient specular, and interior water shows black reflections, until the first
  publish. In deferred exteriors, src/Deferred.cpp:393 binds `EnvReflectionsSRV()` at t7. That stays null until the
  reflections cycle (tasks 3-5) publishes, although `Update()` at 188-190 already falls back to env for the PS path.
- Confidence: likely (by reading; not observed in game).
- Fix direction: bind the default cubemap (or the engine's kREFLECTIONS cube) at t30 / t31 and composite t6 / t7 while
  `valid[]` is false. Make the composite's t7 fall back to env exactly as the PS path does.

## FX-3 (Low): VolumetricLighting replica recompile can race the pool (hot reload only)
- File: src/Features/VolumetricLighting.cpp:257-261, 398-430.
- What's wrong: on a ShaderCompiler generation change, FrameBoundary sets every `r.state = 0`, even for replicas still
  compiling (state 1). Get() then enqueues a second compile of the same replica. Both pool tasks assign `r.cs`, while the
  render thread can read `r.cs` (line 423) as soon as the first task sets state 2. That is an unsynchronised ComPtr
  write/read, and `r.object->shader` is left as a raw pointer to a released shader. HeatHaze.cpp:335 and
  SubsurfaceScattering.cpp:428 guard state 1; VL does not.
- Trigger: "Recompile all" or hot reload while a VL replica is still compiling.
- Player-visible: rare crash in Renderer::DispatchCSShader; normal play is not affected.
- Confidence: confirmed by reading; the trigger is narrow.
- Fix direction: skip the reset for replicas in state 1 (as HeatHaze does), or re-check the generation when the task
  finishes.

## FX-4 (Low): Sky Sync reports "idle" but steers the light when the player has no parent cell
- File: src/Features/SkySync.cpp:319-344.
- What's wrong: with `cell == nullptr` (main menu backdrop, the window during a load), the cell-change block is skipped
  and `worldspaceDisabled` evaluates false on a null worldspace, so `active = true`. The sun / moon light, disc position
  and colours are driven from the climate anyway. Bottled behaves the same (faithful port).
- Player-visible: none known. Overlay / status can say "steering the light" while no world is loaded.
- Confidence: confirmed by reading; impact speculative.
- Fix direction: treat `!cell` as inactive (`return` after `immediateReady = false`), or leave it as Bottled parity and
  record that in DECISIONS.

## FX-5 (Low): the freshly made water-history RGBA16F textures are never initialised
- File: src/Deferred.cpp:647-658.
- What's wrong: CreateTexture2D is called with no initial data and the new RTVs are never cleared. The first frames read
  undefined history (`all(isfinite)` only guards NaN / Inf in Bottled's shader, and vanilla's guard is unknown). This
  overlaps FX-1.
- Trigger: the first ISWaterBlend after the swap (first world frame; after an engine-side recreate).
- Confidence: confirmed by reading; visible effect speculative (NVIDIA usually zeroes new allocations).
- Fix direction: ClearRenderTargetView both new RTVs to 0 right after creation.

## FX-6 (Low): package/Shaders/ISWaterBlend.hlsl ships but is dead
- What's wrong: it is never compiled (see FX-1). Its presence led to the 0.27.5 assumption that Bottled's water blend runs.
- Fix direction: delete it, or wire it per FX-1(a).

## FX-7 (Low): one-time leak when HeatHaze fails mid-draw
- File: src/Features/HeatHaze.cpp:433-440, 366-367.
- What's wrong: `ShadersReady()` throws on compile failure after VSGetConstantBuffers AddRef'd `vsSaved`. The exception
  skips the Release loop at 489-493, leaking two buffer references once (the feature then fails and stops calling Draw).
- Confidence: confirmed by reading.
- Fix direction: call ShadersReady before taking the VS buffers, or hold them in ComPtr.

---

## Open-bug notes
- Grey watery layer: see FX-1 (+FX-5). The cubemap throttle (Hooks.cpp:580-602) and the DynamicCubemaps state machine
  match Bottled line for line. The sky sun / moon depth reject reads the kMAIN depth SRV while the sky draws with the
  z-prepass copy as DSV (SharedData.cpp:567-578), so there is no SRV/DSV hazard there.
- Cold-cache hang ~1 s after load with Sky Sync on: no candidate found in this area.
  - SkySync has no unbounded loop; the only loop is the 16-step bisection in SunCrossingHour.
  - Every relocation ID matches Bottled and CS: Sky::Update 25682/26229, sun position global 527924/414871,
    Sky::UpdateColors 25686/26233, Sky::SetColor 25691/26238 in the CommonLib fork built here, and
    bEnableVolumetricLighting 527940/414913.
  - Sky::Update is detoured with MS Detours (prologue relocated by Detours; an existing E9 is logged and chained).
  - No render-thread wait on the compile pool in DynamicCubemaps, VL, SSS or HeatHaze (all poll an atomic).
  - The one engine-lock touch is `TESObjectCELL::GetNorthRotation()` (extra-data read lock) on cell change, which Bottled
    does identically.
  Look in ShaderCache / ShaderCompiler instead, or take the cdb dump on recurrence as STATE.md says.

## Checked and fine (no finding)
- SkySync: null sky / sun / light / climate / moons guarded; midnight wrap through `std::remainder`; acos / asin clamped;
  normalisation guarded against cancellation; divide-by-zero guards on fade hours and step seconds. The faithful
  Bottled port includes the one-frame lag of the colour hook (UpdateColors runs inside vanilla Sky::Update, before
  SkySync::Update).
- VL / SkySync render-data handshake (BeginSkyUpdate memcmp, then SkySync, then ApplySkyUpdate) does not compound
  intensity.
- Raymarch patch: bytes verified before writing, toggled only at Present, reverted on fail.
- Constant-buffer layouts match the HLSL:
  - UpdateCubemapCB (32 B), b0 UpdateData
  - SpecularMapFilterSettings
  - HeatHazeFrame (12 + 12 float4, then UVMax / Time / Strength)
  - PerFrameSSS (flat Kernels[21*4], [profile][sample] row-major)
  - VL GodRayData at FeatureData 2320 (checked by compile_test)
- StateBackup covers every slot these passes touch (PS / CS t0-17, b0-13, s0-3, CS u0-7); HeatHaze restores VS b0 / b12
  itself.
- DynamicCubemaps: depth is the forward mirror and the shaders compile without REVERSE_Z (consistent); RTVs are unbound
  before reading kMAIN; mip / face subresource math matches Bottled.
- SSS: the scratch textures are rebuilt on resize and on an SSMode switch; no SRV/UAV overlap between passes.

---
