// Reflex.h: NVIDIA Reflex low latency through NVAPI on the game's D3D11 device (Reflex.cpp), plus the G-SYNC query.
// Runs only while NVIDIA DLSS is enabled and not failed (DLSS.cpp drives Init / SetMode); every call is a no-op otherwise.
#pragma once

namespace Reflex
{
	// latency marker kinds; values equal NVAPI's NV_LATENCY_MARKER_TYPE (static_assert in Reflex.cpp)
	enum Mark : int
	{
		kSimulationStart = 0,
		kSimulationEnd = 1,
		kRenderSubmitStart = 2,
		kRenderSubmitEnd = 3,
		kPresentStart = 4,
		kPresentEnd = 5,
	};

	void Init(ID3D11Device* a_device, IDXGISwapChain* a_swapChain);  // NvAPI_Initialize + G-SYNC query; idempotent
	void SetMode(int a_mode);                                         // 0 off, 1 on, 2 on + boost
	void Sleep();                                                     // frame start: NvAPI_D3D_Sleep, frame id + 1
	void Marker(int a_mark);                                          // Mark, tagged with the current frame id
	bool Active();                                                    // initialized, mode > 0, not failed
	int  GSync();                                                     // -1 unknown, 0 no, 1 capable, 2 active
	const char* Status();                                             // menu / overlay text
}
