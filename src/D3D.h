// Render-device globals captured after BSGraphics::Renderer::InitD3D. Real Windows SDK types; CommonLib's
// REX::W32 wrappers are converted once here.
#pragma once

namespace D3D
{
	inline ID3D11Device*        device = nullptr;
	inline ID3D11DeviceContext* context = nullptr;
	inline IDXGISwapChain*      swapChain = nullptr;
	inline HWND                 window = nullptr;
	inline std::uint32_t        width = 0;
	inline std::uint32_t        height = 0;

	void Capture();  // reads RE::BSGraphics::Renderer runtime data

	// The engine's render target table (CommonLib RE::RENDER_TARGETS). Returns null views when absent.
	struct Target
	{
		ID3D11Texture2D*          texture = nullptr;
		ID3D11RenderTargetView*   rtv = nullptr;
		ID3D11ShaderResourceView* srv = nullptr;
		ID3D11UnorderedAccessView* uav = nullptr;
	};
	Target GetTarget(RE::RENDER_TARGETS::RENDER_TARGET a_target);
	ID3D11ShaderResourceView* DepthSRV();  // main depth (kMAIN depth-stencil), null if absent; forward convention under Reverse-Z

	// Saves and restores the pipeline state a full-screen pass touches, so engine state is untouched.
	class StateBackup
	{
	public:
		StateBackup();
		~StateBackup();
		StateBackup(const StateBackup&) = delete;
		StateBackup& operator=(const StateBackup&) = delete;

	private:
		ID3D11RenderTargetView*   rtvs[8]{};
		ID3D11DepthStencilView*   dsv = nullptr;
		ID3D11ShaderResourceView* psSrvs[18]{};
		ID3D11ShaderResourceView* csSrvs[18]{};
		ID3D11UnorderedAccessView* csUavs[8]{};
		ID3D11SamplerState*       psSamplers[4]{};
		ID3D11SamplerState*       csSamplers[4]{};
		ID3D11Buffer*             psCb[14]{};
		ID3D11Buffer*             csCb[14]{};
		ID3D11VertexShader*       vs = nullptr;
		ID3D11PixelShader*        ps = nullptr;
		ID3D11ComputeShader*      cs = nullptr;
		ID3D11InputLayout*        layout = nullptr;
		D3D11_PRIMITIVE_TOPOLOGY  topology{};
		ID3D11BlendState*         blend = nullptr;
		float                     blendFactor[4]{};
		UINT                      sampleMask = 0;
		ID3D11DepthStencilState*  depth = nullptr;
		UINT                      stencilRef = 0;
		ID3D11RasterizerState*    raster = nullptr;
		D3D11_VIEWPORT            viewports[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE]{};
		UINT                      viewportCount = D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;
		ID3D11Buffer*             vb = nullptr;
		UINT                      vbStride = 0, vbOffset = 0;
		ID3D11Buffer*             ib = nullptr;
		DXGI_FORMAT               ibFormat{};
		UINT                      ibOffset = 0;
	};
}
