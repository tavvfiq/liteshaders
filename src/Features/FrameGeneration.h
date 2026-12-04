// FrameGeneration.h: NVIDIA DLSS Frame Generation (Features/FrameGeneration.cpp, docs/DLSS_FRAMEGEN_DESIGN.md Phase 3):
// a startup switch that swaps the game's D3D11 swap chain for the D3D12 proxy (src/FrameGen/Proxy.h) DLSS-G presents on.
#pragma once

namespace NvFrameGen
{
	void                     InstallStartupHook();  // SKSEPluginLoad, after Feature::LoadAll (settings decide)
	std::vector<std::string> DebugLines();          // DebugQuery "fg"
}
