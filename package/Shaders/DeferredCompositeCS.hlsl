
#include "Common/BRDF.hlsli"
#include "Common/ColorManagement.hlsli"
#include "Common/FrameBuffer.hlsli"
#include "Common/GBuffer.hlsli"
#include "Common/MotionBlur.hlsli"
#include "Common/Shading.hlsli"
#include "Common/SharedData.hlsli"
#include "Common/Spherical Harmonics/SphericalHarmonics.hlsli"

Texture2D<float3> SpecularTexture : register(t0);
Texture2D<unorm float3> AlbedoTexture : register(t1);
Texture2D<unorm float3> NormalRoughnessTexture : register(t2);
Texture2D<float3> MasksTexture : register(t3);
#if defined(LS_DEFERRED_LIGHTS)
// LiteShaders deferred lights (src/Features/DeferredLights.cpp): MASKS2 is RGBA16, .z = deferred-lit weight; the pass's
// specular (ERDeferredLightsCS.hlsl) comes in at t28 (unbound = the pass did not run this frame)
Texture2D<unorm float4> Masks2Texture : register(t14);
Texture2D<float3> LsDeferredSpecular : register(t28);
#else
Texture2D<unorm float2> Masks2Texture : register(t14);  // LiteShaders: .y = vanilla SSR mask (MASKS2 R16G16, src/Deferred.cpp)
#endif

RWTexture2D<float4> MainRW : register(u0);
RWTexture2D<float4> NormalTAAMaskSpecularMaskRW : register(u1);
RWTexture2D<float2> MotionVectorsRW : register(u2);

// 24/32-bit depth: TerrainBlending ON -> R32_FLOAT (no unorm),
// OFF -> R24_UNORM_X8_TYPELESS game depth (unorm).
#if defined(TERRAIN_BLENDING)
Texture2D<float> DepthTexture : register(t4);
#else
Texture2D<SCENE_DEPTH_FORMAT> DepthTexture : register(t4);
#endif

#if defined(DYNAMIC_CUBEMAPS) || defined(CAPSULE_SHADOWS)
SamplerState LinearSampler : register(s0);
#endif

#if defined(DYNAMIC_CUBEMAPS)
Texture2D<float3> ReflectanceTexture : register(t5);
TextureCube<float3> EnvTexture : register(t6);
TextureCube<float3> EnvReflectionsTexture : register(t7);
#endif

#if defined(CAPSULE_SHADOWS)
Texture2D<unorm float2> CapsuleOcclusionTexture : register(t16);

float2 UpsampleCapsuleOcclusion(uint2 pixel)
{
	uint2 size;
	CapsuleOcclusionTexture.GetDimensions(size.x, size.y);
	uint2 base = pixel >> 1;
	uint2 span = pixel & 1;
	float centerDepth = SharedData::GetScreenDepth(DepthTexture[pixel]);

	float2 occlusion = 0.0;
	float totalWeight = 0.0;
	[unroll] for (uint i = 0; i < 4; i++)
	{
		uint2 offset = uint2(i & 1, i >> 1);
		if (any(offset > span))
			continue;
		uint2 texel = min(base + offset, size - 1);
		float tapDepth = SharedData::GetScreenDepth(DepthTexture[texel * 2]);
		float difference = abs(tapDepth - centerDepth) / max(centerDepth * 0.02, 1.0);
		float weight = exp2(-difference * difference) + 1e-4;
		occlusion += CapsuleOcclusionTexture[texel] * weight;
		totalWeight += weight;
	}
	return occlusion / totalWeight;
}
#endif

#if defined(SKYLIGHTING)
#	define SKYLIGHTING_PROBE_REGISTER t8
#	define SKYLIGHTING_COVERAGE_REGISTER t18
#	define SKYLIGHTING_ZENITH_REGISTER t19
#	include "Skylighting/Skylighting.hlsli"
#endif

#if defined(SSGI) || defined(SSR)
#	include "NRD/NRDReblurSH.hlsli"
#endif

#if defined(DEBUG_VIEW)
cbuffer DeferredDebugCB : register(b13)
{
	uint DebugView;
	float3 DebugPad;
};
#endif

