#include "Common/FrameBuffer.hlsli"
#include "Common/Math.hlsli"
#include "Common/Random.hlsli"

#if defined(CSHADER)
SamplerState ShadowmapSampler : register(s0);
SamplerState ShadowmapVLSampler : register(s1);
SamplerState InverseRepartitionSampler : register(s2);
SamplerState NoiseSampler : register(s3);

Texture2DArray<float> ShadowmapTex : register(t0);
Texture2DArray<float> ShadowmapVLTex : register(t1);
Texture1D<float> InverseRepartitionTex : register(t2);
Texture3D<float> NoiseTex : register(t3);

RWTexture3D<float> DensityRW : register(u0);

#	define LinearSampler ShadowmapSampler

#	include "Common/Framebuffer.hlsli"
#	include "Common/SharedData.hlsli"

#	include "Common/ShadowSampling.hlsli"

cbuffer PerTechnique : register(b0)
{
	row_major float4x4 CameraViewProj : packoffset(c0);
	row_major float4x4 CameraViewProjInverse : packoffset(c4);
	float4x3 ShadowMapProj[3] : packoffset(c8);
	float3 EndSplitDistances : packoffset(c17.x);
	float ShadowMapCount : packoffset(c17.w);
	float EnableShadowCasting : packoffset(c18);
	float3 DirLightDirection : packoffset(c19);
	float3 TextureDimensions : packoffset(c20);
	float3 WindInput : packoffset(c21);
	float InverseDensityScale : packoffset(c21.w);
	float3 PosAdjust : packoffset(c22);
	float IterationIndex : packoffset(c22.w);
	float PhaseContribution : packoffset(c23.x);
	float PhaseScattering : packoffset(c23.y);
	float DensityContribution : packoffset(c23.z);
}

[numthreads(32, 32, 1)] void main(uint3 dispatchID : SV_DispatchThreadID) {
	const float3 StepCoefficients[] = {
		{ 0, 0, 0 },
		{ 0, 0, 0.001 },
		{ 0, 0.001, 0 },
		{ 0, 0.001, 0.001 },
		{ 0.001, 0, 0 },
		{ 0.001, 0, 0.001 },
		{ 0.001, 0.001, 0 },
		{ 0.001, 0.001, 0.001 }
	};

	float3 normalizedCoordinates = float3(dispatchID.xy + 0.5, dispatchID.z - 1.0) * rcp(TextureDimensions.xyz);
	float3 depthUv = normalizedCoordinates + StepCoefficients[IterationIndex];
	float depth = FrameBuffer::ToNativeDepth(InverseRepartitionTex.SampleLevel(InverseRepartitionSampler, depthUv.z, 0));
	float4 positionCS = float4(2 * depthUv.x - 1, 1 - 2 * depthUv.y, depth, 1);

	float4 positionWS = mul(CameraViewProjInverse, positionCS);
	positionWS *= rcp(positionWS.w);

	float4 positionCSShifted = mul(CameraViewProj, positionWS);
	positionCSShifted *= rcp(positionCSShifted.w);

	float shadowMapDepth = FrameBuffer::ToStandardDepth(positionCSShifted.z);

	bool noShadow = !SharedData::InInterior;
	float softShadow = noShadow ? 1.0 : 0.0;  // LiteShaders: fraction of lit taps (soft shadow test below)
	if (EndSplitDistances.z >= shadowMapDepth) {
		uint cascadeIndex = ShadowMapCount >= 3.0f && shadowMapDepth > EndSplitDistances.y ? 2 : shadowMapDepth > EndSplitDistances.x ? 1 :
		                                                                                                                                0;
		float shadowMapThreshold = cascadeIndex == 0 ? 0.01f : 0.0f;
		float4x3 lightProjectionMatrix = ShadowMapProj[cascadeIndex];

		float3 positionLS = mul(transpose(lightProjectionMatrix), float4(positionWS.xyz, 1)).xyz;
		// LiteShaders: soft shadow test (8 taps on a 2.5-texel disc) instead of one hard test per cell. Hard tests turned
		// the shadow map's texels into large blocks in the shafts without TAA (user 0.11.2; vanilla shows them too).
		float3 smDims;
		ShadowmapTex.GetDimensions(smDims.x, smDims.y, smDims.z);
		const float2 smTexel = 2.5 / max(smDims.xy, 1.0);
		static const float2 kShadowDisc[8] = { float2(1, 0), float2(0.707, 0.707), float2(0, 1), float2(-0.707, 0.707),
			float2(-1, 0), float2(-0.707, -0.707), float2(0, -1), float2(0.707, -0.707) };
		float lit = 0.0;
		[unroll] for (int k = 0; k < 8; ++k)
		{
			const float2 tapUV = positionLS.xy + kShadowDisc[k] * smTexel * ((k & 1) ? 1.0 : 0.5);
			lit += ShadowmapTex.SampleLevel(ShadowmapSampler, float3(tapUV, cascadeIndex), 0) >= positionLS.z - shadowMapThreshold ? 1.0 : 0.0;
		}
		softShadow = lit * 0.125;
		noShadow = softShadow > 0.0;

		if (EnableShadowCasting < 0.5) {
			float shadowMapVLValue = ShadowmapVLTex.SampleLevel(ShadowmapVLSampler, float3(positionLS.xy, cascadeIndex), 0);
			noShadow = noShadow & shadowMapVLValue >= positionLS.z - shadowMapThreshold;
			softShadow = noShadow ? softShadow : 0.0;
		}
	}

	float3 noiseUv = 0.0125 * (InverseDensityScale * (positionWS.xyz + WindInput));
	float noise = NoiseTex.SampleLevel(NoiseSampler, noiseUv, 0);
	float densityFactor = noise * (1 - 0.75 * smoothstep(0, 1, saturate(2 * positionWS.z / 300)));
	float densityContribution = lerp(1, densityFactor, DensityContribution);

	float3 viewDirection = normalize(positionWS.xyz);

	float LdotN = dot(-viewDirection, DirLightDirection);
	float phaseFactor = (1 - PhaseScattering * PhaseScattering) * rcp(4 * Math::PI * (1 - LdotN * PhaseScattering));
	float phaseContribution = lerp(1, phaseFactor, PhaseContribution);

	float lightAlignment = saturate(dot(viewDirection, SharedData::DirLightDirection.xyz));
	float godRayLobe = pow(lightAlignment, SharedData::volumetricLightingSettings.GodRayExponent);
	float godRayContribution = 1 + SharedData::volumetricLightingSettings.GodRayGain * godRayLobe;

	float shadowContribution = softShadow;

#	if defined(TERRAIN_SHADOWS) || defined(CLOUD_SHADOWS)
	shadowContribution *= sqrt(ShadowSampling::GetWorldShadow(positionWS.xyz, PosAdjust));
#	endif

	float vl = shadowContribution * densityContribution * phaseContribution * godRayContribution;

	DensityRW[dispatchID.xyz] = vl;
}
#endif
