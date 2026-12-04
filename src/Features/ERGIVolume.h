// ERGIVolume.h: ER GI Volume (Features/ERGIVolume.cpp, docs/ER_GI_VOLUME_DESIGN.md): one-bounce diffuse GI from a
// camera-centred L1 SH irradiance volume, read by the replaced Lighting / RunGrass PS at t24-t29 (SharedData::kERGISlot).
#pragma once

namespace ERGIVolume
{
	bool                     Active();      // enabled, not failed, at least one input, ran this frame
	bool                     Wanted();      // enabled and not failed: LLF builds its GI inputs only then
	std::vector<std::string> DebugLines();  // DebugQuery "gi"
}
