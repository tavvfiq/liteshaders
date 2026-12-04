// Sun shadow cascade capture (see ShadowCapture.h). Render thread only.
#include "ShadowCapture.h"

#include "D3D.h"

#include <DirectXMath.h>

namespace
{
	// Common/ShadowSampling.hlsli DirectionalShadowLightData (column_major matrices: the engine's row-major
	// lightTransform bytes are uploaded unchanged, exactly as CS stores XMFLOAT4X4 -> HLSL column_major)
	struct DirectionalShadowLightData
	{
		float ShadowProj[2][16];
		float InvShadowProj[2][16];
		float EndSplitDistances[2];
		float StartSplitDistances[2];
	};
	static_assert(sizeof(DirectionalShadowLightData) == 272, "must match Common/ShadowSampling.hlsli");

	constexpr std::uint32_t kRenderShadowmask = 1u << 21;  // CS ShaderCache.h UtilityShaderFlags::RenderShadowmask

	ComPtr<ID3D11Buffer>             g_buffer;
	ComPtr<ID3D11ShaderResourceView> g_bufferSrv;
	ComPtr<ID3D11ShaderResourceView> g_shadowMap;
	std::uint32_t                    g_frame = 1;
	std::uint32_t                    g_mapFrame = 0;   // frame of the last valid capture (0 = never)
	std::uint32_t                    g_dataFrame = 0;
	// The engine does not draw the shadow mask before the fog pass every frame; dropping the capture on those frames
	// switched the ER fog's sun shadows off and on (whole-screen haze flicker, user video 10-21-31). Bottled keeps its
	// capture indefinitely; here it is reused for a few frames (cascades move little), then dropped (interiors, no sun).
	constexpr std::uint32_t          kMaxAge = 8;

	bool EnsureBuffer()
	{
		if (g_bufferSrv)
			return true;
		D3D11_BUFFER_DESC desc{ sizeof(DirectionalShadowLightData), D3D11_USAGE_DYNAMIC, D3D11_BIND_SHADER_RESOURCE,
			D3D11_CPU_ACCESS_WRITE, D3D11_RESOURCE_MISC_BUFFER_STRUCTURED, sizeof(DirectionalShadowLightData) };
		if (FAILED(D3D::device->CreateBuffer(&desc, nullptr, &g_buffer)))
			return false;
		D3D11_SHADER_RESOURCE_VIEW_DESC srv{ DXGI_FORMAT_UNKNOWN, D3D11_SRV_DIMENSION_BUFFER };
		srv.Buffer.FirstElement = 0;
		srv.Buffer.NumElements = 1;
		if (FAILED(D3D::device->CreateShaderResourceView(g_buffer.Get(), &srv, &g_bufferSrv))) {
			g_buffer.Reset();
			return false;
		}
		return true;
	}

	// CS CopyShadowLightData: cascade matrices (+ inverses) and split distances of the sun's shadow light
	void CopyLightData()
	{
		auto* ssn = RE::BSShaderManager::State::GetSingleton().shadowSceneNode[0];
		auto* sun = ssn ? ssn->GetRuntimeData().sunShadowDirLight : nullptr;
		if (!sun || !EnsureBuffer())
			return;
		DirectionalShadowLightData dd{};
		const auto& dir = sun->GetShadowDirectionalLightRuntimeData();
		dd.EndSplitDistances[0] = dir.endSplitDistances[0];
		dd.EndSplitDistances[1] = dir.endSplitDistances[1];
		dd.StartSplitDistances[0] = dir.startSplitDistances[0];
		dd.StartSplitDistances[1] = dir.startSplitDistances[1];
		const auto& descs = static_cast<RE::BSShadowLight*>(sun)->GetRuntimeData().shadowmapDescriptors;  // BSShadowLight accessor (BSLight has its own)
		const auto count = std::min<std::uint32_t>(descs.size(), 2);
		for (std::uint32_t i = 0; i < count; ++i) {
			const auto m = DirectX::XMLoadFloat4x4(reinterpret_cast<const DirectX::XMFLOAT4X4*>(&descs[i].lightTransform));
			DirectX::XMStoreFloat4x4(reinterpret_cast<DirectX::XMFLOAT4X4*>(dd.ShadowProj[i]), m);
			DirectX::XMStoreFloat4x4(reinterpret_cast<DirectX::XMFLOAT4X4*>(dd.InvShadowProj[i]), DirectX::XMMatrixInverse(nullptr, m));
		}
		D3D11_MAPPED_SUBRESOURCE mapped{};
		if (FAILED(D3D::context->Map(g_buffer.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped)))
			return;
		std::memcpy(mapped.pData, &dd, sizeof(dd));
		D3D::context->Unmap(g_buffer.Get(), 0);
		g_dataFrame = g_frame;
	}

	// CS CaptureDirectionalShadowMap: the cascade array the shadow-mask shader reads at PS t4
	void CaptureMap()
	{
		ComPtr<ID3D11ShaderResourceView> map;
		D3D::context->PSGetShaderResources(4, 1, &map);
		if (!map)
			return;
		D3D11_SHADER_RESOURCE_VIEW_DESC desc{};
		map->GetDesc(&desc);
		if (desc.ViewDimension != D3D11_SRV_DIMENSION_TEXTURE2DARRAY || desc.Texture2DArray.ArraySize < 2)
			return;
		g_shadowMap = std::move(map);
		g_mapFrame = g_frame;
	}
}

namespace ShadowCapture
{
	void OnDraw(const RE::BSShader* a_shader, std::uint32_t a_rawPixelDescriptor)
	{
		if (g_mapFrame == g_frame || !a_shader || a_shader->shaderType.get() != RE::BSShader::Type::Utility ||
			!(a_rawPixelDescriptor & kRenderShadowmask) || !D3D::context)
			return;
		CaptureMap();
		CopyLightData();
		static bool logged = false;
		if (!logged && ShadowMap()) {
			logged = true;
			D3D11_SHADER_RESOURCE_VIEW_DESC desc{};
			g_shadowMap->GetDesc(&desc);
			logger::info("shadow capture: sun cascades captured ({} slices, format {})", desc.Texture2DArray.ArraySize, static_cast<int>(desc.Format));
		}
	}

	void FrameBoundary()
	{
		++g_frame;
		if (g_frame == 0)
			g_frame = 1;  // 0 means "never captured"
	}

	ID3D11ShaderResourceView* ShadowMap()
	{
		return g_mapFrame && g_dataFrame && g_frame - g_mapFrame <= kMaxAge && g_frame - g_dataFrame <= kMaxAge ? g_shadowMap.Get() : nullptr;
	}

	ID3D11ShaderResourceView* LightData()
	{
		return g_dataFrame && g_frame - g_dataFrame <= kMaxAge ? g_bufferSrv.Get() : nullptr;
	}
}
