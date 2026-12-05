// ERLightShafts: "Elden Ring style" crepuscular rays as an HDR post effect (before the tonemap owner).
// Clean-room imitation of the structure of ER's LightShaft_* chain using Skyrim's own data:
//   sky mask at reduced res (depth >= sky threshold, bright sky only, sun proximity, screen-edge fade)
//   -> 1..3 iterative radial blur passes toward the sun's screen position (GPU Gems 3 decay/weight)
//   -> additive composite into the HDR scene with tint, sun colour and a sun-visibility fade.
// The sun is SharedData SunDirection projected through the engine PerFrame CameraViewProj (w = 0);
// rays fade out when the sun is behind the camera, far off-screen, below the horizon, or indoors.
// All passes live in Data\Shaders\LiteShaders\ERLightShafts.hlsl, selected by PASS_* defines.
#include "D3D.h"
#include "Feature.h"
#include "Features/LinearLighting.h"
#include "PostProcess.h"

#include <cmath>
#include <imgui.h>

namespace
{
	// ---- constants and GPU-side layouts (must match ERLightShafts.hlsl cbuffers) ----
	constexpr int         kMaxPasses = 3;
	constexpr int         kMaxSamples = 64;
	constexpr const char* kResolutions[] = { "Half", "Quarter" };
	constexpr const char* kDebugViews[] = { "Off", "Show sky mask", "Show rays" };

	struct Params
	{
		using float4 = std::array<float, 4>;
		float4 mask;  // sky depth, brightness threshold, edge fade, sun radius
		float4 blur;  // length, samples, decay, weight
		float4 comp;  // intensity, sun colour mix, elevation fade height, debug view
		float4 tint;  // rgb, aspect ratio
	};

	struct PassParams
	{
		std::array<float, 4> texel;
		std::array<float, 4> params;
	};

	// render target + views; w/h kept for viewport and texel sizes
	struct Target
	{
		ComPtr<ID3D11Texture2D>          tex;
		ComPtr<ID3D11RenderTargetView>   rtv;
		ComPtr<ID3D11ShaderResourceView> srv;
		std::uint32_t                    w = 0, h = 0;
	};

	Target MakeTarget(std::uint32_t a_w, std::uint32_t a_h, DXGI_FORMAT a_fmt)
	{
		Target t;
		t.w = a_w;
		t.h = a_h;
		D3D11_TEXTURE2D_DESC d{};
		d.Width = a_w;
		d.Height = a_h;
		d.MipLevels = 1;
		d.ArraySize = 1;
		d.Format = a_fmt;
		d.SampleDesc.Count = 1;
		d.Usage = D3D11_USAGE_DEFAULT;
		d.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
		if (FAILED(D3D::device->CreateTexture2D(&d, nullptr, &t.tex)) ||
			FAILED(D3D::device->CreateRenderTargetView(t.tex.Get(), nullptr, &t.rtv)) ||
			FAILED(D3D::device->CreateShaderResourceView(t.tex.Get(), nullptr, &t.srv)))
			throw std::runtime_error(std::format("ERLightShafts: cannot create {}x{} render target (format {})", a_w, a_h, static_cast<int>(a_fmt)));
		return t;
	}

	void ReadVec3(const nlohmann::json& a_j, const char* a_key, std::array<float, 3>& a_v)
	{
		if (auto it = a_j.find(a_key); it != a_j.end() && it->is_array() && it->size() == 3)
			for (std::size_t i = 0; i < 3; ++i)
				a_v[i] = (*it)[i].get<float>();
	}

	// cheap CPU-side interior test so the mask/blur passes are skipped indoors (the shader also checks InInterior)
	bool InInterior()
	{
		auto* tes = RE::TES::GetSingleton();
		return !tes || tes->interiorCell;
	}
}

class ERLightShafts final : public Feature
{
public:
	std::string_view Id() const override { return "ERLightShafts"; }
	std::string_view DisplayName() const override { return "Elden Ring Light Shafts"; }
	bool             IsPostEffect() const override { return true; }
	int              PostOrder() const override { return 100; }

