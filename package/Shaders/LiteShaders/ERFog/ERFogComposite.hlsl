// ERFogComposite.hlsl: applies ER Volumetric Fog to the HDR scene (ps_5_0 entry main, post chain).
// scene * T + S from the integrated volume at the pixel's distance; beyond the volume an analytic height-fog
// segment continues it with the last slice's light colour (as ER extends its froxel fog analytically).

#include "LiteShaders/ERFog/ERFogCommon.hlsli"

Texture2D<float4> Source0 : register(t0);
Texture3D<float4> Integrated : register(t1);
Texture2D<float4> TailLight : register(t2);
Texture2D<float> DepthTex : register(t17);
SamplerState LinearClamp : register(s0);
SamplerState PointClamp : register(s1);

struct PSIn
{
	float4 pos : SV_Position;
	float2 uv : TEXCOORD0;
};

// (in-scatter, transmittance) from the camera to distance d inside the volume
float4 VolumeAt(float2 uv, float d)
{
	float s = ERFog::DistanceToSlice(d);
	if (s <= 0)
		return float4(0, 0, 0, 1);
	// slice k stores the value at its far end (s = k + 1): texel centre (k + 0.5) / z
	float4 v = Integrated.SampleLevel(LinearClamp, float3(uv, saturate((s - 0.5) * Grid.w)), 0);
	return s < 1 ? lerp(float4(0, 0, 0, 1), v, s) : v;  // first slice: fade in from the camera
}

float4 main(PSIn i) : SV_Target
{
	float4 scene = Source0.SampleLevel(PointClamp, i.uv, 0);
	float depth = DepthTex.SampleLevel(PointClamp, i.uv, 0);
	bool sky = depth >= Composite.y;

	float2 ndc = float2(i.uv.x * 2 - 1, 1 - i.uv.y * 2);
	float4 world = mul(FrameBuffer::CameraViewProjInverse, float4(ndc, sky ? 1.0 : depth, 1));
	float3 pos = world.xyz / world.w;
	float dist = sky ? Range.y * 4 : length(pos);
	float3 dir = pos / max(length(pos), 1e-4);

	float4 vol = VolumeAt(i.uv, min(dist, Range.y));
	float3 scatter = vol.rgb;
	float transmittance = vol.a;

	// ---- beyond the volume: analytic height fog lit with the last slice's colour ----
	if (Composite.z > 0.5 && dist > Range.y) {
		float tailT = exp(-ERFog::OpticalDepth(dir, Range.y, dist));
		scatter += transmittance * TailLight.SampleLevel(LinearClamp, i.uv, 0).rgb * (1 - tailT);
		transmittance *= tailT;
	}

	// never fully hide the scene (ER keeps silhouettes readable in thick fog)
	float opacity = min(1 - transmittance, Albedo.w);
	transmittance = 1 - opacity;
	if (sky) {
		scatter *= Composite.x;
		transmittance = lerp(1, transmittance, Composite.x);
	}

	if (Temporal.w > 0.5 && Temporal.w < 1.5)
		return float4(scatter, 1);  // debug: in-scatter only
	if (Temporal.w > 1.5)
		return float4(transmittance.xxx, 1);  // debug: transmittance

	return float4(scene.rgb * transmittance + scatter, scene.a);
}
