# NOTES-sss: Bottled skin Subsurface Scattering on the deferred path

Worktree: D:\Modding\LiteShaders-wt-sss (from 0.15.0). No version bump, no CHANGELOG / STATE / PLAN / VALIDATION /
CURRENT / DECISIONS edits, no commits. Nothing was run in game.

## What was ported (Bottled source -> LiteShaders)

| Piece | Bottled | LiteShaders |
|---|---|---|
| Feature, settings, defaults, JSON keys, menu | src/Features/SubsurfaceScattering.cpp/.h (Settings, DrawSettings, LoadSettings clamps) | src/Features/SubsurfaceScattering.cpp (new), Settings.json `features.SubsurfaceScattering`, on by default |
| Define `SSS` on every class | HasShaderDefine = true, GetShaderDefineName "SSS" | `ShaderDefines` -> "SSS" (only Lighting.hlsl reads it) |
| Per-draw skin hook | BSLightingShader_SetupSkin via write_vfunc<6> on VTABLE_BSLightingShader[0] | Hooks.cpp's existing write_vfunc(0x6) BSLightingShader::SetupGeometry thunk calls `SubsurfaceScattering_Bind` (same vfunc, same order: before the original) |
| Human / beast | IsBeastRace keyword (DataLoaded) -> ExtraFlags IsBeastRace 1<<2; Lighting writes Masks.y = !IsBeastRace (1 human, 0 base) | same; `SubsurfaceScattering_DataLoaded` from main.cpp kDataLoaded |
| True PBR subsurface frames | TruePBR.cpp SetupMaterial -> OnSubsurfaceMaterial (foliage, or not thin) | TruePBR.cpp same place -> `SubsurfaceScattering_OnSubsurfaceMaterial` (checks deferred pass + profile switch) |
| Mask / profile writes, soft lighting off | Lighting.hlsl `SSS && SKIN` Masks, `SSS && TRUE_PBR` Masks, HasSoftLighting `SSS && SKIN && DEFERRED` | already in the replica (unchanged Bottled code) |
| DrawSSS | prepass DiffuseExtractionCS -> Burley (default) or separable H + V -> main UAV; CS b1 BlurCB, s0 point, t0-t4 | `Draw`, same passes / slots; scratch textures from kMAIN's desc + view formats |
| Place in DeferredPasses | after final-depth copy (and SSGI), before the composite | Deferred.cpp `Composite`: after the depth copy and the null checks, before the composite dispatch |
| Shaders | features/Subsurface Scattering/Shaders/SubsurfaceScattering/* | already synced, byte-identical to Bottled (no patch) |

Not ported: EnableCharacterLighting / CharacterLightingStrength (the ER Light Rig owns the vanilla character light,
ERLightRig.cpp; Bottled's default is off too), i18n strings.

## ER skin band on SSS pixels

Bottled turns soft lighting off at compile time for `SSS && SKIN && DEFERRED` (HasSoftLighting). Equivalent here:
tools/patches/82-sss-er-skin.patch gates `ERMaterials::SkinDiffuse` (wrap + red scatter band) in Common/LightingEval.hlsli
with `!(defined(SSS) && defined(DEFERRED))`; those pixels get plain Lambert diffuse (identical to SkinDiffuse's lit
term) and SSS does the scattering. Kept: ER skin dual-lobe specular + rim sheen (specular, not diffusion), forward ER
skin unchanged. Preprocessor check (fxc /P, FACEGEN skin PS): band present in [], [SSS], [DEFERRED]; absent and SSS
mask write present only in [SSS, DEFERRED]. Forward inertness: preprocessed Lighting PS/VS byte-identical with and
without SSS (FACEGEN, VC TRUE_PBR, TREE_ANIM TRUE_PBR, VC SPECULAR SOFT_LIGHTING).

Not gated (user decision): ER Light Rig `rigSurface.wrap = RigWrap.x` on SKIN (Lighting.hlsl, patch 60) still adds a
wrapped opposite light / fills + transmission on skin. It is a second, weaker wrap; Bottled has no equivalent.

## Resources

- New: CS b1 (SSS BlurCB, 1488 B), CS s0, CS t0-t4, CS u0, all bound and unbound inside Draw under D3D::StateBackup.
  Two kMAIN-sized scratch textures (diffuse-no-albedo always; separable temp only in Separable mode), made on the first
  SSS frame: kMAIN's format and size each (about 28 MiB at 1440p if kMAIN is 8 B/px).
- Reused: G-buffer ALBEDO (kINDIRECT), NORMALROUGHNESS (kRAWINDIRECT_DOWNSCALED), MASKS (kRAWINDIRECT_PREVIOUS); kMAIN UAV.
- Permutation ExtraFlags bit 1<<2 (IsBeastRace, Bottled's bit; free in LiteShaders: 0, 1, 3, 4, 6, 8, 9, 11, 13, 14, 15, 21, 22, 31 are the others in use).
- No new PS slot, cbuffer, b13 range, b6 offset, descriptor bit or render target. Offset guard unchanged.
- Hooks: none new (reuses the verified Lighting SetupGeometry vfunc).

## Deferred.cpp merge note (other worktree edits the composite)

Two insertions only: a forward declaration after `#include <imgui.h>`, and one call line
`SubsurfaceScattering_Draw(main, depth);` before `PerfOverlay::Scope scope("World", "Deferred composite");`.
Bottled order is SSGI -> SSR -> SSS -> Dynamic Cubemaps update -> composite: if the composite worktree adds SSGI / SSR
at the same spot, keep SSS after them and before any cubemap update. The header line "Not ported: ... Subsurface
Scattering" was left as is to avoid a conflict; drop those two words at merge. DeferredCompositeCS.hlsl: untouched.

## Files

- New: src/Features/SubsurfaceScattering.cpp, tools/patches/82-sss-er-skin.patch, NOTES-sss.md.
- Changed: src/Hooks.cpp (+2 lines), src/main.cpp (+3), src/Features/TruePBR.cpp (+6), src/Deferred.cpp (+5),
  package/Shaders/Common/LightingEval.hlsli (patch 82), tools/compile_test.py (SSS Lighting sets, SSS CS cases).

## Tests

- Build: `xmake f -p windows -a x64 -m releasedbg -y`, `xmake -y -j 4`: build ok; 0 warnings in LiteShaders sources (one
  third-party minhook C4701). First attempt hit a transient `C1090 PDB API call failed` in SharedData.cpp; rebuilt clean.
- `compile_test --only SubsurfaceScattering`: 10/10.
- Lighting: scratch subset of the 8 SSS sets 32/32 while iterating; one full `--only Lighting.hlsl` at the end: 2660/2660.
- Offset guard `check_feature_offsets`: [] (clean).
- Round-trip: pristine Bottled + tools/patches/* (base_copy '99-zz') == working file for Common/LightingEval.hlsli and
  Lighting.hlsl: IDENTICAL.

## Risks

1. Untested in game. SSS runs only inside a deferred frame with a skin / subsurface draw; off switch = untick the feature
   (define dropped, shader cache recompiles) or Deferred off (SSS inert).
2. Cold cache: the SSS define changes every replica key once, so the whole cache recompiles on first boot with it.
3. While the SSS compute shaders compile (first deferred frames), deferred skin already has soft lighting / the ER band
   off but no SSS yet (Bottled compiles synchronously on first use instead).
4. Bottled's IsBeastRace bit is only rewritten on face draws (stale elsewhere); only `SSS && SKIN` reads it.
5. Translucent profile on by default (Bottled): True PBR wax / marble / ice materials get Burley diffusion in deferred.
