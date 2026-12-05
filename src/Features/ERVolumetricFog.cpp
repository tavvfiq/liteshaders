// ER Volumetric Fog: clean-room "Elden Ring style" froxel fog (shaders: Data\Shaders\LiteShaders\ERFog\*).
//
// Modelled on the concepts of Elden Ring's volumetric fog (camera-aligned volume with log-distributed slices, light
// injected per cell, integrated front to back, composited as scene * T + S, analytic height fog beyond the volume),
// built on Skyrim data: sun colour/direction and DALC ambient from SharedData, sun cascades from ShadowCapture,
// camera from the PerFrame snapshot. No Elden Ring or Community Shaders code is used.
//
// Pipeline (after the opaque world + decals, before water / alpha / effects: the RenderWorld -> BlendedDecals call
// site, shared with ScreenSpaceGI's hook, which calls ERVolumetricFog_AfterOpaque; every pass in this file):
//   1. ERFogInjectCS    density + sun (HG, shadowed) + opposite light + height-attenuated ambient per cell,
//                       jittered along the ray and blended with the reprojected previous volume (ping-pong).
//   2. ERFogIntegrateCS front-to-back in-scatter / transmittance + the last slice's light for the analytic tail.
//   3. ERFogComposite   full-screen: scene * T + S at the pixel's distance; analytic tail beyond the far slice.
// Replaces ER Atmosphere's haze: ERAtmosphere skips its pass while ERVolumetricFog_Running() (0.9.0).
//
// The composite writes kMAIN (opaque depth) before anything blended is drawn; blended geometry drawn afterwards fogs
// itself at its own depth from this frame's integrated volume (PS t57, LS_ER_FOG, ERFogParticle.hlsli): Effect,
// Particle and the Lighting PS fog path. Vanilla fog (no double fog): while this ran in the previous frame, b13
// ERFogVanilla.x = 1 makes the replica ISSAOComposite drop its opaque fog and the Effect / Lighting fog paths use the
// ER volume instead of the vanilla fog colour / factor (main view; reflections keep vanilla). Only the replica
// ISSAOComposite can drop the opaque fog, so the fog runs only under Linear Lighting with that replica in use
// (ImageSpaceShaders::ConsumeReplicaUsed); otherwise it idles and the vanilla fog stays. The water surface fogs from
// the volume too (Water.hlsl LS_ER_FOG, tools/patches/71-er-fog-water.patch, 0.9.0). Off by default.
// Lit particles / effects also take part of their light from this frame's injected volume (PS t58): sun shafts and
// cascade shadows on smoke and dust, as ER lights particles. Interiors: the volume has no sun, so that share is 0.
#include "D3D.h"
#include "Feature.h"
#include "ImageSpaceShaders.h"
#include "Features/ERFogVolumes.h"
#include "Features/ERVolumetricFog.h"
#include "PostProcess.h"
#include "ShaderCompiler.h"
#include "ShadowCapture.h"
#include "SharedData.h"
#include "Features/LinearLighting.h"

#include <imgui.h>

namespace
{
	// ---- ERFogCB at b0 (LiteShaders/ERFog/ERFogCommon.hlsli) ----
	struct alignas(16) FogCB
	{
		using float4 = std::array<float, 4>;
		float4 grid, range, density, sunParams, oppositeColor, ambientParams, temporal, composite, albedo, volumes;
		float  prevViewProj[16];  // last frame's main camera, PerFrame CameraViewProjUnjittered bytes (row_major in HLSL)
		float4 prevPosAdjust;
	};
	static_assert(sizeof(FogCB) == 15 * 16);

	// slider units -> per-unit coefficients (Skyrim units, ~70 per metre)
	constexpr float kDensityUnit = 1e-5f;
	constexpr float kFalloffUnit = 1e-4f;

	struct Volume
	{
		ComPtr<ID3D11Texture3D>           res;
		ComPtr<ID3D11ShaderResourceView>  srv;
		ComPtr<ID3D11UnorderedAccessView> uav;
	};

	Volume MakeVolume(UINT a_x, UINT a_y, UINT a_z)
	{
		Volume v;
		const D3D11_TEXTURE3D_DESC desc{ a_x, a_y, a_z, 1, DXGI_FORMAT_R16G16B16A16_FLOAT, D3D11_USAGE_DEFAULT,
			D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS, 0, 0 };
		if (FAILED(D3D::device->CreateTexture3D(&desc, nullptr, &v.res)) || FAILED(D3D::device->CreateShaderResourceView(v.res.Get(), nullptr, &v.srv)) ||
			FAILED(D3D::device->CreateUnorderedAccessView(v.res.Get(), nullptr, &v.uav)))
			throw std::runtime_error(std::format("ER fog volume {}x{}x{} creation failed", a_x, a_y, a_z));
		return v;
	}

	struct Tex2D
	{
		ComPtr<ID3D11Texture2D>           res;
		ComPtr<ID3D11ShaderResourceView>  srv;
		ComPtr<ID3D11UnorderedAccessView> uav;
	};

