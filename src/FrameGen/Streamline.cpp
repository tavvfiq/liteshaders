// FrameGen/Streamline.cpp: Streamline loader for frame generation (see Streamline.h). The core API is resolved at runtime
// from sl.interposer.dll through extern "C" forwarders (as tools/nvspike/main.cpp proved), so the inline feature helpers
// in sl_dlss_g.h / sl_reflex.h / sl_pcl.h (slDLSSGSetOptions, slReflexSleep, ...) work through slGetFeatureFunction.
#include "FrameGen/Streamline.h"

#include <d3dcommon.h>

#include <cstdio>
#include <format>
#include <mutex>

#include "sl.h"
#include "sl_consts.h"
#include "sl_dlss_g.h"
#include "sl_pcl.h"
#include "sl_reflex.h"
#include "sl_security.h"

// ---- runtime binding of the Streamline core API (SL_API is plain extern "C" outside the interposer build) ----
namespace
{
	HMODULE g_sl = nullptr;

	template <class F>
	F* Fn(const char* a_name)
	{
		return g_sl ? reinterpret_cast<F*>(GetProcAddress(g_sl, a_name)) : nullptr;
	}
}

#define LS_SL_FWD(ret, name, params, args)                   \
	extern "C" ret name params                                \
	{                                                         \
		auto* f = Fn<ret params>(#name);                      \
		return f ? f args : sl::Result::eErrorNotInitialized; \
	}
LS_SL_FWD(sl::Result, slInit, (const sl::Preferences& a, uint64_t b), (a, b))
LS_SL_FWD(sl::Result, slShutdown, (), ())
LS_SL_FWD(sl::Result, slSetD3DDevice, (void* a), (a))
LS_SL_FWD(sl::Result, slIsFeatureSupported, (sl::Feature a, const sl::AdapterInfo& b), (a, b))
LS_SL_FWD(sl::Result, slGetNewFrameToken, (sl::FrameToken*& a, const uint32_t* b), (a, b))
LS_SL_FWD(sl::Result, slSetConstants, (const sl::Constants& a, const sl::FrameToken& b, const sl::ViewportHandle& c), (a, b, c))
LS_SL_FWD(sl::Result, slSetTagForFrame, (const sl::FrameToken& a, const sl::ViewportHandle& b, const sl::ResourceTag* c, uint32_t d, sl::CommandBuffer* e), (a, b, c, d, e))
LS_SL_FWD(sl::Result, slGetFeatureFunction, (sl::Feature a, const char* b, void*& c), (a, b, c))
LS_SL_FWD(sl::Result, slFreeResources, (sl::Feature a, const sl::ViewportHandle& b), (a, b))
#undef LS_SL_FWD

namespace FrameGen
{
	// ---- log sink ----
	namespace
	{
		LogFn g_log = nullptr;
	}
	void SetLogger(LogFn a_fn) { g_log = a_fn; }
	void Log(int a_level, std::string_view a_text)
	{
		if (g_log)
			g_log(a_level, std::string(a_text).c_str());
	}

	namespace SL
	{
		namespace
		{
			// same project GUID as NGX (src/Features/DLSS.cpp, tools/nvspike)
			constexpr const char* kProjectId = "8c4f2a6e-5d3b-4e71-9a0c-1f6b7d2e9a41";
			bool        g_loaded = false;
			bool        g_tried = false;
			std::string g_error = "not loaded";
			std::wstring g_dir;

			void SLLog(sl::LogType a_type, const char* a_msg)
			{
				if (a_type == sl::LogType::eInfo)
					return;  // Streamline is chatty at info level
				std::string m(a_msg ? a_msg : "");
				while (!m.empty() && (m.back() == '\n' || m.back() == '\r'))
					m.pop_back();
				Log(a_type == sl::LogType::eWarn ? 1 : 2, "[SL] " + m);
			}

			bool Fail(std::string a_why)
			{
				g_error = std::move(a_why);
				Log(2, "Streamline: " + g_error);
				return false;
			}

			template <class F>
			F* Interposer(const char* a_name)
			{
				return Fn<F>(a_name);
			}
		}

		bool Load(const std::wstring& a_dir)
		{
			if (g_tried)
				return g_loaded;
			g_tried = true;
			g_dir = a_dir;
			const std::wstring dll = a_dir + L"\\sl.interposer.dll";
			if (GetFileAttributesW(dll.c_str()) == INVALID_FILE_ATTRIBUTES)
				return Fail("sl.interposer.dll not found in the NVIDIA folder");
			if (!sl::security::verifyEmbeddedSignature(dll.c_str()))
				return Fail("sl.interposer.dll NVIDIA signature not verified; not loaded");
			g_sl = LoadLibraryExW(dll.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
			if (!g_sl)
				return Fail(std::format("LoadLibrary sl.interposer.dll failed (error {})", GetLastError()));

			const sl::Feature features[3]{ sl::kFeatureDLSS_G, sl::kFeatureReflex, sl::kFeaturePCL };
			const wchar_t*    paths[1]{ g_dir.c_str() };
			sl::Preferences   pref{};
			pref.logLevel = sl::LogLevel::eDefault;
			pref.logMessageCallback = SLLog;
			pref.pathsToPlugins = paths;
			pref.numPathsToPlugins = 1;
			// no OTA: the pinned, shipped binaries only. Frame-based tagging + DXGI factory proxy: spike R1 (REPORT.md)
			pref.flags = sl::PreferenceFlags::eDisableCLStateTracking | sl::PreferenceFlags::eUseFrameBasedResourceTagging |
			             sl::PreferenceFlags::eUseDXGIFactoryProxy;
			pref.featuresToLoad = features;
			pref.numFeaturesToLoad = 3;
			pref.engine = sl::EngineType::eCustom;
			pref.engineVersion = "LiteShaders";
			pref.projectId = kProjectId;
			pref.renderAPI = sl::RenderAPI::eD3D12;
			const auto r = slInit(pref, sl::kSDKVersion);
			if (r != sl::Result::eOk)
				return Fail(std::format("slInit failed (sl::Result {})", static_cast<int>(r)));
			g_loaded = true;
			g_error.clear();
			Log(0, "Streamline loaded (DLSS-G, Reflex, PCL; DXGI factory proxy, frame-based tagging)");
			return true;
		}

		bool               Loaded() { return g_loaded; }
		const std::string& Error() { return g_error; }

		HRESULT CreateFactory(REFIID a_iid, void** a_out)
		{
			using PFn = HRESULT WINAPI(UINT, REFIID, void**);
			auto* f = Interposer<PFn>("CreateDXGIFactory2");
			return f ? f(0, a_iid, a_out) : E_NOINTERFACE;
		}

		HRESULT CreateD3D12Device(IUnknown* a_adapter, REFIID a_iid, void** a_out)
		{
			using PFn = HRESULT WINAPI(IUnknown*, D3D_FEATURE_LEVEL, REFIID, void**);
			auto* f = Interposer<PFn>("D3D12CreateDevice");
			return f ? f(a_adapter, D3D_FEATURE_LEVEL_12_0, a_iid, a_out) : E_NOINTERFACE;
		}

		bool SetDevice(void* a_d3d12Device)
		{
			const auto r = slSetD3DDevice(a_d3d12Device);
			if (r != sl::Result::eOk)
				Log(2, std::format("slSetD3DDevice failed (sl::Result {})", static_cast<int>(r)));
			return r == sl::Result::eOk;
		}

		bool DLSSGSupported(const LUID& a_adapter)
		{
			if (!g_loaded)
				return false;
			LUID            luid = a_adapter;
			sl::AdapterInfo ai{};
			ai.deviceLUID = reinterpret_cast<uint8_t*>(&luid);
			ai.deviceLUIDSizeInBytes = sizeof(LUID);
			const auto r = slIsFeatureSupported(sl::kFeatureDLSS_G, ai);
			if (r != sl::Result::eOk)
				Log(1, std::format("DLSS Frame Generation not supported on this adapter / driver (sl::Result {})", static_cast<int>(r)));
			return r == sl::Result::eOk;
		}
	}
}
