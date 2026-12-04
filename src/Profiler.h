// Profiler: exclusive CPU time of LiteShaders' own code inside the per-draw / per-object engine hooks (query "prof").
// Scopes form a stack: a scope pauses the one around it, so every category is exclusive. The engine call inside a
// hook is wrapped in a kEngine scope, which takes it out of the hook's own time (LiteShaders thunks nested inside the
// engine call count in their own category again). Counts only on the thread that armed it (the render thread, from
// the query poll at Present); other threads are ignored. Idle cost: one bool test per scope.
#pragma once

#include <intrin.h>

namespace Prof
{
	enum Cat
	{
		kEngine,            // engine code called from inside a timed hook (not ours; reported for reference)
		kBeginTechnique,    // Hooks.cpp BSShader::BeginTechnique (lookup, descriptors, PBR / sky / terrain checks)
		kSetShaders,        // Hooks.cpp BeginTechnique -> SetVertexShader / SetPixelShader (replica lookup + bind)
		kReverseZDraw,      // Hooks.cpp SetDirtyStates -> ReverseZ::BeforeDraw
		kSetDirtyStatesRest,  // Hooks.cpp SetDirtyStates: DebugQuery, SharedData, TruePBR, ShadowCapture, TerrainHelper, TerrainBlending, grass
		kLLFGeometry,       // LightLimitFix SetupGeometry before / after (Lighting, Effect, Water)
		kLLFStrictLights,   // LightLimitFix GeometrySetupConstantPointLights replacement
		kLinearLighting,    // LinearLighting SetupGeometry
		kTruePBRGeometry,   // TruePBR BSLightingShader::SetupGeometry
		kTruePBRPasses,     // TruePBR GetRenderPasses (render-thread calls only)
		kTerrainBlending,   // TerrainBlending RenderPassImmediately
		kCount
	};
	inline constexpr const char* kNames[kCount] = { "(engine inside hooks)", "BeginTechnique", "Set VS / PS", "ReverseZ BeforeDraw", "SetDirtyStates (rest)",
		"LLF SetupGeometry", "LLF strict lights", "LinearLighting SetupGeometry", "TruePBR SetupGeometry", "TruePBR GetRenderPasses", "TerrainBlending pass" };

	struct Scope;
	inline bool          g_on = false;
	inline unsigned long g_thread = 0;
	inline Scope*        g_top = nullptr;
	inline std::uint64_t g_ticks[kCount]{};
	inline std::uint64_t g_calls[kCount]{};

	struct Scope
	{
		Cat           cat;
		bool          on;
		Scope*        parent = nullptr;
		std::uint64_t start = 0;

		explicit Scope(Cat a_cat) : cat(a_cat), on(g_on && GetCurrentThreadId() == g_thread)
		{
			if (!on)
				return;
			const auto now = __rdtsc();
			parent = g_top;
			if (parent)
				g_ticks[parent->cat] += now - parent->start;
			g_top = this;
			++g_calls[cat];
			start = now;
		}
		~Scope()
		{
			if (!on)
				return;
			const auto now = __rdtsc();
			g_ticks[cat] += now - start;
			g_top = parent;
			if (parent)
				parent->start = now;
		}
		Scope(const Scope&) = delete;
		Scope& operator=(const Scope&) = delete;
	};
}
