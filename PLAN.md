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
   0.15.0 (untested): deferred main path phase A (Bottled hybrid). 0.16.0 (untested): phase B SSGI on composite, Dynamic Cubemaps, skin SSS (SSR: user decision pending). 0.17.0 (untested, both off): deferred lights phases 1+2 (sun, point lights). 0.18.0 (untested): SSR option B (ER Reflections material-aware in the composite), rig wrap off on SSS. 0.19.0: composite Skylighting + IBL. 0.20.0: True PBR into deferred lights (box, off). 0.21.0: phase 3 shadowed lights + LLF local-shadow cache (both off). 0.21.1: outdoor lights deferrable (portal-strict flag cleared without rooms; user-confirmed). 0.22.0: LLF contact shadows (user-confirmed) + sidebar menu. 0.23.0: ER Temporal AA (off by default, untested). 0.23.1: first-person draw probe. 0.23.2: Reverse-Z EQUAL tolerance (first-person arms; confirmed). 0.23.3: first person only (grass; confirmed) + finger tolerance. 0.23.4: no ER fog on first person. 0.23.5: first-person prepass dropped under Reverse-Z + no ER AO / SSS on first person. 0.24.0: live debug query channel. 0.24.7: stale-PS fix (hands). 0.24.9: LLF local-shadow copy point (flicker). 0.25.0: instancing Step 0 probe. 0.26.0: instancing milestone 1 (removed in 0.26.1: no CPU gain). 0.26.1: perf stage split. 0.26.2: hook profiler (ours 1.5 ms). 0.27.0: cascade cadence. NEXT: measure per-cascade cost, A/B cadence, INI fShadowDistance 5000 after restart. OLD NEXT: profile the pre-world main thread (query perf), then target the biggest stage. OLDER NEXT: instancing Step 0 numbers decide shadow-first instancing (doc plan); remove 0.23.x first-person workarounds. OLD NEXT: user checks 0.23.5 hands; local shadow flicker via the query channel. NEXT: confirm arms, then shadow flicker (TAA off too), then drop the probe. user in-game checks of 0.16-0.21 (debug views per NOTES-dlight*.md); fully deferred lighting research in docs/ER_DEFERRED_LIGHTING_RESEARCH.md.
   0.13.0 (untested): Bottled Snow Cover port + Vyn config (data file; DECISIONS 61).
   0.12.0 (untested): weather wetness + snow cover, ER detail maps (Detail Maps Pack), ER BRDF on glint / thin-surface lobes (DECISIONS 60).
3. [x] (0.6.0, untested) ER AO + ER screen-space shadows; CS SSGI+AO and CS contact shadows stand down while ER runs (removal after in-game confirmation) (docs/ER_AO_SHADOWS_DESIGN.md).
4. [x] (0.6.0 + 0.9.0 + 0.10.1 local fog volumes auto + JSON, off by default, untested) ER volumetric fog: composite after opaque, alpha/effects/water fog at own depth, ER Atmosphere hands off automatically (docs/ER_FOG_COMPLETION_DESIGN.md).
5. [x] (0.10.2, off by default, untested; CS IBL kept, see DECISIONS 57) ER reflections: local probes + SSR (absorbs CS IBL; Skylighting removed unless the rig needs it).
6. [~] ER camera: AA done (0.11.0, single-frame edge AA, DECISIONS 59, untested); DoF, motion blur open.
7. [~] Performance + depth foundations (Bottled ports, 0.7.0, untested): Reverse-Z (off by default), Grass
   Optimizations, HiZ occlusion culling, water cubemap throttle. Next: DLSS/Streamline upscaling (user's Bottled runs
   DLSS Balanced; needs Reverse-Z and motion vectors confirmed first), then decide AA under step 6.
7b. [x] (0.8.7, untested) Bottled terrain ports on user request: Terrain Blending, Landscape Seams, LOD Blending,
    Terrain Helper, Extended Materials, Horizon Fix (DECISIONS 52).
7c. [x] (0.10.0, untested) Bottled Volumetric Lighting port (game god rays replaced; DECISIONS 55).
7d. [x] (0.10.6, untested) Bottled Sky Sync port (sun / moon light from the real sky, shadow direction steps; DECISIONS 58).
Open bugs: ER fog distant-ridge flicker in 3rd person (video 17-26-57; 0.11.6 own prev camera + 0.11.7 player-z base: user "still", deferred 2026-12-02), world-map flicker + Tab (untriaged), grey-green faces (needs A/B). Terrain holes (video 03-34-31, draw count drops; toggle tests pending).

## Next (proposed)
1. Fix whatever in-game testing shows (log first).
2. Grass on SE/AE 1.6: CS BindLegacyGrassPerGeometryToPixelShader hook.
3. ImageSpace replacement (CS name->descriptor table + legacy constant-layout hooks) if wanted.
4. ER look, in order (2026-12-01): LL fog fix [0.4.0], contact shadows [0.4.0], volumetric fog with sun
   shadowing (replaces analytic haze + vanilla god rays), SSR + local reflection probes, DoF / motion blur / AA.
5. ER extras: per-weather LUT selection.

OPEN (2026-12-04, user paused it): watery grey layer over the ground that flips on camera movement (user: "water shader
flipping", no water at the spot). Evidence: engine Water draws write 0-9 px in 18 recorded frames (not the water shader);
6 / 10 captured frames show the layer (brighter, less blue). Not yet isolated. Next if resumed: per-feature A/B while
turning with no-recompile toggles only (ERTemporalAA, ERReflections, ERAtmosphere, Deferred, DeferredLights,
VolumetricLighting, HiZOcclusion, ERLightShafts); also test 0.27.2 (Bottled sun-shadow fixes) and fShadowDistance 8000.
