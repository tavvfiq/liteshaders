# Instancing milestone 1: engine facts (depth prepass + shadow maps, Utility shader)

Scope: SkyrimSE 1.7.104 (AE). Research only, nothing is built yet. 2026-12-04.

Citation keys:
- `D` = `D:\Modding\skyrim_re\ghidra\export\decomp\` (Ghidra text export of 1.7.104, AE ids). `NNN.c:line` points at the function header.
- `Q` = `skyrim_re\re\q.py d <id>` disassembly (`CR_TARGET=v17` for AE, `se` for 1.5.97). Offsets marked Q were read from real instructions.
- `CL` = `D:\Modding\commonlibsse-xmake\CommonLibSSE-NG\include\RE\`.
- `LS` = `D:\Modding\LiteShaders\`; `B` = `D:\Modding\bottled-shaders\`; `CS` = `D:\Modding\skyrim-community-shaders\` (237be2a2a).
- `RR` = `skyrim_re\RENDER_RE.md`.

Names: the function LiteShaders and Bottled call "RenderPassImmediately" is the one CommonLib calls
`BSBatchRenderer::SetupAndDrawPass` (`CL/B/BSBatchRenderer.h`, RELOCATION_ID(100854, 107644)). Its caller, 100852 / 107642, is called
`BSBatchRenderer::RenderBatches` in CS (`CS/src/FrameAnnotations.cpp:173`). The accumulator-level function 99963 / 106609 is
`BSShaderAccumulator::RenderBatches` in CS (`FrameAnnotations.cpp:945`). This document uses those names.

**Technique gotcha.** The `a_technique` the call site receives is the global technique id. For Utility passes that id is
`0x2B + descriptor`:
- `BSUtilityShader::SetupTechnique` (107759, `D/015.c:64415`) starts with `uVar17 = param_2 - 0x2b`.
- LS `Features/Skylighting.cpp:58` uses `kUtilityGeneralStart = 0x2B`.

`RENDER_DEPTH` 0x2000, `RENDER_SHADOWMAP` 0x4000, `ALPHA_TEST` 0x80 and the other `BSUtilityShader::Flags` (`CL/B/BSUtilityShader.h`) are bits
of `technique - 0x2B`, not of the raw value. `0x2B` sets bits 0, 1, 3 and 5. `InstancingProbe.cpp` logs the raw value.

---------------------------------------------------------------------------------------------------------------------------------

## 0. Recommended hook point and draw path for milestone 1

**Hook A: gather.** This is the existing call site `RelocationID(100852, 107642) + Relocate(0x29E, 0x28F)`.
- AE: `107642+0x28F call 107644`, then `+0x294 mov rbx,[rbx+0x30]`, then `+0x29B jne` back (Q).
- SE: `100852+0x29E call 100854` (Q).
- Install it after TerrainBlending, exactly like InstancingProbe (`LS/src/Hooks.cpp:723`), so it is the outermost thunk. Its `func` is
  TerrainBlending's thunk.

The loop that contains this site walks one complete pass list: one technique and one of 5 state buckets (§1). So the first call per list
already sees the whole list. The loop reads `pass->passGroupNext` (+0x30) after each call returns, so the thunk may walk ahead without
touching the list.

Per list (the first call after the previous list ended; the previous list's last pass has `passGroupNext == null`):
1. Walk `a_pass → passGroupNext` and pick the eligible passes (§7 filter).
2. Group them by key (§3.4): `{geometry->rendererData, shaderProperty->material, alphaProperty threshold+flags, shaderProperty->alpha, pass->LODMode, pass->accumulationHint}`.
   - Technique, bucket (alpha test / cull mode), depth target and slice are constant within a list.
3. For each group of n ≥ 2, at its first member's position: set `armed = group`, call `func(leader, a_technique, a_alphaTest, a_renderFlags)`,
   then set `armed = null`.
   - The engine then does everything the same way it would for one pass: technique switch, `SetupMaterial`, Utility `SetupGeometry`,
     alpha-test ref, `RestoreGeometry`.
4. Later members of an armed group return without calling `func`. Passes that are not grouped call `func` normally, in order.

Reordering stays inside one technique and bucket list. The depth and shadow passes write depth only. Non-alpha-tested depth and shadow
techniques even run with no pixel shader (§3.1). So the order inside a list does not change the image. It can change early-z efficiency,
because the list's front-to-back order is lost for the grouped draws.

**Hook B: draw.** `107637+0x19D` (AE, Q) is `call 77263`, i.e. `Renderer::DrawTriShape(renderer, geometry->rendererData, 0, triangleCount)`.
This is the kTriShape case of the draw dispatch (§2.4). It is an E8 call, so use the `hook::CallSite` pattern.
- When `armed` is set and `geometry == leader->geometry`, the thunk replicates 77263 (`D/010.c:7827`) with the draw replaced.
  GrassOptimizations already does the same thing (`LS/src/Features/GrassOptimizations.cpp:661-726`):
  1. Set `shadowState.vertexDesc = trishape->vertexDesc` (+0x340), and set DIRTY_VERTEX_DESC (0x400) if it changed.
  2. Set `topology = TRIANGLELIST` (+0x358), with DIRTY_PRIMITIVE_TOPO (0x800).
  3. Call `SetDirtyStates(false)` through `REL::RelocationID(75580, 77386)`, so LiteShaders' SetDirtyStates detour (ReverseZ, SharedData,
     TerrainBlending, ShadowCapture) runs once.
  4. `IASetIndexBuffer(tri->indexBuffer, R16_UINT, 0)`.
  5. `IASetVertexBuffers(0, 1, &tri->vertexBuffer, stride = (vertexDesc << 2) & 0x3C, 0)`.
  6. Upload the per-instance records (§3.4) into a dynamic buffer. Bind the window with `VSSetConstantBuffers1` (the Grass pattern,
     `GrassOptimizations.cpp:698`) or bind an SRV. Note that `SV_InstanceID` does not include StartInstanceLocation.
  7. `VSGetShader(&prev)`, then `VSSetShader(instancedVS)`.
  8. `DrawIndexedInstanced(triangleCount*3, n, 0, 0, 0)`.
  9. `VSSetShader(prev)`.
- Otherwise the thunk calls `func`.
- The 107637 site is AE-only (SE twin not checked). GrassOptimizations is also AE 1.7.99+ only, and it patches the same function at
  +0x648, which is the kMultiStreamInstanceTriShape case. That does not overlap.
- **Alternative to Hook B:** detour `ID3D11DeviceContext::DrawIndexed` (vfunc 12). Bottled FurShells does this
  (`B/src/Features/FurShells.cpp:851-860, 985`). It is less targeted, and RR §9.7 warns that the context vtable is reset each frame on this
  setup. FurShells uses a code detour (`stl::detour_vfunc`), not a vtable write.

**Instanced VS:** `Utility.hlsl` compiled with the same defines as the bound replica plus `INSTANCED`. It reads `World` (3x4) and
`TreeParams` per instance instead of from `PerGeometry`.
- Compile it the way TerrainBlending compiles its OFFSET_DEPTH VS: `ShaderCompiler::Compile` (`LS/src/Features/TerrainBlending.cpp:336`),
  or as a ShaderCache variant keyed on `g_lookupVertex | INSTANCED`.
- The input signature must equal the vanilla object's. SetDirtyStates builds the input layout from
  `currentVertexShader->vertexDesc & shadowState.vertexDesc` (`D/010.c:11204`, about +135 lines: `*(id388906+0x48) & id388905`, then
  IASetInputLayout). An `SV_InstanceID` input is a system value and does not change the layout.
- If the instanced VS for the current lookup is not compiled yet, do not arm. Draw the group's passes the normal way.

**Per-instance data milestone 1 must carry:**
- `World`: camera-relative world matrix (§3.2).
- `TreeParams`: only for TREE_ANIM (bit 26) techniques. Trees dominate the probe.

Everything else these techniques use is uniform within a group, given the key in §3.4.

**Measure first.** InstancingProbe groups by `mesh+material+technique+target` across the whole frame. Milestone 1 can only merge passes
within one 107642 list.
- The same technique also appears in separate lists per geometry group: main list, group 1, 9 and 4 (§4).
- Add a "list-local" counter to the probe (reset the group map when `lastPass->passGroupNext != a_pass`) before building.
  The 88% and 18% numbers are an upper bound for what this hook can merge.

---------------------------------------------------------------------------------------------------------------------------------

## 1. The pass loop and the caller chain

### 1.1 `BSBatchRenderer::RenderBatches` (100852 / 107642): the function containing the call site

- Source: `D/015.c:59718`; AE size 872.
- Signature (CS `FrameAnnotations.cpp:173-177`):
  `bool (BSBatchRenderer* this, uint32_t* currentPass /*technique*/, uint32_t* bucketIndex, void* passIndexList, uint32_t renderFlags)`.
  - Ghidra shows `void` because the tail is `id107639(...)`, the "advance to next active pass" function (`D/015.c:59563`), whose bool
    becomes the result.

What it does, per call (one technique, one bucket):
1. Looks up `*currentPass` in `renderPassMap` (`this+0x48`, mask `+0x2C`) to get `idx`. The fields are `BSBatchRenderer::renderPassMap`
   +0x20 and `renderPass` +0x08 (`CL/B/BSBatchRenderer.h`).
2. Sets bucket raster state from `*bucketIndex`, unless `renderFlags & 0x108`. Globals: `id388845` = shadowState +0x9C rasterStateCullMode
   (dirty 0x20); `id388851` = +0xB4 alphaTestEnabled (dirty 0x100); `id388849` = +0xAC alphaBlendAlphaToCoverage (dirty 0x80).
   Addresses are from `labels_v17.tsv`: RendererShadowState starts at 0x20CFC00 (id388819), and offsets come from
   `CL/R/RendererShadowState.h`.

   | bucket | cull | alpha test (also passed as `a_alphaTest`) | A2C |
   |---|---|---|---|
   | 0 | 1 (back) | off | off |
   | 1 | 1 | on | if `id414575` |
   | 2 | 0 (none, two-sided) | off | off |
   | 3 | 0 | on | if `id414575` |
   | 4 | 1 | on | off |

3. Loop: `pass = renderPass[idx]->passes[bucket]` (PassGroup is 0x30 bytes: `passes[5]`, `validPassBits` +0x28). Then
   `do { SetupAndDrawPass(pass, *currentPass, alphaTest, renderFlags); pass = pass->passGroupNext; } while (pass);`
   - `passGroupNext` = `BSRenderPass+0x30` (`CL/B/BSRenderPass.h`; Q `107642+0x294 mov rbx,[rbx+0x30]`).
4. If `autoClearPasses` (+0x6C): clears the bucket bit in `validPassBits` and sets `passes[bucket] = null`. RR §9.9 explains why skipping
   this makes the lists cyclic.
5. Ends the technique: `if (curShader) curShader->vfunc[3] RestoreTechnique(curTechnique)`. Then it zeroes the technique cache
   (`id415273` shader, `id415272` technique, `id415274` material) and resets A2C.
6. `++*bucketIndex`, then `id107639` moves on to the next bucket or technique.

### 1.2 Callers

`107642` has exactly one caller (`D/../calls.tsv`): `BSShaderAccumulator::RenderBatches` 99963 / 106609 (`D/015.c:19446`).
- Signature (RR §8.3, CS `FrameAnnotations.cpp:945`): `(BSShaderAccumulator* accum, uint32 firstPass, uint32 lastPass, uint32 renderFlags, int geometryGroup)`.
- Call offset: AE `106609+0xF9` (Q), SE `99963+0x10A` (Q).

What it does:
1. Picks the batch renderer `accum+0x130`, or `geometryGroups[group]->batchRenderer` when `group >= 0`. The groups are at
   `batchRenderer+0x70`; `GeometryGroup+0` is its batchRenderer.
2. Stores `currentFirstPass` / `currentLastPass` (+0x50 / +0x54).
3. Loops while there is a next active technique and bucket.
4. Water techniques `0x5C000058..0x5C00005B` go to `107643` instead, under accumulator flags +0x128 / +0x129.

Chain for the passes in scope:
```
RenderShadowMaps / RenderDepth  ->  Renderer::SubmitAccumulator / StartAccumulating (99789/106436, 99790/106437; RR §8.2)
  -> accumulator vslot 42/43 -> FinishAccumulatingDispatch 106581 (D/015.c:18172)
  -> handler table id414716[renderMode] (filled in 105624, D/014.c:171525-171533)
  -> 106592 (D/015.c:18998) for renderMode 0x0C-0x11
  -> RenderBatches 106609 (accum, 0x2B, 0x4000002B, flags, -1)   Utility range
     RenderBatches 106609 (accum, 0x5C000030, 0x5C00005C, flags, -1)   grass
     RenderBatches(1, 0x5C006074, flags, 1) or RenderPersistentPassList 107630, by GeometryGroup flags +0x26 bit 0   group 1 (LOD)
     RenderBatches(..., 9) or persistent list 107630   group 9 (foliage)
     106587 (D/015.c:18721)   group 4 (+0x90)
     with renderFlags & 0x100: cull none, group 15 only (+0xE8)
  -> 107642 -> SetupAndDrawPass 107644
