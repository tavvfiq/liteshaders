// Reverse-Z depth buffer (port of Bottled Shaders src/Features/ReverseZ.cpp, GPL-3.0; see docs/REVERSEZ_PORT.md).
// The main depth targets become D32_FLOAT_S8X24 and the world camera projection is reversed (near = 1, far = 0), so
// float precision is spread over the whole view distance and distant LOD stops z-fighting.
//
// Who sees which convention:
//   - replaced forward shaders (ShaderCache, compiled with REVERSE_Z): the native reversed depth and PerFrame b12;
//   - everything else (vanilla ImageSpace / engine compute, LiteShaders' own post and compute passes): a forward
//     "mirror" of each depth target (1 - depth, R32_FLOAT, refreshed on demand) and a standardized PerFrame copy, so
//     they keep working unchanged. Engine draws are switched per draw (BeforeDraw, from SetDirtyStates); LiteShaders'
//     own passes ask for ForwardDepth / ForwardPerFrame explicitly.
// Boot-latched: the Settings.json value at startup decides; changing it needs a restart.
#pragma once

namespace ReverseZ
{
	// kPostPostLoad, after the shader-replacement hooks: latches the setting and installs the engine hooks.
	void Install(bool a_shaderHooks);

	// true once the depth targets were converted (the whole reversed chain is live)
	bool Active();

	// a_type must be replaced (and its replica compiled with REVERSE_Z) while Active
	bool RequiresClass(RE::BSShader::Type a_type);

	// render thread, after the engine flushed its state for a draw/dispatch (SetDirtyStates).
	// a_aware: the technique uses LiteShaders' replica VS+PS. a_imageSpace: the technique is an ImageSpace one.
	void BeforeDraw(bool a_compute, bool a_aware, bool a_imageSpace);

	// DebugQuery: the depth setup of the draw about to run; a_firstPersonRange = viewport range [0, < 1]
	std::string DrawState(bool& a_firstPersonRange);
	// DebugQuery: "depth <engine index> native|mirror" when a_view is a converted depth target's view, else empty
	std::string DescribeSRV(ID3D11ShaderResourceView* a_view);
	// true when a_view is a converted engine depth target's own (reversed) view while Reverse-Z is active; false for
	// mirrors, unknown views and when inactive (review LIGHT-4: identity, never the format)
	bool IsReversedView(ID3D11ShaderResourceView* a_view);
	// init stopped after the depth targets were converted (Hooks CORE-2 bail): no per-draw fix-up will run, so step back
	// to the standard convention on the float targets
	void Abandon(std::string_view a_reason);

	// LiteShaders' own passes: forward-convention view of an engine depth SRV (the SRV itself when inactive or unknown)
	ID3D11ShaderResourceView* ForwardDepth(ID3D11ShaderResourceView* a_engineDepth);
	// forward-convention PerFrame buffer to bind at b12 instead of a_enginePerFrame (itself when inactive)
	ID3D11Buffer* ForwardPerFrame(ID3D11Buffer* a_enginePerFrame);

	// engine PerFrame Unmap (render thread, before the engine's Unmap): fixes a standard projection uploaded for a
	// reversed pass (in place) and refreshes the standardized copy
	void OnPerFrameUnmap(void* a_mapped);
	// turns a PerFrame copy (45 float4) into the forward convention; no-op when its projection is not reversed
	void Standardize(void* a_perFrame);

	// BSSkyShader / BSEffectShader sky objects: drop the engine's sky depth bias under a reversed projection
	void ClearSkyDepthBias();
}
