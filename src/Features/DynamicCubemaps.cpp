// Dynamic Cubemaps: port of Bottled Shaders src/Features/DynamicCubemaps.cpp (GPL-3.0), shaders unchanged from Bottled
// features/Dynamic Cubemaps/Shaders/DynamicCubemaps (package/Shaders/DynamicCubemaps). What it does, Bottled's way:
//   - every frame, one step of Bottled's state machine (UpdateCubemap): capture the main view into a camera-centred
//     cube (UpdateCubemapCS, DetectCaptureLightingCS), infer the missing texels from the engine's water reflection
//     cubemap (kREFLECTIONS) and a default cube (InferCubemapCS), pre-filter the roughness mips
//     (SpecularIrradianceCS), publish to EnvTexture / EnvReflectionsTexture; the reflections variant runs on
//     alternate cycles while reflections are active (Bottled Reset: water reflections rendered, or any exterior).
//   - PostDeferred: PS t30 = env-reflections cube, t31 = env cube (Common DynamicCubemaps.hlsli) for the forward
//     Lighting / Water / Effect paths; the deferred composite reads them at CS t6 / t7 with the G-buffer REFLECTANCE.
//   - DYNAMIC_CUBEMAPS on every replaced class (Bottled HasShaderDefine true): Lighting's DEFERRED variant then writes
//     REFLECTANCE and drops patch 81's ambient-specular fold (`!DYNAMIC_CUBEMAPS`); failed or off = no define, the
//     fold comes back (Feature::Fail clears the shader cache).
// Where it runs: Bottled DeferredPasses (after SSGI, before the composite) = Deferred.cpp Composite; with deferred off
// the BlendedDecals call site (ScreenSpaceGI.cpp) runs it after the opaque pass so the forward path gets the same cubes.
// Differences (shortcuts, NOTES-composite.md): no BC6H publish (PS reads the R11G11B10 cubes; Bottled encodes BC6H
// copies for bandwidth, upgrade if profiling shows it), no Cubemap Creator editor, no ENABLESSR (LiteShaders does not
// replace ISReflectionsRayTracing). Depth is LiteShaders' forward-convention main depth (Reverse-Z mirror), like every
// LiteShaders compute pass, instead of Bottled's REVERSE_Z compile.
#include "Features/DynamicCubemaps.h"

#include "D3D.h"
#include "Feature.h"
#include "Hooks.h"
#include "PerfOverlay.h"
#include "PostProcess.h"
#include "ShaderCompiler.h"
#include "SharedData.h"
#include "Features/LinearLighting.h"

#include <imgui.h>

namespace
{
	constexpr UINT kMipLevels = 9;  // Bottled MIPLEVELS (vanilla cube 256 = 1 << (9 - 1); larger cubes keep 9 mips, as Bottled)

	// ---- Bottled DynamicCubemaps.h constant buffers (CaptureCommon.hlsli UpdateData b0, SpecularIrradianceCS b0) ----
	struct alignas(16) UpdateCubemapCB
	{
		float         CameraPreviousPosAdjust[3];
		std::uint32_t CaptureIndex;
		float         CaptureDeltaTime;
		std::uint32_t ResetCapture;
		std::uint32_t pad0[2];
	};
	static_assert(sizeof(UpdateCubemapCB) == 32);
	struct alignas(16) SpecularMapFilterSettingsCB
	{
		float roughness;
		float pad[3];
	};

