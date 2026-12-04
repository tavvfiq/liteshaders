// ERDeferredLights.hlsli: LiteShaders fully deferred lights, phases 1 (sun), 2 (point / spot lights) and 3 (shadowed point
// / spot lights with a slot in the LLF local shadow cache, NOTES-dlight-shadows.md).
// What: the one place where the forward Lighting PS (DEFERRED variant, tools/patches/86-deferred-lights.patch) and the
// screen-space light pass (LiteShaders/ERDeferredLightsCS.hlsl, src/Features/DeferredLights.cpp) agree on who lights a
// pixel, so every light is applied by exactly one of them.
// Why: docs/ER_DEFERRED_LIGHTING_RESEARCH.md sections 2.3-2.4 (G-buffer room), 3.2 (per-object light rules), 3.4 (the
// forward shader skips what the pass owns), 4 (what stays forward), 7 (phases); deviations in NOTES-dlight.md.
// Concept only from Elden Ring (GXLightAcc / TileBasedLighting: lights accumulated in screen space); no ER code.
//
// Contract, written by the Lighting PS on an eligible pixel and read by the pass:
//   MASKS2.z           W x sun self-shadow. W = 1 deferred-lit, 0 forward-lit; it blends with the draw's alpha like
//                      every G-buffer target, so a forward-lit decal over a deferred-lit wall leaves (1 - a) of the
//                      wall's light to the pass (MASKS2.w is the blend alpha, so it cannot carry data).
//   NORMALROUGHNESS.z  1 - (2 / (shininess + 2))^0.25 (vanilla pixels store 0 there otherwise; nothing reads it)
//   REFLECTANCE.rgb    SpecularColor x Glossiness x specular LOD fade (vanilla pixels store 0 there otherwise; the
//                      composite zeroes it again on MASKS2.z > 0, DeferredCompositeCS.hlsl LS_DEFERRED_LIGHTS)
// True PBR pixels ("Include True PBR", LiteParams.DeferredLights.w bit InputTruePBR; NOTES-dlight-pbr.md). The G-buffer
// has no free channel for F0 / base colour / AO (ALBEDO and REFLECTANCE hold the indirect lobe weights that SSGI, Dynamic
// Cubemaps and ER Reflections read), so an owned PBR pixel carries its raw material there until the light pass, which
// lights it and then writes the real lobe weights back (UAVs), before any of those passes runs:
//   MASKS2.z           W x sun self-shadow, as above (one owned weight for both models)
//   MASKS.y            PbrMarker (64): the raw PBR material is in ALBEDO / REFLECTANCE and the owned weight is the PBR
//                      model's. Binary (> PbrMarkerMin) and only where MASKS.x = 0: SSS ids are 0..3 (skin 1, PBR
//                      subsurface 2 / 3, never owned), and the marker stays above them under alpha decals (64 (1 - a))
//                      and multiplicative effect decals alike. The pass rewrites ALBEDO / REFLECTANCE wherever the marker
//                      is (also where such a decal zeroed MASKS2.z) and sets MASKS2.z to 0 there, so the composite's
//                      REFLECTANCE zeroing and ER Reflections' deferred-lit test see vanilla pixels only
//   ALBEDO.rgb         C = linear base colour x PBR vertex colour (F0 = lerp(specular level, C, metallic), base colour =
//                      LinearToPBRMaterial(C) x (1 - metallic), Lighting.hlsl material setup) -> pass: indirect diffuse weight
//   REFLECTANCE.rgb    material AO, metallic, specular level                                  -> pass: indirect specular weight
//   NORMALROUGHNESS    view normal and 1 - roughness (as forward), written as exact 10-bit unorm values
// The PS lights such a pixel's other lights with exactly these stored (snapped) values, so both paths agree bit for bit
// on the inputs. Vanilla pixels keep the contract above.
// No resources and no cbuffer of its own: b13 LiteParams only (LiteShaders/LiteParams.hlsli).
#ifndef LITESHADERS_ER_DEFERRED_LIGHTS_HLSLI
#define LITESHADERS_ER_DEFERRED_LIGHTS_HLSLI

#include "LiteShaders/LiteParams.hlsli"

