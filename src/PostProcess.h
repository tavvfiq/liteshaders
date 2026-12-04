// Post-process chain: runs every enabled post-effect feature on the HDR scene color before the
// engine's tonemap pass reads it. Effects read `input` and write `output`; the chain ping-pongs
// between two scratch textures and copies the result back into the engine's HDR target.
#pragma once

struct PostContext
{
	ID3D11ShaderResourceView*  input = nullptr;   // current HDR color
	ID3D11RenderTargetView*    output = nullptr;  // where this effect writes (same size/format)
	ID3D11UnorderedAccessView* outputUav = nullptr;
	ID3D11ShaderResourceView*  depth = nullptr;   // main depth, may be null
	std::uint32_t              width = 0, height = 0;
	DXGI_FORMAT                format = DXGI_FORMAT_UNKNOWN;
	float                      time = 0.0f;      // seconds since start
	float                      deltaTime = 0.0f;
};

// Inputs for a tonemap owner. `hdr` is the engine's HDR scene color AFTER the post chain; it is in
// Skyrim's native (gamma-ish, not linear) HDR encoding: linearize with pow(c, 2.2) before physically
// based exposure/curves. `output` is the engine's LDR target the vanilla pass would have written;
// write gamma-encoded [0,1] color there (the UI and later passes expect that).
struct TonemapContext
{
	ID3D11ShaderResourceView* hdr = nullptr;
	ID3D11Texture2D*          hdrTexture = nullptr;
	ID3D11RenderTargetView*   output = nullptr;
	std::uint32_t             width = 0, height = 0;          // output size
	std::uint32_t             hdrWidth = 0, hdrHeight = 0;    // input size
	DXGI_FORMAT               outputFormat = DXGI_FORMAT_UNKNOWN;
	ID3D11ShaderResourceView* depth = nullptr;
	float                     time = 0.0f;
	float                     deltaTime = 0.0f;
	bool                      passthrough = false;  // main/loading menu under Linear Lighting: copy, do not tonemap
};

namespace PostProcess
{
	// Runs the first enabled tonemap owner. Returns false (caller runs the vanilla pass) when none is
	// enabled, the owner failed, or a main/loading menu is up (those composite UI into the scene).
	bool RunTonemap(ID3D11Texture2D* a_hdrTexture, ID3D11ShaderResourceView* a_hdrSrv, ID3D11Texture2D* a_outTexture, ID3D11RenderTargetView* a_outRtv);

	void SetupResources();
	void OnResize();

	// Runs the chain in place on the given HDR target. Returns true if any effect ran.
	bool Run(ID3D11Texture2D* a_hdrTexture, ID3D11ShaderResourceView* a_hdrSrv);

	// Shared helpers for effects
	ID3D11VertexShader* FullscreenVS();  // SV_VertexID triangle, outputs float4 pos : SV_Position, float2 uv : TEXCOORD0
	ID3D11SamplerState* LinearClamp();
	ID3D11SamplerState* PointClamp();
	void DrawFullscreen(ID3D11PixelShader* a_ps, ID3D11RenderTargetView* a_rtv, std::uint32_t a_width, std::uint32_t a_height);

	// Compile a pixel/compute shader from Data\Shaders\LiteShaders\<file>; null on failure (logged).
	ComPtr<ID3D11PixelShader>   CompilePS(const std::string& a_file, const std::vector<std::pair<std::string, std::string>>& a_defines = {}, const std::string& a_entry = "main");
	ComPtr<ID3D11ComputeShader> CompileCS(const std::string& a_file, const std::vector<std::pair<std::string, std::string>>& a_defines = {}, const std::string& a_entry = "main");

	// Dynamic constant buffer helper
	template <class T>
	struct ConstantBuffer
	{
		ComPtr<ID3D11Buffer> buffer;
		void Create(ID3D11Device* a_device)
		{
			static_assert(sizeof(T) % 16 == 0, "constant buffer size must be a multiple of 16");
			D3D11_BUFFER_DESC desc{ sizeof(T), D3D11_USAGE_DYNAMIC, D3D11_BIND_CONSTANT_BUFFER, D3D11_CPU_ACCESS_WRITE, 0, 0 };
			a_device->CreateBuffer(&desc, nullptr, &buffer);
		}
		void Update(ID3D11DeviceContext* a_context, const T& a_data)
		{
			D3D11_MAPPED_SUBRESOURCE mapped{};
			if (buffer && SUCCEEDED(a_context->Map(buffer.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) {
				std::memcpy(mapped.pData, &a_data, sizeof(T));
				a_context->Unmap(buffer.Get(), 0);
			}
		}
		ID3D11Buffer* Get() const { return buffer.Get(); }
	};
}
