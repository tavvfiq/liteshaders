// ERMaterials.hlsli: LiteShaders-owned material/geometry looks in the spirit of Elden Ring, rebuilt
// clean-room on Skyrim's data (vanilla glossiness/shininess, vertex colours, engine wind constants).
// Included from Common/LightingEval.hlsli (Lighting PS) and RunGrass.hlsl (grass VS) only when an
// LS_ER_* define is set by the ERMaterials feature (src/Features/ERMaterials.cpp).
//   LS_ER_SKIN        Facegen skin: wrapped diffuse + red scatter band, dual-lobe GGX, fresnel rim sheen
//   LS_ER_FOLIAGE     TREE_ANIM leaves: sun transmission toward the viewer + softened N.L
//   LS_ER_GRASS_WIND  grass: travelling multi-octave gust field on top of the vanilla sway
//   LS_ER_SPEC        non-skin Lighting: normalized GGX + Schlick (F0 0.04 x spec colour) instead of Blinn-Phong
//   LS_ER_DETAIL      detail maps (DETAIL_MAPS, src/Features/ERDetailMaps.cpp) blended the ER way: overlay albedo
#ifndef LITESHADERS_ER_MATERIALS_HLSLI
#define LITESHADERS_ER_MATERIALS_HLSLI

#include "LiteShaders/ERBRDF.hlsli"
#include "LiteShaders/LiteParams.hlsli"

namespace ERMaterials
{
	// Tunables: b13 LiteParams (LiteShaders/LiteParams.hlsli, the shared declaration; layout = ERMaterials.cpp Params)

	// ---- grass wind (vertex stage) ----
	float Hash21(float2 p)
	{
		p = frac(p * float2(0.1031, 0.1137));
		p += dot(p, p.yx + 33.33);
		return frac((p.x + p.y) * p.x);
	}

	// smooth value noise in [0,1]
	float ValueNoise(float2 p)
	{
		float2 i = floor(p);
		float2 f = frac(p);
		f = f * f * (3.0 - 2.0 * f);
		float a = Hash21(i), b = Hash21(i + float2(1, 0)), c = Hash21(i + float2(0, 1)), d = Hash21(i + float2(1, 1));
		return lerp(lerp(a, b, f.x), lerp(c, d, f.x), f.y);
	}

	// Extra displacement along the engine wind direction. worldXY = absolute world position of the instance
	// (continuous across grass cells, so the gust field has no seams), heightWeight = vertex colour alpha
	// (0 root .. 1 tip), timer = engine WindTimer (PreviousWindTimer for the motion-vector position).
	float3 GrassGust(float2 worldXY, float heightWeight, float3 windVector, float timer)
	{
		float2 p = (worldXY - windVector.xy * (timer * LiteParams::Grass.w)) * LiteParams::Grass.y;  // gust fronts travel downwind
		float n = ValueNoise(p) * 0.65 + ValueNoise(p * 2.37 + 17.3) * 0.35;
		float gust = smoothstep(0.25, 0.85, n) * LiteParams::Grass.z;
		float flutter = sin(timer * LiteParams::Grass2.y + (worldXY.x + worldXY.y) * 0.013 + n * 6.2832) * LiteParams::Grass2.x;
		return float3(windVector.xy, 0) * (windVector.z * LiteParams::Grass.x * heightWeight * heightWeight * (gust + flutter));
	}

#if defined(PSHADER) && defined(LIGHTING) && !defined(TRUE_PBR)  // vanilla material inputs (shininess, spec colour)
	// ---- shared BRDF pieces (pixel stage, Lighting.hlsl only: DirectContext/MaterialProperties come from it) ----

	// normalized GGX lobe incl. N.L (D * V * NdotL); the caller applies F and the vanilla-matching scale.
	// The ER BRDF (ERBRDF.hlsli): Hammon visibility, widened by the light's size while the sun is evaluated (the ER
	// light rig sets ERBRDF::LightWiden around the directional light; 0 otherwise), same lobe as the rig and PBR.
	float GGXLobe(float roughness, float NdotH, float NdotV, float NdotL)
	{
		return ERBRDF::SpecularLobe(roughness, NdotH, NdotV, NdotL);
	}

	// Vanilla diffuse is N.L * light (Lambert x pi without LL), so a physical BRDF needs x pi there; under
	// LL diffuse carries 1/pi and the BRDF needs nothing. PBRLightingCompensation is exactly that factor.
	static const float SpecScale = Color::PBRLightingCompensation;

