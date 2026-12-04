// ERGIVolume.hlsli: ER GI Volume math (docs/ER_GI_VOLUME_DESIGN.md, src/Features/ERGIVolume.cpp).
// What: L1 spherical-harmonic encode / evaluate, the point-light injection falloff, toroidal volume addressing and the
// edge fade, shared by the injection compute passes and the Lighting / RunGrass pixel shaders (LS_ER_GI).
// Why here: one definition for every reader and writer; tools/test_er_gi_math.py is the Python reference these
// formulas must match (same names). Concept from Elden Ring GXGiVolume (L1 SH per colour, evaluated with
// dot(float4(N, 1), SH)); no ER code.
#ifndef LITESHADERS_ERGI_VOLUME_HLSLI
#define LITESHADERS_ERGI_VOLUME_HLSLI

namespace LsERGI
{
	// ---- SH ----
	// Texel layout per colour channel: (L1x, L1y, L1z, L0), so evaluation is one dot with float4(n, 1) (ER form).
	static const float Y0 = 0.2821;                 // real SH basis, L0
	static const float Y1 = 0.4886;                 // real SH basis, L1
	static const float A0 = 3.14159265;             // clamped-cosine convolution, band 0 (pi)
	static const float A1 = 2.0 * 3.14159265 / 3.0;  // band 1 (2 pi / 3)

	// Radiance v arriving from unit direction a_dir, as L1 SH coefficients.
	float4 ProjectL1(float3 a_dir, float a_value)
	{
		return float4(a_value * Y1 * a_dir, a_value * Y0);
	}

	// Diffuse irradiance for unit normal a_n (the L1 approximation of max(0, cos): 0.25 + 0.5 cos per unit radiance).
	float EvalL1(float4 a_sh, float3 a_n)
	{
		return max(0.0, dot(float4(a_n * (A1 * Y1), A0 * Y0), a_sh));
	}

	// ---- injection ----
	// ER IVInj falloff 1.4 / (d_cells + 1.4) on 32-unit cells, windowed to 0 at the light radius (bounce never travels
	// beyond the light's own reach).
	float PointFalloff(float a_distance, float a_radius)
	{
		if (a_distance >= a_radius)
			return 0.0;
		const float x = a_distance / a_radius;
		const float window = (1.0 - x * x * x * x) * (1.0 - x * x * x * x);
		return window * 1.4 / (a_distance / 32.0 + 1.4);
	}

	// ---- addressing ----
	// Toroidal texture coordinate: texel = world cell mod dims, so the volume scrolls without copies. a_eyeMod is the eye
	// position mod the volume size (computed on the CPU in double, against float precision far from the origin).
	float3 VolumeUVW(float3 a_posMS, float3 a_eyeMod, float3 a_volumeSize)
	{
		return frac((a_posMS + a_eyeMod) / a_volumeSize);
	}

	// 1 inside, 0 at the volume edge, linear over the last 4 cells; a_posRelCentre is relative to the volume centre
	// (the wrap seam sits at the edge, so faded texels never show far-side data).
	float EdgeFade(float3 a_posRelCentre, float3 a_volumeSize, float a_cellSize)
	{
		const float3 inside = a_volumeSize * 0.5 - abs(a_posRelCentre);
		return saturate(min(inside.x, min(inside.y, inside.z)) / (4.0 * a_cellSize));
	}

	// ---- read ----
	// Diffuse irradiance (linear RGB) at camera-relative a_posMS with unit normal a_n: sampled half a cell along the normal
	// (against self-lighting and leaks, ER SafeVoxelJacobian idea), trilinear with a wrap sampler, edge-faded.
	float3 SampleGI(Texture3D<float4> a_r, Texture3D<float4> a_g, Texture3D<float4> a_b, SamplerState a_wrapLinear, float3 a_posMS,
		float3 a_n, float3 a_eyeMod, float3 a_centreMS, float3 a_volumeSize, float a_cellSize)
	{
		const float3 p = a_posMS + a_n * (0.5 * a_cellSize);
		const float fade = EdgeFade(p - a_centreMS, a_volumeSize, a_cellSize);
		float3 gi = 0.0;
		[branch] if (fade > 0.0)
		{
			const float3 uvw = VolumeUVW(p, a_eyeMod, a_volumeSize);
			gi = fade * float3(EvalL1(a_r.SampleLevel(a_wrapLinear, uvw, 0), a_n), EvalL1(a_g.SampleLevel(a_wrapLinear, uvw, 0), a_n),
							EvalL1(a_b.SampleLevel(a_wrapLinear, uvw, 0), a_n));
		}
		return gi;
	}
}

#endif  // LITESHADERS_ERGI_VOLUME_HLSLI
