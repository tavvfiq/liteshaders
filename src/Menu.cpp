// ImGui menu: core switches, shader cache status, and one collapsible panel per feature.
#include "Menu.h"

#include "Config.h"
#include "D3D.h"
#include "Feature.h"
#include "ImageSpaceShaders.h"
#include "Log.h"
#include "PerfOverlay.h"
#include "ShaderCache.h"
#include "ShaderCompiler.h"

#include <backends/imgui_impl_dx11.h>
#include <backends/imgui_impl_win32.h>
#include <imgui.h>

namespace
{
	bool g_init = false;
	std::atomic<bool> g_open{ false };
	ComPtr<ID3D11RenderTargetView> g_backbufferRtv;

	// input events captured on the input thread, applied to ImGui on the render thread
	struct QueuedInput
	{
		enum class Kind { Key, Char, MouseButton, Wheel } kind;
		std::uint32_t code;
		bool down;
		float wheel;
	};
	std::mutex g_inputLock;
	std::vector<QueuedInput> g_input;
	std::atomic<bool> g_clearInput{ false };

	// DirectInput scan code -> ImGuiKey. Extended keys (arrows, Home, ...) have bit 0x80 set in DIK.
	ImGuiKey DikToImGuiKey(std::uint32_t a_dik)
	{
		switch (a_dik) {
		case 0x01: return ImGuiKey_Escape;
		case 0x0E: return ImGuiKey_Backspace;
		case 0x0F: return ImGuiKey_Tab;
		case 0x1C: return ImGuiKey_Enter;
		case 0x9C: return ImGuiKey_KeypadEnter;
		case 0x1D: return ImGuiKey_LeftCtrl;
		case 0x9D: return ImGuiKey_RightCtrl;
		case 0x2A: return ImGuiKey_LeftShift;
		case 0x36: return ImGuiKey_RightShift;
		case 0x38: return ImGuiKey_LeftAlt;
		case 0xB8: return ImGuiKey_RightAlt;
		case 0x39: return ImGuiKey_Space;
		case 0xC7: return ImGuiKey_Home;
		case 0xCF: return ImGuiKey_End;
		case 0xC9: return ImGuiKey_PageUp;
		case 0xD1: return ImGuiKey_PageDown;
		case 0xC8: return ImGuiKey_UpArrow;
		case 0xD0: return ImGuiKey_DownArrow;
		case 0xCB: return ImGuiKey_LeftArrow;
		case 0xCD: return ImGuiKey_RightArrow;
		case 0xD2: return ImGuiKey_Insert;
		case 0xD3: return ImGuiKey_Delete;
		case 0x1E: return ImGuiKey_A;
		case 0x2E: return ImGuiKey_C;
		case 0x2F: return ImGuiKey_V;
		case 0x2D: return ImGuiKey_X;
		case 0x2C: return ImGuiKey_Z;
		case 0x15: return ImGuiKey_Y;
		default: return ImGuiKey_None;
		}
	}

	void ApplyQueuedInput()
	{
		auto& io = ImGui::GetIO();
		if (g_clearInput.exchange(false)) {
			io.ClearInputKeys();
			io.ClearInputMouse();
		}
		std::vector<QueuedInput> batch;
		{
			std::scoped_lock lock(g_inputLock);
			batch.swap(g_input);
		}
		for (const auto& e : batch) {
			switch (e.kind) {
			case QueuedInput::Kind::Key:
				if (const auto key = DikToImGuiKey(e.code); key != ImGuiKey_None) {
					io.AddKeyEvent(key, e.down);
					if (key == ImGuiKey_LeftCtrl || key == ImGuiKey_RightCtrl) io.AddKeyEvent(ImGuiMod_Ctrl, e.down);
					if (key == ImGuiKey_LeftShift || key == ImGuiKey_RightShift) io.AddKeyEvent(ImGuiMod_Shift, e.down);
					if (key == ImGuiKey_LeftAlt || key == ImGuiKey_RightAlt) io.AddKeyEvent(ImGuiMod_Alt, e.down);
				}
				break;
			case QueuedInput::Kind::Char:
				io.AddInputCharacter(e.code);
				break;
			case QueuedInput::Kind::MouseButton:
				io.AddMouseButtonEvent(static_cast<int>(e.code), e.down);
				break;
			case QueuedInput::Kind::Wheel:
				io.AddMouseWheelEvent(0.0f, e.wheel);
				break;
			}
		}
		// mouse position from the OS cursor, scaled from client area to swap-chain size
		POINT p{};
		RECT rc{};
		if (GetCursorPos(&p) && ScreenToClient(D3D::window, &p) && GetClientRect(D3D::window, &rc) && rc.right > 0 && rc.bottom > 0) {
			io.AddMousePosEvent(p.x * static_cast<float>(D3D::width) / rc.right, p.y * static_cast<float>(D3D::height) / rc.bottom);
		}
	}