	// ---- settings: defaults give soft, warm, long rays from bright sky gaps near the sun ----
	struct Settings
	{
		int                  resolution = 0;  // 0 half, 1 quarter
		float                skyDepth = 0.999999f;  // as ER fog since 0.11.4: 0.9999 = ridges ~150k units out read as sky
		float                threshold = 0.6f;    // sky luminance (encoded HDR) below this casts no rays
		float                edgeFade = 0.1f;     // uv width of the screen-edge mask fade
		float                sunRadius = 0.9f;    // sky farther than this (screen heights) from the sun is ignored
		float                length = 0.9f;       // fraction of the distance to the sun each ray spans
		int                  samples = 12;        // per pass
		int                  passes = 3;
		float                decay = 0.93f;
		float                weight = 1.0f;
		float                intensity = 0.6f;
		float                sunColorMix = 0.7f;  // 0 = tint only, 1 = tint x directional light colour
		float                elevationFade = 0.08f;  // sun dir z where rays reach full strength
		std::array<float, 3> tint{ 1.0f, 0.88f, 0.7f };
		int                  debugView = 0;
	};

	void LoadSettings(const nlohmann::json& a_j) override
	{
		auto& s = settings;
		s.resolution = a_j.value("resolution", s.resolution);
		s.skyDepth = a_j.value("skyDepth", s.skyDepth);
		if (s.skyDepth == 0.9999f)  // the old default saved in Settings.json: move it to the corrected one (review ER-2)
			s.skyDepth = Settings{}.skyDepth;
		s.threshold = a_j.value("threshold", s.threshold);
		s.edgeFade = a_j.value("edgeFade", s.edgeFade);
		s.sunRadius = a_j.value("sunRadius", s.sunRadius);
		s.length = a_j.value("length", s.length);
		s.samples = a_j.value("samples", s.samples);
		s.passes = a_j.value("passes", s.passes);
		s.decay = a_j.value("decay", s.decay);
		s.weight = a_j.value("weight", s.weight);
		s.intensity = a_j.value("intensity", s.intensity);
		s.sunColorMix = a_j.value("sunColorMix", s.sunColorMix);
		s.elevationFade = a_j.value("elevationFade", s.elevationFade);
		ReadVec3(a_j, "tint", s.tint);
		s.debugView = a_j.value("debugView", s.debugView);
		Sanitize();
	}

	void SaveSettings(nlohmann::json& a_j) const override
	{
		const auto& s = settings;
		a_j["resolution"] = s.resolution;
		a_j["skyDepth"] = s.skyDepth;
		a_j["threshold"] = s.threshold;
		a_j["edgeFade"] = s.edgeFade;
		a_j["sunRadius"] = s.sunRadius;
		a_j["length"] = s.length;
		a_j["samples"] = s.samples;
		a_j["passes"] = s.passes;
		a_j["decay"] = s.decay;
		a_j["weight"] = s.weight;
		a_j["intensity"] = s.intensity;
		a_j["sunColorMix"] = s.sunColorMix;
		a_j["elevationFade"] = s.elevationFade;
		a_j["tint"] = s.tint;
		a_j["debugView"] = s.debugView;
	}

