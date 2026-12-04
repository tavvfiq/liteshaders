// NVIDIA DLSS, Phase 1: DLAA (native-resolution DLSS) through NGX directly on the game's D3D11 device
// (docs/DLSS_FRAMEGEN_DESIGN.md; plan docs/superpowers/plans/2026-12-04-dlss-phase1.md Task 5).
//
// It does not hook the engine itself: ER Temporal AA owns the plumbing (engine jitter on, motion vectors rendered, the
// vanilla TAA resolve skipped) and calls this feature's resolver at its resolve site (TemporalHost.h). Off by default.
//   - NGX init is lazy (first frame the feature is enabled): nothing NVIDIA loads for people who never turn it on.
//     nvngx_dlss.dll comes from Data\Shaders\LiteShaders\NVIDIA (pinned copy, DECISIONS 78); NGX also searches the
//     Skyrim folder, so the loaded module path is logged and a foreign copy is warned about (spike REPORT.md).
//   - Availability is SuperSampling_Available, not the init result: init succeeds with no DLL reachable (spike).
//   - Inputs: colour = kMAIN (HDR, before bloom / tonemap), raw engine depth (+ DepthInverted under Reverse-Z;
//     R32G8X24 accepted, spike R7), motion vectors = kMOTION_VECTOR (UV deltas, scaled to pixels), jitter = the engine's
//     projection offset in pixels, negated as Bottled passes it to Streamline (Bottled Streamline.cpp:359).
//   - Output: an own texture in kMAIN's format (DLSS input and output must not alias), copied back to kMAIN.
//   - Any NGX error disables the feature with a readable reason (tools/test_dlss_math.py failure_status) and the
//     resolver is cleared, so ER TAA (if enabled) resolves again from the next frame.
// Rules (jitter, flags, recreate, sanitize) are pinned by tools/test_dlss_math.py.
#include "Features/DLSS.h"

#include "D3D.h"
#include "Feature.h"
#include "Features/ReverseZ.h"
#include "PerfOverlay.h"
#include "PostProcess.h"
#include "Reflex.h"
#include "TemporalHost.h"

#include <imgui.h>

#include "nvsdk_ngx.h"
#include "nvsdk_ngx_helpers.h"
#include "nvsdk_ngx_helpers_d3d.h"

namespace
{
	// ---- constants mirrored by tools/test_dlss_math.py ----
	constexpr const char* kProjectId = "8c4f2a6e-5d3b-4e71-9a0c-1f6b7d2e9a41";  // LiteShaders NGX project GUID (tools/nvspike)
	constexpr int         kPresets[] = { 0, 10, 11, 12, 13 };                      // Default, J, K, L, M
	constexpr const char* kPresetNames = "Default (K)\0J\0K (recommended)\0L\0M\0";

	unsigned CreateFlags(bool a_reverseZ)
	{
		unsigned flags = NVSDK_NGX_DLSS_Feature_Flags_IsHDR | NVSDK_NGX_DLSS_Feature_Flags_MVLowRes | NVSDK_NGX_DLSS_Feature_Flags_AutoExposure;
		return a_reverseZ ? flags | NVSDK_NGX_DLSS_Feature_Flags_DepthInverted : flags;
	}

	std::string FailureStatus(NVSDK_NGX_Result a_result)
	{
		if (!NVSDK_NGX_FAILED(a_result))
			return "ok";
		switch (static_cast<unsigned>(a_result) & 0xFFFFF) {
		case 1:  return "DLSS not supported on this GPU / driver";
		case 2:  return "graphics platform error (see log)";
		case 4:  return "DLSS DLL not found (Shaders/LiteShaders/NVIDIA/nvngx_dlss.dll)";
		case 5:  return "invalid parameter (see log)";
		case 7:  return "NGX not initialized";
		case 11: return "DLSS feature failed to initialize (see log)";
		case 12: return "NVIDIA driver too old for this DLSS version";
		case 13: return "out of GPU memory";
		default: return std::format("NGX error {:#010X}", static_cast<unsigned>(a_result));
		}
	}

	std::wstring ExeDir()
	{
		wchar_t exe[MAX_PATH]{};
		GetModuleFileNameW(nullptr, exe, MAX_PATH);
		std::wstring dir = exe;
		return dir.substr(0, dir.find_last_of(L"\\/"));
	}

