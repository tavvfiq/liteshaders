// VanillaSAO: one owner of the engine's SAO switch (ImageSpaceManager SAOEffectParams::enableSAO) for every feature
// that replaces the vanilla screen-space AO (ScreenSpaceGI, ERAOShadows). Each feature requests suppression under its
// own bit; the original value is saved when the first request arrives and restored when the last one goes, so two
// features switching on and off in either order never save each other's "off" as the original.
#pragma once

namespace VanillaSAO
{
	inline constexpr std::uint32_t kSSGI = 1u << 0;
	inline constexpr std::uint32_t kERAO = 1u << 1;

	// a_suppress = this owner wants vanilla SAO off this frame. Call every frame from FrameBoundary.
	void Request(std::uint32_t a_owner, bool a_suppress, std::string_view a_tag);
}
