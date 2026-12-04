// LightLimitFixGI.h: what the ER GI Volume (Features/ERGIVolume.cpp) reads from Light Limit Fix each frame
// (docs/ER_GI_VOLUME_DESIGN.md). Filled in LightLimitFix::UpdateLights (LLF Prepass); ERGIVolume's Prepass runs after it
// (Feature::PrepassOrder). Empty while LLF is off or failed.
// Why a separate list: the GPU light buffer is camera-relative and holds per-draw fields the volume does not need; the
// volume works in world space and needs the room boxes, which LLF only keeps as an index map.
#pragma once

namespace LLFGI
{
	// LightLimitFix/Common.hlsli LightFlags bit 6 (free in CS): a light that moved within the last 30 frames or hangs
	// under an actor (carried torch, magic light, spell). The GI keeps those out of the time-sliced volume.
	inline constexpr std::uint32_t kLightFlagGIDynamic = 1u << 6;
	inline constexpr std::uint32_t kMaxRooms = 128;  // 4 x 32 room bits (LLF roomFlags)

	struct GILight
	{
		float         position[3];  // world space
		float         radius;
		float         color[3];  // as uploaded to the LLF buffer (linear under Linear Lighting)
		float         fade;
		std::uint32_t flags;  // LightLimitFix/Common.hlsli LightFlags
		std::uint32_t roomFlags[4];
		std::int32_t  localShadowIndex;  // LLF local shadow cache slice, -1 = none
	};

	// A room marker (BSMultiBoundRoom) box, verified against the engine's own point test.
	struct GIRoom
	{
		std::uint32_t index;  // bit in GILight::roomFlags
		float         center[3];  // world space
		float         halfExtents[3];
		float         axes[9];  // row-major 3x3, columns = box axes in world space
	};

	std::span<const GILight> Lights();
	std::span<const GIRoom>  Rooms();
	// false when a room box could not be matched to the engine's room test: the GI then skips every portal-strict light
	// (user 2026-12-04: no bounce rather than a leak into the next room)
	bool          RoomsVerified();
	std::uint32_t RoomsDropped();  // rooms past kMaxRooms this frame
}
