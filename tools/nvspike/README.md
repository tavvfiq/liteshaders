# nvspike — DLSS Step 0 diagnostic (throwaway)

Standalone console program that answers the Step 0 questions of `docs/DLSS_FRAMEGEN_DESIGN.md` §11 on a real NVIDIA GPU
with no game: DLSS-G on D3D11, NGX D3D11 + Streamline DLSS-G D3D12 coexistence (R1), latency baseline (R6), Reverse-Z depth
(R7), NVAPI G-SYNC and Reflex on D3D11, and the no-DLL negative case. Results: `REPORT.md`. Not part of the plugin.

    python -I tools/fetch_nvidia.py
    xmake build -y nvspike
    cd build/windows/x64/releasedbg
    nvspike.exe --proxy          # main run (eUseDXGIFactoryProxy, the mode the plugin uses)
    nvspike.exe                  # default SL DXGI mode (segfaults at the D3D11 swap chain: kept as evidence)
    # negative case: copy nvspike.exe alone into a new folder with an empty\ subfolder, run `nvspike.exe --negative` there
