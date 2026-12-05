// NVIDIA Frame Generation, Phase 3: DLSS-G through Streamline on a D3D12 proxy swap chain
// (docs/DLSS_FRAMEGEN_DESIGN.md Phase 3 + update; plan docs/superpowers/plans/2026-12-05-dlss-phase3-framegen.md Task 4).
//
// Startup switch, off by default. Frame generation needs D3D12, so the decision is made before the game creates its
// device: when the feature is enabled in the saved settings, InstallStartupHook (SKSEPluginLoad) loads Streamline and
// patches the game's import of D3D11CreateDeviceAndSwapChain. The hook hands the game FrameGen::Proxy's D3D11 device and
// proxy swap chain when the window is windowed, the adapter is NVIDIA and DLSS-G is supported there; otherwise (or when
// the proxy fails) it calls the original with the original arguments, so the game always gets a working D3D11 chain.
// Hooks.cpp then detours Present / ResizeBuffers on whatever D3D::swapChain is, so the proxy carries every existing
// per-frame hook. Turning the feature on or off in the menu applies at the next game start.
//
// Per frame (Task 5): at MenuManager::DrawInterfaceStart (before the HUD; ER TAA calls the TemporalHost callback when
// its plumbing resolved the frame) the backbuffer is copied as the hudless colour, kMOTION_VECTOR copied, the raw engine
// depth converted to R32F (FGDepthCS) - all into D3D11 textures shared with D3D12 - and the camera constants set. At
// Present, FrameBoundary picks the DLSS-G mode (tools/test_framegen_math.py fg_state / dlssg_options / free_on_transition)
// and the proxy's present hook tags the three inputs and applies the VSync rule (sync_interval) before DLSS-G presents.
#include "Features/FrameGeneration.h"

#include "D3D.h"
#include "Feature.h"
#include "FrameGen/DLSSG.h"
#include "FrameGen/Proxy.h"
#include "FrameGen/Streamline.h"
#include "Features/ReverseZ.h"
#include "PerfOverlay.h"
#include "PostProcess.h"
#include "Reflex.h"
#include "SharedData.h"
#include "TemporalHost.h"

#include <imgui.h>

namespace
{
	// settings index -> name (tools/test_framegen_math.py MODES)
	constexpr const char* kModeNames = "Off\0" "2x\0" "3x\0" "4x\0" "Dynamic\0";
	constexpr const char* kModeLabel[] = { "Off", "2x", "3x", "4x", "Dynamic" };

	// ---- rules mirrored by tools/test_framegen_math.py ----
	enum class FgState
	{
		kOff,
		kFailed,
		kSuspended,
		kNeedsTaa,
		kRunning
	};
	constexpr const char* kStateText[] = { "off", "failed", "suspended (menu / loading)", "needs ER Temporal AA or DLSS (motion vectors)", "running" };

	// tools/test_framegen_math.py fg_state
	FgState State(int a_mode, bool a_proxy, bool a_plumbing, bool a_paused, bool a_loading, bool a_failed)
	{
		if (a_mode == 0 || !a_proxy)
			return FgState::kOff;
		if (a_failed)
			return FgState::kFailed;
		if (a_paused || a_loading)
			return FgState::kSuspended;
		return a_plumbing ? FgState::kRunning : FgState::kNeedsTaa;
	}

	// tools/test_framegen_math.py free_on_transition
	bool FreeOnTransition(int a_prev, int a_next) { return a_prev != 0 && a_next == 0; }

	// Streamline's Reflex limiter caps the SHOWN rate while DLSS-G runs, 16/15 above the set rate. Measured 2026-12-05 on
	// 144 Hz 2x (PresentMon + frame tokens): 27778 us -> 38.4 shown / 19.2 real, 13889 us -> 77 shown. Up to 0.31.1 the
	// cap was refresh / multiplier, read as a real-frame cap, which held shown frames near half the refresh at 2x.
	constexpr double kReflexOvershoot = 16.0 / 15.0;

	// tools/test_framegen_math.py frame_limit_us: shown frames capped at refresh / divisor; Dynamic and off uncapped.
	// Divisor 2 shows frames at half the refresh: under fixed-refresh VSync each stays exactly 2 refreshes instead of a
	// 1 / 2 / 3-refresh mix when the game cannot reach the full rate.
	std::uint32_t FrameLimitUs(int a_refreshHz, int a_mode, int a_divisor = 1)
	{
		if (a_mode < 1 || a_mode > 3 || a_refreshHz <= 0)
			return 0;
		const double shown = static_cast<double>(a_refreshHz) / std::clamp(a_divisor, 1, 4);
		return static_cast<std::uint32_t>(std::lround(1e6 / shown * kReflexOvershoot));
	}

