// ER Temporal AA: Elden Ring style temporal anti-aliasing on the HDR scene. Elden Ring resolves its jittered frame with
// a temporal pass (TempAA) and then runs a single-frame AA; here the single-frame part is ER Anti-Aliasing (after the
// tonemap) and this feature is the temporal part. Clean-room shader: Data\Shaders\LiteShaders\ERTemporalAA.hlsl.
//
// Plumbing = Bottled Community Shaders' Upscaling feature in its FSR / DLSS modes, with our resolve where Bottled runs
// PerformUpscaling (Bottled src/Features/Upscaling.cpp):
//   - Main_UpdateJitter call site (:667): taaEnabled = true before the engine's jitter update (ConfigureTAA :1042-1048,
//     thunk :1834-1839), so the engine jitters the projection and renders motion vectors for vanilla TAA.
//   - Main_PostProcessing call site (:672-673, "in between volumetric lighting and post processing"): our resolve on kMAIN,
//     then taaEnabled = false before the original (thunk :1878), so the vanilla ISTemporalAA resolve is skipped; it
//     stays false afterwards (:1892). ISHDR (bloom + tonemap, LiteShaders' post chain and tonemap owner) runs inside that
//     original (Bottled redirects kFRAMEBUFFER around it for ISHDR, :1880-1889), so the resolve sits before them.
//   - MenuManager::DrawInterfaceStart detour (:664; Bottled src/Hooks.cpp:864-874): temporal off while the menus draw, so
//     menu 3D (inventory, map) gets no jitter.
// taaEnabled = ImageSpaceManager runtime data BSImagespaceShaderISTemporalAA->taaEnabled (Bottled src/Utils/Game.cpp:
// 203-219; same struct in this project's CommonLibSSE-NG, ImageSpaceManager.h UNK_BSImagespaceShaderISTemporalAA).
// While the feature is off (or failed) every hook calls the original untouched; the first frame it is off again the
// engine flag gets back the value it had before we took it over.
// Bottled also forces bUseTAA off at DataLoaded (Util::DisableVanillaTAA, Upscaling.cpp:593) and vanilla FXAA off with a
// hook; neither is done here (docs/agent-notes/NOTES-taa.md). Off by default.
// TemporalHost (TemporalHost.h): another resolver (NVIDIA DLSS) can take the resolve site; the plumbing then runs while
// ER TAA is enabled OR a resolver is set, and the resolver's history validity is tracked apart from ER TAA's textures.
#include "Config.h"
#include "D3D.h"
#include "Feature.h"
#include "Hook.h"
#include "PerfOverlay.h"
#include "PostProcess.h"
#include "Reflex.h"
#include "SharedData.h"
#include "TemporalHost.h"

#include <imgui.h>

namespace
{
	// ---- ERTemporalAA.hlsl cbuffer TAAParams (b0) ----
	struct TAAParams
	{
		std::array<float, 4> texel;      // 1/w, 1/h, w, h
		std::array<float, 4> settings;   // history weight, clip (1) / clamp (0), bicubic history, debug view
		std::array<float, 4> settings2;  // history valid, motion tolerance (px)
	};

	constexpr float kMotionTolerancePx = 1.0f;  // motion-disagreement test: differences well under a pixel do not count

	// ---- the engine's TAA switch (Bottled Utils/Game.cpp:203-219 GetTemporal / SetTemporal) ----
	bool* TemporalFlag()
	{
		auto* ism = RE::ImageSpaceManager::GetSingleton();
		auto* taa = ism ? ism->GetRuntimeData().BSImagespaceShaderISTemporalAA : nullptr;
		return taa ? &taa->taaEnabled : nullptr;
	}
	bool GetTemporal()
	{
		const bool* flag = TemporalFlag();
		return flag && *flag;
	}
	void SetTemporal(bool a_enabled)
	{
		if (bool* flag = TemporalFlag())
			*flag = a_enabled;
	}

