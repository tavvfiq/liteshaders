// nvspike: THROWAWAY Step 0 diagnostic for docs/DLSS_FRAMEGEN_DESIGN.md section 11 (plan 2026-12-04-dlss-phase1, Task 2).
// Runs on the user's NVIDIA GPU with no game and prints a Markdown report to stdout. It answers:
//   fact 1  does Streamline report DLSS Frame Generation as D3D11-capable (slGetFeatureRequirements)?
//   R1      can NGX DLSS on a D3D11 device and Streamline DLSS-G + Reflex on a D3D12 device run in one process, together?
//   R6      PC latency per frame-generation mode (Reflex reports), as a baseline
//   R7      does NGX accept Reverse-Z depth (R32G8X24 typeless, DepthInverted) as well as R24G8?
//   G-SYNC  do NvAPI_D3D_IsGSyncCapable / IsGSyncActive answer on a D3D11 swap chain? do NVAPI Reflex calls work on D3D11?
//   neg     what NGX returns when its DLL folder is empty (--negative, a second process)
// Not shipped, not part of the plugin. NVIDIA DLLs sit next to the exe (xmake after_build); empty\ is the negative case.
// Run: nvspike.exe > REPORT.md && nvspike.exe --negative >> REPORT.md (NGX stays loaded per process, so the negative
// case needs its own process).
#include <Windows.h>
#include <d3d11.h>
#include <d3d12.h>
#include <dxgi1_6.h>
#include <wrl/client.h>

#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "nvsdk_ngx.h"
#include "nvsdk_ngx_helpers.h"
#include "nvsdk_ngx_helpers_d3d.h"

#include "nvapi.h"

#include "sl.h"
#include "sl_consts.h"
#include "sl_dlss_g.h"
#include "sl_pcl.h"
#include "sl_reflex.h"
#include "sl_security.h"

using Microsoft::WRL::ComPtr;

// ---- shared identity: the plugin reuses this project id for NGX (plan Task 5) ----
static constexpr const char* kProjectId = "8c4f2a6e-5d3b-4e71-9a0c-1f6b7d2e9a41";  // LiteShaders NGX / Streamline project GUID

static std::wstring g_exeDir;
static std::wstring g_nvDir;
static FILE*        g_out = stdout;

#define REPORT(...) std::fprintf(g_out, __VA_ARGS__)

