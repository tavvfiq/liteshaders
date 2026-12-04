// ERDeferredLightsCS.hlsl: LiteShaders fully deferred lights, phases 1 (sun), 2 (point / spot lights) and 3 (shadowed point /
// spot lights from the LLF local shadow cache t102 / t103, LightLimitFix::GetLocalShadow, as the forward LIGHT_LIMIT_FIX loop).
// What: one compute pass over the G-buffer that adds the sun and the LLF clustered lights the forward Lighting PS skipped
// (LiteShaders/ERDeferredLights.hlsli decides which) to kMAIN (diffuse x albedo) and to its own specular texture (the
// composite adds it). Runs in src/Deferred.cpp Composite right after the final depth copy, before SSGI, SSS and the
// composite, so every later pass sees what the forward lighting produced (research section 6 C, "Where it runs").
// Why this way: the research's architecture C, clustered compute on LLF's clusters (no new culling); the lighting math is
// the forward shader's for the eligible vanilla materials (Lambert + Blinn-Phong x the ER key-light AO / contact
// weights), with the forward shader's own inputs: the engine shadow mask t14 with the forward screen-UV transform,
// ScreenSpaceShadows t45, ER AO t59, LLF t35-t37 (the same SRVs the Lighting PS read this frame). Concept only from Elden
// Ring (GXLightAcc / GXRend_TileBasedLighting: direct light accumulated per pixel from a light list); no ER code.
// Variants: ENABLE_LL (Linear Lighting), TERRAIN_BLENDING (R32_FLOAT depth view, as the composite), LS_DL_DEBUG_OUT (the
// debug output pass that paints the debug views over the finished frame, dispatched after the composite), LS_DL_PBR
// ("Include True PBR": True PBR pixels too, standard metal / roughness lobe, NOTES-dlight-pbr.md).
#include "Common/Color.hlsli"
#include "Common/ColorManagement.hlsli"
#include "Common/FrameBuffer.hlsli"
#include "Common/GBuffer.hlsli"
#include "Common/PreExposure.hlsli"
#include "Common/SharedData.hlsli"
#if defined(LS_DL_PBR) && !defined(LS_DL_DEBUG_OUT)
// the True PBR lobe's own building blocks (ERDeferredLights.hlsli EvaluatePbr / PbrLobeWeights use them)
#	include "Common/BRDF.hlsli"
#	include "Common/PBRMath.hlsli"
#	include "Common/Shading.hlsli"
#	include "LiteShaders/ERBRDF.hlsli"
#endif

#include "LiteShaders/ERDeferredLights.hlsli"

#if defined(LS_DL_DEBUG_OUT)
// ---- debug output pass: the views of src/Features/DeferredLights.cpp DebugView over the composited frame ----
// Backdrop = the G-buffer albedo, dimmed (the debug views replace kMAIN / MASKS2 data on Lighting pixels, so the
// composited frame is not trustworthy there). Per-frame statistics go to u1 for the LiteShaders log (read back late):
//   [0] pixels considered, [1] / [2] / [3] per view, [4] / [5] / [6] (.z a max) / [7] phase-3 extras (DeferredLights.cpp
//   ReadStats names them).
Texture2D<float4> DebugTexture : register(t0);           // written by the main pass: per-view payload (see main below)
Texture2D<unorm float3> AlbedoTexture : register(t1);
RWTexture2D<float4> MainRW : register(u0);
RWByteAddressBuffer Stats : register(u1);

float3 Turbo(float x)
{
	return Color::TurboColormap(saturate(x));
}