	TemporalHost::InterfaceFn g_interfaceStart = nullptr;  // frame generation input capture (TemporalHost::SetInterfaceStart)
TemporalHost::ResolveFn g_resolver = nullptr;  // set by the resolver's FrameBoundary (render thread)

	// resolver jitter: Bottled GetJitterPhaseCount / Halton / GetJitterOffset (Upscaling.cpp:1012-1038), which Bottled
	// writes into projectionPosScale for DLSS / DLAA too (:1077-1082); tools/test_dlss_math.py jitter_offset
	constexpr int kJitterPhases = 8;  // phase_count at native resolution (DLAA)
	float Halton(int a_index, int a_base)
	{
		float f = 1.0f, r = 0.0f;
		for (int i = a_index; i > 0; i /= a_base) {
			f /= static_cast<float>(a_base);
			r += f * static_cast<float>(i % a_base);
		}
		return r;
	}
	std::pair<float, float> JitterOffset(std::uint32_t a_index, int a_phases)
	{
		const int i = static_cast<int>(a_index % static_cast<std::uint32_t>(a_phases)) + 1;
		return { Halton(i, 2) - 0.5f, Halton(i, 3) - 0.5f };
	}

	bool MenuOpen(std::string_view a_menu)
	{
		auto* ui = RE::UI::GetSingleton();
		return ui && ui->IsMenuOpen(a_menu);
	}

	// ---- hooks (thunks defined after the feature class) ----
	struct Main_UpdateJitter
	{
		static void                                    thunk(RE::BSGraphics::State* a_state);
		static inline REL::Relocation<decltype(thunk)> func;
	};
	struct Main_PostProcessing
	{
		static void                                    thunk(RE::ImageSpaceManager* a_this, std::uint32_t a2, RE::RENDER_TARGET a_target, void* a4, bool a5);
		static inline REL::Relocation<decltype(thunk)> func;
	};
	struct MenuManagerDrawInterfaceStart
	{
		static void                                    thunk(std::int64_t a1);
		static inline REL::Relocation<decltype(thunk)> func;
	};

	struct Texture
	{
		ComPtr<ID3D11Texture2D>          tex;
		ComPtr<ID3D11RenderTargetView>   rtv;
		ComPtr<ID3D11ShaderResourceView> srv;
	};

	// a texture shaped like an engine target (same size and storage format, so CopySubresourceRegion works both ways),
	// viewed with the engine view's typed format
	bool MakeLike(Texture& a_out, ID3D11Texture2D* a_like, ID3D11ShaderResourceView* a_likeSrv, bool a_rtv)
	{
		a_out = {};
		D3D11_TEXTURE2D_DESC have{};
		a_like->GetDesc(&have);
		D3D11_SHADER_RESOURCE_VIEW_DESC view{};
		a_likeSrv->GetDesc(&view);
		D3D11_TEXTURE2D_DESC d{ have.Width, have.Height, 1, 1, have.Format, { 1, 0 }, D3D11_USAGE_DEFAULT,
			D3D11_BIND_SHADER_RESOURCE | (a_rtv ? D3D11_BIND_RENDER_TARGET : 0u), 0, 0 };
		D3D11_SHADER_RESOURCE_VIEW_DESC s{};
		s.Format = view.Format;
		s.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
		s.Texture2D.MipLevels = 1;
		D3D11_RENDER_TARGET_VIEW_DESC r{};
		r.Format = view.Format;
		r.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
		if (FAILED(D3D::device->CreateTexture2D(&d, nullptr, &a_out.tex)) || FAILED(D3D::device->CreateShaderResourceView(a_out.tex.Get(), &s, &a_out.srv)) ||
			(a_rtv && FAILED(D3D::device->CreateRenderTargetView(a_out.tex.Get(), &r, &a_out.rtv)))) {
			a_out = {};
			return false;
		}
		return true;
	}

