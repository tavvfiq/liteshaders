// FrameGen/DLSSG.cpp: DLSS Frame Generation per-frame calls (see DLSSG.h). Constants follow Bottled Community Shaders'
// Streamline::CheckFrameConstants (src/Features/Upscaling/Streamline.cpp:327-372); the tag set and options follow the
// spike that proved 2x/3x/4x on this machine (tools/nvspike/main.cpp, REPORT.md R1).
#include "FrameGen/DLSSG.h"

#include <algorithm>
#include <cfloat>
#include <cstring>
#include <format>

#include "FrameGen/Streamline.h"

#include "sl.h"
#include "sl_consts.h"
#include "sl_dlss_g.h"
#include "sl_matrix_helpers.h"

namespace FrameGen::DLSSG
{
	namespace
	{
		const sl::ViewportHandle kViewport(0);
		constexpr UINT           kBackBuffers = 3;  // FrameGen::Proxy::RealBufferCount

		sl::FrameToken*  g_token = nullptr;        // this frame's (NewFrame)
		sl::FrameToken*  g_constToken = nullptr;   // the token the last FrameConstants used (Tag reuses it)
		std::uint32_t    g_frameIndex = 0;
		sl::DLSSGOptions g_options{};              // last applied
		bool             g_applied = false;
		State            g_caps{};                 // last Query (maxGen / dynamicOk drive the mode mapping)
		int              g_lastLogged = 0x7fffffff;

		// tools/test_framegen_math.py dlssg_options: (mode, numFramesToGenerate), unsupported -> off
		std::pair<sl::DLSSGMode, std::uint32_t> Map(int a_mode, int a_maxGen, bool a_dynamicOk)
		{
			const auto offered = OfferedModes(a_maxGen, a_dynamicOk);
			if (a_mode == 0 || std::find(offered.begin(), offered.end(), a_mode) == offered.end())
				return { sl::DLSSGMode::eOff, 0 };
			if (a_mode == 4)
				return { sl::DLSSGMode::eDynamic, 0 };
			return { sl::DLSSGMode::eOn, static_cast<std::uint32_t>(a_mode) };  // index 1..3 = 2x..4x = generate 1..3
		}
	}

	std::vector<int> OfferedModes(int a_maxGen, bool a_dynamicOk)
	{
		std::vector<int> out{ 0 };
		for (int m = 1; m <= 3; ++m)
			if (m <= a_maxGen)  // multiplier m + 1 needs m generated frames
				out.push_back(m);
		if (a_dynamicOk)
			out.push_back(4);
		return out;
	}

	bool SetOptions(int a_mode, float a_targetFps, UINT a_width, UINT a_height)
	{
		if (!SL::Loaded())
			return false;
		if (!g_caps.valid)
			Query(false);
		const auto [mode, gen] = Map(a_mode, g_caps.maxGen, g_caps.dynamicOk);
		sl::DLSSGOptions o{};
		o.mode = mode;
		o.numFramesToGenerate = mode == sl::DLSSGMode::eOn ? gen : 1;
		o.flags = sl::DLSSGFlags::eRetainResourcesWhenOff;
		o.numBackBuffers = kBackBuffers;
		o.colorWidth = o.mvecDepthWidth = a_width;
		o.colorHeight = o.mvecDepthHeight = a_height;
		o.dynamicTargetFrameRate = mode == sl::DLSSGMode::eDynamic ? a_targetFps : 0.0f;
		if (g_applied && o.mode == g_options.mode && o.numFramesToGenerate == g_options.numFramesToGenerate && o.colorWidth == g_options.colorWidth &&
			o.colorHeight == g_options.colorHeight && o.dynamicTargetFrameRate == g_options.dynamicTargetFrameRate)
			return true;
		const auto r = slDLSSGSetOptions(kViewport, o);
		if (r != sl::Result::eOk) {
			Log(2, std::format("slDLSSGSetOptions(mode {}, generate {}) failed (sl::Result {})", static_cast<int>(o.mode), o.numFramesToGenerate,
					   static_cast<int>(r)));
			return false;
		}
		g_options = o;
		g_applied = true;
		Log(0, std::format("DLSS-G options: mode {} ({}), generate {}, {}x{}, target fps {}", a_mode,
				   mode == sl::DLSSGMode::eOff ? "off" : mode == sl::DLSSGMode::eDynamic ? "dynamic" : "fixed", o.numFramesToGenerate, a_width, a_height,
				   o.dynamicTargetFrameRate));
		return true;
	}