	// ---- UI ----
	void DrawSettings() override
	{
		auto& s = settings;
		if (ImGui::Button("Reset to defaults"))
			s = Settings{};

		ImGui::SeparatorText("Sky mask");
		ImGui::Combo("Resolution", &s.resolution, kResolutions, static_cast<int>(std::size(kResolutions)));
		ImGui::SliderFloat("Sky depth", &s.skyDepth, 0.99f, 1.0f, "%.6f");
		ImGui::SliderFloat("Brightness threshold", &s.threshold, 0.0f, 4.0f, "%.2f");
		ImGui::SliderFloat("Sun radius", &s.sunRadius, 0.1f, 3.0f, "%.2f");
		ImGui::SliderFloat("Edge fade", &s.edgeFade, 0.0f, 0.5f, "%.2f");

		ImGui::SeparatorText("Rays");
		ImGui::SliderFloat("Length", &s.length, 0.05f, 1.0f, "%.2f");
		ImGui::SliderInt("Samples per pass", &s.samples, 4, kMaxSamples);
		ImGui::SliderInt("Passes", &s.passes, 1, kMaxPasses);
		ImGui::SliderFloat("Decay", &s.decay, 0.5f, 1.0f, "%.3f");
		ImGui::SliderFloat("Weight", &s.weight, 0.0f, 4.0f, "%.2f");

		ImGui::SeparatorText("Composite");
		ImGui::SliderFloat("Intensity", &s.intensity, 0.0f, 4.0f, "%.2f");
		ImGui::ColorEdit3("Tint", s.tint.data());
		ImGui::SliderFloat("Sun colour mix", &s.sunColorMix, 0.0f, 1.0f, "%.2f");
		ImGui::SliderFloat("Elevation fade", &s.elevationFade, 0.001f, 0.5f, "%.3f");
		ImGui::Combo("Debug view", &s.debugView, kDebugViews, static_cast<int>(std::size(kDebugViews)));
		Sanitize();  // ctrl+click can type past slider ranges
	}

	// ---- GPU lifetime: shaders recompiled on every call (hot reload), targets lazily per size ----
	void SetupResources() override
	{
		auto compile = [](const char* a_pass) {
			std::vector<std::pair<std::string, std::string>> defines;
			if (a_pass)
				defines.emplace_back(a_pass, "1");
			auto ps = PostProcess::CompilePS("ERLightShafts.hlsl", defines);
			if (!ps)
				throw std::runtime_error(std::format("ERLightShafts.hlsl ({}) failed to compile, see the log", a_pass ? a_pass : "composite"));
			return ps;
		};
		auto mask = compile("PASS_MASK");
		auto blur = compile("PASS_BLUR");
		auto composite = compile(nullptr);
		psMask = std::move(mask);
		psBlur = std::move(blur);
		psComposite = std::move(composite);

		if (!paramsCb.Get()) {
			paramsCb.Create(D3D::device);
			passCb.Create(D3D::device);
			if (!paramsCb.Get() || !passCb.Get())
				throw std::runtime_error("ERLightShafts: constant buffer creation failed");
		}
		logger::info("[{}] shaders compiled", Id());
	}

	void OnResize() override
	{
		for (auto& t : targets)
			t = {};
	}

	// ---- per frame: mask -> blur passes -> composite ----
	bool PostProcess(PostContext& a_ctx) override
	{
		if (!psComposite || !paramsCb.Get()) {
			failed = true;
			failReason = "resources not set up";
			return false;
		}
		auto* c = D3D::context;
		const auto& s = settings;

		const std::uint32_t div = s.resolution == 1 ? 4u : 2u;
		const std::uint32_t w = std::max(a_ctx.width / div, 1u), h = std::max(a_ctx.height / div, 1u);
		bool haveTargets = targets[0].tex && targets[0].w == w && targets[0].h == h;
		if (!haveTargets) {
			try {
				for (auto& t : targets)
					t = MakeTarget(w, h, DXGI_FORMAT_R11G11B10_FLOAT);
				haveTargets = true;
				logger::info("[{}] targets {}x{}", Id(), w, h);
			} catch (const std::exception& e) {
				targets = {};
				failed = true;  // skipped from next frame; this frame still composites (pass-through)
				failReason = e.what();
				logger::error("[{}] {}", Id(), e.what());
			}
		}

		UpdateParams(a_ctx);
		ID3D11Buffer* cbs[] = { paramsCb.Get(), passCb.Get() };
		c->PSSetConstantBuffers(0, 2, cbs);

		// no depth, indoors or nothing to add: composite with no rays (null SRV reads 0) = pass-through
		ID3D11ShaderResourceView* rays = nullptr;
		if (haveTargets && a_ctx.depth && !InInterior() && (s.intensity > 0.0f || s.debugView != 0)) {
			Draw(psMask.Get(), targets[0], { a_ctx.input, nullptr });
			int src = 0;
			if (s.debugView != 1) {
				// pass k steps length / N^(k+1): coarse decayed pass first, then finer smoothing passes
				float step = 1.0f / static_cast<float>(s.samples);
				const int passes = std::clamp(s.passes, 1, 3);  // never trust a hand-edited file for a draw count
				for (int k = 0; k < passes; ++k, step /= static_cast<float>(s.samples)) {
					Draw(psBlur.Get(), targets[src ^ 1], { targets[src].srv.Get(), nullptr }, step, k == 0 ? 1.0f : 0.0f);
					src ^= 1;
				}
			}
			rays = targets[src].srv.Get();
		}

		DrawTo(psComposite.Get(), a_ctx.output, a_ctx.width, a_ctx.height, { a_ctx.input, rays });
		UnbindTarget();
		SetSources({});
		return true;
	}

private:
	using Sources = std::array<ID3D11ShaderResourceView*, 2>;