	bool SameShape(const Texture& a_mine, ID3D11Texture2D* a_engine)
	{
		if (!a_mine.tex)
			return false;
		D3D11_TEXTURE2D_DESC m{}, e{};
		a_mine.tex->GetDesc(&m);
		a_engine->GetDesc(&e);
		return m.Width == e.Width && m.Height == e.Height && m.Format == e.Format;
	}
}

class ERTemporalAA final : public Feature
{
public:
	ERTemporalAA() { enabled = false; }

	std::string_view Id() const override { return "ERTemporalAA"; }
	std::string_view DisplayName() const override { return "Elden Ring Temporal AA"; }

	// ---- settings ----
	struct Settings
	{
		float historyWeight = 0.9f;  // ER and Bottled publish no value; 0.9 = ~10 frames of memory, a common TAA default
		int   clipMode = 1;          // 0 clamp per channel, 1 clip toward the neighbourhood centre
		bool  sharpHistory = true;   // Catmull-Rom history fetch (5 taps) instead of bilinear
		int   debugView = 0;         // 0 off, 1 velocity, 2 history weight / rejection, 3 clamp amount
	} settings;

	void LoadSettings(const nlohmann::json& a_j) override
	{
		auto& s = settings;
		s.historyWeight = a_j.value("historyWeight", s.historyWeight);
		s.clipMode = a_j.value("clipMode", s.clipMode);
		s.sharpHistory = a_j.value("sharpHistory", s.sharpHistory);
		s.debugView = a_j.value("debugView", s.debugView);
	}

	void SaveSettings(nlohmann::json& a_j) const override
	{
		const auto& s = settings;
		a_j["historyWeight"] = s.historyWeight;
		a_j["clipMode"] = s.clipMode;
		a_j["sharpHistory"] = s.sharpHistory;
		a_j["debugView"] = s.debugView;
	}

	void Sanitize() override
	{
		auto& s = settings;
		s.historyWeight = std::clamp(s.historyWeight, 0.5f, 0.98f);
		s.clipMode = std::clamp(s.clipMode, 0, 1);
		s.debugView = std::clamp(s.debugView, 0, 3);
	}

	void DrawSettings() override
	{
		auto& s = settings;
		ImGui::TextWrapped("Temporal anti-aliasing on the HDR scene, as Elden Ring does it: the camera is jittered by a sub-pixel "
						   "each frame and the frames are blended with the help of motion vectors. Runs before bloom and the "
						   "tonemap; ER Anti-Aliasing still runs afterwards. Replaces the game's own TAA while on.");
		if (vanillaFXAA)
			ImGui::TextColored({ 1.0f, 0.7f, 0.3f, 1.0f }, "Vanilla FXAA (bFXAAEnabled) is also on: it would blur the image further.");
		if (TemporalHost::ResolverActive())
			ImGui::TextColored({ 0.5f, 0.9f, 0.5f, 1.0f }, "Resolve owned by NVIDIA DLSS: the settings below apply when DLSS is off.");
		ImGui::SliderFloat("History weight", &s.historyWeight, 0.5f, 0.98f, "%.2f");
		if (ImGui::IsItemHovered())
			ImGui::SetTooltip("How much of the previous frames each pixel keeps. Higher = smoother edges and less shimmer, but more "
							  "trailing behind things that move.");
		ImGui::Combo("Neighbourhood limit", &s.clipMode, "Clamp\0Clip toward centre\0");
		if (ImGui::IsItemHovered())
			ImGui::SetTooltip("How old colour that no longer fits this frame is pulled back. Clip keeps colours truer; clamp is the "
							  "classic per-channel limit.");
		ImGui::Checkbox("Sharp history (bicubic)", &s.sharpHistory);
		if (ImGui::IsItemHovered())
			ImGui::SetTooltip("Reads the previous frame with a sharp Catmull-Rom filter, so the image does not soften while the "
							  "camera moves. Off = bilinear (cheaper, softer).");
		ImGui::Combo("Debug view", &s.debugView, "Off\0Velocity\0History weight / rejection\0Clamp amount\0");
		if (ImGui::IsItemHovered())
			ImGui::SetTooltip("Velocity: red/green = horizontal/vertical motion (8 px = full), blue = came from off-screen.\n"
							  "History weight: white = full weight, black = history rejected, red = reset or off-screen.\n"
							  "Clamp amount: orange where the previous frame's colour was pulled back.");
		ImGui::Text("Status: %s", status);
		Sanitize();
	}

