// ERFogParticle.hlsli: blended geometry (effects, weather particles, alpha Lighting) takes ER Volumetric Fog at its own
// depth (LS_ER_FOG, tools/patches/63-er-fog.patch + 65-er-review-fixes.patch, src/Features/ERVolumetricFog.cpp).
// The fog passes and the opaque composite run before anything blended is drawn (RenderWorld -> BlendedDecals), so
// these read THIS frame's volumes through the current camera:
//   PS t57 integrated (in-scatter, transmittance from the camera to the far end of each slice): the fog itself,
//          replacing the vanilla fog factor / colour of the pixel;
//   PS t58 injected (density x albedo x light, density): the light the medium carries there (sun shafts, cascade
//          shadows), which lit particles take part of their light from, as ER lights particles.
// Both apply only in the main view while b13 ERFogVanilla.x says the fog ran (it also drops the vanilla opaque fog).
#ifndef LITESHADERS_ERFOG_PARTICLE_HLSLI
#define LITESHADERS_ERFOG_PARTICLE_HLSLI

#include "Common/FrameBuffer.hlsli"
#include "Common/SharedData.hlsli"
#include "LiteShaders/LiteParams.hlsli"

Texture3D<float4> LsERFogIntegrated : register(t57);  // bound by SharedData::Bind / SetERFogViews
Texture3D<float4> LsERFogVolume : register(t58);

namespace LsERFog
{
	bool Active() { return LiteParams::ERFogVanilla.x > 0.5; }

	// continuous volume coordinates of a camera-relative position: texel-space xy (cell centres at integers) and the
	// slice coordinate; false outside the volume's view
	bool Locate(float3 positionRel, out float2 cellF, out float slice)
	{
		cellF = 0;
		slice = 0;
		const float4 clip = mul(FrameBuffer::CameraViewProj, float4(positionRel, 1));
		if (clip.w <= 0.0)
			return false;
		const float2 uv = float2(clip.x / clip.w * 0.5 + 0.5, 0.5 - clip.y / clip.w * 0.5);
		if (any(uv < 0.0) || any(uv >= 1.0))
			return false;
		cellF = uv * LiteParams::ERFogGrid.xy - 0.5;
		slice = log(max(length(positionRel), 1e-3) / LiteParams::ERFogRange.x) / LiteParams::ERFogRange.z * LiteParams::ERFogGrid.z;
		return true;
	}

	// bilinear across the screen (4 Loads; no sampler is free in these shaders). The nearest-cell Load this replaces
	// turned moonlit mist sprites into hard ~16 px squares (user video 14-43-24).
	float4 LoadBilinear(Texture3D<float4> a_tex, float2 a_cellF, int a_slice)
	{
		const int2   maxCell = (int2)LiteParams::ERFogGrid.xy - 1;
		const int2   c0 = clamp((int2)floor(a_cellF), 0, maxCell);
		const int2   c1 = min(c0 + 1, maxCell);
		const float2 f = saturate(a_cellF - floor(a_cellF));
		const float4 top = lerp(a_tex.Load(int4(c0.x, c0.y, a_slice, 0)), a_tex.Load(int4(c1.x, c0.y, a_slice, 0)), f.x);
		const float4 bottom = lerp(a_tex.Load(int4(c0.x, c1.y, a_slice, 0)), a_tex.Load(int4(c1.x, c1.y, a_slice, 0)), f.x);
		return lerp(top, bottom, f.y);
	}

	// (in-scatter, transmittance) from the camera to positionRel; (0, 0, 0, 1) when there is no volume
	float4 Fog(float3 positionRel)
	{
		[branch] if (!Active()) return float4(0, 0, 0, 1);
		float2 cellF;
		float  s;
		[branch] if (!Locate(positionRel, cellF, s) || s <= 0.0) return float4(0, 0, 0, 1);
		// slice k holds the value at its far end (s = k + 1): interpolate between the two neighbours
		const int   maxSlice = (int)LiteParams::ERFogGrid.z - 1;
		const float t = min(s, LiteParams::ERFogGrid.z) - 1.0;
		const int   k0 = (int)floor(t);
		const float4 v0 = k0 < 0 ? float4(0, 0, 0, 1) : LoadBilinear(LsERFogIntegrated, cellF, min(k0, maxSlice));
		const float4 v1 = LoadBilinear(LsERFogIntegrated, cellF, min(k0 + 1, maxSlice));
		const float4 v = lerp(v0, v1, saturate(t - k0));
		return all(isfinite(v)) ? float4(max(v.rgb, 0.0), saturate(v.a)) : float4(0, 0, 0, 1);
	}

	// vanilla-style fog factor / colour equivalent to Fog(): lerp(c, colour, factor) = c * T + S
	void VanillaEquivalent(float3 positionRel, inout float fogFactor, inout float3 fogColor)
	{
		const float4 fog = Fog(positionRel);
		fogFactor = 1.0 - fog.a;
		fogColor = fogFactor > 1e-4 ? fog.rgb / fogFactor : 0.0.xxx;
	}

	// light per unit extinction the medium carries at positionRel (rgb) and the weight to blend it in (w). Interiors:
	// the volume has no sun (the interior directional light is a fake), so particles keep their own light there.
	float4 Light(float3 positionRel)
	{
		[branch] if (!Active() || LiteParams::ERFogRange.w <= 0.0 || SharedData::InInterior) return 0.0;
		float2 cellF;
		float  s;
		[branch] if (!Locate(positionRel, cellF, s) || s < 0.0 || s >= LiteParams::ERFogGrid.z) return 0.0;
		const int   maxSlice = (int)LiteParams::ERFogGrid.z - 1;
		const float sc = max(s - 0.5, 0.0);  // injected cells are sampled at slice centres
		const int   k0 = min((int)floor(sc), maxSlice);
		const float4 v = lerp(LoadBilinear(LsERFogVolume, cellF, k0), LoadBilinear(LsERFogVolume, cellF, min(k0 + 1, maxSlice)), saturate(sc - k0));
		[branch] if (!(v.a > 1e-9) || !all(isfinite(v))) return 0.0;
		return float4(max(v.rgb / v.a, 0.0), LiteParams::ERFogRange.w);
	}
}

#endif  // LITESHADERS_ERFOG_PARTICLE_HLSLI
