// Volumetric Lighting: port of Bottled Shaders src/Features/VolumetricLighting.cpp + its Hooks.cpp compute-shader and
// sky-update hooks (GPL-3.0), user-requested CS port (DECISIONS 55). Replaces the game's own god rays (vanilla
// "volumetric lighting", bVolumetricLightingEnable) with the CS replica shaders:
//   ISVolumetricLightingGenerateCS  density x shadow x phase per froxel (+ CS god-ray lobe: strength / focus / definition)
//   ISVolumetricLightingRaymarchCS  front-to-back sum through all depth slices in ONE dispatch; the engine loop that
//                                   dispatched the vanilla shader once per slice is patched to run once (100309/107023)
//   ISVolumetricLightingBlurH/VCS   depth-aware blur (thread-group counts and the b1 VLData from this feature)
//   ISApplyVolumetricLighting PS / ISCompositeLensFlareVolumetricLighting PS (ImageSpaceShaders.cpp, verified layouts)
// Also from Bottled: per-location enable + quality (Low / Medium / High through the engine's own quality setter), god-ray
// strength / sun focus / shaft definition applied to the weather's render data after each sky colour update, and the
// Linear Lighting conversion of the composite's volumetric light colour (Bottled LinearLighting ImageSpaceColorManagement).
// Not ported: Custom quality sizes, Effects 11 priority (no Effects 11 here), weather-transition brightness correction
// (needs CS WeatherTransition / SkySync), InteriorSun (interiors get god rays only with the four sun cell flags, as Bottled).
// TAA off (user): the only per-frame term is the Apply PS dither, offset by SharedData::FrameCount, which LiteShaders holds
// still while the game's TAA is off (0.9.3); the vanilla temporal blend (motion vectors) is kept as is.
// Reverse-Z: compute dispatches get the forward depth mirror (ReverseZ::BeforeDraw), so the replicas compile without
// REVERSE_Z, like the vanilla shaders they replace.
#include "Features/VolumetricLighting.h"

#include "D3D.h"
#include "Feature.h"
#include "Hook.h"
#include "PostProcess.h"
#include "ShaderCompiler.h"
#include "SharedData.h"
#include "Features/LinearLighting.h"
#include "Features/SkySync.h"

#include <imgui.h>

namespace
{
	constexpr std::size_t kVLOffset = 2320;  // FeatureData.volumetricLightingSettings (fxc; tools/compile_test.py)
	struct GodRayData
	{
		float gain = 0.0f;
		float exponent = 1.0f;  // never 0: pow(0, 0) is NaN in the replica
		float pad[2]{};
	};
	static_assert(sizeof(GodRayData) == 16);

	// Bottled VolumetricLighting.h constants
	constexpr float   kMaxGodRayStrength = 3.0f;
	constexpr float   kMaxForwardScattering = 0.9f;
	constexpr float   kScatteringLimit = 0.95f;
	constexpr float   kMinLobeLog2 = 0.0f, kMaxLobeLog2 = 7.0f;
	constexpr int32_t kBlurGroupSize = 256, kBlurWindow = 12;  // ISVolumetricLightingBlur*CS TG_DIM / WINDOW defaults

	enum Pass
	{
		kGenerate,
		kRaymarch,
		kBlurH,
		kBlurV,
		kPassCount
	};
	constexpr std::array<const char*, kPassCount> kNames{ "ISVolumetricLightingGenerateCS", "ISVolumetricLightingRaymarchCS",
		"ISVolumetricLightingBlurHCS", "ISVolumetricLightingBlurVCS" };

	struct Replica
	{
		std::atomic<int>                                state{ 0 };  // 0 not requested, 1 compiling, 2 ready, 3 failed
		ComPtr<ID3D11ComputeShader>                     cs;
		std::unique_ptr<RE::BSGraphics::ComputeShader> object;      // what the engine dispatches instead of vanilla
		std::uint32_t                                  generation = 0;  // ShaderCompiler generation it was compiled for (render thread)
	};

	struct VLData  // ISVolumetricLightingBlur*CS b1
	{
		std::int32_t screenX, screenY, screenXMin1, screenYMin1;
	};
	static_assert(sizeof(VLData) == 16);

