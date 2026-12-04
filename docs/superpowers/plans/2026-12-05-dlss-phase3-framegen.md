# DLSS Phase 3 (Frame Generation: D3D12 proxy + Streamline DLSS-G + SL Reflex) Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** Ship NVIDIA DLSS Frame Generation (Off / 2x / 3x / 4x / Dynamic, default 2x) for LiteShaders through a D3D12 proxy
swap chain, with Streamline Reflex, forced VSync, and VRAM measurement + warning (release 0.30.0, off by default).

**Architecture:** At SKSE plugin load, when "NVIDIA Frame Generation" is enabled (restart-only), LiteShaders loads Streamline
(`eUseDXGIFactoryProxy`, `eUseFrameBasedResourceTagging`) and IAT-hooks `D3D11CreateDeviceAndSwapChain`. The hook makes a plain
D3D11 device (system d3d11), a D3D12 device + flip swap chain through the Streamline interposer, and hands the game a proxy
`IDXGISwapChain` whose backbuffer is a D3D11 texture shared with D3D12. Each Present: D3D11 signals a shared fence, D3D12 waits,
copies the shared backbuffer into the real one, tags DLSS-G inputs (hudless, depth, motion vectors captured on D3D11 at
`DrawInterfaceStart`), presents, and D3D11 waits for that frame's D3D12 work. Proxy and DLSS-G code is game-independent
(`src/FrameGen/`) so a standalone harness exercises it without Skyrim; the game glue lives in one feature file.

**Tech Stack:** C++23, CommonLibSSE-NG, xmake, D3D11 + D3D12, Streamline SDK v2.14.16 (pinned zip, already fetched), NVAPI
R620 (unchanged), Python 3 references.

**Spec:** `docs/DLSS_FRAMEGEN_DESIGN.md` (Phase 3 section + "Phase 3 update (2026-12-05)", which wins; approved 2026-12-05).
Evidence: `tools/nvspike/REPORT.md` (R1 pass only with `eUseDXGIFactoryProxy`; tags need frame-based tagging).

## Global Constraints

- NVIDIA only. Every failure (Streamline missing / unsigned / init error, proxy creation, DLSS-G unsupported) leaves the game
  presenting: proxy creation failure falls back to the original `D3D11CreateDeviceAndSwapChain` in the same call; a
  per-frame DLSS-G error turns frame generation off for the session with the reason in menu + log.
- Startup switch = the feature's `enabled` flag ("NVIDIA Frame Generation", restart to apply), **off by default**. Modes
  Off / 2x / 3x / 4x / Dynamic, **default 2x**; 5x / 6x never offered; a fixed multiplier above `numFramesToGenerateMax` + 1
  hidden; Dynamic only when `DLSSGState::bIsDynamicMFGSupported`.
- Frame generation runs only while the ER TAA plumbing ran this frame (DLSS resolver or ER Temporal AA); otherwise menu text
  "needs DLSS or ER Temporal AA" and DLSS-G is suspended.
- VSync: while frame generation runs and `bIsVsyncSupportAvailable`, the real swap chain presents with SyncInterval 1;
  otherwise the game's interval. If unsupported, the menu says to set VSync "Force On" for Skyrim in the NVIDIA Control Panel.
- Reflex frame cap (`ReflexOptions::frameLimitUs`): fixed multiplier m at refresh r = 1e6 / (r / m) us (144 Hz: 13889 /
  20833 / 27778 for 2x / 3x / 4x); Dynamic = 0 (Streamline paces; the guide only says Dynamic "is designed to work with" the
  Reflex limiter, `ProgrammingGuideDLSS_G.md:566-569`); frame generation off = Reflex behaves as Phase 1.
- `eRetainResourcesWhenOff` set: paused menus and loading screens use `DLSSGMode::eOff` and keep memory; the user choosing
  Off calls `slFreeResources(kFeatureDLSS_G, viewport)`.
