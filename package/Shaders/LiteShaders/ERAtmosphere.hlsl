// ERAtmosphere.hlsl: "Elden Ring style" distance haze / aerial perspective (src/Features/ERAtmosphere.cpp).
// Clean-room: analytic exponential height fog integrated along the view ray, in-scattered colour =
// ambient haze (user colour x engine DALC ambient) + sun light through a Henyey-Greenstein lobe.
// Single full-res pass (ps_5_0 entry main): reads HDR t0 + main depth t17, writes the chain output.

#include "Common/SharedData.hlsli"

// ---- resources ----
Texture2D<float4> Source0 : register(t0);
Texture2D<float>  DepthTex : register(t17);
SamplerState LinearSampler : register(s0);
SamplerState PointSampler : register(s1);

// ---- constants (matches ERAtmosphere.cpp Params) ----
cbuffer AtmoParams : register(b0)
{
	float4 Fog;      // density (per unit), height falloff (per unit), base height, start distance (units)
	float4 Fog2;     // max opacity, sky amount, interior density (per unit), base height relative to camera (0/1)
	float4 Ambient;  // rgb haze colour * intensity, engine ambient mix
	float4 Sun;      // rgb sun tint * intensity, HG anisotropy g
	float4 Misc;     // sky depth threshold, debug view, -, -
};

struct PSIn
{
	float4 pos : SV_Position;
	float2 uv : TEXCOORD0;
};

// HG phase normalized so an isotropic medium (g = 0) gives 1
float PhaseHG(float cosTheta, float g)
{
	float g2 = g * g;
	return (1 - g2) / pow(max(1 + g2 - 2 * g * cosTheta, 1e-4), 1.5);
}

float4 main(PSIn i) : SV_Target
{
	float4 scene = Source0.SampleLevel(PointSampler, i.uv, 0);
	float depth = DepthTex.SampleLevel(PointSampler, i.uv, 0);
	bool sky = depth >= Misc.x;
	bool interior = SharedData::InInterior;

	// ---- reconstruct the camera-relative world position (Skyrim positions are relative to CameraPosAdjust) ----
	float2 ndc = float2(i.uv.x * 2 - 1, 1 - i.uv.y * 2);
	float4 world = mul(FrameBuffer::CameraViewProjInverse, float4(ndc, sky ? 1.0 : depth, 1));
	float3 pos = world.xyz / world.w;
	float dist = length(pos);
	float3 dir = pos / max(dist, 1e-4);

	// ---- optical depth of exponential height fog from the start distance to the surface ----
	float density = interior ? Fog2.z : Fog.x;
	float falloff = interior ? 0.0 : Fog.y;  // interiors: uniform medium
	float camZ = FrameBuffer::CameraPosAdjust.z;
	float baseZ = Fog.z + (Fog2.w > 0.5 ? camZ : 0.0);
	float len = max(dist - Fog.w, 0);
	float startZ = camZ + dir.z * Fog.w;
	float dz = dir.z * len;
	float fdz = falloff * dz;
	// exponents clamped so looking far below the base height saturates instead of overflowing (0 * inf = NaN)
	float integral = abs(fdz) > 1e-4 ? (1 - exp(min(-fdz, 30))) / fdz : 1.0;  // mean of exp(-falloff * h) along the segment
	float tau = density * exp(min(-falloff * (startZ - baseZ), 30)) * len * integral;
	float opacity = min(1 - exp(-tau), Fog2.x) * (sky ? Fog2.y : 1.0);

	// ---- in-scattered colour: ambient haze + sun lobe (sun below the horizon or indoors: no lobe) ----
	float3 ambientSH = float3(SharedData::AmbientSHR.x, SharedData::AmbientSHG.x, SharedData::AmbientSHB.x) * 0.2820948;  // L0 = mean DALC colour
	float3 inscatter = Ambient.rgb * lerp(1.0, max(ambientSH, 0), Ambient.w);
	if (!interior) {
		float3 sunDir = SharedData::SunDirection.xyz;
		float sunUp = smoothstep(-0.1, 0.1, sunDir.z);
		inscatter += SharedData::DirLightColor.rgb * Sun.rgb * PhaseHG(dot(dir, sunDir), Sun.w) * sunUp;
	}

	if (Misc.y > 0.5)
		return float4(opacity.xxx, 1);  // debug: fog opacity
	return float4(lerp(scene.rgb, inscatter, opacity), scene.a);
}
