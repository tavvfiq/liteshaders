// ERGIComposite.hlsli: the ER GI Volume bounce in the deferred composite (DeferredCompositeCS.hlsl variant LS_ER_GI,
// src/Deferred.cpp; plan docs/superpowers/plans/2026-12-06-er-gi-composite.md).
// What: the six volumes (static R, G, B, moving R, G, B) at CS t30-t35 and ER AO at t36, read once per deferred pixel.
// Why: the Lighting / RunGrass PS paid 24-48 Loads per shaded fragment under overdraw and added the bounce outside the
// ambient (wrong AO, counted on top of SSGI); here it takes the ambient's occlusion and combines with SSGI.
// Ownership: LiteParams GIParams.w bit 4 (ERGIVolume.cpp PushParams) = the composite applies the bounce this frame;
// the PS skip it while the bit is set (LsERGIApply::CompositeOwns), so a pixel never gets it twice.
// The composite is always the main view, so ERGIApply.hlsli's MainView() gate (PS permutation bits) is not needed.
#ifndef LITESHADERS_ERGI_COMPOSITE_HLSLI
#define LITESHADERS_ERGI_COMPOSITE_HLSLI

#include "LiteShaders/ERGI/ERGIVolume.hlsli"
#include "LiteShaders/LiteParams.hlsli"

Texture3D<float4> LsERGICStaticR : register(t30);
Texture3D<float4> LsERGICStaticG : register(t31);
Texture3D<float4> LsERGICStaticB : register(t32);
Texture3D<float4> LsERGICMovingR : register(t33);
Texture3D<float4> LsERGICMovingG : register(t34);
Texture3D<float4> LsERGICMovingB : register(t35);
Texture2D<float4> LsERGICAO : register(t36);  // ER AO output (x AO); unbound when ER AO never ran

namespace LsERGIComposite
{
	static const uint3 StaticDims = uint3(128, 128, 64);  // as LsERGIApply (ERGIVolume.cpp kDims)
	static const uint3 MovingDims = uint3(64, 64, 32);    // kDynDims

	float Luminance(float3 a_c) { return dot(a_c, float3(0.2126, 0.7152, 0.0722)); }

	// the composite applies the bounce this frame (and the feature ran: strength 0 = off)
	bool Owns() { return (((uint)LiteParams::GIParams.w) & 4u) != 0 && LiteParams::GIParams.x > 0.0; }

	// volume centre relative to the eye (copy of LsERGIApply::CentreMS)
	float3 CentreMS(float4 a_eyeModCell)
	{
		return -(a_eyeModCell.xyz - floor(a_eyeModCell.xyz / a_eyeModCell.w) * a_eyeModCell.w);
	}

	// bounce irradiance (scene space, as the PS got it) at camera-relative a_posMS, unit normal a_n, x strength; no AO
	float3 Sample(float3 a_posMS, float3 a_n)
	{
		float3 gi = LsERGI::SampleGI(LsERGICStaticR, LsERGICStaticG, LsERGICStaticB, a_posMS, a_n, LiteParams::GIEyeMod.xyz,
			CentreMS(LiteParams::GIEyeMod), StaticDims, LiteParams::GIEyeMod.w, false);
		[branch] if (LiteParams::GIMisc.w > 0.5)  // no moving light this frame: the moving volume is all zero
			gi += LsERGI::SampleGI(LsERGICMovingR, LsERGICMovingG, LsERGICMovingB, a_posMS, a_n, LiteParams::GIDynEyeMod.xyz,
				CentreMS(LiteParams::GIDynEyeMod), MovingDims, LiteParams::GIDynEyeMod.w, false);
		return gi * LiteParams::GIParams.x;
	}

	// ER AO at the pixel with its strength, as LsERAO::Get: ER AO is computed from the depth copy taken before the
	// opaque pass (no alpha-tested grass / foliage), so a pixel that is not the surface it stored (z = view depth / 1000)
	// reads AO 1; a_depth = the composite's device depth. Null view (ER AO never ran) = AO 1.
	float AOAt(uint2 a_px, float a_depth)
	{
		uint w, h;
		LsERGICAO.GetDimensions(w, h);
		[branch] if (w == 0)
			return 1.0;
		const float4 v = LsERGICAO.Load(int3(a_px, 0));
		const float  sceneDepth = v.z * 1000.0;
		const float  match = sceneDepth > 0.0 ? saturate(1.0 - abs(SharedData::GetScreenDepth(a_depth) - sceneDepth) / max(LiteParams::ERAO.z * sceneDepth, 1.0)) : 0.0;
		return lerp(1.0, lerp(1.0, v.x, LiteParams::ERAO.x), match);
	}

	// SSGI replaces the volume where it has data (user decision 2026-12-06): weight = SSGI's share of the volume's
	// luminance; at or above the volume SSGI alone, where SSGI is dark the volume fills in; never the sum.
	// tools/test_er_gi_composite.py combine_il. Linear radiance in, linear radiance out.
	float3 CombineIL(float3 a_giLin, float3 a_ssgiLin)
	{
		const float w = saturate(Luminance(a_ssgiLin) / max(Luminance(a_giLin), 1e-6));
		return lerp(a_giLin, a_ssgiLin, w);
	}

	// "ambient replace" (GIParams.y) as LsERGIApply::Apply does it: the factor the vanilla ambient is scaled by
	float AmbientScale(float3 a_giTimesAlbedo, float3 a_ambient)
	{
		const float replace = saturate(1.0 - Luminance(a_giTimesAlbedo) / max(Luminance(a_ambient), 1e-4));
		return lerp(1.0, replace, LiteParams::GIParams.y);
	}
}

#endif  // LITESHADERS_ERGI_COMPOSITE_HLSLI