	// tools/test_framegen_math.py vram_warning: (warned, log now); clears below budget * (1 - margin), logs on the rising edge
	std::pair<bool, bool> VramWarning(bool a_warned, double a_usage, double a_budget, double a_margin = 0.05)
	{
		if (a_budget <= 0.0)
			return { false, false };
		if (a_usage > a_budget)
			return { true, !a_warned };
		return { a_warned && a_usage >= a_budget * (1.0 - a_margin), false };
	}

	// the refresh rate of the monitor the game window is on (0 = unknown)
	int RefreshHz(HWND a_window)
	{
		MONITORINFOEXW mi{};
		mi.cbSize = sizeof(mi);
		DEVMODEW dm{};
		dm.dmSize = sizeof(dm);
		if (!a_window || !GetMonitorInfoW(MonitorFromWindow(a_window, MONITOR_DEFAULTTONEAREST), &mi) ||
			!EnumDisplaySettingsW(mi.szDevice, ENUM_CURRENT_SETTINGS, &dm) || dm.dmDisplayFrequency <= 1)
			return 0;
		return static_cast<int>(dm.dmDisplayFrequency);
	}

	// FGDepthCS constants
	struct DepthParams
	{
		std::uint32_t size[4];  // w, h, pad
	};

	// row-major 4x4 transpose (engine PerFrame matrices -> Streamline's row-vector convention, Bottled .Transpose())
	void Transpose(const float* a_in, float* a_out)
	{
		for (int r = 0; r < 4; ++r)
			for (int c = 0; c < 4; ++c)
				a_out[c * 4 + r] = a_in[r * 4 + c];
	}

	using CreateFn = HRESULT(WINAPI*)(IDXGIAdapter*, D3D_DRIVER_TYPE, HMODULE, UINT, const D3D_FEATURE_LEVEL*, UINT, UINT,
		const DXGI_SWAP_CHAIN_DESC*, IDXGISwapChain**, ID3D11Device**, D3D_FEATURE_LEVEL*, ID3D11DeviceContext**);

	CreateFn    g_original = nullptr;
	bool        g_enabledAtStartup = false;
	std::string g_startup = "not installed";  // menu / fg: what happened at startup
	std::string g_originalModule;