```

### 1.3 Is there a better single point?

- **107642 itself** is the natural "whole list" point. One call covers one complete `(technique, bucket)` list, and its arguments give
  the technique, the bucket and the renderFlags.
  - You could detour it (as CS FrameAnnotations does) or call-site hook `106609+0xF9`. A wrapper there can read the head as
    `renderPass[map[*currentPass]]->passes[*bucketIndex]` before calling the original.
  - Reimplementing 107642 is not advised. It writes about ten shadow-state globals and the technique cache by hand.
- **The call-site thunk (Hook A)** needs neither. The first call per list receives the head, and the list is fully built at that point.
  Recommended.
- **Not covered by Hook A:**
  - `RenderPersistentPassList` 107630 (`D/015.c:58293`). When a GeometryGroup is flagged persistent (+0x26 bit 0), it walks its own list
    (`passGroupNext`) and calls `SetupAndDrawPass` directly, per pass, with `pass->passEnum` and alphaTest = `alphaProperty->flags` bit 9.
    It sets cull per pass from shader flag `0x1000000000` (kTwoSided).
  - CS hooks that loop's call separately (`CS/src/Features/LightLimitFix.cpp:1987-1993`: `107673+0x1EE`, `107667+0xED` and a found
    persistent-list call).
  - Whether groups 1 and 9 use the persistent path in shadow and depth renders at runtime is **unknown**. Settle it with a probe on
    107630 that counts passes per render mode.

---------------------------------------------------------------------------------------------------------------------------------

## 2. `SetupAndDrawPass` (100854 / 107644, `D/015.c:59885`), step by step

Signature: `void (BSRenderPass* pass, uint32 technique, bool alphaTest, uint32 renderFlags)` (`CL/B/BSBatchRenderer.h`).
Statics: `id415272` = current technique, `id415273` = current BSShader*, `id415274` = current material.

1. **Technique.** Runs if `technique != cur` or `pass->shader != curShader` or `technique == 0x5C006076`:
   - Calls `curShader->RestoreTechnique(cur)` (vfunc +0x18) and clears the cache.
   - Calls `ok = pass->shader->SetupTechnique(technique)` (vfunc +0x10). On false it clears the cache and **returns without drawing**.
   - Caches the technique and shader.
   - For Utility, SetupTechnique (107759) calls `BSShader::BeginTechnique` 108328 (`D/015.c:77524`), which calls `Renderer::SetVertexShader`
     77351 and `SetPixelShader` 77356. Both store the object in shadowState (+0x348 / +0x350) and call VSSetShader / PSSetShader
     **immediately**. SetVertexShader also sets dirty 0x400 (`D/010.c:10562, 10706`).
   - LiteShaders replaces those two calls (`LS/src/Hooks.cpp:282, 320`, sites `108328+0xD5/+0xEB`).
2. **Material.** Runs if `pass->shaderProperty->material` (+0x78, `CL/B/BSShaderProperty.h`) differs from `curMaterial` and is non-null:
   `shader->SetupMaterial(mat)` (vfunc +0x20).
3. `geometry->unk108 (LODMode) = pass->LODMode` (pass +0x1E; `CL/N/NiAVObject.h` +0x108).
4. **Unskinned path.** Taken when `geometry+0x130` skinInstance is null and `(geometry->flags02 (+0x109) & 8) == 0`:
   - Sets TLS +0x768 = 0x1A for the duration (RR §3 calls 0x768 a per-thread render-mode slot; L).
   - Calls `107685(pass, shader, alphaTest || id411494, renderFlags)` (`D/015.c:61378`). Unless the shader is the Sky shader (`id415143`,
     set by the BSSkyShader ctor 107398, shaderType 2):
     - if `renderFlags & 4` (kApplyAlphaProperty, `CL/B/BSShaderAccumulator.h`) and the technique is not in the water range:
       `108321(shader, geometry->alphaProperty, shaderProperty, alphaTest)`. This sets the alpha **blend mode** and `alphaTestEnabled`
       from `NiAlphaProperty::alphaFlags` (+0x30) and `shaderProperty->alpha < 1` (`D/015.c:77179`).
     - if alphaTest and alphaProperty: `108317` sets `shadowState.alphaTestRef (+0xB8) = (int)(alphaThreshold(+0x32) * shaderProperty->alpha(+0x30)) / 255`,
       dirty 0x200 (`D/015.c:77109`). This is what the Utility PS reads as `AlphaTestRefRS` (b11).
     - then tail-calls `shader->SetupGeometry(pass, renderFlags)` (vfunc +0x30).
   - Calls `107637(pass)`, the draw (§2.4).
   - Calls `shader->RestoreGeometry(pass, renderFlags)` (vfunc +0x38).
   - The `flags02 & 8` variant runs SetupGeometry first, then the alpha setup, then draws (`D/015.c:59885`, lines about +80..+95).
     Its meaning is unknown.
5. **Skinned path** (skinInstance set): vfunc +0x1B0 and a skin-specific draw. Out of scope.

### 2.4 Draw dispatch 107637 (`D/015.c:59114`)

It switches on `geometry->type` (+0x150, `CL/B/BSGeometry.h` enum).

| type | draw |
|---|---|
| **3 kTriShape** | `DrawTriShape(renderer, geometry->rendererData (+0x138), 0, triangleCount (+0x158 u16))` at `+0x19D` (Q) |
| 4 dynamic | maps and refills a dynamic VB first |
| 6 LOD multi-index | when `pass->accumulationHint == 12`, uses 77264 with a second index buffer |
| 8 subindex | loops segments, one `DrawTriShape` per segment start/count |
| 10 multistream instance | grass per-group loop (+0x648) |
| others | not covered here |

`Renderer::DrawTriShape` 77263 (`D/010.c:7827`):
1. If `shadowState.vertexDesc (+0x340) != tri->vertexDesc (+0x10)`: dirty 0x400 and store it.
2. If `topology (+0x358) != 4`: dirty 0x800 and store 4.
3. `SetDirtyStates(false)` (77386; LS detours it as 75580 / 77386). This binds the input layout (cached by `VS->vertexDesc & vertexDesc`),
   topology, render state, textures and samplers.
4. `IASetIndexBuffer(tri->indexBuffer (+8), DXGI_FORMAT_R16_UINT, 0)`.
5. `IASetVertexBuffers(0, 1, &tri->vertexBuffer (+0), stride = (vertexDesc << 2) & 0x3C, offset 0)`.
6. `DrawIndexed(triCount*3, startIndex, baseVertex 0)`. Context vtable: +0x60 DrawIndexed, +0x90 IASetVertexBuffers, +0x98 IASetIndexBuffer.

TriShape layout: `CL/N/NiSkinPartition.h` (`BSGraphics::TriShape`: vertexBuffer 00, indexBuffer 08, vertexDesc 10).

The engine's own instanced variant exists: `Renderer::DrawInstancedTriShape` 75479 / 77265 (`D/010.c:7877`; used by
`GrassOptimizations.cpp:748`). It binds slot 1 as a per-instance VB, with stride `(vertexDesc >> 2) & 0x3C`, and calls DrawIndexedInstanced
(+0xA0). Using it would need a vertexDesc with instance streams and a different input layout. Not recommended for milestone 1.

### 2.5 What can be shared for consecutive same technique + material passes

Already shared by the engine: SetupTechnique, BeginTechnique and the VS/PS bind run once per technique switch. SetupMaterial runs only
when the material pointer changes.

Per pass today:
- 107685: alpha state.
- Utility `SetupGeometry`: Map/Unmap VS b2 and, when a PS is bound, PS b2; VSSetConstantBuffers(2) / PSSetConstantBuffers(2).
- `SetDirtyStates`.
- IASetIndexBuffer, IASetVertexBuffers, DrawIndexed.
- RestoreGeometry. For plain depth/shadow this does nothing: it only restores state for GrayscaleMask (bit 20) and for
  `accumulationHint == 10` stencil. Q `107768`; RestoreMaterial 107761 is `ret`.

Interleaved materials (A B A B) also pay SetupMaterial every pass. One instanced draw replaces all of this with a single
SetupGeometry, SetDirtyStates and draw.

---------------------------------------------------------------------------------------------------------------------------------

## 3. Utility shader constants for depth and shadow-map techniques

Vtable: VTABLE_BSUtilityShader AE 255302 (`CL/RE/Offsets_VTABLE.h:7281`), at 0x141B4AB58 (Q `vt BSUtilityShader`).

| slot | function | id |
|---|---|---|
| [2] | SetupTechnique | 107759 |
| [3] | RestoreTechnique | 107757 |
| [4] | **SetupMaterial (overridden; CommonLib does not declare it)** | 107760 |
| [5] | RestoreMaterial | 107761 (`ret`) |
| [6] | SetupGeometry | 107762 |
| [7] | RestoreGeometry | 107768 |

Shader members: `+0x90` currentTechnique = `technique - 0x2B`, `+0x94` = that value `& 0x7F`.

The constant-table index to name mapping is Bottled's (`B/src/ShaderCache.cpp:1197-1232`), matched against `LS/package/Shaders/Utility.hlsl:76-95, 302-326`.
- VS: World 0 (c1), TexcoordOffset 1, EyePos 2 (c5), HighDetailRange 3, ParabolaParam 4, ShadowFadeParam 5 (c0), TreeParams 6 (c7),
  WaterParams 7 (c6).
- PS: AlphaTestRef 0 (c2), RefractionPower 1, DebugColor 2, BaseColor 3, PropertyColor 4, ShadowLightParam 8, ...
- The engine writes `cbData + constantTable[i]*4` (VS table at object +0x50, PS table at +0x40).

### 3.1 SetupTechnique 107759 (PerTechnique b0)

- **No pixel shader** for plain depth and shadow. `skipPixel` is true when:
  - `(desc & 0x20004000) == 0x4000` (shadowmap, not OpaqueEffect) or `(desc & 0x1E02000) == 0x2000` (depth, not shadowmask),
  - **and** not ALPHA_TEST (bit 7), not `(desc & 0x14000) == 0x10000` (AdditionalAlphaMask), and not `(desc & 0x14000) == 0x14000` (PB).
  - Source: `D/015.c:64415`, first lines.
- VS b0:
  - LodLandscape: HighDetailRange.
  - Shadowmap (`(desc & 0x20004000) == 0x4000`) with bit 16 (PB): ParabolaParam = `(1/id391879, id391880)`. This is per technique, i.e.
    per light and hemisphere, set before the render.
- PS b0 (shadowmask and DebugShadowSplit only): not in scope.
- Shadowmap techniques also force alpha blend mode 0 (`id388848` = +0xA8).

### 3.2 SetupGeometry 107762 (PerGeometry b2), `D/015.c:64844`

It maps VS b2 (and PS b2 when a PS is bound) with WRITE_DISCARD, so **only the fields written below are valid**.

For non-skinned (`desc & 4 == 0`):
- **VS World (c1-c4)** = `D3DXMatrixTranspose(M)` (109814).
  - `M` comes from `106462(&M, &geometry->world)` (`D/015.c:13427`): rows = `world.rotate * world.scale`; translation =
    `world.translate - shadowState.posAdjust` (`id388909..11` = +0x35C, `CL/R/RendererShadowState.h`). So World is **camera-relative**.
  - Exception: when `geometry->AsParticlesGeom()` (vfunc +0x80, `CL/N/NiObject.h` slot 0x10) is non-null, the origin moves to the model
    bound centre. Particles are not in scope.

The block below is skipped entirely for plain RENDER_SHADOWMAP (`(desc & 0x20004000) == 0x4000`). For RENDER_DEPTH it writes only for
GrayscaleMask (bit 20), LodLandscape (identity), RenderNormal, DepthWriteDecals (bit 17) and DebugColor (bit 19). None of those apply to
plain depth.

- **VS TreeParams (c7)**, only if TREE_ANIM (bit 26). `fadeNode = shaderProperty->fadeNode` (+0x60), then
  `leaf = fadeNode->AsLeafAnimNode()` (vfunc +0x1F8 = slot 0x3F, `CL/B/BSFadeNode.h:61`):
  - `x = leaf->runningTime(+0x164) * 6`
  - `y = *(float*)(id390951 + 0x304)`. The address is 0x1420D6BB4 = id391063. Its name is unknown, and it lies outside
    `BSShaderManager::State`, which is 0x148 bytes.
  - `z = clamp((1 - (sqrt(leaf->sqrDistanceToCamera(+0x158)) - leafAnimDampenDistStartSPU) / (EndSPU - StartSPU)) * leaf->leafAmplitudeRefr(+0x15C), 0, leafAmplitudeRefr)`.
    StartSPU / EndSPU are `BSShaderManager::State` +0xA0 / +0xA4 (`CL/B/BSShaderManager.h:172-173`).
  - `w = leaf->leafFrequency(+0x160)`. Fields are from `CL/B/BSLeafAnimNode.h:32-35`.
  - With no leaf node, or `fadeNode == id414561`: `x = z = 0`, `w = 1`.
  - **Per instance**: running time, camera distance and amplitude are per reference.
- **PS** (only when a PS is bound and the pass is alpha-tested, AdditionalAlphaMask or alphaProperty-blended):
  - `AlphaTestRef.x` (c2.x):
    - `alphaThreshold/255 + 0.0039215` when alphaProperty blending (flags bit 0) is off (extra +1/255 when threshold == 4);
    - `0.99607` (0x3F7EFEFF) when blending is on;
    - from effect data when GrayscaleMask.
  - `AlphaTestRef.w` (c2.w), only for `(desc & 0x14000) == 0x10000` (AdditionalAlphaMask, depth): `fadeNode->currentFade(+0x130) * shaderProperty->alpha`,
    or `shaderProperty+0x108` when shader flags `0x4000` or `0x400000000000` are set; times `fadeNode+0x14C` when `pass->LODMode.singleLevel`.
    `currentFade` is from `CL/B/BSFadeNode.h:23`.
  - `PropertyColor` (c1), only for OpaqueEffect (bit 29).
- **Not written** for depth and shadow-map techniques: `ShadowFadeParam` (c0, shadowmask branch only), `EyePos` (RenderNormal only),
  `WaterParams` (stencil branch only).
- Afterwards: Unmap, then `VSSetConstantBuffers(2,1)` / `PSSetConstantBuffers(2,1)`.

### 3.3 SetupMaterial 107760 (PerMaterial b1) and the alpha-test texture, `D/015.c:64695`

These are per material, so they are shared by a key that includes the material pointer.
- If Texture (bit 1) and `desc & 0x2040280` (AlphaTest, RenderNormal, DebugShadowSplit, RenderBaseTexture):
  **VS b1 TexcoordOffset** = `material->texCoordOffset[cur]` / scale (`id391006` = State::textureTransformCurrentBuffer).
- If `desc & 0x2040080`: **PS t0 = base texture**. It is written to `shadowState.PSTexture[0]` (`id388885` = +0x140, dirty bit 1 in
  `PSResourceModifiedBits`), with address mode slot 0 (+0xBC) and filter mode 3. SetDirtyStates binds it.
  - `material->GetType()` (vfunc +0x38, slot 7) == 2 Lighting: `diffuseTexture` (+0x48, `CL/B/BSLightingShaderMaterialBase.h:49`) and
    clamp mode `+0x70`.
  - Type 1 Effect: `sourceTexture` (+0x58), clamp mode `effectClampMode` (+0x80) (`CL/B/BSEffectShaderMaterial.h`).
  - OpaqueEffect also binds PS t7 (grayscale) and PS b1 BaseColor.
- HLSL use: depth and shadowmap alpha test samples t0 at `TexCoord1.zw` (`Utility.hlsl:230-236, 419-421`). Discards:
  - depth: `AlphaTestRef.x` (PS b2), `Utility.hlsl:458-460`, **and** `AlphaTestRefRS` (b11), `:688-697`;
  - shadowmap: `AlphaTestRefRS` only.

### 3.4 Per-instance values vs group key (milestone 1)

**Per instance** (instance buffer):
1. `World` 3x4, camera-relative (§3.2). Compute it with the same math as 106462, using the current `shadowState.posAdjust` at draw time.
2. `TreeParams` float4 for TREE_ANIM. Compute it as in §3.2. Alternatively, read the leader-style values per member by replicating the
   formula with the globals above.
   - LiteShaders' own `TREE_WIND_VS` path (`Utility.hlsl:144-148`) derives everything from `World` plus `SV_VertexID`, so it needs nothing extra.

**Key: must be equal inside a group.** These are uploaded once by the leader's normal setup:
- `geometry->rendererData` (TriShape: VB, IB, vertexDesc, triangleCount).
- `shaderProperty->material` (TexcoordOffset, t0, sampler modes).
- `alphaProperty` `alphaFlags` + `alphaThreshold`. These drive AlphaTestRef.x, the blend mode and alphaTestEnabled when
  `renderFlags & 4`, and they feed b11.
- `shaderProperty->alpha` (b11 ref = threshold × alpha; blend decision in 108321). It differs while a reference fades in.
- `pass->LODMode`, written to `geometry+0x108`. It feeds `AlphaTestRef.w`.
- `pass->accumulationHint`: 10 changes stencil, 12 changes the draw.
- Technique, bucket, depth target and slice are implicit: same list.

**Exclude from milestone 1 or extend later:**
- AdditionalAlphaMask (`(desc & 0x14000) == 0x10000`): `AlphaTestRef.w` = fade is per instance.
- OpaqueEffect (bit 29), GrayscaleMask (bit 20), DepthWriteDecals (bit 17), LodLandscape (bit 8), shadowmask bits 21-24, Skinned (bit 2),
  RenderNormal* (bits 9-12).
- RENDER_SHADOWMAP_PB (bit 16 with bit 14): it uses `ParabolaParam` (shared) and is otherwise fine, but keep it for a later step.

---------------------------------------------------------------------------------------------------------------------------------

## 4. Shadow paths and the depth prepass: same loop, same call site

- **Directional (sun) cascades.** Path: `BSShadowDirectionalLight` vslot 10 (`RenderShadowmaps`, 108489, `D/015.c:81255`)
  → per cascade `107604` (`D/015.c:57623`) → `Renderer::SubmitAccumulator(camera, accum, flags | 0x400)`.
  - The cascade's `+0x54` is the depth-stencil target, `+0x58` the slice.
  - 108489 runs the cascades twice when `id391108 == 2`, with target 3, then target 2. Data slot 4 is used for an extra set when
    `+0x558` is set.
- **Local lights.** `BSShadowFrustumLight` vslot 10 = 108616 (spot) and `BSShadowParabolicLight` vslot 10 = 108627 (omni) also call
  `107604` (`calls.tsv`; vtables via Q `vt`).
  - CS hooks vslot 0xA on all three classes (`CS/src/FrameAnnotations.cpp:930-936`).
  - LS LLF local shadows hooks `AccumulateShadowLights` 107137, `RenderFirstPersonView`, `UpdateCamera` and the
    `Main::Render → RenderShadowMaps` call site (`LS/src/Features/LightLimitFixLocalShadows.cpp:1145-1170`). It changes which lights render,
    not how they draw.
- **Depth prepass.** `Main::RenderDepth` 107139 (`D/015.c:35237`) calls `Renderer::StartAccumulating(camera, id415008, 0x21)`.
  - `id415008` has `renderMode = 0x0C`, set in 36545 (`D/006.c:59802`). CommonLib names 0x0C `kShadowMask`, but this is the depth-prepass
    accumulator.
  - `0x21` = kUseJitter | kDepthPrepass (`CL/B/BSShaderAccumulator.h`).
- **Render-mode stores found:**

  | renderMode | where |
  |---|---|
  | 0x0D | 108618 (BSShadowFrustumLight code region) |
  | 0x0E | 107603 (BSShadowLight region; caller 107137) |
  | 0x0F | 108622, twice (parabolic, two hemispheres) |
  | 0x10 | `id415010`, in 36545 |

  - Lines: `D/015.c:86455, 57607, 86619, 86694`. The owners of 108618 and 108622 are inferred from address adjacency to those vtables' functions (L).
  - **All of 0x0C-0x11 dispatch to 106592.** The table is at `id414716` with slots 414728-414733 (`D/014.c:171525-171530`);
    106581 indexes it by `accum+0x150` (`D/015.c:18172`). This matches RR §8.2 for SE (99947).
- So directional cascades, spot and omni shadow maps, and the depth prepass all reach `106592 → 106609 → 107642+0x28F`. The same hook
  sees them all.
  - Tell them apart by `shadowState.depthStencil` (kMAIN vs kSHADOWMAPS etc.; InstancingProbe already does this), by the technique
    bits (`desc & 0x2000` depth, `& 0x4000` shadowmap, `& 0x10000` PB with shadowmap), or by the accumulator's `renderMode`.
  - The accumulator pointer is not passed down to the call site. `BSShaderAccumulator::GetCurrentAccumulator` is set by 106609's first
    call (`SetCurrentAccumulator`).
  - 106592 with `(flags & 0x22) == 0x20` (the depth prepass) wraps its draws in `107125` / `107126`. Their purpose is unknown.
- RR §9.1 runtime: 3 sun cascades per frame, each drawing the Utility range plus groups 9 and 4.

---------------------------------------------------------------------------------------------------------------------------------

## 5. Prior art

### 5.1 LiteShaders Grass Optimizations (`LS/src/Features/GrassOptimizations.cpp`, `docs/GRASS_OPT_PORT.md`)

- **Intercept.** It byte-patches the per-group draw loop of the draw dispatch at `107637+0x648`: `mov rdx,r14; call thunk; jmp +0x73A`.
  The original bytes are checked and kept.
  - `SyncDrawPatch` swaps the patched and original bytes at Present, so the patch is live only while the feature is active
    (`:419-466`, doc `:63-75`).
  - It also hooks `BSGrassShader` SetupGeometry and SetupMaterial (slots 6 and 4, `:341-382, 442-443`).
  - SetupGeometry decides per pass: optimized bucket, covered (draw nothing) or native (`:604-626`).
- **State consistency** (`DrawBucket`, `:650-726`). This is the template for Hook B:
  - it writes `shadowState.topology` and `shadowState.vertexDesc` with their dirty bits;
  - calls the engine `SetDirtyStates(0)` through RelocationID(75580, 77386), so every LS SetDirtyStates consumer runs;
  - batches PS texture binds by clearing `PSResourceModifiedBits` and binding them itself;
  - binds its own VB/IB and per-bucket constant windows (`ctx1->VSSetConstantBuffers1(slot, 1, &cb, &first, &num)`) and VS SRVs t2-t5;
  - issues `DrawIndexedInstancedIndirect`.
  - It never touches the engine's VS object. The replica VS bound by Hooks.cpp already has the GRASS_OPTIMIZATIONS path.
- **Fallback.**
  - When the replica is not bound (`Hooks::ReplacedTechnique()` false), no cull is current, or the bucket is not ready, the bucket draws
    nothing and the native shapes draw as vanilla (`:390-396, 728-760`, which calls engine `DrawInstancedTriShape` 77265).
  - The feature throws at install on any site mismatch, which disables it (`:426-432`).
- **Reusable as is:**
  - the dirty-flag and SetDirtyStates sequence;
  - the `VSSetConstantBuffers1` window for per-draw instance data;
  - the "only when `Hooks::ReplacedTechnique()`" gate;
  - E8 and byte checks before writing, logged with `hook site … ABORTED`;
  - the Present-time patch toggle, if Hook B should be inert while the feature is off.

### 5.2 Bottled
- No static-mesh instancing or batching of engine passes. `DrawIndexedInstanced` appears only in FurShells, GrassOptimizations,
  VolumetricClouds and ProceduralLightning. Grep: `B/src/**`.
- **FurShells** (`B/src/Features/FurShells.cpp:782-860, 985-994`) is the closest pattern:
  - hooks the same call site `RelocationID(100852,107642)+Relocate(0x29E,0x28F)` to remember the current pass;
  - arms in `BSLightingShader::SetupGeometry` (after the original);
  - disarms in `RestoreGeometry`;
  - detours `ID3D11DeviceContext::DrawIndexed` (vfunc 12) to turn the engine's draw into `DrawIndexedInstanced` with its own VS/PS, then
    restores VS/PS.
  - It also **replays** passes later by calling the saved `RenderPassImmediately::func(pass, technique, alphaTest, flags)` outside the
    loop (`RenderDeferredShells`). This shows SetupAndDrawPass is safe to call standalone: its technique cache handles the switch.

### 5.3 Community Shaders / skyrim_re
- CS has no engine-pass instancing. Its relevant pieces:
  - the 107642 signature (`FrameAnnotations.cpp:173`);
  - InteriorSun: the same call site, which changes cull mode per pass (`InteriorSun.cpp:56, 145`);
  - LLF: the other SetupAndDrawPass loops (`LightLimitFix.cpp:1987-1993`).
- skyrim_re notes:
  - RR §4: SetupAndDrawPass is the per-draw choke point, with 12+ callers.
  - RR §9.3: groups 1, 9 and 4 are drawn in shadows and depth; group 9 is foliage.
  - `RENDER_WICKED.md:412`: Wicked merges consecutive same-mesh batches into one `DrawIndexedInstanced`.
  - `RENDER_VANILLA.md:323-352`: vanilla instancing exists only for distant trees and grass.

---------------------------------------------------------------------------------------------------------------------------------

## 6. LiteShaders hooks on this path (what instancing must chain with)

| Hook | Where | Instancing must |
|---|---|---|
| TerrainBlending `RenderPassImmediately` call site | `TerrainBlending.cpp:91-95`, logic `:178-208` | Stay outer (install after it). Never absorb `kMultiTextureLandscape` passes. In the depth prepass it draws near terrain twice and toggles DSV and VS in `OnDraw`. In the main world it holds terrain passes back. Every non-grouped pass and every group leader must go through `func`. |
| TerrainBlending `Main::Render → RenderDepth` call site | `36559+0x3B3`, `:90, 146-176` | Its `renderDepth` window equals the depth prepass. Do not instance terrain in it. |
| InstancingProbe | same call site, installed last (`Hooks.cpp:723`, `InstancingProbe.cpp:113-129`) | Merge with the instancing hook or keep it outermost. It must record passes before grouping, or it counts skipped members as missing. |
| `BSShader::BeginTechnique` detour | 101341 / 108328, `Hooks.cpp:211, 688` | Read `g_lookupVertex` / `g_skipPixel` (they are file-static; expose them). The instanced VS must be the replica for that lookup plus `INSTANCED`. If `BeginTechnique` returned false, the leader draws nothing: disarm. |
| `BeginTechnique → SetVertexShader / SetPixelShader` call sites | `108328+0xD5/+0xEB`, `Hooks.cpp:282-355` | They bind the replica D3D VS while `ss.currentVertexShader` keeps the engine object. Restore the D3D VS you found (VSGetShader) after the instanced draw. Do not write `currentVertexShader`. Only `g_replaced` techniques are eligible (`Hooks::ReplacedTechnique()`). |
| `SetDirtyStates` detour | 75580 / 77386, `Hooks.cpp:432-452` | Call the engine address once per instanced draw, never D3D-only. ReverseZ::BeforeDraw (depth state), SharedData::OnDraw, ShadowCapture::OnDraw (sun cascades on the shadowmask draw), TerrainBlending::OnDraw and DebugQuery run there. |
| Context Map / Unmap vfunc detours | `Hooks.cpp:142-163, 179-180` | Pass-through bookkeeping, harmless for an extra dynamic buffer. |
| SetupGeometry vfunc hooks | Hooks.cpp (Lighting, Sky slot 6, `:693-697`); LightLimitFix (Lighting, Effect, Water slot 6, `LightLimitFix.cpp:930-932`); LinearLighting (Lighting, Effect, Particle, Water, `LinearLighting.cpp:729-735`); GrassOptimizations (Grass slots 4/6); GrassCollision (Grass slot 2) | **None hook BSUtilityShader**, so the milestone-1 path has no SetupGeometry chain to respect. A future Lighting-shader instancing step would. |
| GrassOptimizations draw-loop patch | `107637+0x648` | Different case of the same function. Hook B (`+0x19D`) does not overlap. Install order does not matter. |
| Skylighting own Utility depth passes | `Skylighting.cpp:629-640` (RENDER_DEPTH + Vc / AlphaTest / LodObject / TreeAnim) | They may pass the same call site with another depth target. Gate by target, or let them instance too. |

---------------------------------------------------------------------------------------------------------------------------------

## 7. Risks and filters

- **Eligibility filter**, all must hold:
  - `pass->shader->shaderType == Utility (8)`;
  - `desc = technique - 0x2B` has bit 13 or 14 set, and none of bits 2, 8, 9-12, 16 (unless milestone 2), 17, 20-24 or 29;
  - `geometry->type == kTriShape (3)`;
  - `skinInstance == null`;
  - `(geometry->flags02 & 8) == 0`;
  - `accumulationHint` is not 10 or 12;
  - no `kMultiTextureLandscape`;
  - `Hooks::ReplacedTechnique()` (the replica VS is bound);
  - an instanced VS is ready.
- **TREE_ANIM**: per-instance TreeParams (§3.2). One global (id391063, `BSShaderManager+0x304`) is unnamed. It is uniform per frame, so
  reading it once is enough; its meaning is unknown.
- **LOD fade and dithering**: `AdditionalAlphaMask` depth passes carry per-instance fade in `AlphaTestRef.w`. Fading references also
  change `shaderProperty->alpha`, which feeds b11 and the blend mode. The key covers the latter; exclude the former.
- **Per-instance alpha test ref**: covered by the key (threshold + property alpha). Expect groups to split while things fade.
- **Skinned, BSDynamicTriShape, BSSubIndexTriShape (segments), LOD multi-index (`accumulationHint` 12), particles**: excluded by type and
  skin checks. Each takes a different branch in 107644 or 107637 (§2).
- **Multi-index and partitions**: kTriShape draws the whole index buffer from 0 (`startIndex 0`, `triangleCount*3`), so one group is one
  full-mesh draw. Subindex meshes draw several segments and are excluded.
- **Mirrored transforms**: cull mode is per bucket (list), not per instance. A negative-scale instance would need flipped winding. This is
  the same as vanilla, which also does not flip per pass in this loop. Unknown whether Skyrim content has negative world scale on statics.
- **Persistent pass lists (107630)** bypass Hook A (§1.3). They are not a correctness risk, only lost coverage.
- **Technique setup failure**: if `SetupTechnique` returns false (LS returns false for some missing replicas, `Hooks.cpp:250-269`), the
  leader returns before drawing. Disarm after `func` returns, whatever happened.
- **Instance-count limit**: a cbuffer window holds 4096 float4. At 4 float4 per instance (World 3 + TreeParams 1) that is 1024 instances
  per draw; split larger groups.
- **Reverse-Z / OFFSET_DEPTH**: ReverseZ adjusts state in SetDirtyStates, so it is covered if the engine SetDirtyStates is called. The
  instanced VS must also honour `FrameBuffer::ToNativeDepth` and other ReverseZ defines: compile it with the same define set as the replica.
- **Early-z order**: grouped draws lose front-to-back order inside the list. This costs performance only.
- **Probe overestimate**: the probe groups across lists and geometry groups. Measure list-local groups first (§0).

---------------------------------------------------------------------------------------------------------------------------------

## 8. Still unknown, and what would settle it

| Question | How to settle |
|---|---|
| Do groups 1 and 9 go through 107630 (persistent) in depth and shadow renders? | Runtime counter on 107630 by renderMode / depth target. |
| `geometry->flags02 & 8` meaning; `id411494`, `id414575`, `id391063` names | Decompile their writers (`q.py xr`). |
| SE offsets for Hook B (SE twin of 107637 and its DrawTriShape call) | `CR_TARGET=se q.py d <SE id of 107637>`. Not needed while the feature is AE-only. |
| Purpose of 107125 / 107126 in the depth prepass | Decompile both. |
| renderFlags values in shadow renders (whether bit 2 `kApplyAlphaProperty` is set) | Log `a_renderFlags` per target in the probe. |