	void DrawOverlayStats() override { ImGui::Text("ER TAA: %s", status); }

	void SetupResources() override
	{
		ps = PostProcess::CompilePS("ERTemporalAA.hlsl");
		psDebug = PostProcess::CompilePS("ERTemporalAA.hlsl", {}, "DebugMain");
		if (!ps || !psDebug)
			throw std::runtime_error("ERTemporalAA.hlsl failed to compile, see the log");
		params.Create(D3D::device);
		if (auto* prefs = RE::INIPrefSettingCollection::GetSingleton()) {
			if (auto* fxaa = prefs->GetSetting("bFXAAEnabled:Display"))
				vanillaFXAA = fxaa->data.b;
			if (auto* taa = prefs->GetSetting("bUseTAA:Display"))
				vanillaTAA = taa->data.b;
		}
		logger::info("[{}] ready (vanilla FXAA {}, vanilla TAA {})", Id(), vanillaFXAA ? "on" : "off", vanillaTAA ? "on" : "off");
	}

	void OnResize() override { DropTextures(); }
	void ResetHistory() override { historyValid = resolverValid = false; }

	// Bottled Upscaling::PostPostLoad (src/Features/Upscaling.cpp:660-692), checked first (LiteShaders hook rule): both call
	// sites must be E8 calls inside the game's code segment that call into it (another plugin's hook would point
	// elsewhere), and the detour target must be in the code segment; otherwise nothing is written and the feature fails.
	void InstallHooks() override
	{
		const auto text = REL::Module::get().segment(REL::Segment::textx);
		const auto base = REL::Module::get().base();
		const auto inText = [&](std::uintptr_t a_addr) { return a_addr >= text.address() && a_addr < text.address() + text.size(); };
		const auto callTarget = [](std::uintptr_t a_site) {
			std::int32_t rel = 0;
			std::memcpy(&rel, reinterpret_cast<const void*>(a_site + 1), sizeof(rel));
			return a_site + 5 + rel;
		};
		const bool isGOG = !GetModuleHandleW(L"steam_api64.dll");  // Bottled :662
		// :667 Select(SE 0xE5, AE 1.6 Steam 0xE2 / GOG 0x133, AE 1.7.99+ 0x133)
		const auto jitterSite = REL::RelocationID(75460, 77245).address() + hook::Select<std::uintptr_t>(0xE5, isGOG ? 0x133 : 0xE2, 0x133);
		const auto postSite = REL::RelocationID(100430, 107148).address() + REL::Relocate(0x1F0, 0x1E7);  // :673
		const auto menuDraw = REL::RelocationID(79947, 82084).address();                                   // :664, Hooks.cpp:1373

		for (const auto [name, site] : { std::pair{ "Main::UpdateJitter", jitterSite }, std::pair{ "Main_PostProcessing", postSite } }) {
			if (!inText(site) || !hook::IsCall(site))
				throw std::runtime_error(std::format("{} site base+{:#x} is not an E8 call in the game's code", name, site - base));
			if (!inText(callTarget(site)))
				throw std::runtime_error(std::format("{} site base+{:#x} calls {:#x}, outside the game's code (another plugin hooks it)", name, site - base, callTarget(site)));
		}
		if (!inText(menuDraw))
			throw std::runtime_error(std::format("MenuManager::DrawInterfaceStart {:#x} is outside the game's code segment", menuDraw));
		if (!hook::detour<MenuManagerDrawInterfaceStart>(menuDraw))
			throw std::runtime_error("MenuManager::DrawInterfaceStart detour refused (see log)");
		hook::CallSite<Main_UpdateJitter>("[ERTemporalAA] Main::UpdateJitter", jitterSite);
		hook::CallSite<Main_PostProcessing>("[ERTemporalAA] Main_PostProcessing", postSite);
		hooksInstalled = true;
		logger::info("[{}] hooks installed; MenuManager::DrawInterfaceStart detour at base+{:#x}", Id(), menuDraw - base);
	}

