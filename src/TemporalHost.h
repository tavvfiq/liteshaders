// TemporalHost.h: the ER Temporal AA plumbing (Features/ERTemporalAA.cpp: engine jitter on, motion vectors rendered,
// vanilla TAA resolve skipped) offered to another resolver. NVIDIA DLSS (Features/DLSS.cpp) registers here; while a
// resolver is set the plumbing runs even with ER Temporal AA itself off, and the resolver replaces its resolve.
#pragma once

namespace TemporalHost
{
	// engine targets at the resolve site (kMAIN HDR colour before bloom / tonemap), this frame's jitter in render pixels
	// (tools/test_dlss_math.py jitter_px), reset = history is not continuous (loading screen, reset, first frame)
	struct Inputs
	{
		ID3D11Texture2D* color;
		ID3D11Texture2D* motion;
		ID3D11Texture2D* mask;
		ID3D11Resource*  depth;  // raw engine depth-stencil (Reverse-Z when ReverseZ::Active)
		float            jitterX, jitterY;
		std::uint32_t    width, height;
		bool             reset;
	};
	using ResolveFn = bool (*)(const Inputs&);  // true = it wrote kMAIN this frame
	void SetResolver(ResolveFn a_fn);            // nullptr = ER TAA's own resolve
	bool ResolverActive();                       // a resolver is set and the plumbing is running
	bool Available();                            // the plumbing can run (ER TAA hooks in, not failed, post-processing on)
	std::string WhyUnavailable();                // menu text when !Available()

	// NVIDIA Frame Generation (Features/FrameGeneration.cpp) reads the plumbing's motion vectors and depth before the HUD
	using InterfaceFn = void (*)();
	void SetInterfaceStart(InterfaceFn a_fn);  // called at MenuManager::DrawInterfaceStart when the plumbing ran this frame
	bool PlumbingRan();                        // this frame was resolved with the plumbing on (motion vectors are this frame's)
	struct Frame
	{
		float jitterX, jitterY;  // this frame's jitter in render pixels (tools/test_dlss_math.py jitter_px)
		bool  reset;             // history not continuous this frame
	};
	Frame LastFrame();
}
