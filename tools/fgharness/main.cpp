// fgharness: standalone test of LiteShaders' frame-generation presenter (src/FrameGen/*.cpp) with no game
// (plan docs/superpowers/plans/2026-12-05-dlss-phase3-framegen.md, Tasks 3 and 5).
// What it checks, printing PASS / FAIL lines (exit code 1 on any FAIL):
//   default run   Streamline loads, FrameGen::Proxy::Create makes a D3D11 device + D3D12 proxy swap chain, 300 frames
//                 present, ResizeBuffers to 1600x900 + 100 frames, GetBuffer refcounts balance, QueryInterface for
//                 IDXGISwapChain1 is refused, GetDesc follows the resize.
//   --fail-at X   Create must fail cleanly at stage X (sl-load, d3d11, d3d12, swapchain, interop): E_FAIL, the stage named
//                 in LastError(), no proxy active, no out pointers written.
// The NVIDIA DLLs sit next to the exe (xmake after_build). Run: fgharness.exe [--fail-at <stage>]
#include <Windows.h>
#include <d3d11.h>
#include <dxgi1_6.h>
#include <wrl/client.h>

#include <cmath>
#include <cstdio>
#include <string>

#include "FrameGen/Proxy.h"
#include "FrameGen/Streamline.h"

using Microsoft::WRL::ComPtr;

namespace
{
	int g_fail = 0;

	void Check(bool a_ok, const char* a_what)
	{
		std::printf("%s %s\n", a_ok ? "PASS" : "FAIL", a_what);
		g_fail += a_ok ? 0 : 1;
	}

	void LogLine(int a_level, const char* a_text)
	{
		std::printf("  [%s] %s\n", a_level == 0 ? "info" : a_level == 1 ? "warn" : "error", a_text);
	}

	void Pump()
	{
		MSG m;
		while (PeekMessageW(&m, nullptr, 0, 0, PM_REMOVE)) {
			TranslateMessage(&m);
			DispatchMessageW(&m);
		}
	}

	HWND MakeWindow(int a_w, int a_h)
	{
		WNDCLASSW wc{};
		wc.lpfnWndProc = DefWindowProcW;
		wc.hInstance = GetModuleHandleW(nullptr);
		wc.lpszClassName = L"fgharness";
		RegisterClassW(&wc);
		RECT r{ 0, 0, a_w, a_h };
		AdjustWindowRect(&r, WS_OVERLAPPEDWINDOW, FALSE);
		HWND h = CreateWindowW(L"fgharness", L"fgharness (LiteShaders frame generation presenter)", WS_OVERLAPPEDWINDOW | WS_VISIBLE,
			CW_USEDEFAULT, CW_USEDEFAULT, r.right - r.left, r.bottom - r.top, nullptr, nullptr, wc.hInstance, nullptr);
		Pump();
		return h;
	}

	std::wstring ExeDir()
	{
		wchar_t p[MAX_PATH]{};
		GetModuleFileNameW(nullptr, p, MAX_PATH);
		std::wstring s(p);
		return s.substr(0, s.find_last_of(L"\\/"));
	}

	ULONG Refs(IUnknown* a_obj)
	{
		a_obj->AddRef();
		return a_obj->Release();
	}

	// D3D11 side of one frame: clear the proxy's backbuffer to a frame-varying colour, then Present
	bool Frame(IDXGISwapChain* a_sc, ID3D11Device* a_dev, ID3D11DeviceContext* a_ctx, int a_i)
	{
		ComPtr<ID3D11Texture2D> bb;
		if (FAILED(a_sc->GetBuffer(0, IID_PPV_ARGS(&bb))))
			return false;
		ComPtr<ID3D11RenderTargetView> rtv;
		if (FAILED(a_dev->CreateRenderTargetView(bb.Get(), nullptr, &rtv)))
			return false;
		const float t = static_cast<float>(a_i) * 0.05f;
		const float col[4]{ 0.5f + 0.5f * std::sin(t), 0.25f, 0.5f + 0.5f * std::cos(t), 1.0f };
		a_ctx->ClearRenderTargetView(rtv.Get(), col);
		Pump();
		return SUCCEEDED(a_sc->Present(1, 0));
	}
}

