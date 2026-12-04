// ERTemporalAA.hlsl: temporal anti-aliasing resolve on the HDR scene (kMAIN), before bloom and the tonemap.
// Clean-room implementation of the ideas Elden Ring's TempAA pass is built on: last frame's resolved image is
// reprojected with the motion vectors, kept inside this frame's YCoCg neighbourhood range, trusted less where this
// frame's and last frame's motion disagree, and blended with the current pixel in log2 space. No Elden Ring or vanilla
// shader code is used.
// Conventions taken from the vanilla TAA replica (package/Shaders/ISTemporalAA.hlsl):
//   - motion vector = UV offset from this pixel to where it was last frame: previous UV = uv + mv (:277);
//   - the velocity is taken at the closest-depth pixel of the 3x3 (:177-236 picks the shallowest standard depth);
//   - depth is in the standard convention (0 near, 1 far): D3D::DepthSRV hands the forward copy under Reverse-Z.
// Engine TAA mask: kTEMPORAL_AA_MASK x = weak, y = strong "do not trust history" (vanilla rejects history when y is over
// its threshold, :437-440); weighted as Bottled turns it into FSR's reactive mask (EncodeTexturesCS.hlsl:97).
// Bound by src/Features/ERTemporalAA.cpp. main writes the resolved colour (next frame's history, copied to kMAIN);
// DebugMain writes a debug view instead (only while a debug view is selected).

Texture2D<float4> CurrentTex : register(t0);     // kMAIN, this frame (jittered)
Texture2D<float4> HistoryTex : register(t1);     // last frame's resolved colour
Texture2D<float2> MotionTex : register(t2);      // kMOTION_VECTOR, this frame
Texture2D<float2> PrevMotionTex : register(t3);  // kMOTION_VECTOR as it was last frame
Texture2D<float>  DepthTex : register(t4);       // main depth, standard convention
Texture2D<float2> MaskTex : register(t5);        // kTEMPORAL_AA_MASK (null view reads 0 = trust history)
SamplerState      LinearClamp : register(s0);

cbuffer TAAParams : register(b0)
{
	float4 Texel;      // 1 / width, 1 / height, width, height
	float4 Settings;   // x history weight, y clip toward centre (1) or clamp (0), z bicubic history (1), w debug view
	float4 Settings2;  // x history valid (0 = reset this frame), y motion tolerance (pixels)
};

struct PSIn
{
	float4 pos : SV_Position;
	float2 uv : TEXCOORD0;
};

// ---- colour space: YCoCg separates brightness from colour, so the range box hugs the neighbourhood tighter ----
float3 ToYCoCg(float3 c) { return float3(dot(c, float3(0.25, 0.5, 0.25)), dot(c, float3(0.5, 0.0, -0.5)), dot(c, float3(-0.25, 0.5, -0.25))); }
float3 FromYCoCg(float3 y)
{
	const float t = y.x - y.z;
	return float3(t + y.y, y.x + y.z, t - y.y);
}

// ---- history fetch: Catmull-Rom through 5 bilinear taps (the 4 corner taps carry almost no weight and are dropped),
// so the history stays sharp instead of softening a little every frame as a plain bilinear fetch does ----
float3 HistoryBicubic(float2 uv)
{
	const float2 pos = uv * Texel.zw;
	const float2 base = floor(pos - 0.5) + 0.5;  // texel centre at or before pos
	const float2 f = pos - base;
	const float2 w0 = f * (-0.5 + f * (1.0 - 0.5 * f));
	const float2 w1 = 1.0 + f * f * (-2.5 + 1.5 * f);
	const float2 w2 = f * (0.5 + f * (2.0 - 1.5 * f));
	const float2 w3 = f * f * (-0.5 + 0.5 * f);
	const float2 w12 = w1 + w2;
	const float2 uv0 = (base - 1.0) * Texel.xy;
	const float2 uv3 = (base + 2.0) * Texel.xy;
	const float2 uv12 = (base + w2 / w12) * Texel.xy;
	const float  wa = w12.x * w0.y, wb = w0.x * w12.y, wc = w12.x * w12.y, wd = w3.x * w12.y, we = w12.x * w3.y;
	float3 c = HistoryTex.SampleLevel(LinearClamp, float2(uv12.x, uv0.y), 0).rgb * wa;
	c += HistoryTex.SampleLevel(LinearClamp, float2(uv0.x, uv12.y), 0).rgb * wb;
	c += HistoryTex.SampleLevel(LinearClamp, uv12, 0).rgb * wc;
	c += HistoryTex.SampleLevel(LinearClamp, float2(uv3.x, uv12.y), 0).rgb * wd;
	c += HistoryTex.SampleLevel(LinearClamp, float2(uv12.x, uv3.y), 0).rgb * we;
	return max(c / (wa + wb + wc + wd + we), 0.0);  // the negative lobes can ring below zero at hard edges
}

