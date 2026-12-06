// Hybrid deferred main path (DECISIONS 62): port of Bottled Shaders' Deferred (bottled-shaders src/Deferred.cpp/.h,
// GPL-3.0). Between the main world's first opaque batch and its blended decals the replaced Lighting / Effect /
// DistantTree pixel shaders run their DEFERRED variants: they write the lit diffuse (no specular, no fog) to kMAIN
// and a G-buffer (normal + roughness, albedo, specular, reflectance, masks) to engine render-target slots that vanilla
// leaves unused. A compute composite (DeferredCompositeCS.hlsl) then adds the specular and rewrites the vanilla normal
// target. Off = the forward path, unchanged. Runtime switch (no restart): the menu's "Enabled" box of this feature.
// Engine plumbing is Bottled's: the RT slot swap, the blend-state table override, the composite after the decals, the
// UAV flag on kMAIN / normals / motion vectors at render-target creation (Bottled Hooks.cpp CreateRenderTarget_*).
#pragma once

namespace Deferred
{
	// Pixel-descriptor bits of the deferred variants (Bottled ShaderCache.h LightingShaderFlags::Deferred,
	// EffectShaderFlags::Deferred, DistantTreeShaderFlags::Deferred). LiteShaders lookup only: never sent to the engine.
	inline constexpr std::uint32_t kLightingBit = 1u << 4;
	inline constexpr std::uint32_t kEffectBit = 1u << 27;
	inline constexpr std::uint32_t kDistantTreeBit = 1u << 8;

	// the deferred bit of a class (Bottled State::ModifyShaderLookup marks these three), 0 when the class has none
	std::uint32_t PixelBit(RE::BSShader::Type a_type);

	bool Enabled();  // switch on, hooks verified, not failed (the precompile queues deferred variants)
	bool InPass();   // between Start and End: BeginTechnique adds PixelBit to the lookup (Bottled deferredPass)
	// ER GI Volume (0.33.0): this frame's deferred pass runs and its composite carries LS_ER_GI, so the composite adds the
	// bounce for deferred pixels and the PS skip it (ERGIVolume.cpp PushParams, LiteParams GIParams.w bit 4). Valid
	// after Start (Hooks.cpp calls Start before Feature::PrepassAll).
	bool CompositeAppliesGI();

	// Hooks.cpp Main_RenderWorld_Start, once per main world pass, around Feature::PrepassAll (Bottled StartDeferred:
	// slot swap, then PrepassPasses, then OverrideBlendStates)
	void Start();
	void OverrideBlendStates();
	// ScreenSpaceGI.cpp RenderWorld -> BlendedDecals, right after the decals (Bottled Main_RenderWorld_BlendedDecals ->
	// EndDeferred -> DeferredPasses)
	void End();
	// Hooks.cpp Main_RenderWorld return: restores the engine state if End never ran (safety net, no composite)
	void Abort();

	// ScreenSpaceGI.cpp: the BlendedDecals call site verified and hooked (End is reachable). Deferred never starts without it.
	void SetEndHookInstalled();

	// Present, render thread: kWATER_1 / kWATER_2 (water TAA history) as RGBA16F, as Bottled Deferred::SetupResources does
	// for its water shaders ("alpha stores premultiplied coverage for ISWaterBlend"); vanilla R10G10B10A2 keeps 2 alpha
	// bits, so water coverage leaks over geometry. Remade when kMAIN changes size.
	void EnsureWaterTargets();

	// true while kWATER_1 / kWATER_2 are our RGBA16F history (premultiplied coverage in alpha): the ISWaterBlend replica
	// (ImageSpaceShaders) and the history clear below run only then
	bool WaterHistoryOurs();

	// review FX-1(a), Bottled WaterBlendHistory (Hooks.cpp:365-385): BSImagespaceShaderISWaterBlend Render (vtable 3,
	// slot 1) clears the history target first; the replica discards non-water pixels, which would keep stale coverage
	void InstallWaterBlendHook();
}