	std::string ModuleOf(const void* a_addr)
	{
		HMODULE m = nullptr;
		wchar_t path[MAX_PATH]{};
		if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
				static_cast<LPCWSTR>(a_addr), &m) ||
			!GetModuleFileNameW(m, path, MAX_PATH))
			return "unknown module";
		return std::filesystem::path(path).string();
	}

	std::wstring NvidiaDir()
	{
		wchar_t exe[MAX_PATH]{};
		GetModuleFileNameW(nullptr, exe, MAX_PATH);
		return (std::filesystem::path(exe).parent_path() / L"Data" / L"Shaders" / L"LiteShaders" / L"NVIDIA").wstring();
	}

	void LogLine(int a_level, const char* a_text)
	{
		if (a_level >= 2)
			logger::error("[FrameGeneration] {}", a_text);
		else if (a_level == 1)
			logger::warn("[FrameGeneration] {}", a_text);
		else
			logger::info("[FrameGeneration] {}", a_text);
	}

	HRESULT CallOriginal(IDXGIAdapter* a, D3D_DRIVER_TYPE b, HMODULE c, UINT d, const D3D_FEATURE_LEVEL* e, UINT f, UINT g,
		const DXGI_SWAP_CHAIN_DESC* h, IDXGISwapChain** i, ID3D11Device** j, D3D_FEATURE_LEVEL* k, ID3D11DeviceContext** l)
	{
		return g_original(a, b, c, d, e, f, g, h, i, j, k, l);
	}

	// why the proxy cannot run on this adapter / window, or "" when it can
	std::string Unsupported(IDXGIAdapter* a_adapter, const DXGI_SWAP_CHAIN_DESC* a_desc)
	{
		if (!a_desc || !a_desc->Windowed)
			return "exclusive fullscreen (frame generation needs a borderless or windowed game)";
		ComPtr<IDXGIAdapter> adapter = a_adapter;
		if (!adapter) {  // the game's default adapter: DXGI's first
			ComPtr<IDXGIFactory1> f;
			if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&f))) || FAILED(f->EnumAdapters(0, &adapter)))
				return "no DXGI adapter";
		}
		DXGI_ADAPTER_DESC ad{};
		adapter->GetDesc(&ad);
		if (ad.VendorId != 0x10DE)
			return std::format("not an NVIDIA GPU (vendor {:#06x})", ad.VendorId);
		if (!FrameGen::SL::DLSSGSupported(ad.AdapterLuid))
			return "DLSS Frame Generation not supported on this GPU / driver (RTX 40 series or newer)";
		return {};
	}

	// the game's D3D11CreateDeviceAndSwapChain import (SKSE::PatchIAT)
	HRESULT WINAPI HookCreateDeviceAndSwapChain(IDXGIAdapter* a_adapter, D3D_DRIVER_TYPE a_driver, HMODULE a_software, UINT a_flags,
		const D3D_FEATURE_LEVEL* a_levels, UINT a_levelCount, UINT a_sdk, const DXGI_SWAP_CHAIN_DESC* a_desc, IDXGISwapChain** a_chain,
		ID3D11Device** a_device, D3D_FEATURE_LEVEL* a_level, ID3D11DeviceContext** a_context)
	{
		std::string why = Unsupported(a_adapter, a_desc);
		if (why.empty() && (!a_chain || !a_device || !a_context))
			why = "the game did not ask for a swap chain + device + context";
		if (!why.empty()) {
			g_startup = "not active: " + why;
			logger::warn("[FrameGeneration] {}; plain D3D11 swap chain", why);
			return CallOriginal(a_adapter, a_driver, a_software, a_flags, a_levels, a_levelCount, a_sdk, a_desc, a_chain, a_device, a_level, a_context);
		}

		FrameGen::Proxy::Desc d{};
		d.adapter = a_adapter;
		d.driverType = a_driver;
		d.flags = a_flags;
		d.sdkVersion = a_sdk;
		d.swapChain = *a_desc;
		const HRESULT hr = FrameGen::Proxy::Create(d, a_chain, a_device, a_level, a_context);
		if (SUCCEEDED(hr)) {
			g_startup = "proxy active";
			return hr;
		}
		g_startup = "not active: " + FrameGen::Proxy::LastError();
		logger::error("[FrameGeneration] proxy failed ({}); plain D3D11 swap chain", FrameGen::Proxy::LastError());
		return CallOriginal(a_adapter, a_driver, a_software, a_flags, a_levels, a_levelCount, a_sdk, a_desc, a_chain, a_device, a_level, a_context);
	}
}

class FrameGeneration final : public Feature
{
public:
	FrameGeneration() { enabled = false; }

	std::string_view Id() const override { return "FrameGeneration"; }
	std::string_view DisplayName() const override { return "NVIDIA Frame Generation"; }

	// ---- settings (tools/test_framegen_math.py MODES) ----
	struct Settings
	{
		int mode = 1;           // 0 off, 1 2x, 2 3x, 3 4x, 4 dynamic
		int outputDivisor = 1;  // shown frames capped at refresh / this (1 full, 2 half, 3 third, 4 quarter)
	} settings;

	void LoadSettings(const nlohmann::json& a_j) override
	{
		settings.mode = a_j.value("mode", settings.mode);
		settings.outputDivisor = a_j.value("outputDivisor", settings.outputDivisor);
	}
	void SaveSettings(nlohmann::json& a_j) const override
	{
		a_j["mode"] = settings.mode;
		a_j["outputDivisor"] = settings.outputDivisor;
	}
	void Sanitize() override
	{
		settings.mode = std::clamp(settings.mode, 0, 4);
		settings.outputDivisor = std::clamp(settings.outputDivisor, 1, 4);
	}

	void DrawSettings() override
	{
		ImGui::TextWrapped("NVIDIA DLSS Frame Generation: the GPU draws extra frames between the game's own. RTX 40 series or "
						   "newer, borderless / windowed only. Turning it on or off applies at the next game start (the game's "
						   "swap chain is replaced while it starts). Needs ER Temporal AA or NVIDIA DLSS for motion vectors.");
		DrawModeCombo();
		ImGui::Text("Startup: %s", StartupText().c_str());
		if (FrameGen::Proxy::Active()) {
			ImGui::Text("State: %s", failed ? failReason.c_str() : kStateText[static_cast<int>(state)]);
			if (state == FgState::kRunning)
				ImGui::Text("Frames shown per game frame: %d", caps.presented);
			else if (state == FgState::kNeedsTaa)
				ImGui::Text("Inputs not captured: %s", captureMiss);
			ImGui::Text("Memory: DLSS-G ~%.0f MB (NVIDIA estimate), proxy %.0f MB", estimateMB, FrameGen::Proxy::BytesCreated() / 1048576.0);
			if (vramWarned)
				ImGui::TextColored({ 1.0f, 0.6f, 0.2f, 1.0f }, "VRAM over budget: stutter likely. Lower texture sizes or the frame generation mode.");
			ImGui::Text("VSync: %s", !caps.valid ? "unknown" : caps.vsyncOk ? "on while frame generation runs (DLSS-G paces it)" : "the game's setting");
		}
		if (GetModuleHandleW(L"SSEDisplayTweaks.dll"))
			ImGui::TextWrapped("SSE Display Tweaks is loaded: set its EnableVSync and FramerateLimit off while frame generation "
							   "runs (LiteShaders limits the frame rate through Reflex).");
		Sanitize();
	}