	Tex2D MakeTex2D(UINT a_x, UINT a_y)
	{
		Tex2D t;
		const D3D11_TEXTURE2D_DESC desc{ a_x, a_y, 1, 1, DXGI_FORMAT_R16G16B16A16_FLOAT, { 1, 0 }, D3D11_USAGE_DEFAULT,
			D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS, 0, 0 };
		if (FAILED(D3D::device->CreateTexture2D(&desc, nullptr, &t.res)) || FAILED(D3D::device->CreateShaderResourceView(t.res.Get(), nullptr, &t.srv)) ||
			FAILED(D3D::device->CreateUnorderedAccessView(t.res.Get(), nullptr, &t.uav)))
			throw std::runtime_error("ER fog tail texture creation failed");
		return t;
	}

	bool MenuOpen(std::string_view a_menu)
	{
		auto* ui = RE::UI::GetSingleton();
		return ui && ui->IsMenuOpen(a_menu);
	}

	constexpr std::size_t kLiteFogOffset = 256;  // LiteShaders/LiteParams.hlsli ERFogGrid / ERFogRange / ERFogVanilla
	struct LiteFog
	{
		std::array<float, 4> grid, range, vanilla;
	};
	static_assert(sizeof(LiteFog) == 48 && kLiteFogOffset + sizeof(LiteFog) <= SharedData::kLiteCBSize);

	// Halton base 2: well-spread per-frame slice jitter in [-0.5, 0.5)
	float Halton2(std::uint32_t a_index)
	{
		float f = 1.0f, r = 0.0f;
		for (std::uint32_t i = a_index; i > 0; i >>= 1) {
			f *= 0.5f;
			r += f * static_cast<float>(i & 1u);
		}
		return r - 0.5f;
	}
}

class ERVolumetricFog final : public Feature
{
public:
	ERVolumetricFog() { enabled = false; }  // opt-in until tested in game

	std::string_view Id() const override { return "ERVolumetricFog"; }
	std::string_view DisplayName() const override { return "ER Volumetric Fog"; }

	// ---- settings ----
	struct Settings
	{
		int   quality = 1;                 // 0: 128x72x64, 1: 160x90x128, 2: 240x135x160
		float nearDistance = 64.0f;        // units
		float farDistance = 14000.0f;      // units (~200 m); beyond: analytic tail
		float density = 2.0f;              // x1e-5 per unit, everywhere
		float heightDensity = 6.0f;        // x1e-5 per unit at the base height
		float heightFalloff = 3.0f;        // x1e-4 per unit (density halves every ~2300 units)
		bool  baseFromCamera = true;       // base height = camera height + offset (Skyrim terrain height varies wildly)
		float baseHeight = -500.0f;        // units (offset when baseFromCamera)
		float sunStrength = 1.0f;
		float sunPhase = 0.6f;             // forward scattering toward the sun
		float oppositeStrength = 0.25f;
		float oppositePhase = 0.3f;
		std::array<float, 3> oppositeColor{ 0.55f, 0.65f, 0.90f };  // sRGB picker (ER's cool counter light)
		float ambientStrength = 1.0f;
		std::array<float, 3> ambientTint{ 1.0f, 1.0f, 1.0f };       // sRGB picker
		float ambientFalloff = 0.5f;       // x1e-4 per unit above the base height
		std::array<float, 3> albedo{ 1.0f, 1.0f, 1.0f };            // sRGB picker
		float maxOpacity = 0.9f;
		float temporal = 0.9f;             // history weight
		bool  shadows = true;
		float skyAmount = 0.5f;
		bool  analyticTail = true;
		float interiorScale = 0.4f;
		// forward depth at or above this = sky. 0.9999 (< 0.11.4) is reached ~150k units out, so distant mountains were
		// fogged as sky (half haze, crisp) next to fully fogged nearer ridges (user screenshot 0.11.3)
		float skyDepth = 0.999999f;
		int   debugView = 0;               // 0 off, 1 in-scatter, 2 transmittance
		float particleLight = 0.6f;        // lit particles / effects: share of their light taken from the fog volume
		ERFogVolumes::Settings volumes;    // local fog volumes (0.10.1)
	} settings;