// ---- neighbourhood limit: move the history along the line toward the box centre until it is inside the box
// (keeps its hue better than clamping each channel on its own, which bends the colour toward a box corner) ----
float3 ClipTowardCentre(float3 h, float3 lo, float3 hi)
{
	const float3 centre = 0.5 * (lo + hi);
	const float3 extent = 0.5 * (hi - lo) + 1e-5;
	const float3 d = h - centre;
	const float3 a = abs(d / extent);
	const float  m = max(a.x, max(a.y, a.z));
	return m > 1.0 ? centre + d / m : h;
}

struct Resolved
{
	float3 color;
	float2 motionPx;     // dilated motion, pixels
	float  weight;       // history weight actually used
	float  clampAmount;  // how far the limit moved the history, relative to its brightness
	bool   offscreen;
};

Resolved Resolve(PSIn i)
{
	Resolved r;
	const int2 px = int2(i.pos.xy);
	const int2 maxPx = int2(Texel.zw) - 1;

	// ---- 3x3 of this frame: colour range (box and cross, averaged, as a rounded box) and the closest-depth pixel ----
	const float3 current = max(CurrentTex.Load(int3(px, 0)).rgb, 0.0);
	float3 boxLo = ToYCoCg(current), boxHi = boxLo, crossLo = boxLo, crossHi = boxLo;
	float  closest = DepthTex.Load(int3(px, 0));
	int2   closestPx = px;
	[unroll] for (int y = -1; y <= 1; ++y)
	{
		[unroll] for (int x = -1; x <= 1; ++x)
		{
			if (x == 0 && y == 0)
				continue;
			const int2   p = clamp(px + int2(x, y), 0, maxPx);
			const float3 c = ToYCoCg(max(CurrentTex.Load(int3(p, 0)).rgb, 0.0));
			boxLo = min(boxLo, c);
			boxHi = max(boxHi, c);
			if (x == 0 || y == 0) {
				crossLo = min(crossLo, c);
				crossHi = max(crossHi, c);
			}
			const float d = DepthTex.Load(int3(p, 0));
			if (d < closest) {
				closest = d;
				closestPx = p;
			}
		}
	}
	const float3 lo = 0.5 * (boxLo + crossLo), hi = 0.5 * (boxHi + crossHi);

	// ---- reprojection with the dilated velocity (edges of moving objects carry the object's motion) ----
	const float2 mv = MotionTex.Load(int3(closestPx, 0));
	const float2 prevUV = i.uv + mv;
	r.motionPx = mv * Texel.zw;
	r.offscreen = any(prevUV <= 0.0) || any(prevUV >= 1.0);

	float3 history = Settings.z > 0.5 ? HistoryBicubic(prevUV) : HistoryTex.SampleLevel(LinearClamp, prevUV, 0).rgb;
	const float3 hY = ToYCoCg(history);
	const float3 limited = Settings.y > 0.5 ? ClipTowardCentre(hY, lo, hi) : clamp(hY, lo, hi);
	r.clampAmount = length(limited - hY) / max(abs(hY.x), 1e-3);
	history = max(FromYCoCg(limited), 0.0);

	// ---- history weight ----
	float weight = Settings.x;
	// motion disagreement: this frame's motion against last frame's motion at the reprojected point; a pixel that was
	// covered by something moving differently last frame (disocclusion, a passing arm) trusts its history less
	const float2 prevMotionPx = PrevMotionTex.SampleLevel(LinearClamp, prevUV, 0) * Texel.zw;
	const float  a = length(r.motionPx), b = length(prevMotionPx);
	weight *= (Settings2.y + min(a, b)) / (Settings2.y + max(a, b));
	// engine mask (particles / effects without motion vectors flag themselves here)
	const float2 mask = MaskTex.Load(int3(px, 0));
	weight *= 1.0 - saturate(mask.x * 0.1 + mask.y);
	weight = (Settings2.x > 0.5 && !r.offscreen) ? weight : 0.0;
	r.weight = weight;

	// ---- blend in log2 space: a bright sparkle in one frame moves the result much less than a linear blend would ----
	const float eps = 1e-4;
	r.color = exp2(lerp(log2(current + eps), log2(history + eps), weight)) - eps;
	if (any(isnan(r.color)) || any(isinf(r.color)))
		r.color = current;
	return r;
}

float4 main(PSIn i) : SV_Target
{
	return float4(Resolve(i).color, 1.0);
}

// ---- debug views (Settings.w): 1 velocity, 2 history weight / rejection, 3 clamp amount ----
float4 DebugMain(PSIn i) : SV_Target
{
	const Resolved r = Resolve(i);
	const uint view = (uint)Settings.w;
	if (view == 1)
		return float4(saturate(abs(r.motionPx) / 8.0), r.offscreen ? 1.0 : 0.0, 1.0);  // red x, green y: 8 px = full
	if (view == 2)
		return r.offscreen || Settings2.x < 0.5 ? float4(1.0, 0.0, 0.0, 1.0) : float4((r.weight / max(Settings.x, 1e-3)).xxx, 1.0);  // white = full weight, red = reset
	const float grey = dot(r.color, float3(0.2126, 0.7152, 0.0722)) * 0.25;
	return float4(lerp(grey.xxx, float3(1.0, 0.2, 0.0), saturate(r.clampAmount * 2.0)), 1.0);  // orange = history pulled in
}
