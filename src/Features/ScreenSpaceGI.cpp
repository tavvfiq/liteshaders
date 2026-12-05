// ScreenSpaceGI: forward Screen-Space GI + AO. Port of Community Shaders' pre-NRD Screen Space GI (bottled-shaders
// commit a4085e248^: src/Features/ScreenSpaceGI.cpp, features/Screen Space GI/Shaders) to LiteShaders' forward
// renderer. Visibility-bitmask GTAO gathers AO and one bounce of indirect light (IL, luma as L1 SH + chroma) from
// the lit main colour, with CS's temporal accumulation, blur and depth-aware upsample.
//
// Deferred flow (Deferred.cpp, Bottled a4085e248^ src/Deferred.cpp DeferredPasses, the pre-NRD SSGI this port comes from):
// the passes run inside the deferred composite step, after the G-buffer slot restore and before the composite
// dispatch, on the diffuse-only kMAIN (no specular, no IL yet: one bounce, no feedback) with the G-buffer
// NORMALROUGHNESS as the normal input; the composite applies AO + IL (DeferredCompositeCS.hlsl LS_SSGI). Prepass does
// not set the forward-apply bit while the deferred pass runs, so the Lighting PS never applies SSGI under DEFERRED.
// Forward flow (Deferred rendering off, or deferred not running this frame):
//   1. Main_RenderWorld_BlendedDecals call site (CS Deferred.h): opaque + decals are done, water has not started.
//      The SSGI compute passes run there on the full opaque depth (kMAIN), kMAIN colour and kMOTION_VECTOR.
//      Normals are reconstructed from depth (LiteShaders/SSGI/normalFromDepth.cs.hlsl): the engine normal target
//      mixes encodings. The radiance already holds last frame's IL, so bounces accumulate (GI strength <= 1).
//   2. Next frame, the replaced Lighting/RunGrass PS (tools/patches/30-ssgi-forward.patch, LS_SSGI) reproject with
//      their motion vector, reject on a view-depth mismatch, and use ambient * AO + IL (LiteShaders/SSGI/SSGIApply.hlsli).
//      ExtraShaderDescriptor bit 31 is set only from the main world's first opaque batch (Feature::Prepass) to the
//      decal call, and only when the previous frame produced a result: first person, reflections, water, menus
//      and the frame after a reset keep vanilla ambient.
// Results: PS t46-t49 (SharedData::SetSSGIViews), apply tunables at b13 bytes 112..127 (LiteShaders/LiteParams.hlsli).
// Vanilla SAO is switched off while the feature runs (CS does the same) and restored when it stops.
// Dropped vs CS: NRD, composite, deferred composite, cubemap/skylighting/IBL fallbacks, Effects 11, terrain
// blending, reverse-Z, GI specular, dynamic resolution.
#include "Config.h"
#include "D3D.h"
#include "Deferred.h"
#include "Feature.h"
#include "Hook.h"
#include "PostProcess.h"
#include "ShaderCompiler.h"
#include "SharedData.h"
#include "VanillaSAO.h"
#include "Features/ERAOShadows.h"
#include "Features/ERReflections.h"
#include "Features/ERVolumetricFog.h"
#include "Features/DynamicCubemaps.h"
#include "Features/ScreenSpaceGI.h"
#include "Features/Terrain.h"
#include "Features/LinearLighting.h"

#include <imgui.h>

namespace
{
	// ---- SSGICB at CS b1 (LiteShaders/SSGI/common.hlsli; same field order as CS ScreenSpaceGI::SSGICB) ----
	struct alignas(16) SSGICB
	{
		float         PrevInvViewMat[16];  // column-major in HLSL, filled like CS (SimpleMath bytes)
		float         NDCToViewMul[4];
		float         NDCToViewAdd[4];
		float         TexDim[2];
		float         RcpTexDim[2];
		float         FrameDim[2];
		float         RcpFrameDim[2];
		float         pad0;
		std::uint32_t NumSlices;
		std::uint32_t NumSteps;
		float         MinScreenRadius;
		float         AORadius;
		float         GIRadius;
		float         EffectRadius;
		float         Thickness;
		float         DepthFadeRange[2];
		float         DepthFadeScaleConst;
		float         GISaturation;
		float         GIDistanceCompensation;
		float         GICompensationMaxDist;
		float         SpecularStrength;  // unused (GI specular dropped), kept for the layout
		float         AOPower;
		float         GIStrength;
		float         DepthDisocclusion;
		float         NormalDisocclusion;
		std::uint32_t MaxAccumFrames;
		float         BlurRadius;
		float         DistanceNormalisation;
		float         pad1[2];
	};
	static_assert(sizeof(SSGICB) == 224, "must match LiteShaders/SSGI/common.hlsli cbuffer SSGICB");
	static_assert(offsetof(SSGICB, MaxAccumFrames) == 204, "fxc reflection of common.hlsli SSGICB");

	// ---- b13 bytes 112..127 (LiteShaders/LiteParams.hlsli float4 SSGI) ----
	struct ApplyParams
	{
		float depthTolerance;  // relative view-Z difference that still counts as the same surface
		float aoAmount;
		float ilAmount;
		float pad = 0;
	};
	static_assert(sizeof(ApplyParams) == 16);

	// ---- GPU texture with the views a pass needs (per-mip UAVs for the prefiltered chains) ----
	struct Tex
	{
		ComPtr<ID3D11Texture2D>           res;
		ComPtr<ID3D11ShaderResourceView>  srv;
		std::array<ComPtr<ID3D11UnorderedAccessView>, 5> uav;  // [mip]
	};