	void LoadSettings(const nlohmann::json& a_j) override
	{
		auto& s = settings;
		auto vec = [&](const char* k, std::array<float, 3>& v) {
			if (auto it = a_j.find(k); it != a_j.end() && it->is_array() && it->size() == 3)
				for (int i = 0; i < 3; ++i)
					v[i] = (*it)[i].get<float>();
		};
		s.quality = a_j.value("quality", s.quality);
		s.nearDistance = a_j.value("nearDistance", s.nearDistance);
		s.farDistance = a_j.value("farDistance", s.farDistance);
		s.density = a_j.value("density", s.density);
		s.heightDensity = a_j.value("heightDensity", s.heightDensity);
		s.heightFalloff = a_j.value("heightFalloff", s.heightFalloff);
		s.baseFromCamera = a_j.value("baseFromCamera", s.baseFromCamera);
		s.baseHeight = a_j.value("baseHeight", s.baseHeight);
		s.sunStrength = a_j.value("sunStrength", s.sunStrength);
		s.sunPhase = a_j.value("sunPhase", s.sunPhase);
		s.oppositeStrength = a_j.value("oppositeStrength", s.oppositeStrength);
		s.oppositePhase = a_j.value("oppositePhase", s.oppositePhase);
		vec("oppositeColor", s.oppositeColor);
		s.ambientStrength = a_j.value("ambientStrength", s.ambientStrength);
		vec("ambientTint", s.ambientTint);
		s.ambientFalloff = a_j.value("ambientFalloff", s.ambientFalloff);
		vec("albedo", s.albedo);
		s.maxOpacity = a_j.value("maxOpacity", s.maxOpacity);
		s.temporal = a_j.value("temporal", s.temporal);
		s.shadows = a_j.value("shadows", s.shadows);
		s.skyAmount = a_j.value("skyAmount", s.skyAmount);
		s.analyticTail = a_j.value("analyticTail", s.analyticTail);
		s.interiorScale = a_j.value("interiorScale", s.interiorScale);
		s.skyDepth = a_j.value("skyDepth", s.skyDepth);
		if (s.skyDepth == 0.9999f)  // the old default saved in Settings.json: move it to the corrected one
			s.skyDepth = Settings{}.skyDepth;
		s.debugView = a_j.value("debugView", s.debugView);
		s.particleLight = a_j.value("particleLight", s.particleLight);
		ERFogVolumes::Load(a_j, s.volumes);
	}

	void SaveSettings(nlohmann::json& a_j) const override
	{
		const auto& s = settings;
		a_j["quality"] = s.quality;
		a_j["nearDistance"] = s.nearDistance;
		a_j["farDistance"] = s.farDistance;
		a_j["density"] = s.density;
		a_j["heightDensity"] = s.heightDensity;
		a_j["heightFalloff"] = s.heightFalloff;
		a_j["baseFromCamera"] = s.baseFromCamera;
		a_j["baseHeight"] = s.baseHeight;
		a_j["sunStrength"] = s.sunStrength;
		a_j["sunPhase"] = s.sunPhase;
		a_j["oppositeStrength"] = s.oppositeStrength;
		a_j["oppositePhase"] = s.oppositePhase;
		a_j["oppositeColor"] = s.oppositeColor;
		a_j["ambientStrength"] = s.ambientStrength;
		a_j["ambientTint"] = s.ambientTint;
		a_j["ambientFalloff"] = s.ambientFalloff;
		a_j["albedo"] = s.albedo;
		a_j["maxOpacity"] = s.maxOpacity;
		a_j["temporal"] = s.temporal;
		a_j["shadows"] = s.shadows;
		a_j["skyAmount"] = s.skyAmount;
		a_j["analyticTail"] = s.analyticTail;
		a_j["interiorScale"] = s.interiorScale;
		a_j["skyDepth"] = s.skyDepth;
		a_j["debugView"] = s.debugView;
		a_j["particleLight"] = s.particleLight;
		ERFogVolumes::Save(a_j, s.volumes);
	}

	void Sanitize() override
	{
		// every field: hand-edited files and Ctrl+click typing can produce NaN, 0 or out-of-range values (log(far/0),
		// negative density, opacity > 1 would black out or invert the frame and then be saved)
		auto& s = settings;
		const Settings d{};
		auto clamp = [](float& v, float def, float lo, float hi) { v = std::isfinite(v) ? std::clamp(v, lo, hi) : def; };
		s.quality = std::clamp(s.quality, 0, 2);
		clamp(s.nearDistance, d.nearDistance, 8.0f, 1000.0f);
		clamp(s.farDistance, d.farDistance, s.nearDistance * 4.0f, 100000.0f);
		clamp(s.density, d.density, 0.0f, 100.0f);
		clamp(s.heightDensity, d.heightDensity, 0.0f, 200.0f);
		clamp(s.heightFalloff, d.heightFalloff, 0.0f, 50.0f);
		clamp(s.baseHeight, d.baseHeight, -100000.0f, 100000.0f);
		clamp(s.sunStrength, d.sunStrength, 0.0f, 8.0f);
		clamp(s.sunPhase, d.sunPhase, -0.9f, 0.9f);
		clamp(s.oppositeStrength, d.oppositeStrength, 0.0f, 4.0f);
		clamp(s.oppositePhase, d.oppositePhase, -0.9f, 0.9f);
		clamp(s.ambientStrength, d.ambientStrength, 0.0f, 4.0f);
		clamp(s.ambientFalloff, d.ambientFalloff, 0.0f, 10.0f);
		for (int i = 0; i < 3; ++i) {
			clamp(s.oppositeColor[i], d.oppositeColor[i], 0.0f, 1.0f);
			clamp(s.ambientTint[i], d.ambientTint[i], 0.0f, 1.0f);
			clamp(s.albedo[i], d.albedo[i], 0.0f, 1.0f);
		}
		clamp(s.maxOpacity, d.maxOpacity, 0.0f, 1.0f);
		clamp(s.temporal, d.temporal, 0.0f, 0.98f);
		clamp(s.skyAmount, d.skyAmount, 0.0f, 1.0f);
		clamp(s.interiorScale, d.interiorScale, 0.0f, 4.0f);
		clamp(s.skyDepth, d.skyDepth, 0.9f, 1.0f);
		s.debugView = std::clamp(s.debugView, 0, 2);
		clamp(s.particleLight, d.particleLight, 0.0f, 1.0f);
		ERFogVolumes::Sanitize(s.volumes);
	}

