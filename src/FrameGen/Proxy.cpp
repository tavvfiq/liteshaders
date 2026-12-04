// FrameGen/Proxy.cpp: D3D12 proxy swap chain for frame generation (see Proxy.h). Structure follows Bottled Community
// Shaders' DX12SwapChain (src/Features/Upscaling/DX12SwapChain.cpp): shared D3D11 texture opened on D3D12, one shared
// fence used in both directions, copy + present on a D3D12 direct queue. Differences: the real swap chain is created
// through Streamline's interposer factory (DLSS-G intercepts its Present), 3 real buffers (spike-proven count), no
// d3dx12.h (barriers written out), and every failure unwinds to "no proxy" so the caller can fall back to plain D3D11.
#include "FrameGen/Proxy.h"

#include <d3d11_4.h>
#include <dxgi1_6.h>
#include <wrl/client.h>

#include <format>
#include <set>
#include <string>

#include "FrameGen/Streamline.h"

using Microsoft::WRL::ComPtr;

namespace FrameGen::Proxy
{
	namespace
	{
		constexpr UINT kBuffers = 3;

		// ---- presenter state (one per process: the game makes one swap chain) ----
		struct State
		{
			ComPtr<ID3D11Device5>        dev11;
			ComPtr<ID3D11DeviceContext4> ctx11;
			ComPtr<ID3D12Device>         dev12;
			ComPtr<ID3D12CommandQueue>   queue;
			ComPtr<ID3D12CommandAllocator>     alloc[kBuffers];
			ComPtr<ID3D12GraphicsCommandList>  list[kBuffers];
			ComPtr<IDXGISwapChain4>      chain;
			ComPtr<ID3D12Resource>       real[kBuffers];
			ComPtr<ID3D12Fence>          fence12;
			ComPtr<ID3D11Fence>          fence11;
			UINT64                       fenceValue = 0;
			UINT64                       bufferFence[kBuffers]{};
			ComPtr<ID3D11Texture2D>      shared11;  // the game's backbuffer
			ComPtr<ID3D12Resource>       shared12;
			std::uint64_t                sharedBytes = 0;
			DXGI_SWAP_CHAIN_DESC         gameDesc{};  // what GetDesc reports (size / format follow resizes)
			DXGI_FORMAT                  format = DXGI_FORMAT_R8G8B8A8_UNORM;
			bool                         tearing = false;
			UINT                         chainFlags = 0;
		};

		State*        g = nullptr;
		bool          g_active = false;
		std::string   g_error;
		std::string   g_forceFail;
		PresentHook   g_hook = nullptr;
		std::uint64_t g_bytes = 0;

		std::uint64_t BytesOf(DXGI_FORMAT, UINT a_w, UINT a_h) { return 4ull * a_w * a_h; }  // every proxy format is 4 B/px

		DXGI_FORMAT StripSrgb(DXGI_FORMAT a_f)
		{
			switch (a_f) {
			case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
				return DXGI_FORMAT_R8G8B8A8_UNORM;
			case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
				return DXGI_FORMAT_B8G8R8A8_UNORM;
			default:
				return a_f;
			}
		}

		void Barrier(ID3D12GraphicsCommandList* a_list, ID3D12Resource* a_res, D3D12_RESOURCE_STATES a_from, D3D12_RESOURCE_STATES a_to)
		{
			D3D12_RESOURCE_BARRIER b{};
			b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
			b.Transition.pResource = a_res;
			b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
			b.Transition.StateBefore = a_from;
			b.Transition.StateAfter = a_to;
			a_list->ResourceBarrier(1, &b);
		}

		// CPU wait until D3D12 finished everything submitted so far (resize, shutdown of buffers)
		void WaitIdle()
		{
			if (!g || !g->queue || !g->fence12)
				return;
			const UINT64 v = ++g->fenceValue;
			if (SUCCEEDED(g->queue->Signal(g->fence12.Get(), v)) && g->fence12->GetCompletedValue() < v)
				g->fence12->SetEventOnCompletion(v, nullptr);  // nullptr event: blocks until reached
		}

