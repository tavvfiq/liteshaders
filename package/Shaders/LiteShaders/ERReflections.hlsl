// ERReflections.hlsl: ER Reflections (src/Features/ERReflections.cpp, docs/ER_REFLECTIONS_DESIGN.md), ps_5_0 main,
// full screen after the opaque world (before the ER fog composite). Clean-room: screen-space trace on glossy surfaces
// with a camera-centred probe fallback, Schlick Fresnel weighted, added to the lit scene. No Elden Ring code.
// Inputs: t0 scene copy, t1 kNORMAL_TAAMASK_SSRMASK (view normal spheremap xy, vanilla SSR mask w), t2 the engine's
// reflection cubemap (world axes), t17 depth (forward convention), b12 main-camera snapshot, b5 SharedData.
// Two entry points (Reflection mode, 0.18.0):
//   main       classic additive pass after the composite (above). In material-aware mode it skips the pixels the
//              composite already reflected (t3 G-buffer REFLECTANCE > 0, t4 MASKS2.z = 0: the composite's own test).
//   TraceMain  material-aware mode, before the deferred composite: the same trace on those pixels only, from the
//              G-buffer (t0 kMAIN, t1 NORMALROUGHNESS); out rgb = hit colour, a = availability. The composite lerps
//              the cube toward it (DeferredCompositeCS LS_ER_REFLECTIONS, Bottled's SSR formula).

#include "Common/FrameBuffer.hlsli"
#include "Common/GBuffer.hlsli"
#include "Common/Random.hlsli"
#include "Common/SharedData.hlsli"

Texture2D<float4> Scene : register(t0);
Texture2D<float4> NormalMask : register(t1);
TextureCube<float4> Probe : register(t2);
Texture2D<float3> Reflectance : register(t3);  // G-buffer REFLECTANCE (material-aware mode only)
Texture2D<float4> Masks2 : register(t4);       // G-buffer MASKS2 (.z > 0 = deferred-lit: the composite zeroes its reflectance)
Texture2D<float3> GBufferNormalRoughness : register(t5);  // classic pass, deferred on (Params3.y): glossiness z
Texture2D<float> DepthTex : register(t17);
SamplerState LinearClamp : register(s0);
SamplerState PointClamp : register(s1);

cbuffer ERReflectionsCB : register(b0)
{
	float4 Params;   // strength, mask strength, all-surface floor, max distance (units)
	float4 Params2;  // steps, thickness (units), probe valid (0/1), sky depth threshold
	float4 Params3;  // x 1 = skip pixels the composite reflected (material-aware mode), y 1 = t5 G-buffer roughness bound, zw unused
};

// the composite's DYNAMIC_CUBEMAPS test (reflectance > 0, zeroed on deferred-lit pixels); RG16 MASKS2 reads z = 0
bool OwnedByComposite(uint2 px)
{
	return any(Reflectance[px] > 0) && Masks2[px].z <= 0;
}

struct PSIn
{
	float4 pos : SV_Position;
	float2 uv : TEXCOORD0;
};

float3 PositionAt(float2 uv, float depth)
{
	float2 ndc = float2(uv.x * 2 - 1, 1 - uv.y * 2);
	float4 p = mul(FrameBuffer::CameraViewProjInverse, float4(ndc, depth, 1));
	return p.xyz / p.w;  // camera-relative world
}

// spheremap decode of the forward Lighting PS NormalGlossiness.xy (n.xy / sqrt(8 - 8 n.z) + 0.5)
float3 DecodeViewNormal(float2 e)
{
	float2 f = (e - 0.5) * 4.0;
	float  f2 = dot(f, f);
	return normalize(float3(f * sqrt(saturate(1.0 - f2 * 0.25)), f2 * 0.5 - 1.0));
}

float3 ProbeColor(float3 dir)
{
	[branch] if (Params2.z > 0.5)
		return Probe.SampleLevel(LinearClamp, dir, 0).rgb;
	// no cubemap rendered recently: mean ambient (DALC L0)
	return max(float3(SharedData::AmbientSHR.x, SharedData::AmbientSHG.x, SharedData::AmbientSHB.x) * 0.2820948, 0);
}

float4 Trace(float3 pos, float dist, float3 R, float2 pixel);