// ---- Streamline shim: SL_API is plain extern "C" outside the interposer build, so these forwarders resolve the core
// API (and the inline feature helpers' slGetFeatureFunction) against sl.interposer.dll loaded at runtime ----
static HMODULE g_sl = nullptr;
template <class F>
static F* SL(const char* a_name)
{
	return g_sl ? reinterpret_cast<F*>(GetProcAddress(g_sl, a_name)) : nullptr;
}
#define SL_FWD(ret, name, params, args)                       \
	extern "C" ret name params                                 \
	{                                                          \
		auto* f = SL<ret params>(#name);                       \
		return f ? f args : sl::Result::eErrorNotInitialized;  \
	}
SL_FWD(sl::Result, slInit, (const sl::Preferences& a, uint64_t b), (a, b))
SL_FWD(sl::Result, slShutdown, (), ())
SL_FWD(sl::Result, slSetD3DDevice, (void* a), (a))
SL_FWD(sl::Result, slGetFeatureRequirements, (sl::Feature a, sl::FeatureRequirements& b), (a, b))
SL_FWD(sl::Result, slIsFeatureSupported, (sl::Feature a, const sl::AdapterInfo& b), (a, b))
SL_FWD(sl::Result, slGetNewFrameToken, (sl::FrameToken*& a, const uint32_t* b), (a, b))
SL_FWD(sl::Result, slSetConstants, (const sl::Constants& a, const sl::FrameToken& b, const sl::ViewportHandle& c), (a, b, c))
SL_FWD(sl::Result, slSetTagForFrame, (const sl::FrameToken& a, const sl::ViewportHandle& b, const sl::ResourceTag* c, uint32_t d, sl::CommandBuffer* e), (a, b, c, d, e))
SL_FWD(sl::Result, slGetFeatureFunction, (sl::Feature a, const char* b, void*& c), (a, b, c))

static void SLLog(sl::LogType a_type, const char* a_msg)
{
	if (a_type != sl::LogType::eInfo)
		REPORT("    [SL %s] %s", a_type == sl::LogType::eWarn ? "warn" : "error", a_msg);
}

// ---- small helpers ----
static void Pump()
{
	MSG m;
	while (PeekMessageW(&m, nullptr, 0, 0, PM_REMOVE)) {
		TranslateMessage(&m);
		DispatchMessageW(&m);
	}
}

static HWND MakeWindow(const wchar_t* a_title, int a_w, int a_h)
{
	static bool registered = false;
	if (!registered) {
		WNDCLASSW wc{};
		wc.lpfnWndProc = DefWindowProcW;
		wc.hInstance = GetModuleHandleW(nullptr);
		wc.lpszClassName = L"nvspike";
		RegisterClassW(&wc);
		registered = true;
	}
	RECT r{ 0, 0, a_w, a_h };
	AdjustWindowRect(&r, WS_OVERLAPPEDWINDOW, FALSE);
	HWND h = CreateWindowW(L"nvspike", a_title, WS_OVERLAPPEDWINDOW | WS_VISIBLE, 100, 100, r.right - r.left, r.bottom - r.top, nullptr, nullptr,
		GetModuleHandleW(nullptr), nullptr);
	Pump();
	return h;
}

// Halton(2,3) jitter in [-0.5, 0.5) pixels (render pixel space, as NGX wants)
static float Halton(int a_index, int a_base)
{
	float f = 1.0f, r = 0.0f;
	for (int i = a_index; i > 0; i /= a_base) {
		f /= static_cast<float>(a_base);
		r += f * static_cast<float>(i % a_base);
	}
	return r;
}

// ============================================================================================================
// NGX DLSS on D3D11
// ============================================================================================================
struct NGXRun
{
	ComPtr<ID3D11Device>        dev;
	ComPtr<ID3D11DeviceContext> ctx;
	NVSDK_NGX_Parameter*        params = nullptr;
	bool                        ready = false;
	static constexpr UINT       W = 1920, H = 1080;

	struct Variant
	{
		const char*                    name;
		DXGI_FORMAT                    depthTypeless, depthDSV;
		bool                           inverted;
		NVSDK_NGX_Handle*              handle = nullptr;
		ComPtr<ID3D11Texture2D>        depth;
		NVSDK_NGX_Result               create = NVSDK_NGX_Result_Fail;
		int                            evalOk = 0, evalFail = 0;
		NVSDK_NGX_Result               lastFail = NVSDK_NGX_Result_Success;
	};
	Variant                 variants[2]{ { "R24G8 (no Reverse-Z)", DXGI_FORMAT_R24G8_TYPELESS, DXGI_FORMAT_D24_UNORM_S8_UINT, false },
						{ "R32G8X24 + DepthInverted (Reverse-Z)", DXGI_FORMAT_R32G8X24_TYPELESS, DXGI_FORMAT_D32_FLOAT_S8X24_UINT, true } };
	ComPtr<ID3D11Texture2D> color, output, motion;
	ComPtr<ID3D11Query>     disjoint, t0, t1;
	double                  gpuMsSum = 0;
	int                     gpuMsCount = 0;
	int                     frame = 0;

	bool Init(const std::wstring& a_dllDir)
	{
		D3D_FEATURE_LEVEL fl = D3D_FEATURE_LEVEL_11_1;
		HRESULT           hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, &fl, 1, D3D11_SDK_VERSION, &dev, nullptr, &ctx);
		REPORT("- D3D11CreateDevice (system d3d11): hr 0x%08lX\n", static_cast<unsigned long>(hr));
		if (FAILED(hr))
			return false;
		const wchar_t*                 paths[1]{ a_dllDir.c_str() };
		NVSDK_NGX_FeatureCommonInfo    info{};
		info.PathListInfo.Path = paths;
		info.PathListInfo.Length = 1;
		const NVSDK_NGX_Result init = NVSDK_NGX_D3D11_Init_with_ProjectID(kProjectId, NVSDK_NGX_ENGINE_TYPE_CUSTOM, "spike", g_exeDir.c_str(), dev.Get(), &info);
		REPORT("- NVSDK_NGX_D3D11_Init_with_ProjectID (path %ls): 0x%08X %s\n", a_dllDir.c_str(), init, NVSDK_NGX_FAILED(init) ? "FAILED" : "ok");
		if (NVSDK_NGX_FAILED(init))
			return false;
		const NVSDK_NGX_Result cap = NVSDK_NGX_D3D11_GetCapabilityParameters(&params);
		int available = 0, needsDriver = 0, initResult = 0;
		unsigned int minMajor = 0, minMinor = 0;
		params->Get(NVSDK_NGX_Parameter_SuperSampling_Available, &available);
		params->Get(NVSDK_NGX_Parameter_SuperSampling_NeedsUpdatedDriver, &needsDriver);
		params->Get(NVSDK_NGX_Parameter_SuperSampling_MinDriverVersionMajor, &minMajor);
		params->Get(NVSDK_NGX_Parameter_SuperSampling_MinDriverVersionMinor, &minMinor);
		params->Get(NVSDK_NGX_Parameter_SuperSampling_FeatureInitResult, &initResult);
		REPORT("- capability params 0x%08X; DLSS available %d, needs newer driver %d (min %u.%u), feature init result 0x%08X\n", cap, available,
			needsDriver, minMajor, minMinor, static_cast<unsigned>(initResult));
		if (!available)
			return false;
		unsigned int rw = 0, rh = 0, maxw = 0, maxh = 0, minw = 0, minh = 0;
		float        sharp = 0;
		const auto   opt = NGX_DLSS_GET_OPTIMAL_SETTINGS(params, W, H, NVSDK_NGX_PerfQuality_Value_DLAA, &rw, &rh, &maxw, &maxh, &minw, &minh, &sharp);
		REPORT("- optimal settings DLAA %ux%u: 0x%08X render %ux%u\n", W, H, opt, rw, rh);

		const auto tex = [&](DXGI_FORMAT f, UINT bind, ComPtr<ID3D11Texture2D>& out) {
			D3D11_TEXTURE2D_DESC d{ W, H, 1, 1, f, { 1, 0 }, D3D11_USAGE_DEFAULT, bind, 0, 0 };
			return SUCCEEDED(dev->CreateTexture2D(&d, nullptr, &out));
		};
		if (!tex(DXGI_FORMAT_R16G16B16A16_FLOAT, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET, color) ||
			!tex(DXGI_FORMAT_R16G16B16A16_FLOAT, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS, output) ||
			!tex(DXGI_FORMAT_R16G16_FLOAT, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET, motion))
			return false;
		for (auto& v : variants) {
			if (!tex(v.depthTypeless, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_DEPTH_STENCIL, v.depth))
				return false;
			ComPtr<ID3D11DepthStencilView> dsv;
			D3D11_DEPTH_STENCIL_VIEW_DESC  dd{ v.depthDSV, D3D11_DSV_DIMENSION_TEXTURE2D };
			dev->CreateDepthStencilView(v.depth.Get(), &dd, &dsv);
			ctx->ClearDepthStencilView(dsv.Get(), D3D11_CLEAR_DEPTH, v.inverted ? 0.6f : 0.4f, 0);
			params->Set(NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_DLAA, static_cast<unsigned int>(NVSDK_NGX_DLSS_Hint_Render_Preset_K));
			NVSDK_NGX_DLSS_Create_Params cp{};
			cp.Feature.InWidth = W;
			cp.Feature.InHeight = H;
			cp.Feature.InTargetWidth = W;
			cp.Feature.InTargetHeight = H;
			cp.Feature.InPerfQualityValue = NVSDK_NGX_PerfQuality_Value_DLAA;
			cp.InFeatureCreateFlags = NVSDK_NGX_DLSS_Feature_Flags_IsHDR | NVSDK_NGX_DLSS_Feature_Flags_MVLowRes | NVSDK_NGX_DLSS_Feature_Flags_AutoExposure |
			                          (v.inverted ? NVSDK_NGX_DLSS_Feature_Flags_DepthInverted : 0);
			v.create = NGX_D3D11_CREATE_DLSS_EXT(ctx.Get(), &v.handle, params, &cp);
			REPORT("- create DLAA, preset K, depth %s: 0x%08X %s\n", v.name, v.create, NVSDK_NGX_FAILED(v.create) ? "FAILED" : "ok");
		}
		// which DLSS DLL NGX actually loaded (the pinned copy next to the exe, or one NGX found itself)
		for (const wchar_t* mod : { L"nvngx_dlss.dll", L"_nvngx.dll", L"nvngx.dll" }) {
			wchar_t file[MAX_PATH]{};
			if (HMODULE m = GetModuleHandleW(mod); m && GetModuleFileNameW(m, file, MAX_PATH))
				REPORT("- loaded %ls: %ls\n", mod, file);
		}
		D3D11_QUERY_DESC qd{ D3D11_QUERY_TIMESTAMP_DISJOINT };
		dev->CreateQuery(&qd, &disjoint);
		qd.Query = D3D11_QUERY_TIMESTAMP;
		dev->CreateQuery(&qd, &t0);
		dev->CreateQuery(&qd, &t1);
		ready = true;
		return true;
	}

	// one evaluate per created variant; a scrolling gradient + matching motion vectors + Halton jitter
	void Frame()
	{
		if (!ready)
			return;
		const float  shift = static_cast<float>(frame % 1000) * 2.0f;
		ComPtr<ID3D11RenderTargetView> rtv, mrtv;
		dev->CreateRenderTargetView(color.Get(), nullptr, &rtv);
		dev->CreateRenderTargetView(motion.Get(), nullptr, &mrtv);
		const float c[4]{ 0.2f + 0.2f * std::sin(shift * 0.01f), 0.4f, 0.6f, 1.0f };
		ctx->ClearRenderTargetView(rtv.Get(), c);
		const float mv[4]{ -2.0f / W, 0.0f, 0, 0 };  // UV delta (engine convention); scaled to pixels by InMVScale
		ctx->ClearRenderTargetView(mrtv.Get(), mv);
		const bool timed = (frame % 4) == 0;
		if (timed) {
			ctx->Begin(disjoint.Get());
			ctx->End(t0.Get());
		}
		for (auto& v : variants) {
			if (NVSDK_NGX_FAILED(v.create))
				continue;
			NVSDK_NGX_D3D11_DLSS_Eval_Params ev{};
			ev.Feature.pInColor = color.Get();
			ev.Feature.pInOutput = output.Get();
			ev.pInDepth = v.depth.Get();
			ev.pInMotionVectors = motion.Get();
			ev.InJitterOffsetX = Halton(frame % 8 + 1, 2) - 0.5f;
			ev.InJitterOffsetY = Halton(frame % 8 + 1, 3) - 0.5f;
			ev.InRenderSubrectDimensions = { W, H };
			ev.InReset = frame == 0;
			ev.InMVScaleX = static_cast<float>(W);
			ev.InMVScaleY = static_cast<float>(H);
			const auto r = NGX_D3D11_EVALUATE_DLSS_EXT(ctx.Get(), v.handle, params, &ev);
			if (NVSDK_NGX_FAILED(r)) {
				++v.evalFail;
				v.lastFail = r;
			} else
				++v.evalOk;
		}
		if (timed) {
			ctx->End(t1.Get());
			ctx->End(disjoint.Get());
			D3D11_QUERY_DATA_TIMESTAMP_DISJOINT dj{};
			while (ctx->GetData(disjoint.Get(), &dj, sizeof(dj), 0) == S_FALSE) {}
			UINT64 a = 0, b = 0;
			while (ctx->GetData(t0.Get(), &a, sizeof(a), 0) == S_FALSE) {}
			while (ctx->GetData(t1.Get(), &b, sizeof(b), 0) == S_FALSE) {}
			if (!dj.Disjoint && dj.Frequency) {
				gpuMsSum += static_cast<double>(b - a) * 1000.0 / static_cast<double>(dj.Frequency);
				++gpuMsCount;
			}
		}
		++frame;
	}

	void Report(const char* a_phase)
	{
		for (auto& v : variants)
			REPORT("- [%s] evaluate %s: %d ok, %d failed%s (last fail 0x%08X)\n", a_phase, v.name, v.evalOk, v.evalFail, v.evalFail ? " FAILED" : "",
				v.lastFail);
		if (gpuMsCount)
			REPORT("- [%s] GPU time per frame (both variants, %ux%u): %.3f ms avg over %d samples\n", a_phase, W, H, gpuMsSum / gpuMsCount,
				gpuMsCount);
		for (auto& v : variants)
			v.evalOk = v.evalFail = 0;
		gpuMsSum = 0;
		gpuMsCount = 0;
	}

	void Shutdown()
	{
		for (auto& v : variants)
			if (v.handle)
				NVSDK_NGX_D3D11_ReleaseFeature(v.handle);
		if (params)
			NVSDK_NGX_D3D11_DestroyParameters(params);
		if (dev)
			NVSDK_NGX_D3D11_Shutdown1(dev.Get());
	}
};