		bool GetRealBuffers()
		{
			for (UINT i = 0; i < kBuffers; ++i)
				if (FAILED(g->chain->GetBuffer(i, IID_PPV_ARGS(&g->real[i]))))
					return false;
			return true;
		}

		bool MakeSharedBackbuffer(UINT a_w, UINT a_h)
		{
			if (g->shared11)
				ReleaseBytes(g->sharedBytes);
			g->shared11.Reset();
			g->shared12.Reset();
			ComPtr<ID3D12Resource> r12;
			ID3D11Texture2D*       t = SharedTexture(g->format, a_w, a_h, D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS,
					  "backbuffer (shared)", &r12);
			if (!t)
				return false;
			g->shared11.Attach(t);
			g->shared12 = r12;
			g->sharedBytes = BytesOf(g->format, a_w, a_h);
			return true;
		}

		bool Stage(const char* a_stage, bool a_ok, const std::string& a_detail)
		{
			if (a_ok && g_forceFail != a_stage)
				return true;
			g_error = std::format("{}: {}", a_stage, a_ok ? "forced failure (harness)" : a_detail);
			return false;
		}

		// ---- the IDXGISwapChain the game sees ----
		struct SwapChainProxy final : IDXGISwapChain
		{
			std::set<std::string> refusedIids;
			ULONG                 refs = 1;

			HRESULT STDMETHODCALLTYPE QueryInterface(REFIID a_iid, void** a_out) override
			{
				if (!a_out)
					return E_POINTER;
				*a_out = nullptr;
				if (a_iid == __uuidof(IUnknown) || a_iid == __uuidof(IDXGIObject) || a_iid == __uuidof(IDXGIDeviceSubObject) ||
					a_iid == __uuidof(IDXGISwapChain)) {
					AddRef();
					*a_out = static_cast<IDXGISwapChain*>(this);
					return S_OK;
				}
				// IDXGISwapChain1+ would expose a vtable this object does not have (Bottled refuses the same)
				wchar_t text[64]{};
				StringFromGUID2(a_iid, text, 64);
				char narrow[64]{};
				WideCharToMultiByte(CP_UTF8, 0, text, -1, narrow, 64, nullptr, nullptr);
				if (refusedIids.insert(narrow).second)
					Log(1, std::format("proxy swap chain: QueryInterface {} refused (only IDXGISwapChain is implemented)", narrow));
				return E_NOINTERFACE;
			}
			ULONG STDMETHODCALLTYPE AddRef() override { return ++refs; }
			// the proxy lives for the process (the game never recreates its swap chain); the count is kept for callers
			ULONG STDMETHODCALLTYPE Release() override { return refs > 1 ? --refs : 1; }

			HRESULT STDMETHODCALLTYPE SetPrivateData(REFGUID a_n, UINT a_s, const void* a_d) override { return g->chain->SetPrivateData(a_n, a_s, a_d); }
			HRESULT STDMETHODCALLTYPE SetPrivateDataInterface(REFGUID a_n, const IUnknown* a_u) override { return g->chain->SetPrivateDataInterface(a_n, a_u); }
			HRESULT STDMETHODCALLTYPE GetPrivateData(REFGUID a_n, UINT* a_s, void* a_d) override { return g->chain->GetPrivateData(a_n, a_s, a_d); }
			HRESULT STDMETHODCALLTYPE GetParent(REFIID a_iid, void** a_out) override { return g->chain->GetParent(a_iid, a_out); }
			// the game asks for its D3D11 device (or IDXGIDevice): answer from the D3D11 device, never the D3D12 queue
			HRESULT STDMETHODCALLTYPE GetDevice(REFIID a_iid, void** a_out) override { return g->dev11->QueryInterface(a_iid, a_out); }

