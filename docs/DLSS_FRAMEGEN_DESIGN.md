# LiteShaders: NVIDIA DLSS, DLAA and Frame Generation design

Status: Phase 1 shipped (0.29.1, user-confirmed in game 2026-12-05); Phase 3 update below for review (2026-12-05). Roadmap step 7 (PLAN.md "Next" 3). Author: Claude Code (claude-opus-5-5) for tavvfiq.

## 1. Intent

Give LiteShaders what the user's Bottled Community Shaders setup has (DLSS upscaling, frame generation) and do better on
the two things the user disliked there: ghosting and the 2x frame generation cap. NVIDIA only (user, 2026-12-04: "focus
our implementation on nvidia only, so we can optimize more").

User context (from the conversation and files on disk):
- GPU: RTX 5070 (12 GB), the only GPU. Display 144 Hz, borderless window.
- Bottled settings: DLSS Balanced; Quality / DLAA felt VRAM-heavy; FSR frame generation at 2x.
- Ghosting seen in Bottled: mostly the player character while moving or swinging a weapon; also grass and foliage while
  moving. Unknown whether from the upscaler or from frame generation.
- Test modlist: The Last Prophet (AE 1.7.104). SSE Display Tweaks: borderless, VSync on, FramerateLimit 90
  (FramerateLimitMode 1). No ENB / ReShade binary in the game root (an `enbseries` folder only).

## 2. What exists today

- LiteShaders ER Temporal AA (`src/Features/ERTemporalAA.cpp`, 432 lines) already uses Bottled Upscaling's plumbing:
  engine jitter + motion vectors forced through `ISTemporalAA->taaEnabled` at the `Main_UpdateJitter` call site, our own
  resolve at the `Main_PostProcessing` call site (before ISHDR), jitter off while menus draw (DrawInterfaceStart). DECISIONS
  66 already says DLSS can be "another resolve mode on the same plumbing".
- Reverse-Z (off by default), HiZ, Deferred path with `kMOTION_VECTOR` UAV, PerfOverlay GPU scopes, swap-chain
  Present / ResizeBuffers vtable hooks (`src/Hooks.cpp`), debug query channel.
- Bottled reference (`D:\Modding\bottled-shaders`, survey 2026-12-04): `Upscaling.cpp` + Streamline + DX12SwapChain +
  FidelityFX, ~6,500 lines. Its frame generation is **AMD FSR 3** on a D3D12 proxy swap chain (2x only); Streamline there
  carries only DLSS, Reflex, PCL on the D3D11 device. Render resolution uses the engine's dynamic resolution (render
  targets stay full size, the viewport scales; `BSGraphics::State` dynamicResolution ratios, vanilla DR update NOP'd at
  35556/36555 +0x2D, ratios reset at DrawInterfaceStart 79947/82084). 20+ features read the render size.

## 3. Hard facts that shape the design (checked in the Streamline 2.10.3 SDK docs, extern/Streamline-DX12/docs)

1. DLSS Frame Generation (DLSS-G) is documented for **D3D12 and Vulkan only**: the guide's whole integration is D3D12 /
   Vulkan, and its support check tests only eD3D12Supported / eVulkanSupported (`ProgrammingGuideDLSS_G.md:179-180`, an
   example, not a formal "no D3D11" statement; Step 0 confirms with `slGetFeatureRequirements` on a D3D11 device).
   Skyrim is D3D11, so frame generation needs a D3D12 presenter: a proxy swap chain, the same bridge Bottled built for
   FSR 3 (shared textures + shared fence, D3D12 presents).
2. "Applications can create multiple devices but SL only works with one" (`ProgrammingGuide.md:578`). Streamline must
   live on the D3D12 device (it owns DLSS-G and Present there).
3. DLSS-G **requires Streamline's Reflex** ("any existing regular Reflex SDK integration (not using Streamline) cannot be
   used by DLSS-G", `ProgrammingGuideDLSS_G.md:578`).