	// ---- LS_ER_SKIN ----
	// Wrapped diffuse: (N.L + w) / (1 + w)^2 keeps the lit side near Lambert and lets light bleed past the
	// terminator; the bled band (wrapped - lit) is tinted by the scatter colour (red shift of thin skin).
	float3 SkinDiffuse(DirectContext context, float NdotL)
	{
		const float w = LiteParams::Skin.x;
		const float lit = saturate(NdotL);
		const float wrapped = saturate((NdotL + w) / ((1.0 + w) * (1.0 + w)));
		const float3 band = max(wrapped - lit, 0) * LiteParams::SkinScatter.rgb * LiteParams::Skin.y;
		return context.lightColor * (lit * context.detailedShadow + band * context.softShadow);
	}

	// Two GGX lobes from the vanilla shininess (broad + sharp), skin F0 tinted by spec colour, masked by the
	// vanilla glossiness (normal-map alpha); plus a fresnel rim sheen lit by the wrapped term.
	float3 SkinSpecular(DirectContext context, MaterialProperties material)
	{
		const float3 N = context.worldNormal, V = context.viewDir, L = context.lightDir, H = context.halfVector;
		const float NdotL = saturate(dot(N, L));
		const float NdotV = saturate(abs(dot(N, V)) + 1e-4);
		const float NdotH = saturate(dot(N, H));
		const float VdotH = saturate(dot(V, H));
		const float r0 = ShininessToRoughness(material.Shininess);
		const float r1 = clamp(r0 * LiteParams::SkinSpec.x, 0.08, 1.0);
		const float r2 = clamp(r0 * LiteParams::SkinSpec.y, 0.08, 1.0);
		const float lobes = lerp(GGXLobe(r1, NdotH, NdotV, NdotL), GGXLobe(r2, NdotH, NdotV, NdotL), LiteParams::Skin.z);
		const float3 F = BRDF::F_Schlick(LiteParams::SkinSpec.w * material.SpecularColor, VdotH);
		const float3 spec = lobes * F * (SpecScale * LiteParams::SkinSpec.z * material.Glossiness) * context.detailedShadow;

		const float wrapped = saturate((dot(N, L) + LiteParams::Skin.x) / (1.0 + LiteParams::Skin.x));
		const float sheen = pow(1.0 - NdotV, max(LiteParams::SkinScatter.w, 0.5)) * LiteParams::Skin.w * wrapped * context.softShadow;
		return context.lightColor * (spec + sheen);
	}

	// ---- LS_ER_FOLIAGE ----
	// Added on top of the vanilla sun result: (wrapped - lambert) softens the leaf terminator, and
	// pow(V.-L, p) adds sun light transmitted through the leaf toward the viewer. Vertex colour (tree AO)
	// thins the transmission inside the crown.
	float3 FoliageDirect(DirectContext context, float3 vertexColor)
	{
		const float NdotL = dot(context.worldNormal, context.lightDir);
		const float w = LiteParams::Foliage.z;
		const float soften = saturate((NdotL + w) / (1.0 + w)) - saturate(NdotL);
		const float ao = max(max(vertexColor.r, vertexColor.g), vertexColor.b);
		const float thickness = lerp(1.0, ao, LiteParams::Foliage.w);
		const float transmit = pow(saturate(dot(context.viewDir, -context.lightDir)), max(LiteParams::Foliage.y, 1.0)) * LiteParams::Foliage.x * thickness;
		return context.lightColor * context.softShadow * (soften + transmit);
	}

	// ---- LS_ER_SPEC ----
	// Normalized GGX + Schlick with F0 = 0.04 x spec colour, roughness from the vanilla shininess (spec power),
	// masked by vanilla glossiness so material spec maps keep working.
	float3 GGXSpecular(DirectContext context, MaterialProperties material)
	{
		const float3 N = context.worldNormal, V = context.viewDir, L = context.lightDir, H = context.halfVector;
		const float NdotL = saturate(dot(N, L));
		const float NdotV = saturate(abs(dot(N, V)) + 1e-4);
		const float r = clamp(ShininessToRoughness(material.Shininess) * LiteParams::Spec.y, 0.05, 1.0);
		const float3 F = BRDF::F_Schlick(LiteParams::Spec.z * material.SpecularColor, saturate(dot(V, H)));
		const float lobe = GGXLobe(r, saturate(dot(N, H)), NdotV, NdotL);
		return context.lightColor * context.detailedShadow * lobe * F * (SpecScale * LiteParams::Spec.x * material.Glossiness);
	}
#endif

#if defined(PSHADER) && defined(LIGHTING)
	// ---- LS_ER_DETAIL: ER blends detail albedo as an overlay (multiply in the darks, screen in the lights), which keeps
	// bright surfaces from going grey; m = the detail map's multiplier (1 = no change, 0..2)
	float3 DetailOverlay(float3 base, float m)
	{
		const float3 lo = base * m;
		const float3 hi = 1.0 - (2.0 - m) * (1.0 - saturate(base));
		return base < 0.5 ? lo : hi;
	}
#endif
}

#endif
