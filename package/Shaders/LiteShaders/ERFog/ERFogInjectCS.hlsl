// ERFogInjectCS.hlsl: per-cell density and in-scattered light for ER Volumetric Fog (cs_5_0, 8x8x1 groups,
// dispatched over x, y and every slice). Output u0: rgb = scattering coefficient x incoming light, a = extinction.
// Cell centres are jittered along the ray every frame and blended with the reprojected previous result (t2), which
// turns the per-cell shadow lookup into smooth shafts. See ERFogCommon.hlsli for the model.

#include "LiteShaders/ERFog/ERFogCommon.hlsli"

// ---- sun cascades (src/ShadowCapture.cpp): engine shadow map array + cascade matrices (Common/ShadowSampling.hlsli
// DirectionalShadowLightData layout; declared here so the fog does not pull the replica's shadow features in) ----
struct ERFogShadowData
{
	column_major float4x4 ShadowProj[2];
	column_major float4x4 InvShadowProj[2];
	float2 EndSplitDistances;
	float2 StartSplitDistances;
};
StructuredBuffer<ERFogShadowData> ShadowLights : register(t98);
Texture2DArray<float> ShadowMap : register(t1);
Texture3D<float4> History : register(t2);

// ---- local fog volumes (src/Features/ERFogVolumes.cpp, docs/ER_FOG_VOLUMES_DESIGN.md): placed shapes adding density
// and an albedo tint inside the froxel volume. Positions in absolute world units. ----
struct FogVolume
{
	float4 CenterShape;     // xyz centre, w 0 box / 1 ellipsoid
	float4 ExtentsDensity;  // xyz half extents (radii), w density per unit
	float4 ColorEdge;       // rgb linear albedo tint, w edge falloff (fraction of the shape)
	float4 RotHeight;       // cos z, sin z, height falloff (1/units above the shape bottom), unused
};
StructuredBuffer<FogVolume> FogVolumes : register(t3);

// (sum of density x tint, sum of density) of every volume at an absolute position
float4 SampleVolumes(float3 absolute)
{
	float4 acc = 0;
	uint   count = (uint)Volumes.x;
	[loop] for (uint i = 0; i < count; ++i)
	{
		FogVolume v = FogVolumes[i];
		float3    d = absolute - v.CenterShape.xyz;
		float3    local = float3(v.RotHeight.x * d.x + v.RotHeight.y * d.y, -v.RotHeight.y * d.x + v.RotHeight.x * d.y, d.z);
		float3    q = abs(local) / v.ExtentsDensity.xyz;
		float     r = v.CenterShape.w > 0.5 ? length(q) : max(q.x, max(q.y, q.z));
		float     w = saturate((1.0 - r) / v.ColorEdge.w);
		[branch] if (w > 0)
		{
			w *= exp(-v.RotHeight.z * max(local.z + v.ExtentsDensity.z, 0.0));
			float density = v.ExtentsDensity.w * w;
			acc += float4(v.ColorEdge.rgb * density, density);
		}
	}
	return acc;
}
SamplerComparisonState ShadowCmp : register(s1);
SamplerState LinearClamp : register(s0);
RWTexture3D<float4> Output : register(u0);

// cascade 0 near, cascade 1 far, blended across the overlap; 1 beyond the last split
float SunShadow(float3 positionRel, float viewDepth)
{
	if (Temporal.z < 0.5 || SharedData::InInterior)
		return 1.0;
	ERFogShadowData sd = ShadowLights[0];
	if (viewDepth >= sd.EndSplitDistances.y)
		return 1.0;
	uint cascade = viewDepth < sd.EndSplitDistances.x ? 0 : 1;
	float3 absolute = positionRel + FrameBuffer::CameraPosAdjust.xyz;
	float3 ls = mul(sd.ShadowProj[cascade], float4(absolute, 1)).xyz;
	if (any(ls.xy < 0) || any(ls.xy > 1))
		return 1.0;
	float shadow = ShadowMap.SampleCmpLevelZero(ShadowCmp, float3(ls.xy, cascade), ls.z - 0.0005);
	// fade out toward the end of the shadowed range instead of a hard edge
	float fade = saturate((sd.EndSplitDistances.y - viewDepth) / max(sd.EndSplitDistances.y * 0.1, 1.0));
	return lerp(1.0, shadow, fade);
}

[numthreads(8, 8, 1)] void main(uint3 id : SV_DispatchThreadID)
{
	if (any(id >= (uint3)Grid.xyz))
		return;

	float2 uv = (id.xy + 0.5) / Grid.xy;
	float3 dir = ERFog::RayDirection(uv);
	float dist = ERFog::SliceToDistance(id.z + 0.5 + Range.w);
	float3 pos = dir * dist;  // camera-relative
	float absoluteZ = pos.z + FrameBuffer::CameraPosAdjust.z;

	float density = ERFog::DensityAt(absoluteZ);
	float3 albedo = Albedo.rgb;
	[branch] if (Volumes.x > 0.5)
	{
		float4 v = SampleVolumes(pos + FrameBuffer::CameraPosAdjust.xyz);
		albedo = (density * Albedo.rgb + v.rgb * Albedo.rgb) / max(density + v.a, 1e-12);  // volume tint over the fog colour
		density += v.a;
	}

	// ---- light arriving at the cell ----
	float3 toSun = SharedData::DirLightDirection.xyz;  // toward the light
	float cosSun = dot(dir, toSun);
	float viewDepth = SharedData::GetScreenDepth(FrameBuffer::GetShadowDepth(pos));  // same depth the engine splits cascades by
	float3 sun = SharedData::DirLightColor.rgb * SunParams.x * ERFog::PhaseHG(cosSun, SunParams.y) * SunShadow(pos, viewDepth);
	float3 opposite = SharedData::DirLightColor.a * OppositeColor.rgb * SunParams.z * ERFog::PhaseHG(-cosSun, SunParams.w);
	float ambientAtten = exp(clamp(-OppositeColor.w * (absoluteZ - AmbientParams.w), -40.0, 0.0));
	float3 ambient = ERFog::AmbientColor() * AmbientParams.rgb * ambientAtten;
	if (SharedData::InInterior)
		sun = 0;  // interiors: the directional light is a fake (CS IsInterior); ambient + opposite only

	float4 current = float4(density * albedo * (sun + opposite + ambient), density);

	// ---- temporal: reproject this cell into last frame's volume ----
	[branch] if (Temporal.x > 0 && Temporal.y > 0.5)
	{
		float3 prevRel = pos + FrameBuffer::CameraPosAdjust.xyz - PrevPosAdjust.xyz;
		float4 clip = mul(PrevViewProj, float4(prevRel, 1));
		if (clip.w > 0) {
			float2 prevUV = float2(clip.x / clip.w * 0.5 + 0.5, 0.5 - clip.y / clip.w * 0.5);
			float prevSlice = ERFog::DistanceToSlice(length(prevRel));
			if (all(prevUV >= 0) && all(prevUV <= 1) && prevSlice >= 0 && prevSlice <= Grid.z) {
				float4 history = History.SampleLevel(LinearClamp, float3(prevUV, prevSlice * Grid.w), 0);
				current = lerp(current, history, Temporal.x);
			}
		}
	}

	Output[id] = current;
}
