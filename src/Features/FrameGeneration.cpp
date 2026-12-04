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
#include "Features/FrameGeneration.h"

#include "Feature.h"
#include "FrameGen/Proxy.h"
#include "FrameGen/Streamline.h"

#include <imgui.h>

namespace
{
	// settings index -> name (tools/test_framegen_math.py MODES)
	constexpr const char* kModeNames = "Off\0" "2x\0" "3x\0" "4x\0" "Dynamic\0";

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
		int mode = 1;  // 0 off, 1 2x, 2 3x, 3 4x, 4 dynamic
	} settings;

	void LoadSettings(const nlohmann::json& a_j) override { settings.mode = a_j.value("mode", settings.mode); }
	void SaveSettings(nlohmann::json& a_j) const override { a_j["mode"] = settings.mode; }
	void Sanitize() override { settings.mode = std::clamp(settings.mode, 0, 4); }

	void DrawSettings() override
	{
		ImGui::TextWrapped("NVIDIA DLSS Frame Generation: the GPU draws extra frames between the game's own. RTX 40 series or "
						   "newer, borderless / windowed only. Turning it on or off applies at the next game start (the game's "
						   "swap chain is replaced while it starts).");
		ImGui::Combo("Mode", &settings.mode, kModeNames);
		if (ImGui::IsItemHovered())
			ImGui::SetTooltip("2x / 3x / 4x: frames shown per game frame. Dynamic: the driver picks the multiplier to reach the "
							  "display's refresh rate. More generated frames = smoother motion, a little more input latency.");
		ImGui::Text("Startup: %s", StartupText().c_str());
		if (GetModuleHandleW(L"SSEDisplayTweaks.dll"))
			ImGui::TextWrapped("SSE Display Tweaks is loaded: set its EnableVSync and FramerateLimit off while frame generation "
							   "runs (LiteShaders limits the frame rate through Reflex).");
		Sanitize();
	}

	void DrawOverlayStats() override { ImGui::Text("Frame generation: %s", StartupText().c_str()); }

	std::string StartupText() const
	{
		if (enabled != g_enabledAtStartup)
			return enabled ? "restart to apply (proxy starts with the game)" : "restart to apply (proxy stays until then)";
		return g_startup;
	}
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
	return out;
}