4. Multi-frame generation: `DLSSGOptions::numFramesToGenerate` 1 / 2 / 3 = 2x / 3x / 4x, capped by
   `DLSSGState::numFramesToGenerateMax` (RTX 50 reports 3) (`include/sl_dlss_g.h:74-78`).
5. DLSS-G wants **UI Color and Alpha** (preferred) or **Hudless** (fallback) at backbuffer size for a clean HUD
   (`ProgrammingGuideDLSS_G.md:225-237`). Hudless must have the same tonemap and post-processing as the backbuffer
   (`:236`).
7. Calling `D3D11CreateDeviceAndSwapChain` through the Streamline interposer hands that device to Streamline
   (`ProgrammingGuide.md:593`); `slInit` must run before any DXGI / D3D call (`ProgrammingGuideReflex.md:29`,
   `ProgrammingGuidePCL.md:25`).
8. Streamline 2.10.3 `sl_dlss.h:60-63`: DLSS model presets J and K are the transformer presets to use; L and M "revert
   to default, not recommended". Phase 1 uses the NGX SDK directly, so the preset list comes from the pinned DLSS SDK
   version, not from Streamline's header.
6. The production `sl.interposer.dll` loads NVIDIA-signed plugins only: we ship NVIDIA's official binaries, unmodified.

## 4. Goals

- G1 DLAA (native resolution, DLSS anti-aliasing) as a resolve mode next to ER TAA.
- G2 DLSS upscaling: presets Quality / Balanced / Performance / Ultra Performance (render scale from NVIDIA's optimal
  settings query), model preset selectable from the presets the pinned DLSS SDK documents as current (fact 8);
  Default = NVIDIA's pick.
- G3 DLSS Frame Generation 2x / 3x / 4x and Dynamic with Streamline Reflex, toggled on / off and mode changed **without a
  restart** once the proxy is up. Default 2x (user 2026-12-05).
- G4 Less ghosting than Bottled on the two cases the user named, with tools that show which stage causes it:
  motion-vector debug view, correct motion vectors for LiteShaders' grass wind, character motion vectors checked and
  fixed if wrong, a reactive / transparency mask, a frame-generation-only toggle.