	void FrameBoundary() override
	{
		++frame;
		const bool loading = MenuOpen(RE::LoadingMenu::MENU_NAME);
		if (wasLoading && !loading)
			historyValid = resolverValid = false;  // new cell or teleport: last frame's image is somewhere else
		wasLoading = loading;
		if (!enabled && history[0].tex)
			DropTextures();
	}

	// ---- Main_UpdateJitter, before the engine's jitter update: take the engine's TAA switch over, or give it back ----
	void BeforeJitter()
	{
		const bool want = (enabled || g_resolver) && !failed && ps && Config::Get().postProcess && !MenuOpen(RE::MainMenu::MENU_NAME) && !MenuOpen(RE::LoadingMenu::MENU_NAME);
		if (want) {
			if (!forcing) {
				savedTemporal = GetTemporal();
				forcing = true;
				historyValid = resolverValid = false;
				logger::info("[{}] active: engine jitter on, vanilla TAA resolve replaced (engine flag was {})", Id(), savedTemporal);
			}
			SetTemporal(true);  // Bottled ConfigureTAA (Upscaling.cpp:1047)
		} else if (forcing) {
			forcing = false;
			SetTemporal(savedTemporal);
			status = "off";
			logger::info("[{}] inactive: engine TAA flag restored to {}", Id(), savedTemporal);
		}
	}

