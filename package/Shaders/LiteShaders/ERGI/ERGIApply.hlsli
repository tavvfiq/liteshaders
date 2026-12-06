// ERGIApply.hlsli: reads the ER GI Volume (src/Features/ERGIVolume.cpp) in the replaced Lighting and RunGrass pixel
// shaders (LS_ER_GI, tools/patches/93-er-gi.patch), and in Particle / lit Effect (ApplyOmni, patch 94). Six volumes at t24-t29 (SharedData::kERGISlot): the static
// 128 x 128 x 64 volume (32-unit cells) and the moving-light 64 x 64 x 32 volume (64-unit cells), each L1 SH per colour.
// What the caller gets: one bounce of diffuse light (irradiance, the colour space the PS lights in), occluded by ER AO
// through the light-rig ambient weight, and the vanilla ambient scaled down by "ambient replace". The caller adds the
// bounce next to the ambient with the same lobe weights, but never into the ambient that MASKS.z is computed from:
// the deferred composite rebuilds the vanilla ambient from MASKS.z, and the bounce is not part of it.
// Gates: main world, not a reflection, not first person; strength 0 (b13 GIParams.x) = the feature did not run.
#ifndef LITESHADERS_ERGI_APPLY_HLSLI
#define LITESHADERS_ERGI_APPLY_HLSLI

#include "LiteShaders/ERGI/ERGIVolume.hlsli"
#include "LiteShaders/LiteParams.hlsli"

Texture3D<float4> LsERGIStaticR : register(t24);
Texture3D<float4> LsERGIStaticG : register(t25);
Texture3D<float4> LsERGIStaticB : register(t26);
Texture3D<float4> LsERGIMovingR : register(t27);
Texture3D<float4> LsERGIMovingG : register(t28);
Texture3D<float4> LsERGIMovingB : register(t29);

namespace LsERGIApply
{
	static const uint3 StaticDims = uint3(128, 128, 64);
	static const uint3 MovingDims = uint3(64, 64, 32);

	// main world, not a cubemap / water reflection, not the first-person pass (FrameParams.y == 0 there)
	bool MainView()
	{
		return (Permutation::ExtraShaderDescriptor & Permutation::ExtraFlags::InWorld) != 0 &&
		       (Permutation::ExtraShaderDescriptor & Permutation::ExtraFlags::InReflection) == 0 && FrameBuffer::FrameParams.y != 0;
	}

	// Volume centre relative to the eye: the volume is centred on the eye's cell, so centre - eye = -(eye mod cell);
	// a_eyeModCell = (eye mod volume size, cell size) and the volume size is a whole number of cells.
	float3 CentreMS(float4 a_eyeModCell)
	{
		return -(a_eyeModCell.xyz - floor(a_eyeModCell.xyz / a_eyeModCell.w) * a_eyeModCell.w);
	}

	float Luminance(float3 a_c) { return dot(a_c, float3(0.2126, 0.7152, 0.0722)); }

	// 0.33.0: the deferred composite adds the bounce for deferred pixels this frame (GIParams.w bit 4, ERGIVolume.cpp
	// PushParams; LiteShaders/ERGI/ERGIComposite.hlsli). Lighting DEFERRED variants and RunGrass (grass always writes the
	// G-buffer) skip Apply then, so a pixel gets the bounce once. Never set while a GI debug view is on.
	bool CompositeOwns() { return (((uint)LiteParams::GIParams.w) & 4u) != 0; }