	Tex MakeTex(UINT a_width, UINT a_height, DXGI_FORMAT a_format, UINT a_mips)
	{
		Tex t;
		const D3D11_TEXTURE2D_DESC desc{ a_width, a_height, a_mips, 1, a_format, { 1, 0 }, D3D11_USAGE_DEFAULT,
			D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS, 0, 0 };
		if (FAILED(D3D::device->CreateTexture2D(&desc, nullptr, &t.res)) || FAILED(D3D::device->CreateShaderResourceView(t.res.Get(), nullptr, &t.srv)))
			throw std::runtime_error(std::format("SSGI: texture {}x{} format {} creation failed", a_width, a_height, static_cast<int>(a_format)));
		for (UINT mip = 0; mip < a_mips; ++mip) {
			D3D11_UNORDERED_ACCESS_VIEW_DESC uav{ a_format, D3D11_UAV_DIMENSION_TEXTURE2D };
			uav.Texture2D.MipSlice = mip;
			if (FAILED(D3D::device->CreateUnorderedAccessView(t.res.Get(), &uav, &t.uav[mip])))
				throw std::runtime_error("SSGI: UAV creation failed");
		}
		return t;
	}

	bool MenuOpen(std::string_view a_menu)
	{
		auto* ui = RE::UI::GetSingleton();
		return ui && ui->IsMenuOpen(a_menu);
	}

	// Main_RenderWorld_BlendedDecals (CS Deferred.h; signature Deferred.h Hooks::Main_RenderWorld_BlendedDecals)
	struct BlendedDecals
	{
		static void thunk(RE::BSShaderAccumulator* a_this, std::uint32_t a_flags);
		static inline REL::Relocation<decltype(thunk)> func;
	};

	constexpr const char* kShaderFiles[] = { "prefilterDepths", "normalFromDepth", "radianceDisocc", "prefilterRadiance",
		"prefilterNormal", "gi", "blur", "upsample" };
	enum Pass
	{
		kPrefilterDepths,
		kNormalFromDepth,
		kRadianceDisocc,
		kPrefilterRadiance,
		kPrefilterNormal,
		kGI,
		kBlur,
		kUpsample,
		kPassCount
	};
}

class ScreenSpaceGI final : public Feature
{
public:
	ScreenSpaceGI() { enabled = false; }  // opt-in until tested in game (like Skylighting / IBL)

	std::string_view Id() const override { return "ScreenSpaceGI"; }
	std::string_view DisplayName() const override { return "Screen Space GI"; }

	// ---- settings: CS defaults and slider ranges for the parts that remain ----
	struct Settings
	{
		bool  enableGI = true;
		bool  vanillaSSAO = false;
		int   resolutionMode = 1;  // 0 full, 1 half, 2 quarter
		int   numSlices = 4;
		int   numSteps = 8;
		float minScreenRadius = 0.01f;
		float aoRadius = 256.0f;
		float giRadius = 256.0f;
		float thickness = 32.0f;
		float depthFadeStart = 4e4f;
		float depthFadeEnd = 5e4f;
		float giSaturation = 0.8f;
		float giDistanceCompensation = 0.0f;
		float aoPower = 1.0f;
		float giStrength = 1.0f;  // <= 1: the radiance input already holds last frame's IL (feedback)
		bool  temporalDenoiser = true;
		bool  blur = true;
		float depthDisocclusion = 0.1f;
		int   maxAccumFrames = 16;
		float blurRadius = 2.0f;
		float distanceNormalisation = 2.0f;
		// forward apply (LiteShaders)
		float aoAmount = 1.0f;
		float ilAmount = 1.0f;
		float reprojectTolerance = 0.04f;
		bool  disableInWorldMap = true;
	} settings;

	void LoadSettings(const nlohmann::json& a_j) override
	{
		auto& s = settings;
		s.enableGI = a_j.value("enableGI", s.enableGI);
		s.vanillaSSAO = a_j.value("vanillaSSAO", s.vanillaSSAO);
		s.resolutionMode = a_j.value("resolutionMode", s.resolutionMode);
		s.numSlices = a_j.value("numSlices", s.numSlices);
		s.numSteps = a_j.value("numSteps", s.numSteps);
		s.minScreenRadius = a_j.value("minScreenRadius", s.minScreenRadius);
		s.aoRadius = a_j.value("aoRadius", s.aoRadius);
		s.giRadius = a_j.value("giRadius", s.giRadius);
		s.thickness = a_j.value("thickness", s.thickness);
		s.depthFadeStart = a_j.value("depthFadeStart", s.depthFadeStart);
		s.depthFadeEnd = a_j.value("depthFadeEnd", s.depthFadeEnd);
		s.giSaturation = a_j.value("giSaturation", s.giSaturation);
		s.giDistanceCompensation = a_j.value("giDistanceCompensation", s.giDistanceCompensation);
		s.aoPower = a_j.value("aoPower", s.aoPower);
		s.giStrength = a_j.value("giStrength", s.giStrength);
		s.temporalDenoiser = a_j.value("temporalDenoiser", s.temporalDenoiser);
		s.blur = a_j.value("blur", s.blur);
		s.depthDisocclusion = a_j.value("depthDisocclusion", s.depthDisocclusion);
		s.maxAccumFrames = a_j.value("maxAccumFrames", s.maxAccumFrames);
		s.blurRadius = a_j.value("blurRadius", s.blurRadius);
		s.distanceNormalisation = a_j.value("distanceNormalisation", s.distanceNormalisation);
		s.aoAmount = a_j.value("aoAmount", s.aoAmount);
		s.ilAmount = a_j.value("ilAmount", s.ilAmount);
		s.reprojectTolerance = a_j.value("reprojectTolerance", s.reprojectTolerance);
		s.disableInWorldMap = a_j.value("disableInWorldMap", s.disableInWorldMap);
	}