	std::string Narrow(const std::wstring& a_w) { return std::filesystem::path(a_w).string(); }

	// the D3D11 state NGX's compute work may leave behind that D3D::StateBackup does not cover
	struct EncodeParams
	{
		std::uint32_t size[4];  // w, h, pad
	};
	struct DebugParams
	{
		float sizeView[4];  // w, h, view, unused
	};

	struct ComputeStateBackup
	{
		ComputeStateBackup() { D3D::context->CSGetShader(&cs, nullptr, nullptr), D3D::context->CSGetConstantBuffers(0, 8, cbs); }
		~ComputeStateBackup()
		{
			D3D::context->CSSetShader(cs, nullptr, 0);
			D3D::context->CSSetConstantBuffers(0, 8, cbs);
			if (cs)
				cs->Release();
			for (auto* cb : cbs)
				if (cb)
					cb->Release();
		}
		ComputeStateBackup(const ComputeStateBackup&) = delete;
		ComputeStateBackup& operator=(const ComputeStateBackup&) = delete;
		ID3D11ComputeShader* cs = nullptr;
		ID3D11Buffer*        cbs[8]{};
	};
}

class NvidiaDLSS final : public Feature
{
public:
	NvidiaDLSS() { enabled = false; }

	std::string_view Id() const override { return "DLSS"; }
	std::string_view DisplayName() const override { return "NVIDIA DLSS"; }

	// ---- settings (tools/test_dlss_math.py sanitize) ----
	struct Settings
	{
		int modelPreset = 0;  // NGX render preset hint for DLAA: 0 default (K in 310.x), 10 J, 11 K, 12 L, 13 M
		int reflex = 1;       // 0 off, 1 on, 2 on + boost (src/Reflex.cpp)
		int debugView = 0;    // 0 off, 1 motion vectors, 2 reactive mask
	} settings;

	void LoadSettings(const nlohmann::json& a_j) override
	{
		settings.modelPreset = a_j.value("modelPreset", settings.modelPreset);
		settings.reflex = a_j.value("reflex", settings.reflex);
		settings.debugView = a_j.value("debugView", settings.debugView);
	}

	void SaveSettings(nlohmann::json& a_j) const override
	{
		a_j["modelPreset"] = settings.modelPreset;
		a_j["reflex"] = settings.reflex;
		a_j["debugView"] = settings.debugView;
	}

	void Sanitize() override
	{
		if (std::ranges::find(kPresets, settings.modelPreset) == std::end(kPresets))
			settings.modelPreset = 0;
		if (settings.reflex < 0 || settings.reflex > 2)
			settings.reflex = 0;
		settings.debugView = std::clamp(settings.debugView, 0, 2);
	}

	void DrawSettings() override
	{
		ImGui::TextWrapped("NVIDIA's AI anti-aliasing (DLAA: DLSS at native resolution) in place of the temporal AA resolve. Uses the "
						   "ER Temporal AA plumbing (camera jitter, motion vectors) whether or not ER Temporal AA itself is on. "
						   "NVIDIA RTX GPUs only.");
		int index = static_cast<int>(std::ranges::find(kPresets, settings.modelPreset) - std::begin(kPresets));
		if (ImGui::Combo("Model preset", &index, kPresetNames))
			settings.modelPreset = kPresets[std::clamp(index, 0, 4)];
		if (ImGui::IsItemHovered())
			ImGui::SetTooltip("DLSS transformer model. K is NVIDIA's recommendation for DLAA; J is a little sharper with more "
							  "flicker; L / M are tuned for the low-resolution modes. Default lets the DLL choose (K).");
		ImGui::Combo("NVIDIA Reflex", &settings.reflex, "Off\0On\0On + boost\0");
		if (ImGui::IsItemHovered())
			ImGui::SetTooltip("Low latency: the CPU waits so frames do not queue up in front of the GPU. Boost also keeps GPU "
							  "clocks up (more power). Runs only while DLSS is on.");
		ImGui::Text("Reflex: %s", Reflex::Status());
		static constexpr const char* kGSync[] = { "unknown", "not available", "capable, not active", "active" };
		ImGui::Text("G-SYNC (NVIDIA driver report): %s", Reflex::UsesStreamline() ? "unknown (frame generation proxy)" : kGSync[std::clamp(Reflex::GSync() + 1, 0, 3)]);
		if (ImGui::IsItemHovered())
			ImGui::SetTooltip("What the driver reports for the game's window. Frame generation pacing (a later version) uses it; "
							  "a borderless window may read \"not active\" even on a G-SYNC display.");
		ImGui::Combo("Debug view", &settings.debugView, "Off\0Motion vectors\0Reactive mask\0");
		if (ImGui::IsItemHovered())
			ImGui::SetTooltip("Motion vectors: colour = direction, brightness = speed (50 px = full), black = still. Ghosting "
							  "where something moves but shows black means it has no motion vectors.\n"
							  "Reactive mask: white = DLSS uses only this frame there (particles, effects).");
		ImGui::Text("Status: %s", status.c_str());
		if (!dllPath.empty())
			ImGui::TextDisabled("%s", dllPath.c_str());
		Sanitize();
	}