	const char* ClassName(int a_type)
	{
		static constexpr const char* names[] = { "None", "Grass", "Sky", "Water", "BloodSplatter", "ImageSpace", "Lighting", "Effect", "Utility", "DistantTree", "Particle" };
		return a_type >= 0 && a_type < static_cast<int>(std::size(names)) ? names[a_type] : "?";
	}

	void DrawCore()
	{
		auto& core = Config::Get();
		if (ImGui::Checkbox("Debug log", &core.debugLog))
			Log::SetDebug(core.debugLog);
		ImGui::SameLine();
		ImGui::TextDisabled("%s", Log::Path().string().c_str());

		ImGui::Checkbox("Post-process chain", &core.postProcess);
		ImGui::Checkbox("Performance overlay", &core.perfOverlay);
		if (ImGui::IsItemHovered())
			ImGui::SetTooltip("Frame time, main-thread split with draw calls, and CPU/GPU time of every LiteShaders pass.\nToggle in game with key %#x (DirectInput code, default Home).", core.perfOverlayKey);
		ImGui::Checkbox("Throttle water reflection cubemap", &core.throttleWaterCubemap);
		if (ImGui::IsItemHovered())
			ImGui::SetTooltip("Redraws one face of the water reflection cubemap per frame instead of two.\nHalves the cost of reflecting distant LOD; reflections refresh over six frames instead of three.\nWith ER Light Rig's \"Vanilla character light\" on, actors flash dark on single frames (that light follows this cubemap).");

		if (ImGui::Checkbox("Replace vanilla shaders", &core.replaceShaders))
			ShaderCache::Clear();
		ImGui::Indent();
		for (int t = 1; t < RE::BSShader::Type::Total; ++t) {
			const bool imageSpace = t == RE::BSShader::Type::ImageSpace;
			const bool supported = imageSpace || ShaderCache::Supports(static_cast<RE::BSShader::Type>(t));
			ImGui::BeginDisabled(!supported);
			bool on = core.classes[t] && supported;
			if (ImGui::Checkbox(ClassName(t), &on)) {
				core.classes[t] = on;
				ShaderCache::Clear();
			}
			if (imageSpace && ImGui::IsItemHovered())
				ImGui::SetTooltip("Replaces only: %s", ImageSpaceShaders::SupportedList().data());
			ImGui::EndDisabled();
			if (t % 4 != 0 && t + 1 < RE::BSShader::Type::Total)
				ImGui::SameLine();
		}
		ImGui::Unindent();

		const auto stats = ShaderCache::Stats();
		ImGui::Text("Shaders: %zu ready, %zu failed, %zu compiling", stats.ready, stats.failed, ShaderCompiler::Pending());
		ImGui::Checkbox("Precompile all shaders", &core.precompileShaders);
		if (ImGui::IsItemHovered())
			ImGui::SetTooltip("Compile every vanilla shader permutation in the background (half the compile threads),\nso objects do not draw with vanilla shaders while their replacement compiles.\nFirst run after a cache wipe takes a while; later runs load from ShaderCache\\LiteShaders.");
		ImGui::SameLine();
		ImGui::Checkbox("Hot reload Data\\Shaders", &core.shaderHotReload);
		ImGui::SameLine();
		if (ImGui::Button("Recompile all"))
			ShaderCompiler::ForceReload();
	}

	// Shader compile progress (like Bottled's): top-centre bar while background compiles run, shown whatever the
	// menu / overlay state, then "done" for two seconds. A batch starts when the queue goes from empty to busy.
	struct CompileBatch
	{
		bool         active = false;
		std::size_t  base = 0;  // Finished() when the batch started
		std::size_t  total = 0;
		std::chrono::steady_clock::time_point doneAt{};
	} g_batch;

	bool UpdateCompileBatch()
	{
		const auto pending = ShaderCompiler::Pending();
		const auto finished = ShaderCompiler::Finished();
		auto& b = g_batch;
		if (pending) {
			if (!b.active) {
				b.active = true;
				b.base = finished;
				b.total = 0;
			}
			b.total = std::max(b.total, finished - b.base + pending);
			return true;
		}
		if (b.active) {
			b.active = false;
			b.doneAt = std::chrono::steady_clock::now();
		}
		return b.total && std::chrono::steady_clock::now() - b.doneAt < std::chrono::seconds(2);
	}

