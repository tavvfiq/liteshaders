// InstancingProbe (see InstancingProbe.h): counts batchable passes for the instancing plan's Step 0. Recording only
// while armed; otherwise the thunk is a single branch in front of the engine call.
// 0.25.2 (docs/INSTANCING_RESEARCH.md): passes can only merge inside ONE engine pass list (the caller walks one list via
// BSRenderPass::passGroupNext; one technique, one cull / alpha bucket), so the realistic saving is counted per list; the
// frame-wide grouping of 0.25.0 stays as the upper bound. The key also carries what the research found must match
// (alpha property, LOD mode, accumulation hint). Utility techniques arrive as 0x2B + flags (Utility SetupTechnique
// 107759 subtracts it), so depth (0x2000) / shadow-map (0x4000) passes are classified from technique - 0x2B.
#include "InstancingProbe.h"

#include "Hook.h"

namespace InstancingProbe
{
	namespace
	{
		// ---- one pass's batching key: same buffers, material, technique, alpha / LOD state and target ----
		struct Key
		{
			const void*   mesh = nullptr;      // BSGraphics::TriShape (vertex / index buffers)
			const void*   material = nullptr;  // BSShaderMaterial
			const void*   alpha = nullptr;     // NiAlphaProperty (alpha-test threshold / flags)
			std::uint32_t shaderType = 0;
			std::uint32_t technique = 0;
			std::uint32_t dsv = 0, slice = 0;
			std::int32_t  rt0 = -1;
			std::uint32_t lod = 0, hint = 0;
			bool          alphaTest = false;
			bool operator==(const Key&) const = default;
		};
		struct KeyHash
		{
			std::size_t operator()(const Key& k) const
			{
				std::size_t h = std::hash<const void*>{}(k.mesh) ^ (std::hash<const void*>{}(k.material) << 1) ^ (std::hash<const void*>{}(k.alpha) << 2);
				for (std::uint64_t v : { std::uint64_t(k.shaderType) << 32 | k.technique, std::uint64_t(k.dsv) << 32 | k.slice,
						 std::uint64_t(std::uint32_t(k.rt0)) << 32 | k.lod << 8 | k.hint << 1 | k.alphaTest })
					h = h * 1099511628211ull ^ std::hash<std::uint64_t>{}(v);
				return h;
			}
		};

		enum Phase { kDepth, kShadow, kColour, kPhases };
		const char* kPhaseNames[kPhases] = { "depth prepass (Utility RENDER_DEPTH)", "shadow maps (Utility RENDER_SHADOWMAP)", "colour / other" };
		constexpr std::uint32_t kUtilityTechniqueBase = 0x2B;
		Phase PhaseOf(const Key& a_k)
		{
			if (a_k.shaderType == static_cast<std::uint32_t>(RE::BSShader::Type::Utility) && a_k.technique >= kUtilityTechniqueBase) {
				const auto flags = a_k.technique - kUtilityTechniqueBase;
				if (flags & 0x4000)
					return kShadow;
				if (flags & 0x2000)
					return kDepth;
			}
			return kColour;
		}

		struct Group
		{
			std::uint32_t count = 0;
			std::string   name;
			Phase         phase = kColour;
		};
		struct PhaseStats
		{
			std::uint64_t passes = 0, skinned = 0, lists = 0, listSaved = 0, adjacentSaved = 0;
		};

		int                                     g_framesLeft = 0, g_framesTotal = 0;
		std::unordered_map<Key, Group, KeyHash> g_groups;     // frame-wide (upper bound)
		std::unordered_map<Key, std::uint32_t, KeyHash> g_list;  // the current engine pass list
		Phase                                   g_listPhase = kColour;
		const RE::BSRenderPass*                 g_prevPass = nullptr;
		PhaseStats                              g_stats[kPhases];
		Key                                     g_last{};
		bool                                    g_haveLast = false;

		void CloseList()
		{
			if (g_list.empty())
				return;
			auto& st = g_stats[g_listPhase];
			++st.lists;
			for (const auto& [k, c] : g_list)
				if (c > 1)
					st.listSaved += c - 1;
			g_list.clear();
		}