	void DrawOverlayStats() override { ImGui::Text("DLSS: %s, Reflex %s", status.c_str(), Reflex::Status()); }

	// vendor check only: NGX itself starts the first frame the feature is enabled
	void SetupResources() override
	{
		ComPtr<IDXGIDevice>  dxgi;
		ComPtr<IDXGIAdapter> adapter;
		DXGI_ADAPTER_DESC    desc{};
		if (FAILED(D3D::device->QueryInterface(IID_PPV_ARGS(&dxgi))) || FAILED(dxgi->GetAdapter(&adapter)) || FAILED(adapter->GetDesc(&desc)))
			throw std::runtime_error("cannot read the GPU adapter");
		if (desc.VendorId != 0x10DE)
			throw std::runtime_error(std::format("not an NVIDIA GPU (vendor {:#06x})", desc.VendorId));
		logger::info("[{}] NVIDIA adapter: {}", Id(), Narrow(desc.Description));
	}

	void OnResize() override { ReleaseFeature(); }
	void ResetHistory() override { resetPending = true; }

	void FrameBoundary() override
	{
		if (enabled && !ngxReady && !ngxTried)
			InitNGX();  // may Fail()
		const bool plumbing = TemporalHost::Available();
		const bool on = enabled && !failed && ngxReady && plumbing;
		TemporalHost::SetResolver(on ? &ResolveThunk : nullptr);
		if (enabled && !failed && ngxReady && !plumbing)
			status = "waiting: " + TemporalHost::WhyUnavailable();  // no silent "ready" without jitter / resolve site
		if (on)
			Reflex::Init(D3D::device, D3D::swapChain);  // once
		Reflex::Request(Reflex::kDLSS, on ? settings.reflex : 0);
		if (!on && handle)
			ReleaseFeature();  // turned off: free the DLSS feature's VRAM, keep NGX loaded
		if (!on && !failed)
			status = enabled ? status : "off";
	}

	void FailedFrameBoundary() override
	{
		TemporalHost::SetResolver(nullptr);
		Reflex::Request(Reflex::kDLSS, 0);
		if (handle)
			ReleaseFeature();
	}

	// ---- resolver (called by ER TAA at its resolve site) ----
	static bool ResolveThunk(const TemporalHost::Inputs& a_in);
	bool        Resolve(const TemporalHost::Inputs& a_in);

	std::vector<std::string> DebugLines() const
	{
		return { std::format("  DLSS enabled {} failed {} ({}) ngx {} feature {} {}x{} flags {:#x} preset {}", enabled, failed, failReason, ngxReady,
					 handle != nullptr, key.width, key.height, key.flags, key.preset),
			std::format("  status: {}; evaluates {} (resets {}); dll {}", status, evaluates, resets, dllPath.empty() ? "(not loaded)" : dllPath),
			std::format("  resolver active {}", TemporalHost::ResolverActive()) };
	}

private:
	struct Key
	{
		std::uint32_t width = 0, height = 0;
		unsigned      flags = 0;
		int           preset = -1;
		auto          operator<=>(const Key&) const = default;
	};

