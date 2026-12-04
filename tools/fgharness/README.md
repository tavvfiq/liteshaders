# fgharness

Standalone test of LiteShaders' frame-generation presenter (`src/FrameGen/Streamline.cpp`, `Proxy.cpp`, `DLSSG.cpp`).
It runs with no game. Plan: `docs/superpowers/plans/2026-12-05-dlss-phase3-framegen.md`, Tasks 3 and 5. Not shipped.

Build and run (needs `third_party/nvidia`, see `python -I tools/fetch_nvidia.py`):

    xmake build -y fgharness
    build/windows/x64/releasedbg/fgharness.exe                      # proxy: present, resize, refcounts
    build/windows/x64/releasedbg/fgharness.exe --dlssg              # DLSS-G 2x / 3x / 4x / Dynamic on the proxy
    build/windows/x64/releasedbg/fgharness.exe --fail-at d3d12      # forced failure at one stage

The stages are `sl-load`, `d3d11`, `d3d12`, `swapchain` and `interop`. Exit code 0 means every check passed.

Two lessons from `--dlssg`, both found with Streamline's verbose log:

- `slSetD3DDevice` must run right after `D3D12CreateDevice`. Creating the command queue first runs Streamline's hooks
  with no device ("D3D or VK API hook is activated without device being created").
- DLSS-G does not generate frames for a window without focus ("DLSS-G disabled: window not focused"). It still reports
  status ok, with 1 frame presented. The harness takes the foreground. In the game this means alt-tab pauses generation.

Dynamic shows 1 frame presented here because the harness renders far above the display refresh rate. Dynamic only
generates frames when the real frame rate is below the target.

## Recorded output (2026-12-05, driver 617.42; NVIDIA signature / ignored-plugin lines trimmed)

```
  [info] Streamline loaded (DLSS-G, Reflex, PCL; DXGI factory proxy, frame-based tagging)
PASS Streamline loaded (signature verified, slInit ok)
  [info] shared texture 'backbuffer (shared)' 1280x720 format 28: 3.5 MB (proxy total 3.5 MB)
  [info] frame generation proxy active: 1280x720 format 28, 3 D3D12 buffers, tearing supported, proxy memory 14.1 MB
PASS Proxy::Create succeeded
PASS proxy active
  [warn] proxy swap chain: QueryInterface {790A45F7-0D42-4876-983A-0A55CFE6F4AA} refused (only IDXGISwapChain is implemented)
PASS QueryInterface(IDXGISwapChain1) refused
PASS GetBuffer adds one reference
PASS releasing a GetBuffer result returns the count
PASS GetDevice returns the D3D11 device
PASS 300 frames presented through the proxy
  [info] shared texture 'backbuffer (shared)' 1600x900 format 28: 5.5 MB (proxy total 16.0 MB)
  [info] proxy resized to 1600x900 (format 28)
PASS ResizeBuffers(0, 1600x900)
PASS GetDesc follows the resize
PASS backbuffer recreated at the new size
PASS 100 frames after the resize
proxy bytes created: 16819200
RESULT PASS
--- --dlssg
PASS shared DLSS-G inputs created
PASS slReflexSetOptions(low latency)
DLSS-G before frames: valid 1, status 0, max generated 5, dynamic 1, vsync 1
PASS DLSS-G state answers before the first frame (max generated >= 1)
PASS SetOptions(fixed multiplier)
mode 1: presented 2, status 0 (ok), estimated VRAM 127.0 MB, failures 0, tag failures 0
PASS fixed multiplier presents mode + 1 frames per real frame
PASS SetOptions(fixed multiplier)
mode 2: presented 3, status 0 (ok), estimated VRAM 131.4 MB, failures 0, tag failures 0
PASS fixed multiplier presents mode + 1 frames per real frame
PASS SetOptions(fixed multiplier)
mode 3: presented 4, status 0 (ok), estimated VRAM 135.8 MB, failures 0, tag failures 0
PASS fixed multiplier presents mode + 1 frames per real frame
PASS SetOptions(Dynamic)
mode 4: presented 1, status 0 (ok), estimated VRAM 127.0 MB, failures 0, tag failures 0
PASS Dynamic runs (status ok)
PASS SetOptions(off)
RESULT PASS
--- --fail-at sl-load
PASS Streamline loaded (signature verified, slInit ok)
PASS forced failure returns E_FAIL
PASS LastError names the failed stage
PASS no proxy active after a failed Create
PASS no out pointer written after a failed Create
LastError: sl-load: forced failure (harness)
RESULT PASS
--- --fail-at d3d11
PASS Streamline loaded (signature verified, slInit ok)
PASS forced failure returns E_FAIL
PASS LastError names the failed stage
PASS no proxy active after a failed Create
PASS no out pointer written after a failed Create
LastError: d3d11: forced failure (harness)
RESULT PASS
--- --fail-at d3d12
PASS Streamline loaded (signature verified, slInit ok)
PASS forced failure returns E_FAIL
PASS LastError names the failed stage
PASS no proxy active after a failed Create
PASS no out pointer written after a failed Create
LastError: d3d12: forced failure (harness)
RESULT PASS
--- --fail-at swapchain
PASS Streamline loaded (signature verified, slInit ok)
PASS forced failure returns E_FAIL
PASS LastError names the failed stage
PASS no proxy active after a failed Create
PASS no out pointer written after a failed Create
LastError: swapchain: forced failure (harness)
RESULT PASS
--- --fail-at interop
PASS Streamline loaded (signature verified, slInit ok)
PASS forced failure returns E_FAIL
PASS LastError names the failed stage
PASS no proxy active after a failed Create
PASS no out pointer written after a failed Create
LastError: interop: forced failure (harness)
RESULT PASS
```