	// Bottled GetComputeShader* (file + define)
	enum Shader
	{
		kDetect,
		kUpdate,
		kUpdateReflections,
		kUpdateFakeReflections,
		kInfer,
		kInferReflections,
		kInferFakeReflections,
		kSpecularIrradiance,
		kShaderCount
	};
	constexpr std::pair<const char*, const char*> kShaders[kShaderCount] = {
		{ "DetectCaptureLightingCS.hlsl", nullptr }, { "UpdateCubemapCS.hlsl", nullptr }, { "UpdateCubemapCS.hlsl", "REFLECTIONS" },
		{ "UpdateCubemapCS.hlsl", "FAKEREFLECTIONS" }, { "InferCubemapCS.hlsl", nullptr }, { "InferCubemapCS.hlsl", "REFLECTIONS" },
		{ "InferCubemapCS.hlsl", "FAKEREFLECTIONS" }, { "SpecularIrradianceCS.hlsl", nullptr }
	};
	using ShaderSet = std::array<ComPtr<ID3D11ComputeShader>, kShaderCount>;

	struct Cube
	{
		ComPtr<ID3D11Texture2D>           tex;
		ComPtr<ID3D11ShaderResourceView>  srv;
		ComPtr<ID3D11UnorderedAccessView> uav;  // Texture2DArray, mip 0
	};

	template <class... Args>
	void Check(HRESULT a_hr, std::format_string<Args...> a_what, Args&&... a_args)
	{
		if (FAILED(a_hr))
			throw std::runtime_error(std::format("{} failed ({:#x})", std::format(a_what, std::forward<Args>(a_args)...), static_cast<std::uint32_t>(a_hr)));
	}

	// Bottled SetupResources: the engine cube's description with UAV access, 9 mips, GENERATE_MIPS, given format
	Cube MakeCube(D3D11_TEXTURE2D_DESC a_desc, D3D11_SHADER_RESOURCE_VIEW_DESC a_srv, DXGI_FORMAT a_format, const char* a_name)
	{
		Cube c;
		a_desc.BindFlags |= D3D11_BIND_UNORDERED_ACCESS;
		a_desc.MipLevels = kMipLevels;
		a_desc.MiscFlags |= D3D11_RESOURCE_MISC_GENERATE_MIPS;
		a_desc.Format = a_srv.Format = a_format;
		a_srv.TextureCube.MipLevels = kMipLevels;
		D3D11_UNORDERED_ACCESS_VIEW_DESC uav{ a_format, D3D11_UAV_DIMENSION_TEXTURE2DARRAY };
		uav.Texture2DArray.ArraySize = a_desc.ArraySize;
		Check(D3D::device->CreateTexture2D(&a_desc, nullptr, &c.tex), "DynamicCubemaps {} texture", a_name);
		Check(D3D::device->CreateShaderResourceView(c.tex.Get(), &a_srv, &c.srv), "DynamicCubemaps {} SRV", a_name);
		Check(D3D::device->CreateUnorderedAccessView(c.tex.Get(), &uav, &c.uav), "DynamicCubemaps {} UAV", a_name);
		return c;
	}

