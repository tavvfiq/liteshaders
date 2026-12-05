// Post-process chain implementation: scratch ping-pong targets, full-screen helpers, and per-generation
// shader rebuild (hot reload recompiles effects through their SetupResources).
#include "PostProcess.h"
#include "PerfOverlay.h"

#include "Config.h"
#include "D3D.h"
#include "Feature.h"
#include "Features/LinearLighting.h"
#include "ShaderCompiler.h"
#include "SharedData.h"

namespace
{
	struct Scratch
	{
		ComPtr<ID3D11Texture2D>           tex;
		ComPtr<ID3D11RenderTargetView>    rtv;
		ComPtr<ID3D11ShaderResourceView>  srv;
		ComPtr<ID3D11UnorderedAccessView> uav;
	};

	Scratch g_scratch[2];
	std::uint32_t g_w = 0, g_h = 0;
	DXGI_FORMAT g_fmt = DXGI_FORMAT_UNKNOWN;

	ComPtr<ID3D11VertexShader> g_fullscreenVS;
	ComPtr<ID3D11SamplerState> g_linear, g_point;
	std::uint32_t g_generation = 0;
	std::chrono::steady_clock::time_point g_start = std::chrono::steady_clock::now();
	std::chrono::steady_clock::time_point g_last = g_start;

	// HDR targets are typeless on some setups; views need a concrete format
	DXGI_FORMAT ViewFormat(DXGI_FORMAT a_fmt)
	{
		switch (a_fmt) {
		case DXGI_FORMAT_R16G16B16A16_TYPELESS: return DXGI_FORMAT_R16G16B16A16_FLOAT;
		case DXGI_FORMAT_R11G11B10_FLOAT: return DXGI_FORMAT_R11G11B10_FLOAT;
		case DXGI_FORMAT_R10G10B10A2_TYPELESS: return DXGI_FORMAT_R10G10B10A2_UNORM;
		case DXGI_FORMAT_R8G8B8A8_TYPELESS: return DXGI_FORMAT_R8G8B8A8_UNORM;
		default: return a_fmt;
		}
	}

	bool EnsureScratch(const D3D11_TEXTURE2D_DESC& a_desc)
	{
		const auto fmt = ViewFormat(a_desc.Format);
		if (g_scratch[0].tex && g_w == a_desc.Width && g_h == a_desc.Height && g_fmt == fmt)
			return true;
		for (auto& s : g_scratch)
			s = {};
		D3D11_TEXTURE2D_DESC desc{};
		desc.Width = a_desc.Width;
		desc.Height = a_desc.Height;
		desc.MipLevels = 1;
		desc.ArraySize = 1;
		desc.Format = fmt;
		desc.SampleDesc.Count = 1;
		desc.Usage = D3D11_USAGE_DEFAULT;
		desc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
		// UAV only where the format allows typed UAV store (R11G11B10 does on FL11_0)
		desc.BindFlags |= D3D11_BIND_UNORDERED_ACCESS;
		for (auto& s : g_scratch) {
			if (FAILED(D3D::device->CreateTexture2D(&desc, nullptr, &s.tex))) {
				desc.BindFlags &= ~D3D11_BIND_UNORDERED_ACCESS;
				if (FAILED(D3D::device->CreateTexture2D(&desc, nullptr, &s.tex))) {
					logger::error("post: scratch texture {}x{} fmt {} failed", desc.Width, desc.Height, static_cast<int>(fmt));
					return false;
				}
			}
			D3D::device->CreateRenderTargetView(s.tex.Get(), nullptr, &s.rtv);
			D3D::device->CreateShaderResourceView(s.tex.Get(), nullptr, &s.srv);
			if (desc.BindFlags & D3D11_BIND_UNORDERED_ACCESS)
				D3D::device->CreateUnorderedAccessView(s.tex.Get(), nullptr, &s.uav);
		}
		g_w = desc.Width;
		g_h = desc.Height;
		g_fmt = fmt;
		logger::info("post: scratch {}x{} format {}", g_w, g_h, static_cast<int>(g_fmt));
		return true;
	}

	constexpr const char* kFullscreenVS = R"(
struct VSOut { float4 pos : SV_Position; float2 uv : TEXCOORD0; };
VSOut main(uint id : SV_VertexID)
{
	VSOut o;
	o.uv = float2((id << 1) & 2, id & 2);
	o.pos = float4(o.uv * float2(2, -2) + float2(-1, 1), 0, 1);
	return o;
}
)";
}

