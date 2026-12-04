// Engine hook installation. Sites are the same ones Community Shaders uses (Hooks.cpp / Deferred.h
// there), with Address Library IDs for SE 1.5.97 and AE 1.6.x.
#pragma once

namespace Hooks
{
	void Install();  // kPostPostLoad: before the renderer initializes

	// Render-thread state of the technique being set up (valid between BeginTechnique and its draws)
	bool          ReplacedTechnique();  // this technique runs LiteShaders replica VS+PS (not vanilla)
	std::uint32_t PixelDescriptor();    // engine pixel descriptor passed to BeginTechnique
	bool          PBRTechniqueActive(); // the engine's current PS is a True PBR object (Features/TruePBR.cpp)
	bool          GrassPBRTechnique();  // this grass technique stands in for True PBR grass (Features/TruePBRGrass.cpp)

	// perf overlay probe: cubemap renders of the frame just finished (face bit mask, render calls, last face mask)
	struct CubemapFrame
	{
		std::uint32_t faces = 0, calls = 0, lastFaces = 0;
	};
	CubemapFrame LastCubemapFrame();
	bool         InCubemapRender();
}