	void Sanitize() override
	{
		auto& s = settings;
		s.resolution = std::clamp(s.resolution, 0, static_cast<int>(std::size(kResolutions)) - 1);
		s.samples = std::clamp(s.samples, 1, kMaxSamples);
		s.passes = std::clamp(s.passes, 1, kMaxPasses);
		s.debugView = std::clamp(s.debugView, 0, static_cast<int>(std::size(kDebugViews)) - 1);
		s.decay = std::clamp(s.decay, 0.0f, 1.0f);
		s.length = std::clamp(s.length, 0.0f, 1.0f);  // > 1 would sample past the sun
	}

	// ---- pass helpers ----
	static void UnbindTarget()
	{
		ID3D11RenderTargetView* nullRtv = nullptr;
		D3D::context->OMSetRenderTargets(1, &nullRtv, nullptr);
	}

	static void SetSources(const Sources& a_srvs)
	{
		D3D::context->PSSetShaderResources(0, static_cast<UINT>(a_srvs.size()), a_srvs.data());
	}

	// unbind the previous output first so it can be read here without the runtime nulling the SRV
	void DrawTo(ID3D11PixelShader* a_ps, ID3D11RenderTargetView* a_rtv, std::uint32_t a_w, std::uint32_t a_h, const Sources& a_srvs, float a_p0 = 0.0f, float a_p1 = 0.0f)
	{
		UnbindTarget();
		SetSources(a_srvs);
		passCb.Update(D3D::context, PassParams{ { 1.0f / static_cast<float>(a_w), 1.0f / static_cast<float>(a_h), 0.0f, 0.0f }, { a_p0, a_p1, 0.0f, 0.0f } });
		PostProcess::DrawFullscreen(a_ps, a_rtv, a_w, a_h);
	}

	void Draw(ID3D11PixelShader* a_ps, const Target& a_dst, const Sources& a_srvs, float a_p0 = 0.0f, float a_p1 = 0.0f)
	{
		DrawTo(a_ps, a_dst.rtv.Get(), a_dst.w, a_dst.h, a_srvs, a_p0, a_p1);
	}

	void UpdateParams(const PostContext& a_ctx)
	{
		const auto& s = settings;
		Params p{};
		p.mask = { s.skyDepth, s.threshold, s.edgeFade, s.sunRadius };
		p.blur = { s.length, static_cast<float>(s.samples), s.decay, s.weight };
		p.comp = { s.intensity, s.sunColorMix, s.elevationFade, static_cast<float>(s.debugView) };
		const auto tint = LinearLighting::ToWorking({ s.tint[0], s.tint[1], s.tint[2] });  // sRGB picker -> working space
		p.tint = { tint.red, tint.green, tint.blue, static_cast<float>(a_ctx.width) / static_cast<float>(std::max(a_ctx.height, 1u)) };
		paramsCb.Update(D3D::context, p);
	}

	// ---- state ----
	Settings settings;

	ComPtr<ID3D11PixelShader>               psMask, psBlur, psComposite;
	PostProcess::ConstantBuffer<Params>     paramsCb;
	PostProcess::ConstantBuffer<PassParams> passCb;
	std::array<Target, 2>                   targets;  // mask / blur ping-pong
};

static Feature::Registrar<ERLightShafts> reg;