// ---- material classes the pass can light exactly (research section 4) ----
// Vanilla (non True PBR) Lighting materials whose direct light is Lambert + Blinn-Phong (Common/LightingEval.hlsli
// EvaluateLighting). Excluded, so they stay forward: True PBR (its F0 + base colour have no G-buffer channel), skin /
// face / hair / eyes / fur, skinned meshes, env-mapped and multi-layer-parallax (ALBEDO holds envColor), snow / sparkle /
// anisotropic specular, LOD and world map, ER foliage on trees (needs per-pixel thickness), and every define whose sun
// term the pass does not mirror. CUBEMAP_REFLECTIONS without LANDSCAPE has no point-light loop at all.
#if defined(DEFERRED) && defined(LIGHTING) && !defined(TRUE_PBR) && !defined(SKINNED) && !defined(SKIN) && !defined(FACEGEN) && \
	!defined(FACEGEN_RGB_TINT) && !defined(HAIR) && !defined(EYE) && !defined(ENVMAP) && !defined(MULTI_LAYER_PARALLAX) &&          \
	!defined(SNOW) && !defined(SPARKLE) && !defined(ANISO_LIGHTING) && !defined(LOD) && !defined(LODLANDSCAPE) &&                     \
	!defined(LODOBJECTS) && !defined(LODOBJECTSHD) && !defined(WORLD_MAP) && !defined(FUR_SHELLS) && !defined(CS_HAIR_SHADING) &&      \
	!defined(CS_SKIN_SHADING) && !defined(VANILLA_FRESNEL) && !defined(EMAT_ENVMAP) && !defined(NIGHT_EYE) &&                          \
	!defined(PHYSICAL_SKY) && !defined(EXP_HEIGHT_FOG) && !defined(VOLUMETRIC_SHADOWS) && !defined(SKYLIGHTING_SHADOW_VIS) &&          \
	!(defined(TREE_ANIM) && defined(LS_ER_FOLIAGE)) && !(defined(CUBEMAP_REFLECTIONS) && !defined(LANDSCAPE))
#	define LS_DL_MATERIAL 1
#else
#	define LS_DL_MATERIAL 0
#endif

// True PBR materials the pass can light exactly: the standard metal / roughness lobe (Common/PBR.hlsli GetDirectLightInput
// without subsurface / coat / fuzz / hair, micro shadows, multiscatter; Common/PBRMath.hlsli SpecularMicrofacet incl. the
// LS_ER_RIG widening). Excluded at compile time, beyond the list above: skinned meshes, TREE_ANIM (foliage BRDF: other kD /
// N.L terms), GLINT (glint NDF), LOD_LAND_BLEND (LOD colour lerp). Per pixel the PS also keeps PBR lobes, wet / snow / changed
// materials and horizon-occluded reflections forward (Lighting.hlsl, Reason*Pbr below).
#if defined(DEFERRED) && defined(LIGHTING) && defined(TRUE_PBR) && !defined(SKINNED) && !defined(TREE_ANIM) && !defined(GLINT) && \
	!defined(LOD_LAND_BLEND) && !defined(SKIN) && !defined(FACEGEN) && !defined(FACEGEN_RGB_TINT) && !defined(HAIR) && !defined(EYE) &&  \
	!defined(ENVMAP) && !defined(MULTI_LAYER_PARALLAX) && !defined(SNOW) && !defined(SPARKLE) && !defined(ANISO_LIGHTING) &&           \
	!defined(LOD) && !defined(LODLANDSCAPE) && !defined(LODOBJECTS) && !defined(LODOBJECTSHD) && !defined(WORLD_MAP) &&                \
	!defined(FUR_SHELLS) && !defined(CS_HAIR_SHADING) && !defined(CS_SKIN_SHADING) && !defined(VANILLA_FRESNEL) &&                   \
	!defined(EMAT_ENVMAP) && !defined(NIGHT_EYE) && !defined(PHYSICAL_SKY) && !defined(EXP_HEIGHT_FOG) &&                            \
	!defined(VOLUMETRIC_SHADOWS) && !defined(SKYLIGHTING_SHADOW_VIS) && !(defined(CUBEMAP_REFLECTIONS) && !defined(LANDSCAPE))
#	define LS_DL_PBR_MATERIAL 1
#else
#	define LS_DL_PBR_MATERIAL 0
#endif

namespace LsDeferredLights
{
	// b13 LiteParams.DeferredLights.z: debug views (src/Features/DeferredLights.cpp DebugView)
	static const uint DebugOff = 0;
	static const uint DebugEligibility = 1;  // why each pixel is (not) deferred-lit
	static const uint DebugDifference = 2;   // forward-evaluated owned lights vs the pass, same frame
	static const uint DebugDoubleCount = 3;  // probe: both paths light owned lights (eligible pixels must exactly double)
	static const uint DebugLightCount = 4;   // lights the PS skipped vs lights the pass applied (double / missing)
	static const uint DebugHeatMap = 5;      // owned lights per pixel (+ owned shadowed lights, hatched)
	static const uint DebugLocalShadow = 6;  // phase 3: cache visibility vs the engine mask channel, per owned shadowed light