	void DrawSettings() override
	{
		auto& s = settings;
		if (ImGui::Button("Reset to defaults"))
			s = Settings{};
		ImGui::TextWrapped("Elden Ring style volumetric fog: sun shafts through height fog with a cool counter light. "
						   "Replaces the vanilla distance fog on opaque geometry, water, effects and particles (needs Linear "
						   "Lighting and the ImageSpace replica). ER Atmosphere stands down by itself while this runs.");
		ImGui::Text("Status: %s", status);
		if (ImGui::Combo("Quality", &s.quality, "Low (128x72x64)\0Medium (160x90x128)\0High (240x135x160)\0"))
			resetHistory = true;
		ImGui::SeparatorText("Medium");
		ImGui::SliderFloat("Density", &s.density, 0.0f, 20.0f, "%.2f");
		ImGui::SliderFloat("Height fog density", &s.heightDensity, 0.0f, 50.0f, "%.2f");
		ImGui::SliderFloat("Height falloff", &s.heightFalloff, 0.0f, 20.0f, "%.2f");
		ImGui::Checkbox("Base height follows the player", &s.baseFromCamera);
		ImGui::SliderFloat(s.baseFromCamera ? "Base height offset" : "Base height", &s.baseHeight, -20000.0f, 20000.0f, "%.0f");
		ImGui::ColorEdit3("Scattering colour", s.albedo.data());
		ImGui::SliderFloat("Max opacity", &s.maxOpacity, 0.0f, 1.0f, "%.2f");
		ImGui::SliderFloat("Interior density scale", &s.interiorScale, 0.0f, 4.0f, "%.2f");
		ImGui::SeparatorText("Light");
		ImGui::SliderFloat("Sun strength", &s.sunStrength, 0.0f, 8.0f, "%.2f");
		ImGui::SliderFloat("Sun forward scattering", &s.sunPhase, -0.9f, 0.9f, "%.2f");
		ImGui::Checkbox("Sun shadows (shafts)", &s.shadows);
		ImGui::SliderFloat("Opposite light strength", &s.oppositeStrength, 0.0f, 4.0f, "%.2f");
		ImGui::SliderFloat("Opposite light scattering", &s.oppositePhase, -0.9f, 0.9f, "%.2f");
		ImGui::ColorEdit3("Opposite light colour", s.oppositeColor.data());
		ImGui::SliderFloat("Ambient strength", &s.ambientStrength, 0.0f, 4.0f, "%.2f");
		ImGui::ColorEdit3("Ambient tint", s.ambientTint.data());
		ImGui::SliderFloat("Ambient height falloff", &s.ambientFalloff, 0.0f, 10.0f, "%.2f");
		ImGui::SeparatorText("Range");
		ImGui::SliderFloat("Near", &s.nearDistance, 8.0f, 1000.0f, "%.0f");
		ImGui::SliderFloat("Far (volume end)", &s.farDistance, 2000.0f, 60000.0f, "%.0f");
		ImGui::Checkbox("Analytic fog beyond the volume", &s.analyticTail);
		ImGui::SliderFloat("Sky amount", &s.skyAmount, 0.0f, 1.0f, "%.2f");
		ImGui::SliderFloat("Temporal blend", &s.temporal, 0.0f, 0.98f, "%.2f");
		ImGui::SliderFloat("Lit particles: fog light share", &s.particleLight, 0.0f, 1.0f, "%.2f");
		ImGui::Combo("Debug view", &s.debugView, "Off\0In-scatter\0Transmittance\0");
		ERFogVolumes::DrawSettings(s.volumes, Running());
		Sanitize();  // typed (Ctrl+click) values bypass the slider ranges
	}

	// Effect / Particle / Lighting read the volumes (t57 / t58) and swap their vanilla fog for it (ERFogVanilla);
	// the other classes ignore the define
	void ShaderDefines(std::vector<std::pair<std::string, std::string>>& a_out) const override
	{
		a_out.emplace_back("LS_ER_FOG", "1");
	}

	void SetupResources() override {}  // everything on first use
	void OnResize() override { resetHistory = true; }
	void ResetHistory() override { resetHistory = true; }

