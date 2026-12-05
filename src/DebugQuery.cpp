// DebugQuery (see DebugQuery.h): a file-based command channel so the running game can be inspected and A/B-tested
// without probe builds. Only active while the debug log is on. Everything runs on the render thread (Present / draw
// hooks), so engine and D3D state are read where they are valid.
#include "DebugQuery.h"
#include "Profiler.h"

#include "Config.h"
#include "D3D.h"
#include "Feature.h"
#include "Features/DLSS.h"
#include "Features/FrameGeneration.h"
#include "Features/ERGIVolume.h"
#include "Features/GrassOptimizations.h"
#include "Features/ReverseZ.h"
#include "PerfOverlay.h"
#include "ShaderCache.h"

#include <fstream>

std::string LLFDebugFrame();  // Features/LightLimitFix.cpp

namespace DebugQuery
{
	namespace
	{
		namespace fs = std::filesystem;

		fs::path Dir()
		{
			static const fs::path dir = [] {
				auto d = SKSE::log::log_directory();
				return d ? *d : fs::path{};
			}();
			return dir;
		}

		// ---------------- output ----------------
		std::vector<std::string> g_out;  // answer lines for this poll, appended to the out file
		void Out(std::string a_line) { g_out.push_back(std::move(a_line)); }
		void Flush()
		{
			if (g_out.empty())
				return;
			std::ofstream f(Dir() / "LiteShaders_query_out.txt", std::ios::app);
			for (auto& l : g_out)
				f << l << '\n';
			g_out.clear();
		}

		// ---------------- texture dumps (DDS with a DX10 header, raw texels) ----------------
		std::uint32_t BytesPerPixel(DXGI_FORMAT a_f)
		{
			switch (a_f) {
			case DXGI_FORMAT_R32G32B32A32_FLOAT: case DXGI_FORMAT_R32G32B32A32_TYPELESS: return 16;
			case DXGI_FORMAT_R16G16B16A16_FLOAT: case DXGI_FORMAT_R16G16B16A16_UNORM: case DXGI_FORMAT_R16G16B16A16_TYPELESS:
			case DXGI_FORMAT_R32G32_FLOAT: case DXGI_FORMAT_R32G8X24_TYPELESS: case DXGI_FORMAT_D32_FLOAT_S8X24_UINT:
			case DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS: return 8;
			case DXGI_FORMAT_R8G8B8A8_UNORM: case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB: case DXGI_FORMAT_R8G8B8A8_TYPELESS:
			case DXGI_FORMAT_B8G8R8A8_UNORM: case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB: case DXGI_FORMAT_B8G8R8A8_TYPELESS:
			case DXGI_FORMAT_R10G10B10A2_UNORM: case DXGI_FORMAT_R10G10B10A2_TYPELESS: case DXGI_FORMAT_R11G11B10_FLOAT:
			case DXGI_FORMAT_R16G16_FLOAT: case DXGI_FORMAT_R16G16_UNORM: case DXGI_FORMAT_R16G16_SNORM: case DXGI_FORMAT_R16G16_TYPELESS:
			case DXGI_FORMAT_R32_FLOAT: case DXGI_FORMAT_R32_TYPELESS: case DXGI_FORMAT_D32_FLOAT: case DXGI_FORMAT_R24G8_TYPELESS:
			case DXGI_FORMAT_D24_UNORM_S8_UINT: case DXGI_FORMAT_R24_UNORM_X8_TYPELESS: case DXGI_FORMAT_R8G8B8A8_SNORM: return 4;
			case DXGI_FORMAT_R16_FLOAT: case DXGI_FORMAT_R16_UNORM: case DXGI_FORMAT_R8G8_UNORM: case DXGI_FORMAT_R16_TYPELESS: return 2;
			case DXGI_FORMAT_R8_UNORM: case DXGI_FORMAT_R8_TYPELESS: return 1;
			default: return 0;
			}
		}

