// ScreenSpaceGI entry points for the deferred composite (Deferred.cpp). Bottled order (bottled-shaders a4085e248^
// src/Deferred.cpp DeferredPasses: ssgi.DrawSSGI() after the slot restore and depth copy, then the composite reads
// ssgi.GetOutputTextures()): the SSGI passes run on the diffuse-only kMAIN before the composite adds specular, and the
// composite applies AO + IL (DeferredCompositeCS.hlsl LS_SSGI). The forward apply (patch 30) is off while deferred runs.
#pragma once

namespace ScreenSpaceGI_Deferred
{
	// feature on, not failed, ER AO off: the composite is built with LS_SSGI (Bottled: composite SSGI define = feature loaded)
	bool CompositeWanted();

	// Bottled DeferredPasses -> ssgi.DrawSSGI(): runs the SSGI passes now with the G-buffer normal-roughness target as the
	// normal input (Bottled NORMALROUGHNESS). Returns AO, IL Y (SH), IL CoCg, all null when SSGI did not run this frame.
	std::array<ID3D11ShaderResourceView*, 3> Draw(ID3D11ShaderResourceView* a_normalRoughness);
}
