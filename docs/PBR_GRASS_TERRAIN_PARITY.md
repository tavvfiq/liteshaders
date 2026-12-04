# True PBR grass + PBR terrain parity with Bottled (release 0.9.1)

Status: implemented 2026-12-02 (untested in game). Roadmap step 1 (True PBR, CS port, foundation). Port, not
clean-room (like DECISIONS 50 / 52).

## 1. PBR grass

Bottled source: src/TruePBR.cpp (SetupGrassMaterial, SetGrassPBRTextures, GetGrassPBRConstants,
BSGrassShaderProperty_GetRenderPasses, BSGrassShader_SetupTechnique / SetupMaterial), src/Hooks.cpp GrassExtensions
(BSGrassShaderProperty ctor call site, SetupGeometry grass flags), Features/GrassOptimizations (PBR buckets).

How PBR grass is flagged (Bottled, kept): a grass form's model is PBR when its NIF lighting property is PBR (CS
kMenuScreen in the NIF; True PBR's LoadBinary turns that into kVertexLighting + a BSLightingShaderMaterialPBR). When the
engine builds the BSGrassShaderProperty for that model (ctor call site 15214/15383 + 0x45B/0x4F5/0x4FD; the source
lighting property sits at the caller's stack +0x68 AE / +0x70 SE), the grass property gets a PBR copy of the material
(diffuse from the grass form) and kMenuScreen as the PBR-grass marker. GetRenderPasses (BSGrassShaderProperty vtable
0x2A) turns its non-depth grass passes into 0x5C000042 = CS grass technique 9 (TruePbr).

LiteShaders mapping:
- The engine has no technique 9. BSGrassShader::SetupTechnique (slot 2) runs the vanilla FlatLit technique
  (0x5C000030: fog, shadow mask, alpha test) for it with `TruePBRGrass::Requested()` set; Hooks.cpp BeginTechnique then
  looks the replica up with technique 9 (VS + PS), the engine keeps its FlatLit objects (same PerGeometry layout).
  While the replica compiles, the vanilla FlatLit pair draws the grass (no PBR, no holes).
- ShaderDefines.cpp: grass technique 9 = TRUE_PBR + GRASS_LIGHTING (the replica's PBR grass path is inside
  GRASS_LIGHTING; CS Grass Lighting is not a LiteShaders feature, its b6 settings get Bottled's defaults).
- PS t2-t6 (normal, RMAOS, subsurface, fuzz, emissive): engine shadow state in SetupMaterial (slot 4), Bottled
  SetGrassPBRTextures.
- PS b1 PerMaterial (GrassPBRConstants, 80 B): CS writes it through its own PS object's constant table; LiteShaders has
  no grass PS object, so a LiteShaders buffer is bound at PS b1 per draw (SetDirtyStates hook) while the technique is a
  PBR grass one. Grass Optimizations binds its bucket's material window at b1 instead (Bottled SetupOptimizedPass).
- b4 ExtraFlags GrassSphereNormal (bit 3) / GrassPBR (bit 22) + GrassCanopyHeight: SetupGeometry (slot 6) for native
  passes, SetupOptimizedPass for buckets.
- Forward: no deferred composite adds the Specular target, so the PBR grass PS adds its direct specular to Diffuse
  (tools/patches/72-pbr-grass-forward.patch; also guards Skylighting::Sample for LS_SKYLIGHTING_NO_SHADOW_VIS).
- ER grass lighting / wind: LS_ER_GRASS_WIND applies (VS); LS_ER_GRASS_LIGHT is the non-PBR vanilla-grass path only
  (PBR grass has its own thin-surface transmission), compile-tested together.

Bindings audit: t2-t6 / s2-s6 are the grass PS material slots (vanilla grass binds t0 base, t1 shadow mask only);
PS b1 is unused by vanilla grass PS. Grass Optimizations' VS t2-t5 are vertex-stage slots (no clash with PS t2-t6).
GrassCollision VS b5 / t100 untouched.

Hooks (all chained; each thunk calls the previous owner): BSGrassShaderProperty ctor call (E8-checked, abort = PBR
grass off, the rest of True PBR stays), BSGrassShaderProperty 0x2A, BSGrassShader 0x2 (also GrassCollision), 0x4 and 0x6
(also Grass Optimizations).

## 2. PBR terrain parity (diff against Bottled)

Recorded in VALIDATION.md 0.9.1 with file:line. Summary: no landscape-path difference that changes LOD-land blending.