		void DumpTexture(ID3D11Texture2D* a_tex, const std::string& a_name)
		{
			if (!a_tex) {
				Out(std::format("dump {}: no texture", a_name));
				return;
			}
			D3D11_TEXTURE2D_DESC d{};
			a_tex->GetDesc(&d);
			const auto bpp = BytesPerPixel(d.Format);
			if (!bpp || d.SampleDesc.Count != 1) {
				Out(std::format("dump {}: format {} / {} samples not supported", a_name, static_cast<int>(d.Format), d.SampleDesc.Count));
				return;
			}
			D3D11_TEXTURE2D_DESC s = d;
			s.MipLevels = 1;
			s.ArraySize = 1;
			s.Usage = D3D11_USAGE_STAGING;
			s.BindFlags = 0;
			s.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
			s.MiscFlags = 0;
			ComPtr<ID3D11Texture2D> staging;
			if (FAILED(D3D::device->CreateTexture2D(&s, nullptr, &staging))) {
				Out(std::format("dump {}: staging texture refused", a_name));
				return;
			}
			D3D::context->CopySubresourceRegion(staging.Get(), 0, 0, 0, 0, a_tex, 0, nullptr);
			D3D11_MAPPED_SUBRESOURCE m{};
			if (FAILED(D3D::context->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &m))) {
				Out(std::format("dump {}: map failed", a_name));
				return;
			}
			fs::create_directories(Dir() / "LiteShaders_dumps");
			const auto path = Dir() / "LiteShaders_dumps" / (a_name + ".dds");
			std::ofstream f(path, std::ios::binary);
			// DDS_HEADER (124 bytes) + DDS_HEADER_DXT10 (20 bytes): flags caps|height|width|pixelformat|pitch, fourCC DX10
			std::uint32_t h[31]{};
			h[0] = 124;
			h[1] = 0x1 | 0x2 | 0x4 | 0x1000 | 0x8;
			h[2] = d.Height;
			h[3] = d.Width;
			h[4] = d.Width * bpp;
			h[18] = 32;             // pixel format size
			h[19] = 0x4;            // DDPF_FOURCC
			h[20] = '0' << 24 | '1' << 16 | 'X' << 8 | 'D';  // "DX10"
			h[26] = 0x1000;         // DDSCAPS_TEXTURE
			const std::uint32_t dx10[5]{ static_cast<std::uint32_t>(d.Format), 3 /* TEXTURE2D */, 0, 1, 0 };
			f.write("DDS ", 4);
			f.write(reinterpret_cast<const char*>(h), sizeof(h));
			f.write(reinterpret_cast<const char*>(dx10), sizeof(dx10));
			for (UINT y = 0; y < d.Height; ++y)
				f.write(static_cast<const char*>(m.pData) + static_cast<std::size_t>(y) * m.RowPitch, static_cast<std::streamsize>(d.Width) * bpp);
			D3D::context->Unmap(staging.Get(), 0);
			Out(std::format("dump {}: {}x{} format {} -> {}", a_name, d.Width, d.Height, static_cast<int>(d.Format), path.string()));
		}

		// ---------------- queued captures ----------------
		struct Capture
		{
			std::string point;  // fp / post / present
			bool        depth = false;
			int         index = 0;  // RENDER_TARGET or depth-stencil index; -1 = swap-chain back buffer
			std::string name;
			int         count = 1;  // "xN": N consecutive occurrences of the point (name gets _1.._N)
			int         taken = 0;
		};
		std::vector<Capture> g_captures;
		int                  g_llfFrames = 0;
		int                  g_profFrames = 0, g_profTotal = 0;  // "prof N": frames left / total
		std::uint64_t        g_profTsc = 0;
		std::int64_t         g_profQpc = 0;

		std::int64_t Qpc()
		{
			LARGE_INTEGER v;
			QueryPerformanceCounter(&v);
			return v.QuadPart;
		}

