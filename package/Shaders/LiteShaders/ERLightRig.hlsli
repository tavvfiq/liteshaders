// ERLightRig.hlsli: the LiteShaders "Elden Ring style" light rig for the replaced Lighting pixel shader (LS_ER_RIG,
// src/Features/ERLightRig.cpp; hooked into Lighting.hlsl by tools/patches/60-er-light-rig.patch). Clean-room from
// the concepts in docs/ER_MATERIALS_DESIGN.md: next to the key (sun / moon) light, every lit surface gets
//   - an opposite light: a separately coloured directional light from the other side of the sky (mirrored around
//     the vertical axis, kept above the horizon), scaled by the sun's luminance so it follows time of day;
//   - two hemisphere fills from straight up (sky) and straight down (ground bounce), coloured by the engine's own
//     directional ambient in that direction, with a soft (N.L * 0.5 + 0.5)^2 falloff and a broad specular. Their
//     diffuse part reshapes the ambient instead of adding to it: the vanilla ambient gives up the fills' average
//     share (AmbientShare), and the fills go into the ambient term, so they take every occlusion the ambient takes
//     (Skylighting, material / vertex AO, ER AO) and the total stays about the same;
// each with its own AO weight (ER applies occlusion per light term, not to the final colour), all evaluated with
// the ER BRDF (ERBRDF.hlsli: GGX + Hammon visibility + Schlick, widened by the light's size, wrap diffuse and a
// transmission lobe for skin / cloth / foliage).
// Output follows the key light's convention for the permutation, so it can be added to lightsDiffuseColor /
// lightsSpecularColor: diffuse before albedo (True PBR: Lambert 1/pi x (1 - F0); vanilla: Color::BRDFScale),
// specular complete (vanilla materials scale it like ER Materials' GGX: Color::PBRLightingCompensation).
// Interiors: the engine's directional light there is a fixed fake (lighting template), so the opposite light is
// scaled by RigKey.w (default 0); the fills follow the interior ambient and stay.
// Particles (ParticleLight, lit Effect / Particle shaders via tools/patches/62-er-particles.patch): ER lights smoke,
// dust and snow with the same rig: the key and opposite light through a forward-scattering phase function (bright
// when looking toward the light through the puff), the fills as half of each hemisphere. No normals, no AO.
#ifndef LITESHADERS_ER_LIGHT_RIG_HLSLI
#define LITESHADERS_ER_LIGHT_RIG_HLSLI

#include "Common/BRDF.hlsli"
#include "Common/ColorManagement.hlsli"
#include "Common/Math.hlsli"
#include "Common/SharedData.hlsli"
#include "LiteShaders/ERBRDF.hlsli"
#include "LiteShaders/LiteParams.hlsli"

namespace ERRig
{
	struct Surface
	{
		float3 N;          // shading normal (world)
		float3 V;          // toward the viewer
		float3 F0;         // specular reflectance at normal incidence (0 = no rig specular)
		float  roughness;  // perceptual
		float  wrap;       // 0 opaque .. 1 strongly scattering (skin / cloth / foliage)
		float  ao;         // material AO the rig lights take like ambient (True PBR AO texture, 1 otherwise)
	};

#if defined(TRUE_PBR)
	static const float SpecScale = 1.0;
#else
	static const float SpecScale = Color::PBRLightingCompensation;  // same as ERMaterials::SpecScale
#endif

	// per-light occlusion: 0 = the light ignores AO, 1 = fully occluded by it
	float Occlusion(float ao, float weight)
	{
		return lerp(1.0, ao, weight);
	}

	// hemisphere light shape: 1 facing it, 1/4 side-on, 0 facing away
	float Hemisphere(float NdotL)
	{
		const float h = saturate(NdotL * 0.5 + 0.5);
		return h * h;
	}

	// a_diffuse = false: specular only (the fills' diffuse lives in the ambient term, see Evaluate)
	void AddLight(inout float3 diffuse, inout float3 specular, Surface s, float3 L, float3 color, bool a_diffuse, float widen, float specStrength)
	{
		[branch] if (all(color <= 0.0)) return;
		const float NdotL = dot(s.N, L);
		const float NdotV = saturate(abs(dot(s.N, s.V)) + 1e-4);

		[branch] if (a_diffuse)
		{
			const float d = ERBRDF::WrapDiffuse(NdotL, s.wrap) + ERBRDF::Transmission(L, s.V, NdotV, s.wrap, max(LiteParams::RigMisc.w, 1.0)) * LiteParams::RigWrap.w;
#if defined(TRUE_PBR)
			diffuse += color * d * (Math::INV_PI * (1.0 - saturate(Color::RGBToLuminance(s.F0))));
#else
			diffuse += color * d * Color::BRDFScale;
#endif
		}

		[branch] if (specStrength > 0.0 && any(s.F0 > 0.0) && NdotL > 0.0)
		{
			const float3 H = normalize(s.V + L);
			const float prevWiden = ERBRDF::LightWiden;
			ERBRDF::LightWiden = widen;
			const float lobe = ERBRDF::SpecularLobe(s.roughness, saturate(dot(s.N, H)), NdotV, saturate(NdotL));
			ERBRDF::LightWiden = prevWiden;
			specular += color * lobe * BRDF::F_Schlick(s.F0, saturate(dot(s.V, H))) * (SpecScale * specStrength);
		}
	}