- VRAM is measured and warned about, never acted on. The proxy logs every texture it creates with its byte size.
- Streamline DLLs shipped official and unmodified, each pinned by SHA-256 inside the extracted zip, signature-checked
  (`sl::security::verifyEmbeddedSignature`) before `LoadLibraryW` by full path from `Data\Shaders\LiteShaders\NVIDIA\`.
- Proxy / DLSS-G code in `src/FrameGen/` uses only Win32, D3D11/12, DXGI, Streamline headers and a log callback (no CommonLib,
  no PCH reliance) so `tools/fgharness` links it unchanged. No d3dx12.h: barriers written out.
- Every new file starts with a plain-language header comment; log lines go to the LiteShaders log with a `[FrameGen]` tag.
- Commit after each task (standing rule). Version bump + release snapshot only in Task 8. Shader changes: new files only
  (`compile_test.py --only FrameGen` + path checks); no replaced shader changes.

## Planning rulings

- 3 real D3D12 swap-chain buffers (the spike's proven count) instead of Bottled's 2: proxy memory is 7 full-size 4-byte
  textures (~103 MB at 2560x1440, `proxy_bytes`), not the design's ~74 MB estimate; logged per texture.
- No VRR margin on the frame cap: G-SYNC is unavailable on the user's display and NVAPI cannot query it through the D3D12
  proxy, so the fixed-refresh rule applies everywhere (cost: a G-SYNC user gets a cap at refresh / multiplier, not slightly
  under it).
- The D3D12 copy + present work is not timed in the perf overlay (PerfOverlay times D3D11 only); "FG inputs" covers the D3D11
  side. Frame generation's own GPU time shows as the FPS result.
- Dynamic mode: `frameLimitUs` 0 (no fixed rule in the guide); Task 9 checks pacing.

## Review Focus

- Proxy creation fails at startup (Streamline DLL missing / unsigned, D3D12 device or swap-chain error): the game starts on its
  normal D3D11 swap chain, LiteShaders works, menu + log name the cause. Test: Task 3 harness `--fail-at <stage>` per stage.
- Alt-tab / borderless resize / resolution change (`ResizeBuffers` through the proxy): shared backbuffer, real buffers and DLSS-G
  inputs recreated at the new size; game-held views released first; no stale size. Test: Task 3 harness resize run + Task 5
  `test_inputs_follow_resize` (wiring).
- Paused menu, console, loading screen, fast travel: DLSS-G suspended (eOff, memory kept), `reset` on resume, no generated frame
  mixing HUD / menu with the world. Test: Task 2 `test_fg_state`, Task 7 in-game step.
- Other Present hooks (Steam overlay `gameoverlayrenderer64`, NVIDIA capture `nvspcap64`, SSE Display Tweaks on the same IAT
  entry): presentation keeps working; the IAT hook logs which module the previous `D3D11CreateDeviceAndSwapChain` pointer
  belonged to; every refused proxy `QueryInterface` is logged once per IID. Test: Task 4 wiring test + Task 9 log check.
- Frame generation on but neither DLSS nor ER Temporal AA (or plumbing unavailable): frame generation suspended with the
  reason, presentation still through the proxy. Test: Task 2 `test_fg_state` (`needs-taa`), Task 5 wiring.

---

### Task 1: Ship the Streamline runtime (pins + packaging)

**Files:**
- Modify: `tools/nvidia_pins.json`, `tools/fetch_nvidia.py`, `tools/test_fetch_nvidia.py`, `xmake.lua`,
  `tools/package_release.py`, `tools/snapshot_release.py`, `tools/test_release_layout.py`

**Interfaces:**
- Produces: pin entry key `"files_in_extract": [{"path": "bin/x64/sl.interposer.dll", "sha256": ...}, ...]` on the Streamline
  zip pin, verified by `check()`; re-extraction when the `.extracted` marker's hash differs from the zip pin. Shipped set in
  `Shaders/LiteShaders/NVIDIA/`: `sl.interposer.dll`, `sl.common.dll`, `sl.dlss_g.dll`, `sl.reflex.dll`, `sl.pcl.dll`,
  `nvngx_dlssg.dll`, `STREAMLINE-LICENSE.txt` (zip `license.txt`), `REFLEX-LICENSE.txt` (`bin/x64/reflex.license.txt`).
  Streamline's own `nvngx_dlss.dll` is **not** shipped (the DLSS SDK copy stays the one NGX loads).

- [ ] **Step 1: Tests** - `test_fetch_nvidia.py`: `test_extracted_file_hash_mismatch_fails` (a pinned file inside the extract
  dir altered -> `check()` reports it), `test_marker_hash_mismatch_reextracts`. `test_release_layout.py`:
  `test_streamline_runtime_required` (tree without `sl.interposer.dll` -> `layout_problems` names it).
- [ ] **Step 2: Run** both test files - Expected: the 3 new tests FAIL.
- [ ] **Step 3: Implement** pins (`--pin` fills `files_in_extract` hashes from the extracted tree), `check()` per-file
  verify, marker-hash re-extract; `xmake.lua` after_build copies the 8 files; `REQUIRED` += `sl.interposer.dll`,
  `nvngx_dlssg.dll`; `snapshot_release.NVIDIA` += the 8 files; add `"d3d12"` to the plugin's `add_syslinks`.
- [ ] **Step 4: Run** `python -I tools/fetch_nvidia.py --check`, both test files, `xmake -y` - Expected: all pass, build ok,
  `dist/LiteShaders/Shaders/LiteShaders/NVIDIA/` holds the 8 new files (hashes = pins).
- [ ] **Step 5: Commit** `build: pin + ship the Streamline runtime for frame generation`.

### Task 2: Frame generation math reference

**Files:**
- Create: `tools/test_framegen_math.py`

**Interfaces:**
- Produces (mirrored in C++ by Tasks 5-7 with `// tools/test_framegen_math.py <name>` comments):
  `offered_modes(max_gen: int, dynamic_ok: bool) -> list[str]` (subset of `["off","2x","3x","4x","dynamic"]`);
  `dlssg_options(mode, max_gen, dynamic_ok) -> (sl_mode: "eOff"|"eOn"|"eDynamic", num_frames: int)` (unavailable mode -> eOff, 0);
  `frame_limit_us(refresh_hz: float, mode) -> int`; `sync_interval(fg_running, game_interval, vsync_ok) -> int`;
  `fg_state(mode, proxy_active, plumbing_ran, paused, loading, failed) -> "off"|"failed"|"needs-taa"|"suspended"|"running"`;
  `free_on_transition(prev_mode, new_mode) -> bool` (True only when the user picks off from a non-off mode);
  `vram_warning(warned, usage, budget, margin=0.05) -> (warned, log_now)` (warn when usage > budget; clear below
  budget * (1 - margin); log only on the rising edge); `reflex_mode(dlss_reflex: int, fg_running: bool) -> int`
  (max of DLSS's setting and 1 while frame generation runs); `proxy_bytes(w, h) -> int` (shared backbuffer + 3 real
  buffers + hudless at 4 B, depth R32F 4 B, motion vectors RG16F 4 B = 7 * 4 * w * h; 103,219,200 at 2560x1440).

