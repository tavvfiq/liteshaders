// Linear Lighting: lights the scene in linear space (port of Community Shaders Features/LinearLighting).
// The replica shaders already contain the linear paths behind ENABLE_LL; this side decides when it is on,
// uploads its b6 settings, and converts the engine's sRGB colours to linear where the engine has already
// multiplied them by linear scalars (fade, dimmer, intensity), which a shader cannot undo.
#pragma once

namespace LinearLighting
{
	// true while replaced shaders are compiled with ENABLE_LL (changes only at a frame boundary)
	bool Active();

	// sRGB -> working (linear) colour when Active, unchanged otherwise
	RE::NiColor ToWorking(RE::NiColor a_srgb);
	void        ToWorking(float* a_rgb3);

	// light colour in working space (diffuse, or the directional light's effect colour)
	RE::NiColor LightColor(const RE::NiLight* a_light, bool a_effect = false);

	// ImageSpace HDR sunlight scale; CS multiplies the directional light by it
	float SunlightScale();

	// emissive colour multiplier while Active, 1 otherwise (CS IsLinearLightingActive ? emitColorMult : 1)
	float EmitColorMult();

	// Present (between frames): apply a pending on/off switch (recompiles the shader cache)
	void FrameBoundary(bool a_shaderHooks);

	// engine upload-site and SetupGeometry hooks; after Hooks installed its own SetupGeometry hooks
	void InstallHooks();
}