	// b13 LiteParams.DeferredLights.w bits: inputs of the Lighting PS the pass mirrors (set from the feature defines)
	static const uint InputContactShadows = 1;  // SCREEN_SPACE_SHADOWS (PS t45)
	static const uint InputERAO = 2;            // LS_ER_AO (PS t59)
	static const uint InputTruePBR = 4;         // "Include True PBR": PBR pixels may be deferred-lit (pass variant LS_DL_PBR)
	static const uint InputERRig = 8;           // LS_ER_RIG: the PBR lobe uses ER widening + Hammon visibility (PBRMath.hlsli)
	static const uint InputShadowedLights = 16; // "Shadowed lights" (phase 3): LocalShadow lights (a cache slot this frame) are owned

	// eligibility verdicts (debug view 1 colours them)
	static const uint Eligible = 0;
	static const uint ReasonMaterial = 1;     // permutation excluded (LS_DL_MATERIAL 0)
	static const uint ReasonView = 2;         // not the main world view (reflection, first person, menus)
	static const uint ReasonShadowFlags = 3;  // the draw does not take the sun shadow mask (no DefShadow + ShadowDir)
	static const uint ReasonMaterialFlags = 4;  // rim / soft / back lighting, additive layer, ER GGX vanilla specular
	static const uint ReasonSurface = 5;      // wet, snow-covered (normal changed), caustics: inputs the pass cannot see
	static const uint ReasonSunMismatch = 6;  // the draw's sun (PerGeometry) differs from the frame sun the pass uses
	static const uint ReasonSelfShadow = 7;   // per-light parallax / normal-map shadows (point lights stay forward)
	static const uint ReasonOff = 8;          // both phases off
	static const uint ReasonShadowUV = 9;     // the draw's shadow-mask UV transform (PerTechnique VPOSOffset) is not the
	                                          // one the pass uses (1 / buffer size, 0): the sun mask would be misaligned
	static const uint ReasonPbrLobe = 10;     // True PBR lobe the pass does not model (subsurface, coat, fuzz, hair, glint,
	                                          // foliage, thin surface, interlayer parallax: PBRFlags)
	static const uint ReasonPbrHorizon = 11;  // True PBR reflection under the horizon (horizon occlusion < 1 needs the vertex
	                                          // normal, which the G-buffer does not carry)
	static const uint ReasonPbrRange = 12;    // True PBR material values the G-buffer cannot hold (base colour outside 0..1,
	                                          // negative AO / specular level)
	// phase 3, eligibility view only, refinements of a deferred-lit pixel (W > 0; the pixel is still deferred-lit):
	static const uint ReasonShadowedForward = 13;  // a shadowed light reaching it stays forward (engine mask only: no cache slot
	                                               // this frame, or Shadowed lights off)
	static const uint ReasonShadowedOwned = 14;    // a cached shadowed light reaching it is lit by the pass, none stays forward
	bool IsDeferredLitReason(uint reason) { return reason == Eligible || reason == ReasonShadowedForward || reason == ReasonShadowedOwned; }
	static const float ReasonScale = 16.0;    // MASKS2.x payload of the eligibility view = reason / 16

	// MASKS2.x payload of the light-count view: owned point lights skipped (< 512) + 512 if the sun was skipped, / 1024
	float PackCounts(uint points, bool sun) { return (min(points, 511u) + (sun ? 512u : 0u)) / 1024.0; }
	uint2 UnpackCounts(float x)
	{
		const uint v = (uint)(x * 1024.0 + 0.5);
		return uint2(v & 511u, v >> 9);
	}

	bool SunOn() { return LiteParams::DeferredLights.x > 0.5; }
	bool PointsOn() { return LiteParams::DeferredLights.y > 0.5; }
	uint DebugMode() { return (uint)(LiteParams::DeferredLights.z + 0.5); }
	uint Inputs() { return (uint)(LiteParams::DeferredLights.w + 0.5); }
	bool PbrOn() { return (Inputs() & InputTruePBR) != 0; }
	bool ShadowedOn() { return PointsOn() && (Inputs() & InputShadowedLights) != 0; }
	static const float PbrMarker = 64.0;    // MASKS.y on an owned True PBR pixel (R11G11B10_FLOAT holds it exactly)
	static const float PbrMarkerMin = 3.5;  // above every SSS profile id (SubsurfaceScattering/SSSCommon.hlsli: 0..3)
	bool HasPbrMaterial(float2 masksXY) { return masksXY.x <= 0.0 && masksXY.y > PbrMarkerMin; }