float GetSpecularOcclusionFromAmbientOcclusion(float NdotV, float ao, float roughness)
{
	return saturate(pow(abs(NdotV + ao), exp2(-16.0 * roughness - 1.0)) - 1.0 + ao);
}

#if defined(SSGI)
Texture2D<float4> SsgiTexture : register(t9);
#	if defined(SSGI_SH)
Texture2D<float4> SsgiSH1Texture : register(t10);
#	endif

float SampleSSGIAO(uint2 pixCoord)
{
#	if defined(SSGI_SH)
	NRD_SG sg = REBLUR_BackEnd_UnpackSh(SsgiTexture[pixCoord], SsgiSH1Texture[pixCoord]);
	return saturate(sg.normHitDist);
#	else
	float4 data = SsgiTexture[pixCoord];
	float normHitDist;
	float3 radiance;
	REBLUR_BackEnd_UnpackRadianceAndNormHitDist(data, radiance, normHitDist);
	return saturate(normHitDist);
#	endif
}
#endif

#if defined(LS_SSGI)
// LiteShaders SSGI = the pre-NRD CS port (src/Features/ScreenSpaceGI.cpp): Bottled a4085e248^ DeferredCompositeCS.hlsl
// SampleSSGI on LiteShaders' AO / IL Y / IL CoCg at t25-t27 (src/Deferred.cpp kSSGISlot; unbound = SSGI idle this frame),
// apply amounts LiteParams::SSGI.y (AO) / .z (IL) as in the forward apply (LiteShaders/SSGI/SSGIApply.hlsli)
#	include "LiteShaders/LiteParams.hlsli"
Texture2D<float> LsSsgiAoTexture : register(t25);
Texture2D<float4> LsSsgiYTexture : register(t26);
Texture2D<float2> LsSsgiCoCgTexture : register(t27);

void SampleLsSSGI(uint2 pixCoord, float3 normalWS, out float ao, out float3 il)
{
	ao = 1 - LsSsgiAoTexture[pixCoord];
	float ssgiIlY = SphericalHarmonics::SHHallucinateZH3Irradiance(LsSsgiYTexture[pixCoord], normalWS);
	il = max(0, Color::YCoCgToRGB(float3(ssgiIlY, LsSsgiCoCgTexture[pixCoord]))) * LiteParams::SSGI.z;
}
#endif

#if defined(LS_ER_GI)
// LiteShaders ER GI Volume bounce for deferred pixels (src/Features/ERGIVolume.cpp, LiteShaders/ERGI/ERGIComposite.hlsli):
// volumes at t30-t35, ER AO at t36; applied only while the composite owns it (GIParams.w bit 4, the PS skip it then)
#	include "LiteShaders/ERGI/ERGIComposite.hlsli"
#endif

#if defined(LS_SSGI) || defined(LS_ER_GI)
// LiteShaders: the ambient the Lighting PS added (vanilla DALC chroma x albedo, luma from MASKS.z), clamped so that
// removing it never takes kMAIN below 0. Shared by the SSGI branch and ER GI's "ambient replace" without SSGI.
float3 LsRebuildAmbient(float3 a_normalWS, float3 a_albedo, float a_masksZ, float3 a_diffuseColor)
{
	float3 directionalAmbientColor = Color::Ambient(max(0, SharedData::GetAmbient(a_normalWS))) * a_albedo;
	directionalAmbientColor = Color::RGBToYCoCg(directionalAmbientColor);
	directionalAmbientColor.x = a_masksZ;
	directionalAmbientColor = max(0, Color::YCoCgToRGB(directionalAmbientColor));

	float maxScale = 1.0;
	if (directionalAmbientColor.x > 0.0)
		maxScale = min(maxScale, a_diffuseColor.x / directionalAmbientColor.x);
	if (directionalAmbientColor.y > 0.0)
		maxScale = min(maxScale, a_diffuseColor.y / directionalAmbientColor.y);
	if (directionalAmbientColor.z > 0.0)
		maxScale = min(maxScale, a_diffuseColor.z / directionalAmbientColor.z);
	return directionalAmbientColor * maxScale;
}
#endif