	// raymarch loop patch sites in the VL render function (Bottled VolumetricLighting::PostPostLoad): the first per-slice
	// dispatch call is skipped and the loop exits after one iteration. AE 1.7.104 bytes read from the exe (VALIDATION).
	struct PatchSite
	{
		std::uintptr_t                address = 0;
		std::array<std::uint8_t, 6>   original{};
		std::size_t                   size = 0;
	};

	RE::BSComputeShader* g_dispatching = nullptr;  // render thread: the BSComputeShader inside Dispatch
}

class VolumetricLightingFeature final : public Feature
{
public:
	static VolumetricLightingFeature& Self() { return Feature::Registrar<VolumetricLightingFeature>::instance; }

	std::string_view Id() const override { return "VolumetricLighting"; }
	std::string_view DisplayName() const override { return "Volumetric Lighting"; }

	struct Location
	{
		bool  enabled = true;
		int   quality = 2;  // 0 Low, 1 Medium, 2 High (Bottled default)
		float strength = 1.0f;
		float sunFocus = 1.0f;
		float shaftDefinition = 0.0f;
	};
	struct Settings
	{
		Location exterior, interior;
	} settings;

	// ---- settings ----
	static void Load(const nlohmann::json& a_j, const char* a_key, Location& a_l)
	{
		if (!a_j.contains(a_key) || !a_j[a_key].is_object())
			return;
		const auto& j = a_j[a_key];
		a_l.enabled = j.value("enabled", a_l.enabled);
		a_l.quality = j.value("quality", a_l.quality);
		a_l.strength = j.value("strength", a_l.strength);
		a_l.sunFocus = j.value("sunFocus", a_l.sunFocus);
		a_l.shaftDefinition = j.value("shaftDefinition", a_l.shaftDefinition);
	}
	static void Save(nlohmann::json& a_j, const char* a_key, const Location& a_l)
	{
		a_j[a_key] = { { "enabled", a_l.enabled }, { "quality", a_l.quality }, { "strength", a_l.strength }, { "sunFocus", a_l.sunFocus },
			{ "shaftDefinition", a_l.shaftDefinition } };
	}
	void LoadSettings(const nlohmann::json& a_j) override
	{
		Load(a_j, "exterior", settings.exterior);
		Load(a_j, "interior", settings.interior);
	}
	void SaveSettings(nlohmann::json& a_j) const override
	{
		Save(a_j, "exterior", settings.exterior);
		Save(a_j, "interior", settings.interior);
	}
	void Sanitize() override
	{
		for (auto* l : { &settings.exterior, &settings.interior }) {
			l->quality = std::clamp(l->quality, 0, 2);
			l->strength = std::clamp(std::isfinite(l->strength) ? l->strength : 1.0f, 0.0f, kMaxGodRayStrength);
			l->sunFocus = std::clamp(std::isfinite(l->sunFocus) ? l->sunFocus : 1.0f, 0.0f, 1.0f);
			l->shaftDefinition = std::clamp(std::isfinite(l->shaftDefinition) ? l->shaftDefinition : 0.0f, -1.0f, 1.0f);
		}
	}

	void DrawSettings() override
	{
		ImGui::TextWrapped("Replaces the game's god rays (volumetric lighting) with the Community Shaders version: one-pass raymarch, "
						   "depth-aware blur, god-ray shaping, Linear Lighting colour. Status: %s", status);
		DrawLocation("Exteriors", settings.exterior);
		DrawLocation("Interiors (only cells with sky, sky lighting and sun shadows)", settings.interior);
		Sanitize();
	}

	void DrawOverlayStats() override
	{
		ImGui::Text("Volumetric Lighting: %s, quality %d, raymarch patch %s, replicas this frame: generate %u raymarch %u blur %u", status,
			appliedQuality, patched ? "on" : "off", lastRan[kGenerate], lastRan[kRaymarch], lastRan[kBlurH] + lastRan[kBlurV]);
	}