	// ---- True PBR storage (contract above): values snapped to what the G-buffer stores, so the PS lights with exactly
	// what the pass reads back ----
	float SnapUnorm10(float x) { return round(saturate(x) * 1023.0) * (1.0 / 1023.0); }  // R10G10B10A2_UNORM channel
	// non-negative value -> the nearest R11G11B10_FLOAT channel value (6 mantissa bits for R / G, 5 for B; exponent bias
	// 15, smallest normal 2^-14). Bit-exact power-of-two scaling, so a representable value is stored and read unchanged.
	float SnapSmallFloat(float x, int mantissaBits)
	{
		x = clamp(x, 0.0, 65024.0);
		const int e = max((int)((asuint(x) >> 23) & 0xFF) - 127, -14);
		const float step = asfloat((uint)(e - mantissaBits + 127) << 23);
		const float invStep = asfloat((uint)(127 - (e - mantissaBits)) << 23);
		return round(x * invStep) * step;
	}
	// Lighting.hlsl True PBR material setup from the stored C / metallic / specular level (same expressions)
	void PbrMaterial(float3 c, float metallic, float specularLevel, out float3 baseColor, out float3 f0)
	{
		f0 = lerp(specularLevel, c, metallic);
		baseColor = Color::LinearToPBRMaterial(c) * (1 - metallic);
	}
#if LS_DL_PBR_MATERIAL
	// PBRFlags lobes the pass does not model (Common/PBRMath.hlsli Flags)
	static const uint PbrLobeFlags = PBR::Flags::Subsurface | PBR::Flags::TwoLayer | PBR::Flags::ColoredCoat | PBR::Flags::InterlayerParallax |
	                                 PBR::Flags::CoatNormal | PBR::Flags::Fuzz | PBR::Flags::HairMarschner | PBR::Flags::Glint |
	                                 PBR::Flags::ProjectedGlint | PBR::Flags::Foliage | PBR::Flags::ThinSurface;
#endif

	// A clustered LLF light the pass owns: no per-draw rule decides it (research 3.2). Portal-strict lights (room filter,
	// LightLimitFix::IsLightIgnored; the CPU clears the flag in frames without rooms, where it filters nothing), engine-mask shadowed lights (Shadow: per-draw ShadowBitMask + a screen-space mask
	// channel) and lightning (Skylighting SH) always stay forward. LocalShadow lights (a filled LLF local shadow cache slot
	// this frame, world-position based: LightLimitFix::GetLocalShadow) are owned in phase 3 (ShadowedOn), else forward.
	// The same function in the PS and the pass, so the one per-pixel weight never counts a light twice.
	// Bits: LightLimitFix/Common.hlsli LightFlags.
	bool OwnsLight(uint lightFlags)
	{
		const uint perDraw = (1u << 0) | (1u << 1) | (1u << 5) | (ShadowedOn() ? 0u : (1u << 4));  // PortalStrict | Shadow | Lightning (| LocalShadow)
		return (lightFlags & perDraw) == 0;
	}

	// vanilla shininess (specular power) <-> NORMALROUGHNESS.z, as Common/LightingCommon.hlsli ShininessToRoughness
	float EncodeShininess(float shininess) { return saturate(1.0 - pow(abs(2.0 / (shininess + 2.0)), 0.25)); }
	float DecodeShininess(float g)
	{
		const float r = max(1.0 - g, 1e-3);
		const float r2 = r * r;
		return max(2.0 / (r2 * r2) - 2.0, 0.0);
	}

#if !defined(PSHADER)
	// The forward EvaluateLighting for these materials (Common/LightingEval.hlsli: Lambert x BRDFScale; VanillaSpecular
	// Blinn-Phong exp2(shininess x log2(H.N)), the caller multiplies by SpecularColor x Glossiness). lightColor already
	// carries attenuation and shadow, as the forward DirectContext lightColor x detailedShadow.
	void Evaluate(float3 N, float3 V, float3 L, float3 lightColor, float shininess, bool hasSpecular, inout float3 diffuse, inout float3 specular)
	{
		diffuse += saturate(dot(N, L)) * lightColor * Color::BRDFScale;
		[branch] if (hasSpecular)
		{
			const float HdotN = saturate(dot(normalize(V + L), N));
			specular += (HdotN > 0.0 ? exp2(shininess * log2(HdotN)) : 0.0) * lightColor * Color::BRDFScale;
		}
	}

#	if defined(LS_DL_PBR) && !defined(LS_DL_DEBUG_OUT)
	// ---- True PBR (light pass variant LS_DL_PBR; ERDeferredLightsCS.hlsl includes Common/BRDF, Shading, PBRMath and
	// LiteShaders/ERBRDF first) ----
	struct PbrSurface
	{
		float3 baseColor;
		float3 f0;
		float3 multiScatter;  // the direct lobe's SpecularMultiScatter (Lighting.hlsl, from the sun context's N.V)
		float  roughness;
		float  ao;
	};

