// ERAOCS.hlsl: ER AO at half resolution with temporal accumulation (cs_5_0, 8x8 groups over the AO target).
// Per pixel: 8 symmetric sample pairs on a disk whose screen radius is a world radius over view depth (clamped),
// rotated per pixel and per frame (interleaved gradient noise). A pair occludes when both samples rise toward the
// camera around the pixel (a crease): the more the two directions fold toward each other, the more it occludes.
// Samples further than twice the radius away are ignored (range check), so distant geometry never darkens.
// Output u0 = (AO, view depth); the previous frame's output (t1) is reprojected through the previous camera and
// blended in when the depth it stored matches.
#include "LiteShaders/ERAO/ERAOCommon.hlsli"

Texture2D<float2> History : register(t1);
RWTexture2D<float2> Output : register(u0);

[numthreads(8, 8, 1)] void main(uint3 id : SV_DispatchThreadID)
{
	if (any(id.xy >= (uint2)HalfSize.xy))
		return;

	const float2 uv = (id.xy + 0.5) * HalfSize.zw;
	const float depth = ERAO::DepthAt(uv);
	[branch] if (depth >= 1.0)
	{
		Output[id.xy] = float2(1.0, 1e7);  // sky
		return;
	}
	const float3 P = ERAO::PositionAt(uv, depth);
	const float viewZ = SharedData::GetScreenDepth(depth);

	float ao = 1.0;
	const float radiusPx = min(AOParams.x * ERAO::FocalPixels() / max(viewZ, 1.0), AOParams.y);
	[branch] if (Enable.x > 0.5 && radiusPx >= 1.0)
	{
		const float noise = Random::InterleavedGradientNoise(id.xy, (uint)AOParams2.w);
		const float range2 = 4.0 * AOParams.x * AOParams.x;
		float occlusion = 0.0, pairs = 0.0;
		[unroll] for (int k = 0; k < 8; ++k)
		{
			const float angle = (k + noise) * (3.14159265 / 8.0);  // pairs are symmetric: half a turn covers the disk
			const float r = radiusPx * (0.2 + 0.8 * frac(noise + k * 0.618034));
			const float2 offset = float2(cos(angle), sin(angle)) * r * FullSize.zw;
			const float2 uv1 = uv + offset, uv2 = uv - offset;
			if (any(uv1 < 0.0) || any(uv1 >= 1.0) || any(uv2 < 0.0) || any(uv2 >= 1.0))
				continue;  // off screen: no depth there, the pair says nothing
			pairs += 1.0;
			const float3 v1 = ERAO::PositionAt(uv1, ERAO::DepthAt(uv1)) - P;
			const float3 v2 = ERAO::PositionAt(uv2, ERAO::DepthAt(uv2)) - P;
			const float l1 = dot(v1, v1), l2 = dot(v2, v2);
			const float fold = dot(v1, v2) * rsqrt(max(l1 * l2, 1e-8));     // -1 flat .. 1 fully folded
			const float towardCamera = dot(v1 + v2, -P) > 0.0 ? 1.0 : 0.0;  // concave as seen from the camera
			const float inRange = saturate(1.0 - max(l1, l2) / range2);
			occlusion += towardCamera * saturate(fold * 0.5 + 0.5) * inRange;
		}
		ao = pow(saturate(1.0 - AOParams.z * occlusion / max(pairs, 1.0)), AOParams.w);
	}

	float2 result = float2(ao, viewZ);
	[branch] if (AOParams2.y > 0.0 && AOParams2.z > 0.5)
	{
		const float3 prevRel = P + FrameBuffer::CameraPosAdjust.xyz - PrevPosAdjust.xyz;
		const float4 clip = mul(PrevViewProj, float4(prevRel, 1));
		if (clip.w > 0.0) {
			const float2 prevUV = float2(clip.x / clip.w * 0.5 + 0.5, 0.5 - clip.y / clip.w * 0.5);
			if (all(prevUV >= 0.0) && all(prevUV < 1.0)) {
				const float2 history = History.Load(int3(prevUV * HalfSize.xy, 0));
				if (abs(history.y - clip.w) < 0.05 * clip.w)  // also rejects NaN
					result.x = lerp(ao, history.x, AOParams2.y);
			}
		}
	}
	Output[id.xy] = result;
}