float4 main(PSIn i) : SV_Target
{
	float4 scene = Scene.SampleLevel(PointClamp, i.uv, 0);
	[branch] if (Params3.x > 0.5 && OwnedByComposite(uint2(i.pos.xy)))
		return scene;  // the composite reflected this pixel (material-aware mode)
	float  depth = DepthTex.SampleLevel(PointClamp, i.uv, 0);
	[branch] if (depth >= Params2.w)
		return scene;  // sky

	float4 nm = NormalMask.SampleLevel(PointClamp, i.uv, 0);
	float  weight = saturate(nm.w * Params.y + Params.z);
	// 0.32.1: rough surfaces keep no mirror image (TraceMain's fade). The vanilla SSR mask is the normal map's specular
	// alpha, which skin carries too: without this, rough skin showed hard-edged wet-looking patches in any weather.
	[branch] if (Params3.y > 0.5)
		weight *= 1.0 - smoothstep(0.2, 0.5, 1.0 - GBufferNormalRoughness[uint2(i.pos.xy)].z);
	[branch] if (weight <= 1e-3)
		return scene;

	float3 pos = PositionAt(i.uv, depth);
	float  dist = length(pos);
	float3 V = pos / max(dist, 1e-4);
	float3 N = normalize(FrameBuffer::ViewToWorld(DecodeViewNormal(nm.xy), false));
	if (dot(N, V) > 0)
		N = -N;  // never reflect into the surface
	float3 R = reflect(V, N);
	float  NdotV = saturate(-dot(N, V));
	float  fresnel = 0.04 + 0.96 * pow(1.0 - NdotV, 5.0);

	float4 hit = Trace(pos, dist, R, i.pos.xy);
	float3 reflection = lerp(ProbeColor(R), hit.rgb, hit.a);
	scene.rgb += reflection * fresnel * weight * Params.x;
	return scene;
}

// screen-space trace: steps grow with distance; static per-pixel offset (no per-frame jitter, TAA off).
// Returns the hit's scene colour and its weight (0 = no hit).
float4 Trace(float3 pos, float dist, float3 R, float2 pixel)
{
	const uint  steps = (uint)Params2.x;
	const float maxDistance = Params.w;
	float  offset = Random::InterleavedGradientNoise(pixel, 0);
	float3 hitColor = 0;
	float  hitWeight = 0;
	float  t = 0;
	float  stepLength = max(dist * 0.02, 8.0);
	[loop] for (uint s = 0; s < steps; ++s)
	{
		t += stepLength * (s == 0 ? offset + 0.5 : 1.0);
		stepLength *= 1.15;
		if (t > maxDistance)
			break;
		float3 p = pos + R * t;
		float4 clip = mul(FrameBuffer::CameraViewProj, float4(p, 1));
		if (clip.w <= 1.0)
			break;  // behind the camera
		float2 uv = float2(clip.x / clip.w * 0.5 + 0.5, 0.5 - clip.y / clip.w * 0.5);
		if (any(uv < 0) || any(uv > 1))
			break;
		float sceneZ = SharedData::GetScreenDepth(DepthTex.SampleLevel(PointClamp, uv, 0));
		float behind = clip.w - sceneZ;
		if (behind > 0) {
			if (behind < Params2.y + stepLength) {
				float2 edge = saturate(min(uv, 1 - uv) * 10.0);
				hitWeight = edge.x * edge.y * saturate(1.0 - t / maxDistance);
				hitColor = Scene.SampleLevel(LinearClamp, uv, 0).rgb;
			}
			break;
		}
	}

	return float4(hitColor, hitWeight);
}

// material-aware mode, before the deferred composite (see the header)
float4 TraceMain(PSIn i) : SV_Target
{
	const uint2 px = uint2(i.pos.xy);
	float depth = DepthTex[px];
	[branch] if (depth >= Params2.w || !OwnedByComposite(px))
		return 0;

	float3 nr = NormalMask[px].xyz;  // G-buffer NORMALROUGHNESS: octahedral view normal xy, glossiness z
	float3 pos = PositionAt(i.uv, depth);
	float  dist = length(pos);
	float3 V = pos / max(dist, 1e-4);
	float3 N = normalize(FrameBuffer::ViewToWorld(GBuffer::DecodeNormal(nr.xy), false));
	if (dot(N, V) > 0)
		N = -N;
	float4 hit = Trace(pos, dist, reflect(V, N), i.pos.xy);
	// shortcut: a mirror trace with no blur, so rough surfaces keep the (pre-filtered) cube; a cone / blurred trace
	// would let them take it too
	hit.a *= 1.0 - smoothstep(0.2, 0.5, 1.0 - nr.z);
	return hit;
}
