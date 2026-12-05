// ERGIGround.hlsli: the ground the ER GI sun bounce sees (src/Features/ERGIVolume.cpp, docs/ER_GI_VOLUME_DESIGN.md).
// What: the top surface height from the Skylighting zenith capture (shared by the sun bounce in ERGIInjectCS.hlsl and
// the ground colour gather in ERGIGroundCS.hlsl), and the ground colour map's toroidal addressing.
// Why one file: the gather must sample the same surface the bounce lights, or the colour lands on the wrong height.
// The includer declares nothing for these: the zenith depth is t2 in both passes.
#ifndef LITESHADERS_ERGI_GROUND_HLSLI
#define LITESHADERS_ERGI_GROUND_HLSLI

Texture2D<float> ZenithDepth : register(t2);

namespace LsERGIGround
{
	static const int Dims = 128;  // ground colour map: 128 x 128 columns of the static volume's 32-unit cells

	// Skylighting::ZenithProject (Skylighting.hlsli): top-down orthographic capture, depth grows downward
	float3 ZenithProject(float3 positionMS)
	{
		return mul(SharedData::skylightingSettings.ZenithViewProj, float4(positionMS + SharedData::skylightingSettings.ZenithOffset, 1)).xyz;
	}

	// Height (camera model space z) of the topmost surface under a_xyMS; false outside the capture or where it saw nothing.
	// The projection is orthographic, so depth is linear in height: two projected heights give the inverse.
	bool GroundHeight(float2 a_xyMS, out float a_height)
	{
		const float3 lo = ZenithProject(float3(a_xyMS, 0.0));
		const float3 hi = ZenithProject(float3(a_xyMS, 256.0));
		const float2 uv = float2(lo.x, -lo.y) * 0.5 + 0.5;
		a_height = 0.0;
		if (!SharedData::skylightingSettings.ZenithValid || any(uv <= 0.0) || any(uv >= 1.0) || abs(hi.z - lo.z) < 1e-8)
			return false;
		uint2 dims;
		ZenithDepth.GetDimensions(dims.x, dims.y);
		const float occluder = ZenithDepth.Load(int3(uv * dims, 0));
		if (occluder <= 0.0 || occluder >= 1.0)
			return false;
		a_height = (occluder - lo.z) / (hi.z - lo.z) * 256.0;
		return true;
	}

	// texel = world column mod 128 (positive), so the map scrolls without copies like the volume
	int2 Texel(int2 a_column)
	{
		return ((a_column % Dims) + Dims) % Dims;
	}

	// the column texel a_t holds while the map's min column is a_origin (the inverse of Texel inside the map)
	int2 Column(int2 a_t, int2 a_origin)
	{
		return a_origin + int2(uint2(a_t - a_origin + Dims * 4096) % uint(Dims));
	}

	// tools/test_er_gi_math.py ground_map_inside: the column lies in the map the last gather wrote
	bool Inside(int2 a_column, int3 a_mapOrigin)
	{
		return a_mapOrigin.z != 0 && all(a_column >= a_mapOrigin.xy) && all(a_column < a_mapOrigin.xy + Dims);
	}
}

#endif  // LITESHADERS_ERGI_GROUND_HLSLI
