-- Build script for LiteShaders.dll: a small, personal-use Community-Shaders-style SKSE framework
-- (vanilla shader replacement from HLSL, ImGui menu, feature registry, post-process chain).
-- One DLL for SE 1.5.97, AE 1.6.x and AE 1.7.x (no VR). From Git Bash or a VS developer prompt:
--   xmake f -p windows -a x64 -m releasedbg -y && xmake -y
-- Output: build/windows/x64/releasedbg/CommunityShaders.dll; `xmake package-dist` style layout is made by the
-- after_build step below into dist/ (an MO2-installable mod folder). Nothing is copied into the game.
set_xmakever("3.0.0")

-- runtime set: SE + AE in one DLL, VR off (VR needs stereo shader paths this framework does not implement)
set_config("skyrim_se", true)
set_config("skyrim_ae", true)
set_config("skyrim_vr", false)

-- CommonLibSSE-NG checkout (override with COMMONLIBSSE_NG_DIR)
local commonlibsse_ng_dir = os.getenv("COMMONLIBSSE_NG_DIR") or path.join(os.scriptdir(), "../commonlibsse-xmake/CommonLibSSE-NG")
includes(path.join(commonlibsse_ng_dir, "xmake.lua"))

set_project("LiteShaders")
set_version("0.30.10")
set_license("GPL-3.0-or-later")

set_languages("c++23")
set_warnings("allextra")
add_rules("mode.debug", "mode.releasedbg")
set_defaultmode("releasedbg")

-- /FS: CommonLib objects share one .pdb; parallel cl.exe needs the PDB server
add_cxflags("/FS")

-- third-party: ImGui with the Win32 + DX11 backends, MS Detours for function-entry hooks, JSON for settings
add_requires("imgui v1.92.5", { configs = { win32 = true, dx11 = true } })
add_requires("microsoft-detours", "nlohmann_json")

