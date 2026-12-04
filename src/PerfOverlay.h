// Performance overlay: a small always-on-top ImGui panel (Config perfOverlay, hotkey perfOverlayKey) for finding
// what limits the frame rate. It shows
//   - frame time / FPS / 1% low and a frame-time graph (Present to Present, CPU clock),
//   - the main thread's frame split at engine milestones (before the world pass, world pass, after it, inside
//     Present) with the draw calls issued in each part; a long Present means the CPU waits for the GPU or a cap,
//   - CPU and GPU time of every LiteShaders pass (D3D11 timestamp queries, read back a few frames late),
//   - one stats line per feature that has one (Feature::DrawOverlayStats).
// Nothing is measured while the overlay is hidden; the draw counters (d3d11 context detours) install the first
// time it is shown, so a session that never opens it runs the game's draw calls untouched.
#pragma once

namespace PerfOverlay
{
	enum class Mark
	{
		kShadowLights,     // AccumulateShadowLights entered (LLF local-shadow detour; inside RenderPlayerView's shadow-light setup)
		kShadowMapsBegin,  // Main::RenderPlayerView -> RenderShadowMaps entered
		kShadowMapsEnd,    // ... returned
		kDepthBegin,       // Main::RenderPlayerView -> RenderDepth (depth prepass) entered
		kDepthEnd,         // ... returned
		kWorldBegin,  // Main::RenderWorld entered (first call of the frame)
		kWorldEnd,    // Main::RenderWorld returned (last call of the frame)
		kPost,        // HDR tonemap pass reached (post chain about to run)
		kTotal
	};

	bool Visible();
	void Toggle();  // any thread (hotkey); applied at the next Present

	// Present hook: around the original Present call
	// last DXGI VRAM sample in MB (process use of the GPU's own memory, the budget Windows grants); polled every 60 frames
	// even with the overlay hidden (NVIDIA Frame Generation's over-budget warning reads it)
	struct VramSample
	{
		double local, budget;
		bool   valid;
	};
	VramSample LastVram();

	void BeforePresent();
	void AfterPresent();
	void SetMark(Mark a_mark);
	std::vector<std::string> Report();
	std::uint32_t DrawCount();  // draws + dispatches counted so far this frame (0 while the counters are off)  // DebugQuery "perf": the shown window's segments (needs the overlay visible)

	// ImGui window; inside the menu's ImGui frame, a_menuOpen = the settings menu is open (overlay movable)
	void Draw(bool a_menuOpen);

	// CPU (and with a_gpu, GPU) time of one pass; a_group and a_name must outlive the program (string literals,
	// Feature::Id()). Passes that issue no GPU work pass a_gpu = false and use no query slot.
	class Scope
	{
	public:
		Scope(const char* a_group, std::string_view a_name, bool a_gpu = true);
		~Scope();
		Scope(const Scope&) = delete;
		Scope& operator=(const Scope&) = delete;

	private:
		const char*      group;
		std::string_view name;
		int              slot = -1;    // GPU query pair, -1 = none
		std::int64_t     cpuStart = 0;  // 0 = not measuring
	};
}
