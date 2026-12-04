// Fully deferred lights, phases 1 (sun) and 2 (point / spot lights): the screen-space light pass on top of the hybrid
// deferred path (docs/ER_DEFERRED_LIGHTING_RESEARCH.md, NOTES-dlight.md). src/Deferred.cpp drives it:
//   Start     -> BeginFrame: b13 LiteParams.DeferredLights for this frame's Lighting PS and the pass (0 = forward, as before)
//   EnsureTargets -> WideMasks2: MASKS2 becomes RGBA16_UNORM while a phase is on (its .z carries the deferred-lit weight);
//                    GBufferUAVs: ALBEDO / REFLECTANCE / MASKS2 get UAVs while "Include True PBR" is on (NOTES-dlight-pbr.md)
//   ShadersReady  -> CompositeWanted: the composite's LS_DEFERRED_LIGHTS variant (adds the pass's specular at t28)
//   Composite -> Dispatch (after the final depth copy, before SSGI / SSS / the composite), SpecularSRV, DebugOut (after it)
#pragma once

#include "D3D.h"

namespace DeferredLights
{
	struct Inputs
	{
		D3D::Target               main;         // kMAIN (UAV, read-modify-write)
		ID3D11ShaderResourceView* depth;        // forward-convention depth (D3D::DepthSRV)
		ID3D11ShaderResourceView* albedo;       // G-buffer ALBEDO
		ID3D11ShaderResourceView* normalRoughness;
		ID3D11ShaderResourceView* reflectance;
		ID3D11ShaderResourceView* masks2;
		ID3D11ShaderResourceView* specular;     // G-buffer SPECULAR (debug payloads)
		ID3D11ShaderResourceView* shadowMask;   // engine kSHADOW_MASK
	};

	bool WideMasks2();       // a phase is switched on (feature enabled, not failed)
	bool GBufferUAVs();      // "Include True PBR" usable: ALBEDO / REFLECTANCE / MASKS2 are made with UAVs (the pass rewrites them)
	bool CompositeWanted();  // same condition: the composite reads t28 and zeroes REFLECTANCE on deferred-lit pixels
	// a_deferredActive: this frame's opaque pass runs deferred; a_floatDepth: the composite's depth-view variant
	void BeginFrame(bool a_deferredActive, bool a_floatDepth);
	void Dispatch(const Inputs& a_in);
	ID3D11ShaderResourceView* SpecularSRV();  // null when the pass did not run this frame (the composite then adds 0)
	void DebugOut(const D3D::Target& a_main);
}
