// InstancingProbe: measurement for the instancing plan (doc "Bottled Shaders Lite: Instancing, VRS and Multithreaded
// Recording", Step 0). Wraps BSBatchRenderer -> RenderPassImmediately and, while armed from the debug query channel
// ("instancing [frames]"), records every batched pass: mesh buffers (TriShape), material, technique, depth target.
// The report says how many draws per frame share mesh + material + technique + target, i.e. could be one instanced
// draw, split by main / shadow / other passes. Rendering is unchanged (pass-through thunk).
#pragma once

namespace InstancingProbe
{
	void Install();                            // Hooks.cpp, after the features' hooks (wraps TerrainBlending's thunk)
	void Arm(int a_frames);                    // DebugQuery "instancing": record the next a_frames frames
	void FrameEnd(std::vector<std::string>& a_out);  // DebugQuery::Poll at Present: appends the report when a recording ends
}