[numthreads(8, 8, 1)] void main(uint3 id : SV_DispatchThreadID) {
	if (any(id.xy >= uint2(SharedData::BufferDim.xy)))
		return;
	const uint mode = LsDeferredLights::DebugMode();
	const float4 d = DebugTexture[id.xy];
	float3 colour = AlbedoTexture[id.xy] * 0.3;
	uint4 stat = 0;   // added to Stats[0..3]; .z is a max
	uint4 stat2 = 0;  // added to Stats[4..7]; .z is a max
	if (mode == LsDeferredLights::DebugEligibility) {
		// d.x verdict (ERDeferredLights.hlsli Reason*), d.y 1 = a Lighting payload, d.z weight (MASKS2.z + PBR MASKS.y)
		if (d.y > 0.5) {
			// ERDeferredLights.hlsli Reason* order; 10-12 are the True PBR reasons (brown lobe, teal horizon, white range), 13-14
			// the phase-3 refinements of a deferred-lit pixel (olive a shadowed light stays forward, lime one is lit here)
			static const float3 kVerdict[15] = { float3(0.1, 0.9, 0.1), float3(0.35, 0.35, 0.35), float3(0.1, 0.2, 0.8),
				float3(0.6, 0.1, 0.8), float3(1.0, 0.5, 0.0), float3(0.0, 0.8, 0.9), float3(1.0, 0.0, 0.0), float3(1.0, 0.9, 0.0),
				float3(0.05, 0.05, 0.05), float3(1.0, 0.4, 0.7), float3(0.55, 0.3, 0.1), float3(0.0, 0.45, 0.45), float3(1.0, 1.0, 1.0),
				float3(0.5, 0.5, 0.0), float3(0.6, 1.0, 0.0) };
			const uint verdict = min((uint)(d.x + 0.5), 14u);
			const bool deferredLit = LsDeferredLights::IsDeferredLitReason(verdict) && d.z > 0.0;
			colour = lerp(colour, kVerdict[verdict], 0.75);
			if (deferredLit && d.z < 0.999)
				colour = lerp(colour, float3(0.7, 1.0, 0.7), 0.5);  // partial weight: blended, or sun self-shadowed
			stat = uint4(1, deferredLit ? 1 : 0, 0, d.z > 0.0 && d.z < 0.999 ? 1 : 0);
			stat2 = uint4(verdict == LsDeferredLights::ReasonShadowedOwned ? 1 : 0, verdict == LsDeferredLights::ReasonShadowedForward ? 1 : 0, 0, 0);
		}
	} else if (mode == LsDeferredLights::DebugDifference) {
		// d.x error in units of the stored format's last place (kMAIN / SPECULAR are R11G11B10_FLOAT by default), d.y 1 =
		// compared; black 0, blue 1 (quantisation), red 4+ (a real difference)
		if (d.y > 0.5) {
			colour = Turbo(d.x / 4.0);
			stat = uint4(1, (uint)min(d.x * 16.0, 1023.0), (uint)min(d.x * 16.0, 65535.0), d.x >= 4.0 ? 1 : 0);  // sum capped: no overflow at 4K
		}
	} else if (mode == LsDeferredLights::DebugLightCount) {
		// d.x lights the PS skipped, d.y lights the pass applied (points; sun counted as 512), d.z 1 = a Lighting payload
		if (d.z > 0.5) {
			const int diff = (int)(d.y + 0.5) - (int)(d.x + 0.5);
			if (diff == 0)
				colour = d.y > 0.5 ? lerp(colour, float3(0.1, 0.9, 0.1), 0.6) : colour;  // agree
			else
				colour = diff > 0 ? float3(1.0, 0.0, 0.0) : float3(0.0, 0.3, 1.0);  // red applied twice, blue missing
			stat = uint4(1, diff > 0 ? 1 : 0, (uint)abs(diff), diff < 0 ? 1 : 0);
		}
	} else if (mode == LsDeferredLights::DebugHeatMap) {
		// d.x owned point lights evaluated at the pixel (LLF cluster cap 256), d.y 1 = deferred-lit, d.z of them shadowed
		// (phase 3, cached); scale 0 .. 32, magenta hatching where d.z > 0
		if (d.y > 0.5) {
			colour = Turbo(d.x / 32.0);
			if (d.z > 0.5 && ((id.x + id.y) & 4u) != 0)
				colour = lerp(colour, float3(1.0, 0.0, 1.0), 0.6);
			stat = uint4(1, (uint)d.x, (uint)d.x, d.x >= 255.5 ? 1 : 0);
			stat2 = uint4(d.z > 0.5 ? 1 : 0, (uint)d.z, (uint)d.z, 0);
		}
	} else if (mode == LsDeferredLights::DebugLocalShadow) {
		// d.x largest |cache - engine mask| visibility over the compared lights, d.y 1 = compared, d.z 1 = only cache-only
		// shadowed lights (no engine map this frame)
		if (d.y > 0.5) {
			colour = Turbo(d.x);
			stat = uint4(1, (uint)(saturate(d.x) * 255.0 + 0.5), (uint)(saturate(d.x) * 255.0 + 0.5), d.x > 0.25 ? 1 : 0);
		} else if (d.z > 0.5) {
			colour = lerp(colour, float3(0.27, 0.51, 0.71), 0.75);
			stat2 = uint4(1, 0, 0, 0);
		}
	}
	MainRW[id.xy] = float4(PreExposure::Encode(colour), MainRW[id.xy].w);
	[branch] if (stat.x != 0)
	{
		Stats.InterlockedAdd(0, stat.x);
		Stats.InterlockedAdd(4, stat.y);
		Stats.InterlockedMax(8, stat.z);
		Stats.InterlockedAdd(12, stat.w);
	}
	[branch] if (any(stat2 != 0))
	{
		Stats.InterlockedAdd(16, stat2.x);
		Stats.InterlockedAdd(20, stat2.y);
		Stats.InterlockedMax(24, stat2.z);
		Stats.InterlockedAdd(28, stat2.w);
	}
}

