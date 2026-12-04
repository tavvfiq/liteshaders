// ERAOResolveCS.hlsl: full-resolution resolve of ER AO + contact shadows (cs_5_0, 8x8 groups).
//   AO: depth-aware (bilateral) upsample of the half-resolution result: the 4 nearest half-res texels weighted
//       bilinearly and by how close their stored view depth is to this pixel's, so no halos at depth edges.
//   Contact shadow: a short march from the pixel toward the sun in camera-relative world space, each step projected
//       to the screen; a step that lands behind the depth buffer (within a thickness) is occluded. The start is
//       jittered per pixel and frame; fades out with distance. Exteriors with a sun only (Enable.y).
// Output u0 = (AO, contact shadow), read by the replaced Lighting / RunGrass at PS t59 (ERAOApply.hlsli).
#include "LiteShaders/ERAO/ERAOCommon.hlsli"

Texture2D<float2> AOHalf : register(t1);
// x AO, y contact shadow, z view depth / 1000 of the surface they belong to (ERAOApply.hlsli matches fragments against
// it; 0 = no surface). Own depth instead of PS t17, whose binding under Reverse-Z depends on draw order (user 0.10.9).
RWTexture2D<float4> Output : register(u0);

[numthreads(8, 8, 1)] void main(uint3 id : SV_DispatchThreadID)
{
	if (any(id.xy >= (uint2)FullSize.xy))
		return;

	const float depth = DepthTex.Load(int3(id.xy, 0));
	[branch] if (depth >= 1.0)
	{
		Output[id.xy] = float4(1.0, 1.0, 0.0, 0.0);
		return;
	}
	const float viewZ = SharedData::GetScreenDepth(depth);
	const float2 uv = (id.xy + 0.5) * FullSize.zw;

	// ---- AO: bilateral upsample ----
	const float2 hp = uv * HalfSize.xy - 0.5;
	const int2 base = (int2)floor(hp);
	const float2 f = hp - base;
	float sum = 0.0, weights = 0.0;
	[unroll] for (int t = 0; t < 4; ++t)
	{
		const int2 o = int2(t & 1, t >> 1);
		const float2 s = AOHalf.Load(int3(clamp(base + o, 0, int2(HalfSize.xy) - 1), 0));
		const float bilinear = (o.x ? f.x : 1.0 - f.x) * (o.y ? f.y : 1.0 - f.y);
		const float w = bilinear * exp(-abs(s.y - viewZ) / (0.02 * viewZ)) + 1e-6;
		sum += s.x * w;
		weights += w;
	}
	const float ao = saturate(sum / weights);

	// ---- contact shadow toward the sun ----
	float shadow = 1.0;
	[branch] if (Enable.y > 0.5 && viewZ < ShadowParams.w)
	{
		const float3 P = ERAO::PositionAt(uv, depth);
		const float3 L = normalize(SharedData::DirLightDirection.xyz);
		const uint steps = clamp((uint)ShadowParams.y, 1u, 64u);
		const float stepLength = ShadowParams.x / steps;
		const float noise = Random::InterleavedGradientNoise(id.xy, (uint)AOParams2.w);
		const float bias = 0.5 + 0.001 * viewZ;
		[loop] for (uint i = 0; i < steps; ++i)
		{
			const float3 Q = P + L * (bias + (i + noise) * stepLength);
			const float4 clip = mul(FrameBuffer::CameraViewProj, float4(Q, 1));
			if (clip.w <= 0.0)
				break;
			const float2 quv = float2(clip.x / clip.w * 0.5 + 0.5, 0.5 - clip.y / clip.w * 0.5);
			if (any(quv < 0.0) || any(quv >= 1.0))
				break;
			const float behind = clip.w - SharedData::GetScreenDepth(ERAO::DepthAt(quv));
			if (behind > 0.001 * clip.w && behind < ShadowParams.z) {
				shadow = (float)i / steps * 0.5;  // occluders further along the ray cast a softer shadow
				break;
			}
		}
		const float fade = saturate((ShadowParams.w - viewZ) / (0.2 * ShadowParams.w));
		shadow = lerp(1.0, shadow, fade);
	}

	Output[id.xy] = float4(ao, shadow, viewZ * 0.001, 0.0);
}