- [ ] **Step 1: Write the tests** with stubs raising NotImplementedError: `test_offered_modes` (max 5 + dynamic -> all five;
  max 1 + no dynamic -> off, 2x), `test_dlssg_options` (2x -> eOn 1, 4x -> eOn 3, dynamic -> eDynamic 0, 4x with max 1 ->
  eOff 0), `test_frame_limit_us` (144: 2x 13889, 3x 20833, 4x 27778, dynamic 0, off 0), `test_sync_interval` (running +
  supported -> 1 for game 0 and 1; not running -> game value; unsupported -> game value), `test_fg_state` (each branch,
  `needs-taa` when not plumbing_ran, `suspended` when paused or loading), `test_free_on_transition`, `test_vram_warning`
  (rising edge logs once, stays warned at 99% of budget, clears at 94%), `test_reflex_mode`, `test_proxy_bytes`.
- [ ] **Step 2: Run** `python -I tools/test_framegen_math.py` - Expected: 9 FAIL.
- [ ] **Step 3: Implement.** **Step 4: Run** -> 9 passed.
- [ ] **Step 5: Commit** `test: frame generation math reference`.

### Task 3: Streamline loader + D3D12 proxy swap chain (game-independent) + harness

**Files:**
- Create: `src/FrameGen/Streamline.h/.cpp`, `src/FrameGen/Proxy.h/.cpp`, `tools/fgharness/main.cpp`, `tools/fgharness/README.md`
- Modify: `xmake.lua` (target `fgharness`: `set_default(false)`, `set_runtimes("MD")`, files `tools/fgharness/main.cpp` +
  `src/FrameGen/*.cpp`, includes Streamline `include/`, syslinks d3d11 d3d12 dxgi dxguid user32 wintrust crypt32; after_build
  copies the 8 shipped NVIDIA files + `nvngx_dlss.dll` next to the exe)

