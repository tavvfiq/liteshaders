// ERBRDF.hlsli: the LiteShaders "Elden Ring style" BRDF pieces, shared by the ER light rig (ERLightRig.hlsli), ER
// Materials (ERMaterials.hlsli) and the True PBR lobe (Common/PBRMath.hlsli SpecularMicrofacet, via
// tools/patches/60-er-light-rig.patch under LS_ER_BRDF). Clean-room from the concepts noted in
// docs/ER_MATERIALS_DESIGN.md; no FromSoftware code. No resources or cbuffers: safe to include anywhere.
//   - GGX distribution (the replica's BRDF::D_GGX) with the height-correlated Smith visibility in its cheap
//     linear form (Hammon), Schlick fresnel (the replica's BRDF::F_Schlick, exponent 5).
//   - Light-size roughness widening: a light with an angular size never makes a pin-point highlight. The
//     directional light's evaluation sets LightWiden for its duration (Lighting.hlsl), point lights leave it 0.
//   - Energy-normalised wrap diffuse and a view-dependent transmission lobe for skin, cloth and foliage.
#ifndef LITESHADERS_ER_BRDF_HLSLI
#define LITESHADERS_ER_BRDF_HLSLI

namespace ERBRDF
{
	// added to GGX alpha (roughness^2) for the light being evaluated: 0 = point light, ~0.02-0.1 = sun / moon disc
	static float LightWiden = 0.0;

	// perceptual roughness whose alpha is widened by the current light's angular size
	float WidenRoughness(float roughness)
	{
		return sqrt(saturate(roughness * roughness + LightWiden));
	}

	// height-correlated Smith visibility, linear approximation in alpha = roughness^2 (includes 1/(4 NdotL NdotV))
	float Vis_Hammon(float roughness, float NdotV, float NdotL)
	{
		const float a = roughness * roughness;
		const float v = NdotV * (NdotL * (1.0 - a) + a);
		const float l = NdotL * (NdotV * (1.0 - a) + a);
		return 0.5 / max(v + l, 1e-5);
	}

	// D * Vis * NdotL for one light (F and light colour applied by the caller)
	float SpecularLobe(float roughness, float NdotH, float NdotV, float NdotL)
	{
		const float r = WidenRoughness(roughness);
		const float a2 = r * r * r * r;
		const float d = NdotH * NdotH * (a2 - 1.0) + 1.0;
		const float D = a2 / (3.14159265 * d * d);
		return D * Vis_Hammon(r, NdotV, NdotL) * NdotL;
	}

	// energy-normalised wrap: equals N.L at w = 0; light reaches past the terminator as w grows, total kept
	float WrapDiffuse(float NdotL, float w)
	{
		return saturate((NdotL + w) / ((1.0 + w) * (1.0 + w)));
	}

	// light passing through a thin, scattering surface toward the viewer (strongest looking into the light),
	// scaled by how much the material wraps: 0 for opaque surfaces
	float Transmission(float3 L, float3 V, float NdotV, float w, float power)
	{
		const float viewAlign = pow(saturate(dot(-L, V)), power);
		const float grazing = 0.5 + 0.5 * (1.0 - saturate(NdotV));
		return viewAlign * grazing * w / (1.0 + w);
	}
}

#endif  // LITESHADERS_ER_BRDF_HLSLI