	// ---- Main_PostProcessing, before the image-space chain (vanilla TAA, ISHDR): resolve kMAIN in place ----
	// true = the vanilla TAA resolve must stay off (we or the resolver handled this call); false = nothing resolved a
	// frame that needed it (resolver failed with ER TAA off, targets missing): vanilla TAA resolves it instead of the
	// raw jittered image reaching the screen (0.29.0 review)
	bool Resolve()
	{
		if (SharedData::permutation.RenderToUI || frame == lastFrame)
			return true;  // a menu 3D render or a second call this frame: skipped
		// no main-world camera lately: vanilla TAA resolves it (review ER-8: true shipped the raw jittered frame)
		if (SharedData::CameraAge() > SharedData::kMaxPostCameraAge)
			return false;
		if (CameraCut())
			historyValid = resolverValid = false;  // review ER-7: last frame's image is from another view
		if (g_resolver && ResolveExternal())
			return true;
		if (!enabled)
			return false;  // plumbing kept on for a resolver that did not resolve this frame: nothing of ours to run
		const auto main = D3D::GetTarget(RE::RENDER_TARGETS::kMAIN);
		const auto motion = D3D::GetTarget(RE::RENDER_TARGETS::kMOTION_VECTOR);
		const auto mask = D3D::GetTarget(RE::RENDER_TARGETS::kTEMPORAL_AA_MASK);
		auto*      depth = D3D::DepthSRV();
		if (!main.texture || !main.srv || !motion.texture || !motion.srv || !depth) {
			status = "engine targets missing (kMAIN / motion vectors / depth)";
			return false;
		}
		if (!SameShape(history[0], main.texture) || !SameShape(history[1], main.texture) || !SameShape(prevMotion, motion.texture)) {
			if (!MakeLike(history[0], main.texture, main.srv, true) || !MakeLike(history[1], main.texture, main.srv, true) ||
				!MakeLike(prevMotion, motion.texture, motion.srv, false)) {
				DropTextures();
				status = "history texture creation failed";
				return false;
			}
			historyValid = false;
			D3D11_TEXTURE2D_DESC d{};
			main.texture->GetDesc(&d);
			logger::info("[{}] history {}x{} format {}", Id(), d.Width, d.Height, static_cast<int>(d.Format));
		}
		if (settings.debugView && !SameShape(debug, main.texture) && !MakeLike(debug, main.texture, main.srv, true))
			debug = {};

		PerfOverlay::Scope scope("Post", Id());
		D3D::StateBackup backup;
		auto* c = D3D::context;
		c->OMSetRenderTargets(0, nullptr, nullptr);  // kMAIN / depth / mask may still be bound for output

		D3D11_TEXTURE2D_DESC desc{};
		main.texture->GetDesc(&desc);
		const float w = static_cast<float>(desc.Width), h = static_cast<float>(desc.Height);
		const bool  valid = historyValid && lastFrame + 1 == frame;
		const auto& s = settings;
		params.Update(c, { { 1.0f / w, 1.0f / h, w, h }, { s.historyWeight, static_cast<float>(s.clipMode), s.sharpHistory ? 1.0f : 0.0f, static_cast<float>(s.debugView) },
							 { valid ? 1.0f : 0.0f, kMotionTolerancePx, 0.0f, 0.0f } });
		ID3D11Buffer* cb = params.Get();
		c->PSSetConstantBuffers(0, 1, &cb);
		ID3D11SamplerState* sampler = PostProcess::LinearClamp();
		c->PSSetSamplers(0, 1, &sampler);
		ID3D11ShaderResourceView* srvs[6] = { main.srv, history[current ^ 1].srv.Get(), motion.srv, prevMotion.srv.Get(), depth, mask.srv };
		c->PSSetShaderResources(0, 6, srvs);

		PostProcess::DrawFullscreen(ps.Get(), history[current].rtv.Get(), desc.Width, desc.Height);
		ID3D11Texture2D* show = history[current].tex.Get();
		if (s.debugView && debug.tex) {
			PostProcess::DrawFullscreen(psDebug.Get(), debug.rtv.Get(), desc.Width, desc.Height);
			show = debug.tex.Get();
		}
		c->OMSetRenderTargets(0, nullptr, nullptr);
		ID3D11ShaderResourceView* none[6]{};
		c->PSSetShaderResources(0, 6, none);

		c->CopySubresourceRegion(main.texture, 0, 0, 0, 0, show, 0, nullptr);
		c->CopySubresourceRegion(prevMotion.tex.Get(), 0, 0, 0, 0, motion.texture, 0, nullptr);  // next frame's "last motion"
		RE::BSGraphics::RendererShadowState::GetSingleton()->GetRuntimeData().stateUpdateFlags.set(RE::BSGraphics::ShaderFlags::DIRTY_RENDERTARGET);  // Bottled :1831

		current ^= 1;
		historyValid = true;
		lastFrame = frame;
		lastReset = !valid;
		status = valid ? "running" : "running (history reset this frame)";
		return true;
	}

	// the registered resolver (TemporalHost) on this frame's engine targets; true = it wrote kMAIN
	bool ResolveExternal()
	{
		const auto main = D3D::GetTarget(RE::RENDER_TARGETS::kMAIN);
		const auto motion = D3D::GetTarget(RE::RENDER_TARGETS::kMOTION_VECTOR);
		const auto mask = D3D::GetTarget(RE::RENDER_TARGETS::kTEMPORAL_AA_MASK);
		auto*      depth = RE::BSGraphics::Renderer::GetSingleton()->GetDepthStencilData().depthStencils[RE::RENDER_TARGETS_DEPTHSTENCIL::kMAIN].texture;
		if (!main.texture || !motion.texture || !depth)
			return false;
		D3D11_TEXTURE2D_DESC desc{};
		main.texture->GetDesc(&desc);
		const TemporalHost::Inputs in{ main.texture, motion.texture, mask.texture, d3d_cast<ID3D11Texture2D>(depth), jitterX, jitterY, desc.Width,
			desc.Height, !(resolverValid && resolverFrame + 1 == frame) };
		if (!g_resolver(in))
			return false;
		RE::BSGraphics::RendererShadowState::GetSingleton()->GetRuntimeData().stateUpdateFlags.set(RE::BSGraphics::ShaderFlags::DIRTY_RENDERTARGET);
		resolverValid = true;
		resolverFrame = lastFrame = frame;
		lastReset = in.reset;
		historyValid = false;  // ER TAA's own history did not follow these frames
		status = "resolve owned by NVIDIA DLSS";
		return true;
	}

