// IBL (Image Based Lighting): forward-only port of Community Shaders Features/IBL (bottled-shaders
// src/Features/IBL.cpp, features/IBL/Shaders). Each frame DiffuseIBLCS projects the engine's sky reflections
// cubemap into L1 spherical harmonics (3x1 texture, one texel per colour channel); the replica shaders (IBL
// define) then use "vanilla ambient (DALC) + sky irradiance" as diffuse ambient and tint fog toward it.
// No engine hooks: the dispatch runs in Feature::Prepass (before the opaque pass), b6 settings at the frame boundary.
//
// Pinned vs CS (no Dynamic Cubemaps, no DDS assets in LiteShaders):
//   DALCMode 2 (DALC + Sky): the environment-cubemap SH is never built, EnvIBL (t76) stays unbound (reads 0, as CS's
//   cleared texture); UseStaticIBL 0: no static fallback cubemaps (t78/t79 unbound); EnableReflectionFallback 1
//   (CS default): beyond ~1024 units the vanilla DALC env term fades to sky-only IBL; ENB handoff 0.
// The replica only compiles IBL with Dynamic Cubemaps; tools/patches/20-ibl-forward.patch lifts that under LS_IBL_FORWARD.
#include "D3D.h"
#include "Feature.h"
#include "PostProcess.h"
#include "ShaderCompiler.h"
#include "SharedData.h"

#include <imgui.h>

namespace
{
	// ---- b6 IBLSettings (Common/SharedData.hlsli; CS IBL::PerFrame) ----
	struct alignas(16) IBLCB
	{
		std::uint32_t EnableIBL;
		std::uint32_t PreserveFogLuminance;
		std::uint32_t UseStaticIBL;
		float         DALCAmount;
		float         EnvIBLScale;
		float         SkyIBLScale;
		float         EnvIBLSaturation;
		float         SkyIBLSaturation;
		float         FogAmount;
		std::uint32_t DALCMode;
		std::uint32_t ENBSkyFalloff;
		float         SkySpecularIBLScale;
		std::uint32_t SkylightingAffectsEnv;
		std::uint32_t EnableReflectionFallback;
		float         ReflectionFallbackDistance;
		float         pad0;
	};
	static_assert(sizeof(IBLCB) == 64, "must match SharedData::IBLSettings (tools/compile_test.py)");

	bool MenuOpen(std::string_view a_menu)
	{
		auto* ui = RE::UI::GetSingleton();
		return ui && ui->IsMenuOpen(a_menu);
	}
}

class IBL final : public Feature
{
public:
	IBL() { enabled = false; }  // opt-in, like CS (EnableIBL defaults to 0 there)

	std::string_view Id() const override { return "IBL"; }
	std::string_view DisplayName() const override { return "Image Based Lighting (sky)"; }

	// ---- settings: CS defaults for the fields that still apply ----
	struct Settings
	{
		float dalcAmount = 1.0f;
		float skyScale = 1.0f;
		float skySaturation = 1.0f;
		float fogAmount = 0.0f;
		bool  preserveFogLuminance = false;
		bool  disableInWorldMap = true;
		bool  disableInLoadingScreen = true;
	} settings;

	void LoadSettings(const nlohmann::json& a_j) override
	{
		auto& s = settings;
		s.dalcAmount = a_j.value("dalcAmount", s.dalcAmount);
		s.skyScale = a_j.value("skyScale", s.skyScale);
		s.skySaturation = a_j.value("skySaturation", s.skySaturation);
		s.fogAmount = a_j.value("fogAmount", s.fogAmount);
		s.preserveFogLuminance = a_j.value("preserveFogLuminance", s.preserveFogLuminance);
		s.disableInWorldMap = a_j.value("disableInWorldMap", s.disableInWorldMap);
		s.disableInLoadingScreen = a_j.value("disableInLoadingScreen", s.disableInLoadingScreen);
	}

	void SaveSettings(nlohmann::json& a_j) const override
	{
		const auto& s = settings;
		a_j["dalcAmount"] = s.dalcAmount;
		a_j["skyScale"] = s.skyScale;
		a_j["skySaturation"] = s.skySaturation;
		a_j["fogAmount"] = s.fogAmount;
		a_j["preserveFogLuminance"] = s.preserveFogLuminance;
		a_j["disableInWorldMap"] = s.disableInWorldMap;
		a_j["disableInLoadingScreen"] = s.disableInLoadingScreen;
	}

