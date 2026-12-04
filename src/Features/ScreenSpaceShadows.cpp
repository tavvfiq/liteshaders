// Screen-Space Shadows (contact shadows): forward port of Community Shaders Features/ScreenSpaceShadows
// (bottled-shaders src/Features/ScreenSpaceShadows.cpp, Bend Studio's screen-space shadow algorithm).
//
// Per frame, in Feature::Prepass (main world, before the first opaque batch - CS PrepassPasses -> PostPrepass):
//   1. RaymarchCS marches from every pixel of the z-prepass depth copy toward the sun in screen space
//      (Bend's dispatch list, src/Features/ScreenSpaceShadows/bend_sss_cpu.h) into an R8G8 texture
//      (x = front-face visibility, y = back-face), then DenoiseCS smooths it (cross-ray + tile pass, CS default on).
//   2. The texture is bound at PS t45; the replaced Lighting / RunGrass shaders (SCREEN_SPACE_SHADOWS) multiply
//      the sun's shadow by it. CS applies it in its deferred composite; LiteShaders is forward-only, so
//      tools/patches/40-sss-forward.patch (LS_SSS_FORWARD) applies it in the forward Lighting PS, weighted by a
//      depth match against the z-prepass so fragments that are not the prepass surface keep their shadow.
// Exteriors only (Sky mode full), like CS. Dropped vs CS: shadow-mask filter (optional CS extra), reverse-Z,
// terrain blending depth, dynamic resolution.
#include "D3D.h"
#include "Feature.h"
#include "PostProcess.h"
#include "ShaderCompiler.h"
#include "SharedData.h"
#include "Features/ERAOShadows.h"
#include "Features/ReverseZ.h"

#pragma warning(push)
#pragma warning(disable: 4244)  // Bend reference code (Apache-2.0), kept verbatim
#include "Features/ScreenSpaceShadows/bend_sss_cpu.h"
#pragma warning(pop)

#include <imgui.h>

namespace
{
	// ---- RaymarchCS / DenoiseCS cbuffer PerFrame at b1 (ScreenSpaceShadows/RaymarchCS.hlsl) ----
	struct alignas(16) RaymarchCB
	{
		float         LightCoordinate[4];
		std::int32_t  WaveOffset[2];
		float         FarDepthValue;
		float         NearDepthValue;
		float         InvDepthTextureSize[2];
		float         DynamicRes[2];
		float         SurfaceThickness;
		float         BilinearThreshold;
		float         ShadowContrast;
		std::uint32_t Enable;
		std::uint32_t SampleCount;
		float         MaxRayLength;
		std::uint32_t SettingsPad[2];
		float         LightProjection[4];
		float         CameraData[4];
	};
	static_assert(sizeof(RaymarchCB) == 112, "must match ScreenSpaceShadows/RaymarchCS.hlsl cbuffer PerFrame");
	static_assert(offsetof(RaymarchCB, LightProjection) == 80);

	// PerFrame (Common/FrameBuffer.hlsli) CameraViewProj: row_major float4x4 at c8
	constexpr std::size_t kCameraViewProjOffset = 128;

	struct Tex
	{
		ComPtr<ID3D11Texture2D>           res;
		ComPtr<ID3D11ShaderResourceView>  srv;
		ComPtr<ID3D11UnorderedAccessView> uav;
	};

	Tex MakeTex(UINT a_width, UINT a_height)
	{
		Tex t;
		const D3D11_TEXTURE2D_DESC desc{ a_width, a_height, 1, 1, DXGI_FORMAT_R8G8_UNORM, { 1, 0 }, D3D11_USAGE_DEFAULT,
			D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS, 0, 0 };
		if (FAILED(D3D::device->CreateTexture2D(&desc, nullptr, &t.res)) || FAILED(D3D::device->CreateShaderResourceView(t.res.Get(), nullptr, &t.srv)) ||
			FAILED(D3D::device->CreateUnorderedAccessView(t.res.Get(), nullptr, &t.uav)))
			throw std::runtime_error(std::format("contact shadow texture {}x{} creation failed", a_width, a_height));
		return t;
	}
}