	// every frame (so a skipped frame invalidates the history): the next frame's shaders see the volume and drop the
	// vanilla fog only when the fog ran in the frame just finished
	void FrameBoundary() override
	{
		ERFogVolumes::FrameBoundary(settings.volumes, enabled && !failed, settings.farDistance);
		// flicker probe (user video 10-21-31, 0.9.8 still flickers): per-second tallies of how this frame went
		probe.frames++;
		probe.ran += lastFrame == frame;
		probe.called += calledFrame == frame;
		probe.shadows += lastFrame == frame && lastShadows;
		probe.history += lastFrame == frame && lastHistory;
		if (const auto now = std::chrono::steady_clock::now(); now - probe.start >= std::chrono::seconds(1)) {
			probeLast = probe;
			probe = {};
			probe.start = now;
		}
		++frame;
		// review ER-6: vanilla fog until this frame's run says otherwise (AfterOpaque decides and uploads before
		// ISSAOComposite and the blended draws, the only readers); was predicted from the previous frame
		PushLite(false);
		// review ER-10: the volumes (~44 MB Medium, ~124 MB High) and the scene copy go when the fog is turned off, as
		// ER AO / ER TAA drop theirs; EnsureResources makes them again (dims no longer matches) with a history reset
		if ((!enabled || failed) && dims != std::array<UINT, 3>{}) {
			injected = {};
			integrated = {};
			tail = {};
			dims = {};
			sceneCopy.Reset();
			sceneCopySrv.Reset();
			logger::info("[{}] {}: volumes released", Id(), failed ? "failed" : "off");
		}
	}

	void FailedFrameBoundary() override { ERFogVolumes::Release(); }  // billboards hidden by volumes come back

	// ran this frame (ER Atmosphere's post pass, later in the same frame); review ER-6: was "ran this or last frame"
	bool Running() const { return enabled && !failed && lastFrame == frame; }

	// fix review I-1: the same-frame flag (review ER-6) needs ISSAOComposite after AfterOpaque. Which order the engine uses
	// is logged once; if the composite comes first (seen at AfterOpaque), it gets the previous frame's decision, the
	// pre-ER-6 behaviour. Frames with no call site at all (world map) keep the vanilla default.
	void BeforeFogComposite()
	{
		if (!enabled || failed)
			return;
		if (calledFrame == frame) {
			if (!orderLogged) {
				orderLogged = true;
				logger::info("[{}] ISSAOComposite draws after the fog call site (same-frame fog flag)", Id());
			}
			return;
		}
		saoFrame = frame;
		if (saoFirst) {
			PushLite(lastFrame != ~0u && lastFrame + 1 == frame);
			SharedData::FlushLiteParams();
		}
	}

	void DrawOverlayStats() override
	{
		ImGui::Text("ER fog: %s", status);
		ERFogVolumes::DrawOverlay();
		ImGui::Text("  last second: %u frames, call site reached %u, fog ran %u, with sun shadows %u, with history %u",
			probeLast.frames, probeLast.called, probeLast.ran, probeLast.shadows, probeLast.history);
	}

	// RenderWorld -> BlendedDecals (ScreenSpaceGI's call-site hook): opaque + decals are in kMAIN, nothing blended yet
	void AfterOpaque()
	{
		if (!enabled || failed || !SharedData::inMainWorld || lastFrame == frame)
			return;
		calledFrame = frame;
		if (saoFrame == frame && !saoFirst) {  // fix review I-1: the fog composite drew before this call site this frame
			saoFirst = true;
			logger::warn("[{}] ISSAOComposite drew before the fog call site: it gets the previous frame's decision", Id());
		}
		try {
			Run();
			if (lastFrame != frame)
				PushLite(false);  // idled (map, rebuild, no target): the vanilla fog stays this frame
			SharedData::FlushLiteParams();  // review ER-6: ISSAOComposite and the blended draws later this frame see the decision
		} catch (const std::exception& e) {
			PushLite(false);  // the vanilla fog must come back at once (FrameBoundary stops for a failed feature)
			SharedData::FlushLiteParams();
			Fail(std::string("fog pass failed: ") + e.what());
		}
	}

private:
	void PushLite(bool a_active)
	{
		LiteFog lf{};
		if (a_active) {
			const float x = static_cast<float>(dims[0]), y = static_cast<float>(dims[1]), z = static_cast<float>(dims[2]);
			lf.grid = { x, y, z, 1.0f / z };
			lf.range = { usedNear, usedFar, std::log(usedFar / usedNear), settings.particleLight };
			lf.vanilla = { 1.0f, 0.0f, 0.0f, 0.0f };
			SharedData::SetERFogViews(injected[lastCur].srv.Get(), integrated.srv.Get());
		} else {
			SharedData::SetERFogViews(nullptr, nullptr);
		}
		SharedData::SetLiteParams(&lf, sizeof(lf), kLiteFogOffset);
	}

