# fgharness

Standalone test of LiteShaders' frame-generation presenter (`src/FrameGen/Streamline.cpp`, `src/FrameGen/Proxy.cpp`).
It runs with no game. Plan: `docs/superpowers/plans/2026-12-05-dlss-phase3-framegen.md`, Tasks 3 and 5. Not shipped.

Build and run (needs `third_party/nvidia`, see `python -I tools/fetch_nvidia.py`):

    xmake build -y fgharness
    build/windows/x64/releasedbg/fgharness.exe                      # full run
    build/windows/x64/releasedbg/fgharness.exe --fail-at d3d12      # forced failure at one stage

The stages are `sl-load`, `d3d11`, `d3d12`, `swapchain` and `interop`. Exit code 0 means every check passed.

Known log line: Streamline prints `D3D or VK API hook is activated without device being created` when the D3D12 device
is created through the interposer, before `slSetD3DDevice` runs. Its programming guide (section 2.2.1) describes that
device-triggered init path, and the explicit `slSetD3DDevice` that follows initializes the plugins. DLSS-G and Reflex
load either way (spike R1 and the run below).

## Recorded output (2026-12-05, RTX, driver 617.42; NVIDIA signature lines trimmed)

```
  [info] Streamline loaded (DLSS-G, Reflex, PCL; DXGI factory proxy, frame-based tagging)
PASS Streamline loaded (signature verified, slInit ok)
  [error] [SL] [streamline][error]pluginManager.cpp:1362[initializePlugins] D3D or VK API hook is activated without device being created, did you forget to call `slSetD3DDevice` or `slSetVulkanInfo` or trying to use another SL API before setting the device?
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