**Interfaces:**
- Produces `namespace FrameGen::SL`: `using LogFn = void (*)(int level, const char* text);`
  `bool Load(const std::wstring& a_dir, LogFn)` (signature check, LoadLibraryW, `slInit` with eD3D12,
  features DLSS_G + Reflex + PCL, flags eDisableCLStateTracking | eUseFrameBasedResourceTagging | eUseDXGIFactoryProxy,
  pathsToPlugins = a_dir, project GUID from DLSS.cpp, engine eCustom); `bool Loaded()`; `const std::string& Error()`;
  function pointers resolved with `GetProcAddress` from `sl.interposer.dll` exactly as `tools/nvspike/main.cpp:50-75`
  (slSetD3DDevice, slGetNewFrameToken, slSetConstants, slSetTagForFrame, slGetFeatureFunction, slFreeResources,
  slIsFeatureSupported) and feature functions slDLSSGSetOptions / slDLSSGGetState / slReflexSetOptions / slReflexSleep /
  slPCLSetMarker via `slGetFeatureFunction`; `HRESULT CreateFactory(REFIID, void**)` and `HRESULT CreateD3D12Device(IUnknown*
  adapter, REFIID, void**)` = the interposer's `CreateDXGIFactory2` / `D3D12CreateDevice` exports.
- Produces `namespace FrameGen::Proxy`: `using PresentHook = void (*)(ID3D12GraphicsCommandList* a_list, UINT& a_syncInterval);`
  `struct Desc { IDXGIAdapter* adapter; D3D_DRIVER_TYPE driverType; UINT flags; UINT sdkVersion; DXGI_SWAP_CHAIN_DESC swapChain; };`
  `HRESULT Create(const Desc&, IDXGISwapChain** out, ID3D11Device** dev, D3D_FEATURE_LEVEL* fl, ID3D11DeviceContext** ctx)`
  (D3D11 device via system `D3D11CreateDevice` feature level 11_1 on `adapter`; D3D12 device via `SL::CreateD3D12Device` on the
  same adapter matched by LUID through `SL::CreateFactory`; `slSetD3DDevice`; real swap chain via the interposer factory's
  `CreateSwapChainForHwnd`, FLIP_DISCARD, 3 buffers, game size + format with `_SRGB` stripped, `ALLOW_TEARING` when the
  factory reports it; shared fence D3D12->D3D11 like Bottled `DX12SwapChain::CreateInterop`; shared backbuffer = D3D11
  texture with `MISC_SHARED | MISC_SHARED_NTHANDLE` opened on D3D12 like Bottled `WrappedResource`; returns E_FAIL and frees
  everything on any failure, with `LastError()` naming the stage); `bool Active()`; `const std::string& LastError()`;
  `void SetPresentHook(PresentHook)`; `ID3D11Texture2D* SharedTexture(DXGI_FORMAT, UINT w, UINT h, const char* name,
  ID3D12Resource** out12)` (creates + logs bytes; used by Task 5 for inputs); `ID3D12Device* Device12()`;
  `UINT64 BytesCreated()`; `void ForceFailAt(const char* stage)` (harness only).
