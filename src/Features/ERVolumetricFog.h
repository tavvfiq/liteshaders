// ER Volumetric Fog entry point for the RenderWorld -> BlendedDecals call site (owned by ScreenSpaceGI's hook):
// runs the fog passes and composites kMAIN after the opaque world, before water / alpha / effects.
#pragma once

void ERVolumetricFog_AfterOpaque();
// the fog composited this frame or the last one: ER Atmosphere stands down (both would haze the scene)
bool ERVolumetricFog_Running();
// the replica ISSAOComposite (reads b13 ERFogVanilla) is about to draw: render thread
void ERVolumetricFog_BeforeFogComposite();
