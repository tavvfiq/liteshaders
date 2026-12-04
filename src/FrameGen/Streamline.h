// FrameGen/Streamline.h: loads NVIDIA Streamline (sl.interposer.dll) for frame generation and exposes the few calls the
// D3D12 proxy (Proxy.cpp) and DLSS-G glue (DLSSG.cpp) need. Game-independent: Win32 + Streamline headers only, so the
// standalone harness (tools/fgharness) links it unchanged. Design: docs/DLSS_FRAMEGEN_DESIGN.md Phase 3 (+ update).
#pragma once

#include <Windows.h>
#include <unknwn.h>

#include <string>
#include <string_view>

namespace FrameGen
{
	// one log sink for everything under src/FrameGen (level 0 info, 1 warn, 2 error); the plugin routes it to its log
	using LogFn = void (*)(int a_level, const char* a_text);
	void SetLogger(LogFn a_fn);
	void Log(int a_level, std::string_view a_text);

	namespace SL
	{
		// Signature-checks <a_dir>\sl.interposer.dll (sl::security), loads it by full path and runs slInit for D3D12 with
		// DLSS-G + Reflex + PCL, eUseDXGIFactoryProxy (the game's D3D11 DXGI stays untouched: spike R1) and
		// eUseFrameBasedResourceTagging (slSetTagForFrame). Once per process; false = Error() says why.
		bool               Load(const std::wstring& a_dir);
		bool               Loaded();
		const std::string& Error();

		// the interposer's DXGI / D3D12 entry points: objects made here are the ones Streamline intercepts
		HRESULT CreateFactory(REFIID a_iid, void** a_out);
		HRESULT CreateD3D12Device(IUnknown* a_adapter, REFIID a_iid, void** a_out);
		bool    SetDevice(void* a_d3d12Device);              // slSetD3DDevice
		bool    DLSSGSupported(const LUID& a_adapter);       // slIsFeatureSupported(kFeatureDLSS_G)
	}
}
