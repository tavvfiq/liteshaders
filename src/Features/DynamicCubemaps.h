// Dynamic Cubemaps entry points (DynamicCubemaps.cpp, port of Bottled src/Features/DynamicCubemaps.cpp).
#pragma once

namespace DynamicCubemaps
{
	// enabled and not failed: the replaced shaders and the deferred composite are built with DYNAMIC_CUBEMAPS
	bool Active();

	// Bottled DeferredPasses -> dynamicCubemaps.UpdateCubemap() (one step of the capture / infer / filter state machine)
	// then PostDeferred (PS t30 / t31). Deferred.cpp calls it before the composite dispatch; the BlendedDecals call site
	// calls it after Deferred::End for the forward path. Once per frame (the second call is a no-op).
	void Update();

	// deferred composite inputs (Bottled DeferredPasses t6 / t7): R11G11B10 env / env-reflections cubemaps, null until made
	ID3D11ShaderResourceView* EnvSRV();
	ID3D11ShaderResourceView* EnvReflectionsSRV();
}