	void DrawOverlayStats() override
	{
		if (!FrameGen::Proxy::Active())
			ImGui::Text("Frame generation: %s", StartupText().c_str());
		else
		{
			ImGui::Text("Frame generation: %s, %s, x%d", kModeLabel[settings.mode], kStateText[static_cast<int>(state)], caps.presented);
			ImGui::Text("FG VRAM ~%.0f MB (estimate), proxy %.0f MB%s", estimateMB, FrameGen::Proxy::BytesCreated() / 1048576.0,
				vramWarned ? ", OVER BUDGET" : "");
		}
	}

	std::string StartupText() const
	{
		if (enabled != g_enabledAtStartup)
			return enabled ? "restart to apply (proxy starts with the game)" : "restart to apply (proxy stays until then)";
		return g_startup;
	}

	// proxy only: shader, constant buffer, the two per-frame callbacks
	void SetupResources() override
	{
		if (!FrameGen::Proxy::Active())
			return;
		depthCS = PostProcess::CompileCS("FrameGen\\FGDepthCS.hlsl");  // CompileCS prefixes Data\Shaders\LiteShaders
		if (!depthCS)
			throw std::runtime_error("FGDepthCS.hlsl failed to compile");
		depthCB.Create(D3D::device);
		Reflex::Init(D3D::device, D3D::swapChain);  // Streamline backend: frame tokens start with the next frame
		FrameGen::Proxy::SetPresentHook([](ID3D12GraphicsCommandList* a_list, UINT& a_sync) { Feature::Registrar<FrameGeneration>::instance.OnPresent(a_list, a_sync); });
		TemporalHost::SetInterfaceStart([] { Feature::Registrar<FrameGeneration>::instance.CaptureInputs(); });
		caps = FrameGen::DLSSG::Query(false);
	}

	void OnResize() override
	{
		DropInputs();
		refreshHz = -1;          // the window may have moved to another monitor
		estimatePending = true;  // DLSS-G memory scales with the size
	}

	// Present, before the proxy presents: choose the DLSS-G mode for this frame
	void FrameBoundary() override
	{
		if (!FrameGen::Proxy::Active())
			return;
		const int mode = enabled ? settings.mode : 0;
		auto*     ui = RE::UI::GetSingleton();
		const bool paused = ui && ui->GameIsPaused();
		const bool loading = ui && ui->IsMenuOpen(RE::LoadingMenu::MENU_NAME);
		state = State(mode, true, captured, paused, loading, failed);
		if (FreeOnTransition(prevMode, mode))
			FrameGen::DLSSG::Free();  // the user turned it off: give the memory back (menus keep it, eRetainResourcesWhenOff)
		if (mode != prevMode)
			estimatePending = true;  // enable / mode change
		prevMode = mode;
		if (width && height)
			FrameGen::DLSSG::SetOptions(state == FgState::kRunning ? mode : 0, 0.0f, width, height);
		// DLSS-G needs Reflex on; shown frames capped at refresh / Output pace (Dynamic: the driver paces, no cap)
		const bool generating = state == FgState::kRunning;
		if (refreshHz < 0) {
			DXGI_SWAP_CHAIN_DESC d{};
			refreshHz = D3D::swapChain && SUCCEEDED(D3D::swapChain->GetDesc(&d)) ? RefreshHz(d.OutputWindow) : 0;
			logger::info("[{}] display refresh {} Hz", Id(), refreshHz);
		}
		// Reflex stays on while a mode is chosen (menus included): the first frame after a menu must already carry Reflex
		Reflex::Request(Reflex::kFrameGen, mode && !failed ? 1 : 0);
		Reflex::SetFrameLimitUs(FrameLimitUs(refreshHz, generating ? mode : 0, settings.outputDivisor));

		CheckVram();
		if (state == FgState::kRunning) {
			if (estimatePending)
				RefreshEstimate();  // the options just applied are the running ones
			caps = FrameGen::DLSSG::Query(false);
			badFrames = caps.valid && caps.status ? badFrames + 1 : 0;
			if (badFrames >= kBadStatusFrames) {
				const std::string why = std::format("DLSS Frame Generation: {}", FrameGen::DLSSG::StatusText(caps.status));
				FrameGen::DLSSG::SetOptions(0, 0.0f, width, height);
				Fail(why);
			}
		} else
			badFrames = 0;  // a status is only judged over a continuous running stretch
		// why the inputs were not captured (needs-taa): logged on change, shown in the menu and the fg query
		if (state == FgState::kNeedsTaa && !captureCalled)
			captureMiss = "capture not called: ER Temporal AA saw no resolve this frame before the HUD";
		const char* miss = state == FgState::kNeedsTaa ? captureMiss : "";
		if (miss != loggedMiss) {
			if (*miss)
				logger::info("[{}] inputs not captured: {}", Id(), miss);
			loggedMiss = miss;
		}
		if (state != loggedState) {
			logger::info("[{}] state {} ({}, mode {})", Id(), kStateText[static_cast<int>(state)], failed ? "failed" : "ok", kModeLabel[settings.mode]);
			loggedState = state;
		}
	}