- Proxy object: `IDXGISwapChain` only (QueryInterface for other IIDs -> E_NOINTERFACE, logged once per IID); `GetBuffer(0)`
  AddRefs the shared texture; `GetDevice` returns the D3D11 device for ID3D11Device..5 IIDs; `ResizeBuffers` (count 0 = keep)
  releases references, resizes the real chain (keeps 3), recreates the shared backbuffer on size / format change;
  `Present(sync, flags)` = Bottled `DX12SwapChain::Present` order (D3D11 Signal -> queue Wait -> per-buffer allocator
  reset -> copy shared -> real with explicit barriers -> PresentHook(list, sync) -> Close / Execute -> real Present (with
  `DXGI_PRESENT_ALLOW_TEARING` only when sync 0 and tearing supported) -> queue Signal -> D3D11 Wait); `GetDesc` returns the
  game's desc with current width / height / format; `SetFullscreenState`, `GetFullscreenState`, `GetContainingOutput`,
  `GetFrameStatistics`, `GetLastPresentCount`, `ResizeTarget`, private data, `GetParent` forward to the real chain.

- [ ] **Step 1: Write the harness first** (`tools/fgharness/main.cpp`): window 1280x720; `SL::Load(exe dir)`; `Proxy::Create`;
  300 frames: D3D11 clears the buffer from `GetBuffer(0)` to a frame-varying colour and calls `Present(1, 0)`; then
  `ResizeBuffers(0, 1600, 900, ...)` and 100 more frames; checks `QueryInterface(IDXGISwapChain1)` == E_NOINTERFACE,
  `GetBuffer` refcount returns to its prior value after Release, desc size after resize; `--fail-at <stage>` for each stage
  name (`sl-load`, `d3d11`, `d3d12`, `swapchain`, `interop`) must return E_FAIL with that stage in `LastError()` and leave
  no window state; prints `PASS` / `FAIL <reason>` lines and exits non-zero on any FAIL.
- [ ] **Step 2: Build** `xmake build -y fgharness` - Expected: link FAIL (FrameGen symbols missing).
- [ ] **Step 3: Implement** `Streamline.cpp` + `Proxy.cpp`.
- [ ] **Step 4: Run** `build/windows/x64/releasedbg/fgharness.exe` and each `--fail-at` - Expected: all PASS; record output
  in `tools/fgharness/README.md`. `xmake -y` (plugin) builds with 0 warnings.
- [ ] **Step 5: Commit** `feat(framegen): Streamline loader + D3D12 proxy swap chain + harness`.

### Task 4: Proxy in the game (startup hook, feature shell, menu)

**Files:**
- Create: `src/Features/FrameGeneration.h/.cpp`, `tools/test_framegen_wiring.py`
- Modify: `src/main.cpp`, `src/Menu.cpp` (`{ "FrameGeneration", 5 }` after DLSS), `src/DebugQuery.cpp` (`fg` command)

**Interfaces:**
- Consumes: `FrameGen::SL`, `FrameGen::Proxy` (Task 3); `Feature` base.
- Produces: `namespace NvFrameGen { void InstallStartupHook(); std::vector<std::string> DebugLines(); }`; feature Id
  `FrameGeneration`, display "NVIDIA Frame Generation", `enabled` default false; settings `mode` (0 off, 1 2x, 2 3x, 3 4x,
  4 dynamic; default 1). `InstallStartupHook()` runs in `SKSEPluginLoad` right after `Feature::LoadAll()` only when the
  feature is enabled and the GPU check passes later: it calls `SL::Load(<exe dir>\Data\Shaders\LiteShaders\NVIDIA)` and,
  on success, `SKSE::PatchIAT(hook, "d3d11.dll", "D3D11CreateDeviceAndSwapChain")`, logging the previous pointer's module
  (`GetModuleHandleExW(FROM_ADDRESS)`). The hook: proxy only when `pSwapChainDesc->Windowed`, the adapter vendor is 0x10DE
  and `slIsFeatureSupported(kFeatureDLSS_G, adapter LUID)` is eOk, else (or on `Proxy::Create` failure) the original
  function with the original arguments; reason kept for the menu. After renderer init the existing `Hooks.cpp` vtable
  detours attach to the proxy (`D3D::swapChain` is the proxy); their "swap chain hooks: Present ok" log line is a Task 9 check.