	// Bottled loads defaultcubemap.dds with DirectXTex; LiteShaders has no DDS loader, so this reads the one file it
	// ships: legacy DDS, DXT1, 32x32 cube, 6 mips (validated, anything else throws)
	ComPtr<ID3D11ShaderResourceView> LoadDefaultCubemap()
	{
		const std::filesystem::path path = "Data\\Shaders\\DynamicCubemaps\\defaultcubemap.dds";
		constexpr std::uint32_t kSize = 32, kMips = 6, kHeader = 128, kCubeAllFaces = 0xFE00;
		std::ifstream in(path, std::ios::binary);
		std::vector<std::uint8_t> bytes((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
		const auto u32 = [&](std::size_t a_offset) {
			std::uint32_t v = 0;
			std::memcpy(&v, bytes.data() + a_offset, 4);
			return v;
		};
		std::array<D3D11_SUBRESOURCE_DATA, 6 * kMips> init{};
		std::size_t offset = kHeader;
		for (UINT face = 0; face < 6; ++face)
			for (UINT mip = 0; mip < kMips; ++mip) {
				const UINT blocks = std::max(1u, ((kSize >> mip) + 3) / 4);
				init[face * kMips + mip] = { bytes.data() + offset, blocks * 8, 0 };
				offset += blocks * blocks * 8;
			}
		if (bytes.size() != offset || std::memcmp(bytes.data(), "DDS ", 4) != 0 || u32(12) != kSize || u32(16) != kSize || u32(28) != kMips ||
			std::memcmp(bytes.data() + 84, "DXT1", 4) != 0 || (u32(112) & kCubeAllFaces) != kCubeAllFaces)
			throw std::runtime_error(std::format("{} missing or not a DXT1 32x32 cube with 6 mips", path.string()));
		const D3D11_TEXTURE2D_DESC desc{ kSize, kSize, kMips, 6, DXGI_FORMAT_BC1_UNORM, { 1, 0 }, D3D11_USAGE_IMMUTABLE, D3D11_BIND_SHADER_RESOURCE, 0,
			D3D11_RESOURCE_MISC_TEXTURECUBE };
		ComPtr<ID3D11Texture2D>          tex;
		ComPtr<ID3D11ShaderResourceView> srv;
		Check(D3D::device->CreateTexture2D(&desc, init.data(), &tex), "DynamicCubemaps default cubemap");
		Check(D3D::device->CreateShaderResourceView(tex.Get(), nullptr, &srv), "DynamicCubemaps default cubemap SRV");
		return srv;
	}

	float Seconds()
	{
		static const auto start = std::chrono::steady_clock::now();
		return std::chrono::duration<float>(std::chrono::steady_clock::now() - start).count();
	}
}

class DynamicCubemapsFeature final : public Feature
{
public:
	// Bottled: core feature (IsCore, always loaded), so on by default
	std::string_view Id() const override { return "DynamicCubemaps"; }
	std::string_view DisplayName() const override { return "Dynamic Cubemaps"; }

	// Bottled HasShaderDefine: every class
	void ShaderDefines(std::vector<std::pair<std::string, std::string>>& a_out) const override { a_out.emplace_back("DYNAMIC_CUBEMAPS", ""); }

	void DrawSettings() override
	{
		ImGui::TextWrapped("Bottled Shaders port: a camera-centred cubemap captured from the screen and the water reflection "
						   "cubemap, used for ambient reflections (deferred composite, forward Lighting, water). Off = "
						   "LiteShaders' ambient-specular fallback. Toggling rebuilds the replaced shaders.");
		ImGui::Text("Status: %s", status);
		ImGui::Text("Reflections cube: %s%s", activeReflections ? "active" : "off", fakeReflections ? " (fake)" : "");
	}

	void FrameBoundary() override
	{
		++frame;
		auto* ui = RE::UI::GetSingleton();
		const bool loading = ui && ui->IsMenuOpen(RE::LoadingMenu::MENU_NAME);
		if (wasLoading && !loading)
			resetCapture[0] = resetCapture[1] = true;  // Bottled MenuOpenCloseEventHandler: new cell
		wasLoading = loading;
	}

	void OnResize() override {}  // the cubes follow the engine reflection cube, not the screen

	// ---------------- Bottled UpdateCubemap + PostDeferred ----------------
	void Update()
	{
		if (!enabled || failed || !SharedData::inMainWorld || updatedFrame == frame)
			return;
		updatedFrame = frame;
		TakeCompiled();
		try {
			// resources first (review FX-2): the default cube is then loaded while the compute shaders still compile; both
			// run every frame so the compile does not wait for the engine cube
			const bool resources = EnsureResources();
			if (ShadersReady() && resources)
				Step();
		} catch (const std::exception& e) {
			Fail(e.what());
		}
		// Bottled PostDeferred: PS t30 reflections cube (or env when reflections are off), t31 env cube; the fallback cube
		// until the first publish (review FX-2: DYNAMIC_CUBEMAPS is compiled in, so null read black)
		const bool                refl = activeReflections && valid[1];
		ID3D11ShaderResourceView* envView = valid[0] ? env.srv.Get() : Fallback();
		ID3D11ShaderResourceView* views[2]{ failed ? nullptr : (refl ? envReflections.srv.Get() : envView), failed ? nullptr : envView };
		D3D::context->PSSetShaderResources(30, 2, views);
	}

	ID3D11ShaderResourceView* EnvSRV() const
	{
		if (!enabled || failed)
			return nullptr;
		return valid[0] ? env.srv.Get() : Fallback();
	}

	// composite t7: env until the reflections cycle has published, as the PS path does (review FX-2)
	ID3D11ShaderResourceView* EnvReflectionsSRV() const
	{
		if (!enabled || failed)
			return nullptr;
		return valid[1] ? envReflections.srv.Get() : EnvSRV();
	}

	// before the first publish: Bottled's default cube (loaded with the resources), else the engine reflection cube;
	// null only before either exists (shortcut: unfiltered, the roughness mips clamp to the default cube's 6)
	ID3D11ShaderResourceView* Fallback() const
	{
		if (defaultCubemap)
			return defaultCubemap.Get();
		return d3d_cast<ID3D11ShaderResourceView>(
			RE::BSGraphics::Renderer::GetSingleton()->GetRendererData().cubemapRenderTargets[RE::RENDER_TARGETS_CUBEMAP::kREFLECTIONS].SRV);
	}

private:
	void SetStatus(const char* a_status)
	{
		if (status != a_status) {
			status = a_status;
			logger::info("[DynamicCubemaps] {}", a_status);
		}
	}

	// ---- compile on the pool (no render-thread compile, 0.10.5); Bottled Util::CompileShader adds COMPUTESHADER
	// and the common defines (ENABLE_LL under Linear Lighting) ----
	struct Variant
	{
		bool          linear = false;
		std::uint32_t generation = ~0u;
		bool          operator==(const Variant&) const = default;
	};

	bool ShadersReady()
	{
		const Variant want{ LinearLighting::Active(), ShaderCompiler::Generation() };
		if (want == ready && shaders[0])
			return true;
		if (compiling.load())
			return false;
		if (want == lastFailed) {
			SetStatus("compute shaders failed to compile (see log)");
			return false;
		}
		compiling = true;
		SetStatus("compiling");
		ShaderCompiler::Enqueue([this, want]() {
			ShaderSet next;
			bool      ok = true;
			for (int i = 0; i < kShaderCount && ok; ++i) {
				ShaderCompiler::Request req{ std::filesystem::path("Data") / "Shaders" / "DynamicCubemaps" / kShaders[i].first, "main", "cs_5_0", { { "COMPUTESHADER", "" } } };
				if (kShaders[i].second)
					req.defines.emplace_back(kShaders[i].second, "");
				if (want.linear)
					req.defines.emplace_back("ENABLE_LL", "");
				auto code = ShaderCompiler::Compile(req);
				ok = code && SUCCEEDED(D3D::device->CreateComputeShader(code->GetBufferPointer(), code->GetBufferSize(), nullptr, &next[i]));
				if (!ok)
					logger::error("[DynamicCubemaps] {} ({}) failed to compile", kShaders[i].first, kShaders[i].second ? kShaders[i].second : "no define");
			}
			std::scoped_lock lock(compileLock);
			pendingVariant = want;
			if (ok)
				pending = std::move(next);
			else
				pendingFailed = true;
			compiling = false;
		});
		return false;
	}

	void TakeCompiled()
	{
		std::scoped_lock lock(compileLock);
		if (pending[0]) {
			shaders = std::move(pending);
			pending = {};
			ready = pendingVariant;
			resetCapture[0] = resetCapture[1] = true;  // history from another colour space
		} else if (pendingFailed) {
			pendingFailed = false;
			lastFailed = pendingVariant;
		}
	}

	// ---- Bottled SetupResources, made on the first world frame (the engine reflection cube exists then) ----
	bool EnsureResources()
	{
		if (env.tex)
			return true;
		auto& cubemap = RE::BSGraphics::Renderer::GetSingleton()->GetRendererData().cubemapRenderTargets[RE::RENDER_TARGETS_CUBEMAP::kREFLECTIONS];
		auto* cubeTex = d3d_cast<ID3D11Texture2D>(cubemap.texture);
		auto* cubeSrv = d3d_cast<ID3D11ShaderResourceView>(cubemap.SRV);
		if (!cubeTex || !cubeSrv) {
			SetStatus("waiting for the engine reflection cubemap");
			return false;
		}
		D3D11_TEXTURE2D_DESC desc{};
		cubeTex->GetDesc(&desc);
		D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc{};
		cubeSrv->GetDesc(&srvDesc);
		// Bottled asserts 256 in debug builds only; its release build runs at the engine cube's size (dispatches use
		// desc.Width), e.g. 512 from a raised reflection-map INI setting. Needed: square, 6 faces, room for 9 mips.
		if (desc.Width < (1u << (kMipLevels - 1)) || desc.Height != desc.Width || desc.ArraySize != 6 || srvDesc.ViewDimension != D3D11_SRV_DIMENSION_TEXTURECUBE)
			throw std::runtime_error(std::format("engine reflection cubemap is {}x{} x{} (needs a square cube of at least 256)", desc.Width, desc.Height, desc.ArraySize));
		cubeSize = desc.Width;

		for (int i = 0; i < 2; ++i) {  // Bottled envCapture* (0) / envCapture*Reflections (1), R16G16B16A16_FLOAT
			capture[i] = MakeCube(desc, srvDesc, DXGI_FORMAT_R16G16B16A16_FLOAT, "capture");
			captureRaw[i] = MakeCube(desc, srvDesc, DXGI_FORMAT_R16G16B16A16_FLOAT, "capture raw");
			capturePosition[i] = MakeCube(desc, srvDesc, DXGI_FORMAT_R16G16B16A16_FLOAT, "capture position");
		}
		env = MakeCube(desc, srvDesc, DXGI_FORMAT_R11G11B10_FLOAT, "env");
		envReflections = MakeCube(desc, srvDesc, DXGI_FORMAT_R11G11B10_FLOAT, "env reflections");
		envFiltered = MakeCube(desc, srvDesc, DXGI_FORMAT_R11G11B10_FLOAT, "env filtered");
		envInferred = MakeCube(desc, srvDesc, DXGI_FORMAT_R11G11B10_FLOAT, "env inferred");
		const FLOAT clear[4]{};
		for (auto* c : { &env, &envReflections }) {
			D3D::context->ClearUnorderedAccessViewFloat(c->uav.Get(), clear);
			D3D::context->GenerateMips(c->srv.Get());
		}
		for (UINT level = 1; level < kMipLevels; ++level) {  // Bottled uavArray: envFiltered mips 1..8
			D3D11_UNORDERED_ACCESS_VIEW_DESC uav{ DXGI_FORMAT_R11G11B10_FLOAT, D3D11_UAV_DIMENSION_TEXTURE2DARRAY };
			uav.Texture2DArray.MipSlice = level;
			uav.Texture2DArray.ArraySize = desc.ArraySize;
			Check(D3D::device->CreateUnorderedAccessView(envFiltered.tex.Get(), &uav, &filteredMipUavs[level - 1]), "DynamicCubemaps filtered mip {} UAV", level);
		}

		// CaptureLightingState: one 16-byte structured element, zeroed (Bottled captureLightingState)
		const D3D11_BUFFER_DESC sb{ 16, D3D11_USAGE_DEFAULT, D3D11_BIND_UNORDERED_ACCESS, 0, D3D11_RESOURCE_MISC_BUFFER_STRUCTURED, 16 };
		Check(D3D::device->CreateBuffer(&sb, nullptr, &lightingState), "DynamicCubemaps capture lighting state");
		D3D11_UNORDERED_ACCESS_VIEW_DESC sbUav{ DXGI_FORMAT_UNKNOWN, D3D11_UAV_DIMENSION_BUFFER };
		sbUav.Buffer.NumElements = 1;
		Check(D3D::device->CreateUnorderedAccessView(lightingState.Get(), &sbUav, &lightingStateUav), "DynamicCubemaps lighting state UAV");
		const UINT zero[4]{};
		D3D::context->ClearUnorderedAccessViewUint(lightingStateUav.Get(), zero);

		// Bottled computeSampler: linear, wrap
		D3D11_SAMPLER_DESC sd{};
		sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
		sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_WRAP;
		sd.MaxAnisotropy = 1;
		sd.MaxLOD = D3D11_FLOAT32_MAX;
		Check(D3D::device->CreateSamplerState(&sd, &sampler), "DynamicCubemaps sampler");
		defaultCubemap = LoadDefaultCubemap();
		updateCB.Create(D3D::device);
		filterCB.Create(D3D::device);
		logger::info("[DynamicCubemaps] resources made: {}x{} cubes, {} mips", desc.Width, desc.Height, kMipLevels);
		return true;
	}

	// ---- one state-machine step (Bottled UpdateCubemap; its BC6H step is the plain publish copy here) ----
	void Step()
	{
		// Bottled Reset(): reflections active when the water reflection cube was rendered (Bottled ReflectionsPrepasses
		// from the same BSCubeMapCamera::RenderCubemap call; LiteShaders counts those calls, last frame), or exterior
		const bool interior = SharedData::InInterior();
		auto*      sky = RE::Sky::GetSingleton();
		activeReflections = Hooks::LastCubemapFrame().calls > 0;
		fakeReflections = activeReflections && sky && sky->flags.any(RE::Sky::Flags::kHideSky);
		if (!activeReflections && !interior)
			activeReflections = fakeReflections = true;

		// Bottled: reset when game time jumps (wait, timescale, console)
		if (auto* calendar = RE::Calendar::GetSingleton()) {
			const float hours = calendar->GetHoursPassed();
			if (std::abs(hours - previousHoursPassed) >= 0.01f)
				resetCapture[0] = resetCapture[1] = true;
			previousHoursPassed = hours;
		}

		// the capture reads kMAIN: nothing may hold it as a render target (forward path: the opaque pass just ended)
		D3D::context->OMSetRenderTargets(0, nullptr, nullptr);
		RE::BSGraphics::RendererShadowState::GetSingleton()->GetRuntimeData().stateUpdateFlags.set(RE::BSGraphics::ShaderFlags::DIRTY_RENDERTARGET);
		PerfOverlay::Scope scope("World", "Dynamic cubemaps");
		D3D::StateBackup backup;
		SharedData::BindForCompute();  // b4-b6 + forward PerFrame b12 (FrameBuffer / SharedData in CaptureCommon.hlsli)

		constexpr UINT kSplit = 2, kSplitB = kMipLevels - 1;  // Bottled kIrradianceSplit / kIrradianceSplitB
		const bool     refl = task >= 3;
		switch (task) {
		case 0:
		case 3:
			Capture(refl);
			Infer(refl);
			Irradiance(1, kSplit, true);
			break;
		case 1:
		case 4:
			Irradiance(kSplit, kSplitB, false);
			break;
		default:
			Irradiance(kSplitB, kMipLevels, false);
			D3D::context->CopyResource((refl ? envReflections : env).tex.Get(), envFiltered.tex.Get());  // Bottled CompressToBC6H publish
			valid[refl] = true;
			break;
		}
		task = task == 2 ? (activeReflections ? 3 : 0) : (task + 1) % 6;
		SetStatus("running");
	}

	// Bottled UpdateCubemapCapture
	void Capture(bool a_reflections)
	{
		auto*      c = D3D::context;
		const auto index = a_reflections ? 1u : 0u;
		ID3D11ShaderResourceView* srvs[2]{ D3D::DepthSRV(), D3D::GetTarget(RE::RENDER_TARGETS::kMAIN).srv };
		if (!srvs[0] || !srvs[1])
			return;
		c->CSSetShaderResources(0, 2, srvs);
		ID3D11UnorderedAccessView* uavs[4]{ capture[index].uav.Get(), captureRaw[index].uav.Get(), capturePosition[index].uav.Get(), lightingStateUav.Get() };
		c->CSSetUnorderedAccessViews(0, 4, uavs, nullptr);

		UpdateCubemapCB cb{};
		std::memcpy(cb.CameraPreviousPosAdjust, cameraPreviousPosAdjust[index], sizeof(cb.CameraPreviousPosAdjust));
		cb.CaptureIndex = index;
		const float now = Seconds();
		cb.CaptureDeltaTime = std::max(0.0f, now - previousCaptureTime[index]);
		cb.ResetCapture = resetCapture[index];
		previousCaptureTime[index] = now;
		resetCapture[index] = false;
		const auto eye = RE::BSGraphics::RendererShadowState::GetSingleton()->GetRuntimeData().posAdjust.getEye();
		cameraPreviousPosAdjust[index][0] = eye.x;
		cameraPreviousPosAdjust[index][1] = eye.y;
		cameraPreviousPosAdjust[index][2] = eye.z;
		updateCB.Update(c, cb);
		ID3D11Buffer* buffer = updateCB.Get();
		c->CSSetConstantBuffers(0, 1, &buffer);
		ID3D11SamplerState* s = sampler.Get();
		c->CSSetSamplers(0, 1, &s);

		c->CSSetShader(shaders[kDetect].Get(), nullptr, 0);
		c->Dispatch(1, 1, 1);
		c->CSSetShader(shaders[a_reflections ? (fakeReflections ? kUpdateFakeReflections : kUpdateReflections) : kUpdate].Get(), nullptr, 0);
		c->Dispatch((cubeSize + 7) / 8, (cubeSize + 7) / 8, 6);

		ID3D11UnorderedAccessView* nullUavs[4]{};
		ID3D11ShaderResourceView*  nullSrvs[2]{};
		c->CSSetUnorderedAccessViews(0, 4, nullUavs, nullptr);
		c->CSSetShaderResources(0, 2, nullSrvs);
	}

	// Bottled Inferrence
	void Infer(bool a_reflections)
	{
		auto* c = D3D::context;
		auto& src = capture[a_reflections ? 1 : 0];
		c->GenerateMips(src.srv.Get());
		auto* reflections = d3d_cast<ID3D11ShaderResourceView>(
			RE::BSGraphics::Renderer::GetSingleton()->GetRendererData().cubemapRenderTargets[RE::RENDER_TARGETS_CUBEMAP::kREFLECTIONS].SRV);
		ID3D11ShaderResourceView* srvs[3]{ src.srv.Get(), reflections, defaultCubemap.Get() };
		c->CSSetShaderResources(0, 3, srvs);
		ID3D11UnorderedAccessView* uav = envInferred.uav.Get();
		c->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);
		ID3D11SamplerState* s = sampler.Get();
		c->CSSetSamplers(0, 1, &s);
		c->CSSetShader(shaders[a_reflections ? (fakeReflections ? kInferFakeReflections : kInferReflections) : kInfer].Get(), nullptr, 0);
		c->Dispatch((cubeSize + 7) / 8, (cubeSize + 7) / 8, 6);
		ID3D11ShaderResourceView*  nullSrvs[3]{};
		ID3D11UnorderedAccessView* nullUav = nullptr;
		c->CSSetShaderResources(0, 3, nullSrvs);
		c->CSSetUnorderedAccessViews(0, 1, &nullUav, nullptr);
	}

	// Bottled Irradiance: pre-filtered specular mips [a_start, a_end) of envFiltered from envInferred
	void Irradiance(UINT a_start, UINT a_end, bool a_setup)
	{
		auto* c = D3D::context;
		if (a_setup) {
			for (UINT face = 0; face < 6; ++face)
				c->CopySubresourceRegion(envFiltered.tex.Get(), D3D11CalcSubresource(0, face, kMipLevels), 0, 0, 0, envInferred.tex.Get(),
					D3D11CalcSubresource(0, face, kMipLevels), nullptr);
			c->GenerateMips(envInferred.srv.Get());
		}
		ID3D11ShaderResourceView* srv = envInferred.srv.Get();
		c->CSSetShaderResources(0, 1, &srv);
		ID3D11SamplerState* s = sampler.Get();
		c->CSSetSamplers(0, 1, &s);
		c->CSSetShader(shaders[kSpecularIrradiance].Get(), nullptr, 0);
		ID3D11Buffer* buffer = filterCB.Get();
		c->CSSetConstantBuffers(0, 1, &buffer);
		const float deltaRoughness = 1.0f / std::max(float(kMipLevels - 1), 1.0f);
		UINT        size = cubeSize / 2;
		for (UINT i = 1; i < a_start; ++i)
			size /= 2;
		for (UINT level = a_start; level < a_end; ++level, size /= 2) {
			filterCB.Update(c, SpecularMapFilterSettingsCB{ level * deltaRoughness });
			ID3D11UnorderedAccessView* uav = filteredMipUavs[level - 1].Get();
			c->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);
			const UINT groups = std::max(1u, (size + 7u) / 8u);
			c->Dispatch(groups, groups, 6);
		}
		ID3D11ShaderResourceView*  nullSrv = nullptr;
		ID3D11UnorderedAccessView* nullUav = nullptr;
		c->CSSetShaderResources(0, 1, &nullSrv);
		c->CSSetUnorderedAccessViews(0, 1, &nullUav, nullptr);
	}