	// slider ranges of the CS menu; non-finite -> default
	void Sanitize() override
	{
		const Settings d{};
		const auto clamp = [](float& a_v, float a_default, float a_lo, float a_hi) {
			a_v = std::isfinite(a_v) ? std::clamp(a_v, a_lo, a_hi) : a_default;
		};
		auto& s = settings;
		clamp(s.dalcAmount, d.dalcAmount, 0.0f, 1.0f);
		clamp(s.skyScale, d.skyScale, 0.0f, 10.0f);
		clamp(s.skySaturation, d.skySaturation, 0.0f, 2.0f);
		clamp(s.fogAmount, d.fogAmount, 0.0f, 1.0f);
	}

	void DrawSettings() override
	{
		auto& s = settings;
		if (ImGui::Button("Reset to defaults"))
			s = Settings{};
		ImGui::TextWrapped("Ambient = vanilla ambient (DALC) + sky irradiance from the sky reflections cubemap (Community Shaders port, DALC + Sky mode).");
		ImGui::SliderFloat("Sky IBL scale", &s.skyScale, 0.0f, 10.0f, "%.2f");
		ImGui::SliderFloat("Sky IBL saturation", &s.skySaturation, 0.0f, 2.0f, "%.2f");
		ImGui::SliderFloat("DALC amount", &s.dalcAmount, 0.0f, 1.0f, "%.2f");
		ImGui::SliderFloat("Fog mix", &s.fogAmount, 0.0f, 1.0f, "%.2f");
		ImGui::Checkbox("Preserve fog luminance", &s.preserveFogLuminance);
		ImGui::Checkbox("Disable in world map", &s.disableInWorldMap);
		ImGui::Checkbox("Disable in loading screens", &s.disableInLoadingScreen);
		Sanitize();
	}

	void ShaderDefines(std::vector<std::pair<std::string, std::string>>& a_out) const override
	{
		a_out.emplace_back("IBL", "1");
		a_out.emplace_back("LS_IBL_FORWARD", "1");  // tools/patches/20-ibl-forward.patch
	}

	// ---- GPU lifetime: compute shader + 3x1 RGBA16F sky SH target (zero until the first dispatch) ----
	void SetupResources() override
	{
		PollShaders();  // review LIGHT-1: queued on the pool; a failure throws from Prepass (-> Fail)
		if (skyIBL.uav)
			return;
		const D3D11_TEXTURE2D_DESC desc{ 3, 1, 1, 1, DXGI_FORMAT_R16G16B16A16_FLOAT, { 1, 0 }, D3D11_USAGE_DEFAULT,
			D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS, 0, 0 };
		const std::array<std::uint16_t, 12> zero{};
		const D3D11_SUBRESOURCE_DATA init{ zero.data(), 3 * 8, 0 };
		ComPtr<ID3D11Texture2D> tex;
		if (FAILED(D3D::device->CreateTexture2D(&desc, &init, &tex)) || FAILED(D3D::device->CreateShaderResourceView(tex.Get(), nullptr, &skyIBL.srv)) ||
			FAILED(D3D::device->CreateUnorderedAccessView(tex.Get(), nullptr, &skyIBL.uav)))
			throw std::runtime_error("IBL: sky SH texture creation failed");
		logger::info("[{}] resources created", Id());
	}

	// ---- b6 every frame: EnableIBL follows the feature and the scene (CS GetCommonBufferData) ----
	void FrameBoundary() override
	{
		// review LIGHT-1: compile from the main menu on; a failed first compile fails the feature here (main menu), before
		// its define is in the world's shaders (it failed in SetupResources before)
		if (enabled && PollShaders() == PostProcess::AsyncComputeSet::State::kFailed && shaders.empty())
			return Fail("IBL/DiffuseIBLCS.hlsl failed to compile, see the log");
		const auto& s = settings;
		IBLCB cb{};
		cb.EnableIBL = enabled && !SceneDisabled();
		cb.PreserveFogLuminance = s.preserveFogLuminance;
		cb.DALCAmount = s.dalcAmount;
		cb.EnvIBLScale = 1.0f;
		cb.SkyIBLScale = s.skyScale;
		cb.EnvIBLSaturation = 1.0f;
		cb.SkyIBLSaturation = s.skySaturation;
		cb.FogAmount = s.fogAmount;
		cb.DALCMode = 2;
		cb.SkySpecularIBLScale = s.skyScale;
		cb.EnableReflectionFallback = 1;  // CS IBL.h default
		cb.SkylightingAffectsEnv = 0;  // read only by deferred/DynamicCubemaps code; forward shaders already apply skylighting to all ambient
		cb.ReflectionFallbackDistance = 1024.0f;  // CS default; unused with the fallback off
		SharedData::SetFeatureData(SharedData::kIBLOffset, &cb, sizeof(cb));
	}

