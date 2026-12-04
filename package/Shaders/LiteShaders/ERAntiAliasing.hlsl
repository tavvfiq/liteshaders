// ERAntiAliasing.hlsl: Elden Ring style single-frame anti-aliasing on the tonemapped (display-referred) image.
// Clean-room after the design point of Elden Ring's post AA (FXAA / directionally localized AA: one frame, no history,
// no jitter, so it cannot ghost or show per-frame noise; the user runs without TAA). No ER or FXAA code is used.
// Per pixel:
//   1. local contrast from the 3x3 luma neighbourhood; flat pixels pass through unchanged;
//   2. edge direction from a Sobel gradient; the pixel is blended with samples ALONG the edge (perpendicular to the
//      gradient), so edges get smoothed without blurring across them;
//   3. long, nearly axis-aligned edges (stair steps) also take far taps along the edge, accepted only when their
//      result stays inside the neighbourhood's luma range (no smearing into other surfaces);
//   4. a sub-pixel term for thin features (a pixel unlike all four neighbours) softens single-pixel shimmer.
// Input t0: copy of the tonemapped image; output: the engine's LDR target. Bound by src/Features/ERAntiAliasing.cpp.

Texture2D<float4> Source : register(t0);
SamplerState      LinearClamp : register(s0);

cbuffer AAParams : register(b0)
{
	float4 Texel;     // 1 / width, 1 / height, width, height
	float4 Settings;  // x absolute contrast threshold, y relative contrast threshold, z edge strength, w sub-pixel strength
	float4 Settings2; // x long-edge reach (pixels), y debug view (0 off, 1 edges)
};

struct PSIn
{
	float4 pos : SV_Position;
	float2 uv : TEXCOORD0;
};

float Luma(float3 c) { return dot(c, float3(0.299, 0.587, 0.114)); }  // display-referred (gamma) image
float3 Tap(float2 uv) { return Source.SampleLevel(LinearClamp, uv, 0).rgb; }

float4 main(PSIn i) : SV_Target
{
	const float2 uv = i.uv;
	const float4 centre = Source.SampleLevel(LinearClamp, uv, 0);
	const float2 t = Texel.xy;

	// ---- 1. local contrast ----
	const float lc = Luma(centre.rgb);
	const float ln = Luma(Tap(uv + float2(0, -t.y))), ls = Luma(Tap(uv + float2(0, t.y)));
	const float le = Luma(Tap(uv + float2(t.x, 0))), lw = Luma(Tap(uv + float2(-t.x, 0)));
	const float lnw = Luma(Tap(uv + float2(-t.x, -t.y))), lne = Luma(Tap(uv + float2(t.x, -t.y)));
	const float lsw = Luma(Tap(uv + float2(-t.x, t.y))), lse = Luma(Tap(uv + float2(t.x, t.y)));
	const float lmin = min(lc, min(min(ln, ls), min(le, lw)));
	const float lmax = max(lc, max(max(ln, ls), max(le, lw)));
	const float range = lmax - lmin;
	[branch] if (range < max(Settings.x, lmax * Settings.y))
		return Settings2.y > 0.5 ? float4(centre.rgb * 0.25, centre.a) : centre;

	// ---- 2. edge direction (Sobel) ----
	const float gx = (lne + 2.0 * le + lse) - (lnw + 2.0 * lw + lsw);
	const float gy = (lsw + 2.0 * ls + lse) - (lnw + 2.0 * ln + lne);
	const float glen = sqrt(gx * gx + gy * gy);
	float3 result = centre.rgb;
	float  edgeWeight = 0.0;
	[branch] if (glen > 1e-4)
	{
		const float2 tangent = float2(-gy, gx) / glen;  // along the edge
		const float2 step = tangent * t;
		// short edge: taps at +-0.5 and +-1.5 pixels along the edge
		const float3 nearTaps = (Tap(uv + step * 0.5) + Tap(uv - step * 0.5)) * 0.5;
		const float3 farTaps = (Tap(uv + step * 1.5) + Tap(uv - step * 1.5)) * 0.5;
		float3 blurred = nearTaps * 0.6 + farTaps * 0.4;

		// ---- 3. long stair-step edges: nearly axis-aligned tangent ----
		const float axis = max(abs(tangent.x), abs(tangent.y));
		[branch] if (Settings2.x > 1.5 && axis > 0.92)
		{
			const float reach = Settings2.x;
			const float3 longTaps = (Tap(uv + step * (reach * 0.5)) + Tap(uv - step * (reach * 0.5)) + Tap(uv + step * reach) + Tap(uv - step * reach)) * 0.25;
			const float lLong = Luma(longTaps);
			if (lLong >= lmin && lLong <= lmax)  // stays on this edge: no smearing into another surface
				blurred = lerp(blurred, longTaps, 0.5);
		}
		result = blurred;
		edgeWeight = saturate(range / max(lmax, 1e-3) * 2.0) * Settings.z;
	}

	// ---- 4. sub-pixel: a pixel unlike all four neighbours (thin branch, wire, spear tip) ----
	const float average = (ln + ls + le + lw) * 0.25;
	const float sub = saturate(abs(average - lc) / max(range, 1e-4));
	const float subWeight = sub * sub * Settings.w;
	const float3 neighbourhood = (Tap(uv + float2(0, -t.y)) + Tap(uv + float2(0, t.y)) + Tap(uv + float2(t.x, 0)) + Tap(uv + float2(-t.x, 0))) * 0.25;

	if (Settings2.y > 0.5)
		return float4(saturate(max(edgeWeight, subWeight)), edgeWeight, subWeight, centre.a);  // debug: green edge, blue sub-pixel
	float3 colour = lerp(centre.rgb, result, edgeWeight);
	colour = lerp(colour, neighbourhood, subWeight * (1.0 - edgeWeight));
	return float4(colour, centre.a);
}