#if defined(LS_ER_REFLECTIONS)
// LiteShaders ER Reflections as the composite's traced term (src/Features/ERReflections.cpp Trace, before this pass):
// rgb = the hit's kMAIN colour (pre-exposure encoded, scene space), a = hit availability (0 = keep the cube)
Texture2D<float4> LsErReflectionsTexture : register(t29);
#endif

#if defined(SSR)
Texture2D<float4> SsrTexture : register(t13);

void SampleSSRTracedSpecular(uint2 pixCoord, out float3 specularRadiance, out float normHitDist)
{
	float4 data = SsrTexture[pixCoord];
	REBLUR_BackEnd_UnpackRadianceAndNormHitDist(data, specularRadiance, normHitDist);
}
#endif

#if defined(IBL)
#	if !defined(DYNAMIC_CUBEMAPS)
#		undef IBL
#	else
#		define IBL_DEFERRED
#		include "IBL/IBL.hlsli"
#	endif
#endif

#if defined(PHYSICAL_SKY)
#	define PS_DEFERRED_RSRCS
#	define PS_DEFERRED_SAMPLERS
#	include "PhysicalSky/Common.hlsli"
// Texture3D<float4> TexApLut : register(t15);
// SamplerState SampSv : register(s2);
#endif

[numthreads(8, 8, 1)] void main(uint3 dispatchID : SV_DispatchThreadID) {
	// Early exit if dispatch thread is outside screen bounds
	if (any(dispatchID.xy >= uint2(SharedData::BufferDim.xy)))
		return;

	float2 uv = float2(dispatchID.xy + 0.5) * SharedData::BufferDim.zw;
#if defined(CAPSULE_SHADOWS)
	float2 capsuleVisibility = 1.0 - UpsampleCapsuleOcclusion(dispatchID.xy);
#endif
	uv *= FrameBuffer::DynamicResolutionParams2.xy;  // adjust for dynamic res

	float3 normalGlossiness = NormalRoughnessTexture[dispatchID.xy];
	float3 normalVS = GBuffer::DecodeNormal(normalGlossiness.xy);

	float3 diffuseColor = PreExposure::Decode(MainRW[dispatchID.xy].xyz);
	float3 specularColor = PreExposure::Decode(SpecularTexture[dispatchID.xy]);
#if defined(LS_DEFERRED_LIGHTS)
	specularColor += PreExposure::Decode(LsDeferredSpecular[dispatchID.xy]);  // the screen-space lights' specular
#endif
#if defined(CAPSULE_SHADOWS)
	specularColor *= capsuleVisibility.y;
#endif
	float3 albedo = AlbedoTexture[dispatchID.xy];

#if defined(DEBUG_VIEW)
	float3 inputDiffuseColor = diffuseColor;
#endif

	float depth = DepthTexture[dispatchID.xy];
	float4 positionWS = float4(2 * float2(uv.x, -uv.y + 1) - 1, depth, 1);
	positionWS = mul(FrameBuffer::CameraViewProjInverse, positionWS);
	positionWS.xyz = positionWS.xyz / positionWS.w;

#ifdef REVERSE_Z
	if (depth == 0.0)
#else
	if (depth == 1.0)
#endif
		MotionVectorsRW[dispatchID.xy] = MotionBlur::GetSSMotionVector(positionWS, positionWS);  // Apply sky motion vectors

	float glossiness = normalGlossiness.z;

#if defined(DEBUG_VIEW)
	float3 debugV = -normalize(positionWS.xyz);
	float3 debugCubemapIrradiance = 0;
#endif

	float3 linDiffuseColor = ColorManagement::SceneToLinear(diffuseColor);
	float3 normalWS = normalize(mul(FrameBuffer::CameraViewInverse, float4(normalVS, 0)).xyz);

#if defined(SKYLIGHTING)
	float3 positionMS = positionWS.xyz;
	// Normal-biased, like forward Lighting.hlsl: a reflection-vector bias slides along grazing surfaces and shows the probe grid.
	sh2 skylightingSH = Skylighting::Sample(positionMS, normalWS);
#endif

	float ssgiAo = 1.0;

#if defined(LS_ER_GI)
	// ER GI Volume bounce, once per deferred pixel: x albedo (the lobe weight the PS used, scene space; it already holds
	// the vertex colour = vertex AO, and ER grass writes its root occlusion into it), occluded by ER AO via the rig weight
	const bool lsGIOwn = LsERGIComposite::Owns() && abs(depth - FrameBuffer::FarPlaneDepth()) > 1e-6;
	float3     lsGIAlbedo = 0.0;
	float      lsGIOcc = 1.0;
	bool       lsGIDone = false;
	[branch] if (lsGIOwn)
	{
		lsGIAlbedo = LsERGIComposite::Sample(positionWS.xyz, normalWS) * albedo;
		lsGIOcc = lerp(1.0, LsERGIComposite::AOAt(dispatchID.xy, depth), LiteParams::RigMisc.x);
	}
#endif

#if defined(LS_SSGI)
	// Bottled a4085e248^ composite SSGI block (non-IBL ambient: the composite IBL branch needs Dynamic Cubemaps)
	uint2 lsSsgiSize;
	LsSsgiAoTexture.GetDimensions(lsSsgiSize.x, lsSsgiSize.y);
	if (lsSsgiSize.x != 0 && abs(depth - FrameBuffer::FarPlaneDepth()) > 1e-6) {
		float3 ssgiIl;
		SampleLsSSGI(dispatchID.xy, normalWS, ssgiAo, ssgiIl);

		// Masks2.x stores 1 - vertexAO; the ambient already carries vertex AO, so it is not applied twice
		float vertexAO = 1.0 - Masks2Texture[dispatchID.xy].x;
		ssgiAo = saturate(ssgiAo / max(vertexAO, EPSILON_DIVISION));
		ssgiAo = lerp(1.0, ssgiAo, LiteParams::SSGI.y);

		float3 linAlbedo = ColorManagement::SceneToLinear(albedo / Color::PBRLightingScale);
		float3 multiBounceSSGIAo = MultiBounceAO(linAlbedo, ssgiAo);

		// the ambient the Lighting PS added: vanilla DALC chroma x albedo, luma from MASKS.z
		float3 directionalAmbientColor = LsRebuildAmbient(normalWS, albedo, MasksTexture[dispatchID.xy].z, diffuseColor);

		diffuseColor = max(0.0, diffuseColor - directionalAmbientColor);
#	if defined(LS_ER_GI)
		[branch] if (lsGIOwn && LiteParams::GIParams.y > 0.0)  // ER GI "ambient replace": the bounce stands in for part of it
			directionalAmbientColor = ColorManagement::SceneColor::ScaleByLinear(directionalAmbientColor, LsERGIComposite::AmbientScale(lsGIAlbedo * lsGIOcc, directionalAmbientColor));
#	endif
		diffuseColor = ColorManagement::SceneColor::ScaleByLinear(diffuseColor, sqrt(multiBounceSSGIAo));
		directionalAmbientColor = ColorManagement::SceneColor::ScaleByLinear(directionalAmbientColor, multiBounceSSGIAo);
		diffuseColor += directionalAmbientColor;
		linDiffuseColor = ColorManagement::SceneToLinear(diffuseColor);

#	if defined(LS_ER_GI)
		// ER GI: the bounce takes the ambient's multi-bounce AO; SSGI replaces it where SSGI has data (never the sum)
		[branch] if (lsGIOwn)
		{
			linDiffuseColor += LsERGIComposite::CombineIL(ColorManagement::SceneToLinear(lsGIAlbedo) * lsGIOcc * multiBounceSSGIAo, ssgiIl * linAlbedo);
			lsGIDone = true;
		}
		else
			linDiffuseColor += ssgiIl * linAlbedo;
#	else
		linDiffuseColor += ssgiIl * linAlbedo;
#	endif
	}
#elif defined(SSGI)
	if (abs(depth - FrameBuffer::FarPlaneDepth()) > 1e-6 && SharedData::ssgiSettings.Enabled != 0) {
		float3 multiBounceSSGIAo = 1.0;
		ssgiAo = SampleSSGIAO(dispatchID.xy);
		if (SharedData::ssgiSettings.ReplaceAmbient == 0)
			ssgiAo = pow(max(ssgiAo, EPSILON_DIVISION), SharedData::ssgiSettings.AOPower);
		float3 linAlbedo = ColorManagement::SceneToLinear(albedo / Color::PBRLightingScale);
		float vertexAO = 1.0 - Masks2Texture[dispatchID.xy].x;
		ssgiAo = saturate(ssgiAo / max(vertexAO, EPSILON_DIVISION));
#	if defined(CAPSULE_SHADOWS)
		ssgiAo *= capsuleVisibility.x;
#	endif
		multiBounceSSGIAo = MultiBounceAO(linAlbedo, ssgiAo);

		if (SharedData::ssgiSettings.ReplaceAmbient != 0) {
			// IL replaces directional ambient in the deferred main view, so there is no ambient term to reconstruct here.
			linDiffuseColor *= sqrt(multiBounceSSGIAo);
#	if defined(CAPSULE_SHADOWS)
			linDiffuseColor *= capsuleVisibility.y;
#	endif
		} else {
			float3 directionalAmbientColor = 0;

#	if defined(IBL)
			if (SharedData::iblSettings.EnableIBL) {
				float3 vanillaDALC = Color::Ambient(max(0, SharedData::GetAmbient(normalWS)));

#		if defined(SKYLIGHTING)
				float skylightingDiffuse = Skylighting::EvaluateDiffuse(skylightingSH, normalWS, Skylighting::GetFadeOutFactor(positionMS));
				directionalAmbientColor = ImageBasedLighting::GetDiffuseIBLOccluded(vanillaDALC, -normalWS, skylightingDiffuse, positionWS.xyz) * albedo;
#		else
				directionalAmbientColor = ImageBasedLighting::GetDiffuseIBL(vanillaDALC, -normalWS, positionWS.xyz) * albedo;
#		endif

				directionalAmbientColor = Color::RGBToYCoCg(directionalAmbientColor);
				directionalAmbientColor.x = MasksTexture[dispatchID.xy].z;
				directionalAmbientColor = Color::YCoCgToRGB(directionalAmbientColor);
				directionalAmbientColor = max(0, directionalAmbientColor);
			} else
#	endif
			{
				directionalAmbientColor = Color::Ambient(max(0, SharedData::GetAmbient(normalWS)));
				directionalAmbientColor *= albedo;

				directionalAmbientColor = Color::RGBToYCoCg(directionalAmbientColor);
				directionalAmbientColor.x = MasksTexture[dispatchID.xy].z;
				directionalAmbientColor = Color::YCoCgToRGB(directionalAmbientColor);
				directionalAmbientColor = max(0, directionalAmbientColor);
			}

			float maxScale = 1.0;
			if (directionalAmbientColor.x > 0.0)
				maxScale = min(maxScale, diffuseColor.x / directionalAmbientColor.x);
			if (directionalAmbientColor.y > 0.0)
				maxScale = min(maxScale, diffuseColor.y / directionalAmbientColor.y);
			if (directionalAmbientColor.z > 0.0)
				maxScale = min(maxScale, diffuseColor.z / directionalAmbientColor.z);
			directionalAmbientColor *= maxScale;

			diffuseColor = max(0.0, diffuseColor - directionalAmbientColor);
			diffuseColor = ColorManagement::SceneColor::ScaleByLinear(diffuseColor, sqrt(multiBounceSSGIAo));
#	if defined(CAPSULE_SHADOWS)
			diffuseColor = ColorManagement::SceneColor::ScaleByLinear(diffuseColor, capsuleVisibility.y);
#	endif

			directionalAmbientColor = ColorManagement::SceneColor::ScaleByLinear(directionalAmbientColor, multiBounceSSGIAo);
			diffuseColor += directionalAmbientColor;
			linDiffuseColor = ColorManagement::SceneToLinear(diffuseColor);
		}
	}
#	if defined(CAPSULE_SHADOWS)
	else
		linDiffuseColor *= capsuleVisibility.x * capsuleVisibility.y;
#	endif
#elif defined(CAPSULE_SHADOWS)
	linDiffuseColor *= capsuleVisibility.x * capsuleVisibility.y;
#endif

#if defined(LS_ER_GI)
	// ER GI without SSGI (not compiled in, or idle this frame): add the bounce; "ambient replace" removes that share
	// of the rebuilt ambient from kMAIN first. In scene space, as the PS did (identity under Linear Lighting): without
	// LL a linear-space add of a small bounce to a lit pixel all but vanishes after the gamma encode.
	[branch] if (lsGIOwn && !lsGIDone)
	{
		float3 lsScene = ColorManagement::LinearToScene(linDiffuseColor);
		[branch] if (LiteParams::GIParams.y > 0.0)
		{
			const float3 lsAmbient = LsRebuildAmbient(normalWS, albedo, MasksTexture[dispatchID.xy].z, diffuseColor);
			const float  lsScale = LsERGIComposite::AmbientScale(lsGIAlbedo * lsGIOcc, lsAmbient);
			lsScene = max(0.0, lsScene - lsAmbient + ColorManagement::SceneColor::ScaleByLinear(lsAmbient, lsScale));  // as the PS scaled it
		}
		linDiffuseColor = ColorManagement::SceneToLinear(lsScene + lsGIAlbedo * lsGIOcc);
	}
#endif

	float3 color = linDiffuseColor + specularColor;

#if defined(DYNAMIC_CUBEMAPS)

	float3 reflectance = ReflectanceTexture[dispatchID.xy];
#	if defined(LS_DEFERRED_LIGHTS)
	if (Masks2Texture[dispatchID.xy].z > 0.0)
		reflectance = 0.0;  // deferred-lit vanilla pixel: REFLECTANCE carried the specular tint (forward value there is 0)
#	endif

	if (any(reflectance > 0.0)) {
		float3 V = -normalize(positionWS.xyz);
		float3 R = reflect(-V, normalWS);

		float roughness = 1.0 - glossiness;
		float level = roughness * 8.0;

		sh2 specularLobe = SphericalHarmonics::FauxSpecularLobe(normalWS, V, roughness);

		float3 finalIrradiance = 0;
		{
			float directionalAmbientColorSpecular = Color::RGBToLuminance(Color::Ambient(max(0, SharedData::GetAmbient(R)))) * Color::ReflectionNormalisationScale;

#	if defined(SKYLIGHTING)
			sh2 skylightingSpecularSH = Skylighting::SampleSpecular(skylightingSH, positionMS);
			float skylightingFadeOut = Skylighting::GetHorizontalFadeOutFactor(positionMS);
			float skylightingSpecular = Skylighting::EvaluateSpecular(skylightingSpecularSH, specularLobe, skylightingFadeOut);
			float skylightingVisibility = Skylighting::EvaluateVisibility(skylightingSpecularSH, skylightingFadeOut);
#	endif

#	if defined(IBL)
			if (SharedData::iblSettings.EnableIBL) {
				float3 envSample = EnvTexture.SampleLevel(LinearSampler, R, level);
				float3 fullSample = EnvReflectionsTexture.SampleLevel(LinearSampler, R, level);
				float3 envSpecular, skySpecular;

				if (SharedData::iblSettings.DALCMode >= 2) {
					float envLum = Color::RGBToLuminance(EnvTexture.SampleLevel(LinearSampler, R, 15));
					envSpecular = ColorManagement::SceneToLinear((envSample / max(envLum, 0.001)) * directionalAmbientColorSpecular) * SharedData::iblSettings.DALCAmount;
					skySpecular = ColorManagement::SceneToLinear(max(0, fullSample - envSample)) * SharedData::iblSettings.SkySpecularIBLScale;
				} else {
					float3 ratio = ImageBasedLighting::GetIBLRatio();
					envSpecular = ColorManagement::SceneToLinear(envSample * ratio) * SharedData::iblSettings.EnvIBLScale;
					skySpecular = ColorManagement::SceneToLinear(max(0, fullSample - envSample)) * SharedData::iblSettings.SkySpecularIBLScale;
				}
#		if defined(SKYLIGHTING)
				if (!SharedData::InInterior && SharedData::iblSettings.SkylightingAffectsEnv != 0)
					envSpecular *= skylightingVisibility;
				skySpecular *= skylightingSpecular;
#		elif defined(INTERIOR)
				skySpecular = 0;
#		endif
				if (SharedData::InInterior) {
					skySpecular = 0;
				}

				finalIrradiance = envSpecular + skySpecular;
			} else
#	endif
			{
#	if defined(INTERIOR)
				float3 specularIrradiance = EnvTexture.SampleLevel(LinearSampler, R, level);
				float specularIrradianceLuminance = Color::RGBToLuminance(EnvTexture.SampleLevel(LinearSampler, R, 15));
				specularIrradiance = (specularIrradiance / max(specularIrradianceLuminance, 0.001)) * directionalAmbientColorSpecular;
				finalIrradiance = ColorManagement::SceneToLinear(specularIrradiance);
#	elif defined(SKYLIGHTING)
				float3 specularIrradianceReflections = 0.0;
				if (skylightingSpecular > 0.0) {
					specularIrradianceReflections = EnvReflectionsTexture.SampleLevel(LinearSampler, R, level);
					float lum = Color::RGBToLuminance(EnvReflectionsTexture.SampleLevel(LinearSampler, R, 15));
					specularIrradianceReflections = (specularIrradianceReflections / max(lum, 0.001)) * directionalAmbientColorSpecular;
					specularIrradianceReflections = ColorManagement::SceneToLinear(specularIrradianceReflections);
				}
				float3 specularIrradiance = 0.0;
				if (skylightingSpecular < 1.0) {
					specularIrradiance = EnvTexture.SampleLevel(LinearSampler, R, level);
					float lum = Color::RGBToLuminance(EnvTexture.SampleLevel(LinearSampler, R, 15));
					float dalcScaled = ColorManagement::SceneColor::ScaleByLinear(directionalAmbientColorSpecular, skylightingSpecular);
					specularIrradiance = (specularIrradiance / max(lum, 0.001)) * dalcScaled;
					specularIrradiance = ColorManagement::SceneToLinear(specularIrradiance);
				}
				finalIrradiance = lerp(specularIrradiance, specularIrradianceReflections, skylightingSpecular);
#	else
				float3 specularIrradiance = EnvReflectionsTexture.SampleLevel(LinearSampler, R, level);
				float specularIrradianceLuminance = Color::RGBToLuminance(EnvReflectionsTexture.SampleLevel(LinearSampler, R, 15));
				specularIrradiance = (specularIrradiance / max(specularIrradianceLuminance, 0.001)) * directionalAmbientColorSpecular;
				finalIrradiance = ColorManagement::SceneToLinear(specularIrradiance);
#	endif
			}

#	if defined(DEBUG_VIEW)
			debugCubemapIrradiance = finalIrradiance;
#	endif

#	if defined(SSR)
			if (SharedData::ssrSettings.Enabled != 0) {
				float3 tracedSpecular;
				float specNormHitDist;
				SampleSSRTracedSpecular(dispatchID.xy, tracedSpecular, specNormHitDist);

				float tracedAvailability = saturate(specNormHitDist / NRD_EPS);
				float3 fallbackIrradiance = finalIrradiance * SharedData::ssrSettings.SpecCubemapMult;
				finalIrradiance = lerp(fallbackIrradiance, tracedSpecular, tracedAvailability);
			}
#	endif

#	if defined(LS_ER_REFLECTIONS)
			{
				// Bottled's SSR formula above with the ER trace in place of NRD: traced radiance over the cube by availability
				// (unbound t29 reads 0: cube unchanged)
				float4 lsTraced = LsErReflectionsTexture[dispatchID.xy];
				finalIrradiance = lerp(finalIrradiance, ColorManagement::SceneToLinear(PreExposure::Decode(lsTraced.rgb)), saturate(lsTraced.a));
			}
#	endif

#	if defined(LS_SSGI)
			// Bottled specular occlusion from the SSGI AO (ssgiAo = 1 when SSGI was idle: no change)
			finalIrradiance *= GetSpecularOcclusionFromAmbientOcclusion(saturate(dot(normalWS, V)), ssgiAo, roughness);
#	elif defined(SSGI)
			if (SharedData::ssgiSettings.Enabled != 0) {
				float ssgiSpecAo = GetSpecularOcclusionFromAmbientOcclusion(saturate(dot(normalWS, V)), ssgiAo, roughness);
				finalIrradiance *= ssgiSpecAo;
			}
#		if defined(CAPSULE_SHADOWS)
			else
				finalIrradiance *= capsuleVisibility.x;
#		endif
#	elif defined(CAPSULE_SHADOWS)
			finalIrradiance *= capsuleVisibility.x;
#	endif
		}

		color += reflectance * finalIrradiance;
	}

#endif

	color = ColorManagement::LinearToScene(color);

#if defined(PHYSICAL_SKY)
	if (SharedData::physSkyData.enabled && depth < 1 - 1e-6) {
		color.xyz = PhysSky::CompositeAerialPerspective(color.xyz, normalize(positionWS.xyz), dispatchID.xy, length(positionWS.xyz), PhysSky::SampSv);
	}
#endif

#if defined(DEBUG)

	if (uv.x < 0.5 && uv.y < 0.5) {
		color = color;
	} else if (uv.x < 0.5) {
		color = albedo;
	} else if (uv.y < 0.5) {
		color = normalVS;
	} else {
		color = glossiness;
	}

#endif

#if defined(DEBUG_VIEW)

	if (DebugView != 0) {
		float roughness = 1.0 - glossiness;

		if (DebugView == 1) {
			color = albedo;
		} else if (DebugView == 2) {
#	if defined(DYNAMIC_CUBEMAPS)
			color = ReflectanceTexture[dispatchID.xy];
#	else
			color = 0;
#	endif
		} else if (DebugView == 3) {
			color = normalVS;
		} else if (DebugView == 4) {
			color = roughness;
		} else if (DebugView == 5) {
			color = MasksTexture[dispatchID.xy];
		} else if (DebugView == 6) {
			color = inputDiffuseColor;
		} else if (DebugView == 7) {
			color = ColorManagement::LinearToScene(max(specularColor, 0));
		} else if (DebugView == 8) {
#	if defined(SSGI)
#		if defined(SSGI_SH)
			NRD_SG sg = REBLUR_BackEnd_UnpackSh(SsgiTexture[dispatchID.xy], SsgiSH1Texture[dispatchID.xy]);
			color = NRD_SG_ResolveDiffuse(sg, normalWS, debugV, roughness);
#		else
			float normHitDist;
			REBLUR_BackEnd_UnpackRadianceAndNormHitDist(SsgiTexture[dispatchID.xy], color, normHitDist);
#		endif
			color = ColorManagement::LinearToScene(max(color, 0));
#	else
			color = 0;
#	endif
		} else if (DebugView == 9) {
#	if defined(SSR)
			float normHitDist;
			REBLUR_BackEnd_UnpackRadianceAndNormHitDist(SsrTexture[dispatchID.xy], color, normHitDist);
			color = ColorManagement::LinearToScene(max(color, 0));
#	else
			color = 0;
#	endif
		} else if (DebugView == 10) {
#	if defined(DYNAMIC_CUBEMAPS)
			color = ColorManagement::LinearToScene(max(debugCubemapIrradiance, 0));
#	else
			color = 0;
#	endif
		}
	}

#endif

	MainRW[dispatchID.xy] = float4(PreExposure::Encode(color), 1.0);
	NormalTAAMaskSpecularMaskRW[dispatchID.xy] = float4(GBuffer::EncodeNormalVanilla(normalVS), 0.0, Masks2Texture[dispatchID.xy].y);  // LiteShaders: SSR mask back
}
