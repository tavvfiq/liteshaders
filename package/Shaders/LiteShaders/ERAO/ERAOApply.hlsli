// ERAOApply.hlsli: reads ER AO + contact shadows (src/Features/ERAOShadows.cpp) in the replaced Lighting and RunGrass
// pixel shaders (LS_ER_AO, tools/patches/61-er-ao-shadows.patch). The texture at t59 is the main camera's z-prepass
// surface; a fragment that is not that surface (alpha blended, not in the prepass, first person, reflections, menus)
// gets (1, 1). The values are applied per light term through the ER light-rig weights (LiteParams Rig*), not to the
// final colour: ambient, specular, fills, opposite and key light each take their own share.
#ifndef LITESHADERS_ERAO_APPLY_HLSLI
#define LITESHADERS_ERAO_APPLY_HLSLI

#include "LiteShaders/LiteParams.hlsli"

Texture2D<float4> LsERAOShadow : register(t59);  // x AO, y sun contact shadow, z surface view depth / 1000 (SharedData::Bind)

namespace LsERAO
{
	// svPosition: SV_Position; mainView: main world draw, not a reflection
	float2 Get(float4 svPosition, bool mainView)
	{
		[branch] if (!mainView) return 1.0.xx;
		const int3 px = int3(svPosition.xy, 0);
		const float4 v = LsERAOShadow.Load(px);
		// the surface ER AO was computed for, stored with it: PS t17 changed between the z-prepass copy and the
		// forward mirror with draw order under Reverse-Z, flipping AO / contact shadows on and off (user 0.10.9)
		const float sceneDepth = v.z * 1000.0;
		const float fragmentDepth = SharedData::GetScreenDepth(svPosition.z);
		const float match = sceneDepth > 0.0 ? saturate(1.0 - abs(fragmentDepth - sceneDepth) / max(LiteParams::ERAO.z * sceneDepth, 1.0)) : 0.0;
		return lerp(1.0.xx, float2(lerp(1.0, v.x, LiteParams::ERAO.x), lerp(1.0, v.y, LiteParams::ERAO.y)), match);
	}
}

#endif  // LITESHADERS_ERAO_APPLY_HLSLI
