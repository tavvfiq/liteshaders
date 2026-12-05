# LiteShaders

Version 0.30.10 (source of truth: `CURRENT.txt`; history in `CHANGELOG.txt`).

Personal-use, simpler Community-Shaders-style SKSE framework for Skyrim SE 1.5.97 / AE 1.6.x / AE 1.7.x.
Derived from Community Shaders (Bottled Shaders fork) — hook sites, replica HLSL and descriptor
handling come from their research. GPL-3.0-or-later. Not for redistribution as a CS replacement.

## What it does
- Replaces vanilla **Lighting, Grass, Sky, Water, BloodSplatter, Effect, Particle, DistantTree** shaders (Utility
  optional, off by default) with CS's replica HLSL (compiled at runtime, async, disk-cached). Vanilla shaders are
  used until a VS+PS pair is ready, so nothing renders black while compiling.
- **Post-process chain** on the HDR frame plus a **tonemap owner** slot that can replace the vanilla ISHDR pass.
- Elden Ring concept features (clean-room, built on Skyrim data):
  - **Elden Ring Tonemap**: auto exposure, bloom, color matrix, vignette, Hejl–Burgess-Dawson filmic, optional 3D LUT.
  - **Elden Ring Light Shafts**: sky-masked radial blur toward the sun.
  - **Elden Ring Atmosphere**: height fog / aerial perspective with a sun scattering lobe.
  - **Elden Ring Materials**: skin scattering + dual-lobe spec + sheen, foliage translucency, grass gusts, optional GGX spec.
  - **Elden Ring GI Volume** (off by default): one bounce of torch / lamp light (Light Limit Fix lights) and of
    sunlight off the ground, from an L1 SH irradiance volume around the camera; rooms keep their bounce inside.
- **NVIDIA DLSS** (off by default, NVIDIA RTX only): DLAA (DLSS at native resolution) in place of the temporal AA
  resolve, through NVIDIA NGX on the game's D3D11 device, plus NVIDIA Reflex low latency and a G-SYNC readout.
  Uses the ER Temporal AA jitter / motion-vector plumbing. `nvngx_dlss.dll` (DLSS SDK 310.9.16) ships in
  `Shaders\LiteShaders\NVIDIA` with NVIDIA's licence; building needs `python -I tools/fetch_nvidia.py` first.
- **NVIDIA Frame Generation** (off by default, RTX 40 series or newer, borderless / windowed): DLSS Frame Generation
  2x / 3x / 4x / Dynamic through NVIDIA Streamline. A startup switch: the game's D3D11 swap chain is replaced by a
  D3D12 proxy that DLSS-G presents on (applies at the next game start). Needs ER Temporal AA or NVIDIA DLSS for
  motion vectors. Reflex runs through Streamline and caps real frames at refresh / multiplier; VSync is forced on
  while it generates. Shows DLSS-G's VRAM estimate and warns when VRAM goes over budget. Streamline 2.14.16 ships in
  `Shaders\LiteShaders\NVIDIA`.
- **ImGui menu** (End key): toggles, per-class replacement switches, shader status, feature settings, save/reload.
- **Hot reload**: edit any `Data\Shaders\**\*.hlsl` while the menu is open; affected shaders recompile.

Do not run it together with Community Shaders (both replace the same shaders and hooks).

## Build
Requirements: Visual Studio 2022+ (C++ workload), xmake 3.x, the CommonLibSSE-NG checkout at
`../commonlibsse-xmake/CommonLibSSE-NG` (override: `COMMONLIBSSE_NG_DIR`).

```
xmake f -p windows -a x64 -m releasedbg -y
xmake -y
```
Output mod folder: `dist/LiteShaders/` (`SKSE/Plugins/CommunityShaders.dll` + `Shaders/`). Point MO2 at it
(create a mod from that folder) or zip it. The build never writes into the game folder.

Shader tooling:
- `python -I tools/sync_cs_shaders.py [path-to-bottled-shaders]` — refresh the replica HLSL from CS, then re-apply `tools/patches/*.patch`.
- `python -I tools/make_patch.py <name> <files...>` — save edits to replica files as a patch (diff vs pristine CS).
- `python -I tools/compile_test.py` — offline fxc compile smoke test of replica + LiteShaders HLSL.
- `python -I tools/snapshot_release.py` — copy `dist/` to `releases/<CURRENT.txt>/` with SHA-256 sums.

## Files at runtime
- Log: `Documents\My Games\Skyrim Special Edition\SKSE\LiteShaders.log` (menu "Debug log" for verbose).
- Settings: `Data\SKSE\Plugins\LiteShaders\Settings.json` (menu "Save settings").
- Shader cache: `Data\ShaderCache\LiteShaders\<generation>\*.bin` (safe to delete; a new generation folder when HLSL
  changes, older generations deleted at the next game start).

## Layout
```
src/            plugin (Hooks, ShaderCache, ShaderCompiler, SharedData, PostProcess, Menu, Feature, Config, Log)
src/Features/   features (ERTonemap, ERLightShafts, ERAtmosphere, ERMaterials)
package/Shaders replica HLSL from CS (+ LiteShaders/ for our own effects and LUTs/)
tools/          sync, patch, compile test, snapshot; tools/patches = LiteShaders edits to replica files
```

## Adding a feature
One `.cpp` in `src/Features/`: derive from `Feature`, register with `static Feature::Registrar<MyFeature> reg;`.
Override `IsPostEffect/PostProcess` for an HDR post pass, `OwnsTonemap/Tonemap` to replace the tonemap,
or `ShaderDefines` to inject defines into replaced vanilla shaders (then branch on them in our copy of the HLSL).
