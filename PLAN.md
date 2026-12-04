# LiteShaders plan

Goal: personal, simpler Community-Shaders-style SKSE framework (CommonLibSSE-NG + xmake) reusing CS research,
plus Elden Ring style features (ported where possible, imitated on Skyrim data where not).

## Done (0.2.0, tool-validated, not run in game)
- [x] Core: SKSE entry, log, settings, hooks, D3D capture, ImGui menu, feature registry, compile pool + disk cache, hot reload
- [x] Replacement: Lighting, Grass (AE 1.7.99+), Sky, Water, BloodSplatter, Effect, Particle, DistantTree, Utility (opt-in)
- [x] Framework data: b4/b5/b6, b12 snapshot for post, b13 tunables, t17; InWorld/AdditiveLighting/Wading/sun glare
- [x] ER: tonemap (+LUT), light shafts, atmosphere, materials (skin, foliage, grass wind, GGX spec)
- [ ] In-game verification (user) — see STATE.md "Next step"

## Roadmap (agreed 2026-12-01)
Rule: visible features are ER-style, clean-room; CS ports only as foundations (True PBR, Linear Lighting, plumbing).
1. [x] True PBR (CS port, foundation) - 0.5.0; PBR armour confirmed with Utility on (0.5.2 default). PBR grass 0.9.1 (untested).
1b. [x] Light Limit Fix + ISL (CS port, foundation) - 0.6.0, untested in game.
    Not ported by choice (user 2026-12-01): CS particle lights. ER way instead: particles receive the ER rig, LLF
    point lights and the fog volume (steps 2/4); light-emitting effects use real lights (vanilla LIGH/NIF lights, uncapped by LLF).
1c. [ ] Shadow Limit Fix (upstream CS branch shadow-limit-fix, ~7.8k lines, needs LLF + forward adaptation) - after LLF runs in game.
2. [x] (0.6.0, untested) ER material layer + ER light rig on True PBR: ER BRDF, opposite light, hemi fills, per-light AO weights (docs/ER_MATERIALS_DESIGN.md).
   0.14.0 (untested): per-weather LUT grading, Heat Haze, b5 WaterData, Water Effects (agent merge).
   0.15.0-0.22.0: deferred main path (phase A hybrid, user-confirmed; phase B SSGI on composite, Dynamic Cubemaps,
   skin SSS), deferred lights phases 1-3 (sun, point, shadowed; 0.21.1 outdoor lights user-confirmed), ER Reflections
   material-aware in the composite (SSR option B), composite Skylighting + IBL, True PBR in deferred lights, LLF
   local-shadow cache, LLF contact shadows (user-confirmed), sidebar menu.
   0.23.0-0.27.x: ER Temporal AA (off), first-person Reverse-Z fixes (user-confirmed), live debug query channel,
   hook profiler, instancing tried and removed (no CPU gain), Shadow Cascade Cadence (off). Per-version detail and
   status: CHANGELOG.txt.
   0.13.0 (untested): Bottled Snow Cover port + Vyn config (data file; DECISIONS 61).
   0.12.0 (untested): weather wetness + snow cover, ER detail maps (Detail Maps Pack), ER BRDF on glint / thin-surface lobes (DECISIONS 60).
3. [x] (0.6.0; USER-CONFIRMED 2026-12-04) ER AO + ER screen-space shadows; CS contact shadows removed 0.27.7, CS SSGI kept (stands down while ER AO runs) (docs/ER_AO_SHADOWS_DESIGN.md).
4. [x] (0.6.0 + 0.9.0 + 0.10.1 local fog volumes auto + JSON, off by default, untested) ER volumetric fog: composite after opaque, alpha/effects/water fog at own depth, ER Atmosphere hands off automatically (docs/ER_FOG_COMPLETION_DESIGN.md).
5. [x] (0.10.2, off by default, untested; CS IBL kept, see DECISIONS 57) ER reflections: local probes + SSR (absorbs CS IBL; Skylighting removed unless the rig needs it).
6. [~] ER camera: AA done (0.11.0, single-frame edge AA, DECISIONS 59, untested); DoF, motion blur open.
7. [~] Performance + depth foundations (Bottled ports, 0.7.0, untested): Reverse-Z (off by default), Grass
   Optimizations, HiZ occlusion culling, water cubemap throttle. DLSS (docs/DLSS_FRAMEGEN_DESIGN.md): Phase 1 done
   in 0.29.0 (DLAA via NGX on D3D11 + NVAPI Reflex, off by default; runs in game); Phase 3 frame generation in
   0.30.0 (D3D12 proxy + Streamline DLSS-G + SL Reflex, off by default, untested in game); Phase 2 DLSS upscaling
   (dynamic resolution) plans after the in-game checks.
7b. [x] (0.8.7, untested) Bottled terrain ports on user request: Terrain Blending, Landscape Seams, LOD Blending,
    Terrain Helper, Extended Materials, Horizon Fix (DECISIONS 52).
7c. [x] (0.10.0, untested) Bottled Volumetric Lighting port (game god rays replaced; DECISIONS 55).
7d. [x] (0.10.6, untested) Bottled Sky Sync port (sun / moon light from the real sky, shadow direction steps; DECISIONS 58).
Open bugs: see STATE.md "Open bugs".

## Next (proposed)
1. In-game checks of the untested backlog and the open bugs (STATE.md "Open bugs" / "Next step"), log first.
2. [x] GI decision: ER-style irradiance volume chosen (user 2026-12-04), built in 0.28.0 (off by default, untested;
   DECISIONS 76-77). Next for it: in-game checks (STATE.md), then spec phase 2 (G-buffer ground colour, particles).
3. DLSS (roadmap 7): Phase 1 in 0.29.0; in-game checks (STATE.md), then the Phase 2 plan (upscaling: give ER AO /
   contact shadows and Volumetric Lighting dynamic-resolution handling first).
4. Shadow Limit Fix (roadmap 1c), after LLF is confirmed.
5. Grass on SE/AE 1.6: CS BindLegacyGrassPerGeometryToPixelShader hook.
6. ImageSpace replacement (CS name->descriptor table + legacy constant-layout hooks) if wanted.
7. ER camera: DoF, motion blur (roadmap 6).
