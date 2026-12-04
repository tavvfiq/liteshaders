// ERLightShafts.hlsl: every pass of the "Elden Ring style" crepuscular rays (src/Features/ERLightShafts.cpp).
// Clean-room imitation of the structure of ER's LightShaft_* chain using Skyrim data only:
// sky mask from depth -> iterative radial blur toward the sun's screen position -> additive composite.
// Math: GPU Gems 3 ch. 13 (Mitchell, "Volumetric Light Scattering as a Post-Process") decay/weight
// sampling, applied as an iterative multi-pass blur so few samples per pass cover a long ray.
// One file, passes picked by define (each compiles as ps_5_0 entry main):
//   PASS_MASK   full-res HDR + depth -> reduced-res sky mask (bright sky only, sun proximity, edge fade)
//   PASS_BLUR   one radial blur pass toward the sun (reduced res, ping-pong)
//   (none)      composite: HDR + rays * tint * intensity * sun visibility (full res, writes the chain output)

#include "Common/SharedData.hlsli"

// ---- resources: t0 HDR (mask/composite) or previous mask/blur level (blur), t1 rays, t17 main depth ----
Texture2D<float4> Source0 : register(t0);
Texture2D<float4> Source1 : register(t1);
Texture2D<float>  DepthTex : register(t17);
SamplerState LinearSampler : register(s0);
SamplerState PointSampler : register(s1);

// ---- constants: b0 per frame (matches ERLightShafts.cpp Params), b1 per draw (PassParams) ----
cbuffer LSParams : register(b0)
{
	float4 Mask;   // sky depth threshold, brightness threshold, edge fade width (uv), sun radius (screen heights)
	float4 Blur;   // ray length (fraction of the distance to the sun), samples per pass, decay, weight
	float4 Comp;   // intensity, sun colour mix, elevation fade height (sun dir z), debug view
	float4 Tint;   // rgb tint, aspect ratio (width / height)
};

cbuffer LSPass : register(b1)
{
	float4 PassTexel;   // xy texel size of the destination
	float4 PassParams;  // x: step scale of this blur pass (1 / samples^(pass+1)), y: 1 = first pass (decay + weight)
};

struct PSIn
{
	float4 pos : SV_Position;
	float2 uv : TEXCOORD0;
};

// ---- shared helpers ----
float Luma(float3 c) { return dot(c, float3(0.2126, 0.7152, 0.0722)); }

// Sun projected as a direction (w = 0, a point at infinity) through the main camera; returns screen uv
// and a visibility factor: 0 behind the camera, fading far off-screen, below the horizon and indoors.
float SunScreen(out float2 sunUV)
{
	float3 dir = SharedData::SunDirection.xyz;
	float4 clip = mul(FrameBuffer::CameraViewProj, float4(dir, 0));
	float facing = saturate(clip.w * 4);  // clip.w = view-space z of the direction: <= 0 means behind
	float2 ndc = clip.xy / max(clip.w, 1e-4);
	sunUV = ndc * float2(0.5, -0.5) + 0.5;
	float offscreen = saturate(2 - max(abs(ndc.x), abs(ndc.y)));  // full inside the frame, 0 at twice its size
	float elevation = smoothstep(-0.02, max(Comp.z, 1e-3), dir.z);  // Skyrim is Z-up
	return facing * offscreen * elevation * (SharedData::InInterior ? 0.0 : 1.0);
}

#if defined(PASS_MASK)
// ---- sky mask: only sky texels above the brightness threshold, weighted toward the sun, edges faded ----
float4 main(PSIn i) : SV_Target
{
	float4 d = DepthTex.GatherRed(PointSampler, i.uv);  // 2x2 full-res depths under this texel
	float sky = dot(step(Mask.xxxx, d), 0.25);

	float3 c = Source0.SampleLevel(LinearSampler, i.uv, 0).rgb;
	float l = Luma(c);
	c *= max(l - Mask.y, 0) / max(l, 1e-4);

	float2 sunUV;
	SunScreen(sunUV);
	float sunDist = length((i.uv - sunUV) * float2(Tint.w, 1));
	float sunW = saturate(1 - sunDist / max(Mask.w, 1e-3));
	sunW *= sunW;

	float2 e = saturate(min(i.uv, 1 - i.uv) / max(Mask.z, 1e-3));
	return float4(min(c * sky * sunW * e.x * e.y, 1000.0), 1);
}

#elif defined(PASS_BLUR)
// ---- radial blur toward the sun. Pass k steps (length / N^(k+1)) so N samples x P passes act like N^P
// samples along the ray; decay and weight are applied once, in the coarse first pass ----
float4 main(PSIn i) : SV_Target
{
	float2 sunUV;
	SunScreen(sunUV);
	const int n = clamp((int)Blur.y, 1, 64);
	float2 delta = (sunUV - i.uv) * Blur.x * PassParams.x;
	bool first = PassParams.y > 0.5;
	float decay = first ? Blur.z : 1.0;
	float weight = first ? Blur.w : 1.0;

	float3 acc = 0;
	float illum = 1;
	float2 p = i.uv;
	[loop]
	for (int k = 0; k < n; ++k) {
		acc += Source0.SampleLevel(LinearSampler, p, 0).rgb * illum * weight;
		illum *= decay;
		p += delta;
	}
	return float4(acc / n, 1);
}

#else
// ---- composite: additive rays into the HDR scene (encoded HDR, no tonemap here) ----
float4 main(PSIn i) : SV_Target
{
	float2 sunUV;
	float vis = SunScreen(sunUV);
	float3 tint = Tint.rgb * lerp(1.0, SharedData::DirLightColor.rgb, Comp.y);
	float3 rays = Source1.SampleLevel(LinearSampler, i.uv, 0).rgb * tint * Comp.x;
	if (Comp.w > 0.5)
		return float4(rays * (Comp.w > 1.5 ? vis : 1.0), 1);  // 1: mask, 2: rays (both without the scene)
	float4 scene = Source0.SampleLevel(PointSampler, i.uv, 0);
	return float4(scene.rgb + rays * vis, scene.a);
}
#endif