	// ---- before the opaque pass: sky cubemap -> SH, bound at PS t77 (CS IBL::Prepass, DALCMode 2 path) ----
	bool UsesPrepass() const override { return true; }

	void Prepass() override
	{
		if (SceneDisabled())
			return;
		auto& cubemaps = RE::BSGraphics::Renderer::GetSingleton()->GetRendererData().cubemapRenderTargets;
		auto* cubemap = d3d_cast<ID3D11ShaderResourceView>(cubemaps[RE::RENDER_TARGETS_CUBEMAP::kREFLECTIONS].SRV);
		ID3D11SamplerState* sampler = PostProcess::LinearClamp();
		if (!cubemap || !sampler || !skyIBL.uav)
			return;
		switch (PollShaders()) {  // hot reload keeps the previous shader while compiling or if the edit does not compile
		case PostProcess::AsyncComputeSet::State::kFailed:
			if (shaders.empty())
				throw std::runtime_error("IBL/DiffuseIBLCS.hlsl failed to compile, see the log");
			break;
		case PostProcess::AsyncComputeSet::State::kCompiling:
			if (shaders.empty())
				return;  // first compile still running: the sky SH target stays zero (as before the first dispatch)
			break;
		default:
			break;
		}

		auto* c = D3D::context;
		ID3D11ShaderResourceView* ps[2] = {};
		c->PSSetShaderResources(76, 2, ps);  // the target is about to be a UAV
		ID3D11UnorderedAccessView* uav = skyIBL.uav.Get();
		c->CSSetSamplers(0, 1, &sampler);
		c->CSSetShaderResources(0, 1, &cubemap);
		c->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);
		c->CSSetShader(shaders[0].Get(), nullptr, 0);
		c->Dispatch(1, 1, 1);

		ID3D11ShaderResourceView*  noSrv = nullptr;
		ID3D11UnorderedAccessView* noUav = nullptr;
		ID3D11SamplerState*        noSampler = nullptr;
		c->CSSetSamplers(0, 1, &noSampler);
		c->CSSetShaderResources(0, 1, &noSrv);
		c->CSSetUnorderedAccessViews(0, 1, &noUav, nullptr);
		c->CSSetShader(nullptr, nullptr, 0);

		ps[1] = skyIBL.srv.Get();  // t76 EnvIBL stays null (DALCMode 2 never reads it)
		c->PSSetShaderResources(76, 2, ps);
	}

	// Deferred.cpp composite (Bottled DeferredPasses: IBL define while the feature is loaded; t11 EnvIBL, t12 SkyIBL):
	// EnvIBL stays null as in forward (DALCMode 2)
	bool                      CompositeActive() const { return enabled && !failed; }
	ID3D11ShaderResourceView* CompositeSkySRV() const { return skyIBL.srv.Get(); }

private:
	// CS IsDisabledForCurrentScene: main/loading menu, world map
	bool SceneDisabled() const
	{
		const bool loading = MenuOpen(RE::MainMenu::MENU_NAME) || MenuOpen(RE::LoadingMenu::MENU_NAME);
		return (settings.disableInLoadingScreen && loading) || (settings.disableInWorldMap && MenuOpen(RE::MapMenu::MENU_NAME));
	}

	// DiffuseIBLCS on the pool (review LIGHT-1); the variant: the shader-file generation
	PostProcess::AsyncComputeSet::State PollShaders()
	{
		return compileSet.Poll(ShaderCompiler::Generation(), [] {
			return std::vector<ShaderCompiler::Request>{ { "Data\\Shaders\\IBL\\DiffuseIBLCS.hlsl", "main", "cs_5_0", {} } };
		}, shaders);
	}

	struct
	{
		ComPtr<ID3D11ShaderResourceView>  srv;
		ComPtr<ID3D11UnorderedAccessView> uav;
	} skyIBL;
	PostProcess::AsyncComputeSet             compileSet;  // review LIGHT-1: compiled on the pool
	std::vector<ComPtr<ID3D11ComputeShader>> shaders;     // [0] DiffuseIBLCS
};

static Feature::Registrar<IBL> reg;

bool                      IBL_CompositeActive() { return Feature::Registrar<IBL>::instance.CompositeActive(); }
ID3D11ShaderResourceView* IBL_CompositeSkySRV() { return Feature::Registrar<IBL>::instance.CompositeSkySRV(); }