- G5 Frame pacing owned by LiteShaders while frame generation runs (user 2026-12-04: Display Tweaks VSync + FPS cap off
  while FG runs is fine). Reflex caps real frames so the output fits the display: fixed refresh = refresh / multiplier
  (144 Hz: 72 / 48 / 36); G-SYNC / VRR active = slightly under that (margin set in the plan from NVIDIA's guidance), VSync
  left to the driver. The user does not know whether G-SYNC is on: LiteShaders detects it (NVAPI G-SYNC query, verified
  in Step 0) and shows / logs it; if detection is unavailable the menu offers "Display: fixed refresh / G-SYNC".
- G6 Every LiteShaders screen-space pass correct at the lower render resolution (G2).
- G7 Visible cost: PerfOverlay scopes (DLSS, FG prepare, proxy copy) + a VRAM line (DXGI QueryVideoMemoryInfo, local
  budget / usage) so "Quality / DLAA eat VRAM" can be measured instead of felt. VRAM is measured only, not a budget
  (user 2026-12-04): render targets stay full size.

## 5. Non-goals

- FSR, XeSS, Intel / AMD paths, any non-NVIDIA fallback beyond "feature unavailable" with a reason.
- Frame generation in exclusive fullscreen (DLSS-G and the proxy need a flip-model windowed swap chain).
- DLSS Ray Reconstruction (needs ray-traced inputs Skyrim does not have), Reflex 2 frame warp.
- Ultra-wide / custom resolutions beyond what the engine already renders.

## 6. Anti-goals (a failure even if it technically works)

- More ghosting than Bottled on the character or grass.
- ER passes (AO, contact shadows, SSR / ER Reflections, volumetrics, deferred lights) visibly wrong or offset at
  render scale < 1.
- A crash or black screen when the NVIDIA DLLs are missing, the driver is old, or another mod also hooks the swap
  chain: every failure must leave vanilla presentation working and say why in the log and menu.
- Input lag worse than Bottled's at the same real frame rate (Reflex must actually run).

## 7. Architecture

Three phases; each ships and is tested in game on its own. Later phases build on earlier ones; none needs a rewrite.

### Phase 1: DLAA on D3D11 (native resolution)

- DLSS runs on the **D3D11 device through NVIDIA's NGX SDK directly** (DLSS SDK, `NVSDK_NGX_D3D11_*`), not Streamline
  (fact 2: Streamline belongs to the D3D12 device in Phase 3). Ruling (Claude): keeps the upscale on the D3D11 timeline,
  no mid-frame D3D11 -> D3D12 -> D3D11 round trip.
- New feature `DLSS` ("NVIDIA DLSS", menu group Anti-Aliasing) as a resolve mode of the ER TAA plumbing: when DLSS is on
  it runs at the `Main_PostProcessing` site instead of the ER TAA resolve (one owner of jitter + resolve; ER TAA and DLSS
  are mutually exclusive, the menu says so).
- Inputs: kMAIN HDR colour (pre-tonemap), depth (R24G8 or the Reverse-Z float depth; `depthInverted` from Reverse-Z),
  `kMOTION_VECTOR` (scale per DLSS docs, verified with the debug view), jitter offset (the engine's Halton jitter we
  already drive), exposure: NGX auto-exposure first (the ER tonemap's adaptation runs after the upscaler).
- Output written to a scratch texture (input and output must not alias) and copied back to kMAIN before ISHDR.
- Jitter phase count = 8 x (display / render)^2 (NVIDIA guidance; Bottled `Upscaling.cpp:1015`); 8 at native (DLAA).
- Reflex before frame generation (Claude's call, reviewer Q1): Bottled runs Reflex on D3D11 all the time, so LiteShaders
  without it would lag more (anti-goal). Phase 1 adds Reflex through **NVAPI on the D3D11 device** (NvAPI_D3D_SetSleepMode /
  Sleep / SetLatencyMarker; NVAPI SDK headers + nvapi64.lib), sleep at the input poll site (67315/68617 +0x7B). When the
  Phase 3 proxy is active, Streamline Reflex on D3D12 replaces it (DLSS-G requires SL Reflex, fact 3); never both.
- Ghosting toolkit (G4) lands here, because DLAA at native resolution isolates the upscaler from frame generation:
  - Motion-vector debug view (velocity as colour + magnitude, LiteShaders debug views pattern).
  - Grass motion vectors: RunGrass VS outputs the previous-frame wind offset (needs last frame's wind time / params in
    a constant), replica patch. Trees (TREE_ANIM) checked the same way.
  - Character motion vectors: confirm with the debug view whether skinned meshes (player, NPCs, weapons) get previous-
    frame bones; if not, fix (previous bone palette) or mark them in the reactive mask. Which one is decided from what
    the debug view shows, not assumed.
  - Reactive / transparency hints from the engine's TAA mask (as Bottled) plus particles / effects.
- Settings: enabled (off by default), preset (DLAA in Phase 1), model preset, sharpening (ER Sharpen already exists:
  reuse, no RCAS port), MV debug view.

### Phase 2: DLSS upscaling (render scale < 1)

- Render resolution through the engine's dynamic resolution, as Bottled: ratios in `BSGraphics::State`, vanilla DR
  update disabled (35556/36555 +0x2D, byte-checked before patching), ratios reset to 1 around the interface draw
  (DrawInterfaceStart 79947/82084), `UpdateCameraData` after the upscale. Render targets stay full size (no VRAM saving
  from targets; VRAM line in G7 measures what does change).
- Mip bias for texture sampling: log2(render / display) - 1 in the shared constants (Bottled State.cpp:1644-1656).
- Resolution audit, every screen-space LiteShaders pass gets the render viewport (dispatch size, UV scale, history,
  depth reads) or is moved after the upscaler (display resolution): DeferredLights, ERAOShadows (AO + contact shadows),
  ERReflections, ScreenSpaceGI, VolumetricLighting, ERVolumetricFog, ERLightShafts, ERAtmosphere, HiZOcclusion,
  HeatHaze, SubsurfaceScattering, the Deferred composite, WaterEffects / water history, TerrainBlending depth,
  ReverseZ copies, LLF clusters. After the upscaler (display resolution, unchanged): ER Tonemap, ER AA, ER Sharpen, UI.
  Each feature in the audit gets its own small check (debug view or screenshot pair) in the plan.
- Upscaled depth for passes after the upscale that read depth (Bottled UpscaleDepth: full-res depth, refraction normals,
  SAO camera Z, underwater mask) where LiteShaders needs it; the audit decides which.

### Phase 3: Frame generation (D3D12 proxy + Streamline DLSS-G + Reflex)

- Proxy swap chain at device creation: IAT hook on `D3D11CreateDeviceAndSwapChain` (+ `CreateDXGIFactory` to hand out
  `IDXGIFactory4`) at SKSEPlugin_Load, as Bottled. The game gets a plain D3D11 device + a proxy `IDXGISwapChain`; the real
  swap chain is a D3D12 flip-model swap chain created through Streamline's upgraded DXGI factory so DLSS-G intercepts
  its Present.
- Proxy used only when "Frame Generation available" is on (restart to change), the window is not exclusive fullscreen,
  and DLSS-G reports supported; otherwise the normal D3D11 swap chain, no proxy.
- Per frame: game renders into a shared fake backbuffer (D3D11 texture, NT-handle shared) -> D3D11 signals a shared fence
  -> D3D12 waits, copies to the real backbuffer, tags DLSS-G inputs, presents. DLSS-G inputs at display resolution:
  depth + motion vectors (shared copies; after Phase 2 these are upscaled / full-size), **Hudless** colour (copy of the
  frame at DrawInterfaceStart, before the HUD draws: by then ISHDR, ER Tonemap, ER AA and ER Sharpen have run, so it has
  the backbuffer's post-processing, fact 5; the plan verifies that order), camera constants (view / projection, jitter,
  reset on cut). Claude's call: Hudless, not UI Color and Alpha (that needs the Scaleform HUD redirected into its own
  buffer, Bottled's HDRDisplay work); UI Color and Alpha is a later upgrade if HUD artifacts show.
- Device creation order (fact 7): the IAT hook calls the **system** d3d11 / dxgi for the game's D3D11 device (never the
  interposer's), Streamline is loaded and `slInit` runs in SKSEPlugin_Load before our hook can fire, and the D3D12 swap
  chain is made through Streamline's upgraded factory. If another plugin created DXGI objects before `slInit`, Step 0
  shows what Streamline does about it (R2).
- Runtime toggle: DLSS-G mode on / off and multiplier (2x / 3x / 4x) change without a restart while the proxy is up.
  Frame generation is turned off while menus with a paused world are open (inventory, map, console) and on
  loading screens; `reset` set on teleports / camera cuts.
- Reflex (Streamline `sl.reflex` on the D3D12 device): markers simulation start / end, render submit start / end,
  present start / end, low-latency mode on, and the frame cap (G5). Sleep point: the input poll call site LiteShaders
  already hooks (PollInputDevices 67315/68617 +0x7B).
- Frame pacing (G5): with frame generation on, Reflex caps real frames at refresh / multiplier. The menu detects SSE
  Display Tweaks (module loaded) and tells the user to set its FramerateLimit off (or >= refresh) while frame generation
  runs; LiteShaders never writes Display Tweaks' INI.
- Swap-chain consumers inside LiteShaders (PerfOverlay, ImGui menu, screenshot / debug query, Present / ResizeBuffers
  hooks) work on the proxy (Bottled's proxy rejects IDXGISwapChain1+ QueryInterface and buffer counts != 2; we document
  the same limits and log every refused call).

### Phase 3 update (2026-12-05, before the Phase 3 plan)

Where this list and the Phase 3 bullets above differ, this list wins.

**Order.** Phase 2 (upscaling) is deferred; Phase 3 comes next (user 2026-12-05) and runs at native resolution on the
Phase 1 DLAA inputs: depth and motion vectors are already display size, so no upscaled copies are needed. The engine
renders motion vectors only while the ER TAA plumbing runs (ER TAA enabled or DLSS registered as resolver, TemporalHost),
so frame generation requires DLSS or ER Temporal AA to be on; with neither, the menu says "needs DLSS or ER Temporal
AA" and frame generation stays off (builder check 2026-12-05, Claude's call: no new no-jitter / no-resolve mode).

**What the user's Bottled frame generation (FSR 3, 2x) taught** (user 2026-12-05): no HUD smearing, input feel fine at 2x,
no crash from frame generation; stutter on fast camera turns, which the user traced to VRAM pressure (12 GB card).
So: Hudless stays (no UI Color and Alpha work); default 2x; VRAM is the risk to design against.

**Spike facts carried in** (tools/nvspike/REPORT.md, DECISIONS 78; Streamline pinned at 2.14.16, not 2.10.3):
- `PreferenceFlags::eUseDXGIFactoryProxy` is mandatory: Streamline's default mode patches the system DXGI v-tables and
  a D3D11 flip swap chain created afterwards crashed. With the proxy flag, the D3D12 swap chain is created through
  Streamline's upgraded factory and the game's D3D11 objects are untouched.
- `PreferenceFlags::eUseFrameBasedResourceTagging` + `slSetTagForFrame`: without it every tag is rejected and DLSS-G
  silently presents 1 frame. The plugin checks `numFramesActuallyPresented` and shows it in the menu.
- NGX D3D11 DLAA and Streamline DLSS-G D3D12 ran together: 2x / 3x / 4x presented 2 / 3 / 4 frames.

**Startup switch.** "Frame Generation available" (restart to change) is **off by default**, like DLSS: a user who never
opens the menu never goes through the proxy (Claude's call). The mode setting below only matters once it is on.

**Modes** (user 2026-12-05: add Dynamic): Off / 2x / 3x / 4x / Dynamic. The spike's RTX 5070 reported
`numFramesToGenerateMax` 5 (6x possible; fact 4's "3" is outdated); 5x / 6x are not offered (Claude's call: at 144 Hz they
mean 29 / 24 real frames per second).
- Fixed: `DLSSGMode::eOn`, `numFramesToGenerate` = multiplier - 1, multipliers above `numFramesToGenerateMax` + 1 hidden.
- Dynamic: `DLSSGMode::eDynamic`, offered only when `DLSSGState::bIsDynamicMFGSupported` (driver >= 595.41; user has
  617.42); `dynamicTargetFrameRate` = 0 (Streamline targets the display refresh), `numFramesToGenerate` ignored
  (`sl_dlss_g.h:118-120`, `ProgrammingGuideDLSS_G.md:538-560`). Frame cap in Dynamic: the plan takes the rule from the
  programming guide; if the guide is silent, no Reflex FPS cap in Dynamic (Streamline paces to the refresh itself) and
  the in-game check decides (Claude's call).

**VRAM: measure and warn only** (user 2026-12-05: no automatic downgrade or switch-off).
- `eRetainResourcesWhenOff` is set, as the guide recommends (`ProgrammingGuideDLSS_G.md:592-604`): automatic pauses
  (paused menus, loading screens) suspend frame generation and keep its memory, so closing the inventory does not
  hitch. The user switching frame generation to Off calls `slFreeResources`, so its VRAM really comes back.
- The proxy's own textures (two backbuffers, shared depth, motion vectors, hudless; about 5 x 14.7 MB = 74 MB at
  2560x1440) are logged with their byte sizes when created. Engine targets are not created shared, so each input is one
  GPU copy into our shared texture per frame (as Bottled); no further duplicates.
- Perf overlay: frame generation's own VRAM from `slDLSSGGetState` with `eRequestVRAMEstimate`, queried on enable, mode
  change and resize only (the guide says the estimate is costly and rough, `ProgrammingGuideDLSS_G.md:788, 879-888`),
  next to the existing DXGI budget / usage line; the proxy's own total beside it.
- Warning: when DXGI local usage exceeds the local budget, the menu shows and the log records "VRAM over budget:
  stutter likely (usage X / budget Y MB, frame generation ~Z MB)"; logged once per episode, with a margin so it does not
  flicker. No setting changes by itself.

**VSync** (user 2026-12-05, option a). While frame generation runs, LiteShaders presents the D3D12 swap chain with
SyncInterval 1 (tear-free at fixed refresh; G-SYNC is unavailable on the user's display), whatever interval the game
passes, when `DLSSGState::bIsVsyncSupportAvailable` is true (`ProgrammingGuideDLSS_G.md:1097-1141`). If it is false, the
menu says to set VSync "Force On" for Skyrim in the NVIDIA Control Panel (which overrides the app either way). With
frame generation off, the game's own interval passes through unchanged.

**Motion vectors** (user 2026-12-05, Phase 1 debug view): character and weapon coloured, background black while the
camera is still and coloured while it moves, as expected; DLSS showed no smear. Grass wind motion vectors were not
reported: the plan's first in-game step checks grass in the debug view, and a grass fix enters scope only if it fails.

**Reflex.** With the proxy active, Streamline Reflex on the D3D12 device replaces the Phase 1 NVAPI Reflex (fact 3);
the markers stay where DECISIONS 80 put them. With the proxy off (DLSS without frame generation), NVAPI Reflex stays.

**User setup found 2026-12-05** (crash-log module list): SSE Display Tweaks, Steam overlay (`gameoverlayrenderer64`),
NVIDIA capture (`nvspcap64`), EngineFixes, no ENB / ReShade. R2 and R5 apply as written. G-SYNC: NVAPI reports
"not available" in the game, so fixed-refresh caps apply: 72 / 48 / 36 at 144 Hz.

**In-game validation additions:** each of 2x / 3x / 4x / Dynamic (`numFramesActuallyPresented` in the menu matches);
fast camera turns with frame generation off vs 2x, watching the VRAM line and the over-budget warning; turning frame
generation off returns its VRAM (overlay line drops).

## 8. Packaging and dependencies

- NVIDIA binaries, official and unmodified, pinned by version + SHA-256 in the repo tooling (downloaded at build /
  package time, not committed): DLSS SDK `nvngx_dlss.dll` (Phase 1), Streamline `sl.interposer.dll`, `sl.common.dll`,
  `sl.dlss_g.dll`, `sl.reflex.dll`, `sl.pcl.dll`, `nvngx_dlssg.dll` (Phase 3). Installed under
  `Data\Shaders\LiteShaders\NVIDIA\` (loaded by full path, `AddDllDirectory` scoped to that folder). Licence texts ship
  beside them. Versions: the latest official releases at implementation time, recorded in DECISIONS.
- Headers / static libs: DLSS SDK (`nvsdk_ngx_*.lib`, the /MD variant matching our CRT) and Streamline headers; d3d12.lib.
- LiteShaders is personal-use (README: "Personal-use ... Not for redistribution"), GPL-3.0-or-later without a linking
  exception. Builds stay on the user's machine, so NVIDIA's static libs / DLLs raise no distribution question now; if the
  project is ever shared, NGX / NVAPI / Streamline linking and the NVIDIA DLL licences must be settled first (recorded in
  DECISIONS).

## 9. Failure behaviour

- No NVIDIA GPU, driver too old, DLL missing / unsigned, NGX or Streamline init fails: the feature marks itself failed
  with the reason (menu + log); ER TAA (or no AA) and the D3D11 swap chain stay as they are.
- Proxy creation fails at startup: fall back to the game's own D3D11 swap chain in the same call (the hook returns the
  original function's result), log the HRESULT.
- Any per-frame NGX / Streamline error: the frame presents without that stage; repeated errors (N in a row) turn the stage
  off for the session with a log line.
- Debug log (existing LiteShaders log): version, resolved settings, GPU / driver, NGX and Streamline versions, every
  state change (DLSS mode, FG on / off / multiplier, proxy active), every failure with its cause.

## 10. Validation

Tool-level per phase: build, compile_test for new shaders, Python references for jitter / scale / pacing math,
byte-identical replica code when the new defines are off, release tree validator.

In game (user), per phase:
1. DLAA: MV debug view while running and swinging a weapon (vectors follow the character and the blade), grass while
   moving (vectors present on swaying blades), DLAA vs ER TAA screenshots, ghosting judged on the same two cases.
2. Upscaling: each preset; ER AO / contact shadows / reflections / volumetrics / deferred lights line up with geometry
   (no offset, no blocky edges) at Balanced and Ultra Performance; VRAM line per preset; FPS vs Bottled Balanced.
3. Frame generation: 2x / 3x / 4x at 144 Hz; FG-only toggle while swinging (does ghosting appear only with FG?); HUD
   clean; menus / loading / fast travel without artifacts; latency feel at 2x vs Bottled.

## 11. Risks and first checks (Step 0 of the plan)

- R1 NGX on D3D11 and Streamline on D3D12 in one process (both load NVIDIA's NGX runtime). **Step 0, before any Phase 1
  code** (Claude's call, reviewer Q4): a standalone test executable on the user's RTX 5070 (no game) creates a D3D11
  device + NGX DLSS and a D3D12 device + Streamline DLSS-G / Reflex in one process, runs DLSS evaluates and DLSS-G
  presents for a few hundred frames at 2x / 3x / 4x, and reports `slGetFeatureRequirements` for D3D11 (fact 1). Fallback if
  NGX and Streamline conflict: everything through Streamline on D3D12 with an always-on proxy and a D3D11 -> D3D12 ->
  D3D11 round trip for the upscale (one GPU sync per frame); Phases 1-2 would then also need the proxy.
- R2 Hook order with SSE Display Tweaks (both touch swap-chain creation; Bottled ran with it on the user's setup per the
  user, not verified in code). Spike: log the swap-chain desc we receive and the final one; confirm borderless + flip.
- R3 Character motion vectors: unknown until the debug view runs (Phase 1). Fix scope depends on it.
- R4 Engine dynamic-resolution struct fields: Bottled's `BSGraphics::State` layout must match this project's
  CommonLibSSE-NG; verified by offsets / static asserts before any write.
- R5 Overlays (Steam, Discord, RTSS) on the proxy swap chain: may not show; documented, not fixed.
- R6 Reflex on the D3D12 presenter while the game renders on D3D11: whether SL Reflex's sleep still shortens the D3D11
  render queue is unproven. Step 0 measures latency with PCL markers; Phase 3 compares in game against Bottled at the
  same real frame rate.
- R7 Reverse-Z depth (R32G8X24 typeless) as an NGX depth input: format support checked in Step 0.

## 12. Decided by the user / Claude's calls

User 2026-12-05: VSync forced on (SyncInterval 1) while frame generation runs; motion-vector debug view looks right.
User 2026-12-05: Phase 3 (frame generation) before Phase 2; modes Off / 2x / 3x / 4x / Dynamic, default 2x; VRAM
measured and warned about, never acted on automatically; Bottled FG had no HUD smearing or FG crashes, 2x felt fine.
User: NVIDIA only; DLSS + frame generation in scope; design -> review -> plan -> implementation order; Display Tweaks
VSync + FPS cap off while frame generation runs; VRAM measured, not budgeted; G-SYNC state unknown (detected at runtime).

Claude's calls (marked for review): Step 0 standalone spike first; NVAPI Reflex on D3D11 from Phase 1 (SL Reflex replaces
it under the proxy); Hudless (not UI Color and Alpha) for FG; NGX-direct DLSS on D3D11 + Streamline on D3D12 (R1 fallback named); three phases with
DLAA first; DLSS replaces the ER TAA resolve (mutually exclusive); reuse ER Sharpen instead of porting RCAS; Reflex frame
cap at refresh / multiplier owns pacing; FG off in paused menus; NVIDIA DLLs downloaded and hash-pinned, not committed;
install path `Data\Shaders\LiteShaders\NVIDIA\`.

## 13. Left to the builder

Exact hook offsets beyond those named (verified per Address Library + byte checks), constant-buffer layouts, debug view
encodings, menu wording, per-feature resolution fixes (scope set by the audit in Phase 2), test file names.
