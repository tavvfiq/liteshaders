// Device capture and render-target lookup via CommonLib's RendererData, plus the state backup used by
// every LiteShaders full-screen/compute pass.
#include "D3D.h"

#include "Features/ReverseZ.h"

namespace D3D
{
	void Capture()
	{
		auto* data = RE::BSGraphics::Renderer::GetRendererDataSingleton();
		device = d3d_cast<ID3D11Device>(data->forwarder);
		context = d3d_cast<ID3D11DeviceContext>(data->context);
		swapChain = d3d_cast<IDXGISwapChain>(data->renderWindows[0].swapChain);
		window = reinterpret_cast<HWND>(data->renderWindows[0].hWnd);

		DXGI_SWAP_CHAIN_DESC desc{};
		if (swapChain && SUCCEEDED(swapChain->GetDesc(&desc))) {
			width = desc.BufferDesc.Width;
			height = desc.BufferDesc.Height;
		}
		logger::info("d3d: device {} context {} swapchain {} hwnd {} {}x{}", (void*)device, (void*)context, (void*)swapChain, (void*)window, width, height);
	}

	Target GetTarget(RE::RENDER_TARGETS::RENDER_TARGET a_target)
	{
		auto* data = RE::BSGraphics::Renderer::GetRendererDataSingleton();
		const auto& rt = data->renderTargets[a_target];
		Target t{ d3d_cast<ID3D11Texture2D>(rt.texture), d3d_cast<ID3D11RenderTargetView>(rt.RTV), d3d_cast<ID3D11ShaderResourceView>(rt.SRV),
			d3d_cast<ID3D11UnorderedAccessView>(rt.UAV) };
		// kFRAMEBUFFER under the frame-generation proxy keeps only the RTV it made from GetBuffer (texture null, 0.30.2
		// log): take the texture from the view. Non-owning like the rest: the view keeps it alive.
		if (!t.texture && t.rtv) {
			ComPtr<ID3D11Resource>  res;
			ComPtr<ID3D11Texture2D> tex;
			t.rtv->GetResource(&res);
			if (res && SUCCEEDED(res.As(&tex)))
				t.texture = tex.Get();
		}
		return t;
	}

	ID3D11ShaderResourceView* DepthSRV()
	{
		auto* renderer = RE::BSGraphics::Renderer::GetSingleton();
		const auto& ds = renderer->GetDepthStencilData().depthStencils[RE::RENDER_TARGETS_DEPTHSTENCIL::kMAIN];
		return ReverseZ::ForwardDepth(d3d_cast<ID3D11ShaderResourceView>(ds.depthSRV));  // only LiteShaders' own passes call this
	}

	// Get* AddRefs every returned object; the destructor's Set* re-binds them and then Releases.
	StateBackup::StateBackup()
	{
		auto* c = context;
		c->OMGetRenderTargets(8, rtvs, &dsv);
		c->PSGetShaderResources(0, 18, psSrvs);
		c->CSGetShaderResources(0, 18, csSrvs);
		c->CSGetUnorderedAccessViews(0, 8, csUavs);
		c->PSGetSamplers(0, 4, psSamplers);
		c->CSGetSamplers(0, 4, csSamplers);
		c->PSGetConstantBuffers(0, 14, psCb);
		c->CSGetConstantBuffers(0, 14, csCb);
		c->VSGetShader(&vs, nullptr, nullptr);
		c->PSGetShader(&ps, nullptr, nullptr);
		c->CSGetShader(&cs, nullptr, nullptr);
		c->IAGetInputLayout(&layout);
		c->IAGetPrimitiveTopology(&topology);
		c->OMGetBlendState(&blend, blendFactor, &sampleMask);
		c->OMGetDepthStencilState(&depth, &stencilRef);
		c->RSGetState(&raster);
		c->RSGetViewports(&viewportCount, viewports);
		c->IAGetVertexBuffers(0, 1, &vb, &vbStride, &vbOffset);
		c->IAGetIndexBuffer(&ib, &ibFormat, &ibOffset);
	}

	template <class T>
	static void ReleaseAll(T* const* a_items, std::size_t a_count)
	{
		for (std::size_t i = 0; i < a_count; ++i)
			if (a_items[i])
				a_items[i]->Release();
	}

	template <class T>
	static void ReleaseOne(T* a_item)
	{
		if (a_item)
			a_item->Release();
	}

	StateBackup::~StateBackup()
	{
		auto* c = context;
		// unbind compute UAVs/SRVs first so restoring PS SRVs never hits a read/write hazard
		ID3D11UnorderedAccessView* nullUav[8]{};
		c->CSSetUnorderedAccessViews(0, 8, nullUav, nullptr);
		c->OMSetRenderTargets(8, rtvs, dsv);
		c->PSSetShaderResources(0, 18, psSrvs);
		c->CSSetShaderResources(0, 18, csSrvs);
		c->CSSetUnorderedAccessViews(0, 8, csUavs, nullptr);
		c->PSSetSamplers(0, 4, psSamplers);
		c->CSSetSamplers(0, 4, csSamplers);
		c->PSSetConstantBuffers(0, 14, psCb);
		c->CSSetConstantBuffers(0, 14, csCb);
		c->VSSetShader(vs, nullptr, 0);
		c->PSSetShader(ps, nullptr, 0);
		c->CSSetShader(cs, nullptr, 0);
		c->IASetInputLayout(layout);
		c->IASetPrimitiveTopology(topology);
		c->OMSetBlendState(blend, blendFactor, sampleMask);
		c->OMSetDepthStencilState(depth, stencilRef);
		c->RSSetState(raster);
		c->RSSetViewports(viewportCount, viewports);
		c->IASetVertexBuffers(0, 1, &vb, &vbStride, &vbOffset);
		c->IASetIndexBuffer(ib, ibFormat, ibOffset);

		ReleaseAll(rtvs, 8);
		ReleaseOne(dsv);
		ReleaseAll(psSrvs, 18);
		ReleaseAll(csSrvs, 18);
		ReleaseAll(csUavs, 8);
		ReleaseAll(psSamplers, 4);
		ReleaseAll(csSamplers, 4);
		ReleaseAll(psCb, 14);
		ReleaseAll(csCb, 14);
		ReleaseOne(vs);
		ReleaseOne(ps);
		ReleaseOne(cs);
		ReleaseOne(layout);
		ReleaseOne(blend);
		ReleaseOne(depth);
		ReleaseOne(raster);
		ReleaseOne(vb);
		ReleaseOne(ib);
	}
}
