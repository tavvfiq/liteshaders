#include "Common/DummyVSTexCoord.hlsl"
#include "Common/FrameBuffer.hlsli"
#include "Common/Random.hlsli"
#include "Common/SharedData.hlsli"

typedef VS_OUTPUT PS_INPUT;

struct PS_OUTPUT
{
	float VL: SV_Target0;
};

#if defined(PSHADER)
SamplerState DepthSampler : register(s0);
SamplerState PreviousFrameSampler : register(s1);
SamplerState VLSampler : register(s2);
SamplerState RepartitionSampler : register(s3);
SamplerState NoiseGradSamplerSampler : register(s4);
SamplerState MotionVectorsSampler : register(s5);
SamplerState PreviousDepthSampler : register(s6);

Texture2D<float4> DepthTex : register(t0);
Texture2D<float4> PreviousFrameTex : register(t1);
Texture3D<float4> VLTex : register(t2);
Texture1D<float4> RepartitionTex : register(t3);
Texture2D<float4> NoiseGradSamplerTex : register(t4);
Texture2D<float4> MotionVectorsTex : register(t5);
Texture2D<float4> PreviousDepthTex : register(t6);

cbuffer PerGeometry : register(b2)
{
	float4 g_IntensityX_TemporalY : packoffset(c0);
};

PS_OUTPUT main(PS_INPUT input)
{
	PS_OUTPUT psout;
	static const float kVLThresholdBias = 1.0 / 128.0;

	float2 screenPosition = FrameBuffer::GetDynamicResolutionAdjustedScreenPosition(input.TexCoord);
	float depth = FrameBuffer::ToStandardDepth(DepthTex.Sample(DepthSampler, screenPosition).x);

	float repartition = clamp(RepartitionTex.SampleLevel(RepartitionSampler, depth, 0).x, 0, 0.9999);
	// LiteShaders: the VL volume is coarse and each cell is lit or shadowed outright; the game relies on TAA (Bottled on
	// DLSS) to hide the cell edges, without it they show as hard squares in shafts (user video 14-43-24, vanilla too).
	// 8 trilinear taps on a rotated 1-cell disc + half-slice offsets = a soft tent across ~3 cells.
	float3 vlDims;
	VLTex.GetDimensions(vlDims.x, vlDims.y, vlDims.z);
	const float3 vlTexel = 1.0 / max(vlDims, 1.0);
	static const float2 kDisc[8] = { float2(0.92, 0.38), float2(-0.38, 0.92), float2(-0.92, -0.38), float2(0.38, -0.92),
		float2(0.38, 0.92), float2(-0.92, 0.38), float2(-0.38, -0.92), float2(0.92, -0.38) };
	float vlSum = 0.0;
	[unroll] for (int k = 0; k < 8; ++k)
	{
		const float r = (k < 4) ? 0.6 : 1.2;
		const float3 offset = float3(kDisc[k] * r * vlTexel.xy, ((k & 1) ? 0.5 : -0.5) * vlTexel.z);
		vlSum += VLTex.SampleLevel(VLSampler, float3(input.TexCoord, repartition) + offset, 0).x;
	}
	float vl = g_IntensityX_TemporalY.x * (vlSum * 0.125);

	const bool dither = !SharedData::enbSettings.Enable || !SharedData::enbSettings.GameVolumetricRaysDisableDithering;
	float noiseGrad = 0.0;
	[branch] if (dither)
		noiseGrad = 0.03125 * NoiseGradSamplerTex.Sample(NoiseGradSamplerSampler, 0.125 * (input.Position.xy + Random::TemporalTileOffset(SharedData::FrameCount, 8.0))).x;

	float adjustedVl = max(0.0, noiseGrad + vl - kVLThresholdBias);

	if (0.001 < g_IntensityX_TemporalY.y) {
		float2 motionVector = MotionVectorsTex.Sample(MotionVectorsSampler, screenPosition).xy;
		float2 previousTexCoord = input.TexCoord + motionVector;
		bool isValid = previousTexCoord.x >= 0 && previousTexCoord.x < 1 && previousTexCoord.y >= 0 && previousTexCoord.y < 1;
		float2 previousScreenPosition = FrameBuffer::GetPreviousDynamicResolutionAdjustedScreenPosition(previousTexCoord);
		float previousVl = PreviousFrameTex.Sample(PreviousFrameSampler, previousScreenPosition).x;
		float previousDepth = FrameBuffer::ToStandardDepth(PreviousDepthTex.Sample(PreviousDepthSampler, previousScreenPosition).x);

		float temporalContribution = g_IntensityX_TemporalY.y * (1 - smoothstep(0, 1, min(1, 100 * abs(depth - previousDepth))));
		psout.VL = lerp(adjustedVl, previousVl, temporalContribution * isValid);
	} else {
		psout.VL = adjustedVl;
	}

	return psout;
}
#endif