		void ProfReport()
		{
			LARGE_INTEGER freq;
			QueryPerformanceFrequency(&freq);
			const double seconds = static_cast<double>(Qpc() - g_profQpc) / freq.QuadPart;
			const double tscPerMs = static_cast<double>(__rdtsc() - g_profTsc) / (seconds * 1000.0);
			const double frames = g_profTotal, frameMs = seconds * 1000.0 / frames;
			Out(std::format("prof: {} frames, {:.2f} ms per frame (includes the timers' own cost)", g_profTotal, frameMs));
			double ours = 0;
			for (int c = 1; c < Prof::kCount; ++c)
				ours += Prof::g_ticks[c] / tscPerMs / frames;
			Out(std::format("  LiteShaders per-draw / per-object hook code: {:.2f} ms per frame ({:.1f}% of the frame)", ours, 100.0 * ours / frameMs));
			for (int c = 0; c < Prof::kCount; ++c)
				Out(std::format("  {:<30} {:7.3f} ms  {:8.0f} calls  {:6.2f} us/call", Prof::kNames[c], Prof::g_ticks[c] / tscPerMs / frames,
					Prof::g_calls[c] / frames, Prof::g_calls[c] ? Prof::g_ticks[c] / tscPerMs * 1000.0 / Prof::g_calls[c] : 0.0));
		}  // "llf N": frames left to log the LLF light list / local shadow cache

		const std::pair<const char*, RE::RENDER_TARGETS::RENDER_TARGET> kTargets[] = {
			{ "main", RE::RENDER_TARGETS::kMAIN }, { "maincopy", RE::RENDER_TARGETS::kMAIN_COPY },
			{ "motion", RE::RENDER_TARGETS::kMOTION_VECTOR }, { "normal", RE::RENDER_TARGETS::kNORMAL_TAAMASK_SSRMASK },
			{ "taamask", RE::RENDER_TARGETS::kTEMPORAL_AA_MASK }, { "framebuffer", RE::RENDER_TARGETS::kFRAMEBUFFER },
		};

		// ---------------- draw recording ----------------
		enum class Rec { kOff, kArmed, kRecording };
		Rec         g_rec = Rec::kOff;
		bool        g_recFirstPersonOnly = true;
		std::size_t g_recMax = 64;
		std::size_t g_recSeen = 0;

		// per recorded draw: GPU pipeline statistics + occlusion samples, from this draw's SetDirtyStates to the next
		// one (shows whether a draw's triangles die in clipping / culling or in the depth test)
		struct DrawQuery
		{
			std::size_t          draw = 0;
			ComPtr<ID3D11Query>  stats, occlusion;
		};
		std::vector<DrawQuery> g_queries;
		bool                   g_queryOpen = false;

		void EndOpenQuery()
		{
			if (!g_queryOpen || g_queries.empty())
				return;
			D3D::context->End(g_queries.back().stats.Get());
			D3D::context->End(g_queries.back().occlusion.Get());
			g_queryOpen = false;
		}

		void ReportQueries()
		{
			EndOpenQuery();
			D3D::context->Flush();
			for (auto& q : g_queries) {
				D3D11_QUERY_DATA_PIPELINE_STATISTICS s{};
				UINT64 samples = 0;
				bool   ok = false;
				for (int spin = 0; spin < 20000; ++spin) {  // debug only: wait for the GPU (bounded)
					if (D3D::context->GetData(q.stats.Get(), &s, sizeof(s), 0) == S_OK &&
						D3D::context->GetData(q.occlusion.Get(), &samples, sizeof(samples), 0) == S_OK) {
						ok = true;
						break;
					}
					std::this_thread::yield();
				}
				Out(ok ? std::format("  gpu draw {}: IA verts {} prims {} | VS {} | clipper in {} out {} | PS {} | depth-passed samples {}",
							 q.draw, s.IAVertices, s.IAPrimitives, s.VSInvocations, s.CInvocations, s.CPrimitives, s.PSInvocations, samples) :
				         std::format("  gpu draw {}: no result", q.draw));
			}
			g_queries.clear();
		}

