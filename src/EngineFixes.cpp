// EngineFixes: Bottled Shaders' sun-shadow engine fixes, ported 1:1 (Bottled src/EngineFixes/*). Always on, as in
// Bottled (EngineFix.cpp installs them unconditionally).
//   - SunShadowMaskFix (B SunShadowMaskFix.cpp): the main cull builds a property's render passes on a worker before the
//     sun cascade cull tags its light mask with the sun bits, so geometry entering view draws for one frame without the
//     sun shadow (the flash while turning the camera). Sets the sun bits ahead of the build for geometry the cascades
//     will cover.
//   - ShadowmapCascadeCullingFix (B ShadowmapCascadeCullingFix.cpp): vanilla pushes each next cascade camera's culling
//     planes out by 2x fSplitOverlap, leaving shadow gaps; pulls the far-face corners back.
#include "EngineFixes.h"

#include "Hook.h"

#include <atomic>

namespace
{
	// ---------------- SunShadowMaskFix ----------------
	constexpr std::uint32_t kLightMaskBits = 32;
	std::uint32_t                 g_sunLightMask = 0;  // written on the render thread at the frame boundary, read by cull workers
	RE::BSShaderAccumulator**     g_mainAccumulator = nullptr;
	const std::uint8_t*           g_sunShadowSkipped = nullptr;
	const float*                  g_shadowDistance = nullptr;

	bool ShouldSetSunBits(const RE::BSLightingShaderProperty* a_property, const RE::BSGeometry* a_geometry, std::uint32_t a_renderMode, const RE::BSShaderAccumulator* a_accumulator)
	{
		using Flag = RE::BSShaderProperty::EShaderPropertyFlag;
		const auto mask = g_sunLightMask;
		if (!mask || !a_geometry || a_renderMode != static_cast<std::uint32_t>(RE::BSShaderAccumulator::RENDER_MODE::kNormal) || a_accumulator != *g_mainAccumulator)
			return false;
		const auto* lightData = a_property->lightData;
		// LOD and cloud geometry take their light from the sun light, not the sun shadow slots
		if (!lightData || (lightData->activeLightMask & mask) || !a_property->flags.all(Flag::kReceiveShadows) ||
			a_property->flags.any(Flag::kLODLandscape, Flag::kLODObjects, Flag::kCloudLOD, Flag::kHDLODObjects))
			return false;
		const auto& bound = a_geometry->worldBound;
		return (bound.center - a_accumulator->GetRuntimeData().eyePosition).Length() - bound.radius < *g_shadowDistance;
	}

	struct BSLightingShaderProperty_GetRenderPasses
	{
		static RE::BSShaderProperty::RenderPassArray* thunk(RE::BSLightingShaderProperty* a_property, RE::BSGeometry* a_geometry, std::uint32_t a_renderMode, RE::BSShaderAccumulator* a_accumulator)
		{
			if (ShouldSetSunBits(a_property, a_geometry, a_renderMode, a_accumulator))
				// atomic: this worker write must not drop bits the render thread's cascade cull sets concurrently
				std::atomic_ref(a_property->lightData->activeLightMask).fetch_or(g_sunLightMask);
			return func(a_property, a_geometry, a_renderMode, a_accumulator);
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	// ---------------- ShadowmapCascadeCullingFix ----------------
	float* g_splitOverlap = nullptr;

	struct BuildCascadeCameraCullingPlanes
	{
		struct FrustumSplit
		{
			RE::NiPoint3 nearFace[4];
			RE::NiPoint3 farFace[4];
		};

		static void thunk(RE::BSShadowDirectionalLight* a_light, RE::NiFrustumPlanes& a_planes, FrustumSplit& a_split, std::uint32_t a_cornerIndices[8], std::uint32_t a_numCorners,
			RE::NiPoint3& a_lightDir, RE::NiPoint3& a_cameraPos, std::uint32_t a_cornerOffset)
		{
			func(a_light, a_planes, a_split, a_cornerIndices, a_numCorners, a_lightDir, a_cameraPos, a_cornerOffset);
			// far corners pulled back by 2x fSplitOverlap: copied into the next cascade camera's near face, giving an
			// effective overlap of 1x fSplitOverlap instead of the vanilla outward push
			const float overlap = *g_splitOverlap * 2.0f;
			for (std::uint32_t i = 0; i < 4; ++i) {
				auto dir = a_split.farFace[i] - a_split.nearFace[i];
				dir.Unitize();
				a_split.farFace[i] -= dir * overlap;
			}
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};
}

namespace EngineFixes
{
	void Install()
	{
		// SunShadowMaskFix (B SunShadowMaskFix.cpp:10-17); chains over TruePBR's hook on the same vfunc
		g_mainAccumulator = reinterpret_cast<RE::BSShaderAccumulator**>(REL::RelocationID(528064, 415009).address());
		g_sunShadowSkipped = reinterpret_cast<const std::uint8_t*>(REL::RelocationID(528095, 415040).address());
		g_shadowDistance = reinterpret_cast<const float*>(REL::RelocationID(528314, 415263).address());
		REL::Relocation<std::uintptr_t> vtbl{ RE::VTABLE_BSLightingShaderProperty[0] };
		BSLightingShaderProperty_GetRenderPasses::func = vtbl.write_vfunc(0x2A, BSLightingShaderProperty_GetRenderPasses::thunk);
		logger::info("[EngineFixes] SunShadowMaskFix: BSLightingShaderProperty::GetRenderPasses (vfunc 0x2A) hooked");

		// ShadowmapCascadeCullingFix (B ShadowmapCascadeCullingFix.cpp:6-11)
		g_splitOverlap = reinterpret_cast<float*>(REL::RelocationID(513805, 391863).address());
		const auto site = REL::RelocationID(101499, 108496).address() + hook::Select<std::uintptr_t>(0x1B12, 0x1C02, 0x1C12);
		if (!hook::CallSite<BuildCascadeCameraCullingPlanes>("[EngineFixes] ShadowmapCascadeCullingFix: SetFrameCamera -> BuildCascadeCameraCullingPlanes", site))
			logger::error("[EngineFixes] ShadowmapCascadeCullingFix not installed (call site did not verify)");
	}

	// B SunShadowMaskFix::Update (State::Reset, once per frame): the sun's shadow-slot bits for the next frame's cull
	void FrameBoundary()
	{
		g_sunLightMask = 0;
		if (!g_sunShadowSkipped)
			return;
		const auto& state = RE::BSShaderManager::State::GetSingleton();
		const auto* node = state.shadowSceneNode[0];
		if (!node || state.interior || *g_sunShadowSkipped)
			return;
		const auto& data = node->GetRuntimeData();
		const auto* sun = data.sunShadowDirLight;
		if (!sun)
			return;
		const auto& lights = data.shadowLightsAccum;  // each cascade holds its own slot: the sun can own several bits
		std::uint32_t mask = 0;
		const auto    count = std::min<std::uint32_t>(lights.size(), kLightMaskBits);
		for (std::uint32_t slot = 0; slot < count; ++slot)
			if (lights[slot] == sun)
				mask |= 1u << slot;
		g_sunLightMask = mask;
	}
}
