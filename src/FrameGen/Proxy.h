// FrameGen/Proxy.h: the D3D12 presenter frame generation needs. Skyrim renders with D3D11; NVIDIA DLSS Frame Generation
// runs on D3D12 only (spike fact 1). Proxy::Create replaces D3D11CreateDeviceAndSwapChain: it makes the game's D3D11 device
// (system d3d11), a D3D12 device + flip swap chain through Streamline's interposer, and hands the game a proxy
// IDXGISwapChain whose backbuffer is a D3D11 texture shared with D3D12. Each Present: D3D11 signals a shared fence, D3D12
// waits, copies that texture into the real backbuffer, runs the PresentHook (DLSS-G tags), presents, and D3D11 waits for
// the frame's D3D12 work before it touches the shared textures again (Bottled DX12SwapChain::Present order).
// Game-independent (no CommonLib): tools/fgharness links it unchanged. Design: docs/DLSS_FRAMEGEN_DESIGN.md Phase 3.
#pragma once

#include <Windows.h>
#include <d3d11.h>
#include <d3d12.h>
#include <dxgi.h>

#include <cstdint>
#include <string>

namespace FrameGen::Proxy
{
	// called on the render thread inside the proxy Present, with the D3D12 command list that already holds the backbuffer
	// copy; may tag DLSS-G inputs on it and change the sync interval passed to the real Present
	using PresentHook = void (*)(ID3D12GraphicsCommandList* a_list, UINT& a_syncInterval);

	// D3D11CreateDeviceAndSwapChain's arguments the proxy uses (feature level fixed at 11_1, as Bottled)
	struct Desc
	{
		IDXGIAdapter*        adapter = nullptr;
		D3D_DRIVER_TYPE      driverType = D3D_DRIVER_TYPE_HARDWARE;
		UINT                 flags = 0;
		UINT                 sdkVersion = D3D11_SDK_VERSION;
		DXGI_SWAP_CHAIN_DESC swapChain{};
	};

	// S_OK: out pointers hold AddRef'd objects the caller owns (the swap chain is the proxy). E_FAIL: nothing written,
	// everything created so far released, LastError() names the stage ("sl-load", "d3d11", "d3d12", "swapchain", "interop")
	HRESULT            Create(const Desc& a_desc, IDXGISwapChain** a_swapChain, ID3D11Device** a_device, D3D_FEATURE_LEVEL* a_level,
				   ID3D11DeviceContext** a_context);
	bool               Active();
	const std::string& LastError();
	void               SetPresentHook(PresentHook a_hook);

	// a D3D11 texture shared with D3D12 (Bottled WrappedResource): AddRef'd D3D11 texture returned, D3D12 resource in
	// *a_out12 (AddRef'd). Logged with its byte size; counted in BytesCreated(). nullptr on failure.
	ID3D11Texture2D* SharedTexture(DXGI_FORMAT a_format, UINT a_width, UINT a_height, UINT a_bindFlags, const char* a_name,
		ID3D12Resource** a_out12);
	ID3D12Device*    Device12();
	std::uint64_t    BytesCreated();  // proxy-owned textures alive now (backbuffers + shared textures)
	void             ReleaseBytes(std::uint64_t a_bytes);  // a SharedTexture caller dropped one
	UINT             RealBufferCount();  // 3
	void             ForceFailAt(const char* a_stage);  // harness only: make Create fail at that stage
}