	bool Running() { return g_applied && g_options.mode != sl::DLSSGMode::eOff; }

	// one token per present: a token per input poll drifted from the presents (0.30.3 in game: ~6% of frames
	// "constants for frame N not found", missing tags, out-of-order presents) when the poll ran twice or not at all
	bool          g_presentedSinceToken = true;
	bool          g_tokenSincePresent = false;
	std::uint64_t g_statTokens = 0, g_statRepeats = 0, g_statPresentsNoToken = 0;

	const sl::FrameToken* NewFrame(bool* a_fresh)
	{
		if (a_fresh)
			*a_fresh = false;
		if (!SL::Loaded())
			return nullptr;
		if (!g_presentedSinceToken && g_token) {
			++g_statRepeats;
			return g_token;
		}
		sl::FrameToken* t = nullptr;
		++g_frameIndex;
		if (slGetNewFrameToken(t, &g_frameIndex) != sl::Result::eOk)
			return g_token;
		g_token = t;
		g_presentedSinceToken = false;
		g_tokenSincePresent = true;
		++g_statTokens;
		if (a_fresh)
			*a_fresh = true;
		return g_token;
	}

	void Presented()
	{
		if (!g_tokenSincePresent)
			++g_statPresentsNoToken;
		g_tokenSincePresent = false;
		g_presentedSinceToken = true;
	}

	TokenStats Stats() { return { g_statTokens, g_statRepeats, g_statPresentsNoToken }; }

	const sl::FrameToken* Token() { return g_token; }

	bool FrameConstants(const Camera& a_cam)
	{
		if (!g_token)
			return false;
		sl::Constants c{};
		std::memcpy(&c.cameraViewToClip, a_cam.viewToClip, sizeof(a_cam.viewToClip));
		c.cameraPos = { a_cam.pos[0], a_cam.pos[1], a_cam.pos[2] };
		c.cameraUp = { a_cam.up[0], a_cam.up[1], a_cam.up[2] };
		c.cameraRight = { a_cam.right[0], a_cam.right[1], a_cam.right[2] };
		c.cameraFwd = { a_cam.fwd[0], a_cam.fwd[1], a_cam.fwd[2] };
		c.cameraNear = a_cam.nearZ;
		c.cameraFar = a_cam.farZ;
		c.cameraFOV = a_cam.fovY;
		c.cameraAspectRatio = a_cam.aspect;
		c.cameraPinholeOffset = { 0.0f, 0.0f };
		c.cameraMotionIncluded = sl::Boolean::eTrue;
		c.depthInverted = a_cam.depthInverted ? sl::Boolean::eTrue : sl::Boolean::eFalse;
		const float identity[16]{ 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1 };
		std::memcpy(&c.clipToLensClip, identity, sizeof(identity));  // no lens distortion (tools/nvspike)
		recalculateCameraMatrices(c);  // clipToCameraView, clipToPrevClip, prevClipToClip (keeps the previous camera itself)
		c.jitterOffset = { a_cam.jitterX, a_cam.jitterY };
		c.reset = a_cam.reset ? sl::Boolean::eTrue : sl::Boolean::eFalse;
		c.mvecScale = { 1.0f, 1.0f };  // engine motion vectors are UV deltas (Bottled :362)
		c.motionVectors3D = sl::Boolean::eFalse;
		c.motionVectorsInvalidValue = FLT_MIN;
		c.orthographicProjection = sl::Boolean::eFalse;
		c.motionVectorsDilated = sl::Boolean::eFalse;
		c.motionVectorsJittered = sl::Boolean::eFalse;
		const auto r = slSetConstants(c, *g_token, kViewport);
		if (r != sl::Result::eOk)
			return false;
		g_constToken = g_token;
		return true;
	}