	// PBR::GetDirectLightInput for the standard lobe (Common/PBR.hlsli, no TREE_ANIM / hair / subsurface / coat / fuzz) with
	// PBR::SpecularMicrofacet (Common/PBRMath.hlsli): under LS_ER_RIG (a_rig) the roughness is widened by ERBRDF::LightWiden
	// (the caller sets it as Lighting.hlsl does: sun RigKey.x, point lights 0) and visibility is Hammon. Same expressions in
	// the same order. lightColor carries attenuation x shadow (the forward detailedLightColor); a_roughness is the light's
	// (sphere-widened for point lights, as the forward loop's pointLightMaterial).
	void EvaluatePbr(PbrSurface s, float a_roughness, bool a_rig, float3 N, float3 V, float3 L, float3 lightColor, inout float3 diffuse, inout float3 specular)
	{
		const float3 H = normalize(V + L);
		const float NdotL = dot(N, L);
		const float NdotV = dot(N, V);
		const float satNdotL = clamp(NdotL, EPSILON_DOT_CLAMP, 1);
		const float satNdotV = saturate(abs(NdotV) + EPSILON_DOT_CLAMP);
		const float satNdotH = saturate(dot(N, H));
		const float satVdotH = saturate(dot(V, H));
		float roughness = a_roughness;
		float G;
		[branch] if (a_rig)
		{
			roughness = ERBRDF::WidenRoughness(roughness);
			G = ERBRDF::Vis_Hammon(roughness, satNdotV, max(satNdotL, EPSILON_DOT_CLAMP));
		}
		else G = BRDF::Vis_SmithJoint(roughness, satNdotV, max(satNdotL, EPSILON_DOT_CLAMP));
		const float  D = BRDF::D_GGX(roughness, satNdotH);
		const float3 F = BRDF::F_Schlick(s.f0, satVdotH);
		float3 Fr = D * G * F;
		Fr *= s.multiScatter;
		const float3 kD = 1 - F;
		float3 d = lightColor * satNdotL * BRDF::Diffuse_Lambert() * kD;
		float3 sp = Fr * lightColor * satNdotL;
		[branch] if (SharedData::truePBRSettings.EnableMicroShadows != 0)
		{
			const float microShadow = lerp(1.0, ApproximateDirectOcculusion(s.ao, NdotL), SharedData::truePBRSettings.MicroShadowStrength);
			d *= microShadow;
			sp *= microShadow;
		}
		diffuse += d;
		specular += sp;
	}

	// PBR::GetIndirectLobeWeights for the same lobe + Lighting.hlsl's LS_ER_AO specular weight and PBRLightingScale: the
	// ALBEDO / REFLECTANCE values the forward PS writes (horizon occlusion is 1 on every owned pixel: ReasonPbrHorizon)
	void PbrLobeWeights(PbrSurface s, float3 N, float3 V, float erSpecularAO, out float3 albedo, out float3 reflectance)
	{
		const float NdotV = saturate(dot(N, V));
		float3 diffuseWeight = s.baseColor;
		float3 specularWeight = PBR::SpecularDirectionalAlbedo(s.f0, s.roughness, NdotV);
		diffuseWeight *= 1 - specularWeight;
		[branch] if (SharedData::truePBRSettings.EnableMultiScatter != 0)
			specularWeight *= PBR::SpecularMultiScatter(s.f0, s.roughness, NdotV);
		diffuseWeight *= MultiBounceAO(s.baseColor, s.ao);
		const float alpha = s.roughness * s.roughness;
		specularWeight *= SpecularOcclusion(NdotV, alpha, s.ao);
		specularWeight *= erSpecularAO;
		albedo = diffuseWeight * Color::PBRLightingScale;
		reflectance = specularWeight;
	}
#	endif
#endif
}

#endif  // LITESHADERS_ER_DEFERRED_LIGHTS_HLSLI