	void InitNGX()
	{
		ngxTried = true;
		nvDir = ExeDir() + L"\\Data\\Shaders\\LiteShaders\\NVIDIA";
		const auto              logDir = SKSE::log::log_directory();
		const std::wstring      appData = logDir ? logDir->wstring() : ExeDir();
		const wchar_t*          paths[1]{ nvDir.c_str() };
		NVSDK_NGX_FeatureCommonInfo info{};
		info.PathListInfo.Path = paths;
		info.PathListInfo.Length = 1;
		auto r = NVSDK_NGX_D3D11_Init_with_ProjectID(kProjectId, NVSDK_NGX_ENGINE_TYPE_CUSTOM, "LiteShaders", appData.c_str(), D3D::device, &info);
		if (NVSDK_NGX_FAILED(r))
			return Fail("NGX init: " + FailureStatus(r));
		r = NVSDK_NGX_D3D11_GetCapabilityParameters(&params);
		if (NVSDK_NGX_FAILED(r) || !params)
			return Fail("NGX capability parameters: " + FailureStatus(r));
		int          available = 0, needsDriver = 0, initResult = 0;
		unsigned int minMajor = 0, minMinor = 0;
		params->Get(NVSDK_NGX_Parameter_SuperSampling_Available, &available);
		params->Get(NVSDK_NGX_Parameter_SuperSampling_NeedsUpdatedDriver, &needsDriver);
		params->Get(NVSDK_NGX_Parameter_SuperSampling_MinDriverVersionMajor, &minMajor);
		params->Get(NVSDK_NGX_Parameter_SuperSampling_MinDriverVersionMinor, &minMinor);
		params->Get(NVSDK_NGX_Parameter_SuperSampling_FeatureInitResult, &initResult);
		if (needsDriver)
			return Fail(std::format("NVIDIA driver too old for DLSS (needs {}.{} or newer)", minMajor, minMinor));
		if (!available)
			return Fail("DLSS unavailable: " + FailureStatus(static_cast<NVSDK_NGX_Result>(initResult)));
		encodeCS = PostProcess::CompileCS("DLSS\\DLSSEncodeCS.hlsl");  // CompileCS prefixes Data\Shaders\LiteShaders
		debugPS = PostProcess::CompilePS("DLSS\\DLSSDebug.hlsl");
		if (!encodeCS || !debugPS)
			return Fail("DLSS shaders failed to compile, see the log");
		encodeCB.Create(D3D::device);
		debugCB.Create(D3D::device);
		ngxReady = true;
		status = "ready";
		logger::info("[{}] NGX ready (DLL folder {}, app data {})", Id(), Narrow(nvDir), Narrow(appData));
	}

	void ReleaseFeature()
	{
		if (handle)
			NVSDK_NGX_D3D11_ReleaseFeature(handle);
		handle = nullptr;
		output = nullptr;
		reactive = {};
		key = {};
	}

	// after the first create: which nvngx_dlss.dll NGX actually loaded (it also searches the Skyrim folder)
	void LogLoadedDLL()
	{
		wchar_t file[MAX_PATH]{};
		if (HMODULE m = GetModuleHandleW(L"nvngx_dlss.dll"); m && GetModuleFileNameW(m, file, MAX_PATH)) {
			const std::wstring path = file;
			dllPath = Narrow(path);
			const bool ours = path.size() > nvDir.size() && _wcsnicmp(path.c_str(), nvDir.c_str(), nvDir.size()) == 0;
			if (ours)
				logger::info("[{}] loaded {}", Id(), dllPath);
			else
				logger::warn("[{}] loaded {} instead of LiteShaders' copy in {} (another mod's nvngx_dlss.dll?)", Id(), dllPath, Narrow(nvDir));
		}
	}