// ============================================================================================================
// NVAPI on D3D11: G-SYNC query + Reflex calls
// ============================================================================================================
static void NVAPIChecks(ID3D11Device* a_dev)
{
	REPORT("\n## NVAPI on D3D11 (G-SYNC, Reflex)\n");
	const NvAPI_Status init = NvAPI_Initialize();
	REPORT("- NvAPI_Initialize: %d\n", init);
	if (init != NVAPI_OK)
		return;
	NvU32               driver = 0;
	NvAPI_ShortString   branch{};
	NvAPI_SYS_GetDriverAndBranchVersion(&driver, branch);
	REPORT("- driver %u.%02u (%s)\n", driver / 100, driver % 100, branch);

	ComPtr<IDXGIDevice>  dxgiDev;
	ComPtr<IDXGIAdapter> adapter;
	ComPtr<IDXGIFactory2> factory;
	a_dev->QueryInterface(IID_PPV_ARGS(&dxgiDev));
	dxgiDev->GetAdapter(&adapter);
	const HRESULT ph = adapter->GetParent(IID_PPV_ARGS(&factory));
	REPORT("- D3D11 device's DXGI factory (GetParent): hr 0x%08lX\n", static_cast<unsigned long>(ph));
	if (FAILED(ph))
		return;
	HWND                    hwnd = MakeWindow(L"nvspike D3D11 (G-SYNC query)", 640, 360);
	DXGI_SWAP_CHAIN_DESC1   sd{ 640, 360, DXGI_FORMAT_R8G8B8A8_UNORM, FALSE, { 1, 0 }, DXGI_USAGE_RENDER_TARGET_OUTPUT, 2, DXGI_SCALING_STRETCH,
						DXGI_SWAP_EFFECT_FLIP_DISCARD, DXGI_ALPHA_MODE_UNSPECIFIED, 0 };
	ComPtr<IDXGISwapChain1> sc;
	HRESULT                 hr = factory->CreateSwapChainForHwnd(a_dev, hwnd, &sd, nullptr, nullptr, &sc);
	REPORT("- D3D11 flip swap chain (system dxgi): hr 0x%08lX\n", static_cast<unsigned long>(hr));
	if (FAILED(hr))
		return;
	ComPtr<ID3D11DeviceContext> ctx;
	a_dev->GetImmediateContext(&ctx);
	ComPtr<ID3D11Texture2D> bb;
	sc->GetBuffer(0, IID_PPV_ARGS(&bb));

	NV_SET_SLEEP_MODE_PARAMS sm{};
	sm.version = NV_SET_SLEEP_MODE_PARAMS_VER;
	sm.bLowLatencyMode = 1;
	REPORT("- NvAPI_D3D_SetSleepMode(low latency on): %d\n", NvAPI_D3D_SetSleepMode(a_dev, &sm));
	NvAPI_Status sleepSt = NVAPI_OK, markSt = NVAPI_OK;
	for (NvU64 f = 1; f <= 60; ++f) {
		sleepSt = NvAPI_D3D_Sleep(a_dev);
		NV_LATENCY_MARKER_PARAMS m{};
		m.version = NV_LATENCY_MARKER_PARAMS_VER;
		m.frameID = f;
		m.markerType = SIMULATION_START;
		markSt = NvAPI_D3D_SetLatencyMarker(a_dev, &m);
		ComPtr<ID3D11RenderTargetView> rtv;
		a_dev->CreateRenderTargetView(bb.Get(), nullptr, &rtv);
		const float c[4]{ 0.1f, 0.1f, 0.3f, 1 };
		ctx->ClearRenderTargetView(rtv.Get(), c);
		m.markerType = PRESENT_START;
		NvAPI_D3D_SetLatencyMarker(a_dev, &m);
		sc->Present(1, 0);
		m.markerType = PRESENT_END;
		NvAPI_D3D_SetLatencyMarker(a_dev, &m);
		Pump();
	}
	REPORT("- NvAPI_D3D_Sleep (last of 60): %d, SetLatencyMarker (last): %d\n", sleepSt, markSt);
	NVDX_ObjectHandle h = nullptr;
	const NvAPI_Status hs = NvAPI_D3D_GetObjectHandleForResource(a_dev, bb.Get(), &h);
	BOOL               capable = FALSE, active = FALSE;
	const NvAPI_Status cs = NvAPI_D3D_IsGSyncCapable(a_dev, h, &capable);
	const NvAPI_Status as = NvAPI_D3D_IsGSyncActive(a_dev, h, &active);
	REPORT("- backbuffer handle: %d; IsGSyncCapable: status %d value %d; IsGSyncActive: status %d value %d\n", hs, cs, capable, as, active);
	DestroyWindow(hwnd);
	Pump();
}