	void SaveSettings(nlohmann::json& a_j) const override
	{
		const auto& s = settings;
		a_j["enableGI"] = s.enableGI;
		a_j["vanillaSSAO"] = s.vanillaSSAO;
		a_j["resolutionMode"] = s.resolutionMode;
		a_j["numSlices"] = s.numSlices;
		a_j["numSteps"] = s.numSteps;
		a_j["minScreenRadius"] = s.minScreenRadius;
		a_j["aoRadius"] = s.aoRadius;
		a_j["giRadius"] = s.giRadius;
		a_j["thickness"] = s.thickness;
		a_j["depthFadeStart"] = s.depthFadeStart;
		a_j["depthFadeEnd"] = s.depthFadeEnd;
		a_j["giSaturation"] = s.giSaturation;
		a_j["giDistanceCompensation"] = s.giDistanceCompensation;
		a_j["aoPower"] = s.aoPower;
		a_j["giStrength"] = s.giStrength;
		a_j["temporalDenoiser"] = s.temporalDenoiser;
		a_j["blur"] = s.blur;
		a_j["depthDisocclusion"] = s.depthDisocclusion;
		a_j["maxAccumFrames"] = s.maxAccumFrames;
		a_j["blurRadius"] = s.blurRadius;
		a_j["distanceNormalisation"] = s.distanceNormalisation;
		a_j["aoAmount"] = s.aoAmount;
		a_j["ilAmount"] = s.ilAmount;
		a_j["reprojectTolerance"] = s.reprojectTolerance;
		a_j["disableInWorldMap"] = s.disableInWorldMap;
	}

	// CS slider ranges (CS ScreenSpaceGI::DrawSettings / LoadSettings clamps); non-finite -> default
	void Sanitize() override
	{
		const Settings d{};
		const auto clamp = [](float& a_v, float a_default, float a_lo, float a_hi) {
			a_v = std::isfinite(a_v) ? std::clamp(a_v, a_lo, a_hi) : a_default;
		};
		auto& s = settings;
		s.resolutionMode = std::clamp(s.resolutionMode, 0, 2);
		s.numSlices = std::clamp(s.numSlices, 1, 10);
		s.numSteps = std::clamp(s.numSteps, 1, 20);
		s.maxAccumFrames = std::clamp(s.maxAccumFrames, 1, 64);
		clamp(s.minScreenRadius, d.minScreenRadius, 0.0f, 0.05f);
		clamp(s.aoRadius, d.aoRadius, 10.0f, 1024.0f);
		clamp(s.giRadius, d.giRadius, 10.0f, 1024.0f);
		clamp(s.thickness, d.thickness, 0.0f, 128.0f);
		clamp(s.depthFadeStart, d.depthFadeStart, 1e4f, 5e4f);
		clamp(s.depthFadeEnd, d.depthFadeEnd, 1e4f, 5e4f);
		s.depthFadeEnd = std::max(s.depthFadeEnd, s.depthFadeStart);
		clamp(s.giSaturation, d.giSaturation, 0.0f, 1.0f);
		clamp(s.giDistanceCompensation, d.giDistanceCompensation, -5.0f, 5.0f);
		clamp(s.aoPower, d.aoPower, 0.0f, 6.0f);
		clamp(s.giStrength, d.giStrength, 0.0f, 1.0f);  // CS allows 6; forward feedback needs a loop gain <= 1
		clamp(s.depthDisocclusion, d.depthDisocclusion, 0.0f, 20.0f);
		clamp(s.blurRadius, d.blurRadius, 0.0f, 30.0f);
		clamp(s.distanceNormalisation, d.distanceNormalisation, 0.0f, 5.0f);
		clamp(s.aoAmount, d.aoAmount, 0.0f, 1.0f);
		clamp(s.ilAmount, d.ilAmount, 0.0f, 1.0f);  // IL feeds back through kMAIN: loop gain must stay <= 1
		clamp(s.reprojectTolerance, d.reprojectTolerance, 0.005f, 0.2f);
	}

	void DrawSettings() override
	{
		auto& s = settings;
		if (ImGui::Button("Reset to defaults"))
			s = Settings{};
		ImGui::TextWrapped("Screen-space ambient occlusion + one bounce of indirect light (Community Shaders port, forward: "
						   "applied to the next frame's ambient through motion vectors).");
		if (compileAttempted && !shadersOk)
			ImGui::TextColored({ 1, 0.4f, 0.4f, 1 }, "Compute shaders failed to compile, see the log.");
		else if (enabled && ERAOShadows::AOActive())
			ImGui::TextWrapped("Inactive: Elden Ring AO is on (only one screen-space AO applies).");
		else if (enabled)
			ImGui::Text("Status: %s", status);
		ImGui::Checkbox("Indirect lighting", &s.enableGI);
		ImGui::Checkbox("Keep vanilla SSAO", &s.vanillaSSAO);
		ImGui::Combo("Resolution", &s.resolutionMode, "Full\0Half\0Quarter\0");
		ImGui::SliderInt("Slices", &s.numSlices, 1, 10, "%d", ImGuiSliderFlags_AlwaysClamp);
		ImGui::SliderInt("Steps per slice", &s.numSteps, 1, 20, "%d", ImGuiSliderFlags_AlwaysClamp);
		ImGui::SeparatorText("Look");
		ImGui::SliderFloat("AO amount", &s.aoAmount, 0.0f, 1.0f, "%.2f");
		ImGui::SliderFloat("AO power", &s.aoPower, 0.0f, 6.0f, "%.2f");
		ImGui::SliderFloat("IL amount", &s.ilAmount, 0.0f, 1.0f, "%.2f");
		ImGui::SliderFloat("IL source brightness", &s.giStrength, 0.0f, 1.0f, "%.2f");
		ImGui::SliderFloat("IL saturation", &s.giSaturation, 0.0f, 1.0f, "%.2f");
		ImGui::SliderFloat("AO radius", &s.aoRadius, 10.0f, 1024.0f, "%.0f units");
		ImGui::SliderFloat("IL radius", &s.giRadius, 10.0f, 1024.0f, "%.0f units");
		ImGui::SliderFloat("Thickness", &s.thickness, 0.0f, 128.0f, "%.1f units");
		ImGui::SliderFloat("Min screen radius", &s.minScreenRadius, 0.0f, 0.05f, "%.3f");
		ImGui::SliderFloat("IL distance compensation", &s.giDistanceCompensation, -5.0f, 5.0f, "%.1f");
		ImGui::SliderFloat("Depth fade start", &s.depthFadeStart, 1e4f, 5e4f, "%.0f units");
		ImGui::SliderFloat("Depth fade end", &s.depthFadeEnd, 1e4f, 5e4f, "%.0f units");
		ImGui::SeparatorText("Denoise");
		ImGui::Checkbox("Temporal denoiser", &s.temporalDenoiser);
		ImGui::Checkbox("Blur", &s.blur);
		ImGui::SliderInt("Max frame accumulation", &s.maxAccumFrames, 1, 64, "%d", ImGuiSliderFlags_AlwaysClamp);
		ImGui::SliderFloat("Movement disocclusion", &s.depthDisocclusion, 0.0f, 20.0f, "%.2f");
		ImGui::SliderFloat("Blur radius", &s.blurRadius, 0.0f, 30.0f, "%.1f px");
		ImGui::SliderFloat("Geometry weight", &s.distanceNormalisation, 0.0f, 5.0f, "%.2f");
		ImGui::SliderFloat("Reprojection tolerance", &s.reprojectTolerance, 0.005f, 0.2f, "%.3f");
		ImGui::Checkbox("Disable in world map", &s.disableInWorldMap);
		Sanitize();
	}