	void Run()
	{
		// the replica ISSAOComposite ran since the last check (it may run after this call site in a frame: one frame
		// of lag is fine). The vanilla fog can only be dropped by it (Linear Lighting): otherwise stand by.
		if (ImageSpaceShaders::ConsumeReplicaUsed())
			replicaFrame = frame;
		if (MenuOpen(RE::MainMenu::MENU_NAME) || MenuOpen(RE::LoadingMenu::MENU_NAME) || MenuOpen(RE::MapMenu::MENU_NAME)) {
			resetHistory = true;
			return;
		}
		if (!LinearLighting::Active() || replicaFrame + 2 < frame) {
			resetHistory = true;
			return SetStatus("idle: needs Linear Lighting + the ImageSpace replica (vanilla fog cannot be replaced)");
		}
		EnsureResources();  // throws -> Fail
		if (!inject || !integrate || !composite)
			return SetStatus("shaders failed to compile (see log)");
		const auto main = D3D::GetTarget(RE::RENDER_TARGETS::kMAIN);
		auto* depth = D3D::DepthSRV();
		if (!main.texture || !main.rtv || !depth)
			return SetStatus("idle: no kMAIN target / depth");
		D3D11_TEXTURE2D_DESC mainDesc{};
		main.texture->GetDesc(&mainDesc);
		EnsureCopy(mainDesc);  // throws -> Fail
		auto* c = D3D::context;
		const auto& s = settings;
		if (s.nearDistance != usedNear || s.farDistance != usedFar)
			resetHistory = true;  // the slices moved: the previous volume is somewhere else

		D3D::StateBackup backup;  // the engine's targets, shaders and slots come back as they were
		c->OMSetRenderTargets(0, nullptr, nullptr);  // the depth buffer is read below
		RE::BSGraphics::RendererShadowState::GetSingleton()->GetRuntimeData().stateUpdateFlags.set(RE::BSGraphics::ShaderFlags::DIRTY_RENDERTARGET);
		// CS b4-b6 + b12 = the main-camera snapshot, the same camera the reprojection's previous matrices come from
		// (review ER-1: the engine's last upload before this point can be another camera -> far-ridge fog flicker)
		SharedData::BindForCompute(true);
		SharedData::BindPerFramePS(true);  // the composite reconstructs positions from depth too
		depth = D3D::DepthSRV();       // again with the DSV unbound: the Reverse-Z forward mirror can refresh now

		// ---- constants ----
		FogCB cb{};
		const float x = static_cast<float>(dims[0]), y = static_cast<float>(dims[1]), z = static_cast<float>(dims[2]);
		cb.grid = { x, y, z, 1.0f / z };
		cb.range = { s.nearDistance, s.farDistance, std::log(s.farDistance / s.nearDistance), Halton2(frame & 1023u) };
		float base = s.baseHeight;
		if (s.baseFromCamera) {
			// the player's eye height, not the camera node: the 3rd-person camera orbits the player, so the whole height
			// fog moved up and down with every camera pitch / zoom and distant ridges flickered (user 0.11.6: 3rd person
			// only; 1st person steady). 120 units = the 1st-person eye height, so 1st person looks as before.
			if (auto* player = RE::PlayerCharacter::GetSingleton(); player && player->Is3DLoaded())
				base += player->GetPositionZ() + 120.0f;
			else if (auto* cam = RE::PlayerCamera::GetSingleton(); cam && cam->cameraRoot)
				base += cam->cameraRoot->world.translate.z;
		}
		cb.density = { s.density * kDensityUnit, s.heightDensity * kDensityUnit, s.heightFalloff * kFalloffUnit, base };
		cb.sunParams = { s.sunStrength, s.sunPhase, s.oppositeStrength, s.oppositePhase };
		const auto opposite = LinearLighting::ToWorking({ s.oppositeColor[0], s.oppositeColor[1], s.oppositeColor[2] });
		const auto ambient = LinearLighting::ToWorking({ s.ambientTint[0], s.ambientTint[1], s.ambientTint[2] });
		const auto albedo = LinearLighting::ToWorking({ s.albedo[0], s.albedo[1], s.albedo[2] });
		cb.oppositeColor = { opposite.red, opposite.green, opposite.blue, s.ambientFalloff * kFalloffUnit };
		cb.ambientParams = { ambient.red * s.ambientStrength, ambient.green * s.ambientStrength, ambient.blue * s.ambientStrength, base };
		auto* shadowMap = ShadowCapture::ShadowMap();
		auto* shadowData = ShadowCapture::LightData();
		const bool shadowsOn = s.shadows && shadowMap && shadowData;
		// this frame's main camera (first world-pass PerFrame upload); last frame's is kept for the reprojection
		float curViewProj[16]{};
		std::array<float, 4> curPosAdjust{};
		const bool camera = SharedData::PerFrameSnapshot(12 * 16, curViewProj, sizeof(curViewProj)) &&
		                    SharedData::PerFrameSnapshot(40 * 16, curPosAdjust.data(), sizeof(curPosAdjust));
		const bool historyValid = !resetHistory && lastFrame + 1 == frame && camera && prevCameraValid;
		std::copy(std::begin(prevViewProj), std::end(prevViewProj), cb.prevViewProj);
		cb.prevPosAdjust = prevPosAdjust;
		std::copy(std::begin(curViewProj), std::end(curViewProj), prevViewProj);
		prevPosAdjust = curPosAdjust;
		prevCameraValid = camera;
		cb.temporal = { historyValid ? s.temporal : 0.0f, historyValid ? 1.0f : 0.0f, shadowsOn ? 1.0f : 0.0f, static_cast<float>(s.debugView) };
		cb.composite = { s.skyAmount, s.skyDepth, s.analyticTail ? 1.0f : 0.0f, s.interiorScale };
		cb.albedo = { albedo.red, albedo.green, albedo.blue, s.maxOpacity };
		const auto volumeCount = ERFogVolumes::Upload(s.volumes, s.farDistance, kDensityUnit);
		cb.volumes = { static_cast<float>(volumeCount), 0.0f, 0.0f, 0.0f };
		cbuffer.Update(c, cb);
		ID3D11Buffer* buf = cbuffer.Get();

		// ---- 1. inject (ping-pong: write cur, read prev as history) ----
		const int cur = frame & 1, prev = cur ^ 1;
		SharedData::SetERFogViews(nullptr, nullptr);  // blended geometry reads the volumes at PS t57 / t58; written below
		ID3D11ShaderResourceView* nullSrv[3]{};
		c->PSSetShaderResources(1, 2, nullSrv);  // composite inputs of the last frame are written below
		c->CSSetConstantBuffers(0, 1, &buf);
		ID3D11SamplerState* samplers[2] = { PostProcess::LinearClamp(), shadowCmp.Get() };
		c->CSSetSamplers(0, 2, samplers);
		ID3D11ShaderResourceView* injectSrv[3] = { nullptr, shadowsOn ? shadowMap : nullptr, injected[prev].srv.Get() };
		c->CSSetShaderResources(0, 3, injectSrv);
		ID3D11ShaderResourceView* lightData = shadowsOn ? shadowData : nullptr;
		c->CSSetShaderResources(ShadowCapture::kLightDataSlot, 1, &lightData);
		ID3D11UnorderedAccessView* uav[2] = { injected[cur].uav.Get(), nullptr };
		c->CSSetUnorderedAccessViews(0, 2, uav, nullptr);
		ID3D11ShaderResourceView* volumeSrv = volumeCount ? ERFogVolumes::SRV() : nullptr;
		c->CSSetShaderResources(ERFogVolumes::kSlot, 1, &volumeSrv);
		c->CSSetShader(inject.Get(), nullptr, 0);
		c->Dispatch((dims[0] + 7) / 8, (dims[1] + 7) / 8, dims[2]);
		volumeSrv = nullptr;
		c->CSSetShaderResources(ERFogVolumes::kSlot, 1, &volumeSrv);

		// ---- 2. integrate ----
		c->CSSetShaderResources(0, 3, nullSrv);
		ID3D11UnorderedAccessView* nullUav[2]{};
		c->CSSetUnorderedAccessViews(0, 2, nullUav, nullptr);
		ID3D11ShaderResourceView* integrateSrv = injected[cur].srv.Get();
		c->CSSetShaderResources(0, 1, &integrateSrv);
		ID3D11UnorderedAccessView* integrateUav[2] = { integrated.uav.Get(), tail.uav.Get() };
		c->CSSetUnorderedAccessViews(0, 2, integrateUav, nullptr);
		c->CSSetShader(integrate.Get(), nullptr, 0);
		c->Dispatch((dims[0] + 7) / 8, (dims[1] + 7) / 8, 1);
		c->CSSetShaderResources(0, 1, nullSrv);
		c->CSSetUnorderedAccessViews(0, 2, nullUav, nullptr);
		ID3D11ShaderResourceView* nullData = nullptr;
		c->CSSetShaderResources(ShadowCapture::kLightDataSlot, 1, &nullData);
		c->CSSetShader(nullptr, nullptr, 0);

		// ---- 3. composite into kMAIN from a copy (opaque depth at t17) ----
		c->CopySubresourceRegion(sceneCopy.Get(), 0, 0, 0, 0, main.texture, 0, nullptr);
		c->PSSetConstantBuffers(0, 1, &buf);
		ID3D11SamplerState* psSamplers[2] = { PostProcess::LinearClamp(), PostProcess::PointClamp() };
		c->PSSetSamplers(0, 2, psSamplers);
		ID3D11ShaderResourceView* compositeSrv[3] = { sceneCopySrv.Get(), integrated.srv.Get(), tail.srv.Get() };
		c->PSSetShaderResources(0, 3, compositeSrv);
		c->PSSetShaderResources(17, 1, &depth);
		PostProcess::DrawFullscreen(composite.Get(), main.rtv, mainDesc.Width, mainDesc.Height);
		ID3D11RenderTargetView* nullRtv = nullptr;
		c->OMSetRenderTargets(1, &nullRtv, nullptr);
		c->PSSetShaderResources(0, 3, nullSrv);

		lastFrame = frame;
		lastCur = cur;
		lastShadows = shadowsOn;
		lastHistory = historyValid;
		usedNear = s.nearDistance;
		usedFar = s.farDistance;
		resetHistory = false;
		PushLite(true);  // views + ERFogVanilla for this frame's ISSAOComposite and blended geometry (AfterOpaque uploads)
		SetStatus(shadowsOn ? "running (sun shadows on)" : (s.shadows ? "running (no sun cascades this frame: unshadowed)" : "running"));
	}