#else
// ---- the light pass ----
#	include "LightLimitFix/LightLimitFix.hlsli"                // t35-t37 clusters, GetClusterIndex / GetAttenuation, t102-t103 local shadow cache + GetLocalShadow (forward code)
#	include "ScreenSpaceShadows/ScreenSpaceShadows.hlsli"      // t45, the forward contact-shadow read
#	include "LiteShaders/ERAO/ERAOApply.hlsli"                 // t59, the forward ER AO + contact-shadow read

#	if defined(LS_DL_PBR)
// True PBR variant ("Include True PBR"): ALBEDO / REFLECTANCE / MASKS2 are read and rewritten through UAVs (typed load +
// store of R10G10B10A2_UNORM / R11G11B10_FLOAT / R16G16B16A16_UNORM, checked by DeferredLights.cpp), so they are not
// bound as SRVs; MASKS.y = PbrMarker marks a pixel holding the raw True PBR material (ERDeferredLights.hlsli contract)
RWTexture2D<unorm float4> AlbedoRW : register(u3);
RWTexture2D<float3> ReflectanceRW : register(u4);
RWTexture2D<unorm float4> Masks2RW : register(u5);
Texture2D<float3> MasksTexture : register(t5);  // G-buffer MASKS: .y = PbrMarker where .x (SSS) = 0
#	else
Texture2D<unorm float3> AlbedoTexture : register(t0);  // ALBEDO: BaseColor x vertex colour on eligible pixels
Texture2D<float3> ReflectanceTexture : register(t2);   // specular tint on eligible pixels
Texture2D<unorm float4> Masks2Texture : register(t3);  // z = W x sun self-shadow
#	endif
Texture2D<unorm float3> NormalRoughnessTexture : register(t1);  // xy view normal, z encoded shininess (vanilla) / 1 - roughness (PBR)
#	if defined(TERRAIN_BLENDING)
Texture2D<float> DepthTexture : register(t4);
#	else
Texture2D<SCENE_DEPTH_FORMAT> DepthTexture : register(t4);
#	endif
Texture2D<float3> SpecularTexture : register(t8);  // SPECULAR: in the difference view, the PS's forward specular of the owned lights
Texture2D<float4> ShadowMaskTexture : register(t14);  // engine kSHADOW_MASK, .x = sun (Lighting PS TexShadowMaskSampler)
SamplerState LinearSampler : register(s0);