	// Lighting + RunGrass only (tools/patches/30-ssgi-forward.patch); every other class ignores the define
	void ShaderDefines(std::vector<std::pair<std::string, std::string>>& a_out) const override
	{
		if (!ERAOShadows::AOActive())  // ER AO replaces this port; never both
			a_out.emplace_back("LS_SSGI", "1");
	}

	// ---- GPU lifetime: everything on first use, so a disabled feature costs nothing at startup ----
	// (noise + 8 compute shaders in Draw, frame-sized textures in EnsureTextures once kMAIN exists)
	void SetupResources() override {}

	void OnResize() override { DropTextures(); }

	void ResetHistory() override { queuedReset = true; }

	// ---- hook: verified E8 call site, installed only with shader replacement (Feature::InstallHooksAll) ----
	void InstallHooks() override
	{
		const auto site = REL::RelocationID(99938, 106583).address() + REL::Relocate(0x319, 0x308);
		if (!hook::CallSite<BlendedDecals>("[ScreenSpaceGI] RenderWorld -> BlendedDecals", site))
			throw std::runtime_error("RenderWorld -> BlendedDecals call site did not verify on this runtime (see log)");
		Deferred::SetEndHookInstalled();  // the deferred pass ends here (Deferred.cpp); it never starts without this hook
	}

	// ---- per frame (Present): bookkeeping, apply params, vanilla SAO ----
	void FrameBoundary() override
	{
		++frame;
		SharedData::permutation.ExtraShaderDescriptor &= ~SharedData::kExtraSSGI;
		if (enabled)
			PollShaders();  // review LIGHT-1: compile from the main menu on, not in the first world frame
		const bool loading = MenuOpen(RE::LoadingMenu::MENU_NAME);
		if (wasLoading && !loading)
			queuedReset = true;  // CS MenuOpenCloseEventHandler: drop the previous cell's history
		wasLoading = loading;
		if ((!enabled || ERAOShadows::AOActive()) && viewsBound) {
			SharedData::SetSSGIViews({});
			viewsBound = false;
			queuedReset = true;
		}
		const auto& s = settings;
		const ApplyParams p{ s.reprojectTolerance, s.aoAmount, s.enableGI ? s.ilAmount : 0.0f };
		SharedData::SetLiteParams(&p, sizeof(p), SharedData::kLiteSSGIOffset);
		// only while SSGI actually produced this frame's result: if it is not running (hooks, replacement off,
		// shader compile failure) the vanilla SAO must stay, or the scene loses AO entirely
		SyncVanillaSAO(enabled && !ERAOShadows::AOActive() && !s.vanillaSSAO && lastRunFrame + 1 == frame);
	}

	// ---- main world, first opaque batch: let the opaque draws read last frame's result ----
	bool UsesPrepass() const override { return true; }

	void Prepass() override
	{
		prepassFrame = frame;
		// under DEFERRED the composite applies SSGI (Bottled), never the Lighting PS
		const bool valid = !Deferred::InPass() && !ERAOShadows::AOActive() && viewsBound && lastRunFrame + 1 == frame && !queuedReset && !SceneDisabled();
		auto& extra = SharedData::permutation.ExtraShaderDescriptor;
		extra = valid ? (extra | SharedData::kExtraSSGI) : (extra & ~SharedData::kExtraSSGI);
	}

	// ---- RenderWorld -> BlendedDecals: opaque + decals are in kMAIN, water is next ----
	void AfterOpaque()
	{
		SharedData::permutation.ExtraShaderDescriptor &= ~SharedData::kExtraSSGI;  // water, alpha, first person: vanilla
		Run(nullptr);  // no-op when the deferred composite already ran SSGI this frame
	}

	bool CompositeWanted() const { return enabled && !failed && !ERAOShadows::AOActive(); }

	// deferred composite (Deferred.cpp): run now with the G-buffer normals; the result views, or nulls when idle
	std::array<ID3D11ShaderResourceView*, 3> DrawForComposite(ID3D11ShaderResourceView* a_normalRoughness)
	{
		if (!Run(a_normalRoughness) || lastRunFrame != frame)
			return {};
		return resultViews;
	}

private:
	// forward (AfterOpaque, a_normals null: normals from depth) or deferred (G-buffer normals); true when it drew this frame
	bool Run(ID3D11ShaderResourceView* a_normals)
	{
		if (!enabled || failed || lastRunFrame == frame || ERAOShadows::AOActive())
			return false;
		if (!SharedData::inMainWorld)
			return false;  // the decal call also runs once per frame outside the main world: normal, not a status change
		if (prepassFrame != frame) {
			SetStatus("idle: first-opaque prepass did not run this frame");
			return false;
		}
		if (SceneDisabled()) {
			SetStatus("idle: menu / world map");
			return false;
		}
		// the targets may still hold kMAIN / depth; the engine re-applies its own (CS PrepassPasses)
		D3D::context->OMSetRenderTargets(0, nullptr, nullptr);
		RE::BSGraphics::RendererShadowState::GetSingleton()->GetRuntimeData().stateUpdateFlags.set(RE::BSGraphics::ShaderFlags::DIRTY_RENDERTARGET);
		try {
			Draw(a_normals);
		} catch (const std::exception& e) {
			Fail(std::string("SSGI pass failed: ") + e.what());
			SharedData::SetSSGIViews({});
			viewsBound = false;
			SyncVanillaSAO(false);
			return false;
		}
		return true;
	}

