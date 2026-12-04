// ER Reflections entry point for the RenderWorld -> BlendedDecals call site (owned by ScreenSpaceGI's hook): runs
// before the ER fog composite so the fog covers the reflections too. See ERReflections.cpp.
#pragma once

#include "D3D.h"

void ERReflections_AfterOpaque();

// Material-aware mode (0.18.0, user decision "SSR option B"): with deferred + Dynamic Cubemaps the trace runs before
// the composite (Deferred.cpp, Bottled's DrawSSR position) on the pixels the composite reflects, and the composite lerps
// its cube toward it (LS_ER_REFLECTIONS, t29). The classic pass then skips those pixels, so nothing is reflected twice.
bool                      ERReflections_CompositeWanted();  // the composite should be built with LS_ER_REFLECTIONS
ID3D11ShaderResourceView* ERReflections_Trace(const D3D::Target& a_main, ID3D11ShaderResourceView* a_depth, ID3D11ShaderResourceView* a_normalRoughness,
	ID3D11ShaderResourceView* a_reflectance, ID3D11ShaderResourceView* a_masks2);  // null = not traced (composite keeps the cube)