	UINT cubeSize = 1u << (kMipLevels - 1);  // the engine reflection cube's width (EnsureResources)

	// shaders (pool compile)
	ShaderSet                 shaders, pending;
	Variant                   ready{}, lastFailed{}, pendingVariant{};
	bool                      pendingFailed = false;
	std::mutex                compileLock;
	std::atomic<bool>         compiling{ false };

	// resources
	std::array<Cube, 2>                                       capture, captureRaw, capturePosition;
	Cube                                                      env, envReflections, envFiltered, envInferred;
	std::array<ComPtr<ID3D11UnorderedAccessView>, kMipLevels - 1> filteredMipUavs;
	ComPtr<ID3D11Buffer>                                      lightingState;
	ComPtr<ID3D11UnorderedAccessView>                         lightingStateUav;
	ComPtr<ID3D11SamplerState>                                sampler;
	ComPtr<ID3D11ShaderResourceView>                          defaultCubemap;
	PostProcess::ConstantBuffer<UpdateCubemapCB>              updateCB;
	PostProcess::ConstantBuffer<SpecularMapFilterSettingsCB>  filterCB;

	// Bottled state
	int   task = 0;  // Bottled NextTask: 0-2 env, 3-5 reflections
	bool  activeReflections = false, fakeReflections = false;
	bool  resetCapture[2]{ true, true };
	bool  valid[2]{};
	float cameraPreviousPosAdjust[2][3]{};
	float previousCaptureTime[2]{};
	float previousHoursPassed = 0.0f;

	std::uint64_t frame = 1, updatedFrame = 0;
	bool          wasLoading = false;
	const char*   status = "waiting for the first world frame";
};

namespace
{
	Feature::Registrar<DynamicCubemapsFeature> reg;
	DynamicCubemapsFeature& Self() { return Feature::Registrar<DynamicCubemapsFeature>::instance; }
}

namespace DynamicCubemaps
{
	bool Active() { return Self().enabled && !Self().failed; }
	void Update() { Self().Update(); }
	ID3D11ShaderResourceView* EnvSRV() { return Self().EnvSRV(); }
	ID3D11ShaderResourceView* EnvReflectionsSRV() { return Self().EnvReflectionsSRV(); }
}