class ScreenSpaceShadows final : public Feature
{
public:
	ScreenSpaceShadows() { enabled = false; }  // opt-in until tested in game

	std::string_view Id() const override { return "ScreenSpaceShadows"; }
	std::string_view DisplayName() const override { return "Contact Shadows (screen space)"; }

	// ---- settings: CS BendSettings defaults ----
	struct Settings
	{
		float surfaceThickness = 0.01f;
		float bilinearThreshold = 0.02f;
		float shadowContrast = 1.0f;
		int   sampleCount = 1;  // x60 samples at 1080p, scaled with resolution (CS GetScaledSampleCount)
		float maxRayLength = 24.0f;
		bool  denoise = true;
	} settings;

	void LoadSettings(const nlohmann::json& a_j) override
	{
		auto& s = settings;
		s.surfaceThickness = a_j.value("surfaceThickness", s.surfaceThickness);
		s.bilinearThreshold = a_j.value("bilinearThreshold", s.bilinearThreshold);
		s.shadowContrast = a_j.value("shadowContrast", s.shadowContrast);
		s.sampleCount = a_j.value("sampleCount", s.sampleCount);
		s.maxRayLength = a_j.value("maxRayLength", s.maxRayLength);
		s.denoise = a_j.value("denoise", s.denoise);
	}

	void SaveSettings(nlohmann::json& a_j) const override
	{
		const auto& s = settings;
		a_j["surfaceThickness"] = s.surfaceThickness;
		a_j["bilinearThreshold"] = s.bilinearThreshold;
		a_j["shadowContrast"] = s.shadowContrast;
		a_j["sampleCount"] = s.sampleCount;
		a_j["maxRayLength"] = s.maxRayLength;
		a_j["denoise"] = s.denoise;
	}

	void Sanitize() override
	{
		auto& s = settings;
		const Settings d{};
		auto clamp = [](auto& v, auto def, auto lo, auto hi) { v = std::isfinite(static_cast<double>(v)) ? std::clamp(v, lo, hi) : def; };
		clamp(s.surfaceThickness, d.surfaceThickness, 0.0f, 0.05f);
		clamp(s.bilinearThreshold, d.bilinearThreshold, 0.0f, 1.0f);
		clamp(s.shadowContrast, d.shadowContrast, 0.0f, 4.0f);
		clamp(s.sampleCount, d.sampleCount, 1, 4);
		clamp(s.maxRayLength, d.maxRayLength, 0.0f, 128.0f);
	}

	void DrawSettings() override
	{
		auto& s = settings;
		if (ImGui::Button("Reset to defaults"))
			s = Settings{};
		ImGui::TextWrapped("Sun contact shadows marched in screen space from the depth buffer (Community Shaders port, "
						   "Bend Studio algorithm). Exteriors only.");
		if (ERAOShadows::ShadowsActive())
			ImGui::TextWrapped("Inactive: Elden Ring contact shadows are on (only one contact-shadow pass applies).");
		else
			ImGui::Text("Status: %s", status);
		ImGui::SliderInt("Quality", &s.sampleCount, 1, 4, "%d", ImGuiSliderFlags_AlwaysClamp);
		ImGui::SliderFloat("Max ray length", &s.maxRayLength, 0.0f, 128.0f, "%.1f");
		ImGui::SliderFloat("Surface thickness", &s.surfaceThickness, 0.0f, 0.05f, "%.3f");
		ImGui::SliderFloat("Bilinear threshold", &s.bilinearThreshold, 0.0f, 1.0f, "%.3f");
		ImGui::SliderFloat("Shadow contrast", &s.shadowContrast, 0.0f, 4.0f, "%.2f");
		ImGui::Checkbox("Denoise", &s.denoise);
	}