	void DrawCompileProgress()
	{
		auto& b = g_batch;
		if (!b.active && !b.total)
			return;
		if (!b.active && std::chrono::steady_clock::now() - b.doneAt >= std::chrono::seconds(2)) {
			b.total = 0;
			return;
		}
		const auto done = b.active ? std::min(ShaderCompiler::Finished() - b.base, b.total) : b.total;
		const float width = 420.0f;
		ImGui::SetNextWindowPos({ (static_cast<float>(D3D::width) - width) * 0.5f, 12.0f }, ImGuiCond_Always);
		ImGui::SetNextWindowSize({ width, 0.0f }, ImGuiCond_Always);
		ImGui::SetNextWindowBgAlpha(0.75f);
		constexpr auto flags = ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoInputs | ImGuiWindowFlags_NoSavedSettings |
		                       ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoNav;
		if (ImGui::Begin("##LiteShadersCompile", nullptr, flags)) {
			if (b.active)
				ImGui::Text("LiteShaders: compiling shaders %zu / %zu  (vanilla look until done)", done, b.total);
			else
				ImGui::Text("LiteShaders: %zu shaders ready", b.total);
			const auto fraction = b.total ? static_cast<float>(done) / static_cast<float>(b.total) : 1.0f;
			ImGui::ProgressBar(fraction, { -1.0f, 6.0f }, "");
		}
		ImGui::End();
	}

	// ---- feature browser: sidebar (search, groups, quick on/off) + the selected feature's settings ----
	// Groups are a menu concern only: an id missing from this table lands in "Other", so a new feature never disappears.
	constexpr const char* kGroups[] = { "Pipeline", "Lighting", "Materials", "Terrain & Grass", "Atmosphere", "Post-processing", "Performance", "Other" };
	int Group(std::string_view a_id)
	{
		static constexpr std::pair<std::string_view, int> table[] = {
			{ "Deferred", 0 }, { "DeferredLights", 0 }, { "LightLimitFix", 0 }, { "LinearLighting", 0 }, { "ReverseZ", 0 },
			{ "ERLightRig", 1 }, { "IBL", 1 }, { "Skylighting", 1 }, { "ScreenSpaceGI", 1 }, { "ERAOShadows", 1 }, { "ERGIVolume", 1 },
			{ "SubsurfaceScattering", 1 }, { "DynamicCubemaps", 1 }, { "ERReflections", 1 }, { "SkySync", 1 },
			{ "TruePBR", 2 }, { "ERMaterials", 2 }, { "ERDetailMaps", 2 }, { "ExtendedMaterials", 2 }, { "WetnessEffects", 2 },
			{ "SnowCover", 2 }, { "WaterEffects", 2 },
			{ "TerrainBlending", 3 }, { "TerrainHelper", 3 }, { "LandscapeSeams", 3 }, { "LODBlending", 3 }, { "HorizonFix", 3 },
			{ "GrassCollision", 3 },
			{ "ERAtmosphere", 4 }, { "ERVolumetricFog", 4 }, { "VolumetricLighting", 4 }, { "ERLightShafts", 4 }, { "HeatHaze", 4 },
			{ "ERTonemap", 5 }, { "ERTemporalAA", 5 }, { "DLSS", 5 }, { "ERAntiAliasing", 5 }, { "ERSharpen", 5 },
			{ "GrassOptimizations", 6 }, { "HiZOcclusion", 6 },
		};
		for (const auto& [id, group] : table)
			if (id == a_id)
				return group;
		return static_cast<int>(std::size(kGroups)) - 1;
	}

	Feature*        g_selected = nullptr;  // nullptr = General (core settings)
	ImGuiTextFilter g_filter;

	// runs a change to a feature (toggle, settings panel) and rebuilds the replaced shaders when its defines changed:
	// a feature that injects shader defines needs them rebuilt when it toggles
	template <class Fn>
	void WithDefineCheck(Feature* a_feature, Fn&& a_change)
	{
		std::vector<std::pair<std::string, std::string>> before, after;
		a_feature->ShaderDefines(before);
		const bool wasEnabled = a_feature->enabled;
		a_change();
		a_feature->ShaderDefines(after);
		if ((wasEnabled != a_feature->enabled && !after.empty()) || before != after)
			ShaderCache::Clear();
	}