target("LiteShaders")
    -- shipped as CommunityShaders.dll: PGLite (and other mods) enable their CS paths by that file name. The SKSE
    -- plugin name stays LiteShaders, so the log, settings and shader-cache paths do not move (DECISIONS 34).
    set_basename("CommunityShaders")
    add_deps("commonlibsse-ng")
    add_rules("commonlibsse-ng.plugin", {
        name = "LiteShaders",
        author = "tavvfiq",
        description = "Personal Community-Shaders-style shader framework (derived from Community Shaders, GPL-3.0)"
    })
    add_packages("imgui", "microsoft-detours", "nlohmann_json")
    add_syslinks("d3d11", "d3d12", "d3dcompiler", "dxgi", "dxguid", "user32", "ole32", "wintrust", "crypt32")
    add_defines("NOMINMAX", "WIN32_LEAN_AND_MEAN")
    add_cxflags("cl::/bigobj")
    set_pcxxheader("src/PCH.h")
    add_includedirs("src")
    -- NVIDIA SDKs (DLSS / NGX, NVAPI): fetched and hash-pinned into third_party/, never committed (DECISIONS 78)
    add_includedirs("third_party/nvidia/dlss/include", "third_party/nvidia/nvapi", "third_party/nvidia/streamline/sdk/include")
    add_linkdirs("third_party/nvidia/dlss/lib", "third_party/nvidia/nvapi/lib")
    add_links("nvsdk_ngx_d", "nvapi64")
    add_files("src/**.cpp")
    add_headerfiles("src/**.h")

    before_build(function (target)
        local ok = try { function () os.vrunv("python", {"-I", path.join(os.projectdir(), "tools", "fetch_nvidia.py"), "--check"}); return true end }
        if not ok then raise("NVIDIA SDK files missing or wrong hash: run python -I tools/fetch_nvidia.py") end
    end)

    -- dist/: mod-folder layout (SKSE/Plugins/*.dll + Shaders/) ready to zip or point MO2 at
    after_build(function (target)
        local dist = path.join(os.projectdir(), "dist", "LiteShaders")
        -- package first: copying package/SKSE over dist/SKSE afterwards replaced the folder and dropped the DLL (0.10.1).
        -- Fresh dist, then each top-level folder copied into it by name: `os.cp("package/*", dist)` into a missing dist
        -- flattened Shaders\ to the mod root (0.10.1 / 0.10.2 shipped no Data\Shaders\..., every replica failed).
        os.tryrm(dist)
        os.mkdir(dist)
        for _, dir in ipairs(os.dirs(path.join(os.projectdir(), "package", "*"))) do
            os.cp(dir, dist)
        end
        os.mkdir(path.join(dist, "SKSE", "Plugins"))
        os.tryrm(path.join(dist, "SKSE", "Plugins", "LiteShaders.*"))  -- pre-0.5.1 name; both loading = two copies
        os.cp(target:targetfile(), path.join(dist, "SKSE", "Plugins"))
        local pdb = target:symbolfile()
        if pdb and os.isfile(pdb) then os.cp(pdb, path.join(dist, "SKSE", "Plugins")) end
        -- NGX loads nvngx_dlss.dll from Data\Shaders\LiteShaders\NVIDIA (PathListInfo); the licences ship beside it
        local nv = path.join(dist, "Shaders", "LiteShaders", "NVIDIA")
        local tp = path.join(os.projectdir(), "third_party", "nvidia")
        os.mkdir(nv)
        os.cp(path.join(tp, "dlss", "bin", "nvngx_dlss.dll"), nv)
        os.cp(path.join(tp, "dlss", "LICENSE.txt"), path.join(nv, "DLSS-LICENSE.txt"))
        os.cp(path.join(tp, "nvapi", "License.txt"), path.join(nv, "NVAPI-LICENSE.txt"))
        -- Streamline runtime for frame generation (0.30.0): interposer, core, DLSS-G, Reflex, PCL + NVIDIA's DLSS-G DLL.
        -- Streamline's own nvngx_dlss.dll is NOT shipped: the DLSS SDK copy above is the one NGX loads.
        local slbin = path.join(tp, "streamline", "sdk", "bin", "x64")
        for _, f in ipairs({"sl.interposer.dll", "sl.common.dll", "sl.dlss_g.dll", "sl.reflex.dll", "sl.pcl.dll", "nvngx_dlssg.dll"}) do
            os.cp(path.join(slbin, f), nv)
        end
        os.cp(path.join(tp, "streamline", "sdk", "license.txt"), path.join(nv, "STREAMLINE-LICENSE.txt"))
        os.cp(path.join(slbin, "reflex.license.txt"), path.join(nv, "REFLEX-LICENSE.txt"))
        print("dist -> %s", dist)
    end)
target_end()

-- nvspike: THROWAWAY Step 0 diagnostic (docs/DLSS_FRAMEGEN_DESIGN.md section 11). Not built by default, never shipped.
--   xmake build -y nvspike && build/windows/x64/releasedbg/nvspike.exe > tools/nvspike/REPORT.md
-- Needs third_party/nvidia (python -I tools/fetch_nvidia.py).
target("nvspike")
    set_default(false)
    set_kind("binary")
    set_runtimes("MD")  -- nvsdk_ngx_d.lib is the /MD build
    add_files("tools/nvspike/main.cpp")
    add_defines("NOMINMAX", "WIN32_LEAN_AND_MEAN", "UNICODE", "_UNICODE")
    add_includedirs("third_party/nvidia/dlss/include", "third_party/nvidia/nvapi", "third_party/nvidia/streamline/sdk/include")
    add_linkdirs("third_party/nvidia/dlss/lib", "third_party/nvidia/nvapi/lib")
    add_links("nvsdk_ngx_d", "nvapi64")
    add_syslinks("d3d11", "d3d12", "dxgi", "dxguid", "user32", "wintrust", "crypt32", "advapi32")
    after_build(function (target)
        local dir = target:targetdir()
        local sl = path.join(os.projectdir(), "third_party", "nvidia", "streamline", "sdk", "bin", "x64")
        os.cp(path.join(sl, "*.dll"), dir)  -- sl.*.dll + nvngx_dlss(g).dll (Streamline's own copies)
        os.cp(path.join(os.projectdir(), "third_party", "nvidia", "dlss", "bin", "nvngx_dlss.dll"), dir)  -- pinned DLSS SDK copy wins
        os.mkdir(path.join(dir, "empty"))
    end)
target_end()

-- fgharness: standalone test of the frame-generation presenter (src/FrameGen, plan 2026-12-05-dlss-phase3-framegen
-- Tasks 3 + 5). Not built by default, never shipped. Needs third_party/nvidia (python -I tools/fetch_nvidia.py).
--   xmake build -y fgharness && build/windows/x64/releasedbg/fgharness.exe [--fail-at <stage>]
target("fgharness")
    set_default(false)
    set_kind("binary")
    set_runtimes("MD")
    add_files("tools/fgharness/main.cpp", "src/FrameGen/*.cpp")
    add_defines("NOMINMAX", "WIN32_LEAN_AND_MEAN")
    add_includedirs("src", "third_party/nvidia/streamline/sdk/include")
    add_syslinks("d3d11", "d3d12", "dxgi", "dxguid", "user32", "ole32", "wintrust", "crypt32")
    after_build(function (target)
        local dir = target:targetdir()
        local tp = path.join(os.projectdir(), "third_party", "nvidia")
        local slbin = path.join(tp, "streamline", "sdk", "bin", "x64")
        for _, f in ipairs({"sl.interposer.dll", "sl.common.dll", "sl.dlss_g.dll", "sl.reflex.dll", "sl.pcl.dll", "nvngx_dlssg.dll"}) do
            os.cp(path.join(slbin, f), dir)
        end
        os.cp(path.join(tp, "dlss", "bin", "nvngx_dlss.dll"), dir)
    end)
target_end()