	// failed: frame generation stays off, the proxy keeps presenting the game's frames
	void FailedFrameBoundary() override
	{
		state = FgState::kFailed;
		Reflex::Request(Reflex::kFrameGen, 0);
		Reflex::SetFrameLimitUs(0);
		if (FrameGen::DLSSG::Running())
			FrameGen::DLSSG::SetOptions(0, 0.0f, width, height);
	}

	// inside the proxy Present, on the D3D12 list that already holds the backbuffer copy
	void OnPresent(ID3D12GraphicsCommandList* a_list, UINT& a_syncInterval)
	{
		const bool running = !failed && state == FgState::kRunning && captured && FrameGen::DLSSG::Running();
		if (running)
			FrameGen::DLSSG::Tag(a_list, depth.res12.Get(), motion.res12.Get(), hudless.res12.Get(), width, height);
		captured = false;
		captureCalled = false;
		FrameGen::DLSSG::Presented();  // the next frame gets a new token
		if (running && caps.vsyncOk)
			a_syncInterval = 1;  // tools/test_framegen_math.py sync_interval: DLSS-G paces generated frames under VSync
	}

	// MenuManager::DrawInterfaceStart (TemporalHost), before the HUD: copy the frame's inputs, set the camera constants
	void CaptureInputs()
	{
		captured = false;
		captureCalled = true;
		if (failed || !enabled || !FrameGen::Proxy::Active() || settings.mode == 0) {
			captureMiss = "feature off or failed";
			return;
		}
		const auto frame = D3D::GetTarget(RE::RENDER_TARGETS::kFRAMEBUFFER);
		const auto mv = D3D::GetTarget(RE::RENDER_TARGETS::kMOTION_VECTOR);
		auto*      renderer = RE::BSGraphics::Renderer::GetSingleton();
		auto*      depthSrv = d3d_cast<ID3D11ShaderResourceView>(renderer->GetDepthStencilData().depthStencils[RE::RENDER_TARGETS_DEPTHSTENCIL::kMAIN].depthSRV);
		if (!frame.texture || !mv.texture || !depthSrv) {
			captureMiss = !frame.texture ? "engine kFRAMEBUFFER has no texture" : !mv.texture ? "engine kMOTION_VECTOR has no texture" : "engine main depth has no SRV";
			return;
		}
		if (!EnsureInputs(frame.texture, mv.texture)) {
			captureMiss = "input textures not created (see log)";
			return;
		}
		FrameGen::DLSSG::Camera cam{};
		if (!SharedData::CameraValidThisFrame()) {
			captureMiss = "no main-camera PerFrame snapshot this frame";
			return;
		}
		if (!BuildCamera(cam)) {
			captureMiss = "camera projection unusable (near / far / FOV)";
			return;
		}
		FrameGen::DLSSG::NewFrame();  // a fresh token if the input poll (Reflex::Sleep) did not run this frame
		if (!FrameGen::DLSSG::Token()) {
			captureMiss = "no Streamline frame token (Reflex::Sleep did not run)";
			return;
		}

		PerfOverlay::Scope scope("Post", "FG inputs");
		D3D::StateBackup   backup;
		auto*              c = D3D::context;
		c->CopyResource(hudless.tex11.Get(), frame.texture);  // the finished frame, no HUD yet
		c->CopyResource(motion.tex11.Get(), mv.texture);
		c->OMSetRenderTargets(0, nullptr, nullptr);  // kMAIN may still be the bound depth target: D3D11 would null the SRV
		depthCB.Update(c, { { width, height, 0, 0 } });
		ID3D11Buffer*              cb = depthCB.Get();
		ID3D11UnorderedAccessView* uav = depthUav.Get();
		c->CSSetShader(depthCS.Get(), nullptr, 0);
		c->CSSetConstantBuffers(0, 1, &cb);
		c->CSSetShaderResources(0, 1, &depthSrv);
		c->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);
		c->Dispatch((width + 7) / 8, (height + 7) / 8, 1);
		ID3D11ShaderResourceView*  noSrv = nullptr;
		ID3D11UnorderedAccessView* noUav = nullptr;
		c->CSSetShaderResources(0, 1, &noSrv);
		c->CSSetUnorderedAccessViews(0, 1, &noUav, nullptr);
		captured = FrameGen::DLSSG::FrameConstants(cam);
		captureMiss = captured ? "" : "slSetConstants refused the camera constants";
	}

	// the three shared inputs are sized like the backbuffer; a resize drops them (the next capture recreates them)
	void DropInputs()
	{
		for (auto* t : { &hudless, &depth, &motion }) {
			if (t->tex11)
				FrameGen::Proxy::ReleaseBytes(t->bytes);
			*t = {};
		}
		depthUav.Reset();
		width = height = 0;
	}

	std::vector<std::pair<std::string, ID3D11Texture2D*>> DumpTargets() const
	{
		return { { "hudless", hudless.tex11.Get() }, { "depth", depth.tex11.Get() }, { "motion", motion.tex11.Get() } };
	}

	std::vector<std::string> StateLines() const
	{
		return { std::format("  dlss-g: state {}, presented {}, status {:#x} ({}), max generated {}, dynamic {}, vsync {}, inputs {}x{}",
			kStateText[static_cast<int>(state)], caps.presented, caps.status, FrameGen::DLSSG::StatusText(caps.status), caps.maxGen, caps.dynamicOk,
			caps.vsyncOk, width, height),
			std::format("  output pace: refresh {} Hz / {}, Reflex cap {} us on shown frames ({})", refreshHz, settings.outputDivisor,
				FrameLimitUs(refreshHz, state == FgState::kRunning ? (settings.mode) : 0, settings.outputDivisor), Reflex::Status()),
			std::format("  capture: {}", *captureMiss ? captureMiss : "ok"),
			std::format("  frame tokens {}, repeat calls in a frame {}, presents without a new token {}", FrameGen::DLSSG::Stats().tokens,
				FrameGen::DLSSG::Stats().repeatCalls, FrameGen::DLSSG::Stats().presentsNoNewToken) };
	}