	std::string Label(const Feature* a_feature) { return std::format("{}{}", a_feature->DisplayName(), a_feature->failed ? " (FAILED)" : ""); }

	void DrawSidebar()
	{
		ImGui::SetNextItemWidth(-FLT_MIN);
		if (ImGui::InputTextWithHint("##search", "Search features...", g_filter.InputBuf, IM_ARRAYSIZE(g_filter.InputBuf)))
			g_filter.Build();
		if (ImGui::Selectable("General", g_selected == nullptr))
			g_selected = nullptr;

		ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, { 2.0f, 1.0f });
		for (int group = 0; group < static_cast<int>(std::size(kGroups)); ++group) {
			std::vector<Feature*> list;
			for (auto* f : Feature::All())
				if (Group(f->Id()) == group && (g_filter.PassFilter(std::string(f->DisplayName()).c_str()) || g_filter.PassFilter(std::string(f->Id()).c_str())))
					list.push_back(f);
			if (list.empty())
				continue;
			std::ranges::sort(list, {}, [](const Feature* f) { return f->DisplayName(); });
			ImGui::SeparatorText(kGroups[group]);
			for (auto* f : list) {
				ImGui::PushID(f);
				bool on = f->enabled;
				if (ImGui::Checkbox("##on", &on))
					WithDefineCheck(f, [&] { f->enabled = on; });
				if (ImGui::IsItemHovered())
					ImGui::SetTooltip("%s", on ? "Enabled (click to turn off)" : "Disabled (click to turn on)");
				ImGui::SameLine();
				const ImVec4 colour = f->failed ? ImVec4{ 1, 0.4f, 0.4f, 1 } : f->enabled ? ImGui::GetStyleColorVec4(ImGuiCol_Text) : ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled);
				ImGui::PushStyleColor(ImGuiCol_Text, colour);
				if (ImGui::Selectable(Label(f).c_str(), g_selected == f))
					g_selected = f;
				ImGui::PopStyleColor();
				if (f->failed && ImGui::IsItemHovered())
					ImGui::SetTooltip("%s", f->failReason.c_str());
				ImGui::PopID();
			}
		}
		ImGui::PopStyleVar();
	}

	void DrawPanel()
	{
		if (!g_selected) {
			ImGui::SeparatorText("General");
			DrawCore();
			return;
		}
		auto* f = g_selected;
		ImGui::PushID(f);
		ImGui::SeparatorText(Label(f).c_str());
		if (f->failed)
			ImGui::TextColored({ 1, 0.4f, 0.4f, 1 }, "%s", f->failReason.c_str());
		WithDefineCheck(f, [&] {
			ImGui::Checkbox("Enabled", &f->enabled);
			ImGui::Separator();
			try {
				f->DrawSettings();
			} catch (const std::exception& e) {
				f->failed = true;
				f->failReason = e.what();
			}
		});
		ImGui::PopID();
	}
}

namespace Menu
{
	void Init()
	{
		IMGUI_CHECKVERSION();
		ImGui::CreateContext();
		auto& io = ImGui::GetIO();
		io.IniFilename = "Data\\SKSE\\Plugins\\LiteShaders\\imgui.ini";
		io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard;
		io.ConfigInputTrickleEventQueue = false;  // the engine delivers input in per-frame batches
		ImGui::StyleColorsDark();
		std::filesystem::create_directories("Data\\SKSE\\Plugins\\LiteShaders");
		if (!ImGui_ImplWin32_Init(D3D::window) || !ImGui_ImplDX11_Init(D3D::device, D3D::context)) {
			logger::error("menu: ImGui backend init failed, menu disabled");
			return;
		}
		g_init = true;
		logger::info("menu: ready (toggle VK {:#x})", Config::Get().menuKey);
	}

	bool IsOpen() { return g_open; }
	bool WantsInput() { return g_open; }

	void OnResizeBegin() { g_backbufferRtv.Reset(); }