	bool  hooksInstalled = false;    // InstallHooks completed (TemporalHost::Available)
	bool  forcing = false;           // we own the engine's taaEnabled this frame
	float jitterX = 0.0f, jitterY = 0.0f;  // this frame's engine jitter in pixels (after Main::UpdateJitter)
	std::uint32_t jitterIndex = 0;         // resolver Halton sequence position
	bool inMenuInterface = false;   // inside MenuManager::DrawInterfaceStart
	bool lastReset = true;          // the last resolved frame had no continuous history (TemporalHost::LastFrame)

	bool ResolvedThisFrame() const { return forcing && lastFrame == frame; }

private:
	void DropTextures()
	{
		history[0] = {};
		history[1] = {};
		prevMotion = {};
		debug = {};
		historyValid = false;
	}

	ComPtr<ID3D11PixelShader>              ps, psDebug;
	PostProcess::ConstantBuffer<TAAParams> params;
	Texture                                history[2], prevMotion, debug;
	int                                    current = 0;  // history[current] is written this frame, history[current ^ 1] read
	// review ER-7: a camera cut without a loading screen (1st / 3rd person toggle, kill / dialogue cams, a teleport in
	// the same worldspace) leaves a history from another view: 1-2 ghosted frames. Main camera eye moved more than
	// kCutDistance or turned more than ~45 degrees since the last resolve (trace(R0^T R1) = 1 + 2 cos angle, so the
	// test needs no axis convention). Thresholds stay above a galloping horse / a fast mouse turn at 30 fps.
	static constexpr float kCutDistance = 128.0f;
	static constexpr float kCutTrace = 1.0f + 2.0f * 0.7071f;
	bool CameraCut()
	{
		const auto* camera = RE::Main::WorldRootCamera();
		if (!camera)
			return false;
		const auto& t = camera->world.translate;
		const auto& r = camera->world.rotate;
		float trace = 0.0f;
		for (int i = 0; i < 3; ++i)
			for (int j = 0; j < 3; ++j)
				trace += r.entry[i][j] * cutRotate.entry[i][j];
		// a 1st / 3rd person switch at close zoom can move the eye less than kCutDistance: the camera state id counts too
		const auto* player = RE::PlayerCamera::GetSingleton();
		const int   state = player && player->currentState ? static_cast<int>(player->currentState->id) : -1;
		const bool  cut = cutValid && (t.GetDistance(cutTranslate) > kCutDistance || trace < kCutTrace || state != cutState);
		cutTranslate = t;
		cutRotate = r;
		cutState = state;
		cutValid = true;
		return cut;
	}
	RE::NiPoint3                           cutTranslate{};
	RE::NiMatrix3                          cutRotate{};
	int                                    cutState = -1;
	bool                                   cutValid = false;
	bool                                   historyValid = false;
	bool                                   resolverValid = false;  // the resolver resolved last frame (continuous history)
	std::uint32_t                          resolverFrame = ~0u;
	bool                                   savedTemporal = false;
	bool                                   wasLoading = false;
	bool                                   vanillaFXAA = false;
	bool                                   vanillaTAA = false;
	std::uint32_t                          frame = 0;
	std::uint32_t                          lastFrame = ~0u;  // frame of the last resolve
	const char*                            status = "off";
};

static Feature::Registrar<ERTemporalAA> reg;

namespace
{
	ERTemporalAA& Self() { return Feature::Registrar<ERTemporalAA>::instance; }