	// Lighting + RunGrass read t45 (40-sss-forward.patch adds the forward Lighting path)
	void ShaderDefines(std::vector<std::pair<std::string, std::string>>& a_out) const override
	{
		if (ERAOShadows::ShadowsActive())  // ER contact shadows replace this port; never both
			return;
		a_out.emplace_back("SCREEN_SPACE_SHADOWS", "");
		a_out.emplace_back("LS_SSS_FORWARD", "");
	}

	// everything on first use: a disabled feature costs nothing at startup
	void SetupResources() override {}
	void OnResize() override
	{
		SharedData::SetSSSView(nullptr);  // SharedData keeps a raw pointer and rebinds it every frame
		DropTexture();
	}

	bool UsesPrepass() const override { return true; }

	void FrameBoundary() override
	{
		if (!enabled || ERAOShadows::ShadowsActive()) {
			SharedData::SetSSSView(nullptr);
			DropTexture();
		}
	}

	void Prepass() override
	{
		if (ERAOShadows::ShadowsActive())
			return SetStatus("inactive: ER contact shadows are on");
		// a missing shader must not leave SCREEN_SPACE_SHADOWS reading an unbound (0 = no sun) or stale t45:
		// throwing makes Feature::PrepassAll call Fail(), which drops the define with a shader-cache clear
		if (!EnsureResources())
			throw std::runtime_error(status);
		auto* c = D3D::context;
		SharedData::SetSSSView(nullptr);  // the texture is a UAV below
		auto* sky = RE::Sky::GetSingleton();
		const bool draw = sky && sky->mode.get() == RE::Sky::Mode::kFull && !SharedData::Current().InInterior;
		if (draw || !cleared) {
			const FLOAT white[4]{ 1, 1, 1, 1 };
			c->ClearUnorderedAccessViewFloat(shadows.uav.Get(), white);
		}
		cleared = !draw;
		if (draw)
			Draw();
		else
			SetStatus("idle: interior / no full sky");
		SharedData::SetSSSView(shadows.srv.Get());
	}

private:
	void SetStatus(const char* a_status)
	{
		if (a_status != status)
			logger::debug("[{}] status: {}", Id(), a_status);
		status = a_status;
	}

	// callers unbind t45 first (SharedData::SetSSSView(nullptr))
	void DropTexture()
	{
		shadows = denoised = {};
		width = height = 0;
		cleared = false;
	}

	// CS GetScaledSampleCount: x60 per quality step at 1080p, scaled with sqrt(area), multiple of 8 (>= 8)
	std::uint32_t SampleCount() const
	{
		const float area = std::sqrt((static_cast<float>(width) * height) / (1920.0f * 1080.0f));
		auto n = static_cast<std::uint32_t>(std::round(std::clamp(settings.sampleCount, 1, 4) * 60 * area));
		return std::max(((n + 7u) / 8u) * 8u, 8u);
	}

	bool EnsureResources()
	{
		auto* mainTex = D3D::GetTarget(RE::RENDER_TARGETS::kMAIN).texture;
		if (!mainTex) {
			SetStatus("no kMAIN render target");
			return false;
		}
		D3D11_TEXTURE2D_DESC desc{};
		mainTex->GetDesc(&desc);
		if (desc.Width != width || desc.Height != height) {
			SharedData::SetSSSView(nullptr);
			DropTexture();
			shadows = MakeTex(desc.Width, desc.Height);  // throws -> Fail (Feature::PrepassAll guard)
			denoised = MakeTex(desc.Width, desc.Height);
			width = desc.Width;
			height = desc.Height;
			logger::info("[{}] textures {}x{}", Id(), width, height);
		}
		if (!cbuffer.Get())
			cbuffer.Create(D3D::device);
		if (!sampler) {
			// point, clamp-to-border with the far depth (1.0, no reverse-Z): off-screen samples never occlude
			D3D11_SAMPLER_DESC sd{};
			sd.Filter = D3D11_FILTER_MIN_MAG_MIP_POINT;
			sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_BORDER;
			sd.MaxAnisotropy = 1;
			sd.MaxLOD = D3D11_FLOAT32_MAX;
			sd.BorderColor[0] = sd.BorderColor[1] = sd.BorderColor[2] = sd.BorderColor[3] = 1.0f;
			if (FAILED(D3D::device->CreateSamplerState(&sd, &sampler)))
				throw std::runtime_error("contact shadow sampler creation failed");
		}
		const auto samples = SampleCount();
		if (samples != compiledSamples || ShaderCompiler::Generation() != compiledGeneration) {
			compiledSamples = samples;
			compiledGeneration = ShaderCompiler::Generation();
			raymarch = Compile("RaymarchCS.hlsl", { { "SAMPLE_COUNT", std::to_string(samples) } });
			denoiseCross = Compile("DenoiseCS.hlsl", { { "CROSS_RAY", "" } });
			denoiseTile = Compile("DenoiseCS.hlsl", {});
		}
		if (!raymarch) {
			SetStatus("RaymarchCS failed to compile (see log)");
			return false;
		}
		return true;
	}