	void Render()
	{
		const bool open = g_open;
		const bool compiling = UpdateCompileBatch();
		if (!g_init || (!open && !PerfOverlay::Visible() && !compiling))
			return;

		if (!g_backbufferRtv) {
			ComPtr<ID3D11Texture2D> back;
			if (FAILED(D3D::swapChain->GetBuffer(0, IID_PPV_ARGS(&back))) ||
				FAILED(D3D::device->CreateRenderTargetView(back.Get(), nullptr, &g_backbufferRtv)))
				return;
		}

		if (open && Config::Get().shaderHotReload)
			ShaderCompiler::PollFileChanges();

		ImGui_ImplDX11_NewFrame();
		ImGui_ImplWin32_NewFrame();
		ApplyQueuedInput();
		// UI space = backbuffer pixels (the mouse is scaled to it); the Win32 backend sets the client size
		ImGui::GetIO().DisplaySize = { static_cast<float>(D3D::width), static_cast<float>(D3D::height) };
		ImGui::NewFrame();
		ImGui::GetIO().MouseDrawCursor = open;

		PerfOverlay::Draw(open);
		DrawCompileProgress();
		static const auto title = std::format("LiteShaders {}###LiteShadersMenu", SKSE::PluginDeclaration::GetSingleton()->GetVersion().string("."));
		ImGui::SetNextWindowSize({ 980, 720 }, ImGuiCond_FirstUseEver);
		if (open && ImGui::Begin(title.c_str())) {
			if (ImGui::Button("Save settings")) {
				Feature::SaveAll();
				Config::Save();
			}
			ImGui::SameLine();
			if (ImGui::Button("Reload settings")) {
				Config::Load();
				Feature::LoadAll();
				ShaderCache::Clear();
			}
			ImGui::SameLine();
			const auto stats = ShaderCache::Stats();
			ImGui::TextDisabled("Shaders: %zu ready, %zu failed, %zu compiling", stats.ready, stats.failed, ShaderCompiler::Pending());
			ImGui::Separator();
			// sidebar resizable by its right edge; each pane scrolls on its own
			if (ImGui::BeginChild("##sidebar", { 260.0f, 0.0f }, ImGuiChildFlags_Borders | ImGuiChildFlags_ResizeX))
				DrawSidebar();
			ImGui::EndChild();
			ImGui::SameLine();
			if (ImGui::BeginChild("##panel", { 0.0f, 0.0f }))
				DrawPanel();
			ImGui::EndChild();
		}
		if (open)
			ImGui::End();
		ImGui::Render();

		D3D::StateBackup backup;
		ID3D11RenderTargetView* rtv = g_backbufferRtv.Get();
		D3D::context->OMSetRenderTargets(1, &rtv, nullptr);
		D3D11_VIEWPORT vp{ 0, 0, static_cast<float>(D3D::width), static_cast<float>(D3D::height), 0, 1 };
		D3D::context->RSSetViewports(1, &vp);
		ImGui_ImplDX11_RenderDrawData(ImGui::GetDrawData());
	}

	void ProcessInput(RE::InputEvent* const* a_events)
	{
		if (!g_init || !a_events)
			return;
		const auto menuKey = Config::Get().menuKey;
		for (auto* e = *a_events; e; e = e->next) {
			if (e->GetEventType() == RE::INPUT_EVENT_TYPE::kChar) {
				if (g_open) {
					std::scoped_lock lock(g_inputLock);
					g_input.push_back({ QueuedInput::Kind::Char, e->AsCharEvent()->keyCode, true, 0 });
				}
				continue;
			}
			auto* button = e->AsButtonEvent();
			if (!button)
				continue;
			const auto code = button->GetIDCode();
			const auto device = e->GetDevice();
			if (device == RE::INPUT_DEVICE::kKeyboard) {
				if (code == Config::Get().perfOverlayKey && code != menuKey) {
					if (button->IsDown())
						PerfOverlay::Toggle();
					if (!g_open)
						continue;  // menu open: ImGui still gets the key (text fields)
				}
				if (code == menuKey) {
					if (button->IsDown()) {
						g_open = !g_open;
						g_clearInput = true;
						logger::debug("menu: {}", g_open ? "open" : "closed");
					}
					continue;
				}
				if (g_open && (button->IsDown() || button->IsUp())) {
					std::scoped_lock lock(g_inputLock);
					g_input.push_back({ QueuedInput::Kind::Key, code, button->IsDown(), 0 });
				}
			} else if (device == RE::INPUT_DEVICE::kMouse && g_open) {
				std::scoped_lock lock(g_inputLock);
				if (code == RE::BSWin32MouseDevice::Key::kWheelUp && button->IsDown())
					g_input.push_back({ QueuedInput::Kind::Wheel, 0, true, 1.0f });
				else if (code == RE::BSWin32MouseDevice::Key::kWheelDown && button->IsDown())
					g_input.push_back({ QueuedInput::Kind::Wheel, 0, true, -1.0f });
				else if (code < 5 && (button->IsDown() || button->IsUp()))
					g_input.push_back({ QueuedInput::Kind::MouseButton, code, button->IsDown(), 0 });
			}
		}
	}
}
