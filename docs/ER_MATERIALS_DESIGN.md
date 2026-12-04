# ER material layer: design notes

Status: implemented 2026-12-01 (unreleased, untested in game): src/Features/ERLightRig.cpp, LiteShaders/ERBRDF.hlsli,
LiteShaders/ERLightRig.hlsli, tools/patches/60-er-light-rig.patch + 62-er-particles.patch. Builds on True PBR (0.5.0).

Rule ([[er-style-over-cs-ports]] in the agent memory): visible features are ER-style and clean-room. The CS True PBR
port supplies only the data: PBR texture sets, the RMAOS / subsurface / coat / fuzz parameters, and the landscape
layers. The ER layer replaces how that data is lit.

## Reference observations

These come from the decompiled ER shaders in D:\Modding\eldenring-shaders. They describe concepts only; no code is copied.

Source: `gxrenderershader.shaderbnd.dcx/GXLightAcc_DDirLight1_ppo.hlsl` (and the other `GXLightAcc_*` light types).

### G-buffer

- GB0.rgb = normal.
- GB1.x = metallic.
- GB1.y = roughness/gloss parameter.
- GB1.z = wrap/translucency (w = z*10).
- GB2.rgb = base colour. F0 = lerp(0.04, base, metallic).
- GB2.w = light-group index.

### Specular

- GGX distribution, a = alpha^2.
- Visibility: height-correlated Smith, Hammon approximation:
  `0.5 / (NdotV*(NdotL*(1-alpha)+alpha) + NdotL*(NdotV*(1-alpha)+alpha))`.
- Fresnel: Schlick with exponent 5.
- Roughness is widened by the light's angular size:
  `alpha = (1 - 0.95*sqrt((1 - 0.075/size) * g))^2`.
  No light produces a pin-point highlight.
- Each light has its own specular colour, separate from its diffuse colour.

### Diffuse

- Lambert/pi.
- With w > 0, energy-normalised wrap lighting: `max(NdotL + w, 0) / (1 + 2w)`.
- With w > 0, a view-dependent transmission lobe is added:
  `((NdotV+1)/2)^2 * pow(saturate(dot(L, -V)), 32) * w/(w+1) / pi`.
  This covers foliage, cloth and skin.

### Light rig

Each lighting set has up to 4 directional lights:

- **Key light.**
- **Opposite light:** a separately coloured light from the opposite side.
- **Two hemisphere fills:** `saturate(((NdotL)*0.5+0.5)^2)`, diffuse only, plus specular.

Per-light SSAO/shadow weights (`FC_SsaoWeight`) attenuate each term separately (diffuse key, back, fills).

### Material variants

From `shaderbdle` names:

- Skin.
- `_cloth`: sheen.
- SSS.
- DetailBlend: tiled detail at close range.
- Mb2/3/4: multi-layer blend.
- 3Mask: tint masks.
- Snow_VtxMask: snow by vertex mask.
- Water, Ice, Crystal, Fur, Hair, Translucency.

## Plan

### Lighting model, as a shader patch after the True PBR patches

1. **ER BRDF for TRUE_PBR direct light:**
   - GGX + Hammon visibility + Schlick.
   - Light-size roughness widening; the sun gets an angular size setting.
   - Wrap and transmission driven by the PBR subsurface / thin-surface parameters.
2. **ER opposite light, for all surfaces (vanilla and PBR):**
   - A second directional term from -L.
   - Colour derived from the weather's ambient or sky colour, times a strength setting.
   - Diffuse plus soft specular; shadowed only by AO.
3. **Hemisphere fills:** half-Lambert squared fills from the ambient SH, replacing the flat ambient term where it improves the look. Optional.

### Material variants mapped onto Skyrim data

- **Skin:** extend ERMaterials skin to PBR skin (CS_SKIN / PBR subsurface).
- **Cloth:** ER sheen driven by the PBR fuzz layer (fuzz colour / weight / roughness).
- **Foliage / thin:** wrap + transmission from PBR thin-surface / subsurface data.
- **Snow / wetness:** later, weather-driven vertex/height masks.
- **DetailBlend:** later. Needs a detail texture source.

### Validation

- compile_test sets: TRUE_PBR x LS_ER_PBR x ENABLE_LL x SKY / IBLF / SSGI / SSS.
- In game: the same spot with ER PBR on/off; check highlight size under sun; check the opposite-light tint at dusk.