	// UI status line; logged (debug) only when it changes, so a stalled pass names its cause once
	void SetStatus(const char* a_status)
	{
		if (a_status != status)
			logger::debug("[{}] status: {}", Id(), a_status);
		status = a_status;
	}

	// CS IsDisabledForCurrentScene equivalent: no world camera in main/loading menus; optional world map
	bool SceneDisabled() const
	{
		return MenuOpen(RE::MainMenu::MENU_NAME) || MenuOpen(RE::LoadingMenu::MENU_NAME) ||
		       (settings.disableInWorldMap && MenuOpen(RE::MapMenu::MENU_NAME));
	}

	// shared with ER AO (VanillaSAO.h): the original value is kept once for both
	void SyncVanillaSAO(bool a_suppress) { VanillaSAO::Request(VanillaSAO::kSSGI, a_suppress, Id()); }

	// fast_2uges.dds (EA fastnoise via CS): legacy DDS, 128x8192 L8A8 (= R8G8), mip 0 only. Rejects anything else.
	void LoadNoise()
	{
		if (noise)
			return;
		const std::filesystem::path path = "Data\\Shaders\\LiteShaders\\SSGI\\fast_2uges.dds";
		constexpr std::uint32_t kW = 128, kH = 8192, kHeader = 128, kLuminanceAlpha = 0x20001;
		std::ifstream in(path, std::ios::binary);
		std::vector<std::uint8_t> bytes((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
		const auto u32 = [&](std::size_t a_offset) {
			std::uint32_t v = 0;
			std::memcpy(&v, bytes.data() + a_offset, 4);
			return v;
		};
		if (bytes.size() < kHeader + kW * kH * 2 || std::memcmp(bytes.data(), "DDS ", 4) != 0 || u32(12) != kH || u32(16) != kW ||
			(u32(80) & kLuminanceAlpha) != kLuminanceAlpha || u32(88) != 16)
			throw std::runtime_error(std::format("{} missing or not a 128x8192 L8A8 DDS", path.string()));
		const D3D11_TEXTURE2D_DESC desc{ kW, kH, 1, 1, DXGI_FORMAT_R8G8_UNORM, { 1, 0 }, D3D11_USAGE_IMMUTABLE, D3D11_BIND_SHADER_RESOURCE, 0, 0 };
		const D3D11_SUBRESOURCE_DATA init{ bytes.data() + kHeader, kW * 2, 0 };
		ComPtr<ID3D11Texture2D> tex;
		if (FAILED(D3D::device->CreateTexture2D(&desc, &init, &tex)) || FAILED(D3D::device->CreateShaderResourceView(tex.Get(), nullptr, &noise)))
			throw std::runtime_error("SSGI noise texture creation failed");
	}

	// defines that select the compiled variant (CS CompileComputeShaders) + Linear Lighting + hot reload
	struct Variant
	{
		int           resolutionMode = -1;
		bool          temporal = false, gi = false, linear = false;
		std::uint32_t generation = 0;
		bool          operator==(const Variant&) const = default;
	};

	Variant WantedVariant() const
	{
		return { settings.resolutionMode, settings.temporalDenoiser, settings.enableGI, LinearLighting::Active(), ShaderCompiler::Generation() };
	}

	static std::uint64_t Key(const Variant& a_v)
	{
		return (static_cast<std::uint64_t>(a_v.generation) << 32) | (static_cast<std::uint64_t>(a_v.resolutionMode & 0xFF) << 8) |
		       (a_v.temporal ? 4u : 0u) | (a_v.gi ? 2u : 0u) | (a_v.linear ? 1u : 0u);
	}

	// review LIGHT-1: the 9 passes compile on the pool (were compiled in the first Draw, on the render thread). A failed
	// variant is not retried every frame; the next settings / Linear Lighting / file change retries.
	PostProcess::AsyncComputeSet::State PollShaders()
	{
		compileAttempted = true;
		const Variant v = WantedVariant();
		const auto    state = compileSet.Poll(Key(v), [v] {
			ShaderCompiler::Defines defines{ { "COMPUTESHADER", "" } };
			if (v.resolutionMode == 1)
				defines.emplace_back("HALF_RES", "");
			if (v.resolutionMode == 2)
				defines.emplace_back("QUARTER_RES", "");
			if (v.temporal)
				defines.emplace_back("TEMPORAL_DENOISER", "");
			if (v.gi)
				defines.emplace_back("GI", "");
			if (v.linear)
				defines.emplace_back("ENABLE_LL", "");  // the radiance input (kMAIN) is linear under Linear Lighting
			std::vector<ShaderCompiler::Request> requests;
			for (int i = 0; i < kPassCount; ++i) {
				auto d = defines;
				if (i == kPrefilterDepths)
					d.emplace_back("WEIGHTED_FILTER", "");
				requests.push_back({ PostProcess::EffectPath(std::format("SSGI\\{}.cs.hlsl", kShaderFiles[i])), "main", "cs_5_0", std::move(d) });
			}
			return requests;
		}, shaderSet);
		shadersOk = state != PostProcess::AsyncComputeSet::State::kFailed;
		if (state == PostProcess::AsyncComputeSet::State::kReady && compiledKey != Key(v) && shaderSet.size() == kPassCount) {
			std::ranges::copy(shaderSet, shaders.begin());
			compiled = v;
			compiledKey = Key(v);
			queuedReset = true;  // history from another variant (resolution, colour space) does not match
		}
		return state;
	}

	void DropTextures()
	{
		SharedData::SetSSGIViews({});
		viewsBound = false;
		texWidth = texHeight = 0;
		workingDepth = normalFull = normal = radiance = radianceTemp = prevGeo = aoBlur = {};
		accumFrames = ao = ilY = ilCoCg = {};
		queuedReset = true;
	}

	// CS SetupResources texture set, sized like kMAIN (CS: kMAIN desc); recreated when kMAIN changes size
	bool EnsureTextures()
	{
		auto* mainTex = D3D::GetTarget(RE::RENDER_TARGETS::kMAIN).texture;
		if (!mainTex)
			return false;
		D3D11_TEXTURE2D_DESC desc{};
		mainTex->GetDesc(&desc);
		if (desc.Width == texWidth && desc.Height == texHeight)
			return true;
		DropTextures();
		const UINT w = desc.Width, h = desc.Height;
		UINT aoSupport = 0;  // CS: 8-bit AO history stalls the temporal blend
		const bool ao16 = SUCCEEDED(D3D::device->CheckFormatSupport(DXGI_FORMAT_R16_UNORM, &aoSupport)) &&
		                  (aoSupport & D3D11_FORMAT_SUPPORT_TYPED_UNORDERED_ACCESS_VIEW);
		const DXGI_FORMAT aoFormat = ao16 ? DXGI_FORMAT_R16_UNORM : DXGI_FORMAT_R8_UNORM;
		radiance = MakeTex(w, h, DXGI_FORMAT_R11G11B10_FLOAT, 5);
		radianceTemp = MakeTex(w, h, DXGI_FORMAT_R11G11B10_FLOAT, 1);
		workingDepth = MakeTex(w, h, DXGI_FORMAT_R16_FLOAT, 5);
		normal = MakeTex(w, h, DXGI_FORMAT_R8G8_UNORM, 5);
		normalFull = MakeTex(w, h, DXGI_FORMAT_R8G8_UNORM, 1);
		prevGeo = MakeTex(w, h, DXGI_FORMAT_R11G11B10_FLOAT, 1);
		aoBlur = MakeTex(w, h, aoFormat, 1);
		for (int i = 0; i < 2; ++i) {
			ilY[i] = MakeTex(w, h, DXGI_FORMAT_R16G16B16A16_FLOAT, 1);
			ilCoCg[i] = MakeTex(w, h, DXGI_FORMAT_R16G16_FLOAT, 1);
			ao[i] = MakeTex(w, h, aoFormat, 1);
			accumFrames[i] = MakeTex(w, h, DXGI_FORMAT_R8_UNORM, 1);
		}
		// zeroed history: AO 0 = open, IL 0
		const FLOAT zero[4]{};
		for (auto* t : { &ilY[0], &ilY[1], &ilCoCg[0], &ilCoCg[1], &ao[0], &ao[1], &aoBlur, &accumFrames[0], &accumFrames[1], &prevGeo })
			D3D::context->ClearUnorderedAccessViewFloat(t->uav[0].Get(), zero);
		texWidth = w;
		texHeight = h;
		logger::info("[{}] textures {}x{} (AO {})", Id(), w, h, ao16 ? "R16" : "R8");
		return true;
	}

	// CS UpdateSB: camera from the renderer shadow state (main camera inside RenderWorld), no dynamic resolution
	void UpdateCB()
	{
		const auto& s = settings;
		auto eye = RE::BSGraphics::RendererShadowState::GetSingleton()->GetRuntimeData().cameraData.getEye();
		SSGICB cb{};
		std::memcpy(cb.PrevInvViewMat, prevInvView.data(), sizeof(cb.PrevInvViewMat));
		const auto invView = eye.viewMat.Invert();
		static_assert(sizeof(invView) == sizeof(prevInvView));
		std::memcpy(prevInvView.data(), &invView, sizeof(prevInvView));
		const float p00 = eye.projMat._11, p11 = eye.projMat._22;
		cb.NDCToViewMul[0] = 2.0f / p00;
		cb.NDCToViewMul[1] = -2.0f / p11;
		cb.NDCToViewAdd[0] = -1.0f / p00;
		cb.NDCToViewAdd[1] = 1.0f / p11;
		const float w = static_cast<float>(texWidth), h = static_cast<float>(texHeight);
		cb.TexDim[0] = cb.FrameDim[0] = w;
		cb.TexDim[1] = cb.FrameDim[1] = h;
		cb.RcpTexDim[0] = cb.RcpFrameDim[0] = 1.0f / w;
		cb.RcpTexDim[1] = cb.RcpFrameDim[1] = 1.0f / h;
		cb.NumSlices = static_cast<std::uint32_t>(s.numSlices);
		cb.NumSteps = static_cast<std::uint32_t>(s.numSteps);
		cb.MinScreenRadius = s.minScreenRadius * w;
		cb.EffectRadius = std::max(s.aoRadius, s.giRadius);
		cb.AORadius = s.aoRadius / cb.EffectRadius;
		cb.GIRadius = s.giRadius / cb.EffectRadius;
		cb.Thickness = s.thickness;
		cb.DepthFadeRange[0] = s.depthFadeStart;
		cb.DepthFadeRange[1] = s.depthFadeEnd;
		cb.DepthFadeScaleConst = 1.0f / std::max(s.depthFadeEnd - s.depthFadeStart, 1.0f);
		cb.GISaturation = s.giSaturation;
		cb.GIDistanceCompensation = s.giDistanceCompensation;
		cb.GICompensationMaxDist = s.aoRadius;
		cb.AOPower = s.aoPower;
		cb.GIStrength = s.giStrength;
		cb.DepthDisocclusion = s.depthDisocclusion;
		cb.NormalDisocclusion = 0.1f;  // CS default; its use is commented out in radianceDisocc
		cb.MaxAccumFrames = static_cast<std::uint32_t>(s.maxAccumFrames);
		cb.BlurRadius = s.blurRadius;
		cb.DistanceNormalisation = s.distanceNormalisation;
		cbuffer.Update(D3D::context, cb);
	}

	// ---- CS DrawSSGI, plus normalFromDepth; texture ping-pong indices kept exactly as CS ----
	// a_normals: the deferred G-buffer NORMALROUGHNESS (Bottled a4085e248^ DrawSSGI reads rts[NORMALROUGHNESS] in
	// prefilterNormal / blur); null = forward, normals rebuilt from depth (same GBuffer::EncodeNormal encoding in .xy)
	void Draw(ID3D11ShaderResourceView* a_normals)
	{
		if (!cbuffer.Get())
			cbuffer.Create(D3D::device);
		if (!EnsureTextures())
			return SetStatus("idle: no kMAIN render target");
		LoadNoise();  // no-op once loaded; throws (-> Fail) when the file is missing or malformed
		const auto compileState = PollShaders();
		auto* depth = D3D::DepthSRV();
		const auto mainColor = D3D::GetTarget(RE::RENDER_TARGETS::kMAIN);
		const auto motion = D3D::GetTarget(RE::RENDER_TARGETS::kMOTION_VECTOR);
		if (compileState == PostProcess::AsyncComputeSet::State::kFailed)
			return SetStatus("compute shaders failed to compile (see log)");
		if (compileState == PostProcess::AsyncComputeSet::State::kCompiling)
			return SetStatus("compiling");
		if (!noise || !cbuffer.Get() || !depth || !mainColor.srv || !motion.srv)
			return SetStatus("idle: missing input (noise, constant buffer, depth, kMAIN or motion-vector SRV)");

		auto* c = D3D::context;
		// every texture below may be a PS t46-t49 input from the last pass: unbind before any UAV write
		SharedData::SetSSGIViews({});
		viewsBound = false;

		if (lastRunFrame + 1 != frame)
			queuedReset = true;  // skipped frames (world map, menus): the history is from another view
		if (queuedReset) {
			// CS: zero accumulation drives the denoiser lerp to 1, dropping stale history in one frame
			const FLOAT zero[4]{};
			for (auto& t : accumFrames)
				c->ClearUnorderedAccessViewFloat(t.uav[0].Get(), zero);
			queuedReset = false;
		}

		UpdateCB();
		SharedData::BindForCompute();  // CS b4-b6 + engine PerFrame b12 (main camera inside RenderWorld)
		ID3D11Buffer* cb = cbuffer.Get();
		c->CSSetConstantBuffers(1, 1, &cb);
		ID3D11SamplerState* samplers[2] = { PostProcess::PointClamp(), PostProcess::LinearClamp() };
		c->CSSetSamplers(0, 2, samplers);

		const std::array<UINT, 2> full{ texWidth, texHeight };
		const std::array<UINT, 2> internal{ texWidth >> settings.resolutionMode, texHeight >> settings.resolutionMode };
		std::array<ID3D11ShaderResourceView*, 10>  srvs{};
		std::array<ID3D11UnorderedAccessView*, 5> uavs{};
		const auto dispatch = [&](Pass a_pass, UINT a_x, UINT a_y) {
			c->CSSetShaderResources(0, static_cast<UINT>(srvs.size()), srvs.data());
			c->CSSetUnorderedAccessViews(0, static_cast<UINT>(uavs.size()), uavs.data(), nullptr);
			c->CSSetShader(shaders[a_pass].Get(), nullptr, 0);
			c->Dispatch(a_x, a_y, 1);
			srvs.fill(nullptr);
			uavs.fill(nullptr);
			c->CSSetShaderResources(0, static_cast<UINT>(srvs.size()), srvs.data());
			c->CSSetUnorderedAccessViews(0, static_cast<UINT>(uavs.size()), uavs.data(), nullptr);
		};

		std::uint32_t inputAo = lastFrameAo, inputGI = lastFrameGI;

		// prefilter depths: view Z mip chain (full res)
		srvs[0] = depth;
		for (int i = 0; i < 5; ++i)
			uavs[i] = workingDepth.uav[i].Get();
		dispatch(kPrefilterDepths, (full[0] + 15) >> 4, (full[1] + 15) >> 4);

		// normals from depth (full res; stands in for CS's NORMALROUGHNESS G-buffer), forward only
		ID3D11ShaderResourceView* normalSrc = a_normals ? a_normals : normalFull.srv.Get();
		if (!a_normals) {
			srvs[0] = depth;
			uavs[0] = normalFull.uav[0].Get();
			dispatch(kNormalFromDepth, (full[0] + 7) >> 3, (full[1] + 7) >> 3);
		}

		// radiance + disocclusion (reprojects the history)
		srvs[0] = mainColor.srv;
		srvs[1] = workingDepth.srv.Get();
		srvs[3] = prevGeo.srv.Get();
		srvs[4] = motion.srv;
		srvs[5] = accumFrames[lastFrameAccum].srv.Get();
		srvs[6] = ao[inputAo].srv.Get();
		srvs[7] = ilY[inputGI].srv.Get();
		srvs[8] = ilCoCg[inputGI].srv.Get();
		uavs[0] = radianceTemp.uav[0].Get();
		uavs[1] = accumFrames[!lastFrameAccum].uav[0].Get();
		uavs[2] = ao[!inputAo].uav[0].Get();
		uavs[3] = ilY[!inputGI].uav[0].Get();
		uavs[4] = ilCoCg[!inputGI].uav[0].Get();
		dispatch(kRadianceDisocc, (internal[0] + 7) >> 3, (internal[1] + 7) >> 3);

		if (compiled.gi) {
			srvs[0] = radianceTemp.srv.Get();
			for (int i = 0; i < 5; ++i)
				uavs[i] = radiance.uav[i].Get();
			dispatch(kPrefilterRadiance, (internal[0] + 15) >> 4, (internal[1] + 15) >> 4);
		}
		inputAo = !inputAo;
		inputGI = !inputGI;
		lastFrameAccum = !lastFrameAccum;

		// prefilter normals
		srvs[0] = normalSrc;
		for (int i = 0; i < 5; ++i)
			uavs[i] = normal.uav[i].Get();
		dispatch(kPrefilterNormal, (internal[0] + 15) >> 4, (internal[1] + 15) >> 4);

		// GI
		srvs[0] = workingDepth.srv.Get();
		srvs[2] = radiance.srv.Get();
		srvs[3] = noise.Get();
		srvs[4] = accumFrames[lastFrameAccum].srv.Get();
		srvs[5] = ilY[inputGI].srv.Get();
		srvs[6] = ilCoCg[inputGI].srv.Get();
		srvs[8] = normal.srv.Get();
		srvs[9] = ao[inputAo].srv.Get();
		uavs[0] = ao[!inputAo].uav[0].Get();
		uavs[1] = ilY[!inputGI].uav[0].Get();
		uavs[2] = ilCoCg[!inputGI].uav[0].Get();
		uavs[4] = prevGeo.uav[0].Get();
		dispatch(kGI, (internal[0] + 7) >> 3, (internal[1] + 7) >> 3);
		inputAo = !inputAo;
		inputGI = !inputGI;
		lastFrameGI = inputGI;
		lastFrameAo = inputAo;

		Tex* aoResult = &ao[inputAo];

		if (settings.blur) {
			srvs[0] = workingDepth.srv.Get();
			srvs[1] = normalSrc;
			srvs[2] = accumFrames[lastFrameAccum].srv.Get();
			srvs[3] = ilY[inputGI].srv.Get();
			srvs[4] = ilCoCg[inputGI].srv.Get();
			srvs[5] = aoResult->srv.Get();
			uavs[0] = accumFrames[!lastFrameAccum].uav[0].Get();
			uavs[1] = ilY[!inputGI].uav[0].Get();
			uavs[2] = ilCoCg[!inputGI].uav[0].Get();
			uavs[3] = aoBlur.uav[0].Get();
			dispatch(kBlur, (internal[0] + 7) >> 3, (internal[1] + 7) >> 3);
			if (compiled.gi) {
				inputGI = !inputGI;
				lastFrameGI = inputGI;
			}
			lastFrameAccum = !lastFrameAccum;
			aoResult = &aoBlur;
		}

		if (settings.resolutionMode != 0) {
			srvs[0] = workingDepth.srv.Get();
			srvs[1] = aoResult->srv.Get();
			srvs[2] = ilY[inputGI].srv.Get();
			srvs[3] = ilCoCg[inputGI].srv.Get();
			uavs[0] = ao[!inputAo].uav[0].Get();
			uavs[1] = ilY[!inputGI].uav[0].Get();
			uavs[2] = ilCoCg[!inputGI].uav[0].Get();
			dispatch(kUpsample, (full[0] + 7) >> 3, (full[1] + 7) >> 3);
			inputAo = !inputAo;
			inputGI = !inputGI;
			aoResult = &ao[inputAo];
		}

		ID3D11Buffer*       noCb = nullptr;
		ID3D11SamplerState* noSamplers[2]{};
		c->CSSetConstantBuffers(1, 1, &noCb);
		c->CSSetSamplers(0, 2, noSamplers);
		c->CSSetShader(nullptr, nullptr, 0);

		// full-res result + the view depth it belongs to, read by next frame's opaque pass (SSGIApply.hlsli)
		SharedData::SetSSGIViews({ aoResult->srv.Get(), ilY[inputGI].srv.Get(), ilCoCg[inputGI].srv.Get(), workingDepth.srv.Get() });
		viewsBound = true;
		resultViews = { aoResult->srv.Get(), ilY[inputGI].srv.Get(), ilCoCg[inputGI].srv.Get() };  // same frame, deferred composite
		lastRunFrame = frame;
		SetStatus("running");
	}

	// GPU resources
	Tex workingDepth, normalFull, normal, radiance, radianceTemp, prevGeo, aoBlur;
	std::array<Tex, 2> accumFrames, ao, ilY, ilCoCg;
	UINT texWidth = 0, texHeight = 0;
	ComPtr<ID3D11ShaderResourceView> noise;
	std::array<ComPtr<ID3D11ComputeShader>, kPassCount> shaders;    // the set for `compiled`
	PostProcess::AsyncComputeSet                        compileSet;  // review LIGHT-1: compiled on the pool
	std::vector<ComPtr<ID3D11ComputeShader>>            shaderSet;   // the pool's hand-over
	std::uint64_t                                       compiledKey = ~0ull;  // Key(compiled) once a set was copied in
	PostProcess::ConstantBuffer<SSGICB> cbuffer;
	std::array<ID3D11ShaderResourceView*, 3> resultViews{};  // AO, IL Y, IL CoCg of the last Draw (owned by the textures above)
	Variant compiled;
	bool shadersOk = false;
	bool compileAttempted = false;  // first Draw compiles even when the wanted variant equals the default
	const char* status = "waiting for the first world frame (decal hook not reached yet)";

	// CS ping-pong state (static locals in CS DrawSSGI)
	std::uint32_t lastFrameAo = 0, lastFrameGI = 0, lastFrameAccum = 0;
	std::array<float, 16> prevInvView{};

	// frame bookkeeping (FrameBoundary increments `frame`)
	std::uint64_t frame = 1;
	std::uint64_t prepassFrame = 0;
	std::uint64_t lastRunFrame = ~0ull;  // +1 wraps to 0, never equal to frame
	bool viewsBound = false;
	bool queuedReset = true;
	bool wasLoading = false;

};

static Feature::Registrar<ScreenSpaceGI> reg;

namespace ScreenSpaceGI_Deferred
{
	bool CompositeWanted() { return Feature::Registrar<ScreenSpaceGI>::instance.CompositeWanted(); }
	std::array<ID3D11ShaderResourceView*, 3> Draw(ID3D11ShaderResourceView* a_normalRoughness)
	{
		return Feature::Registrar<ScreenSpaceGI>::instance.DrawForComposite(a_normalRoughness);
	}
}

void BlendedDecals::thunk(RE::BSShaderAccumulator* a_this, std::uint32_t a_flags)
{
	TerrainBlending::BeforeDecals();  // held-back terrain draws before the decals land on it (CS Deferred order)
	func(a_this, a_flags);
	Deferred::End();  // Bottled Main_RenderWorld_BlendedDecals -> EndDeferred: G-buffer composite before anything reads kMAIN
	DynamicCubemaps::Update();  // forward path (deferred off / not running): no-op when the composite already ran it
	Feature::Registrar<ScreenSpaceGI>::instance.AfterOpaque();
	ERReflections_AfterOpaque();    // shares this call site; before the fog so the fog covers reflections
	ERVolumetricFog_AfterOpaque();  // shares this call site (one hook per site)
}