- Menu: startup state ("proxy active" / "not active: <reason>" / "restart to apply"), mode combo built from
  `offered_modes` once DLSS-G state is known, `numFramesActuallyPresented`, VSync line, Display Tweaks note when
  `GetModuleHandleW(L"SSEDisplayTweaks.dll")` (set its VSync and FramerateLimit off while frame generation runs).

- [ ] **Step 1: Tests** `tools/test_framegen_wiring.py` (same `body()` helper as `test_dlss_wiring.py`):
  `test_iat_hook_only_when_enabled` (InstallStartupHook returns before PatchIAT when `!enabled`),
  `test_hook_falls_back_to_original` (the hook body calls the saved original on the non-proxy and failure paths),
  `test_startup_hook_after_loadall` (`main.cpp`: `NvFrameGen::InstallStartupHook()` after `Feature::LoadAll()`).
- [ ] **Step 2: Run** - Expected: 3 FAIL. **Step 3: Implement.** **Step 4: Run** -> 3 passed; `xmake -y` 0 warnings.
- [ ] **Step 5: Commit** `feat(framegen): startup proxy hook + feature shell`.

### Task 5: DLSS-G per frame (inputs, constants, tags, modes, VSync)

**Files:**
- Create: `src/FrameGen/DLSSG.h/.cpp` (game-independent), `package/Shaders/LiteShaders/FrameGen/FGDepthCS.hlsl`
- Modify: `src/Features/FrameGeneration.cpp`, `src/TemporalHost.h`, `src/Features/ERTemporalAA.cpp`, `tools/compile_test.py`
  (CS case `FGDepthCS`), `tools/test_framegen_wiring.py`, `tools/fgharness/main.cpp`