	ComPtr<ID3D11ComputeShader> Compile(const char* a_file, ShaderCompiler::Defines a_defines)
	{
		ComPtr<ID3D11ComputeShader> cs;
		const auto path = std::filesystem::path("Data") / "Shaders" / "ScreenSpaceShadows" / a_file;
		if (auto code = ShaderCompiler::Compile({ path, "main", "cs_5_0", std::move(a_defines) }))
			D3D::device->CreateComputeShader(code->GetBufferPointer(), code->GetBufferSize(), nullptr, &cs);
		if (!cs)
			logger::error("[{}] {} failed to compile", Id(), a_file);
		return cs;
	}

	// CS DrawShadows
	void Draw()
	{
		auto* c = D3D::context;
		const auto& shared = SharedData::Current();
		float viewProj[16];
		if (!SharedData::PerFrameSnapshot(kCameraViewProjOffset, viewProj, sizeof(viewProj)))
			return SetStatus("idle: no main-camera snapshot this frame");
		auto* depth = ReverseZ::ForwardDepth(d3d_cast<ID3D11ShaderResourceView>(  // forward convention under Reverse-Z
			RE::BSGraphics::Renderer::GetSingleton()->GetDepthStencilData().depthStencils[RE::RENDER_TARGETS_DEPTHSTENCIL::kPOST_ZPREPASS_COPY].depthSRV));
		if (!depth)
			return SetStatus("idle: no z-prepass depth copy");

		// light direction (toward the light, w = 0) to clip space: CameraViewProj is row_major (clip = M * v)
		const float light[4] = { shared.DirLightDirection.x, shared.DirLightDirection.y, shared.DirLightDirection.z, 0.0f };
		float lightProj[4]{};
		for (int r = 0; r < 4; ++r)
			for (int k = 0; k < 4; ++k)
				lightProj[r] += viewProj[r * 4 + k] * light[k];

		// near/far now (CS Util::GetCameraData at dispatch); same globals as SharedData's b5 CameraData
		static auto* cameraNear = reinterpret_cast<float*>(REL::RelocationID(517032, 403540).address() + 0x40);
		static auto* cameraFar = reinterpret_cast<float*>(REL::RelocationID(517032, 403540).address() + 0x44);
		const float cameraData[4] = { *cameraFar, *cameraNear, *cameraFar - *cameraNear, *cameraFar * *cameraNear };

		int viewport[2] = { static_cast<int>(width), static_cast<int>(height) };
		int minBounds[2] = { 0, 0 };
		int maxBounds[2] = { viewport[0], viewport[1] };
		const auto list = Bend::BuildDispatchList(lightProj, viewport, minBounds, maxBounds);

		c->CSSetShaderResources(0, 1, &depth);
		ID3D11UnorderedAccessView* uav = shadows.uav.Get();
		c->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);
		ID3D11SamplerState* samp = sampler.Get();
		c->CSSetSamplers(0, 1, &samp);
		ID3D11Buffer* cb = cbuffer.Get();
		c->CSSetConstantBuffers(1, 1, &cb);
		c->CSSetShader(raymarch.Get(), nullptr, 0);

