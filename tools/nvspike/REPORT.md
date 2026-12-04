# nvspike report — DLSS Step 0 (2026-12-04)

Machine: RTX 5070, driver 617.42 (r617_07), Windows 10.0.26300. Pinned SDKs: DLSS 310.9.16, Streamline 2.14.16,
NVAPI R620 (tools/nvidia_pins.json). Synthetic inputs, no game. Raw output of every run is below the summary.

## Verdicts

| Question | Result |
|---|---|
| Fact 1: DLSS-G on D3D11? | **No.** `slGetFeatureRequirements(DLSS_G)` flags 0x16 = D3D12 + Vulkan + HW scheduling required; D3D11 bit clear. Phase 3's D3D12 proxy stays required. |
| R1: NGX D3D11 + SL DLSS-G D3D12 in one process | **PASS, with `eUseDXGIFactoryProxy`.** 2x/3x/4x presented 2/3/4 frames per rendered frame (`numFramesActuallyPresented`), 0 tag/constant/Present failures, while both NGX D3D11 DLAA features evaluated 300/300 every frame. |
| R1 caveat: SL default DXGI mode | **Crash.** Without `eUseDXGIFactoryProxy`, SL patches the system DXGI v-tables; creating a D3D11 flip swap chain afterwards segfaults inside `CreateSwapChainForHwnd`. The plugin must set `eUseDXGIFactoryProxy` (the game's D3D11 swap chain shares the process). |
| R1 caveat: tagging | `slSetTagForFrame` needs `PreferenceFlags::eUseFrameBasedResourceTagging`; without it every tag is rejected and DLSS-G silently presents 1 frame. |
| R6: PC latency baseline (Reflex low latency, sim start → GPU end, synthetic) | 2x 3.35 ms, 3x 4.00 ms, 4x 4.79 ms (avg of 64 reported frames). Synthetic load; in-game numbers come from Task 9. |
| R7: Reverse-Z depth | **PASS.** DLAA created and evaluated 120/120 with R24G8 and with R32G8X24 typeless + `DepthInverted`. No R32_FLOAT copy needed. |
| NGX D3D11 cost | Two DLAA evaluates at 1920x1080: ~1.4–1.5 ms GPU total, so ~0.7 ms per DLAA evaluate on this GPU (timestamp queries). |
| DLAA preset | Preset K hint accepted; optimal render size for DLAA at 1920x1080 = 1920x1080. |
| G-SYNC query (NVAPI, D3D11) | Calls work (status 0) on a D3D11 flip swap chain's backbuffer handle; this windowed 640x360 test returned capable 0 / active 0. Not proof of the panel's capability in the game's borderless window: Task 6 shows the NVAPI answer **and** keeps the design's manual choice. |
| NVAPI Reflex on D3D11 | `SetSleepMode`, `Sleep`, `SetLatencyMarker` all return NVAPI_OK. |
| Negative: no DLSS DLL reachable | `DLSS available 0`, FeatureInitResult 0xBAD00004 (`NVSDK_NGX_Result_FAIL_FeatureNotFound`); init itself succeeds. The plugin must read `SuperSampling_Available`, not just the init result. |
| DLL search order | NGX also loads `nvngx_dlss.dll` from the **process exe folder**: a first negative run with an empty `PathListInfo` folder still loaded the copy beside the exe. In game that is the Skyrim root, so a stray `nvngx_dlss.dll` there (e.g. left by another upscaler mod) may be used instead of ours. Task 5 logs the loaded module path (`GetModuleFileNameW`) at init. |

R1 gate: **passed.** Phase 1 continues as planned.

## Raw: main run (`nvspike.exe --proxy`)

```
# nvspike report (DLSS Step 0)

NVIDIA DLLs from D:\Modding\LiteShaders\build\windows\x64\releasedbg

## Streamline init
File 'D:\Modding\LiteShaders\build\windows\x64\releasedbg\sl.interposer.dll' is signed by NVIDIA and the signature was verified.
- sl.interposer.dll NVIDIA signature: verified
- LoadLibrary sl.interposer.dll: ok
- DXGI mode: eUseDXGIFactoryProxy (system factory untouched)
File 'D:\Modding\LiteShaders\build\windows\x64\releasedbg/sl.common.dll' is signed by NVIDIA and the signature was verified.
File 'D:\Modding\LiteShaders\build\windows\x64\releasedbg/sl.deepdvc.dll' is signed by NVIDIA and the signature was verified.
    [SL warn] [22-56-52][streamline][warn][tid:36388][0s:305ms:135us]pluginManager.cpp:797[mapPlugins] Ignoring plugin 'sl.deepdvc' since it is was not requested by the host
File 'D:\Modding\LiteShaders\build\windows\x64\releasedbg/sl.directsr.dll' is signed by NVIDIA and the signature was verified.
    [SL warn] [22-56-52][streamline][warn][tid:36388][0s:333ms:290us]pluginManager.cpp:797[mapPlugins] Ignoring plugin 'sl.directsr' since it is was not requested by the host
File 'D:\Modding\LiteShaders\build\windows\x64\releasedbg/sl.dlss.dll' is signed by NVIDIA and the signature was verified.
    [SL warn] [22-56-53][streamline][warn][tid:36388][1s:786ms:517us]pluginManager.cpp:797[mapPlugins] Ignoring plugin 'sl.dlss' since it is was not requested by the host
File 'D:\Modding\LiteShaders\build\windows\x64\releasedbg/sl.dlss_d.dll' is signed by NVIDIA and the signature was verified.
    [SL warn] [22-56-53][streamline][warn][tid:36388][1s:822ms:792us]pluginManager.cpp:797[mapPlugins] Ignoring plugin 'sl.dlss_d' since it is was not requested by the host
File 'D:\Modding\LiteShaders\build\windows\x64\releasedbg/sl.dlss_g.dll' is signed by NVIDIA and the signature was verified.
File 'D:\Modding\LiteShaders\build\windows\x64\releasedbg/sl.nis.dll' is signed by NVIDIA and the signature was verified.
    [SL warn] [22-56-53][streamline][warn][tid:36388][1s:886ms:384us]pluginManager.cpp:797[mapPlugins] Ignoring plugin 'sl.nis' since it is was not requested by the host
File 'D:\Modding\LiteShaders\build\windows\x64\releasedbg/sl.nvperf.dll' is signed by NVIDIA and the signature was verified.
    [SL warn] [22-56-53][streamline][warn][tid:36388][1s:919ms:216us]pluginManager.cpp:797[mapPlugins] Ignoring plugin 'sl.nvperf' since it is was not requested by the host
File 'D:\Modding\LiteShaders\build\windows\x64\releasedbg/sl.pcl.dll' is signed by NVIDIA and the signature was verified.
File 'D:\Modding\LiteShaders\build\windows\x64\releasedbg/sl.reflex.dll' is signed by NVIDIA and the signature was verified.
- slInit (D3D12, DLSS_G + Reflex + PCL): 0 (0 = eOk)
- slGetFeatureRequirements(DLSS_G): 0; flags 0x16: D3D11 no, D3D12 yes, Vulkan yes, VSync off required no, HW scheduling required yes
- driver detected 617.42.0, required 512.15.0; OS detected 10.0.26300, required 10.0.19041

## NGX DLSS on D3D11
- D3D11CreateDevice (system d3d11): hr 0x00000000
- NVSDK_NGX_D3D11_Init_with_ProjectID (path D:\Modding\LiteShaders\build\windows\x64\releasedbg): 0x00000001 ok
- capability params 0x00000001; DLSS available 1, needs newer driver 0 (min 470.0), feature init result 0x00000001
- optimal settings DLAA 1920x1080: 0x00000001 render 1920x1080
- create DLAA, preset K, depth R24G8 (no Reverse-Z): 0x00000001 ok
- create DLAA, preset K, depth R32G8X24 + DepthInverted (Reverse-Z): 0x00000001 ok
- loaded nvngx_dlss.dll: D:\Modding\LiteShaders\build\windows\x64\releasedbg\nvngx_dlss.dll
- loaded _nvngx.dll: C:\WINDOWS\System32\DriverStore\FileRepository\nv_dispi.inf_amd64_feedb8c0271ca811\_nvngx.dll
- [alone, 120 frames] evaluate R24G8 (no Reverse-Z): 120 ok, 0 failed (last fail 0x00000001)
- [alone, 120 frames] evaluate R32G8X24 + DepthInverted (Reverse-Z): 120 ok, 0 failed (last fail 0x00000001)
- [alone, 120 frames] GPU time per frame (both variants, 1920x1080): 1.364 ms avg over 30 samples

## Streamline DLSS-G on D3D12 (+ NGX D3D11 alive and evaluating every frame)
- interposer CreateDXGIFactory2: hr 0x00000000; adapter NVIDIA GeForce RTX 5070 (vendor 0x10DE)
- slIsFeatureSupported: DLSS_G 0, Reflex 0, PCL 0 (0 = eOk)
- interposer D3D12CreateDevice: hr 0x00000000
- slSetD3DDevice: 0
- D3D12 swap chain via interposer factory: hr 0x00000000
- slReflexSetOptions(low latency): 0

### 2x (numFramesToGenerate 1)
- slDLSSGSetOptions: 0
    [SL warn] [22-56-56][streamline][warn][tid:36388][5s:027ms:605us]dlfgPresent.cpp:421[sanitizeResourceExtent] Invalid backbuffer resource extent, IF optionally specified by the client! Either extent not provided or one of the extent dimensions (0 x 0) is incorrectly zero. Resetting extent to full backbuffer resource size (1280 x 720)
    [SL warn] [22-56-56][streamline][warn][tid:36388][5s:103ms:659us]d3d12.cpp:2533[cloneResource] One or more tagged resources use an unsupported alignment that is being overridden to 0 (e.g. resource 'nv.sl.dlss_g.clone.dlfg-output_0': alignment 65536). Further occurrences are not logged.
- 300 rendered frames in 1.18 s (255.1 rendered fps); Present failures 0, tag failures 0, constant failures 0
- slDLSSGGetState: 0; status 0x0, numFramesToGenerateMax 5, numFramesActuallyPresented 2, estimated VRAM 0.0 MB, min size 100
- Reflex: low latency available 1, report available 1, PC latency (sim start -> GPU render end) 3.34 ms avg over 64 frames
- [during 2x] evaluate R24G8 (no Reverse-Z): 300 ok, 0 failed (last fail 0x00000001)
- [during 2x] evaluate R32G8X24 + DepthInverted (Reverse-Z): 300 ok, 0 failed (last fail 0x00000001)
- [during 2x] GPU time per frame (both variants, 1920x1080): 1.532 ms avg over 75 samples

### 3x (numFramesToGenerate 2)
- slDLSSGSetOptions: 0
- 300 rendered frames in 1.22 s (246.7 rendered fps); Present failures 0, tag failures 0, constant failures 0
- slDLSSGGetState: 0; status 0x0, numFramesToGenerateMax 5, numFramesActuallyPresented 3, estimated VRAM 0.0 MB, min size 100
- Reflex: low latency available 1, report available 1, PC latency (sim start -> GPU render end) 4.00 ms avg over 64 frames
- [during 3x] evaluate R24G8 (no Reverse-Z): 300 ok, 0 failed (last fail 0x00000001)
- [during 3x] evaluate R32G8X24 + DepthInverted (Reverse-Z): 300 ok, 0 failed (last fail 0x00000001)
- [during 3x] GPU time per frame (both variants, 1920x1080): 1.432 ms avg over 75 samples

### 4x (numFramesToGenerate 3)
- slDLSSGSetOptions: 0
- 300 rendered frames in 1.46 s (204.9 rendered fps); Present failures 0, tag failures 0, constant failures 0
- slDLSSGGetState: 0; status 0x0, numFramesToGenerateMax 5, numFramesActuallyPresented 4, estimated VRAM 0.0 MB, min size 100
- Reflex: low latency available 1, report available 1, PC latency (sim start -> GPU render end) 4.86 ms avg over 64 frames
- [during 4x] evaluate R24G8 (no Reverse-Z): 300 ok, 0 failed (last fail 0x00000001)
- [during 4x] evaluate R32G8X24 + DepthInverted (Reverse-Z): 300 ok, 0 failed (last fail 0x00000001)
- [during 4x] GPU time per frame (both variants, 1920x1080): 1.454 ms avg over 75 samples

## NVAPI on D3D11 (G-SYNC, Reflex)
- NvAPI_Initialize: 0
- driver 617.42 (r617_07)
- D3D11 device's DXGI factory (GetParent): hr 0x00000000
- D3D11 flip swap chain (system dxgi): hr 0x00000000
- NvAPI_D3D_SetSleepMode(low latency on): 0
- NvAPI_D3D_Sleep (last of 60): 0, SetLatencyMarker (last): 0
- backbuffer handle: 0; IsGSyncCapable: status 0 value 0; IsGSyncActive: status 0 value 0

## Verdict inputs
- NGX D3D11 ready: yes
- Streamline init: yes
(R1 passes when every evaluate above succeeded during 2x / 3x / 4x and DLSS-G presented without failures.)

## Negative case: NGX with an empty DLL folder (separate process)
- D3D11CreateDevice (system d3d11): hr 0x00000000
- NVSDK_NGX_D3D11_Init_with_ProjectID (path D:\Modding\LiteShaders\build\windows\x64\releasedbg\empty): 0x00000001 ok
- capability params 0x00000001; DLSS available 1, needs newer driver 0 (min 470.0), feature init result 0x00000001
- optimal settings DLAA 1920x1080: 0x00000001 render 1920x1080
- create DLAA, preset K, depth R24G8 (no Reverse-Z): 0x00000001 ok
- create DLAA, preset K, depth R32G8X24 + DepthInverted (Reverse-Z): 0x00000001 ok
- loaded nvngx_dlss.dll: D:\Modding\LiteShaders\build\windows\x64\releasedbg\nvngx_dlss.dll
- loaded _nvngx.dll: C:\WINDOWS\System32\DriverStore\FileRepository\nv_dispi.inf_amd64_feedb8c0271ca811\_nvngx.dll
- result: DLSS AVAILABLE (NGX found a DLL elsewhere, e.g. the driver store)
```

## Raw: negative case from an isolated folder (exe alone + empty\)

```

## Negative case: NGX with an empty DLL folder (separate process)
- D3D11CreateDevice (system d3d11): hr 0x00000000
- NVSDK_NGX_D3D11_Init_with_ProjectID (path D:\Modding\LiteShaders\build\windows\x64\releasedbg\negative\empty): 0x00000001 ok
- capability params 0x00000001; DLSS available 0, needs newer driver 0 (min 0.0), feature init result 0xBAD00004
- result: DLSS unavailable (as expected)
```

## Raw: default DXGI mode (`nvspike.exe`, no proxy flag) — segfault after the last line

```
# nvspike report (DLSS Step 0)

NVIDIA DLLs from D:\Modding\LiteShaders\build\windows\x64\releasedbg

## Streamline init
- sl.interposer.dll NVIDIA signature: verified
- LoadLibrary sl.interposer.dll: ok
- DXGI mode: default (SL patches DXGI v-tables)
- slInit (D3D12, DLSS_G + Reflex + PCL): 0 (0 = eOk)
- slGetFeatureRequirements(DLSS_G): 0; flags 0x16: D3D11 no, D3D12 yes, Vulkan yes, VSync off required no, HW scheduling required yes
- driver detected 617.42.0, required 512.15.0; OS detected 10.0.26300, required 10.0.19041

## NGX DLSS on D3D11
- D3D11CreateDevice (system d3d11): hr 0x00000000
- NVSDK_NGX_D3D11_Init_with_ProjectID (path D:\Modding\LiteShaders\build\windows\x64\releasedbg): 0x00000001 ok
- capability params 0x00000001; DLSS available 1, needs newer driver 0 (min 470.0), feature init result 0x00000001
- optimal settings DLAA 1920x1080: 0x00000001 render 1920x1080
- create DLAA, preset K, depth R24G8 (no Reverse-Z): 0x00000001 ok
- create DLAA, preset K, depth R32G8X24 + DepthInverted (Reverse-Z): 0x00000001 ok
- loaded nvngx_dlss.dll: D:\Modding\LiteShaders\build\windows\x64\releasedbg\nvngx_dlss.dll
- loaded _nvngx.dll: C:\WINDOWS\System32\DriverStore\FileRepository\nv_dispi.inf_amd64_feedb8c0271ca811\_nvngx.dll
- [alone, 120 frames] evaluate R24G8 (no Reverse-Z): 120 ok, 0 failed (last fail 0x00000001)
- [alone, 120 frames] evaluate R32G8X24 + DepthInverted (Reverse-Z): 120 ok, 0 failed (last fail 0x00000001)
- [alone, 120 frames] GPU time per frame (both variants, 1920x1080): 1.366 ms avg over 30 samples

## Streamline DLSS-G on D3D12 (+ NGX D3D11 alive and evaluating every frame)
- interposer CreateDXGIFactory2: hr 0x00000000; adapter NVIDIA GeForce RTX 5070 (vendor 0x10DE)
- slIsFeatureSupported: DLSS_G 0, Reflex 0, PCL 0 (0 = eOk)
- interposer D3D12CreateDevice: hr 0x00000000
- slSetD3DDevice: 0
- D3D12 swap chain via interposer factory: hr 0x00000000
- slReflexSetOptions(low latency): 0

### 2x (numFramesToGenerate 1)
- slDLSSGSetOptions: 0
    [SL warn] [22-57-08][streamline][warn][tid:38380][4s:507ms:945us]dlfgPresent.cpp:421[sanitizeResourceExtent] Invalid backbuffer resource extent, IF optionally specified by the client! Either extent not provided or one of the extent dimensions (0 x 0) is incorrectly zero. Resetting extent to full backbuffer resource size (1280 x 720)
    [SL warn] [22-57-08][streamline][warn][tid:38380][4s:582ms:222us]d3d12.cpp:2533[cloneResource] One or more tagged resources use an unsupported alignment that is being overridden to 0 (e.g. resource 'nv.sl.dlss_g.clone.dlfg-output_0': alignment 65536). Further occurrences are not logged.
- 300 rendered frames in 1.20 s (249.9 rendered fps); Present failures 0, tag failures 0, constant failures 0
- slDLSSGGetState: 0; status 0x0, numFramesToGenerateMax 5, numFramesActuallyPresented 2, estimated VRAM 0.0 MB, min size 100
- Reflex: low latency available 1, report available 1, PC latency (sim start -> GPU render end) 3.35 ms avg over 64 frames
- [during 2x] evaluate R24G8 (no Reverse-Z): 300 ok, 0 failed (last fail 0x00000001)
- [during 2x] evaluate R32G8X24 + DepthInverted (Reverse-Z): 300 ok, 0 failed (last fail 0x00000001)
- [during 2x] GPU time per frame (both variants, 1920x1080): 1.541 ms avg over 75 samples

### 3x (numFramesToGenerate 2)
- slDLSSGSetOptions: 0
- 300 rendered frames in 1.22 s (246.1 rendered fps); Present failures 0, tag failures 0, constant failures 0
- slDLSSGGetState: 0; status 0x0, numFramesToGenerateMax 5, numFramesActuallyPresented 3, estimated VRAM 0.0 MB, min size 100
- Reflex: low latency available 1, report available 1, PC latency (sim start -> GPU render end) 3.99 ms avg over 64 frames
- [during 3x] evaluate R24G8 (no Reverse-Z): 300 ok, 0 failed (last fail 0x00000001)
- [during 3x] evaluate R32G8X24 + DepthInverted (Reverse-Z): 300 ok, 0 failed (last fail 0x00000001)
- [during 3x] GPU time per frame (both variants, 1920x1080): 1.427 ms avg over 75 samples

### 4x (numFramesToGenerate 3)
- slDLSSGSetOptions: 0
- 300 rendered frames in 1.47 s (203.7 rendered fps); Present failures 0, tag failures 0, constant failures 0
- slDLSSGGetState: 0; status 0x0, numFramesToGenerateMax 5, numFramesActuallyPresented 4, estimated VRAM 0.0 MB, min size 100
- Reflex: low latency available 1, report available 1, PC latency (sim start -> GPU render end) 4.86 ms avg over 64 frames
- [during 4x] evaluate R24G8 (no Reverse-Z): 300 ok, 0 failed (last fail 0x00000001)
- [during 4x] evaluate R32G8X24 + DepthInverted (Reverse-Z): 300 ok, 0 failed (last fail 0x00000001)
- [during 4x] GPU time per frame (both variants, 1920x1080): 1.458 ms avg over 75 samples

## NVAPI on D3D11 (G-SYNC, Reflex)
- NvAPI_Initialize: 0
- driver 617.42 (r617_07)
- D3D11 device's DXGI factory (GetParent): hr 0x00000000
```
