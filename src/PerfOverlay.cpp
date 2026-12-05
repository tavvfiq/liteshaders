// Performance overlay (see PerfOverlay.h). Render thread only, except Toggle (input thread, atomic).
#include "PerfOverlay.h"

#include "Config.h"
#include "D3D.h"
#include "Feature.h"
#include "Hook.h"
#include "ShaderCompiler.h"
#include "SharedData.h"

#include <dxgi1_4.h>
#include <imgui.h>

namespace
{
	// ---------------- VRAM ----------------
	// DXGI 1.4 QueryVideoMemoryInfo: this process's use of the GPU's own memory (local) and of system RAM the driver
	// spills into (non-local), against the budget Windows grants the process. Over budget = the driver pages resources
	// out to system RAM: stutter. Polled twice a second (cheap call, slow-moving numbers); Windows 10+ only.
	struct Vram
	{
		double local = 0, budget = 0, nonLocal = 0, dedicated = 0;  // GiB
	};
	ComPtr<IDXGIAdapter3>                 g_adapter;
	int                                   g_vramState = 0;  // 0 untried, 1 ok, 2 unavailable
	Vram                                  g_vram;
	std::chrono::steady_clock::time_point g_vramNext{};

	void PollVram()
	{
		const auto now = std::chrono::steady_clock::now();
		if (g_vramState == 2 || now < g_vramNext)
			return;
		g_vramNext = now + std::chrono::milliseconds(500);
		if (g_vramState == 0) {
			ComPtr<IDXGIDevice>  dxgiDevice;
			ComPtr<IDXGIAdapter> adapter;
			DXGI_ADAPTER_DESC    desc{};
			if (!D3D::device || FAILED(D3D::device->QueryInterface(IID_PPV_ARGS(&dxgiDevice))) || FAILED(dxgiDevice->GetAdapter(&adapter)) ||
				FAILED(adapter.As(&g_adapter)) || FAILED(adapter->GetDesc(&desc))) {
				g_vramState = 2;
				logger::info("perf overlay: VRAM query unavailable (no DXGI 1.4 adapter)");
				return;
			}
			g_vram.dedicated = desc.DedicatedVideoMemory / 1073741824.0;
			g_vramState = 1;
			logger::info("perf overlay: VRAM from DXGI, adapter dedicated memory {:.1f} GiB", g_vram.dedicated);
		}
		DXGI_QUERY_VIDEO_MEMORY_INFO local{}, nonLocal{};
		if (FAILED(g_adapter->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &local)) ||
			FAILED(g_adapter->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_NON_LOCAL, &nonLocal))) {
			g_vramState = 2;
			logger::info("perf overlay: QueryVideoMemoryInfo failed; VRAM line off");
			return;
		}
		g_vram.local = local.CurrentUsage / 1073741824.0;
		g_vram.budget = local.Budget / 1073741824.0;
		g_vram.nonLocal = nonLocal.CurrentUsage / 1073741824.0;
	}

	// ---------------- clock ----------------
	std::int64_t Now()
	{
		LARGE_INTEGER t;
		QueryPerformanceCounter(&t);
		return t.QuadPart;
	}
	const double g_msPerTick = [] {
		LARGE_INTEGER f;
		QueryPerformanceFrequency(&f);
		return 1000.0 / static_cast<double>(f.QuadPart);
	}();
	float Ms(std::int64_t a_ticks) { return static_cast<float>(a_ticks * g_msPerTick); }

	std::atomic<bool> g_toggle{ false };
	bool g_measuring = false;  // between AfterPresent and BeforePresent of a measured frame

	// ---------------- draw counters ----------------
	// Function-body detours on the immediate context (same mechanism as the Map/Unmap hooks). Counted only for
	// the engine's context; the engine renders from one thread, so plain counters suffice.
	std::uint32_t g_draws = 0;
	std::uint32_t g_dispatches = 0;
	int g_counterState = 0;  // 0 not installed, 1 ok, 2 failed / skipped

	template <std::size_t Index, class... Args>
	struct Counter
	{
		static void WINAPI thunk(ID3D11DeviceContext* a_this, Args... a_args)
		{
			if (a_this == D3D::context)
				++(Index >= 41 ? g_dispatches : g_draws);
			func(a_this, a_args...);
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	// first time the overlay shows (inside Present on the render thread, so no engine draw is mid-flight here)
	void InstallCounters()
	{
		if (g_counterState)
			return;
		g_counterState = 2;
		constexpr std::array<std::size_t, 8> kSlots{ 12, 13, 20, 21, 39, 40, 41, 42 };
		const auto vtable = *reinterpret_cast<std::uintptr_t**>(D3D::context);
		// two slots sharing one function would be detoured twice and count double
		for (std::size_t i = 0; i < kSlots.size(); ++i)
			for (std::size_t j = i + 1; j < kSlots.size(); ++j)
				if (vtable[kSlots[i]] == vtable[kSlots[j]]) {
					logger::warn("perf overlay: context vtable {} and {} share one function; draw counters off", kSlots[i], kSlots[j]);
					return;
				}
		const bool ok = hook::detour_vfunc<12, Counter<12, UINT, UINT, INT>>(D3D::context) &&                         // DrawIndexed
		                hook::detour_vfunc<13, Counter<13, UINT, UINT>>(D3D::context) &&                              // Draw
		                hook::detour_vfunc<20, Counter<20, UINT, UINT, UINT, INT, UINT>>(D3D::context) &&             // DrawIndexedInstanced
		                hook::detour_vfunc<21, Counter<21, UINT, UINT, UINT, UINT>>(D3D::context) &&                  // DrawInstanced
		                hook::detour_vfunc<39, Counter<39, ID3D11Buffer*, UINT>>(D3D::context) &&                     // DrawIndexedInstancedIndirect
		                hook::detour_vfunc<40, Counter<40, ID3D11Buffer*, UINT>>(D3D::context) &&                     // DrawInstancedIndirect
		                hook::detour_vfunc<41, Counter<41, UINT, UINT, UINT>>(D3D::context) &&                        // Dispatch
		                hook::detour_vfunc<42, Counter<42, ID3D11Buffer*, UINT>>(D3D::context);                       // DispatchIndirect
		g_counterState = ok ? 1 : 2;
		logger::info("perf overlay: draw counters {}", ok ? "installed (8 context detours)" : "FAILED (counts incomplete)");
	}

	// ---------------- frame milestones ----------------
	// marks of the frame being measured: ticks (0 = not reached) and the draw counter at that moment
	struct MarkTime
	{
		std::int64_t  t = 0;
		std::uint32_t draws = 0;
	};
	enum Point { kFrameStart, kShadowLights, kShadowMapsBegin, kShadowMapsEnd, kDepthBegin, kDepthEnd, kWorldBegin, kWorldEnd, kPost, kPresentCall, kPresentReturn, kPoints };
	constexpr const char* kSegmentNames[kPoints - 1] = {
		"Update + pre-cull",   // game update, scripts, AI, physics, pre-cull, water reflections (to the shadow-light setup)
		"Shadow lights + cull",  // shadow-light culling / setup, scene culling (to RenderShadowMaps)
		"Shadow maps",         // Main::RenderShadowMaps (sun cascades + local shadow lights; LLF copy included)
		"Shadow maps -> depth",  // volumetric lighting and anything else before the depth prepass
		"Depth prepass",       // Main::RenderDepth (TerrainBlending included)
		"Masks, precip, z-out",  // shadow masks, precipitation occlusion, z-prepass outputs (to the world pass)
		"World pass",          // Main::RenderWorld (opaque, alpha, LOD, grass, water)
		"World end -> post",   // first person, decals, effects drawn after the world call
		"Post + UI",           // HDR tonemap, LiteShaders post chain, ImageSpace, menus, this overlay
		"Present (waiting)",   // blocked in Present: GPU behind, V-Sync or a frame cap
	};
	std::array<MarkTime, kPoints> g_marks{};

	// ---------------- GPU timestamps ----------------
	constexpr int kFrames = 6;      // frames in flight before a query set is reused
	constexpr int kMaxScopes = 48;  // per frame
	struct ScopeRecord
	{
		const char*      group;
		std::string_view name;
	};
	struct GpuFrame
	{
		ComPtr<ID3D11Query>                             disjoint;
		std::array<ComPtr<ID3D11Query>, kMaxScopes * 2> ts;
		std::vector<ScopeRecord>                        scopes;
		bool                                            pending = false;
	};
	std::array<GpuFrame, kFrames> g_gpu;
	int g_gpuIndex = 0;

	// ---------------- averaging (0.5 s windows) ----------------
	struct Row
	{
		const char*      group;
		std::string_view name;
		double           cpuAcc = 0, gpuAcc = 0;
		bool             seen = false;
		bool             timed = false;  // has GPU timestamps (CPU-only scopes show '-')
		float            cpu = 0, gpu = -1;  // shown values, ms per frame (-1 = no GPU result yet)
	};
	std::vector<Row> g_rows;

	struct Window
	{
		std::int64_t start = 0;
		int          frames = 0, gpuFrames = 0;
		double       total = 0, maxFrame = 0;
		std::array<double, kPoints - 1>        seg{};
		std::array<std::uint64_t, kPoints - 1> segDraws{};
		std::array<int, kPoints - 1>           segFrames{};
		std::uint64_t                          draws = 0, dispatches = 0;
	} g_win;

	struct Shown
	{
		float fps = 0, frame = 0, worst = 0, low1 = 0;
		std::array<float, kPoints - 1>         seg{};
		std::array<std::uint32_t, kPoints - 1> segDraws{};
		std::array<bool, kPoints - 1>          segValid{};
		std::uint32_t                          draws = 0, dispatches = 0;
	} g_shown;

	constexpr int kHistory = 240;
	std::array<float, kHistory> g_history{};
	int g_historyPos = 0, g_historyCount = 0;

	Row& FindRow(const char* a_group, std::string_view a_name)
	{
		for (auto& r : g_rows)
			if (r.group == a_group && r.name == a_name)
				return r;
		return g_rows.emplace_back(Row{ a_group, a_name });
	}

	void CloseWindow(std::int64_t a_now)
	{
		if (g_win.frames) {
			const double n = g_win.frames;
			g_shown.frame = static_cast<float>(g_win.total / n);
			g_shown.fps = g_shown.frame > 0 ? 1000.0f / g_shown.frame : 0;
			g_shown.worst = static_cast<float>(g_win.maxFrame);
			for (int s = 0; s < kPoints - 1; ++s) {
				g_shown.segValid[s] = g_win.segFrames[s] > 0;
				g_shown.seg[s] = g_shown.segValid[s] ? static_cast<float>(g_win.seg[s] / g_win.segFrames[s]) : 0;
				g_shown.segDraws[s] = g_shown.segValid[s] ? static_cast<std::uint32_t>(g_win.segDraws[s] / g_win.segFrames[s]) : 0;
			}
			g_shown.draws = static_cast<std::uint32_t>(g_win.draws / g_win.frames);
			g_shown.dispatches = static_cast<std::uint32_t>(g_win.dispatches / g_win.frames);
			// 1% low over the graph history: the 99th percentile frame time
			std::vector<float> sorted(g_history.begin(), g_history.begin() + g_historyCount);
			if (!sorted.empty()) {
				const auto k = std::min(sorted.size() - 1, sorted.size() * 99 / 100);
				std::nth_element(sorted.begin(), sorted.begin() + k, sorted.end());
				g_shown.low1 = sorted[k] > 0 ? 1000.0f / sorted[k] : 0;
			}
			std::erase_if(g_rows, [](const Row& r) { return !r.seen; });  // pass stopped running
			for (auto& r : g_rows) {
				r.cpu = static_cast<float>(r.cpuAcc / n);
				r.gpu = r.timed && g_win.gpuFrames ? static_cast<float>(r.gpuAcc / g_win.gpuFrames) : -1;
				r.cpuAcc = r.gpuAcc = 0;
				r.seen = false;
			}
		}
		g_win = {};
		g_win.start = a_now;
	}

	// a frame's query set came round again: read it if the GPU finished it, otherwise drop it (never stall)
	void CollectGpu(GpuFrame& a_frame)
	{
		if (!a_frame.pending)
			return;
		a_frame.pending = false;
		auto* c = D3D::context;
		D3D11_QUERY_DATA_TIMESTAMP_DISJOINT dj{};
		if (c->GetData(a_frame.disjoint.Get(), &dj, sizeof(dj), D3D11_ASYNC_GETDATA_DONOTFLUSH) != S_OK || dj.Disjoint || !dj.Frequency)
			return;
		std::vector<float> results(a_frame.scopes.size(), -1.0f);
		for (std::size_t i = 0; i < a_frame.scopes.size(); ++i) {
			UINT64 begin = 0, end = 0;
			if (c->GetData(a_frame.ts[i * 2].Get(), &begin, sizeof(begin), D3D11_ASYNC_GETDATA_DONOTFLUSH) != S_OK ||
				c->GetData(a_frame.ts[i * 2 + 1].Get(), &end, sizeof(end), D3D11_ASYNC_GETDATA_DONOTFLUSH) != S_OK)
				return;  // incomplete: drop the frame rather than mix partial results
			results[i] = end >= begin ? static_cast<float>((end - begin) * 1000.0 / dj.Frequency) : 0.0f;
		}
		for (std::size_t i = 0; i < results.size(); ++i)
		{
			auto& row = FindRow(a_frame.scopes[i].group, a_frame.scopes[i].name);
			row.gpuAcc += results[i];
			row.timed = true;
		}
		++g_win.gpuFrames;
	}

	ID3D11Query* Query(ComPtr<ID3D11Query>& a_slot, D3D11_QUERY a_type)
	{
		if (!a_slot) {
			const D3D11_QUERY_DESC desc{ a_type, 0 };
			D3D::device->CreateQuery(&desc, &a_slot);
		}
		return a_slot.Get();
	}

	// frame finished (Present returned): fold its timings into the window
	void FinishFrame(std::int64_t a_now)
	{
		g_marks[kPresentReturn] = { a_now, g_draws };
		const float frame = Ms(a_now - g_marks[kFrameStart].t);
		g_history[g_historyPos] = frame;
		g_historyPos = (g_historyPos + 1) % kHistory;
		g_historyCount = std::min(g_historyCount + 1, kHistory);
		++g_win.frames;
		g_win.total += frame;
		g_win.maxFrame = std::max<double>(g_win.maxFrame, frame);
		g_win.draws += g_draws;
		g_win.dispatches += g_dispatches;
		// segments between consecutive reached marks; a skipped mark merges into the segment before it
		int from = kFrameStart;
		for (int p = kFrameStart + 1; p < kPoints; ++p) {
			if (!g_marks[p].t || g_marks[p].t < g_marks[from].t)
				continue;
			g_win.seg[from] += Ms(g_marks[p].t - g_marks[from].t);
			g_win.segDraws[from] += g_marks[p].draws - g_marks[from].draws;
			++g_win.segFrames[from];
			from = p;
		}
	}

	void Cell(const char* a_fmt, float a_value)
	{
		ImGui::TableNextColumn();
		if (a_value < 0)
			ImGui::TextDisabled("-");
		else
			ImGui::Text(a_fmt, a_value);
	}
}

namespace PerfOverlay
{
	bool Visible() { return Config::Get().perfOverlay; }
	void Toggle() { g_toggle = true; }

	void SetMark(Mark a_mark)
	{
		if (!g_measuring)
			return;
		int p = kPost;
		switch (a_mark) {
		case Mark::kShadowLights: p = kShadowLights; break;
		case Mark::kShadowMapsBegin: p = kShadowMapsBegin; break;
		case Mark::kShadowMapsEnd: p = kShadowMapsEnd; break;
		case Mark::kDepthBegin: p = kDepthBegin; break;
		case Mark::kDepthEnd: p = kDepthEnd; break;
		case Mark::kWorldBegin: p = kWorldBegin; break;
		case Mark::kWorldEnd: p = kWorldEnd; break;
		default: break;
		}
		const bool last = p == kWorldEnd || p == kShadowMapsEnd || p == kDepthEnd;
		if (!last && g_marks[p].t)
			return;  // first call of the frame only (menus can run the tonemap again, cubemaps re-enter culling)
		g_marks[p] = { Now(), g_draws };
	}

	std::uint32_t DrawCount() { return g_draws; }

	std::vector<std::string> Report()
	{
		std::vector<std::string> out;
		if (!g_measuring) {
			out.emplace_back("  perf overlay hidden: no measurements (show it to measure)");
			return out;
		}
		const auto& s = g_shown;
		out.push_back(std::format("  frame {:.2f} ms ({:.1f} FPS), worst {:.2f} ms, draws {}, dispatches {}", s.frame, s.fps, s.worst, s.draws, s.dispatches));
		for (int i = 0; i < kPoints - 1; ++i)
			if (s.segValid[i])
				out.push_back(std::format("  {:<22} {:7.2f} ms  {:6} draws", kSegmentNames[i], s.seg[i], s.segDraws[i]));
		// feature scopes, as the overlay table shows them (0.5 s averages; GPU -1 = no timestamp result yet)
		for (const auto& r : g_rows)  // a scope that stopped running is erased at the next 0.5 s window
			out.push_back(std::format("  [{}] {:<28} cpu {:6.3f} ms  gpu {}", r.group, r.name, r.cpu,
				r.timed && r.gpu >= 0 ? std::format("{:6.3f} ms", r.gpu) : std::string("-")));
		return out;
	}

	void BeforePresent()
	{
		if (!g_measuring)
			return;
		g_marks[kPresentCall] = { Now(), g_draws };
		auto& f = g_gpu[g_gpuIndex];
		D3D::context->End(f.disjoint.Get());
		f.pending = true;
		g_gpuIndex = (g_gpuIndex + 1) % kFrames;
	}

	VramSample LastVram() { return { g_vram.local * 1024.0, g_vram.budget * 1024.0, g_vramState == 1 && g_vram.budget > 0.0 }; }

	void AfterPresent()
	{
		// VRAM for features that read it with the overlay hidden (PollVram itself is capped at twice a second)
		static std::uint32_t frames = 0;
		if (++frames % 60 == 0)
			PollVram();
		const auto now = Now();
		if (g_measuring)
			FinishFrame(now);
		g_measuring = false;

		if (g_toggle.exchange(false)) {
			Config::Get().perfOverlay = !Config::Get().perfOverlay;
			logger::debug("perf overlay: {}", Visible() ? "shown" : "hidden");
		}
		if (!Visible() || !D3D::context) {
			g_win = {};
			return;
		}
		InstallCounters();
		if (!g_win.start)
			g_win.start = now;
		else if (Ms(now - g_win.start) >= 500.0f)
			CloseWindow(now);

		auto& f = g_gpu[g_gpuIndex];
		CollectGpu(f);
		if (!Query(f.disjoint, D3D11_QUERY_TIMESTAMP_DISJOINT))
			return;
		f.scopes.clear();
		D3D::context->Begin(f.disjoint.Get());
		g_marks = {};
		g_draws = g_dispatches = 0;
		g_marks[kFrameStart] = { now, 0 };
		g_measuring = true;
	}

	Scope::Scope(const char* a_group, std::string_view a_name, bool a_gpu) :
		group(a_group), name(a_name)
	{
		if (!g_measuring)
			return;
		auto& f = g_gpu[g_gpuIndex];
		const int i = static_cast<int>(f.scopes.size());
		if (a_gpu && i < kMaxScopes && Query(f.ts[i * 2], D3D11_QUERY_TIMESTAMP) && Query(f.ts[i * 2 + 1], D3D11_QUERY_TIMESTAMP)) {
			f.scopes.push_back({ a_group, a_name });
			D3D::context->End(f.ts[i * 2].Get());
			slot = i;
		}
		cpuStart = Now();
	}

	Scope::~Scope()
	{
		if (!cpuStart || !g_measuring)
			return;
		if (slot >= 0)
			D3D::context->End(g_gpu[g_gpuIndex].ts[slot * 2 + 1].Get());
		auto& row = FindRow(group, name);
		row.cpuAcc += Ms(Now() - cpuStart);
		row.seen = true;
	}

	void Draw(bool a_menuOpen)
	{
		if (!Visible())
			return;
		ImGui::SetNextWindowPos({ 10, 10 }, ImGuiCond_FirstUseEver);
		ImGui::SetNextWindowBgAlpha(0.7f);
		ImGuiWindowFlags flags = ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_AlwaysAutoResize |
		                         ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoNav | ImGuiWindowFlags_NoCollapse;
		if (!a_menuOpen)
			flags |= ImGuiWindowFlags_NoInputs;
		if (!ImGui::Begin("LiteShaders perf###LiteShadersPerf", nullptr, flags)) {
			ImGui::End();
			return;
		}
		const auto& s = g_shown;
		ImGui::Text("%.1f FPS  %.2f ms  |  1%% low %.1f FPS  |  worst %.1f ms", s.fps, s.frame, s.low1, s.worst);
		float scale = 0;
		for (int i = 0; i < g_historyCount; ++i)
			scale = std::max(scale, g_history[i]);
		ImGui::PlotLines("##frames", g_history.data(), g_historyCount, g_historyCount < kHistory ? 0 : g_historyPos, nullptr, 0.0f,
			std::max(scale * 1.1f, 20.0f), { 360, 50 });

		PollVram();
		if (g_vramState == 1) {
			const auto& v = g_vram;
			const float use = v.budget > 0 ? static_cast<float>(v.local / v.budget) : 0.0f;
			const ImVec4 colour = use > 0.95f ? ImVec4{ 1, 0.4f, 0.4f, 1 } : use > 0.85f ? ImVec4{ 1, 0.8f, 0.4f, 1 } : ImVec4{ 0.7f, 1, 0.7f, 1 };
			ImGui::TextColored(colour, "VRAM %.2f / %.2f GiB budget (%.0f%%, GPU %.1f GiB)  |  shared RAM %.2f GiB", v.local, v.budget, use * 100.0f,
				v.dedicated, v.nonLocal);
			if (use > 0.95f)
				ImGui::TextColored({ 1, 0.4f, 0.4f, 1 }, "At the VRAM budget: the driver pages to system RAM (stutter)");
		}

		ImGui::SeparatorText("Main thread (ms, draw calls per frame)");
		if (ImGui::BeginTable("##segments", 3, ImGuiTableFlags_SizingFixedFit)) {
			for (int i = 0; i < kPoints - 1; ++i) {
				if (!s.segValid[i])
					continue;
				ImGui::TableNextColumn();
				ImGui::TextUnformatted(kSegmentNames[i]);
				Cell("%6.2f", s.seg[i]);
				ImGui::TableNextColumn();
				if (g_counterState == 1 && i != kPresentCall)
					ImGui::Text("%u", s.segDraws[i]);
			}
			ImGui::EndTable();
		}
		if (g_counterState == 1)
			ImGui::Text("Draw calls %u, dispatches %u", s.draws, s.dispatches);
		else
			ImGui::TextDisabled("draw counters unavailable (see log)");
		const auto wu = SharedData::WorldUploads();  // this frame (overlay draws before Present)
		const auto age = SharedData::CameraAge();
		ImGui::Text("Camera uploads in world pass %u, camera changes %u, pass ends on %s (post uses first), age %d", wu.uploads, wu.cameraChanges,
			wu.lastDiffersFromFirst ? "another camera" : "first camera", age == ~0u ? -1 : static_cast<int>(age));
		if (s.frame > 0) {
			const float wait = s.segValid[kPresentCall] ? s.seg[kPresentCall] : 0;
			if (wait > 0.2f * s.frame)
				ImGui::TextColored({ 1, 0.8f, 0.4f, 1 }, "Waits %.1f ms in Present: GPU-bound, V-Sync or a frame cap", wait);
			else
				ImGui::TextColored({ 0.5f, 0.8f, 1, 1 }, "CPU-bound: main thread busy %.0f%% of the frame", 100.0f * (s.frame - wait) / s.frame);
		}
		if (const auto pending = ShaderCompiler::Pending())
			ImGui::TextColored({ 1, 0.5f, 0.5f, 1 }, "Shaders compiling: %zu (stutter until done)", pending);

		if (!g_rows.empty()) {
			ImGui::SeparatorText("LiteShaders passes (ms per frame)");
			if (ImGui::BeginTable("##passes", 3, ImGuiTableFlags_SizingFixedFit)) {
				ImGui::TableSetupColumn("Pass");
				ImGui::TableSetupColumn("CPU");
				ImGui::TableSetupColumn("GPU");
				ImGui::TableHeadersRow();
				float cpu = 0, gpu = 0;
				int hidden = 0;
				for (const auto& r : g_rows) {
					cpu += r.cpu;
					gpu += std::max(r.gpu, 0.0f);
					if (r.cpu < 0.01f && r.gpu < 0.01f) {
						++hidden;  // per-frame bookkeeping of idle features
						continue;
					}
					ImGui::TableNextColumn();
					ImGui::Text("%s %.*s", r.group, static_cast<int>(r.name.size()), r.name.data());
					Cell("%5.2f", r.cpu);
					Cell("%5.2f", r.gpu);
				}
				ImGui::TableNextColumn();
				ImGui::Text("Total (%d under 0.01 ms hidden)", hidden);
				Cell("%5.2f", cpu);
				Cell("%5.2f", gpu);
				ImGui::EndTable();
			}
		}

		bool header = false;
		for (auto* f : Feature::All()) {
			if (!f->enabled || f->failed)
				continue;
			ImGui::PushID(f);
			if (!header) {
				ImGui::SeparatorText("Features");
				header = true;
			}
			try {
				f->DrawOverlayStats();
			} catch (const std::exception& e) {
				ImGui::TextDisabled("%.*s: %s", static_cast<int>(f->Id().size()), f->Id().data(), e.what());
			}
			ImGui::PopID();
		}
		ImGui::End();
	}
}