	bool Tag(ID3D12GraphicsCommandList* a_list, ID3D12Resource* a_depth, ID3D12Resource* a_motion, ID3D12Resource* a_hudless, UINT a_width, UINT a_height)
	{
		if (!g_constToken || !a_list || !a_depth || !a_motion || !a_hudless)
			return false;
		const sl::Extent extent{ 0, 0, a_width, a_height };
		sl::Resource     rd(sl::ResourceType::eTex2d, a_depth, D3D12_RESOURCE_STATE_COMMON);
		sl::Resource     rm(sl::ResourceType::eTex2d, a_motion, D3D12_RESOURCE_STATE_COMMON);
		sl::Resource     rh(sl::ResourceType::eTex2d, a_hudless, D3D12_RESOURCE_STATE_COMMON);
		const sl::ResourceTag tags[3]{ { &rd, sl::kBufferTypeDepth, sl::ResourceLifecycle::eValidUntilPresent, &extent },
			{ &rm, sl::kBufferTypeMotionVectors, sl::ResourceLifecycle::eValidUntilPresent, &extent },
			{ &rh, sl::kBufferTypeHUDLessColor, sl::ResourceLifecycle::eValidUntilPresent, &extent } };
		return slSetTagForFrame(*g_constToken, kViewport, tags, 3, reinterpret_cast<sl::CommandBuffer*>(a_list)) == sl::Result::eOk;
	}

	State Query(bool a_vramEstimate)
	{
		State s{};
		if (!SL::Loaded())
			return s;
		sl::DLSSGState   st{};
		sl::DLSSGOptions o = g_options;
		if (a_vramEstimate)
			o.flags = o.flags | sl::DLSSGFlags::eRequestVRAMEstimate;
		if (slDLSSGGetState(kViewport, st, &o) != sl::Result::eOk)
			return s;
		s.valid = true;
		s.status = static_cast<int>(st.status);
		s.maxGen = static_cast<int>(st.numFramesToGenerateMax);
		s.dynamicOk = st.bIsDynamicMFGSupported == sl::Boolean::eTrue;
		s.vsyncOk = st.bIsVsyncSupportAvailable == sl::Boolean::eTrue;
		s.presented = static_cast<int>(st.numFramesActuallyPresented);
		s.vramBytes = st.estimatedVRAMUsageInBytes;
		s.minSize = static_cast<int>(st.minWidthOrHeight);
		g_caps = s;
		if (s.status != g_lastLogged) {
			g_lastLogged = s.status;
			Log(s.status ? 1 : 0, std::format("DLSS-G state: status {:#x} ({}), max generated {}, dynamic {}, vsync {}", s.status, StatusText(s.status),
									  s.maxGen, s.dynamicOk, s.vsyncOk));
		}
		return s;
	}

	void Free()
	{
		if (!SL::Loaded())
			return;
		sl::DLSSGOptions off = g_options;
		off.mode = sl::DLSSGMode::eOff;
		slDLSSGSetOptions(kViewport, off);
		g_options = off;
		const auto r = slFreeResources(sl::kFeatureDLSS_G, kViewport);
		Log(0, std::format("DLSS-G resources freed (sl::Result {})", static_cast<int>(r)));
	}

	const char* StatusText(int a_status)
	{
		if (a_status == 0)
			return "ok";
		if (a_status & static_cast<int>(sl::DLSSGStatus::eFailResolutionTooLow))
			return "resolution too low";
		if (a_status & static_cast<int>(sl::DLSSGStatus::eFailReflexNotDetectedAtRuntime))
			return "Reflex not running";
		if (a_status & static_cast<int>(sl::DLSSGStatus::eFailHDRFormatNotSupported))
			return "swap chain format not supported";
		if (a_status & static_cast<int>(sl::DLSSGStatus::eFailCommonConstantsInvalid))
			return "camera constants invalid";
		if (a_status & static_cast<int>(sl::DLSSGStatus::eFailGetCurrentBackBufferIndexNotCalled))
			return "GetCurrentBackBufferIndex not called";
		return "unknown DLSS-G failure";
	}
}
