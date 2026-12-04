// NVIDIA Reflex low latency through NVAPI on D3D11 (plan 2026-12-04-dlss-phase1 Task 6; nvapi.h at the R620 pin:
// NvAPI_D3D_SetSleepMode :18359, NvAPI_D3D_Sleep :18390, NvAPI_D3D_SetLatencyMarker :18571, IsGSyncCapable :15862,
// IsGSyncActive :15887). The tools/nvspike run returned NVAPI_OK for all of them on this D3D11 path (REPORT.md).
// Frame shape (markers share one monotonic frame id, bumped by Sleep):
//   input poll (Hooks.cpp)      Sleep, SIMULATION_START
//   Main::UpdateJitter (ERTAA)  SIMULATION_END, RENDERSUBMIT_START
//   before Present (Hooks.cpp)  RENDERSUBMIT_END, PRESENT_START;  after Present: PRESENT_END
// A failing NVAPI call is logged once per call kind; SetSleepMode failing turns Reflex off (DLSS keeps running).
//
// Streamline backend (plan 2026-12-05-dlss-phase3-framegen Task 6): when the frame-generation proxy is active, DLSS-G
// only runs with Reflex from Streamline (DLSSGStatus eFailReflexNotDetectedAtRuntime otherwise), so the same call sites
// drive slReflexSetOptions / slReflexSleep / slPCLSetMarker on the frame token FrameGen::DLSSG::NewFrame makes in Sleep.
// The NVAPI path is unchanged when the proxy is not running.
#include "Reflex.h"

#include "FrameGen/DLSSG.h"
#include "FrameGen/Proxy.h"

#include "nvapi.h"

#include "sl.h"
#include "sl_pcl.h"
#include "sl_reflex.h"

namespace
{
	constexpr bool Same(Reflex::Mark a_ours, NV_LATENCY_MARKER_TYPE a_nv) { return static_cast<int>(a_ours) == static_cast<int>(a_nv); }
	static_assert(Same(Reflex::kSimulationStart, SIMULATION_START) && Same(Reflex::kSimulationEnd, SIMULATION_END) &&
				  Same(Reflex::kRenderSubmitStart, RENDERSUBMIT_START) && Same(Reflex::kRenderSubmitEnd, RENDERSUBMIT_END) &&
				  Same(Reflex::kPresentStart, PRESENT_START) && Same(Reflex::kPresentEnd, PRESENT_END));
	constexpr bool SameSL(Reflex::Mark a_ours, sl::PCLMarker a_sl) { return static_cast<int>(a_ours) == static_cast<int>(a_sl); }
	static_assert(SameSL(Reflex::kSimulationStart, sl::PCLMarker::eSimulationStart) && SameSL(Reflex::kSimulationEnd, sl::PCLMarker::eSimulationEnd) &&
				  SameSL(Reflex::kRenderSubmitStart, sl::PCLMarker::eRenderSubmitStart) && SameSL(Reflex::kRenderSubmitEnd, sl::PCLMarker::eRenderSubmitEnd) &&
				  SameSL(Reflex::kPresentStart, sl::PCLMarker::ePresentStart) && SameSL(Reflex::kPresentEnd, sl::PCLMarker::ePresentEnd));
	static_assert(sl::ReflexMode::eLowLatency == 1 && sl::ReflexMode::eLowLatencyWithBoost == 2);

	ID3D11Device* g_device = nullptr;
	bool          g_init = false;     // NvAPI_Initialize succeeded
	bool          g_tried = false;
	bool          g_failed = false;   // SetSleepMode refused: Reflex stays off
	int           g_mode = 0;         // applied mode
	int           g_requests[2]{};    // per Source
	std::uint32_t g_limitUs = 0;      // requested frame cap
	std::uint32_t g_appliedLimitUs = 0;
	bool          g_sl = false;       // Streamline backend (proxy active at Init)
	int           g_gsync = -1;
	NvU64         g_frame = 0;
	unsigned      g_logged = 0;       // one bit per call kind already logged
	const char*   g_status = "off";

	void LogOnce(unsigned a_bit, const char* a_call, NvAPI_Status a_status)
	{
		if (g_logged & a_bit)
			return;
		g_logged |= a_bit;
		NvAPI_ShortString text{};
		NvAPI_GetErrorMessage(a_status, text);
		logger::warn("[Reflex] {} failed: {} ({})", a_call, static_cast<int>(a_status), text);
	}

	const char* GSyncText(int a_state)
	{
		return a_state == 2 ? "active" : a_state == 1 ? "capable, not active" : a_state == 0 ? "not available" : "unknown";
	}

	// G-SYNC on the swap chain's back buffer (the display the game presents to)
	int QueryGSync(IDXGISwapChain* a_swapChain)
	{
		ComPtr<ID3D11Resource> back;
		if (!a_swapChain || FAILED(a_swapChain->GetBuffer(0, IID_PPV_ARGS(&back))))
			return -1;
		NVDX_ObjectHandle handle = nullptr;
		if (const auto s = NvAPI_D3D_GetObjectHandleForResource(g_device, back.Get(), &handle); s != NVAPI_OK) {
			LogOnce(1u << 4, "NvAPI_D3D_GetObjectHandleForResource", s);
			return -1;
		}
		BOOL capable = FALSE, active = FALSE;
		if (const auto s = NvAPI_D3D_IsGSyncCapable(g_device, handle, &capable); s != NVAPI_OK) {
			LogOnce(1u << 5, "NvAPI_D3D_IsGSyncCapable", s);
			return -1;
		}
		if (const auto s = NvAPI_D3D_IsGSyncActive(g_device, handle, &active); s != NVAPI_OK) {
			LogOnce(1u << 6, "NvAPI_D3D_IsGSyncActive", s);
			return capable ? 1 : 0;
		}
		return active ? 2 : capable ? 1 : 0;
	}
}