## Implementation notes (2026-12-01)

- **Define:** LS_ER_RIG (feature on by default). Tunables in b13 [128, 224) and [240, 256) (LiteParams.hlsli).
- **BRDF:** ERBRDF.hlsli. GGX + Hammon visibility + Schlick; light-size widening adds `RigKey.x` to alpha while the
  directional light is evaluated (`ERBRDF::LightWiden`, a static set around the sun's EvaluateLighting). Used by
  Common/PBRMath.hlsli SpecularMicrofacet under LS_ER_RIG (True PBR base + coat lobes, every light) and by ER
  Materials' GGX (skin, LS_ER_SPEC). Glint and thin-surface PBR lobes keep CS's evaluation.
- **Rig:** opposite light = key direction mirrored around the vertical, kept >= 0.15 above the horizon, colour x
  strength x sun luminance; sky / ground fills = colour x strength x the engine's DirectionalAmbient at +Z / -Z,
  (N.L * 0.5 + 0.5)^2 falloff, broad specular (`Fill specular`). Added to lightsDiffuseColor / lightsSpecularColor in
  the key light's convention (PBR: Lambert x (1 - F0) before albedo; vanilla: BRDFScale; vanilla spec x
  PBRLightingCompensation). Wrap per material: PBR Subsurface -> skin wrap, Fuzz -> cloth wrap, foliage -> foliage
  wrap; vanilla SKIN -> skin, TREE_ANIM -> foliage. Transmission lobe on the opposite light only.
- **Review fix (patch 65):** the rig is evaluated after the ambient. The fills' diffuse reshapes the ambient
  (vanilla ambient x (1 - AmbientShare) + fills, share = fill luminance / 3, the hemisphere average), so it takes the
  ambient's Skylighting / material / vertex / ER AO occlusion; the opposite light and fill specular take the same
  occlusion explicitly. Per-fill AO weights now apply to the fill specular only. Particle phase g capped at 0.6.
- **Where:** main world and reflections (`inWorld || inReflection`); menus / inventory 3D keep vanilla.
- **Interiors:** the interior directional light is a fixed fake, so the opposite light is scaled by `Interior
  opposite` (default 0); fills stay (they follow the interior ambient).
- **AO weights** (read by ER AO, step 3): key AO 0.2, key contact shadow 1.0, opposite 0.6, fills 1.0, ambient 1.0,
  specular 0.7. Pushed even when the rig is off, because ER AO reads them.
- **Particles** (patch 62): lit Effect (LIGHTING) and Particle (weather) shaders take ERRig::ParticleLight: key +
  opposite through a normalised HG phase (`Forward scattering`, default g 0.35), fills as half a hemisphere each.
  Unlit / additive effects are untouched. Point lights on particles come from Light Limit Fix's clusters
  (patch 64 removes the stale StrictLightData filter for BSParticleShader draws).

## 0.12.0 (2026-12-02): weather, detail maps, glint / thin surface

- **Weather** (LS_ER_WEATHER, ERMaterials.cpp / ERMaterials.hlsli, patch 79): applied to `material` right after the
  landscape snow block, before any light, so the key, point lights, rig and ambient all see it. Snow first (skips
  skinned / hair / eye), wetness = rain x sky-open x (1 - snow). True PBR: snow sets roughness / F0 0.02 / metallic 0,
  wet darkens x (1 - metallic) and lowers roughness. Vanilla: snow kills glossiness, wet darkens and sets
  ERMaterials::WetFilm, which EvaluateLighting turns into a film GGX lobe per light (static accumulator, added after
  the vanilla specular multiplier) plus an EnvBRDF-weighted sky reflection; snow rim shine x up ambient.
- **Detail maps** (ERDetailMaps.cpp, DETAIL_MAPS + LS_ER_DETAIL): the replica's DETAIL_MAPS hook with the albedo as
  ERMaterials::DetailOverlay (overlay with the detail multiplier m: base < 0.5 ? base m : 1 - (2 - m)(1 - base)).
- **Glint / thin surface** (patch 80, LS_ER_RIG): glint base lobe and thin-surface specular use ERBRDF widening +
  Hammon; thin-surface key light adds ERBRDF::Transmission x (rig transmission strength) on the sheet albedo.
- Still open: weather on grass (RunGrass) and water; snow does not reduce envmap reflections; puddles (ER has none).