	// Bottled Upscaling::Main_UpdateJitter::thunk (Upscaling.cpp:1834-1839)
	void Main_UpdateJitter::thunk(RE::BSGraphics::State* a_state)
	{
		auto& self = Self();
		Reflex::Marker(Reflex::kSimulationEnd);  // the frame's render setup starts here (Reflex.cpp frame shape)
		Reflex::Marker(Reflex::kRenderSubmitStart);
		self.BeforeJitter();
		func(a_state);
		if (self.forcing && a_state && a_state->screenWidth && a_state->screenHeight) {
			const float w = static_cast<float>(a_state->screenWidth), h = static_cast<float>(a_state->screenHeight);
			if (g_resolver) {
				// the resolver gets the spec's 8-phase Halton jitter, not the engine's own sequence (Bottled
				// ConfigureUpscaling :1077-1082); ER TAA's own resolve keeps the engine jitter
				const auto [jx, jy] = JitterOffset(self.jitterIndex++, kJitterPhases);
				a_state->projectionPosScaleX = -2.0f * jx / w;
				a_state->projectionPosScaleY = 2.0f * jy / h;
			}
			// tools/test_dlss_math.py jitter_px (Bottled Upscaling.cpp:1087-1089)
			self.jitterX = -a_state->projectionPosScaleX * w / 2.0f;
			self.jitterY = a_state->projectionPosScaleY * h / 2.0f;
		}
	}

	// Bottled Upscaling::Main_PostProcessing::thunk (Upscaling.cpp:1857-1893), FSR / DLSS path: resolve, then vanilla TAA off
	void Main_PostProcessing::thunk(RE::ImageSpaceManager* a_this, std::uint32_t a2, RE::RENDER_TARGET a_target, void* a4, bool a5)
	{
		auto& self = Self();
		if (!self.forcing || self.inMenuInterface) {
			func(a_this, a2, a_target, a4, a5);
			return;
		}
		bool resolved = false;
		try {
			resolved = self.Resolve();
		} catch (const std::exception& e) {
			self.Fail(std::format("resolve threw: {}", e.what()));  // flag restored at the next jitter update
		}
		if (resolved)
			SetTemporal(false);  // :1878 (method != kTAA): the vanilla ISTemporalAA resolve is skipped
		func(a_this, a2, a_target, a4, a5);  // not resolved: vanilla TAA resolves this frame (no raw jitter on screen)
		SetTemporal(false);                  // :1892
	}

	// Bottled Hooks.cpp:864-874: temporal off while the menus draw (menu 3D gets no jitter), then restored
	void MenuManagerDrawInterfaceStart::thunk(std::int64_t a1)
	{
		auto& self = Self();
		if (g_interfaceStart && self.ResolvedThisFrame())
			g_interfaceStart();  // frame generation captures the frame before the HUD is drawn (the original below)
		if (!self.forcing) {
			func(a1);
			return;
		}
		const bool temporal = GetTemporal();
		SetTemporal(false);
		self.inMenuInterface = true;
		func(a1);
		self.inMenuInterface = false;
		SetTemporal(temporal);
	}
}

// SharedData.cpp: the engine is jittering for us, so per-frame shader noise should animate (the TAA averages it)
bool ERTemporalAA_Active()
{
	return Self().forcing;
}

namespace TemporalHost
{
	void SetResolver(ResolveFn a_fn) { g_resolver = a_fn; }
	bool ResolverActive() { return g_resolver && Self().forcing; }

	std::string WhyUnavailable()
	{
		auto& t = Self();
		if (t.failed)
			return "ER Temporal AA failed: " + t.failReason;
		if (!t.hooksInstalled)
			return "ER Temporal AA hooks not installed (shader replacement off?)";
		if (!Config::Get().postProcess)
			return "post-processing is off (General settings)";
		return {};
	}
	bool Available() { return WhyUnavailable().empty(); }

	void  SetInterfaceStart(InterfaceFn a_fn) { g_interfaceStart = a_fn; }
	bool  PlumbingRan() { return Self().ResolvedThisFrame(); }
	Frame LastFrame()
	{
		auto& t = Self();
		return { t.jitterX, t.jitterY, t.lastReset };
	}
}