			HRESULT STDMETHODCALLTYPE Present(UINT a_sync, UINT a_flags) override;
			HRESULT STDMETHODCALLTYPE GetBuffer(UINT a_buffer, REFIID a_iid, void** a_out) override
			{
				if (!a_out)
					return E_POINTER;
				*a_out = nullptr;
				if (a_buffer != 0 || !g->shared11)
					return DXGI_ERROR_INVALID_CALL;
				return g->shared11->QueryInterface(a_iid, a_out);  // owned reference for the caller (Bottled fix)
			}
			HRESULT STDMETHODCALLTYPE SetFullscreenState(BOOL a_full, IDXGIOutput* a_target) override { return g->chain->SetFullscreenState(a_full, a_target); }
			HRESULT STDMETHODCALLTYPE GetFullscreenState(BOOL* a_full, IDXGIOutput** a_target) override { return g->chain->GetFullscreenState(a_full, a_target); }
			HRESULT STDMETHODCALLTYPE GetDesc(DXGI_SWAP_CHAIN_DESC* a_desc) override
			{
				if (!a_desc)
					return E_POINTER;
				*a_desc = g->gameDesc;
				return S_OK;
			}
			HRESULT STDMETHODCALLTYPE ResizeBuffers(UINT a_count, UINT a_w, UINT a_h, DXGI_FORMAT a_format, UINT a_flags) override;
			HRESULT STDMETHODCALLTYPE ResizeTarget(const DXGI_MODE_DESC* a_mode) override { return g->chain->ResizeTarget(a_mode); }
			HRESULT STDMETHODCALLTYPE GetContainingOutput(IDXGIOutput** a_out) override { return g->chain->GetContainingOutput(a_out); }
			HRESULT STDMETHODCALLTYPE GetFrameStatistics(DXGI_FRAME_STATISTICS* a_s) override { return g->chain->GetFrameStatistics(a_s); }
			HRESULT STDMETHODCALLTYPE GetLastPresentCount(UINT* a_c) override { return g->chain->GetLastPresentCount(a_c); }
		};

		SwapChainProxy* g_proxy = nullptr;

		// Bottled DX12SwapChain::Present order: D3D11 -> D3D12 handoff, copy, hook, present, D3D12 -> D3D11 handoff
		HRESULT SwapChainProxy::Present(UINT a_sync, UINT a_flags)
		{
			if (a_flags & DXGI_PRESENT_TEST)
				return g->chain->Present(0, DXGI_PRESENT_TEST);
			if (!g->shared12)  // a failed resize left no backbuffer: show the last frame, never record on null
				return g->chain->Present(a_sync, 0);
			const UINT64 ready = ++g->fenceValue;
			if (FAILED(g->ctx11->Signal(g->fence11.Get(), ready)) || FAILED(g->queue->Wait(g->fence12.Get(), ready)))
				return DXGI_ERROR_DEVICE_REMOVED;

			const UINT i = g->chain->GetCurrentBackBufferIndex();
			if (g->bufferFence[i] && g->fence12->GetCompletedValue() < g->bufferFence[i])
				g->fence12->SetEventOnCompletion(g->bufferFence[i], nullptr);  // this buffer's previous frame is done
			auto* list = g->list[i].Get();
			if (FAILED(g->alloc[i]->Reset()) || FAILED(list->Reset(g->alloc[i].Get(), nullptr)))
				return DXGI_ERROR_DEVICE_REMOVED;

			Barrier(list, g->shared12.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE);
			Barrier(list, g->real[i].Get(), D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_COPY_DEST);
			list->CopyResource(g->real[i].Get(), g->shared12.Get());
			Barrier(list, g->real[i].Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PRESENT);
			Barrier(list, g->shared12.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON);

			UINT sync = a_sync;
			if (g_hook)
				g_hook(list, sync);  // DLSS-G tags, VSync rule (tools/test_framegen_math.py sync_interval)
			if (FAILED(list->Close()))
				return DXGI_ERROR_DEVICE_REMOVED;
			ID3D12CommandList* lists[1]{ list };
			g->queue->ExecuteCommandLists(1, lists);

			const UINT    flags = sync == 0 && g->tearing ? (a_flags | DXGI_PRESENT_ALLOW_TEARING) : (a_flags & ~DXGI_PRESENT_ALLOW_TEARING);
			const HRESULT hr = g->chain->Present(sync, flags);

			const UINT64 done = ++g->fenceValue;
			g->queue->Signal(g->fence12.Get(), done);
			g->bufferFence[i] = done;
			g->ctx11->Wait(g->fence11.Get(), done);  // D3D11 must not rewrite shared textures while D3D12 reads them
			return hr;
		}