	// One bounce at camera-relative a_posMS for normal a_n (static + moving volumes), x strength, x ER AO through the
	// rig ambient weight (a_ao = 1 without ER AO). a_ambient: the vanilla ambient, scaled toward what the bounce
	// already brings by GIParams.y ("ambient replace").
	float3 Apply(inout float3 a_ambient, float3 a_posMS, float3 a_n, float a_ao)
	{
		float3 gi = 0.0;
		[branch] if (LiteParams::GIParams.x > 0.0 && MainView())
		{
			const float3 n = normalize(a_n);
			gi = LsERGI::SampleGI(LsERGIStaticR, LsERGIStaticG, LsERGIStaticB, a_posMS, n, LiteParams::GIEyeMod.xyz, CentreMS(LiteParams::GIEyeMod),
				StaticDims, LiteParams::GIEyeMod.w, false);
			[branch] if (LiteParams::GIMisc.w > 0.5)  // no moving light this frame: skip its 24 Loads (the volume is all zero)
				gi += LsERGI::SampleGI(LsERGIMovingR, LsERGIMovingG, LsERGIMovingB, a_posMS, n, LiteParams::GIDynEyeMod.xyz,
					CentreMS(LiteParams::GIDynEyeMod), MovingDims, LiteParams::GIDynEyeMod.w, false);
			gi *= LiteParams::GIParams.x * lerp(1.0, a_ao, LiteParams::RigMisc.x);
			const float replace = saturate(1.0 - Luminance(gi) / max(Luminance(a_ambient), 1e-4));
			a_ambient = ColorManagement::SceneColor::ScaleByLinear(a_ambient, lerp(1.0, replace, LiteParams::GIParams.y));
		}
		return gi;
	}

	// Particles and lit effects (Particle.hlsl / Effect.hlsl, patch 94): the non-directional bounce at a_posMS (no surface
	// normal, no AO) in the caller's light scale a_scale, with the same "ambient replace" on a_ambient. ER lights its
	// particles from the GI volume the same way.
	float3 ApplyOmni(inout float3 a_ambient, float3 a_posMS, float a_scale)
	{
		float3 gi = 0.0;
		[branch] if (LiteParams::GIParams.x > 0.0 && MainView())
		{
			const float3 up = float3(0.0, 0.0, 1.0);  // ignored in omni mode
			gi = LsERGI::SampleGI(LsERGIStaticR, LsERGIStaticG, LsERGIStaticB, a_posMS, up, LiteParams::GIEyeMod.xyz, CentreMS(LiteParams::GIEyeMod),
				StaticDims, LiteParams::GIEyeMod.w, true);
			[branch] if (LiteParams::GIMisc.w > 0.5)
				gi += LsERGI::SampleGI(LsERGIMovingR, LsERGIMovingG, LsERGIMovingB, a_posMS, up, LiteParams::GIDynEyeMod.xyz,
					CentreMS(LiteParams::GIDynEyeMod), MovingDims, LiteParams::GIDynEyeMod.w, true);
			gi *= LiteParams::GIParams.x * a_scale;
			const float replace = saturate(1.0 - Luminance(gi) / max(Luminance(a_ambient), 1e-4));
			a_ambient = ColorManagement::SceneColor::ScaleByLinear(a_ambient, lerp(1.0, replace, LiteParams::GIParams.y));
		}
		return gi;
	}

	// a debug view is on for this pixel: the Lighting PS also keeps it out of the deferred passes (patch 93)
	bool DebugOn() { return LiteParams::GIParams.z > 0.5 && MainView(); }

	// Debug views (GIParams.z; the feature puts only the chosen term in the volumes for 2 / 3):
	// 1 GI only, 2 point lights only, 3 sun only -> the bounce itself; 4 volume slice -> the raw L0 of the static texel
	// under the pixel, every other cell darkened so the 32-unit grid shows. Returns false when no view is on.
	bool Debug(float3 a_gi, float3 a_posMS, out float3 a_color)
	{
		a_color = a_gi;
		const uint view = (uint)(LiteParams::GIParams.z + 0.5);
		[branch] if (view == 4)
		{
			const float3 size = float3(StaticDims) * LiteParams::GIEyeMod.w;
			const int3   texel = int3(LsERGI::VolumeUVW(a_posMS, LiteParams::GIEyeMod.xyz, size) * float3(StaticDims));
			const float  l0 = LsERGI::A0 * LsERGI::Y0;
			a_color = float3(LsERGIStaticR.Load(int4(texel, 0)).w, LsERGIStaticG.Load(int4(texel, 0)).w, LsERGIStaticB.Load(int4(texel, 0)).w) * l0;
			a_color *= ((texel.x + texel.y + texel.z) & 1) ? 0.75 : 1.0;
		}
		return DebugOn();
	}
}

#endif  // LITESHADERS_ERGI_APPLY_HLSLI