	// copy of kMAIN for the composite to read while it writes kMAIN
	void EnsureCopy(const D3D11_TEXTURE2D_DESC& a_main)
	{
		if (sceneCopy && copyDesc.Width == a_main.Width && copyDesc.Height == a_main.Height && copyDesc.Format == a_main.Format)
			return;
		sceneCopy.Reset();
		sceneCopySrv.Reset();
		D3D11_TEXTURE2D_DESC desc{ a_main.Width, a_main.Height, 1, 1, a_main.Format, { 1, 0 }, D3D11_USAGE_DEFAULT, D3D11_BIND_SHADER_RESOURCE, 0, 0 };
		if (FAILED(D3D::device->CreateTexture2D(&desc, nullptr, &sceneCopy)) || FAILED(D3D::device->CreateShaderResourceView(sceneCopy.Get(), nullptr, &sceneCopySrv)))
			throw std::runtime_error(std::format("ER fog scene copy {}x{} (format {}) creation failed", a_main.Width, a_main.Height, static_cast<int>(a_main.Format)));
		copyDesc = desc;
	}

	void SetStatus(const char* a_status)
	{
		if (a_status != status)
			logger::debug("[{}] status: {}", Id(), a_status);
		status = a_status;
	}

	void EnsureResources()
	{
		static constexpr std::array<std::array<UINT, 3>, 3> kDims{ { { 128, 72, 64 }, { 160, 90, 128 }, { 240, 135, 160 } } };
		const auto& want = kDims[settings.quality];
		if (want != dims) {
			injected[0] = MakeVolume(want[0], want[1], want[2]);
			injected[1] = MakeVolume(want[0], want[1], want[2]);
			integrated = MakeVolume(want[0], want[1], want[2]);
			tail = MakeTex2D(want[0], want[1]);
			dims = want;
			resetHistory = true;
			logger::info("[{}] volume {}x{}x{}", Id(), dims[0], dims[1], dims[2]);
		}
		if (!cbuffer.Get())
			cbuffer.Create(D3D::device);
		if (!shadowCmp) {
			D3D11_SAMPLER_DESC sd{};
			sd.Filter = D3D11_FILTER_COMPARISON_MIN_MAG_LINEAR_MIP_POINT;
			sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_BORDER;
			sd.BorderColor[0] = sd.BorderColor[1] = sd.BorderColor[2] = sd.BorderColor[3] = 1.0f;
			sd.ComparisonFunc = D3D11_COMPARISON_LESS_EQUAL;
			sd.MaxLOD = D3D11_FLOAT32_MAX;
			if (FAILED(D3D::device->CreateSamplerState(&sd, &shadowCmp)))
				throw std::runtime_error("ER fog shadow sampler creation failed");
		}
		if (ShaderCompiler::Generation() != compiledGeneration) {
			compiledGeneration = ShaderCompiler::Generation();
			inject = PostProcess::CompileCS("ERFog\\ERFogInjectCS.hlsl");
			integrate = PostProcess::CompileCS("ERFog\\ERFogIntegrateCS.hlsl");
			composite = PostProcess::CompilePS("ERFog\\ERFogComposite.hlsl");
			resetHistory = true;
		}
	}