void ERAntiAliasing_Apply(ID3D11Texture2D* a_target, ID3D11RenderTargetView* a_rtv);  // Features/ERAntiAliasing.cpp
void ERSharpen_Apply(ID3D11Texture2D* a_target, ID3D11RenderTargetView* a_rtv);       // Features/ERSharpen.cpp

namespace PostProcess
{
	void SetupResources()
	{
		ComPtr<ID3DBlob> code, errors;
		if (SUCCEEDED(D3DCompile(kFullscreenVS, std::strlen(kFullscreenVS), "FullscreenVS", nullptr, nullptr, "main", "vs_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &code, &errors)))
			D3D::device->CreateVertexShader(code->GetBufferPointer(), code->GetBufferSize(), nullptr, &g_fullscreenVS);
		else
			logger::error("post: fullscreen VS failed to compile");

		D3D11_SAMPLER_DESC sd{};
		sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
		sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
		sd.MaxLOD = D3D11_FLOAT32_MAX;
		D3D::device->CreateSamplerState(&sd, &g_linear);
		sd.Filter = D3D11_FILTER_MIN_MAG_MIP_POINT;
		D3D::device->CreateSamplerState(&sd, &g_point);
		g_generation = ShaderCompiler::Generation();
	}

	void OnResize()
	{
		for (auto& s : g_scratch)
			s = {};
		g_w = g_h = 0;
	}

	ID3D11VertexShader* FullscreenVS() { return g_fullscreenVS.Get(); }
	ID3D11SamplerState* LinearClamp() { return g_linear.Get(); }
	ID3D11SamplerState* PointClamp() { return g_point.Get(); }

	void DrawFullscreen(ID3D11PixelShader* a_ps, ID3D11RenderTargetView* a_rtv, std::uint32_t a_width, std::uint32_t a_height)
	{
		auto* c = D3D::context;
		c->OMSetRenderTargets(1, &a_rtv, nullptr);
		D3D11_VIEWPORT vp{ 0, 0, static_cast<float>(a_width), static_cast<float>(a_height), 0, 1 };
		c->RSSetViewports(1, &vp);
		c->IASetInputLayout(nullptr);
		c->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
		ID3D11Buffer* nullVb = nullptr;
		UINT zero = 0;
		c->IASetVertexBuffers(0, 1, &nullVb, &zero, &zero);
		c->VSSetShader(g_fullscreenVS.Get(), nullptr, 0);
		c->PSSetShader(a_ps, nullptr, 0);
		c->OMSetBlendState(nullptr, nullptr, 0xFFFFFFFF);
		c->OMSetDepthStencilState(nullptr, 0);
		c->RSSetState(nullptr);
		c->Draw(3, 0);
	}

	std::filesystem::path EffectPath(const std::string& a_file)
	{
		return std::filesystem::path("Data") / "Shaders" / "LiteShaders" / a_file;
	}

	ComPtr<ID3D11PixelShader> CompilePS(const std::string& a_file, const std::vector<std::pair<std::string, std::string>>& a_defines, const std::string& a_entry)
	{
		ComPtr<ID3D11PixelShader> ps;
		if (auto code = ShaderCompiler::Compile({ EffectPath(a_file), a_entry, "ps_5_0", a_defines }))
			D3D::device->CreatePixelShader(code->GetBufferPointer(), code->GetBufferSize(), nullptr, &ps);
		return ps;
	}

	ComPtr<ID3D11ComputeShader> CompileCS(const std::string& a_file, const std::vector<std::pair<std::string, std::string>>& a_defines, const std::string& a_entry)
	{
		ComPtr<ID3D11ComputeShader> cs;
		if (auto code = ShaderCompiler::Compile({ EffectPath(a_file), a_entry, "cs_5_0", a_defines }))
			D3D::device->CreateComputeShader(code->GetBufferPointer(), code->GetBufferSize(), nullptr, &cs);
		return cs;
	}

	AsyncComputeSet::State AsyncComputeSet::Poll(std::uint64_t a_key, const std::function<std::vector<ShaderCompiler::Request>()>& a_requests,
		std::vector<ComPtr<ID3D11ComputeShader>>& a_out)
	{
		{
			std::scoped_lock guard(lock);
			if (arrived) {
				arrived = false;
				if (result.empty()) {
					failedKey = jobKey;
				} else {
					a_out = std::move(result);
					readyKey = jobKey;
				}
				result.clear();
			}
			if (readyKey == a_key)
				return State::kReady;
			if (failedKey == a_key)
				return State::kFailed;
			if (busy)
				return State::kCompiling;
			busy = true;
			jobKey = a_key;
		}
		// outside the lock: the job takes it when it finishes
		ShaderCompiler::Enqueue([this, requests = a_requests()]() {
			std::vector<ComPtr<ID3D11ComputeShader>> set;
			try {
				for (const auto& r : requests) {
					ComPtr<ID3D11ComputeShader> cs;
					if (auto code = ShaderCompiler::Compile(r))
						D3D::device->CreateComputeShader(code->GetBufferPointer(), code->GetBufferSize(), nullptr, &cs);
					if (!cs) {
						logger::error("{} ({}) failed to compile", r.file.string(), r.entry);
						set.clear();
						break;
					}
					set.push_back(std::move(cs));
				}
			} catch (const std::exception& e) {  // published as failed: busy must clear or the owner idles for the session
				logger::error("compute shader job threw: {}", e.what());
				set.clear();
			}
			std::scoped_lock guard(lock);
			result = std::move(set);
			arrived = true;
			busy = false;
		});
		return State::kCompiling;
	}

	bool Run(ID3D11Texture2D* a_hdrTexture, ID3D11ShaderResourceView* a_hdrSrv)
	{
		if (!Config::Get().postProcess || !a_hdrTexture || !a_hdrSrv || !g_fullscreenVS)
			return false;
		// main/loading menus composite UI into the HDR target; no world pass = no valid camera snapshot
		if (auto* ui = RE::UI::GetSingleton(); ui && (ui->IsMenuOpen(RE::MainMenu::MENU_NAME) || ui->IsMenuOpen(RE::LoadingMenu::MENU_NAME)))
			return false;
		// menu 3D (inventory item, loading model) under Linear Lighting is display-encoded already (CS PreProcess)
		if (LinearLighting::Active() && SharedData::permutation.RenderToUI)
			return false;
		if (SharedData::CameraAge() > SharedData::kMaxPostCameraAge)  // no main-world camera lately (loading, menus)
			return false;

		// hot reload: let effects rebuild their shaders when Data\Shaders changed
		if (const auto gen = ShaderCompiler::Generation(); gen != g_generation) {
			g_generation = gen;
			for (auto* f : Feature::All()) {
				if (!f->IsPostEffect() && !f->OwnsTonemap())
					continue;
				f->failed = false;
				f->failReason.clear();
				try {
					f->SetupResources();
				} catch (const std::exception& e) {
					f->failed = true;
					f->failReason = e.what();
				}
			}
		}

		std::vector<Feature*> chain;
		for (auto* f : Feature::All())
			if (f->IsPostEffect() && f->enabled && !f->failed)
				chain.push_back(f);
		if (chain.empty())
			return false;
		std::ranges::stable_sort(chain, {}, [](Feature* f) { return f->PostOrder(); });

		D3D11_TEXTURE2D_DESC desc{};
		a_hdrTexture->GetDesc(&desc);
		if (!EnsureScratch(desc))
			return false;

		const auto now = std::chrono::steady_clock::now();
		PostContext ctx;
		ctx.depth = D3D::DepthSRV();
		ctx.width = desc.Width;
		ctx.height = desc.Height;
		ctx.format = g_fmt;
		ctx.time = std::chrono::duration<float>(now - g_start).count();
		ctx.deltaTime = std::chrono::duration<float>(now - g_last).count();
		g_last = now;

		D3D::StateBackup backup;
		auto* c = D3D::context;
		ID3D11SamplerState* samplers[] = { g_linear.Get(), g_point.Get() };
		c->PSSetSamplers(0, 2, samplers);
		c->CSSetSamplers(0, 2, samplers);
		SharedData::BindForPost(ctx.depth);

		ID3D11ShaderResourceView* input = a_hdrSrv;
		int target = 0;
		bool wrote = false;
		for (auto* f : chain) {
			ctx.input = input;
			ctx.output = g_scratch[target].rtv.Get();
			ctx.outputUav = g_scratch[target].uav.Get();
			bool ok = false;
			try {
				PerfOverlay::Scope scope("Post", f->Id());
				ok = f->PostProcess(ctx);
			} catch (const std::exception& e) {
				// never unwind into the engine: disable the effect, keep the chain going
				f->failed = true;
				f->failReason = e.what();
				logger::error("[{}] post pass threw: {}", f->Id(), e.what());
			}
			// unbind so the next pass can read what this one wrote
			ID3D11RenderTargetView* nullRtv = nullptr;
			c->OMSetRenderTargets(1, &nullRtv, nullptr);
			ID3D11ShaderResourceView* nullSrv[4]{};
			c->PSSetShaderResources(0, 4, nullSrv);
			c->CSSetShaderResources(0, 4, nullSrv);
			ID3D11UnorderedAccessView* nullUav = nullptr;
			c->CSSetUnorderedAccessViews(0, 1, &nullUav, nullptr);
			if (!ok)
				continue;  // skipped or failed: next effect reads the same input
			input = g_scratch[target].srv.Get();
			target ^= 1;
			wrote = true;
		}
		if (!wrote)
			return false;

		// result is in g_scratch[target ^ 1]; copy back into the engine's HDR texture
		// subresource 0 only: the engine target may carry mips/other desc bits the scratch copy lacks
		c->CopySubresourceRegion(a_hdrTexture, 0, 0, 0, 0, g_scratch[target ^ 1].tex.Get(), 0, nullptr);
		return true;
	}

	bool RunTonemap(ID3D11Texture2D* a_hdrTexture, ID3D11ShaderResourceView* a_hdrSrv, ID3D11Texture2D* a_outTexture, ID3D11RenderTargetView* a_outRtv)
	{
		if (!Config::Get().postProcess || !a_hdrTexture || !a_hdrSrv || !a_outTexture || !a_outRtv)
			return false;
		// menus composite UI into the scene: vanilla tonemap, except under Linear Lighting (the vanilla pass
		// would treat linear values as gamma), where the owner copies through instead
		bool passthrough = false;
		if (auto* ui = RE::UI::GetSingleton(); ui && (ui->IsMenuOpen(RE::MainMenu::MENU_NAME) || ui->IsMenuOpen(RE::LoadingMenu::MENU_NAME))) {
			if (!LinearLighting::Active())
				return false;
			passthrough = true;
		}
		// UI3DSceneManager renders (inventory, barter, magic items) run this pass too (CS replica ISHDR:139)
		if (LinearLighting::Active() && SharedData::permutation.RenderToUI)
			passthrough = true;

		Feature* owner = nullptr;
		for (auto* f : Feature::All()) {
			if (f->OwnsTonemap() && f->enabled && !f->failed) {
				owner = f;
				break;
			}
		}
		if (!owner)
			return false;

		D3D11_TEXTURE2D_DESC inDesc{}, outDesc{};
		a_hdrTexture->GetDesc(&inDesc);
		a_outTexture->GetDesc(&outDesc);

		const auto now = std::chrono::steady_clock::now();
		TonemapContext ctx;
		ctx.hdr = a_hdrSrv;
		ctx.hdrTexture = a_hdrTexture;
		ctx.output = a_outRtv;
		ctx.width = outDesc.Width;
		ctx.height = outDesc.Height;
		ctx.hdrWidth = inDesc.Width;
		ctx.hdrHeight = inDesc.Height;
		ctx.outputFormat = outDesc.Format;
		ctx.passthrough = passthrough;
		ctx.depth = D3D::DepthSRV();
		ctx.time = std::chrono::duration<float>(now - g_start).count();
		static auto last = now;
		ctx.deltaTime = std::chrono::duration<float>(now - last).count();
		last = now;

		D3D::StateBackup backup;
		ID3D11SamplerState* samplers[] = { g_linear.Get(), g_point.Get() };
		D3D::context->PSSetSamplers(0, 2, samplers);
		D3D::context->CSSetSamplers(0, 2, samplers);
		SharedData::BindForPost(ctx.depth);
		try {
			PerfOverlay::Scope scope("Tonemap", owner->Id());
			owner->Tonemap(ctx);
			if (!passthrough) {
				ERAntiAliasing_Apply(a_outTexture, a_outRtv);  // single-frame AA on the display image, before the UI
				ERSharpen_Apply(a_outTexture, a_outRtv);       // RCAS after AA (Bottled Upscaling RCAS)
			}
		} catch (const std::exception& e) {
			owner->failed = true;
			owner->failReason = e.what();
			logger::error("[{}] tonemap threw: {}", owner->Id(), e.what());
			return false;
		}
		return true;
	}
}
