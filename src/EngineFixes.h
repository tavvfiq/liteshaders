// EngineFixes: Bottled's sun-shadow engine fixes (SunShadowMaskFix, ShadowmapCascadeCullingFix), always on.
#pragma once

namespace EngineFixes
{
	void Install();        // Hooks.cpp, with the engine hooks
	void FrameBoundary();  // Present, render thread: sun shadow-slot bits for the next frame's cull
}