		HRESULT SwapChainProxy::ResizeBuffers(UINT, UINT a_w, UINT a_h, DXGI_FORMAT a_format, UINT)
		{
			WaitIdle();
			for (auto& r : g->real)
				r.Reset();
			for (auto& v : g->bufferFence)
				v = 0;
			const DXGI_FORMAT f = a_format == DXGI_FORMAT_UNKNOWN ? DXGI_FORMAT_UNKNOWN : StripSrgb(a_format);
			const HRESULT     hr = g->chain->ResizeBuffers(kBuffers, a_w, a_h, f, g->chainFlags);  // count stays 3 whatever the game asks
			if (FAILED(hr)) {
				Log(2, std::format("proxy ResizeBuffers({}x{}) failed: {:#x}", a_w, a_h, static_cast<std::uint32_t>(hr)));
				GetRealBuffers();
				return hr;
			}
			DXGI_SWAP_CHAIN_DESC1 d1{};
			g->chain->GetDesc1(&d1);
			if (!GetRealBuffers())
				return DXGI_ERROR_DEVICE_REMOVED;
			const bool changed = d1.Width != g->gameDesc.BufferDesc.Width || d1.Height != g->gameDesc.BufferDesc.Height || d1.Format != g->format;
			g->format = d1.Format;
			g->gameDesc.BufferDesc.Width = d1.Width;
			g->gameDesc.BufferDesc.Height = d1.Height;
			g->gameDesc.BufferDesc.Format = d1.Format;
			if (changed && !MakeSharedBackbuffer(d1.Width, d1.Height))
				return E_OUTOFMEMORY;
			Log(0, std::format("proxy resized to {}x{} (format {})", d1.Width, d1.Height, static_cast<int>(d1.Format)));
			return S_OK;
		}

		void Teardown()
		{
			if (g) {
				WaitIdle();
				delete g;
				g = nullptr;
			}
			g_bytes = 0;
		}
	}

	// ---- shared textures (Bottled WrappedResource): created on D3D11 with an NT handle, opened on D3D12 ----
	ID3D11Texture2D* SharedTexture(DXGI_FORMAT a_format, UINT a_w, UINT a_h, UINT a_bind, const char* a_name, ID3D12Resource** a_out12)
	{
		if (!g || !g->dev11 || !g->dev12 || !a_out12)
			return nullptr;
		*a_out12 = nullptr;
		D3D11_TEXTURE2D_DESC d{};
		d.Width = a_w;
		d.Height = a_h;
		d.MipLevels = 1;
		d.ArraySize = 1;
		d.Format = a_format;
		d.SampleDesc.Count = 1;
		d.BindFlags = a_bind;
		d.MiscFlags = D3D11_RESOURCE_MISC_SHARED | D3D11_RESOURCE_MISC_SHARED_NTHANDLE;
		ComPtr<ID3D11Texture2D> t;
		ComPtr<IDXGIResource1>  dxgi;
		HANDLE                  h = nullptr;
		HRESULT                 hr = g->dev11->CreateTexture2D(&d, nullptr, &t);
		if (SUCCEEDED(hr))
			hr = t.As(&dxgi);
		if (SUCCEEDED(hr))
			hr = dxgi->CreateSharedHandle(nullptr, DXGI_SHARED_RESOURCE_READ | DXGI_SHARED_RESOURCE_WRITE, nullptr, &h);
		if (SUCCEEDED(hr)) {
			hr = g->dev12->OpenSharedHandle(h, IID_PPV_ARGS(a_out12));
			CloseHandle(h);
		}
		if (FAILED(hr)) {
			Log(2, std::format("shared texture '{}' {}x{} format {} failed: {:#x}", a_name, a_w, a_h, static_cast<int>(a_format), static_cast<std::uint32_t>(hr)));
			if (*a_out12) {
				(*a_out12)->Release();
				*a_out12 = nullptr;
			}
			return nullptr;
		}
		const auto bytes = BytesOf(a_format, a_w, a_h);
		g_bytes += bytes;
		Log(0, std::format("shared texture '{}' {}x{} format {}: {:.1f} MB (proxy total {:.1f} MB)", a_name, a_w, a_h, static_cast<int>(a_format),
				   bytes / 1048576.0, g_bytes / 1048576.0));
		return t.Detach();
	}