	// share of the vanilla ambient the two fills replace: a hemisphere light averages 1/3 over all normals
	float AmbientShare()
	{
		return min((Color::RGBToLuminance(LiteParams::RigFillSky.rgb) + Color::RGBToLuminance(LiteParams::RigFillGround.rgb)) / 3.0, 0.9);
	}

	// keyL: toward the key light (may be zero: no sun); keyColor: its colour before shadows; skyAmbient /
	// groundAmbient: the engine's directional ambient straight up / down; ao: screen-space AO (1 without ER AO);
	// occlusion: what the ambient also gets (Skylighting diffuse visibility, True PBR vertex AO; vanilla materials
	// carry their vertex AO in the vertex colour that multiplies all diffuse); interior: InInterior.
	// ambient (inout, the shader's directional ambient before albedo): reshaped by the fills' diffuse.
	void Evaluate(inout float3 diffuse, inout float3 specular, inout float3 ambient, Surface s, float3 keyL, float3 keyColor, float3 skyAmbient, float3 groundAmbient, float ao, float occlusion, bool interior)
	{
		const float materialAO = saturate(s.ao);
		occlusion = saturate(occlusion);

		[branch] if (dot(keyL, keyL) > 1e-8)
		{
			keyL = normalize(keyL);
			const float3 oppositeL = normalize(float3(-keyL.xy, max(abs(keyL.z), 0.15)));
			const float oppositeScale = Color::RGBToLuminance(keyColor) * (interior ? LiteParams::RigKey.w : 1.0);
			AddLight(diffuse, specular, s, oppositeL, LiteParams::RigOpposite.rgb * (oppositeScale * materialAO * occlusion * Occlusion(ao, LiteParams::RigOpposite.w)),
				true, 0.25, 1.0);
		}

		// fills, diffuse: into the ambient term (the ambient's own occlusion and AO weight apply to them later)
		const float3 skyFill = LiteParams::RigFillSky.rgb * skyAmbient;
		const float3 groundFill = LiteParams::RigFillGround.rgb * groundAmbient;
		ambient = ambient * (1.0 - AmbientShare()) + skyFill * Hemisphere(s.N.z) + groundFill * Hemisphere(-s.N.z);
		// fills, specular: occluded like the ambient, with their own AO weight
		AddLight(diffuse, specular, s, float3(0, 0, 1), skyFill * (materialAO * occlusion * Occlusion(ao, LiteParams::RigFillSky.w)), false, 0.5, LiteParams::RigMisc.z);
		AddLight(diffuse, specular, s, float3(0, 0, -1), groundFill * (materialAO * occlusion * Occlusion(ao, LiteParams::RigFillGround.w)), false, 0.5, LiteParams::RigMisc.z);

#if defined(SKINNED)
		// character fill (actors are skinned): a soft light from the camera, a little above it, so a character with the
		// sun / moon behind it still reads against the scene. Scaled by the average ambient, so it follows time of day
		// and weather by itself (replaces the vanilla character light, whose strength jumps with the water cubemap).
		const float3 characterFill = LiteParams::RigCharacter.rgb * (0.5 * Color::RGBToLuminance(skyAmbient + groundAmbient));
		AddLight(diffuse, specular, s, normalize(s.V + float3(0, 0, 0.35)), characterFill * (materialAO * occlusion * Occlusion(ao, LiteParams::RigCharacter.w)), true, 0.5, 0.0);
#endif
	}

	// Henyey-Greenstein phase scaled so that its average over all directions is 1 (keeps vanilla's energy)
	float RelativePhase(float cosTheta, float g)
	{
		const float g2 = g * g;
		return (1.0 - g2) / pow(max(1.0 + g2 - 2.0 * g * cosTheta, 1e-4), 1.5);
	}

	// Lit particles / effects: dirColor = the key light as the shader already computed it (shadowed), ambientColor =
	// its ambient; viewDir = camera -> particle. Returns the light the particle receives (scene space, like the inputs).
	float3 ParticleLight(float3 dirColor, float3 ambientColor, float3 viewDir, bool interior)
	{
		const float3 keyDir = SharedData::DirLightDirection.xyz;
		[branch] if (!(dot(keyDir, keyDir) > 1e-8)) return dirColor + ambientColor;  // no sun this frame: vanilla
		const float strength = saturate(LiteParams::RigParticle.y);
		const float g = clamp(LiteParams::RigParticle.x, 0.0, 0.6);  // forward peak <= ~10x the average
		const float3 keyL = normalize(keyDir);
		float3 light = dirColor * lerp(1.0, RelativePhase(dot(viewDir, keyL), g), strength);

		const float3 oppositeL = normalize(float3(-keyL.xy, max(abs(keyL.z), 0.15)));
		const float sunLuminance = Color::RGBToLuminance(Color::DirectionalLight(SharedData::DirLightColor.xyz));
		light += LiteParams::RigOpposite.rgb * (sunLuminance * (interior ? LiteParams::RigKey.w : 1.0) * RelativePhase(dot(viewDir, oppositeL), g) * strength);

		// fills replace their share of the ambient; a puff has no normal, so each fill gives its average (1/3)
		const float3 sky = Color::Ambient(max(0, SharedData::GetAmbient(float3(0, 0, 1))));
		const float3 ground = Color::Ambient(max(0, SharedData::GetAmbient(float3(0, 0, -1))));
		light += ambientColor * (1.0 - AmbientShare() * strength) + strength / 3.0 * (LiteParams::RigFillSky.rgb * sky + LiteParams::RigFillGround.rgb * ground);
		return light;
	}
}

#endif  // LITESHADERS_ER_LIGHT_RIG_HLSLI