// ============================================================================================================
// Streamline DLSS-G + Reflex + PCL on D3D12, with the NGX D3D11 run evaluating every frame (R1)
// ============================================================================================================
static void StreamlineRun(NGXRun& a_ngx)
{
	REPORT("\n## Streamline DLSS-G on D3D12 (+ NGX D3D11 alive and evaluating every frame)\n");
	using PFunCreateDXGIFactory2 = HRESULT WINAPI(UINT, REFIID, void**);
	using PFunD3D12CreateDevice = HRESULT WINAPI(IUnknown*, D3D_FEATURE_LEVEL, REFIID, void**);
	auto* slCreateDXGIFactory2 = SL<PFunCreateDXGIFactory2>("CreateDXGIFactory2");
	auto* slD3D12CreateDevice = SL<PFunD3D12CreateDevice>("D3D12CreateDevice");
	if (!slCreateDXGIFactory2 || !slD3D12CreateDevice) {
		REPORT("- interposer DXGI / D3D12 exports missing\n");
		return;
	}
	ComPtr<IDXGIFactory6> factory;
	HRESULT               hr = slCreateDXGIFactory2(0, IID_PPV_ARGS(&factory));
	ComPtr<IDXGIAdapter1> adapter;
	factory->EnumAdapterByGpuPreference(0, DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE, IID_PPV_ARGS(&adapter));
	DXGI_ADAPTER_DESC1 ad{};
	adapter->GetDesc1(&ad);
	REPORT("- interposer CreateDXGIFactory2: hr 0x%08lX; adapter %ls (vendor 0x%04X)\n", static_cast<unsigned long>(hr), ad.Description, ad.VendorId);
	sl::AdapterInfo ai{};
	ai.deviceLUID = reinterpret_cast<uint8_t*>(&ad.AdapterLuid);
	ai.deviceLUIDSizeInBytes = sizeof(LUID);
	REPORT("- slIsFeatureSupported: DLSS_G %d, Reflex %d, PCL %d (0 = eOk)\n", static_cast<int>(slIsFeatureSupported(sl::kFeatureDLSS_G, ai)),
		static_cast<int>(slIsFeatureSupported(sl::kFeatureReflex, ai)), static_cast<int>(slIsFeatureSupported(sl::kFeaturePCL, ai)));

	ComPtr<ID3D12Device> device;
	hr = slD3D12CreateDevice(adapter.Get(), D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&device));
	REPORT("- interposer D3D12CreateDevice: hr 0x%08lX\n", static_cast<unsigned long>(hr));
	if (FAILED(hr))
		return;
	REPORT("- slSetD3DDevice: %d\n", static_cast<int>(slSetD3DDevice(device.Get())));

	D3D12_COMMAND_QUEUE_DESC qd{ D3D12_COMMAND_LIST_TYPE_DIRECT };
	ComPtr<ID3D12CommandQueue> queue;
	device->CreateCommandQueue(&qd, IID_PPV_ARGS(&queue));
	constexpr UINT W = 1280, H = 720, kBuffers = 3;
	HWND           hwnd = MakeWindow(L"nvspike D3D12 (DLSS-G)", W, H);
	DXGI_SWAP_CHAIN_DESC1 sd{ W, H, DXGI_FORMAT_R8G8B8A8_UNORM, FALSE, { 1, 0 }, DXGI_USAGE_RENDER_TARGET_OUTPUT, kBuffers, DXGI_SCALING_STRETCH,
		DXGI_SWAP_EFFECT_FLIP_DISCARD, DXGI_ALPHA_MODE_UNSPECIFIED, 0 };
	ComPtr<IDXGISwapChain1> sc1;
	hr = factory->CreateSwapChainForHwnd(queue.Get(), hwnd, &sd, nullptr, nullptr, &sc1);
	REPORT("- D3D12 swap chain via interposer factory: hr 0x%08lX\n", static_cast<unsigned long>(hr));
	if (FAILED(hr))
		return;
	ComPtr<IDXGISwapChain4> sc;
	sc1.As(&sc);

	ComPtr<ID3D12DescriptorHeap> rtvHeap;
	D3D12_DESCRIPTOR_HEAP_DESC   hd{ D3D12_DESCRIPTOR_HEAP_TYPE_RTV, kBuffers };
	device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&rtvHeap));
	const UINT                rtvStep = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
	ComPtr<ID3D12Resource>    bbs[kBuffers];
	for (UINT i = 0; i < kBuffers; ++i) {
		sc->GetBuffer(i, IID_PPV_ARGS(&bbs[i]));
		D3D12_CPU_DESCRIPTOR_HANDLE h = rtvHeap->GetCPUDescriptorHandleForHeapStart();
		h.ptr += i * rtvStep;
		device->CreateRenderTargetView(bbs[i].Get(), nullptr, h);
	}
	// tagged inputs (content irrelevant to the API question): depth R32F, motion vectors RG16F, hudless = backbuffer format
	const auto makeTex = [&](DXGI_FORMAT f, ComPtr<ID3D12Resource>& out) {
		D3D12_HEAP_PROPERTIES hp{ D3D12_HEAP_TYPE_DEFAULT };
		D3D12_RESOURCE_DESC   rd{ D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, W, H, 1, 1, f, { 1, 0 }, D3D12_TEXTURE_LAYOUT_UNKNOWN, D3D12_RESOURCE_FLAG_NONE };
		return SUCCEEDED(device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd,
			D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, nullptr, IID_PPV_ARGS(&out)));
	};
	ComPtr<ID3D12Resource> depth, mvec, hudless;
	if (!makeTex(DXGI_FORMAT_R32_FLOAT, depth) || !makeTex(DXGI_FORMAT_R16G16_FLOAT, mvec) || !makeTex(DXGI_FORMAT_R8G8B8A8_UNORM, hudless)) {
		REPORT("- tagged input creation failed\n");
		return;
	}
	ComPtr<ID3D12CommandAllocator>    alloc;
	ComPtr<ID3D12GraphicsCommandList> list;
	device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&alloc));
	device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc.Get(), nullptr, IID_PPV_ARGS(&list));
	list->Close();
	ComPtr<ID3D12Fence> fence;
	device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence));
	HANDLE  fenceEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
	UINT64  fenceValue = 0;

	sl::ReflexOptions ro{};
	ro.mode = sl::ReflexMode::eLowLatency;
	REPORT("- slReflexSetOptions(low latency): %d\n", static_cast<int>(slReflexSetOptions(ro)));
	const sl::ViewportHandle viewport(0);
	uint32_t                 frameIndex = 0;

	for (uint32_t gen : { 1u, 2u, 3u }) {
		sl::DLSSGOptions o{};
		o.mode = sl::DLSSGMode::eOn;
		o.numFramesToGenerate = gen;
		o.numBackBuffers = kBuffers;
		o.colorWidth = W;
		o.colorHeight = H;
		o.mvecDepthWidth = W;
		o.mvecDepthHeight = H;
		REPORT("\n### %ux (numFramesToGenerate %u)\n- slDLSSGSetOptions: %d\n", gen + 1, gen, static_cast<int>(slDLSSGSetOptions(viewport, o)));
		const auto t0 = std::chrono::steady_clock::now();
		int        presentFail = 0, tagFail = 0, constFail = 0;
		for (int i = 0; i < 300; ++i, ++frameIndex) {
			sl::FrameToken* token = nullptr;
			slGetNewFrameToken(token, &frameIndex);
			slReflexSleep(*token);
			slPCLSetMarker(sl::PCLMarker::eSimulationStart, *token);
			sl::Constants c{};
			const float   ident[16]{ 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1 };
			std::memcpy(&c.cameraViewToClip, ident, sizeof(ident));
			std::memcpy(&c.clipToCameraView, ident, sizeof(ident));
			std::memcpy(&c.clipToLensClip, ident, sizeof(ident));
			std::memcpy(&c.clipToPrevClip, ident, sizeof(ident));
			std::memcpy(&c.prevClipToClip, ident, sizeof(ident));
			c.jitterOffset = { 0, 0 };
			c.mvecScale = { 1, 1 };
			c.cameraPinholeOffset = { 0, 0 };
			c.cameraPos = { 0, 0, 0 };
			c.cameraUp = { 0, 1, 0 };
			c.cameraRight = { 1, 0, 0 };
			c.cameraFwd = { 0, 0, 1 };
			c.cameraNear = 1.0f;
			c.cameraFar = 10000.0f;
			c.cameraFOV = 1.2f;
			c.cameraAspectRatio = static_cast<float>(W) / H;
			c.depthInverted = sl::Boolean::eFalse;
			c.cameraMotionIncluded = sl::Boolean::eTrue;
			c.motionVectors3D = sl::Boolean::eFalse;
			c.reset = i == 0 ? sl::Boolean::eTrue : sl::Boolean::eFalse;
			if (slSetConstants(c, *token, viewport) != sl::Result::eOk)
				++constFail;
			slPCLSetMarker(sl::PCLMarker::eSimulationEnd, *token);
			slPCLSetMarker(sl::PCLMarker::eRenderSubmitStart, *token);

			// D3D11 NGX evaluate in the same frame (R1)
			a_ngx.Frame();

			alloc->Reset();
			list->Reset(alloc.Get(), nullptr);
			const UINT             bi = sc->GetCurrentBackBufferIndex();
			D3D12_RESOURCE_BARRIER b{};
			b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
			b.Transition.pResource = bbs[bi].Get();
			b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
			b.Transition.StateBefore = D3D12_RESOURCE_STATE_PRESENT;
			b.Transition.StateAfter = D3D12_RESOURCE_STATE_RENDER_TARGET;
			list->ResourceBarrier(1, &b);
			D3D12_CPU_DESCRIPTOR_HANDLE h = rtvHeap->GetCPUDescriptorHandleForHeapStart();
			h.ptr += bi * rtvStep;
			const float t = static_cast<float>(frameIndex) * 0.05f;
			const float col[4]{ 0.5f + 0.5f * std::sin(t), 0.3f, 0.5f + 0.5f * std::cos(t), 1 };
			list->ClearRenderTargetView(h, col, 0, nullptr);
			std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
			list->ResourceBarrier(1, &b);
			const uint32_t srvState = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
			sl::Resource   rd(sl::ResourceType::eTex2d, depth.Get(), srvState), rm(sl::ResourceType::eTex2d, mvec.Get(), srvState),
				rh(sl::ResourceType::eTex2d, hudless.Get(), srvState);
			const sl::ResourceTag tags[3]{ { &rd, sl::kBufferTypeDepth, sl::ResourceLifecycle::eValidUntilPresent },
				{ &rm, sl::kBufferTypeMotionVectors, sl::ResourceLifecycle::eValidUntilPresent },
				{ &rh, sl::kBufferTypeHUDLessColor, sl::ResourceLifecycle::eValidUntilPresent } };
			if (slSetTagForFrame(*token, viewport, tags, 3, reinterpret_cast<sl::CommandBuffer*>(list.Get())) != sl::Result::eOk)
				++tagFail;
			list->Close();
			ID3D12CommandList* lists[1]{ list.Get() };
			queue->ExecuteCommandLists(1, lists);
			slPCLSetMarker(sl::PCLMarker::eRenderSubmitEnd, *token);
			slPCLSetMarker(sl::PCLMarker::ePresentStart, *token);
			if (FAILED(sc->Present(0, 0)))
				++presentFail;
			slPCLSetMarker(sl::PCLMarker::ePresentEnd, *token);
			queue->Signal(fence.Get(), ++fenceValue);
			if (fence->GetCompletedValue() < fenceValue) {
				fence->SetEventOnCompletion(fenceValue, fenceEvent);
				WaitForSingleObject(fenceEvent, 2000);
			}
			Pump();
		}
		const double secs = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
		sl::DLSSGState st{};
		const auto     gs = slDLSSGGetState(viewport, st, &o);
		REPORT("- 300 rendered frames in %.2f s (%.1f rendered fps); Present failures %d, tag failures %d, constant failures %d\n", secs, 300 / secs,
			presentFail, tagFail, constFail);
		REPORT("- slDLSSGGetState: %d; status 0x%X, numFramesToGenerateMax %u, numFramesActuallyPresented %u, estimated VRAM %.1f MB, min size %u\n",
			static_cast<int>(gs), static_cast<unsigned>(st.status), st.numFramesToGenerateMax, st.numFramesActuallyPresented,
			static_cast<double>(st.estimatedVRAMUsageInBytes) / (1024.0 * 1024.0), st.minWidthOrHeight);
		sl::ReflexState rs{};
		slReflexGetState(rs);
		double lat = 0;
		int    n = 0;
		for (const auto& r : rs.frameReport)
			if (r.gpuRenderEndTime > r.simStartTime && r.simStartTime) {
				lat += static_cast<double>(r.gpuRenderEndTime - r.simStartTime) / 1000.0;
				++n;
			}
		REPORT("- Reflex: low latency available %d, report available %d, PC latency (sim start -> GPU render end) %.2f ms avg over %d frames\n",
			rs.lowLatencyAvailable, rs.latencyReportAvailable, n ? lat / n : 0.0, n);
		a_ngx.Report(gen == 1 ? "during 2x" : gen == 2 ? "during 3x" : "during 4x");
	}
	sl::DLSSGOptions off{};
	off.mode = sl::DLSSGMode::eOff;
	slDLSSGSetOptions(viewport, off);
	queue->Signal(fence.Get(), ++fenceValue);
	fence->SetEventOnCompletion(fenceValue, fenceEvent);
	WaitForSingleObject(fenceEvent, 2000);
	CloseHandle(fenceEvent);
	DestroyWindow(hwnd);
	Pump();
}

