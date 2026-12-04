// FrameGen/DLSSG.h: DLSS Frame Generation per frame through Streamline (DLSSG.cpp): options (mode, multiplier), frame
// tokens, camera constants, input tags and the state query. Game-independent (Win32 + D3D12 + Streamline), so the
// standalone harness (tools/fgharness --dlssg) drives the same code the game does. Rules mirror tools/test_framegen_math.py.
#pragma once

#include <Windows.h>
#include <d3d12.h>

#include <cstdint>
#include <vector>

namespace sl
{
	struct FrameToken;
}

namespace FrameGen::DLSSG
{
	// camera for sl::Constants (Bottled Streamline::CheckFrameConstants): matrices row-major, row-vector convention
	// (the engine's PerFrame matrices transposed), viewToClip unjittered; clipToPrevClip / prevClipToClip are derived
	// by Streamline's recalculateCameraMatrices from this frame's and the previous call's camera
	struct Camera
	{
		float viewToClip[16];
		float pos[3], up[3], right[3], fwd[3];
		float nearZ, farZ, fovY, aspect, jitterX, jitterY;  // jitter in pixels, sign as Streamline wants (Bottled: -engine)
		bool  depthInverted, reset;
	};

	// slDLSSGGetState; valid false = no answer (Streamline not loaded / not initialized yet)
	struct State
	{
		bool          valid = false;
		int           status = 0;  // sl::DLSSGStatus bits, 0 ok
		int           maxGen = 0;  // numFramesToGenerateMax (1 = up to 2x)
		bool          dynamicOk = false, vsyncOk = false;
		int           presented = 0;  // numFramesActuallyPresented (frames shown for the last real frame)
		std::uint64_t vramBytes = 0;  // estimatedVRAMUsageInBytes (only when asked for)
		int           minSize = 0;
	};

	std::vector<int> OfferedModes(int a_maxGen, bool a_dynamicOk);  // settings indices (test_framegen_math offered_modes)

	// slDLSSGSetOptions when the effective options change (test_framegen_math dlssg_options; eRetainResourcesWhenOff,
	// 3 back buffers, sizes = the swap chain's). a_mode = settings index 0 off .. 4 dynamic; a_targetFps 0 = refresh.
	// false = Streamline refused (logged once per change).
	bool        SetOptions(int a_mode, float a_targetFps, UINT a_width, UINT a_height);
	bool        Running();  // the last options applied were a generating mode

	// slGetNewFrameToken at most once per present (the first caller after a present gets a fresh token, later callers in
	// the same frame get the same one; a_fresh says which). Reflex::Sleep calls it at the input poll, CaptureInputs again
	// in case the poll did not run this frame.
	const sl::FrameToken* NewFrame(bool* a_fresh = nullptr);
	void                  Presented();  // the proxy presented: the next NewFrame starts a new frame
	struct TokenStats
	{
		std::uint64_t tokens, repeatCalls, presentsNoNewToken;
	};
	TokenStats Stats();
	const sl::FrameToken* Token();     // this frame's token (nullptr before the first NewFrame)

	bool  FrameConstants(const Camera& a_camera);  // slSetConstants on Token(); remembers that token for Tag
	// slSetTagForFrame (depth, motion vectors, hudless colour; eValidUntilPresent, state COMMON) on the token of the last
	// FrameConstants call, recorded on a_list (the proxy's present list)
	bool  Tag(ID3D12GraphicsCommandList* a_list, ID3D12Resource* a_depth, ID3D12Resource* a_motion, ID3D12Resource* a_hudless, UINT a_width,
		 UINT a_height);
	State Query(bool a_vramEstimate);
	void  Free();  // slFreeResources (user turned frame generation off)
	const char* StatusText(int a_status);
}