private:
	// eRequestVRAMEstimate is expensive (DLSS-G guide 6.x): only on enable / mode change / resize (estimatePending)
	void RefreshEstimate()
	{
		estimatePending = false;
		const auto s = FrameGen::DLSSG::Query(true);
		estimateMB = s.valid ? s.vramBytes / 1048576.0 : 0.0;
		logger::info("[{}] DLSS-G VRAM estimate {:.0f} MB ({} {}x{}), proxy {:.0f} MB", Id(), estimateMB, kModeLabel[settings.mode], width, height,
			FrameGen::Proxy::BytesCreated() / 1048576.0);
	}

	// measure and warn only (user decision): one log line per over-budget episode, a menu / overlay line while it lasts
	void CheckVram()
	{
		const auto v = PerfOverlay::LastVram();
		if (!v.valid)
			return;
		const auto [warned, logNow] = VramWarning(vramWarned, v.local, v.budget);
		vramWarned = warned;
		if (logNow)
			logger::warn("[{}] VRAM over budget: stutter likely (usage {:.0f} / budget {:.0f} MB, frame generation ~{:.0f} MB)", Id(), v.local, v.budget,
				estimateMB + FrameGen::Proxy::BytesCreated() / 1048576.0);
	}

	struct Shared
	{
		ComPtr<ID3D11Texture2D> tex11;
		ComPtr<ID3D12Resource>  res12;
		std::uint64_t           bytes = 0;
	};

	bool MakeShared(Shared& a_out, DXGI_FORMAT a_format, UINT a_bind, const char* a_name)
	{
		ComPtr<ID3D12Resource> r12;
		ID3D11Texture2D*       t = FrameGen::Proxy::SharedTexture(a_format, width, height, a_bind, a_name, &r12);
		if (!t)
			return false;
		a_out.tex11.Attach(t);
		a_out.res12 = r12;
		a_out.bytes = 4ull * width * height;
		return true;
	}

	// hudless = the backbuffer's format, motion = kMOTION_VECTOR's (CopyResource needs identical formats), depth R32F
	bool EnsureInputs(ID3D11Texture2D* a_frame, ID3D11Texture2D* a_motion)
	{
		D3D11_TEXTURE2D_DESC fd{}, md{};
		a_frame->GetDesc(&fd);
		a_motion->GetDesc(&md);
		if (hudless.tex11 && fd.Width == width && fd.Height == height)
			return true;
		DropInputs();
		if (md.Width != fd.Width || md.Height != fd.Height) {
			Fail(std::format("motion vectors {}x{} differ from the frame {}x{}", md.Width, md.Height, fd.Width, fd.Height));
			return false;
		}
		width = fd.Width;
		height = fd.Height;
		if (!MakeShared(hudless, fd.Format, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET, "hudless") ||
			!MakeShared(motion, md.Format, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET, "motion vectors") ||
			!MakeShared(depth, DXGI_FORMAT_R32_FLOAT, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS, "depth") ||
			FAILED(D3D::device->CreateUnorderedAccessView(depth.tex11.Get(), nullptr, &depthUav))) {
			DropInputs();
			Fail("frame generation input textures could not be created (see log)");
			return false;
		}
		return true;
	}

	// camera from this frame's main-camera PerFrame (package/Shaders/Common/FrameBuffer.hlsli: CameraProjUnjittered c20,
	// CameraViewInverse c28, CameraPosAdjust c40), as Bottled Streamline::CheckFrameConstants builds it
	bool BuildCamera(FrameGen::DLSSG::Camera& a_cam) const
	{
		float proj[16], viewInv[16], pos[4], v[16];
		if (!SharedData::PerFrameSnapshot(20 * 16, proj, sizeof(proj)) || !SharedData::PerFrameSnapshot(28 * 16, viewInv, sizeof(viewInv)) ||
			!SharedData::PerFrameSnapshot(40 * 16, pos, sizeof(pos)))
			return false;
		Transpose(proj, a_cam.viewToClip);
		Transpose(viewInv, v);
		for (int i = 0; i < 3; ++i) {
			a_cam.right[i] = v[i];
			a_cam.up[i] = v[4 + i];
			a_cam.fwd[i] = v[8 + i];
			a_cam.pos[i] = pos[i];
		}
		// near / far from the projection (z' = z * A + B, w' = z): forward gives n = -B/A, f = B/(1-A); Reverse-Z swaps them
		const float A = a_cam.viewToClip[10], B = a_cam.viewToClip[14];
		if (A == 0.0f || A == 1.0f || a_cam.viewToClip[5] == 0.0f)
			return false;
		const float n1 = -B / A, n2 = B / (1.0f - A);
		a_cam.nearZ = std::min(n1, n2);
		a_cam.farZ = std::max(n1, n2);
		a_cam.fovY = 2.0f * std::atan(1.0f / a_cam.viewToClip[5]);
		a_cam.aspect = static_cast<float>(width) / static_cast<float>(height);
		const auto f = TemporalHost::LastFrame();
		a_cam.jitterX = -f.jitterX;  // Bottled Streamline.cpp:359
		a_cam.jitterY = -f.jitterY;
		a_cam.reset = f.reset;
		a_cam.depthInverted = ReverseZ::Active();
		return true;
	}

	void DrawModeCombo()
	{
		if (!caps.valid) {
			ImGui::Combo("Mode", &settings.mode, kModeNames);
		} else {
			const auto offered = FrameGen::DLSSG::OfferedModes(caps.maxGen, caps.dynamicOk);
			if (ImGui::BeginCombo("Mode", kModeLabel[settings.mode])) {
				for (int m : offered)
					if (ImGui::Selectable(kModeLabel[m], m == settings.mode))
						settings.mode = m;
				ImGui::EndCombo();
			}
		}
		if (ImGui::IsItemHovered())
			ImGui::SetTooltip("2x / 3x / 4x: frames shown per game frame. Dynamic: the driver picks the multiplier to reach the "
							  "display's refresh rate. More generated frames = smoother motion, a little more input latency.");
		// output pace: cap shown frames at an exact fraction of the refresh (fixed-refresh VSync judder fix)
		static const char* kPace[] = { "Full refresh", "Half refresh", "Third of refresh", "Quarter of refresh" };
		int pace = settings.outputDivisor - 1;
		const std::string preview = refreshHz > 0 ? std::format("{} ({} FPS)", kPace[pace], refreshHz / settings.outputDivisor) : kPace[pace];
		if (ImGui::BeginCombo("Output pace", preview.c_str())) {
			for (int i = 0; i < 4; ++i)
				if (ImGui::Selectable(kPace[i], i == pace))
					settings.outputDivisor = i + 1;
			ImGui::EndCombo();
		}
		if (ImGui::IsItemHovered())
			ImGui::SetTooltip("Caps shown frames at an exact fraction of the display's refresh (2x / 3x / 4x; Dynamic paces itself).\n"
							  "Without G-SYNC, VSync holds each frame for whole refreshes: when the game cannot reach the full\n"
							  "rate, frames alternate between 1, 2 and 3 refreshes (judder). Pick the fraction the game sustains,\n"
							  "e.g. Half refresh on 144 Hz = 72 FPS shown, 36 game frames at 2x. With G-SYNC keep Full refresh.");
	}

	Shared                                            hudless, depth, motion;
	ComPtr<ID3D11UnorderedAccessView>                 depthUav;
	ComPtr<ID3D11ComputeShader>                       depthCS;
	PostProcess::ConstantBuffer<DepthParams>          depthCB;
	UINT                                              width = 0, height = 0;
	bool                                              captured = false;  // this frame's inputs + constants are set
	FgState                                           state = FgState::kOff;
	FrameGen::DLSSG::State                            caps{};
	int                                               prevMode = 0, badFrames = 0;
	int                                               refreshHz = -1;  // -1 = not read yet
	FgState                                           loggedState = FgState::kOff;
	bool                                              captureCalled = false;
	const char*                                       captureMiss = "";  // static strings only
	const char*                                       loggedMiss = "";
	// non-zero DLSS-G status this many running frames in a row fails the feature (~1 s: transients after menus / resizes pass)
	static constexpr int                              kBadStatusFrames = 60;
	bool                                              estimatePending = true;
	double                                            estimateMB = 0.0;
	bool                                              vramWarned = false;
};