int main(int argc, char** argv)
{
	const std::string failAt = argc > 2 && std::string(argv[1]) == "--fail-at" ? argv[2] : "";
	FrameGen::SetLogger(LogLine);
	HWND hwnd = MakeWindow(1280, 720);

	const bool slOk = FrameGen::SL::Load(ExeDir());
	Check(slOk || failAt == "sl-load", "Streamline loaded (signature verified, slInit ok)");
	if (!failAt.empty())
		FrameGen::Proxy::ForceFailAt(failAt.c_str());

	FrameGen::Proxy::Desc d{};
	d.adapter = nullptr;
	d.driverType = D3D_DRIVER_TYPE_HARDWARE;
	d.flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT;
	d.sdkVersion = D3D11_SDK_VERSION;
	d.swapChain.BufferDesc.Width = 1280;
	d.swapChain.BufferDesc.Height = 720;
	d.swapChain.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
	d.swapChain.SampleDesc.Count = 1;
	d.swapChain.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
	d.swapChain.BufferCount = 1;  // the game asks for a legacy blt-model chain; the proxy hides the real one
	d.swapChain.OutputWindow = hwnd;
	d.swapChain.Windowed = TRUE;
	d.swapChain.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;

	IDXGISwapChain*      sc = nullptr;
	ID3D11Device*        dev = nullptr;
	ID3D11DeviceContext* ctx = nullptr;
	D3D_FEATURE_LEVEL    fl{};
	const HRESULT        hr = FrameGen::Proxy::Create(d, &sc, &dev, &fl, &ctx);

	if (!failAt.empty()) {
		Check(hr == E_FAIL, "forced failure returns E_FAIL");
		Check(FrameGen::Proxy::LastError().find(failAt) != std::string::npos, "LastError names the failed stage");
		Check(!FrameGen::Proxy::Active(), "no proxy active after a failed Create");
		Check(!sc && !dev && !ctx, "no out pointer written after a failed Create");
		std::printf("LastError: %s\n%s\n", FrameGen::Proxy::LastError().c_str(), g_fail ? "RESULT FAIL" : "RESULT PASS");
		return g_fail ? 1 : 0;
	}

	Check(SUCCEEDED(hr) && sc && dev && ctx, "Proxy::Create succeeded");
	if (FAILED(hr) || !sc) {
		std::printf("LastError: %s\nRESULT FAIL\n", FrameGen::Proxy::LastError().c_str());
		return 1;
	}
	Check(FrameGen::Proxy::Active(), "proxy active");

	ComPtr<IDXGISwapChain1> sc1;
	Check(sc->QueryInterface(IID_PPV_ARGS(&sc1)) == E_NOINTERFACE && !sc1, "QueryInterface(IDXGISwapChain1) refused");

	ComPtr<ID3D11Texture2D> a, b, c;
	sc->GetBuffer(0, IID_PPV_ARGS(&a));
	const ULONG ra = Refs(a.Get());
	sc->GetBuffer(0, IID_PPV_ARGS(&b));
	Check(Refs(a.Get()) == ra + 1, "GetBuffer adds one reference");
	b.Reset();
	Check(Refs(a.Get()) == ra, "releasing a GetBuffer result returns the count");
	a.Reset();

	ComPtr<ID3D11Device> fromChain;
	Check(SUCCEEDED(sc->GetDevice(IID_PPV_ARGS(&fromChain))) && fromChain.Get() == dev, "GetDevice returns the D3D11 device");
	fromChain.Reset();

	int bad = 0;
	for (int i = 0; i < 300; ++i)
		bad += Frame(sc, dev, ctx, i) ? 0 : 1;
	Check(bad == 0, "300 frames presented through the proxy");

	Check(SUCCEEDED(sc->ResizeBuffers(0, 1600, 900, DXGI_FORMAT_UNKNOWN, 0)), "ResizeBuffers(0, 1600x900)");
	DXGI_SWAP_CHAIN_DESC desc{};
	sc->GetDesc(&desc);
	Check(desc.BufferDesc.Width == 1600 && desc.BufferDesc.Height == 900, "GetDesc follows the resize");
	sc->GetBuffer(0, IID_PPV_ARGS(&c));
	D3D11_TEXTURE2D_DESC td{};
	if (c)
		c->GetDesc(&td);
	Check(td.Width == 1600 && td.Height == 900, "backbuffer recreated at the new size");
	c.Reset();
	bad = 0;
	for (int i = 0; i < 100; ++i)
		bad += Frame(sc, dev, ctx, i) ? 0 : 1;
	Check(bad == 0, "100 frames after the resize");

	std::printf("proxy bytes created: %llu\n%s\n", static_cast<unsigned long long>(FrameGen::Proxy::BytesCreated()),
		g_fail ? "RESULT FAIL" : "RESULT PASS");
	return g_fail ? 1 : 0;
}