	// ---- hooks ----
	struct ComputeShader_Dispatch  // BSComputeShader vtable slot 2
	{
		static void thunk(RE::BSComputeShader* a_this, std::uint32_t a_tech, std::uint32_t a_x, std::uint32_t a_y, std::uint32_t a_z)
		{
			g_dispatching = a_this;
			func(a_this, a_tech, a_x, a_y, a_z);
			g_dispatching = nullptr;
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	struct Renderer_DispatchCSShader  // Bottled CSShadersSupport::Renderer_DispatchCSShader, VL names only
	{
		static void thunk(RE::BSGraphics::Renderer* a_renderer, RE::BSGraphics::ComputeShader* a_shader, std::uint32_t a_x, std::uint32_t a_y, std::uint32_t a_z)
		{
			auto& self = Self();
			if (g_dispatching && g_dispatching->name && self.Active()) {
				const std::string_view name{ g_dispatching->name };
				for (int p = 0; p < kPassCount; ++p) {
					if (name != kNames[p])
						continue;
					auto* object = self.Get(static_cast<Pass>(p));
					if (!object)
						break;
					a_shader = object;
					SharedData::BindForCompute();  // replicas read SharedData b5 / FeatureData b6
					if (p == kBlurH || p == kBlurV)
						self.BlurSetup(p == kBlurH, a_x, a_y);
					++self.ran[p];
					break;
				}
			}
			func(a_renderer, a_shader, a_x, a_y, a_z);
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	struct Sky_UpdateColors  // Bottled WeatherExtensions::Sky_UpdateColors: BeginSkyUpdate / ApplyGodRaySettings / FinishSkyUpdate
	{
		static void thunk(RE::Sky* a_sky, float a_delta)
		{
			func(a_sky, a_delta);
			// Bottled Hooks.cpp Sky_UpdateColors order: VL begin, Sky Sync night colours + horizon dim, VL god-ray settings
			Self().BeginSkyUpdate();
			SkySync_OnSkyUpdateColors(a_sky);
			Self().ApplySkyUpdate();
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	// Bottled LinearLighting ImageSpaceColorManagement: the composite's VolumetricLightingColor (c0) is sRGB; convert it
	// for the linear scene while the shader renders, then restore it (the engine reuses the parameter block)
	template <int I>
	struct Composite_Render  // BSImagespaceShader vtable [3] slot 1
	{
		static void thunk(void* a_shader, RE::BSTriShape* a_shape, RE::ImageSpaceEffectParam* a_param)
		{
			auto* param = a_param ? skyrim_cast<RE::ImageSpaceShaderParam*>(a_param) : nullptr;
			const bool convert = Self().Active() && LinearLighting::Active() && param && param->pixelConstantGroup && param->pixelConstantGroupSize >= 3;
			float saved[3]{};
			if (convert) {
				std::copy_n(param->pixelConstantGroup, 3, saved);
				LinearLighting::ToWorking(param->pixelConstantGroup);
			}
			func(a_shader, a_shape, a_param);
			if (convert)
				std::copy_n(saved, 3, param->pixelConstantGroup);
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	void InstallHooks() override
	{
		if (!REL::Module::IsAE() || !REL::Module::IsAtLeast(SKSE::RUNTIME_SSE_1_7_99))
			throw std::runtime_error("needs AE 1.7.99+ (patch sites verified for 1.7.104 only)");
		const auto loop = REL::RelocationID(100309, 107023).address();
		VerifySite(skipCall, loop + 0x406, { 0xFF, 0x50, 0x10 }, 3);  // call [rax+10h]: BSComputeShader::Dispatch
		VerifySite(loopExit, loop + 0x4A9, { 0x0F, 0x82 }, 6);         // jb rel32: next depth slice
		REL::Relocation<std::uintptr_t> csVtbl{ RE::VTABLE_BSComputeShader[0] };
		ComputeShader_Dispatch::func = csVtbl.write_vfunc(0x2, ComputeShader_Dispatch::thunk);
		if (!hook::detour<Renderer_DispatchCSShader>(REL::RelocationID(75532, 77329)) || !hook::detour<Sky_UpdateColors>(REL::RelocationID(25686, 26233)))
			throw std::runtime_error("Renderer::DispatchCSShader / Sky::UpdateColors detour failed");
		REL::Relocation<std::uintptr_t> vl{ RE::VTABLE_BSImagespaceShaderISCompositeVolumetricLighting[3] };
		Composite_Render<0>::func = vl.write_vfunc(0x1, Composite_Render<0>::thunk);
		REL::Relocation<std::uintptr_t> vlf{ RE::VTABLE_BSImagespaceShaderISCompositeLensFlareVolumetricLighting[3] };
		Composite_Render<1>::func = vlf.write_vfunc(0x1, Composite_Render<1>::thunk);
		hooked = true;
		logger::info("[{}] hooks installed: BSComputeShader::Dispatch vfunc, Renderer::DispatchCSShader + Sky::UpdateColors detours, "
					 "2 composite Render vfuncs; raymarch loop sites base+{:#x} / base+{:#x} verified (patched only while the replica is ready)",
			Id(), skipCall.address - REL::Module::get().base(), loopExit.address - REL::Module::get().base());
	}

	// ---- per frame (Present) ----
	void FrameBoundary() override
	{
		if (!hooked)
			return;
		lastRan = std::exchange(ran, {});
		// hot reload / Recompile all: recompile replicas built for an older generation. Not one still compiling (state 1):
		// a second compile would race it on r.cs (review FX-3); it is redone at the first boundary after it finishes.
		for (auto& r : replicas)
			if (r.state != 0 && r.state != 1 && r.generation != ShaderCompiler::Generation())
				r.state = 0;
		SyncLocation(enabled);
		SetPatched(enabled && replicas[kRaymarch].state == 2);
		godRay.exponent = std::exp2(std::lerp(kMinLobeLog2, kMaxLobeLog2, (Current().shaftDefinition + 1.0f) * 0.5f));
		SharedData::SetFeatureData(kVLOffset, &godRay, sizeof(godRay));
		status = !enabled ? "off (vanilla god rays)" :
		         !*EnableFlag() ? "god rays off here" :
		         replicas[kRaymarch].state == 3 ? "replica failed (see log), vanilla kept" :
		         patched ? "running" : "compiling";
	}

	void FailedFrameBoundary() override
	{
		if (hooked) {
			SetPatched(false);
			SyncLocation(false);
		}
	}

private:
	bool Active() const { return enabled && !failed && hooked; }
	const Location& Current() const { return interior ? settings.interior : settings.exterior; }

	void DrawLocation(const char* a_label, Location& a_l)
	{
		ImGui::PushID(a_label);
		ImGui::SeparatorText(a_label);
		ImGui::Checkbox("Enabled", &a_l.enabled);
		static constexpr const char* kQuality[] = { "Low", "Medium", "High" };
		ImGui::SliderInt("Quality", &a_l.quality, 0, 2, kQuality[std::clamp(a_l.quality, 0, 2)]);
		ImGui::SliderFloat("God ray strength", &a_l.strength, 0.0f, kMaxGodRayStrength, "%.2fx");
		if (ImGui::IsItemHovered())
			ImGui::SetTooltip("Brightness of the rays looking at the sun or moon, relative to the weather's own volumetric lighting.");
		ImGui::SliderFloat("Sun focus", &a_l.sunFocus, 0.0f, 1.0f, "%.2f");
		if (ImGui::IsItemHovered())
			ImGui::SetTooltip("0 scales the whole scene evenly, 1 scales only the rays around the sun or moon.");
		ImGui::SliderFloat("Shaft definition", &a_l.shaftDefinition, -1.0f, 1.0f, "%.2f");
		if (ImGui::IsItemHovered())
			ImGui::SetTooltip("Positive: tighter shafts around the sun or moon. Negative: a wide glow.");
		ImGui::PopID();
	}

	static void VerifySite(PatchSite& a_site, std::uintptr_t a_addr, std::initializer_list<std::uint8_t> a_expect, std::size_t a_size)
	{
		const auto* bytes = reinterpret_cast<const std::uint8_t*>(a_addr);
		if (!std::equal(a_expect.begin(), a_expect.end(), bytes)) {
			logger::error("[VolumetricLighting] patch site base+{:#x}: found {:02X} {:02X} {:02X}, expected {:02X} {:02X}...; ABORTED", a_addr - REL::Module::get().base(),
				bytes[0], bytes[1], bytes[2], *a_expect.begin(), *(a_expect.begin() + 1));
			throw std::runtime_error("raymarch loop patch site does not match (another mod or runtime)");
		}
		a_site.address = a_addr;
		a_site.size = a_size;
		std::memcpy(a_site.original.data(), bytes, a_size);
	}

	void SetPatched(bool a_want)
	{
		if (a_want == patched)
			return;
		for (const auto* site : { &skipCall, &loopExit }) {
			std::array<std::uint8_t, 6> nops;
			nops.fill(0x90);
			REL::safe_write(site->address, a_want ? nops.data() : site->original.data(), site->size);
		}
		patched = a_want;
		logger::info("[{}] raymarch loop patch {}", Id(), a_want ? "applied (replica raymarches every slice in one dispatch)" : "reverted (vanilla per-slice dispatches)");
	}

	static bool* EnableFlag()
	{
		static auto* flag = reinterpret_cast<bool*>(REL::RelocationID(527940, 414913).address());  // bEnableVolumetricLighting
		return flag;
	}

	// Bottled SetupVL: the engine's enable flag + quality for the current location; vanilla values back when disabled
	void SyncLocation(bool a_on)
	{
		if (!originalRead) {
			originalRead = true;
			originalEnable = *EnableFlag();
			if (auto* prefs = RE::INIPrefSettingCollection::GetSingleton())
				if (auto* q = prefs->GetSetting("iVolumetricLightingQuality:Display"))
					originalQuality = std::clamp(q->data.i, 0, 2);
		}
		const auto* cell = RE::TES::GetSingleton() ? RE::TES::GetSingleton()->interiorCell : nullptr;
		interior = cell != nullptr;
		using F = RE::TESObjectCELL::Flag;
		const bool interiorSun = cell && cell->cellFlags.all(F::kIsInteriorCell, F::kShowSky, F::kUseSkyLighting) &&
		                         (static_cast<std::uint16_t>(cell->cellFlags.underlying()) & (1u << 15));  // CS InteriorSun kSunlightShadows
		const auto& l = Current();
		const bool enable = a_on ? l.enabled && (!interior || interiorSun) : originalEnable;
		const int  quality = a_on ? l.quality : originalQuality;
		if (enable == appliedEnable && quality == appliedQuality)
			return;
		*EnableFlag() = enable;
		if (quality != appliedQuality) {
			using GetDesc_t = void*();
			using SetQuality_t = void(void*, std::uint32_t);
			static REL::Relocation<GetDesc_t*>    getDesc{ REL::RelocationID(100297, 107014) };
			static REL::Relocation<SetQuality_t*> setQuality{ REL::RelocationID(100299, 107016) };
			setQuality(getDesc(), static_cast<std::uint32_t>(quality));
		}
		appliedEnable = enable;
		appliedQuality = quality;
		logger::info("[{}] {}: god rays {}, quality {}", Id(), interior ? "interior" : "exterior", enable ? "on" : "off", quality);
	}

	// Bottled BeginSkyUpdate, then (after Sky Sync) ApplyGodRaySettings + FinishSkyUpdate (without the weather-transition correction)
	void BeginSkyUpdate()
	{
		auto& rd = RE::BSVolumetricLightingRenderData::GetCurrentRenderData();
		if (hasWritten && std::memcmp(&rd, &written, sizeof(rd)) == 0)
			rd = engineData;  // the engine kept last update's values (ours): start from its own again
		else
			engineData = rd;
	}

	void ApplySkyUpdate()
	{
		auto& rd = RE::BSVolumetricLightingRenderData::GetCurrentRenderData();
		godRay.gain = 0.0f;
		if (Active()) {
			const auto& l = Current();
			const float uniform = std::lerp(l.strength, 1.0f, l.sunFocus);
			rd.intensity *= uniform;
			if (uniform > 1e-4f)
				godRay.gain = l.strength / uniform - 1.0f;
			if (l.shaftDefinition != 0.0f) {
				const float target = l.shaftDefinition > 0.0f ? kMaxForwardScattering : 0.0f;
				rd.phaseFunction.scattering = std::clamp(std::lerp(rd.phaseFunction.scattering, target, std::abs(l.shaftDefinition)), -kScatteringLimit, kScatteringLimit);
			}
		}
		written = rd;
		hasWritten = true;
	}

	// render thread: the replica object, compiled on first request (vanilla meanwhile)
	RE::BSGraphics::ComputeShader* Get(Pass a_pass)
	{
		auto& r = replicas[a_pass];
		if (r.state == 0) {
			r.state = 1;
			r.generation = ShaderCompiler::Generation();
			ShaderCompiler::Request req;
			req.file = std::filesystem::path("Data") / "Shaders" / (std::string(kNames[a_pass]) + ".hlsl");
			req.target = "cs_5_0";
			req.defines.emplace_back("CSHADER", "");  // Bottled compute class define
			ShaderCompiler::Enqueue([&r, req = std::move(req), name = kNames[a_pass]]() {
				ComPtr<ID3D11ComputeShader> cs;
				auto code = ShaderCompiler::Compile(req);
				if (code && SUCCEEDED(D3D::device->CreateComputeShader(code->GetBufferPointer(), code->GetBufferSize(), nullptr, &cs))) {
					r.cs = std::move(cs);
					r.state = 2;
					logger::info("[VolumetricLighting] {} replica ready", name);
				} else {
					r.state = 3;
					logger::error("[VolumetricLighting] {} replica failed to compile; vanilla kept", name);
				}
			});
			return nullptr;
		}
		if (r.state != 2 || (a_pass == kRaymarch && !patched))  // the replica raymarch needs the one-dispatch loop
			return nullptr;
		if (!r.object || r.object->shader != reinterpret_cast<REX::W32::ID3D11ComputeShader*>(r.cs.Get())) {
			if (r.object)
				retired.push_back(std::move(r.object));  // the engine may still hold the old pointer: never freed
			r.object = std::make_unique<RE::BSGraphics::ComputeShader>();  // Bottled CreateComputeShader: zeroed, shader only
			r.object->shader = reinterpret_cast<REX::W32::ID3D11ComputeShader*>(r.cs.Get());
		}
		return r.object.get();
	}

	// Bottled SetDimensionsCB + SetGroupCounts*: the replica blur works in 256-wide groups with a 12-texel apron
	void BlurSetup(bool a_horizontal, std::uint32_t& a_x, std::uint32_t& a_y)
	{
		auto* gs = RE::BSGraphics::State::GetSingleton();
		// shortcut: full screen size (no dynamic resolution handling, Bottled clamps to the dynamic render area)
		const std::int32_t w = std::max(1, gs ? static_cast<std::int32_t>(gs->screenWidth) : static_cast<std::int32_t>(D3D::width));
		const std::int32_t h = std::max(1, gs ? static_cast<std::int32_t>(gs->screenHeight) : static_cast<std::int32_t>(D3D::height));
		if (!vlData.Get())
			vlData.Create(D3D::device);
		vlData.Update(D3D::context, { w, h, w - 1, h - 1 });
		ID3D11Buffer* cb = vlData.Get();
		D3D::context->CSSetConstantBuffers(1, 1, &cb);
		constexpr std::int32_t span = kBlurGroupSize - kBlurWindow * 2;
		if (a_horizontal) {
			a_x = static_cast<std::uint32_t>((w + span - 1) / span);
			a_y = static_cast<std::uint32_t>(h);
		} else {
			a_x = static_cast<std::uint32_t>(w);
			a_y = static_cast<std::uint32_t>((h + span - 1) / span);
		}
	}

	std::array<Replica, kPassCount>                             replicas;
	std::vector<std::unique_ptr<RE::BSGraphics::ComputeShader>> retired;
	PostProcess::ConstantBuffer<VLData>                         vlData;
	std::array<std::uint32_t, kPassCount>                       ran{}, lastRan{};
	PatchSite                                                   skipCall, loopExit;
	RE::BSVolumetricLightingRenderData                          engineData{}, written{};
	GodRayData                                                  godRay{};
	const char*                                                 status = "waiting for the first frame";
	bool                                                        hooked = false, patched = false, hasWritten = false, interior = false;
	bool                                                        originalRead = false, originalEnable = true, appliedEnable = true;
	int                                                         originalQuality = 1, appliedQuality = -1;

	friend bool VolumetricLighting_ReplicasWanted();
};

static Feature::Registrar<VolumetricLightingFeature> reg;

bool VolumetricLighting_ReplicasWanted()
{
	return VolumetricLightingFeature::Self().Active();
}