static Feature::Registrar<FrameGeneration> reg;

namespace
{
	FrameGeneration& Self() { return Feature::Registrar<FrameGeneration>::instance; }
}

void NvFrameGen::InstallStartupHook()
{
	auto& self = Self();
	g_enabledAtStartup = self.enabled;
	if (!self.enabled) {
		g_startup = "off";
		return;  // nothing NVIDIA loads and the import stays untouched
	}
	FrameGen::SetLogger(LogLine);
	if (!FrameGen::SL::Load(NvidiaDir())) {
		g_startup = "not active: " + FrameGen::SL::Error();
		return;
	}
	const auto previous = SKSE::PatchIAT(HookCreateDeviceAndSwapChain, "d3d11.dll", "D3D11CreateDeviceAndSwapChain");
	if (!previous) {
		g_startup = "not active: the game's D3D11CreateDeviceAndSwapChain import was not found";
		logger::error("[FrameGeneration] {}", g_startup);
		return;
	}
	g_original = reinterpret_cast<CreateFn>(previous);
	g_originalModule = ModuleOf(reinterpret_cast<const void*>(previous));
	g_startup = "waiting for the game's device";
	logger::info("[FrameGeneration] D3D11CreateDeviceAndSwapChain hooked (previous target in {})", g_originalModule);
}

std::vector<std::string> NvFrameGen::DebugLines()
{
	auto& self = Self();
	std::vector<std::string> out;
	out.push_back(std::format("  frame generation: enabled {} (at startup {}), mode {}, startup: {}", self.enabled, g_enabledAtStartup,
		self.settings.mode, self.StartupText()));
	out.push_back(std::format("  streamline: {}", FrameGen::SL::Loaded() ? "loaded" : "not loaded (" + FrameGen::SL::Error() + ")"));
	out.push_back(std::format("  proxy: {}, memory {:.1f} MB, last error '{}'", FrameGen::Proxy::Active() ? "active" : "inactive",
		FrameGen::Proxy::BytesCreated() / 1048576.0, FrameGen::Proxy::LastError()));
	if (!g_originalModule.empty())
		out.push_back("  original D3D11CreateDeviceAndSwapChain: " + g_originalModule);
	for (auto& l : self.StateLines())
		out.push_back(std::move(l));
	return out;
}

std::vector<std::pair<std::string, ID3D11Texture2D*>> NvFrameGen::DumpTargets()
{
	return Self().DumpTargets();
}