		// CameraViewProj (c8) and CameraPosAdjust (c40) as the GPU sees them: copy of the bound VS b12 at this point
		std::string BoundPerFrame()
		{
			ID3D11Buffer* cb = nullptr;
			D3D::context->VSGetConstantBuffers(12, 1, &cb);
			if (!cb)
				return "none";
			D3D11_BUFFER_DESC d{};
			cb->GetDesc(&d);
			D3D11_BUFFER_DESC s{ d.ByteWidth, D3D11_USAGE_STAGING, 0, D3D11_CPU_ACCESS_READ, 0, 0 };
			ComPtr<ID3D11Buffer> staging;
			std::string          out = "copy refused";
			if (d.ByteWidth >= 176 * 4 && SUCCEEDED(D3D::device->CreateBuffer(&s, nullptr, &staging))) {
				D3D::context->CopyResource(staging.Get(), cb);
				D3D11_MAPPED_SUBRESOURCE m{};
				if (SUCCEEDED(D3D::context->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &m))) {
					const auto* f = static_cast<const float*>(m.pData);
					out = std::format("posAdjust {:.4g} {:.4g} {:.4g} | viewProj", f[160], f[161], f[162]);
					for (int i = 0; i < 16; ++i)
						out += std::format("{}{:.5g}", i % 4 ? " " : (i ? " | " : " "), f[32 + i]);
					D3D::context->Unmap(staging.Get(), 0);
				}
			}
			cb->Release();
			return out;
		}

		// ---------------- commands ----------------
		void SetFeature(Feature* a_f, const std::function<void()>& a_change)
		{
			std::vector<std::pair<std::string, std::string>> before, after;  // Menu.cpp WithDefineCheck
			a_f->ShaderDefines(before);
			const bool was = a_f->enabled;
			a_change();
			a_f->ShaderDefines(after);
			if ((was != a_f->enabled && !after.empty()) || before != after) {
				ShaderCache::Clear();
				Out("  shader defines changed: replaced shaders rebuild");
			}
		}

		void Run(const std::string& a_line)
		{
			std::istringstream in(a_line);
			std::vector<std::string> a;
			for (std::string w; in >> w;)
				a.push_back(w);
			if (a.empty() || a[0].starts_with('#'))
				return;
			Out(std::format("> {}", a_line));
			const auto& cmd = a[0];
			if (cmd == "help") {
				Out("  features | get <Id> | toggle <Id> on|off | set <Id> <key> <json value>");
				Out("  draws [fp|all] [max]   (next full frame; fp = first-person depth range or inside RenderFirstPersonView)");
				Out("  rt <main|maincopy|motion|normal|taamask|framebuffer|index> [fp|post|present|drawN]   (default post)");
				Out("     drawN = just before draw N of the next \"draws\" recording (queue it with the draws command)");
				Out("  depth <index> [fp|post|present]   (0 main, 1 main copy, 7 post-zprepass copy)");
				Out("  screenshot   (back buffer at present, UI included)");
				Out("  rt/depth ... <point> xN   N consecutive frames (names _1.._N)");
				Out("  llf [frames]   log the LLF light list and local shadow cache every frame");
				Out("  grass   Grass Optimizations: resident grass meshes (instances, model bound centre z / radius, canopy height)");
				Out("  gi [dump]   ER GI Volume status, inputs, volume origin, lights / rooms seen; dump = ground colour map to gi_ground.dds");
				Out("  dlss   NVIDIA DLSS status: NGX, DLAA feature size / flags / preset, evaluates, loaded nvngx_dlss.dll");
				Out("  fg     NVIDIA Frame Generation status: startup decision, Streamline, proxy memory, DLSS-G state; 'fg dump' writes its inputs");
				Out("  perf   perf overlay window: frame time and main-thread stage segments (overlay must be visible)");
				Out("  prof [frames]   CPU time of LiteShaders' own code in the per-draw / per-object hooks");
			} else if (cmd == "features") {
				for (auto* f : Feature::All())
					Out(std::format("  {} enabled {} failed {}{}", f->Id(), f->enabled, f->failed, f->failed ? " (" + f->failReason + ")" : ""));
			} else if ((cmd == "get" || cmd == "toggle" || cmd == "set") && a.size() >= 2) {
				auto* f = Feature::Find(a[1]);
				if (!f) {
					Out("  no such feature (see: features)");
				} else if (cmd == "get") {
					nlohmann::json j;
					f->SaveSettings(j);
					Out(std::format("  {} enabled {} {}", f->Id(), f->enabled, j.dump()));
				} else if (cmd == "toggle" && a.size() >= 3) {
					SetFeature(f, [&] { f->enabled = a[2] == "on" || a[2] == "1" || a[2] == "true"; });
					Out(std::format("  {} enabled {}", f->Id(), f->enabled));
				} else if (cmd == "set" && a.size() >= 4) {
					const auto value = a_line.substr(a_line.find(a[2], a_line.find(a[1]) + a[1].size()) + a[2].size());
					try {
						nlohmann::json j;
						f->SaveSettings(j);
						j[a[2]] = nlohmann::json::parse(value);
						SetFeature(f, [&] { f->LoadSettings(j); f->Sanitize(); });
						nlohmann::json now;
						f->SaveSettings(now);
						Out(std::format("  {} {} = {}", f->Id(), a[2], now.contains(a[2]) ? now[a[2]].dump() : "(not a setting)"));
					} catch (const std::exception& e) {
						Out(std::format("  bad value: {}", e.what()));
					}
				} else {
					Out("  missing argument (see: help)");
				}
			} else if (cmd == "draws") {
				g_recFirstPersonOnly = a.size() < 2 || a[1] != "all";
				g_recMax = a.size() >= 3 ? std::clamp<std::size_t>(std::stoul(a[2]), 1, 4096) : 64;
				g_rec = Rec::kArmed;
				Out("  recording the next frame");
			} else if ((cmd == "rt" || cmd == "depth") && a.size() >= 2) {
				Capture c{ a.size() >= 3 ? a[2] : "post", cmd == "depth", -1, {} };
				if (c.depth) {
					c.index = std::atoi(a[1].c_str());
				} else {
					for (const auto& [n, t] : kTargets)
						if (a[1] == n)
							c.index = t;
					if (c.index < 0 && std::isdigit(static_cast<unsigned char>(a[1][0])))
						c.index = std::atoi(a[1].c_str());
				}
				const bool drawPoint = c.point.starts_with("draw") && c.point.size() > 4;  // drawN: before draw N of a "draws" recording
				if (c.index < 0 || (c.point != "fp" && c.point != "post" && c.point != "present" && !drawPoint)) {
					Out("  bad target or point (see: help)");
				} else {
					c.name = std::format("{}_{}_{}", cmd, a[1], c.point);
					if (a.size() >= 4 && a[3].starts_with('x'))
						c.count = std::clamp(std::atoi(a[3].c_str() + 1), 1, 60);
					g_captures.push_back(c);
					Out(std::format("  queued {} at {}{}", c.name, c.point, c.count > 1 ? std::format(" x{} consecutive", c.count) : ""));
				}
			} else if (cmd == "prof") {
				g_profTotal = g_profFrames = a.size() >= 2 ? std::clamp(std::atoi(a[1].c_str()), 1, 600) : 60;
				std::fill(std::begin(Prof::g_ticks), std::end(Prof::g_ticks), 0);
				std::fill(std::begin(Prof::g_calls), std::end(Prof::g_calls), 0);
				Prof::g_thread = GetCurrentThreadId();
				Prof::g_top = nullptr;
				g_profTsc = __rdtsc();
				g_profQpc = Qpc();
				Prof::g_on = true;
				Out(std::format("  profiling LiteShaders hook code for {} frames", g_profFrames));
			} else if (cmd == "perf") {
				for (auto& l : PerfOverlay::Report())
					Out(std::move(l));
			} else if (cmd == "llf") {
				g_llfFrames = a.size() >= 2 ? std::clamp(std::atoi(a[1].c_str()), 1, 600) : 30;
				Out(std::format("  logging LLF for the next {} frames", g_llfFrames));
			} else if (cmd == "grass") {
				for (auto& l : GrassOptimizationsAPI::Get().DebugLines())
					Out(std::move(l));
			} else if (cmd == "gi") {
				for (auto& l : ERGIVolume::DebugLines())
					Out(std::move(l));
				if (a.size() >= 2 && a[1] == "dump") {  // LiteShaders_dumps/gi_ground.dds: rgb = seen albedo x a, a = seen share
					if (auto* map = ERGIVolume::GroundMap())
						DumpTexture(map, "gi_ground");
					else
						Out("  no ground colour map yet");
				}
			} else if (cmd == "dlss") {
				for (auto& l : NvDLSS::DebugLines())
					Out(std::move(l));
			} else if (cmd == "fg") {
				if (a.size() >= 2 && a[1] == "dump") {
					for (const auto& [name, tex] : NvFrameGen::DumpTargets())
						DumpTexture(tex, "fg_" + name);  // LiteShaders_dumps/fg_*.dds: hudless must show no HUD
				} else {
					for (auto& l : NvFrameGen::DebugLines())
						Out(std::move(l));
				}
			} else if (cmd == "screenshot") {
				Capture c{ "present", false, -1, "screenshot" };
				if (a.size() >= 2 && a[1].starts_with('x'))
					c.count = std::clamp(std::atoi(a[1].c_str() + 1), 1, 60);  // "screenshot xN": N consecutive final frames
				g_captures.push_back(c);
				Out(std::format("  queued screenshot at present{}", c.count > 1 ? std::format(" x{} consecutive", c.count) : ""));
			} else {
				Out("  unknown command (see: help)");
			}
		}

		std::uint32_t g_frame = 0;
	}

	void Point(std::string_view a_point)
	{
		if (g_captures.empty() || !D3D::device)
			return;
		std::erase_if(g_captures, [&](Capture& c) {
			if (c.point != a_point)
				return false;
			ID3D11Texture2D* tex = nullptr;
			ComPtr<ID3D11Texture2D> back;
			if (c.index == -1 && D3D::swapChain && SUCCEEDED(D3D::swapChain->GetBuffer(0, IID_PPV_ARGS(&back))))
				tex = back.Get();
			else if (c.depth && c.index < RE::RENDER_TARGETS_DEPTHSTENCIL::kTOTAL)
				tex = reinterpret_cast<ID3D11Texture2D*>(RE::BSGraphics::Renderer::GetSingleton()->GetDepthStencilData().depthStencils[c.index].texture);
			else if (!c.depth && c.index >= 0 && c.index < RE::RENDER_TARGETS::kTOTAL)
				tex = D3D::GetTarget(static_cast<RE::RENDER_TARGETS::RENDER_TARGET>(c.index)).texture;
			if (c.count > 1)
				DumpTexture(tex, std::format("{}_{}", c.name, ++c.taken));
			else
				DumpTexture(tex, c.name);
			return c.count <= 1 || c.taken >= c.count;
		});
		Flush();
	}

	void OnDraw(bool a_firstPersonView, int a_shaderType, std::uint32_t a_pixel, std::uint32_t a_vertex)
	{
		EndOpenQuery();  // the previous recorded draw ends where the next draw sets up
		if (g_rec != Rec::kRecording || g_recSeen >= g_recMax)
			return;
		bool fpRange = false;
		const auto state = ReverseZ::DrawState(fpRange);
		if (g_recFirstPersonOnly && !fpRange && !a_firstPersonView)
			return;
		++g_recSeen;
		Point(std::format("draw{}", g_recSeen));  // dumps queued for "before this draw"
		// output merger: render targets (engine index when known) and RT0 blend
		ID3D11RenderTargetView* rtvs[8]{};
		ID3D11DepthStencilView* dsv = nullptr;
		D3D::context->OMGetRenderTargets(8, rtvs, &dsv);
		std::string rts;
		for (auto* v : rtvs) {
			if (!v)
				continue;
			ComPtr<ID3D11Resource> res;
			v->GetResource(&res);
			int index = -1;
			for (int t = 0; t < RE::RENDER_TARGETS::kTOTAL && index < 0; ++t)
				if (D3D::GetTarget(static_cast<RE::RENDER_TARGETS::RENDER_TARGET>(t)).texture == res.Get())
					index = t;
			rts += index >= 0 ? std::format(" {}", index) : " ?";
			v->Release();
		}
		if (dsv)
			dsv->Release();
		ID3D11BlendState* blend = nullptr;
		FLOAT             factor[4]{};
		UINT              mask = 0;
		D3D::context->OMGetBlendState(&blend, factor, &mask);
		D3D11_BLEND_DESC bd{};
		if (blend) {
			blend->GetDesc(&bd);
			blend->Release();
		}
		const auto& b = bd.RenderTarget[0];
		Out(std::format("  draw {} in-fp-view {} fp-range {} type {} VS {:08X} PS {:08X} | RTs{} | blend {} src {} dst {} op {} srcA {} dstA {} write {:X} a2c {} | {}",
			g_recSeen, a_firstPersonView, fpRange, a_shaderType, a_vertex, a_pixel, rts.empty() ? " none" : rts, b.BlendEnable,
			static_cast<int>(b.SrcBlend), static_cast<int>(b.DestBlend), static_cast<int>(b.BlendOp), static_cast<int>(b.SrcBlendAlpha),
			static_cast<int>(b.DestBlendAlpha), b.RenderTargetWriteMask, bd.AlphaToCoverageEnable, state));
		Out(std::format("      bound VS b12 (GPU copy): {}", BoundPerFrame()));
		if (a_shaderType == static_cast<int>(RE::BSShader::Type::Water)) {  // what the water PS samples (t0-t11)
			ID3D11ShaderResourceView* srvs[12]{};
			D3D::context->PSGetShaderResources(0, 12, srvs);
			std::string s;
			for (int i = 0; i < 12; ++i) {
				auto* v = srvs[i];
				if (!v)
					continue;
				std::string what = ReverseZ::DescribeSRV(v);
				ComPtr<ID3D11Resource> res;
				v->GetResource(&res);
				if (what.empty())
					for (int t = 0; t < RE::RENDER_TARGETS::kTOTAL && what.empty(); ++t)
						if (D3D::GetTarget(static_cast<RE::RENDER_TARGETS::RENDER_TARGET>(t)).texture == res.Get())
							what = std::format("rt {}", t);
				if (what.empty())
					for (int t = 0; t < RE::RENDER_TARGETS_DEPTHSTENCIL::kTOTAL && what.empty(); ++t)
						if (reinterpret_cast<ID3D11Resource*>(RE::BSGraphics::Renderer::GetSingleton()->GetDepthStencilData().depthStencils[t].texture) == res.Get())
							what = std::format("depth {} (unconverted view)", t);
				if (what.empty())
					what = std::format("{}", static_cast<void*>(res.Get()));
				s += std::format(" t{}={}", i, what);
				v->Release();
			}
			Out("      water PS SRVs:" + s);
		}
		DrawQuery q{ g_recSeen };
		D3D11_QUERY_DESC sd{ D3D11_QUERY_PIPELINE_STATISTICS, 0 }, od{ D3D11_QUERY_OCCLUSION, 0 };
		if (SUCCEEDED(D3D::device->CreateQuery(&sd, &q.stats)) && SUCCEEDED(D3D::device->CreateQuery(&od, &q.occlusion))) {
			D3D::context->Begin(q.stats.Get());
			D3D::context->Begin(q.occlusion.Get());
			g_queries.push_back(std::move(q));
			g_queryOpen = true;
		}
	}

	void Poll()
	{
		if (!Config::Get().debugLog || Dir().empty())
			return;
		if (g_rec == Rec::kRecording) {
			ReportQueries();
			Out(std::format("  end of frame: {} draws recorded", g_recSeen));
			g_rec = Rec::kOff;
			Flush();
		} else if (g_rec == Rec::kArmed) {
			g_rec = Rec::kRecording;
			g_recSeen = 0;
		}
		if (g_profFrames > 0 && --g_profFrames == 0) {
			Prof::g_on = false;
			ProfReport();
			Flush();
		}
		if (g_llfFrames > 0) {
			--g_llfFrames;
			Out(std::format("llf frame (present {})", g_frame));
			std::istringstream lines(LLFDebugFrame());
			for (std::string l; std::getline(lines, l);)
				Out(l);
			if (!g_llfFrames)
				Out("  end of llf");
			Flush();
		}
		if (++g_frame % 10)
			return;
		const auto path = Dir() / "LiteShaders_query.txt";
		std::error_code ec;
		if (!fs::exists(path, ec))
			return;
		std::vector<std::string> lines;
		{
			std::ifstream f(path);
			for (std::string l; std::getline(f, l);)
				lines.push_back(l);
		}
		fs::remove(path, ec);
		Out(std::format("=== {} (LiteShaders {})", std::chrono::system_clock::now(), SKSE::PluginDeclaration::GetSingleton()->GetVersion().string(".")));
		for (const auto& l : lines) {
			try {
				Run(l);
			} catch (const std::exception& e) {
				Out(std::format("  error: {}", e.what()));
			}
		}
		Flush();
	}
}