namespace Reflex
{
	void Init(ID3D11Device* a_device, IDXGISwapChain* a_swapChain)
	{
		if (g_tried)
			return;
		g_tried = true;
		g_device = a_device;
		if (FrameGen::Proxy::Active()) {
			// D3D11 NVAPI Reflex would not reach the D3D12 queue DLSS-G presents on; G-SYNC is not queried through the proxy
			g_sl = true;
			g_init = true;
			g_gsync = -1;
			logger::info("[Reflex] Streamline backend (frame-generation proxy active)");
			return;
		}
		if (const auto s = NvAPI_Initialize(); s != NVAPI_OK) {
			LogOnce(1u << 0, "NvAPI_Initialize", s);
			g_status = "unavailable (NVAPI did not initialize)";
			return;
		}
		g_init = true;
		g_gsync = QueryGSync(a_swapChain);
		NvU32             driver = 0;
		NvAPI_ShortString branch{};
		NvAPI_SYS_GetDriverAndBranchVersion(&driver, branch);
		logger::info("[Reflex] NVAPI ready, driver {}.{:02} ({}), G-SYNC {}", driver / 100, driver % 100, branch, GSyncText(g_gsync));
	}

	// effective mode + frame cap to the backend (only when either changed)
	void Apply()
	{
		const int a_mode = std::clamp(std::max(g_requests[kDLSS], g_requests[kFrameGen]), 0, 2);  // test_framegen_math reflex_mode
		if (!g_init || g_failed || (a_mode == g_mode && g_limitUs == g_appliedLimitUs))
			return;
		if (g_sl) {
			sl::ReflexOptions o{};
			o.mode = static_cast<sl::ReflexMode>(a_mode);
			o.frameLimitUs = g_limitUs;
			if (const auto r = slReflexSetOptions(o); r != sl::Result::eOk) {
				logger::warn("[Reflex] slReflexSetOptions failed (sl::Result {})", static_cast<int>(r));
				g_failed = true;
				g_mode = 0;
				g_status = "failed (see log)";
				return;
			}
		} else {
			NV_SET_SLEEP_MODE_PARAMS p{};
			p.version = NV_SET_SLEEP_MODE_PARAMS_VER;
			p.bLowLatencyMode = a_mode > 0;
			p.bLowLatencyBoost = a_mode == 2;
			p.minimumIntervalUs = g_limitUs;
			if (const auto s = NvAPI_D3D_SetSleepMode(g_device, &p); s != NVAPI_OK) {
				LogOnce(1u << 1, "NvAPI_D3D_SetSleepMode", s);
				g_failed = true;
				g_mode = 0;
				g_status = "failed (see log); DLSS unaffected";
				return;
			}
		}
		g_mode = a_mode;
		g_appliedLimitUs = g_limitUs;
		g_status = a_mode == 2 ? "on + boost" : a_mode == 1 ? "on" : "off";
		logger::info("[Reflex] mode {} ({}), frame limit {} us, G-SYNC {}", g_status, g_sl ? "Streamline" : "NVAPI", g_limitUs, GSyncText(g_gsync));
	}

	void Request(Source a_source, int a_mode)
	{
		g_requests[a_source] = std::clamp(a_mode, 0, 2);
		Apply();
	}

	void SetFrameLimitUs(std::uint32_t a_us)
	{
		g_limitUs = a_us;
		Apply();
	}

	void Sleep()
	{
		if (g_sl) {
			// a frame token every frame while the proxy runs (DLSS-G constants / tags hang off it), Reflex on or not
			bool                  fresh = false;
			const sl::FrameToken* t = FrameGen::DLSSG::NewFrame(&fresh);
			if (t && fresh && Active())  // one sleep per frame: a second poll in the same frame reuses the token
				slReflexSleep(*t);
			return;
		}
		if (!Active())
			return;
		++g_frame;
		if (const auto s = NvAPI_D3D_Sleep(g_device); s != NVAPI_OK)
			LogOnce(1u << 2, "NvAPI_D3D_Sleep", s);
	}

	void Marker(int a_mark)
	{
		if (g_sl) {
			if (const sl::FrameToken* t = FrameGen::DLSSG::Token(); t && Active())
				slPCLSetMarker(static_cast<sl::PCLMarker>(a_mark), *t);
			return;
		}
		if (!Active() || !g_frame)
			return;
		NV_LATENCY_MARKER_PARAMS m{};
		m.version = NV_LATENCY_MARKER_PARAMS_VER;
		m.frameID = g_frame;
		m.markerType = static_cast<NV_LATENCY_MARKER_TYPE>(a_mark);
		if (const auto s = NvAPI_D3D_SetLatencyMarker(g_device, &m); s != NVAPI_OK)
			LogOnce(1u << 3, "NvAPI_D3D_SetLatencyMarker", s);
	}

	bool        Active() { return g_init && !g_failed && g_mode > 0; }
	bool        UsesStreamline() { return g_sl; }
	int         GSync() { return g_gsync; }
	const char* Status() { return g_status; }
}