	bool Recreate(const Key& a_key, ID3D11Texture2D* a_color)
	{
		ReleaseFeature();
		D3D11_TEXTURE2D_DESC d{};
		a_color->GetDesc(&d);
		D3D11_TEXTURE2D_DESC o{ d.Width, d.Height, 1, 1, d.Format, { 1, 0 }, D3D11_USAGE_DEFAULT,
			D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS, 0, 0 };
		if (FAILED(D3D::device->CreateTexture2D(&o, nullptr, &output))) {
			Fail(std::format("output texture {}x{} format {} (UAV) could not be created", d.Width, d.Height, static_cast<int>(d.Format)));
			return false;
		}
		D3D11_TEXTURE2D_DESC m{ d.Width, d.Height, 1, 1, DXGI_FORMAT_R8_UNORM, { 1, 0 }, D3D11_USAGE_DEFAULT,
			D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS, 0, 0 };
		if (FAILED(D3D::device->CreateTexture2D(&m, nullptr, &reactive.tex)) || FAILED(D3D::device->CreateShaderResourceView(reactive.tex.Get(), nullptr, &reactive.srv)) ||
			FAILED(D3D::device->CreateUnorderedAccessView(reactive.tex.Get(), nullptr, &reactive.uav))) {
			Fail("reactive mask texture could not be created");
			return false;
		}
		params->Set(NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_DLAA, static_cast<unsigned int>(a_key.preset));
		NVSDK_NGX_DLSS_Create_Params cp{};
		cp.Feature.InWidth = cp.Feature.InTargetWidth = a_key.width;
		cp.Feature.InHeight = cp.Feature.InTargetHeight = a_key.height;
		cp.Feature.InPerfQualityValue = NVSDK_NGX_PerfQuality_Value_DLAA;
		cp.InFeatureCreateFlags = static_cast<int>(a_key.flags);
		const auto r = NGX_D3D11_CREATE_DLSS_EXT(D3D::context, &handle, params, &cp);
		if (NVSDK_NGX_FAILED(r)) {
			handle = nullptr;
			Fail("DLAA create: " + FailureStatus(r));
			return false;
		}
		key = a_key;
		logger::info("[{}] DLAA {}x{} format {} flags {:#x} preset {}", Id(), a_key.width, a_key.height, static_cast<int>(d.Format), a_key.flags, a_key.preset);
		if (dllPath.empty())
			LogLoadedDLL();
		return true;
	}

	NVSDK_NGX_Parameter* params = nullptr;
	NVSDK_NGX_Handle*    handle = nullptr;
	ComPtr<ID3D11Texture2D> output;
	struct
	{
		ComPtr<ID3D11Texture2D>           tex;
		ComPtr<ID3D11ShaderResourceView>  srv;
		ComPtr<ID3D11UnorderedAccessView> uav;
	} reactive;
	ComPtr<ID3D11ComputeShader>              encodeCS;
	ComPtr<ID3D11PixelShader>                debugPS;
	PostProcess::ConstantBuffer<EncodeParams> encodeCB;
	PostProcess::ConstantBuffer<DebugParams>  debugCB;

public:
	// reactive mask from the engine TAA mask (DLSSEncodeCS); false = no mask this frame
	bool EncodeReactive(ID3D11ShaderResourceView* a_taaMask, std::uint32_t a_w, std::uint32_t a_h)
	{
		if (!a_taaMask || !reactive.uav || !encodeCS)
			return false;
		auto* c = D3D::context;
		encodeCB.Update(c, { { a_w, a_h, 0, 0 } });
		ID3D11Buffer* cb = encodeCB.Get();
		ID3D11UnorderedAccessView* uav = reactive.uav.Get();
		c->CSSetShader(encodeCS.Get(), nullptr, 0);
		c->CSSetConstantBuffers(0, 1, &cb);
		c->CSSetShaderResources(0, 1, &a_taaMask);
		c->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);
		c->Dispatch((a_w + 7) / 8, (a_h + 7) / 8, 1);
		ID3D11ShaderResourceView*  noSrv = nullptr;
		ID3D11UnorderedAccessView* noUav = nullptr;
		c->CSSetShaderResources(0, 1, &noSrv);
		c->CSSetUnorderedAccessViews(0, 1, &noUav, nullptr);
		return true;
	}

	// debug view over kMAIN (before bloom / tonemap)
	void DrawDebug(ID3D11RenderTargetView* a_main, ID3D11ShaderResourceView* a_motion, std::uint32_t a_w, std::uint32_t a_h)
	{
		if (!settings.debugView || !a_main || !debugPS)
			return;
		auto* c = D3D::context;
		debugCB.Update(c, { { static_cast<float>(a_w), static_cast<float>(a_h), static_cast<float>(settings.debugView), 0.0f } });
		ID3D11Buffer*             cb = debugCB.Get();
		ID3D11ShaderResourceView* srvs[2] = { a_motion, reactive.srv.Get() };
		c->PSSetConstantBuffers(0, 1, &cb);
		c->PSSetShaderResources(0, 2, srvs);
		PostProcess::DrawFullscreen(debugPS.Get(), a_main, a_w, a_h);
		c->OMSetRenderTargets(0, nullptr, nullptr);
		ID3D11ShaderResourceView* none[2]{};
		c->PSSetShaderResources(0, 2, none);
	}

