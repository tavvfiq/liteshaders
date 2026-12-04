# ER reflections (0.10.2, roadmap step 5) - design

Clean-room. Elden Ring's reflection look (decompiled `gxrenderershader` / `gxposteffect` reference only, no code
used): a screen-space reflection trace on glossy surfaces, falling back to a local environment probe where the trace
misses, Fresnel-weighted, added to the lit opaque scene before fog. LiteShaders renders forward, so there is no
G-buffer roughness; the data Skyrim already produces is used instead.

## Skyrim data it maps to

- **Normals + glossy mask**: the forward replica Lighting PS writes SV_Target2 = view-space normal (spheremap: xy =
  n.xy / sqrt(8 - 8 n.z) + 0.5) and w = vanilla SSR mask (`SSRParams.w x smoothstep(SSRParams.x, SSRParams.y,
  glossiness)`) into `kNORMAL_TAAMASK_SSRMASK`. That mask is the engine's own "this surface is glossy" signal.
- **Local probe**: the engine's water reflection cubemap (`RENDER_TARGETS_CUBEMAP::kREFLECTIONS`) is rendered at the
  camera (one face per frame with the throttle). It is a camera-centred local probe for free; sampled with the
  world-space reflection direction, as the replica Water shader does. No authored probe data exists in Skyrim, so
  placed probes are not invented. When no cubemap face was rendered for 30 frames (no water around), the fallback is
  the DALC ambient (SharedData L0 SH): a dim, correct-colour sky term instead of a stale cube.
- **Camera**: the main-camera PerFrame snapshot (`SharedData::BindForPost`, the world pass's first upload, 0.8.6 rule).
  Depth: `D3D::DepthSRV()` (forward convention under Reverse-Z).

## Pass

RenderWorld -> BlendedDecals (the ScreenSpaceGI call site, like ER fog), **before** the ER fog composite so the fog
covers reflections too: copy kMAIN, full-screen PS `LiteShaders/ERReflections.hlsl` writes kMAIN = scene + reflection.
Per pixel with mask > 0 (or the "all surfaces" floor): view position from depth, reflect the view ray about the
normal, march up to N steps in view space (step grows with distance), compare against depth with a thickness; on a
hit take the scene copy (edge + distance fade), else the probe. Weight = Schlick Fresnel (F0 0.04) x (mask x mask
strength + all-surface floor) x strength. Water is drawn after this site, so the engine's own water SSR is untouched.

## CS IBL / Skylighting

CS IBL stays as is (diffuse sky ambient for the replica shaders); ER reflections is the specular side. Absorbing it
needs in-game comparison first (recorded in DECISIONS 57). Skylighting stays (the ER rig reads it).

## TAA off

No per-frame jitter: the march start uses a fixed (frame-invariant) interleaved-gradient offset, so without TAA the
pattern is static. No temporal accumulation is relied on.

## Defaults

Off by default (a full-screen trace on every glossy pixel; heavy pass rule). Steps 24, strength 1, mask strength 1,
all-surface floor 0, max distance 4000 units.

## Risks

Screen-space limits (no off-screen geometry; the probe fills in). The probe is camera-centred (no parallax): nearby
objects reflect at the wrong place in it. Pre-exposure: the scene copy and the cube are both in the scene's working
space. Untested in game.
