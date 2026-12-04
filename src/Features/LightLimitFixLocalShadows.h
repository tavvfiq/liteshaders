// Light Limit Fix local shadow cache: port of Bottled Shaders' "(Experimental) Enable Local Light Shadows"
// (bottled-shaders src/Features/LightLimitFix.cpp:1319-2166, LightLimitFix.h:111-217 / 369-467; upstream Community
// Shaders PR #2757, described by its author as not tested in game). Default OFF, as Bottled.
//
// What: the engine renders at most 4 shadow maps per frame (sun included). This keeps a persistent Texture2DArray copy
// of every point / spot light's last shadow map (LightLimitFix/LocalShadowCopyCS.hlsl or a direct copy) plus its
// projection (structured buffer), rotates which shadow lights the engine may render each frame, and lets the LLF
// shaders shadow a light from its cached slice (LightLimitFix.hlsli GetLocalShadow, PS t102 / t103) instead of the
// 4-channel screen-space shadow mask. World-position based, so the deferred light pass can use it too (phase 3).
// Why a separate file: the cache is ~600 lines of Bottled bookkeeping; LightLimitFix.cpp keeps the light list and calls in.
// Debug log: "[LLF] Local shadow ..." lines (allocation, slice mapping, hook install / abort).
#pragma once

#include <nlohmann/json.hpp>

namespace LLFLocalShadows
{
	// Bottled LightLimitFix::Settings local-shadow fields (LightLimitFix.h:497-502), same JSON keys and defaults
	struct Settings
	{
		bool          EnableLocalShadows = false;  // needs a restart: the hooks are installed at startup only (as Bottled)
		std::uint32_t LocalShadowSlots = 16;
		std::uint32_t LocalShadowResolution = 0;  // 0 = match the engine shadow map
		std::uint32_t LocalShadowSamples = 8;
		float         LocalShadowFilterScale = 1.0f;
		std::uint32_t LocalShadowUpdatesPerFrame = 4;
	};
	inline Settings settings;

	void Load(const nlohmann::json& a_j);
	void Save(nlohmann::json& a_j);
	void Sanitize();
	void DrawSettings();  // Bottled DrawLocalShadowSettings
	std::string Stats();  // one overlay / menu line
	std::string DebugFrame();  // DebugQuery "llf": every tracked caster this frame (slice, render / fade / reject state)

	// startup (LightLimitFix::InstallHooks), only when settings.EnableLocalShadows (Bottled PostPostLoad)
	void InstallHooks();

	bool Enabled();          // Bottled IsLocalShadowsEnabled: setting on and hooks installed
	bool CacheActive();      // Bottled IsLocalShadowCacheActive: enabled and the cache texture exists
	bool FirstPersonPass();  // inside Main::RenderFirstPersonView while the cache is active (StrictLightData.FirstPerson)

	// LLF Prepass, before its light list (Bottled EarlyPrepass, see the .cpp for why here): copies this frame's engine
	// shadow maps into the cache, uploads the projections relative to a_eye (this frame's CameraPosAdjust) and binds
	// PS t102 / t103; releases everything when disabled
	void Prepass(const RE::NiPoint3& a_eye);
	void EarlyPrepass();  // Main::Render -> RenderShadowMaps hook (Bottled copy point): the copy + upload, eye from the PerFrame snapshot
	void Release();  // drops the cache and unbinds t102 / t103 (LLF disabled / failed)

	// Bottled UpdateLights: the cached slice of a shadow light, usable this frame (slice owned and filled once); a spot's
	// fade-in multiplies its light (spots fade in whole, the rest fade their shadow through Params.w)
	bool Slice(RE::BSShadowLight* a_light, std::uint32_t& a_slice, float& a_spotFadeIn);
	// Bottled IsShadowMapRendered: the engine rendered this light's map this frame (maskIndex alone goes stale)
	bool IsShadowMapRendered(RE::ShadowSceneNode* a_node, RE::BSShadowLight* a_light);
	// Bottled GetLightLODDimmer: the engine's light LOD fade, used instead of a shadow light's lodDimmer with the cache
	float LightLODDimmer(float a_distanceSquared);

	// Bottled GetCommonBufferData local-shadow fields (FeatureData.lightLimitFixSettings); all 0 when disabled
	struct PerFrameFields
	{
		std::uint32_t enable = 0, samples = 0;
		float         filterRadius = 0.0f, texelSize = 0.0f;
	};
	PerFrameFields PerFrame();
}
