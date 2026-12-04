// ERFogCommon.hlsli: shared declarations for ER Volumetric Fog (src/Features/ERVolumetricFog.cpp).
// Clean-room, modelled on Elden Ring's froxel fog concept (camera-aligned volume, log-distributed depth slices,
// in-scatter + transmittance integrated front to back, analytic height fog beyond the volume). No ER code is used.
//
// Lighting per cell: sun (Henyey-Greenstein, shadowed by the captured sun cascades) + an "opposite" light from the
// anti-sun direction with its own colour (ER's light rig) + height-attenuated ambient. Camera data comes from the
// engine PerFrame buffer (b12) and sun / ambient from LiteShaders SharedData (b5).
#ifndef ERFOG_COMMON_HLSLI
#define ERFOG_COMMON_HLSLI

#include "Common/SharedData.hlsli"

cbuffer ERFogCB : register(b0)
{
	float4 Grid;           // volume size x, y, z, 1/z
	float4 Range;          // near distance, far distance, log(far/near), slice jitter (-0.5..0.5)
	float4 Density;        // global density, height density, height falloff (1/units), base height (absolute z)
	float4 SunParams;      // sun strength, forward phase g, opposite strength, opposite phase g
	float4 OppositeColor;  // rgb opposite-light tint, ambient height falloff (1/units)
	float4 AmbientParams;  // rgb ambient tint x strength, ambient base height (absolute z)
	float4 Temporal;       // history weight (0 = none), history valid (0/1), shadows on (0/1), debug view
	float4 Composite;      // sky amount, sky depth threshold, analytic tail on (0/1), interior density scale
	float4 Albedo;         // rgb scattering colour, max opacity
	float4 Volumes;        // local fog volume count (inject pass, src/Features/ERFogVolumes.cpp), unused
	// last frame's MAIN camera, recorded by ERVolumetricFog.cpp (0.11.6). The engine's CameraPrevious* belongs to
	// whichever of its two world-pass cameras uploaded last, so reprojecting with it smeared sky fog over distant
	// ridges while the camera moved (user video 17-26-57; same fault as ER AO 0.10.9)
	row_major float4x4 PrevViewProj;
	float4 PrevPosAdjust;
};

namespace ERFog
{
	// ---- slices: distance along the view ray, log-distributed between Range.x and Range.y ----
	float SliceToDistance(float s) { return Range.x * exp(s * Grid.w * Range.z); }
	float DistanceToSlice(float d) { return log(max(d, 1e-3) / Range.x) / Range.z * Grid.z; }

	// camera-relative view ray through a screen uv (Skyrim positions are relative to CameraPosAdjust)
	float3 RayDirection(float2 uv)
	{
		float2 ndc = float2(uv.x * 2 - 1, 1 - uv.y * 2);
		float4 far = mul(FrameBuffer::CameraViewProjInverse, float4(ndc, 1, 1));
		return normalize(far.xyz / far.w);
	}

	// HG phase normalised so an isotropic medium (g = 0) gives 1; strengths absorb the 1/4pi
	float PhaseHG(float cosTheta, float g)
	{
		float g2 = g * g;
		return (1 - g2) / pow(max(1 + g2 - 2 * g * cosTheta, 1e-4), 1.5);
	}

	// medium density at an absolute height: constant floor + exponential height fog above a base plane
	float DensityAt(float absoluteZ)
	{
		float d = Density.x + Density.y * exp(clamp(-Density.z * (absoluteZ - Density.w), -40.0, 40.0));
		return SharedData::InInterior ? d * Composite.w : d;
	}

	// optical depth of DensityAt along a camera-relative ray segment [t0, t1] (closed form)
	float OpticalDepth(float3 dir, float t0, float t1)
	{
		float len = max(t1 - t0, 0);
		float h0 = FrameBuffer::CameraPosAdjust.z + dir.z * t0;
		float k = Density.z * dir.z;
		float base = exp(clamp(-Density.z * (h0 - Density.w), -40.0, 40.0));
		float height = abs(k) < 1e-5 ? base * len : base * (1 - exp(clamp(-k * len, -40.0, 40.0))) / k;
		float tau = Density.x * len + Density.y * height;
		return SharedData::InInterior ? tau * Composite.w : tau;
	}

	float3 AmbientColor()
	{
		// L0 of the DALC spherical harmonics = mean ambient colour
		return max(float3(SharedData::AmbientSHR.x, SharedData::AmbientSHG.x, SharedData::AmbientSHB.x) * 0.2820948, 0);
	}
}

#endif
