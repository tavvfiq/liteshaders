// ER local fog volumes (docs/ER_FOG_VOLUMES_DESIGN.md): placed fog shapes that add density inside ER Volumetric Fog's
// froxel inject pass. Clean-room after Elden Ring's placed fog-volume concept; no ER code. Sources: auto (placed
// mist / fog effect references, matched by model path) and JSON (Data\SKSE\Plugins\LiteShaders\FogVolumes\*.json).
// Owned by ERVolumetricFog.cpp (settings, menu, the inject pass); everything here runs on the render (main) thread.
#pragma once

#include <nlohmann/json.hpp>

namespace ERFogVolumes
{
	inline constexpr std::uint32_t kMaxVolumes = 32;
	inline constexpr UINT          kSlot = 3;  // ERFogInjectCS t3

	struct Settings
	{
		bool  enabled = true;
		bool  autoDetect = true;        // placed mist / fog effect references
		bool  hideBillboards = false;   // AppCull the matched billboard meshes while their volume is active
		float densityScale = 1.0f;
	};
	void Load(const nlohmann::json& a_j, Settings& a_s);
	void Save(nlohmann::json& a_j, const Settings& a_s);
	void Sanitize(Settings& a_s);

	// Present: rescan loaded references (every 60 frames / cell change), reload JSON while the menu is open
	void FrameBoundary(const Settings& a_s, bool a_fogOn, float a_maxDistance);
	// fog pass: cull + sort + upload; returns the count bound at CS t3 (0 = none). a_densityUnit = slider unit.
	std::uint32_t Upload(const Settings& a_s, float a_maxDistance, float a_densityUnit);
	ID3D11ShaderResourceView* SRV();

	void DrawSettings(Settings& a_s, bool a_fogRunning);
	void DrawOverlay();
	void Release();  // un-hide billboards (feature off / failed)
}
