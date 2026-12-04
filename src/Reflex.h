// Reflex.h: NVIDIA Reflex low latency (Reflex.cpp) with two backends chosen once at Init: NVAPI on the game's D3D11 device
// (Phase 1, DLSS without frame generation) or Streamline when the frame-generation proxy runs (DLSS-G requires Reflex from
// Streamline itself). Features request a mode; the effective mode is the highest request (tools/test_framegen_math.py
// reflex_mode). Plus the G-SYNC query (NVAPI backend only). Every call is a no-op until Init.
#pragma once

namespace Reflex
{
	// latency marker kinds; values equal NVAPI's NV_LATENCY_MARKER_TYPE and Streamline's PCLMarker (static_asserts)
	enum Mark : int
	{
		kSimulationStart = 0,
		kSimulationEnd = 1,
		kRenderSubmitStart = 2,
		kRenderSubmitEnd = 3,
		kPresentStart = 4,
		kPresentEnd = 5,
	};

	enum Source : int
	{
		kDLSS,      // the DLSS menu setting while DLSS runs
		kFrameGen,  // 1 while frame generation runs (DLSS-G needs Reflex on)
	};

	void Init(ID3D11Device* a_device, IDXGISwapChain* a_swapChain);  // picks the backend + G-SYNC query; idempotent
	void Request(Source a_source, int a_mode);                        // 0 off, 1 on, 2 on + boost; effective = max
	void SetFrameLimitUs(std::uint32_t a_us);                         // Reflex frame cap (0 = none)
	void Sleep();                                                     // frame start: Reflex sleep (+ Streamline frame token)
	void Marker(int a_mark);                                          // Mark, on the current frame
	bool Active();                                                    // initialized, mode > 0, not failed
	bool UsesStreamline();                                            // backend is Streamline (proxy active)
	int  GSync();                                                     // -1 unknown, 0 no, 1 capable, 2 active
	const char* Status();                                             // menu / overlay text
}