**Interfaces:**
- Produces `namespace FrameGen::DLSSG`: `struct Camera { float viewToClip[16], clipToPrevClip[16], prevClipToClip[16];
  float pos[3], up[3], right[3], fwd[3]; float nearZ, farZ, fovY, aspect, jitterX, jitterY; bool depthInverted, reset; };`
  `bool SetOptions(int a_mode, float a_targetFps)` (`dlssg_options`, `eRetainResourcesWhenOff`, numBackBuffers 3, color /
  mvec sizes); `const sl::FrameToken* NewFrame()` (`slGetNewFrameToken`; called once per frame at frame start by the
  Reflex SL backend, Task 6, or by the feature's FrameBoundary when Reflex is not on the SL backend yet);
  `bool FrameConstants(const Camera&)` (uses the current token; `recalculateCameraMatrices` from `sl_matrix_helpers.h`
  fills the rest); `bool Tag(ID3D12GraphicsCommandList*, ID3D12Resource* depth, ID3D12Resource* mv,
  ID3D12Resource* hudless)` (`kBufferTypeDepth` / `MotionVectors` / `HUDLessColor`, `eValidUntilPresent`, state COMMON);
  `struct State { int status; int maxGen; bool dynamicOk, vsyncOk; int presented; std::uint64_t vramBytes; };`
  `State Query(bool a_vramEstimate)`; `void Free()`; `const sl::FrameToken* Token()` (current frame's token).
- Produces `TemporalHost`: `using InterfaceFn = void (*)(); void SetInterfaceStart(InterfaceFn);` (called at the top of ER
  TAA's `MenuManagerDrawInterfaceStart::thunk` when the plumbing ran this frame); `bool PlumbingRan();`
  `struct Frame { float jitterX, jitterY; bool reset; }; Frame LastFrame();`.
- Game glue (FrameGeneration.cpp): at interface start (before the HUD): `CopyResource` kFRAMEBUFFER -> shared hudless,
  kMOTION_VECTOR -> shared MV (same format), `FGDepthCS` raw kMAIN depth SRV -> shared R32F (depthInverted =
  `ReverseZ::Active()`), all inside `D3D::StateBackup`, PerfOverlay scope "FG inputs"; camera from
  `SharedData::PerFrameSnapshot` (offsets from `package/Shaders/Common/FrameBuffer.hlsli`, unjittered projection), jitter
  = -LastFrame jitter (Bottled Streamline.cpp:359), reset = LastFrame reset. Present hook: state from `fg_state`;
  `running` -> `Tag(list, ...)` + sync 1 when `vsyncOk`; `suspended` -> `SetOptions(off)` keep memory; user Off ->
  `Free()`; DLSS-G status != 0 three frames in a row -> `Fail` with the status text. Inputs recreated on `OnResize`.
  DebugQuery `fg` prints `DebugLines()`; `fg dump` writes the shared hudless, depth and motion-vector textures through
  DebugQuery's existing `DumpTexture` (LiteShaders_dumps/*.dds) so Task 9 can confirm the hudless frame already has
  tonemap / ER AA / sharpen and no HUD (design: "the plan verifies that order").

- [ ] **Step 1: Tests** - wiring: `test_inputs_captured_before_hud` (interface-start callback copies before calling the
  original), `test_inputs_follow_resize` (OnResize drops the three shared inputs), `test_vsync_rule_applied` (present hook
  writes `a_syncInterval = 1` only under `running && vsyncOk`), `test_free_only_on_user_off`; harness: `--dlssg` run tags
  dummy shared inputs and reports `presented` 2 / 3 / 4 at 2x / 3x / 4x and the Dynamic mode result when supported;
  `compile_test.py --only FrameGen` lists FGDepthCS before the file exists (RED via `check_cs_paths`).
- [ ] **Step 2: Run** wiring + `compile_test.py --only FrameGen` - Expected: FAIL. **Step 3: Implement.**
- [ ] **Step 4: Run** wiring, `test_framegen_math.py`, `compile_test.py --only FrameGen`, `xmake -y`, `xmake build -y
  fgharness` + `fgharness.exe --dlssg` - Expected: all pass, harness presented 2 / 3 / 4.
- [ ] **Step 5: Commit** `feat(framegen): DLSS-G inputs, constants, tags, modes, VSync`.

### Task 6: Reflex through Streamline while the proxy runs

**Files:**
- Modify: `src/Reflex.h/.cpp`, `src/Features/DLSS.cpp`, `src/Features/FrameGeneration.cpp`, `tools/test_framegen_wiring.py`

**Interfaces:**
- Produces `Reflex`: `enum Source { kDLSS, kFrameGen }; void Request(Source, int a_mode);` (replaces `SetMode`; effective
  mode = `reflex_mode`); `void SetFrameLimitUs(std::uint32_t)`; backend chosen once at `Init`: Streamline when
  `FrameGen::Proxy::Active()` (`slReflexSetOptions`, `slReflexSleep(*DLSSG::NewFrame())` in `Sleep`, markers on `*DLSSG::Token()`, `slPCLSetMarker` with the same
  Mark mapping), NVAPI otherwise (Phase 1 path unchanged). Marker call sites stay where DECISIONS 80 put them. `Init` is called by
  whichever feature requests a mode first (DLSS or FrameGeneration), so ER TAA + frame generation without DLSS gets Reflex.
  With the proxy, G-SYNC shows "unknown (proxy)".

- [ ] **Step 1: Tests** - wiring: `test_sl_backend_when_proxy` (Init picks SL when `Proxy::Active()`),
  `test_request_max` (DLSS.cpp and FrameGeneration.cpp call `Reflex::Request`, no `SetMode` left),
  `test_frame_limit_from_rule` (FrameGeneration passes `frame_limit_us` result to `SetFrameLimitUs`).
- [ ] **Step 2: Run** - FAIL. **Step 3: Implement.** **Step 4: Run** wiring + math + `test_dlss_wiring.py` + `xmake -y`.
- [ ] **Step 5: Commit** `feat(framegen): Reflex via Streamline under the proxy, frame cap`.

### Task 7: VRAM measurement + over-budget warning

**Files:**
- Modify: `src/Features/FrameGeneration.cpp`, `src/PerfOverlay.h/.cpp`, `tools/test_framegen_wiring.py`

**Interfaces:**
- Produces `PerfOverlay`: `struct VramSample { double local, budget; bool valid; }; VramSample LastVram();` (polled every 60
  frames even with the overlay hidden). FrameGeneration: `DrawOverlayStats` line "FG VRAM ~X MB (estimate), proxy Y MB";
  estimate queried with `eRequestVRAMEstimate` on enable, mode change and resize only; warning via `vram_warning`: menu
  line + one log line per episode "VRAM over budget: stutter likely (usage X / budget Y MB, frame generation ~Z MB)".

- [ ] **Step 1: Tests** - wiring: `test_vram_estimate_not_per_frame` (the `Query(true)` call sits only in the enable /
  mode-change / resize paths), `test_warning_never_changes_settings` (warning branch writes no `settings.` / `enabled`).
- [ ] **Step 2: Run** - FAIL. **Step 3: Implement.** **Step 4: Run** all FrameGen tests + `xmake -y`.
- [ ] **Step 5: Commit** `feat(framegen): VRAM estimate line + over-budget warning`.

### Task 8: Docs + release 0.30.0

**Files:** `CURRENT.txt`, `xmake.lua` (`set_version("0.30.0")`), `README.md` (version line + frame generation bullet),
`CHANGELOG.txt`, `DECISIONS.md` (82: proxy architecture + Streamline flags + 3 real buffers; 83: frame cap / VSync / Dynamic
rules; 84: VRAM measure-and-warn), `STATE.md` (next step = Task 9 checks), `VALIDATION.md`, `PLAN.md` (roadmap 7: Phase 3 done
untested).

- [ ] **Step 1:** write the docs. **Step 2:** `xmake -y`; every test file (`test_framegen_math`, `test_framegen_wiring`,
  `test_dlss_math`, `test_dlss_wiring`, `test_fetch_nvidia`, `test_release_layout`, `test_er_gi_rooms`, `test_er_gi_math`);
  `compile_test.py --only FrameGen` + `--only DLSS`; `fgharness.exe` + `--dlssg`.
- [ ] **Step 3:** `snapshot_release.py`, `package_release.py`, `validate_release_tree.py releases/0.30.0/LiteShaders`; DLL
  version resource 0.30.0.0; every shipped NVIDIA file hash = pin.
- [ ] **Step 4: Commit** `0.30.0: NVIDIA Frame Generation (off by default, untested in game)`.

### Task 9: In-game checks (user)

1. Enable "NVIDIA Frame Generation", restart. Log: `[FrameGen] Streamline loaded`, `previous D3D11CreateDeviceAndSwapChain
   from <module>`, `proxy active`, byte sizes, no refused-IID spam; menu shows offered modes and Dynamic availability.
2. Grass check (design): debug view "Motion vectors" (DLSS menu) while wind moves grass; colour on blades = ok.
2b. Debug query `fg dump` in a lit exterior with the HUD visible: `fg_hudless.dds` looks tonemapped and sharpened like
   the screen, with no HUD / compass / crosshair.
3. 2x / 3x / 4x / Dynamic: menu "presented" = 2 / 3 / 4 / varies; no tearing (VSync line says on); HUD clean.
4. Inventory, map, console, loading screen, fast travel: no warped frames on enter / exit, no hitch on closing the inventory.
5. Fast camera turns, FG off vs 2x: VRAM line, over-budget warning, stutter felt; turn FG Off: "FG VRAM" line drops.
6. Steam overlay (Shift+Tab) and ShadowPlay still work, or note which does not (R5).
7. Results decide fixes and the Phase 2 (upscaling) plan.