	void ReleaseBytes(std::uint64_t a_bytes) { g_bytes = a_bytes > g_bytes ? 0 : g_bytes - a_bytes; }

	// ---- creation ----
	HRESULT Create(const Desc& a_desc, IDXGISwapChain** a_swapChain, ID3D11Device** a_device, D3D_FEATURE_LEVEL* a_level, ID3D11DeviceContext** a_context)
	{
		g_error.clear();
		Teardown();
		g = new State();
		const auto fail = [&]() {
			Log(2, "frame generation proxy not created: " + g_error);
			Teardown();
			g_active = false;
			return E_FAIL;
		};

		if (!Stage("sl-load", SL::Loaded(), SL::Error()))
			return fail();

		// D3D11: the game's device, from the system d3d11 (never the interposer: Streamline would own it, fact 7)
		const D3D_FEATURE_LEVEL     want = D3D_FEATURE_LEVEL_11_1;
		ComPtr<ID3D11Device>        dev;
		ComPtr<ID3D11DeviceContext> ctx;
		D3D_FEATURE_LEVEL           got{};
		HRESULT hr = D3D11CreateDevice(a_desc.adapter, a_desc.adapter ? D3D_DRIVER_TYPE_UNKNOWN : a_desc.driverType, nullptr, a_desc.flags, &want, 1,
			a_desc.sdkVersion, &dev, &got, &ctx);
		if (SUCCEEDED(hr))
			hr = dev.As(&g->dev11);
		if (SUCCEEDED(hr))
			hr = ctx.As(&g->ctx11);
		if (!Stage("d3d11", SUCCEEDED(hr), std::format("D3D11CreateDevice / ID3D11Device5 failed: {:#x}", static_cast<std::uint32_t>(hr))))
			return fail();

		// D3D12 on the D3D11 device's adapter, made through the interposer so Streamline sees it
		ComPtr<IDXGIDevice>  dxgiDev;
		ComPtr<IDXGIAdapter> adapter11;
		ComPtr<IDXGIFactory6> factory;
		hr = g->dev11.As(&dxgiDev);
		if (SUCCEEDED(hr))
			hr = dxgiDev->GetAdapter(&adapter11);
		if (SUCCEEDED(hr))
			hr = SL::CreateD3D12Device(adapter11.Get(), IID_PPV_ARGS(&g->dev12));
		// slSetD3DDevice before ANY other call on the device: a queue / list created first runs SL's hooks with no device
		// ("hook is activated without device being created") and DLSS-G then presents without generating (fgharness --dlssg)
		if (SUCCEEDED(hr) && !SL::SetDevice(g->dev12.Get()))
			hr = E_FAIL;
		D3D12_COMMAND_QUEUE_DESC qd{};
		qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
		if (SUCCEEDED(hr))
			hr = g->dev12->CreateCommandQueue(&qd, IID_PPV_ARGS(&g->queue));
		for (UINT i = 0; SUCCEEDED(hr) && i < kBuffers; ++i) {
			hr = g->dev12->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&g->alloc[i]));
			if (SUCCEEDED(hr))
				hr = g->dev12->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, g->alloc[i].Get(), nullptr, IID_PPV_ARGS(&g->list[i]));
			if (SUCCEEDED(hr))
				g->list[i]->Close();
		}
		if (SUCCEEDED(hr))  // interposer factory after slSetD3DDevice too
			hr = SL::CreateFactory(IID_PPV_ARGS(&factory));
		if (!Stage("d3d12", SUCCEEDED(hr), std::format("D3D12 device / queue through Streamline failed: {:#x}", static_cast<std::uint32_t>(hr))))
			return fail();

		// the real flip-model swap chain, through the interposer factory (DLSS-G presents on it)
		BOOL allowTearing = FALSE;
		ComPtr<IDXGIFactory5> f5;
		if (SUCCEEDED(factory.As(&f5)))
			f5->CheckFeatureSupport(DXGI_FEATURE_PRESENT_ALLOW_TEARING, &allowTearing, sizeof(allowTearing));
		g->tearing = allowTearing != FALSE;
		g->chainFlags = g->tearing ? DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING : 0;
		g->format = StripSrgb(a_desc.swapChain.BufferDesc.Format);
		DXGI_SWAP_CHAIN_DESC1 sd{};
		sd.Width = a_desc.swapChain.BufferDesc.Width;
		sd.Height = a_desc.swapChain.BufferDesc.Height;
		sd.Format = g->format;
		sd.SampleDesc.Count = 1;
		sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
		sd.BufferCount = kBuffers;
		sd.Scaling = DXGI_SCALING_STRETCH;
		sd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
		sd.Flags = g->chainFlags;
		ComPtr<IDXGISwapChain1> sc1;
		hr = factory->CreateSwapChainForHwnd(g->queue.Get(), a_desc.swapChain.OutputWindow, &sd, nullptr, nullptr, &sc1);
		if (SUCCEEDED(hr))
			hr = sc1.As(&g->chain);
		if (SUCCEEDED(hr))
			factory->MakeWindowAssociation(a_desc.swapChain.OutputWindow, DXGI_MWA_NO_ALT_ENTER);  // no exclusive fullscreen (non-goal)
		if (SUCCEEDED(hr) && !GetRealBuffers())
			hr = E_FAIL;
		if (!Stage("swapchain", SUCCEEDED(hr), std::format("D3D12 swap chain through Streamline failed: {:#x}", static_cast<std::uint32_t>(hr))))
			return fail();
		DXGI_SWAP_CHAIN_DESC1 actual{};
		g->chain->GetDesc1(&actual);

		// shared fence (created on D3D12, opened on D3D11) + the game's shared backbuffer
		HANDLE fh = nullptr;
		hr = g->dev12->CreateFence(0, D3D12_FENCE_FLAG_SHARED, IID_PPV_ARGS(&g->fence12));
		if (SUCCEEDED(hr))
			hr = g->dev12->CreateSharedHandle(g->fence12.Get(), nullptr, GENERIC_ALL, nullptr, &fh);
		if (SUCCEEDED(hr)) {
			hr = g->dev11->OpenSharedFence(fh, IID_PPV_ARGS(&g->fence11));
			CloseHandle(fh);
		}
		g->gameDesc = a_desc.swapChain;
		g->gameDesc.BufferDesc.Width = actual.Width;
		g->gameDesc.BufferDesc.Height = actual.Height;
		g->gameDesc.BufferDesc.Format = g->format;
		g->gameDesc.BufferCount = 1;  // the game sees one backbuffer (GetBuffer(0))
		if (SUCCEEDED(hr) && !MakeSharedBackbuffer(actual.Width, actual.Height))
			hr = E_FAIL;
		if (!Stage("interop", SUCCEEDED(hr), std::format("shared fence / backbuffer failed: {:#x}", static_cast<std::uint32_t>(hr))))
			return fail();

		g_bytes += kBuffers * BytesOf(g->format, actual.Width, actual.Height);
		if (!g_proxy)
			g_proxy = new SwapChainProxy();
		g_active = true;
		Log(0, std::format("frame generation proxy active: {}x{} format {}, {} D3D12 buffers, tearing {}, proxy memory {:.1f} MB", actual.Width,
				   actual.Height, static_cast<int>(g->format), kBuffers, g->tearing ? "supported" : "no", g_bytes / 1048576.0));

		g_proxy->AddRef();
		*a_swapChain = g_proxy;
		*a_device = g->dev11.Get();
		(*a_device)->AddRef();
		*a_context = g->ctx11.Get();
		(*a_context)->AddRef();
		if (a_level)
			*a_level = got;
		return S_OK;
	}

	bool               Active() { return g_active; }
	const std::string& LastError() { return g_error; }
	void               SetPresentHook(PresentHook a_hook) { g_hook = a_hook; }
	ID3D12Device*      Device12() { return g ? g->dev12.Get() : nullptr; }
	std::uint64_t      BytesCreated() { return g_bytes; }
	UINT               RealBufferCount() { return kBuffers; }
	void               ForceFailAt(const char* a_stage) { g_forceFail = a_stage ? a_stage : ""; }
}