int wmain(int argc, wchar_t** argv)
{
	std::setvbuf(stdout, nullptr, _IONBF, 0);  // unbuffered: a crash must not eat the report
	wchar_t exe[MAX_PATH]{};
	GetModuleFileNameW(nullptr, exe, MAX_PATH);
	g_exeDir = exe;
	g_exeDir.resize(g_exeDir.find_last_of(L"\\/"));
	g_nvDir = g_exeDir;  // plugin / NGX DLL path = exe folder (brief step 1)

	// negative case (Review Focus 1): NGX pointed at an empty folder, run as its own process so nothing else is loaded
	if (argc > 1 && std::wstring(argv[1]) == L"--negative") {
		REPORT("\n## Negative case: NGX with an empty DLL folder (separate process)\n");
		NGXRun ngx;
		const bool ok = ngx.Init(g_exeDir + L"\\empty");
		REPORT("- result: DLSS %s\n", ok ? "AVAILABLE (NGX found a DLL elsewhere, e.g. the driver store)" : "unavailable (as expected)");
		ngx.Shutdown();
		return 0;
	}

	REPORT("# nvspike report (DLSS Step 0)\n\nNVIDIA DLLs from %ls\n\n## Streamline init\n", g_nvDir.c_str());
	// 1. Streamline first, before any DXGI / D3D call (ProgrammingGuideReflex.md:29)
	const std::wstring interposer = g_nvDir + L"\\sl.interposer.dll";
	const bool         signedOk = sl::security::verifyEmbeddedSignature(interposer.c_str());
	REPORT("- sl.interposer.dll NVIDIA signature: %s\n", signedOk ? "verified" : "NOT VERIFIED");
	if (signedOk)
		g_sl = LoadLibraryW(interposer.c_str());
	REPORT("- LoadLibrary sl.interposer.dll: %s\n", g_sl ? "ok" : "FAILED");
	const sl::Feature features[3]{ sl::kFeatureDLSS_G, sl::kFeatureReflex, sl::kFeaturePCL };
	const wchar_t*    pluginPaths[1]{ g_nvDir.c_str() };
	sl::Preferences   pref{};
	pref.logLevel = sl::LogLevel::eDefault;
	pref.logMessageCallback = SLLog;
	pref.pathsToPlugins = pluginPaths;
	pref.numPathsToPlugins = 1;
	const bool proxy = argc > 1 && std::wstring(argv[1]) == L"--proxy";  // eUseDXGIFactoryProxy: SL wraps its own factory instead of patching the system DXGI v-table
	pref.flags = sl::PreferenceFlags::eDisableCLStateTracking | sl::PreferenceFlags::eUseFrameBasedResourceTagging |
	             (proxy ? sl::PreferenceFlags::eUseDXGIFactoryProxy : sl::PreferenceFlags{});  // no OTA: pinned binaries only
	REPORT("- DXGI mode: %s\n", proxy ? "eUseDXGIFactoryProxy (system factory untouched)" : "default (SL patches DXGI v-tables)");
	pref.featuresToLoad = features;
	pref.numFeaturesToLoad = 3;
	pref.engine = sl::EngineType::eCustom;
	pref.engineVersion = "spike";
	pref.projectId = kProjectId;
	pref.renderAPI = sl::RenderAPI::eD3D12;
	const auto init = slInit(pref, sl::kSDKVersion);
	REPORT("- slInit (D3D12, DLSS_G + Reflex + PCL): %d (0 = eOk)\n", static_cast<int>(init));
	sl::FeatureRequirements req{};
	const auto              rr = slGetFeatureRequirements(sl::kFeatureDLSS_G, req);
	const auto              fl = static_cast<uint32_t>(req.flags);
	REPORT("- slGetFeatureRequirements(DLSS_G): %d; flags 0x%X: D3D11 %s, D3D12 %s, Vulkan %s, VSync off required %s, HW scheduling required %s\n",
		static_cast<int>(rr), fl, fl & 1 ? "yes" : "no", fl & 2 ? "yes" : "no", fl & 4 ? "yes" : "no", fl & 8 ? "yes" : "no", fl & 16 ? "yes" : "no");
	REPORT("- driver detected %u.%u.%u, required %u.%u.%u; OS detected %u.%u.%u, required %u.%u.%u\n", req.driverVersionDetected.major,
		req.driverVersionDetected.minor, req.driverVersionDetected.build, req.driverVersionRequired.major, req.driverVersionRequired.minor,
		req.driverVersionRequired.build, req.osVersionDetected.major, req.osVersionDetected.minor, req.osVersionDetected.build,
		req.osVersionRequired.major, req.osVersionRequired.minor, req.osVersionRequired.build);

	// 2. NGX DLSS on a D3D11 device made by the system d3d11 (never the interposer's)
	REPORT("\n## NGX DLSS on D3D11\n");
	NGXRun     ngx;
	const bool ngxOk = ngx.Init(g_nvDir);
	for (int i = 0; i < 120; ++i)
		ngx.Frame();
	ngx.Report("alone, 120 frames");

	// 3 + 4. Streamline DLSS-G on D3D12 while NGX keeps evaluating on D3D11
	if (init == sl::Result::eOk)
		StreamlineRun(ngx);

	// 5. NVAPI on the D3D11 device
	if (ngx.dev)
		NVAPIChecks(ngx.dev.Get());

	ngx.Shutdown();
	if (g_sl)
		slShutdown();
	REPORT("\n## Verdict inputs\n- NGX D3D11 ready: %s\n- Streamline init: %s\n(R1 passes when every evaluate above succeeded during 2x / 3x / 4x and DLSS-G "
		   "presented without failures.)\n",
		ngxOk ? "yes" : "no", init == sl::Result::eOk ? "yes" : "no");
	return 0;
}