RWTexture2D<float4> MainRW : register(u0);
RWTexture2D<float3> SpecularOut : register(u1);  // R11G11B10_FLOAT, the G-buffer SPECULAR's format
RWTexture2D<float4> DebugOut : register(u2);  // bound in debug views only

[numthreads(8, 8, 1)] void main(uint3 id : SV_DispatchThreadID) {
	if (any(id.xy >= uint2(SharedData::BufferDim.xy)))
		return;
	const uint debugMode = LsDeferredLights::DebugMode();
#	if defined(LS_DL_PBR)
	const float4 masks2 = Masks2RW[id.xy];
	// the raw True PBR material is here: the owned weight is the PBR model's (shortcut: binary, so a blended pixel, a decal
	// over a deferred-lit wall, is lit by one model with the blended material; a blended deferred-lit True PBR draw over an
	// SSS surface (MASKS.x > 0) counts as vanilla. Upgrade with a second marker channel if either shows in the difference view)
	const bool rawPbr = LsDeferredLights::HasPbrMaterial(MasksTexture[id.xy].xy);
	const float weight = rawPbr ? 0.0 : masks2.z;     // the vanilla model's weight
	const float pbrWeight = rawPbr ? masks2.z : 0.0;  // the True PBR model's weight
	const float4 albedoIn = AlbedoRW[id.xy];
	const float3 reflectanceIn = ReflectanceRW[id.xy];
#	else
	const float4 masks2 = Masks2Texture[id.xy];
	const bool rawPbr = false;
	const float weight = masks2.z;
	const float pbrWeight = 0.0;
	const float4 albedoIn = float4(AlbedoTexture[id.xy], 1.0);
	const float3 reflectanceIn = ReflectanceTexture[id.xy];
#	endif
	const float depth = DepthTexture[id.xy];

	float3 diffuse = 0.0;
	float3 specular = 0.0;
	float3 albedo = 0.0;
	float3 specularTint = 0.0;
	float3 pbrDiffuse = 0.0;
	float3 pbrSpecular = 0.0;
	float3 pbrBaseColor = 0.0;
	uint pointCount = 0;
	uint sunCount = 0;
	uint shadowedCount = 0;      // phase 3: owned cached shadowed lights in the cluster (heat map)
	float localShadowDiff = 0.0;  // debug "local shadow": largest |cache - engine mask| over the compared lights
	uint localShadowCompared = 0, localShadowCacheOnly = 0;
	[branch] if ((weight > 0.0 || rawPbr) && abs(depth - FrameBuffer::FarPlaneDepth()) > 1e-6)
	{
		// the composite's reconstruction (DeferredCompositeCS.hlsl): camera-relative world position = Lighting's WorldPosition
		const float2 uv = (id.xy + 0.5) * SharedData::BufferDim.zw * FrameBuffer::DynamicResolutionParams2.xy;
		float4 positionWS = mul(FrameBuffer::CameraViewProjInverse, float4(2 * float2(uv.x, -uv.y + 1) - 1, depth, 1));
		positionWS.xyz /= positionWS.w;
		const float3 V = -normalize(positionWS.xyz);
		const float3 nr = NormalRoughnessTexture[id.xy];
		const float3 N = normalize(mul(FrameBuffer::CameraViewInverse, float4(GBuffer::DecodeNormal(nr.xy), 0)).xyz);
		const float shininess = LsDeferredLights::DecodeShininess(nr.z);
		specularTint = reflectanceIn;
		albedo = albedoIn.xyz;
		const bool hasSpecular = any(specularTint > 0.0);
		// inputs the PS read this frame; one the pass cannot see (view unbound at the pass, logged by DeferredLights.cpp) is skipped
		uint inputs = LsDeferredLights::Inputs();
		uint2 inputSize;
		ScreenSpaceShadows::ScreenSpaceShadowsTexture.GetDimensions(inputSize.x, inputSize.y);
		if (inputSize.x == 0)
			inputs &= ~LsDeferredLights::InputContactShadows;
		LsERAOShadow.GetDimensions(inputSize.x, inputSize.y);
		if (inputSize.x == 0)
			inputs &= ~LsDeferredLights::InputERAO;
		// ER AO (LS_ER_AO): x AO, y sun contact shadow, the PS's erAOShadow
		const float2 erAOShadow = (inputs & LsDeferredLights::InputERAO) ? LsERAO::Get(float4(id.xy + 0.5, depth, 1.0), true) : 1.0.xx;

#	if defined(LS_DL_PBR)
		// True PBR material from the stored contract (C, AO / metallic / specular level, 1 - roughness): the values the PS
		// lit this pixel's forward lights with
		LsDeferredLights::PbrSurface pbr = (LsDeferredLights::PbrSurface)0;
		const bool rig = (inputs & LsDeferredLights::InputERRig) != 0;
		[branch] if (rawPbr)
		{
			LsDeferredLights::PbrMaterial(albedo, reflectanceIn.y, reflectanceIn.z, pbr.baseColor, pbr.f0);
			pbr.ao = reflectanceIn.x;
			pbr.roughness = 1.0 - nr.z;
			// Lighting.hlsl: SpecularMultiScatter from the sun context's N.V (refracted view = view on these materials)
			pbr.multiScatter = SharedData::truePBRSettings.EnableMultiScatter != 0 ? PBR::SpecularMultiScatter(pbr.f0, pbr.roughness, saturate(abs(dot(N, V)) + EPSILON_DOT_CLAMP)) : 1.0;
			pbrBaseColor = pbr.baseColor;
		}
#	endif

		// lights only where a model owns them (a raw True PBR pixel whose weight a decal zeroed only gets its rewrite below)
		const bool lit = weight > 0.0 || pbrWeight > 0.0;

		// shadow mask: the forward transform, VPOS x DynamicResolutionParams2 x VPOSOffset (= 1 / buffer size, 0) then
		// the dynamic-resolution adjust (Lighting.hlsl shadowUV)
		const float2 shadowUV = FrameBuffer::GetDynamicResolutionAdjustedScreenPosition((id.xy + 0.5) * FrameBuffer::DynamicResolutionParams2.xy * SharedData::BufferDim.zw);

		// ---- phase 1: the sun (Lighting.hlsl directional block for these materials) ----
		[branch] if (lit && LsDeferredLights::SunOn())
		{
			const float3 L = SharedData::DirLightDirection.xyz;  // the PS keeps pixels whose PerGeometry sun differs forward
			const float NdotL = dot(N, L);
			float shadow = ShadowMaskTexture.SampleLevel(LinearSampler, shadowUV, 0).x;
			// contact shadows (SCREEN_SPACE_SHADOWS, DEFERRED branch: no surface test, lit side only)
			if ((inputs & LsDeferredLights::InputContactShadows) && !SharedData::InInterior && NdotL >= 0.0)
				shadow *= ScreenSpaceShadows::GetScreenSpaceShadows(float3(id.xy + 0.5, depth), uv, 0.0).x;
			// ER AO (LS_ER_AO): sun contact shadow through the key weight, key-light AO on diffuse and specular
			const bool erAO = (inputs & LsDeferredLights::InputERAO) != 0;
			const float erContact = lerp(1.0, erAOShadow.y, LiteParams::RigKey.z);
			const float keyAO = erAO ? lerp(1.0, erAOShadow.x, LiteParams::RigKey.y) : 1.0;
			const float3 sunColor = Color::DirectionalLight(SharedData::DirLightColor.xyz);
			// x self-shadow (parallax x NMS, stored by the PS) and blend weight, per model, then x the ER contact shadow
			[branch] if (weight > 0.0)
			{
				float vanillaShadow = shadow * weight;
				if (erAO)
					vanillaShadow *= erContact;
				float3 sunDiffuse = 0.0, sunSpecular = 0.0;
				LsDeferredLights::Evaluate(N, V, L, sunColor * vanillaShadow, shininess, hasSpecular, sunDiffuse, sunSpecular);
				diffuse += sunDiffuse * keyAO;
				specular += sunSpecular * keyAO;
			}
#	if defined(LS_DL_PBR)
			[branch] if (pbrWeight > 0.0)
			{
				float pbrShadow = shadow * pbrWeight;
				if (erAO)
					pbrShadow *= erContact;
				float3 sunDiffuse = 0.0, sunSpecular = 0.0;
				ERBRDF::LightWiden = LiteParams::RigKey.x;  // the sun / moon disc (Lighting.hlsl LS_ER_RIG)
				LsDeferredLights::EvaluatePbr(pbr, pbr.roughness, rig, N, V, L, sunColor * pbrShadow, sunDiffuse, sunSpecular);
				ERBRDF::LightWiden = 0.0;
				pbrDiffuse += sunDiffuse * keyAO;
				pbrSpecular += sunSpecular * keyAO;
			}
#	endif
			sunCount = 1;
		}

		// ---- phase 2: owned clustered point / spot lights (Lighting.hlsl LIGHT_LIMIT_FIX loop for these materials) ----
		[branch] if (lit && LsDeferredLights::PointsOn())
		{
			uint gridSize, gridStride;
			LightLimitFix::lightGrid.GetDimensions(gridSize, gridStride);
			const float3 viewPosition = mul(FrameBuffer::CameraView, float4(positionWS.xyz, 1)).xyz;
			uint clusterIndex = 0;
			[branch] if (gridSize > 0 && LightLimitFix::GetClusterIndex(FrameBuffer::ViewToUV(viewPosition), viewPosition.z, clusterIndex))
			{
				const uint count = LightLimitFix::lightGrid[clusterIndex].lightCount;
				const uint offset = LightLimitFix::lightGrid[clusterIndex].offset;
				float3 pointDiffuse = 0.0, pointSpecular = 0.0;
				float3 pbrPointDiffuse = 0.0, pbrPointSpecular = 0.0;
				// the forward loop's screenNoise (Lighting.hlsl: IGN of SV_Position = pixel centre), the local shadow PCF rotation
				const float screenNoise = Random::InterleavedGradientNoise(id.xy + 0.5, SharedData::FrameCount);
				// LLF contact shadows (Lighting.hlsl DEFERRED && LLF_CONTACT_SHADOWS): 0 steps while off; marches t17, the depth the
				// PS marched (DeferredLights.cpp binds the PS's view)
				float contactShadowStrengthScale = 0.0;
				const uint contactShadowSteps = LightLimitFix::GetContactShadowSteps(viewPosition.z, contactShadowStrengthScale);
				[loop] for (uint i = 0; i < count; i++)
				{
					const LightLimitFix::Light light = LightLimitFix::lights[LightLimitFix::lightList[offset + i]];
					if (!LsDeferredLights::OwnsLight(light.lightFlags))
						continue;
					pointCount++;
					const bool localShadowed = (light.lightFlags & LightLimitFix::LightFlags::LocalShadow) != 0;  // owned only in phase 3
					shadowedCount += localShadowed ? 1 : 0;
					const float3 lightDirection = light.positionWS.xyz - positionWS.xyz;
					const float lightDist = length(lightDirection);
					const float intensity = LightLimitFix::GetAttenuation(lightDist, light);
					if (intensity < 1e-5)
						continue;
					float3 lightColor = Color::PointLight(light.color.xyz) * intensity * light.fade;
					const float3 L = normalize(lightDirection);
					float shadowComponent = 1.0;  // the forward loop's: the local shadow, else 1 (owned lights carry no engine mask)
					// phase 3: the forward LocalShadow branch (Lighting.hlsl LIGHT_LIMIT_FIX loop): the depth-buffer surface position
					// (forward DEFERRED: GetVisibleSurfacePositionFromDepth), the world eye (FirstPerson is 0 on owned pixels: main view
					// only), no skinned receiver offset (owned materials are never SKINNED: LS_DL_MATERIAL / LS_DL_PBR_MATERIAL, the
					// forward localShadowSkinned), the same screen noise; x the light, as the forward lightColor x lightShadow
					[branch] if (localShadowed)
					{
						const float localShadow = LightLimitFix::GetLocalShadow(LinearSampler, light.localShadowIndex, positionWS.xyz, FrameBuffer::CameraPosAdjust.xyz, L, false, screenNoise);
						lightColor *= localShadow;
						shadowComponent = localShadow;
						[branch] if (debugMode == LsDeferredLights::DebugLocalShadow)
						{
							// LightLimitFix.cpp puts the light's engine mask channel in shadowLightIndex while the engine also rendered it
							// this frame (255 otherwise); no shader reads it there without the Shadow flag
							if (light.shadowLightIndex < 4u) {
								const float maskShadow = ShadowMaskTexture.SampleLevel(LinearSampler, shadowUV, 0)[light.shadowLightIndex];
								localShadowDiff = max(localShadowDiff, abs(localShadow - maskShadow));
								localShadowCompared++;
							} else
								localShadowCacheOnly++;
						}
					}
					// the forward contact-shadow gate: lit side of the shading normal, unshadowed so far, not a Simple light
					[branch] if (contactShadowSteps > 0 && shadowComponent > 0.0 && dot(N, L) > 0.0 && !(light.lightFlags & LightLimitFix::LightFlags::Simple))
					{
						const float3 lightVectorVS = mul((float3x3)FrameBuffer::CameraView, lightDirection);
						lightColor *= LightLimitFix::ContactShadows(LinearSampler, viewPosition, screenNoise, lightVectorVS, lightDist, contactShadowSteps, contactShadowStrengthScale);
					}
					[branch] if (weight > 0.0)
						LsDeferredLights::Evaluate(N, V, L, lightColor, shininess, hasSpecular, pointDiffuse, pointSpecular);
#	if defined(LS_DL_PBR)
					// the forward loop's pointLightMaterial: roughness widened by the light's size (LightWiden stays 0)
					[branch] if (pbrWeight > 0.0)
						LsDeferredLights::EvaluatePbr(pbr, LightLimitFix::GetSphereLightRoughness(pbr.roughness, light.sourceRadius, lightDist), rig, N, V, L,
							lightColor, pbrPointDiffuse, pbrPointSpecular);
#	endif
				}
				diffuse += pointDiffuse * weight;
				specular += pointSpecular * weight;
				pbrDiffuse += pbrPointDiffuse * pbrWeight;
				pbrSpecular += pbrPointSpecular * pbrWeight;
			}
		}

		// direct diffuse x (BaseColor x vertex colour) in scene space, as the PS adds it to colour before the encode; True
		// PBR: x base colour x PBRLightingScale (its vertex colour is 1), Lighting.hlsl
		// (the difference view keeps the PS's forward reference in kMAIN instead)
		if (lit && debugMode != LsDeferredLights::DebugDifference)
			MainRW[id.xy] = float4(MainRW[id.xy].xyz + PreExposure::Encode(diffuse * albedo + pbrDiffuse * pbrBaseColor * Color::PBRLightingScale), MainRW[id.xy].w);

#	if defined(LS_DL_PBR)
		// the forward ALBEDO / REFLECTANCE of the PBR pixel, now that its raw material is used up (SSGI, Dynamic Cubemaps,
		// ER Reflections and the composite run after this pass); also where a decal zeroed the weight (nothing lit here then)
		[branch] if (rawPbr)
		{
			float3 lobeAlbedo, lobeReflectance;
			LsDeferredLights::PbrLobeWeights(pbr, N, V, (inputs & LsDeferredLights::InputERAO) ? lerp(1.0, erAOShadow.x, LiteParams::RigMisc.y) : 1.0,
				lobeAlbedo, lobeReflectance);
			AlbedoRW[id.xy] = float4(lobeAlbedo, albedoIn.w);
			ReflectanceRW[id.xy] = lobeReflectance;
			// MASKS2.z keeps only the vanilla share: the composite zeroes REFLECTANCE and ER Reflections skip pixels by it
			Masks2RW[id.xy] = float4(masks2.xy, weight, masks2.w);
		}
#	endif
	}
	// specular x tint (vanilla) / x PBRLightingScale (True PBR), as the PS's SPECULAR
	const float3 passSpecular = specular * specularTint + pbrSpecular * Color::PBRLightingScale;
	SpecularOut[id.xy] = PreExposure::Encode(passSpecular);

	[branch] if (debugMode != LsDeferredLights::DebugOff && debugMode != LsDeferredLights::DebugDoubleCount)
	{
		const bool isPayload = masks2.y > 0.99999;  // the Lighting PS marks its debug payload with MASKS2.y = 1
		const float totalWeight = weight + pbrWeight;
		float4 d = 0.0;
		if (debugMode == LsDeferredLights::DebugEligibility) {
			d = float4(masks2.x * LsDeferredLights::ReasonScale, isPayload ? 1.0 : 0.0, totalWeight, 0.0);
		} else if (debugMode == LsDeferredLights::DebugDifference) {
			// the PS stored its forward evaluation of the owned lights (diffuse x albedo in kMAIN, specular in SPECULAR, both
			// encoded); compare in the stored encoding, in units of the last place of that value (R11G11B10: 6-bit mantissa)
			[branch] if (isPayload && totalWeight > 0.0)
			{
				const float3 refDiffuse = MainRW[id.xy].xyz;
				const float3 refSpecular = SpecularTexture[id.xy];
				const float3 defDiffuse = PreExposure::Encode(diffuse * albedo + pbrDiffuse * pbrBaseColor * Color::PBRLightingScale);
				const float3 defSpecular = PreExposure::Encode(passSpecular);
				const float3 ulpDiffuse = exp2(floor(log2(max(max(refDiffuse, defDiffuse), 1e-6))) - 6.0);
				const float3 ulpSpecular = exp2(floor(log2(max(max(refSpecular, defSpecular), 1e-6))) - 6.0);
				const float3 errDiffuse = abs(refDiffuse - defDiffuse) / ulpDiffuse;
				const float3 errSpecular = abs(refSpecular - defSpecular) / ulpSpecular;
				d = float4(max(max(max(errDiffuse.x, errDiffuse.y), errDiffuse.z), max(max(errSpecular.x, errSpecular.y), errSpecular.z)), 1.0, 0.0, 0.0);
			}
		} else if (debugMode == LsDeferredLights::DebugLightCount) {
			const uint2 skipped = LsDeferredLights::UnpackCounts(masks2.x);
			d = float4(skipped.x + 512 * skipped.y, pointCount + 512 * sunCount, isPayload ? 1.0 : 0.0, 0.0);
		} else if (debugMode == LsDeferredLights::DebugHeatMap) {
			d = float4(pointCount, totalWeight > 0.0 ? 1.0 : 0.0, shadowedCount, 0.0);
		} else if (debugMode == LsDeferredLights::DebugLocalShadow) {
			d = float4(localShadowDiff, localShadowCompared > 0 ? 1.0 : 0.0, localShadowCompared == 0 && localShadowCacheOnly > 0 ? 1.0 : 0.0, 0.0);
		}
		DebugOut[id.xy] = d;
	}
}
#endif