		void Record(RE::BSRenderPass* a_pass, std::uint32_t a_technique, bool a_alphaTest)
		{
			auto* geometry = a_pass ? a_pass->geometry : nullptr;
			if (!geometry)
				return;
			// a new engine list starts where the previous pass does not link to this one
			if (!g_prevPass || g_prevPass->passGroupNext != a_pass) {
				CloseList();
				g_haveLast = false;
			}
			g_prevPass = a_pass;
			const auto& gd = geometry->GetGeometryRuntimeData();
			const auto& ss = RE::BSGraphics::RendererShadowState::GetSingleton()->GetRuntimeData();
			Key k;
			k.mesh = gd.rendererData;
			k.material = a_pass->shaderProperty ? a_pass->shaderProperty->GetBaseMaterial() : nullptr;
			k.alpha = gd.alphaProperty.get();
			k.shaderType = a_pass->shader ? static_cast<std::uint32_t>(a_pass->shader->shaderType.get()) : 0xFF;
			k.technique = a_technique;
			k.dsv = ss.depthStencil;
			k.slice = ss.depthStencilSlice;
			k.rt0 = static_cast<std::int32_t>(ss.renderTargets[0]);
			k.lod = static_cast<std::uint32_t>(a_pass->LODMode.index);
			k.hint = a_pass->accumulationHint;
			k.alphaTest = a_alphaTest;
			const Phase phase = PhaseOf(k);
			g_listPhase = phase;
			auto& st = g_stats[phase];
			++st.passes;
			if (gd.skinInstance) {  // skinned: per-instance bone palettes, not part of milestone 1
				++st.skinned;
				g_haveLast = false;
				return;
			}
			if (g_haveLast && g_last == k)
				++st.adjacentSaved;
			g_last = k;
			g_haveLast = true;
			++g_list[k];
			auto& g = g_groups[k];
			if (!g.count++) {
				g.phase = phase;
				g.name = geometry->name.c_str() ? geometry->name.c_str() : "";
			}
		}

		struct RenderPassImmediately
		{
			static void thunk(RE::BSRenderPass* a_pass, std::uint32_t a_technique, bool a_alphaTest, std::uint32_t a_renderFlags)
			{
				if (g_framesLeft > 0)
					Record(a_pass, a_technique, a_alphaTest);
				func(a_pass, a_technique, a_alphaTest, a_renderFlags);
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		bool g_installed = false;
	}

	void Install()
	{
		// the same call site TerrainBlending wraps (BSBatchRenderer pass-list walk -> SetupAndDrawPass, 100852 / 107642)
		const auto site = REL::RelocationID(100852, 107642).address() + REL::Relocate(0x29E, 0x28F);
		g_installed = hook::CallSite<RenderPassImmediately>("[InstancingProbe] BSBatchRenderer -> RenderPassImmediately", site);
	}

	void Arm(int a_frames)
	{
		g_groups.clear();
		g_list.clear();
		for (auto& s : g_stats)
			s = {};
		g_prevPass = nullptr;
		g_haveLast = false;
		g_framesTotal = g_framesLeft = g_installed ? std::clamp(a_frames, 1, 120) : 0;
	}

	void FrameEnd(std::vector<std::string>& a_out)
	{
		if (!g_installed || g_framesLeft <= 0)
			return;
		CloseList();  // lists do not span frames
		g_prevPass = nullptr;
		g_haveLast = false;
		if (--g_framesLeft > 0)
			return;
		const double  n = g_framesTotal;
		std::uint64_t frameSaved[kPhases]{};
		for (const auto& [k, g] : g_groups)
			if (g.count > 1)
				frameSaved[g.phase] += g.count - 1;
		a_out.push_back(std::format("instancing probe: {} frame(s), per-frame averages", g_framesTotal));
		for (int p = 0; p < kPhases; ++p) {
			const auto& s = g_stats[p];
			if (!s.passes)
				continue;
			a_out.push_back(std::format("  {}: {:.0f} passes ({:.0f} skinned) in {:.0f} engine lists | saved inside lists (realistic): {:.0f} ({:.1f}%) | "
										"already adjacent: {:.0f} | frame-wide upper bound: {:.0f} ({:.1f}%)",
				kPhaseNames[p], s.passes / n, s.skinned / n, s.lists / n, s.listSaved / n, 100.0 * s.listSaved / s.passes, s.adjacentSaved / n,
				frameSaved[p] / n, 100.0 * frameSaved[p] / s.passes));
		}
		std::vector<std::pair<const Key*, const Group*>> top;
		for (const auto& [k, g] : g_groups)
			if (g.count > 1)
				top.emplace_back(&k, &g);
		std::ranges::sort(top, [](auto& a, auto& b) { return a.second->count > b.second->count; });
		a_out.push_back("  biggest frame-wide groups (per frame):");
		for (std::size_t i = 0; i < std::min<std::size_t>(top.size(), 12); ++i) {
			const auto& [k, g] = top[i];
			a_out.push_back(std::format("    {:6.1f} x '{}' | {} | shader type {} technique {:08X}{}", g->count / n, g->name, kPhaseNames[g->phase], k->shaderType,
				k->technique, k->alphaTest ? " alpha-test" : ""));
		}
		g_groups.clear();
	}
}