private:
	Key                  key;
	std::wstring         nvDir;
	std::string          dllPath;
	std::string          status = "off";
	bool                 ngxReady = false;
	bool                 ngxTried = false;
	bool                 resetPending = false;
	std::uint64_t        evaluates = 0, resets = 0;
};

static Feature::Registrar<NvidiaDLSS> reg;

namespace
{
	NvidiaDLSS& Self() { return Feature::Registrar<NvidiaDLSS>::instance; }
}

bool NvidiaDLSS::ResolveThunk(const TemporalHost::Inputs& a_in)
{
	auto& self = Self();
	try {
		return self.enabled && !self.failed && self.Resolve(a_in);
	} catch (const std::exception& e) {
		self.Fail(std::format("resolve threw: {}", e.what()));
		return false;
	}
}

bool NvidiaDLSS::Resolve(const TemporalHost::Inputs& a_in)
{
	if (!ngxReady || !a_in.color || !a_in.motion || !a_in.depth)
		return false;
	const Key want{ a_in.width, a_in.height, CreateFlags(ReverseZ::Active()), settings.modelPreset };
	bool      reset = a_in.reset || resetPending;

	// backups first: NGX binds state while creating the feature too (0.29.0 review)
	PerfOverlay::Scope scope("Post", Id());
	D3D::StateBackup   backup;
	ComputeStateBackup compute;
	auto*              c = D3D::context;
	c->OMSetRenderTargets(0, nullptr, nullptr);  // kMAIN / depth may still be bound for output
	if (!handle || want != key) {
		if (!Recreate(want, a_in.color))
			return false;
		reset = true;
	}

	NVSDK_NGX_D3D11_DLSS_Eval_Params ev{};
	ev.Feature.pInColor = a_in.color;
	ev.Feature.pInOutput = output.Get();
	ev.pInDepth = a_in.depth;
	ev.pInMotionVectors = a_in.motion;
	ev.InJitterOffsetX = -a_in.jitterX;  // Bottled hands Streamline -jitter (Streamline.cpp:359); NGX takes the same convention
	ev.InJitterOffsetY = -a_in.jitterY;
	ev.InRenderSubrectDimensions = { a_in.width, a_in.height };
	ev.InReset = reset ? 1 : 0;
	ev.InMVScaleX = static_cast<float>(a_in.width);  // engine MVs are UV deltas; NGX wants render pixels
	ev.InMVScaleY = static_cast<float>(a_in.height);
	ev.InPreExposure = 1.0f;
	ev.InExposureScale = 1.0f;
	const auto mask = D3D::GetTarget(RE::RENDER_TARGETS::kTEMPORAL_AA_MASK);
	if (EncodeReactive(mask.srv, a_in.width, a_in.height))
		ev.pInBiasCurrentColorMask = reactive.tex.Get();
	const auto r = NGX_D3D11_EVALUATE_DLSS_EXT(c, handle, params, &ev);
	if (NVSDK_NGX_FAILED(r)) {
		ReleaseFeature();
		TemporalHost::SetResolver(nullptr);
		Fail("DLAA evaluate: " + FailureStatus(r));
		return false;
	}
	c->CopySubresourceRegion(a_in.color, 0, 0, 0, 0, output.Get(), 0, nullptr);
	DrawDebug(D3D::GetTarget(RE::RENDER_TARGETS::kMAIN).rtv, D3D::GetTarget(RE::RENDER_TARGETS::kMOTION_VECTOR).srv, a_in.width, a_in.height);
	resetPending = false;
	++evaluates;
	resets += reset ? 1 : 0;
	status = std::format("DLAA {}x{}{}", key.width, key.height, reset ? " (history reset)" : "");
	return true;
}

std::vector<std::string> NvDLSS::DebugLines()
{
	return Self().DebugLines();
}