	std::array<Volume, 2>                   injected;
	Volume                                  integrated;
	Tex2D                                   tail;
	std::array<UINT, 3>                     dims{};
	PostProcess::ConstantBuffer<FogCB>      cbuffer;
	ComPtr<ID3D11SamplerState>              shadowCmp;
	ComPtr<ID3D11ComputeShader>             inject, integrate;
	ComPtr<ID3D11PixelShader>               composite;
	std::uint32_t                           compiledGeneration = ~0u;
	std::uint32_t                           frame = 0, lastFrame = ~0u;
	int                                     lastCur = 0;
	// flicker probe (overlay)
	struct Probe
	{
		std::uint32_t frames = 0, called = 0, ran = 0, shadows = 0, history = 0;
		std::chrono::steady_clock::time_point start{};
	} probe, probeLast;
	std::uint32_t calledFrame = ~0u;
	std::uint32_t saoFrame = ~0u;     // frame the replica ISSAOComposite drew before the call site (fix review I-1)
	bool          saoFirst = false;   // seen: ISSAOComposite before AfterOpaque
	bool          orderLogged = false;
	bool          lastShadows = false, lastHistory = false;                           // injected volume of the last run
	float                                   prevViewProj[16]{};  // last frame's main camera (Run)
	std::array<float, 4>                    prevPosAdjust{};
	bool                                    prevCameraValid = false;
	std::uint32_t                           replicaFrame = 0;                      // frame the replica ISSAOComposite was last seen
	ComPtr<ID3D11Texture2D>                 sceneCopy;
	ComPtr<ID3D11ShaderResourceView>        sceneCopySrv;
	D3D11_TEXTURE2D_DESC                    copyDesc{};
	float                                   usedNear = 64.0f, usedFar = 14000.0f;  // its slice range
	bool                                    resetHistory = true;
	const char*                             status = "waiting for the first frame";
};

static Feature::Registrar<ERVolumetricFog> reg;

void ERVolumetricFog_AfterOpaque() { Feature::Registrar<ERVolumetricFog>::instance.AfterOpaque(); }
bool ERVolumetricFog_Running() { return Feature::Registrar<ERVolumetricFog>::instance.Running(); }
void ERVolumetricFog_BeforeFogComposite() { Feature::Registrar<ERVolumetricFog>::instance.BeforeFogComposite(); }