		const auto& s = settings;
		for (int i = 0; i < list.DispatchCount; ++i) {
			const auto& d = list.Dispatch[i];
			RaymarchCB data{};
			std::copy_n(list.LightCoordinate_Shader, 4, data.LightCoordinate);
			data.WaveOffset[0] = d.WaveOffset_Shader[0];
			data.WaveOffset[1] = d.WaveOffset_Shader[1];
			data.FarDepthValue = 1.0f;
			data.NearDepthValue = 0.0f;
			data.InvDepthTextureSize[0] = 1.0f / static_cast<float>(width);
			data.InvDepthTextureSize[1] = 1.0f / static_cast<float>(height);
			data.DynamicRes[0] = data.DynamicRes[1] = 1.0f;  // shortcut: no dynamic resolution; pass the engine ratio if DRS is ever used
			data.SurfaceThickness = s.surfaceThickness;
			data.BilinearThreshold = s.bilinearThreshold;
			data.ShadowContrast = s.shadowContrast;
			data.Enable = 1;
			data.SampleCount = static_cast<std::uint32_t>(s.sampleCount);
			data.MaxRayLength = s.maxRayLength;
			data.SettingsPad[1] = s.denoise ? 1u : 0u;  // CS BendSettings.Denoise sits in the pad
			std::copy_n(lightProj, 4, data.LightProjection);
			std::copy_n(cameraData, 4, data.CameraData);
			cbuffer.Update(c, data);
			c->Dispatch(static_cast<UINT>(d.WaveCount[0]), static_cast<UINT>(d.WaveCount[1]), static_cast<UINT>(d.WaveCount[2]));
		}

		// CS DenoiseShadows: cross-ray pass into the scratch texture, tile pass back (b1 still holds the last dispatch)
		if (s.denoise && denoiseCross && denoiseTile) {
			const UINT gx = (width + 7) / 8, gy = (height + 7) / 8;
			ID3D11ShaderResourceView* views[2] = { depth, shadows.srv.Get() };
			uav = denoised.uav.Get();
			c->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);
			c->CSSetShaderResources(0, 2, views);
			c->CSSetShader(denoiseCross.Get(), nullptr, 0);
			c->Dispatch(gx, gy, 1);

			views[1] = nullptr;
			c->CSSetShaderResources(0, 2, views);
			uav = shadows.uav.Get();
			c->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);
			views[1] = denoised.srv.Get();
			c->CSSetShaderResources(0, 2, views);
			c->CSSetShader(denoiseTile.Get(), nullptr, 0);
			c->Dispatch(gx, gy, 1);
		}

		ID3D11ShaderResourceView*  nullViews[2]{};
		ID3D11UnorderedAccessView* nullUav = nullptr;
		ID3D11SamplerState*        nullSampler = nullptr;
		ID3D11Buffer*              nullCb = nullptr;
		c->CSSetShaderResources(0, 2, nullViews);
		c->CSSetUnorderedAccessViews(0, 1, &nullUav, nullptr);
		c->CSSetSamplers(0, 1, &nullSampler);
		c->CSSetConstantBuffers(1, 1, &nullCb);
		c->CSSetShader(nullptr, nullptr, 0);
		SetStatus("running");
	}

	Tex                                         shadows, denoised;
	UINT                                        width = 0, height = 0;
	bool                                        cleared = false;
	PostProcess::ConstantBuffer<RaymarchCB>     cbuffer;
	ComPtr<ID3D11SamplerState>                  sampler;
	ComPtr<ID3D11ComputeShader>                 raymarch, denoiseCross, denoiseTile;
	std::uint32_t                               compiledSamples = 0;
	std::uint32_t                               compiledGeneration = ~0u;
	const char*                                 status = "waiting for the first world frame";
};

static Feature::Registrar<ScreenSpaceShadows> reg;
