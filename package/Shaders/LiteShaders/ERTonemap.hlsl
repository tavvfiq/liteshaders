// ERTonemap.hlsl: every pass of the "Elden Ring style" tonemap feature (src/Features/ERTonemap.cpp).
// Clean-room reimplementation of the structure of FromSoftware's post pipeline from public math only:
// exposure + bloom, 3x4 colour matrix, vignette, Hejl-Burgess-Dawson filmic curve, display gamma,
// optional 3D LUT grade in display space (ER-style: sampled at texel centres, 16^3 -> 0.9375 scale + 0.03125 bias).
// One file, passes picked by define (each compiles as ps_5_0 entry main):
//   PASS_LUM        HDR -> 256x256 center-weighted log2 luminance (mips averaged by GenerateMips)
//   PASS_ADAPT      1x1 temporal adaptation of the metered log2 luminance (ping-pong)
//   PASS_PREFILTER  HDR -> half-res bloom source: linearize, expose, 13-tap + Karis, soft-knee threshold
//   PASS_DOWN       bloom downsample (13-tap)
//   PASS_UP         bloom upsample: this level + tent-filtered lower level (additive)
//   PASS_COPY       menu passthrough under Linear Lighting (main/loading menus)
//   (none)          final tonemap into the engine's LDR target

// ---- resources: t0 primary source, t1 secondary, t2 adapted log2 luminance (1x1 R32_FLOAT) ----
Texture2D<float4> Source0 : register(t0);
Texture2D<float4> Source1 : register(t1);
Texture2D<float>  AdaptedLum : register(t2);
Texture3D<float4> Lut3D : register(t3);     // N^3 colour LUT (final pass only)
Texture2D<float4> LutStrip : register(t4);  // or a 2D strip N*N x N (blue = tile index)
Texture3D<float4> LutB3D : register(t5);    // second grade, faded to on a weather / place change (ERTonemap.cpp)
Texture2D<float4> LutBStrip : register(t6);
SamplerState LinearSampler : register(s0);
SamplerState PointSampler : register(s1);

// ---- constants: b0 per frame (matches ERTonemap.cpp Params), b1 per draw (PassParams) ----
cbuffer ERParams : register(b0)
{
	float4 ColorR;     // 3x4 colour matrix rows: xyz scale, w offset
	float4 ColorG;
	float4 ColorB;
	float4 Vignette;   // scale x, scale y, falloff, bias
	float4 Exposure;   // compensation multiplier, key, auto (0/1), source gamma
	float4 Adapt;      // min log2 lum, max log2 lum, speed to brighter, speed to darker
	float4 Adapt2;     // delta time, reset (0/1), metering center weight, output gamma exponent
	float4 Bloom;      // threshold, knee, intensity / levels, radius
	float4 BloomTint;  // rgb tint, vignette strength
	float4 Debug;      // view mode (0 off, 1 luminance, 2 bloom, 3 exposure text)
	float4 Lut;        // strength (0 = off), size N, layout (0 3D, 1 strip), LUT A present (0/1)
	float4 AutoEV;     // strength (0 fixed .. 1 full auto), max brightening EV, max darkening EV, -
	float4 LutB;       // weight of LUT B (0 = A only), size N, layout, LUT B present (0/1)
};

cbuffer ERPass : register(b1)
{
	float4 PassTexel;   // xy texel size of the pass's reference texture
	float4 PassParams;  // x: last luminance mip (PASS_ADAPT)
};

struct PSIn
{
	float4 pos : SV_Position;
	float2 uv : TEXCOORD0;
};

// ---- shared helpers ----
float Luma(float3 c) { return dot(c, float3(0.2126, 0.7152, 0.0722)); }

// Skyrim's HDR target is gamma-ish encoded; bring it to linear before any physically based math
float3 Linearize(float3 c) { return pow(max(c, 0.0), Exposure.w); }

// final linear exposure multiplier: manual compensation, optionally times a partial, asymmetric pull of the
// adapted average toward the key (full auto would lift authored dim weathers - fog, dusk - to a flat veil)
float ExposureScale()
{
	float scale = Exposure.x;
	if (Exposure.z > 0.5) {
		float ev = (log2(Exposure.y) - AdaptedLum.Load(int3(0, 0, 0))) * AutoEV.x;
		scale *= exp2(clamp(ev, -AutoEV.z, AutoEV.y));
	}
	return scale;
}

#if defined(PASS_PREFILTER) || defined(PASS_DOWN)
// ---- 13-tap downsample (Jimenez, "Next Generation Post Processing in Call of Duty", 2014) ----
float3 Tap(float2 uv, float scale, bool linearize)
{
	float3 c = Source0.SampleLevel(LinearSampler, uv, 0).rgb;
	return (linearize ? Linearize(c) : c) * scale;
}

float3 Down13(float2 uv, float2 t, float scale, bool linearize, bool karis)
{
	float3 a = Tap(uv + t * float2(-2, -2), scale, linearize);
	float3 b = Tap(uv + t * float2( 0, -2), scale, linearize);
	float3 c = Tap(uv + t * float2( 2, -2), scale, linearize);
	float3 d = Tap(uv + t * float2(-1, -1), scale, linearize);
	float3 e = Tap(uv + t * float2( 1, -1), scale, linearize);
	float3 f = Tap(uv + t * float2(-2,  0), scale, linearize);
	float3 g = Tap(uv,                      scale, linearize);
	float3 h = Tap(uv + t * float2( 2,  0), scale, linearize);
	float3 i = Tap(uv + t * float2(-1,  1), scale, linearize);
	float3 j = Tap(uv + t * float2( 1,  1), scale, linearize);
	float3 k = Tap(uv + t * float2(-2,  2), scale, linearize);
	float3 l = Tap(uv + t * float2( 0,  2), scale, linearize);
	float3 m = Tap(uv + t * float2( 2,  2), scale, linearize);

	float3 g0 = (d + e + i + j) * 0.25;  // center box, weight 0.5
	float3 g1 = (a + b + f + g) * 0.25;  // four corner boxes, 0.125 each
	float3 g2 = (b + c + g + h) * 0.25;
	float3 g3 = (f + g + k + l) * 0.25;
	float3 g4 = (g + h + l + m) * 0.25;
	float w0 = 0.5, w1 = 0.125, w2 = 0.125, w3 = 0.125, w4 = 0.125;
	if (karis) {
		// luma-weighted group average kills single-pixel fireflies in the first mip
		w0 /= 1 + Luma(g0); w1 /= 1 + Luma(g1); w2 /= 1 + Luma(g2); w3 /= 1 + Luma(g3); w4 /= 1 + Luma(g4);
	}
	return (g0 * w0 + g1 * w1 + g2 * w2 + g3 * w3 + g4 * w4) / (w0 + w1 + w2 + w3 + w4);
}
#endif

#if defined(PASS_COPY)
// ---- menu passthrough (Linear Lighting): the scene is already display-encoded for the UI ----
float4 main(PSIn i) : SV_Target
{
	return float4(saturate(Source0.SampleLevel(PointSampler, i.uv, 0).rgb), 1);
}

#elif defined(PASS_LUM)
// ---- metering: 4x4 bilinear taps per output texel, center-weighted log2 luminance ----
// A 256^2 metering texel spans ~10x6 HDR pixels at 1440p (~15x8 at 4K); a 4x4 grid of bilinear taps (each
// averaging 2x2 pixels) covers that footprint, so small bright details no longer pop in and out of the
// average as the camera moves (which made exposure shimmer with only 4 taps).
float4 main(PSIn i) : SV_Target
{
	float l = 0;
	[unroll] for (int y = 0; y < 4; ++y)
		[unroll] for (int x = 0; x < 4; ++x) {
			float2 o = (float2(x, y) - 1.5) * 0.25 * PassTexel.xy;  // tap centers at 1/8, 3/8, 5/8, 7/8 of the texel
			l += Luma(Linearize(Source0.SampleLevel(LinearSampler, i.uv + o, 0).rgb));
		}
	float2 d = i.uv * 2 - 1;
	float w = lerp(1.0, exp(-2.5 * dot(d, d)), Adapt2.z);
	return float4(log2(max(l / 16.0, 1e-5)) * w, w, 0, 1);  // averaged by mips; .x / .y = weighted mean
}

#elif defined(PASS_ADAPT)
// ---- adaptation: exponential approach toward the metered value, separate up/down speeds ----
float4 main(PSIn i) : SV_Target
{
	float2 m = Source0.Load(int3(0, 0, (int)PassParams.x)).rg;
	float target = clamp(m.x / max(m.y, 1e-4), Adapt.x, Adapt.y);
	float prev = Source1.Load(int3(0, 0, 0)).r;
	if (Adapt2.y > 0.5 || (asuint(prev) & 0x7f800000) == 0x7f800000)  // reset, or NaN/inf (isnan is folded away by fxc)
		return target.xxxx;
	float speed = target > prev ? Adapt.z : Adapt.w;
	float lum = prev + (target - prev) * (1 - exp(-Adapt2.x * speed));
	return clamp(lum, Adapt.x, Adapt.y).xxxx;
}

#elif defined(PASS_PREFILTER)
// ---- bloom bright pass: exposed linear color, soft-knee threshold (curve from Unity/Kino bloom) ----
float4 main(PSIn i) : SV_Target
{
	float3 c = Down13(i.uv, PassTexel.xy, ExposureScale(), true, true);
	c = min(c, 60000.0);  // R11G11B10 / fp16 range
	float br = max(c.r, max(c.g, c.b));
	float knee = Bloom.x * Bloom.y + 1e-5;
	float soft = clamp(br - Bloom.x + knee, 0, 2 * knee);
	soft = soft * soft / (4 * knee);
	float contrib = max(soft, br - Bloom.x) / max(br, 1e-5);
	return float4(c * contrib, 1);
}

#elif defined(PASS_DOWN)
float4 main(PSIn i) : SV_Target
{
	return float4(Down13(i.uv, PassTexel.xy, 1.0, false, false), 1);
}

#elif defined(PASS_UP)
// ---- bloom upsample: this level + 3x3 tent of the accumulated lower level (radius scales the tent) ----
float4 main(PSIn i) : SV_Target
{
	float2 t = PassTexel.xy * Bloom.w;
	float3 s = Source1.SampleLevel(LinearSampler, i.uv + t * float2(-1, -1), 0).rgb
	         + Source1.SampleLevel(LinearSampler, i.uv + t * float2( 0, -1), 0).rgb * 2
	         + Source1.SampleLevel(LinearSampler, i.uv + t * float2( 1, -1), 0).rgb
	         + Source1.SampleLevel(LinearSampler, i.uv + t * float2(-1,  0), 0).rgb * 2
	         + Source1.SampleLevel(LinearSampler, i.uv,                      0).rgb * 4
	         + Source1.SampleLevel(LinearSampler, i.uv + t * float2( 1,  0), 0).rgb * 2
	         + Source1.SampleLevel(LinearSampler, i.uv + t * float2(-1,  1), 0).rgb
	         + Source1.SampleLevel(LinearSampler, i.uv + t * float2( 0,  1), 0).rgb * 2
	         + Source1.SampleLevel(LinearSampler, i.uv + t * float2( 1,  1), 0).rgb;
	return float4(Source0.SampleLevel(LinearSampler, i.uv, 0).rgb + s / 16, 1);
}

#else
// ---- colour LUT: map [0,1] to texel centres, (N-1)/N scale + 0.5/N bias (N = 16: 0.9375, 0.03125) ----
float3 SampleLutFrom(Texture3D<float4> vol, Texture2D<float4> strip, float3 c, float4 desc)
{
	float n = desc.y;
	float3 lut3d = vol.SampleLevel(LinearSampler, c * ((n - 1) / n) + 0.5 / n, 0).rgb;
	// strip: interpolate the two blue tiles by hand (the 2D sampler only filters red/green)
	float b = c.b * (n - 1);
	float b0 = floor(b);
	float b1 = min(b0 + 1, n - 1);
	float u = (c.r * (n - 1) + 0.5) / (n * n);
	float v = (c.g * (n - 1) + 0.5) / n;
	float3 s0 = strip.SampleLevel(LinearSampler, float2(u + b0 / n, v), 0).rgb;
	float3 s1 = strip.SampleLevel(LinearSampler, float2(u + b1 / n, v), 0).rgb;
	float3 graded = desc.z < 0.5 ? lut3d : lerp(s0, s1, b - b0);  // both layouts read (the unbound one samples 0): no divergent early return
	return desc.w > 0.5 ? graded : c;  // no LUT on this side: ungraded
}

// grade A, cross-faded to grade B during a weather / place change (B weight 0 = A only)
float3 SampleLut(float3 c)
{
	float3 a = SampleLutFrom(Lut3D, LutStrip, c, Lut);
	float3 b = SampleLutFrom(LutB3D, LutBStrip, c, LutB);
	return lerp(a, b, LutB.x);
}

// ---- final tonemap: exposure + bloom, colour matrix, vignette, HBD filmic, display gamma ----
float4 main(PSIn i) : SV_Target
{
	const int mode = (int)Debug.x;
	float3 scene = Linearize(Source0.SampleLevel(LinearSampler, i.uv, 0).rgb) * ExposureScale();
	float3 bloom = Source1.SampleLevel(LinearSampler, i.uv, 0).rgb * BloomTint.rgb * Bloom.z;

	float3 c;
	if (mode == 1) {
		c = Luma(scene).xxx;  // exposed luminance, ungraded
	} else if (mode == 2) {
		c = bloom;            // bloom contribution only, ungraded
	} else {
		c = scene + bloom;
		c = max(float3(dot(ColorR.xyz, c) + ColorR.w, dot(ColorG.xyz, c) + ColorG.w, dot(ColorB.xyz, c) + ColorB.w), 0);

		float v = saturate(1 - saturate(length((i.uv * 2 - 1) * Vignette.xy) * Vignette.z + Vignette.w));
		v = v * v * (3 - 2 * v);
		v *= v;
		c *= lerp(1.0, v * v, BloomTint.w);
	}

	// Hejl-Burgess-Dawson filmic: output is already ~gamma 1/2.2 encoded
	float3 x = max(0, c - 0.004);
	float3 y = (x * (6.2 * x + 0.5)) / (x * (6.2 * x + 1.7) + 0.06);
	float3 display = pow(saturate(y), Adapt2.w);
	if (Lut.x > 0 && mode == 0)
		display = lerp(display, SampleLut(display), Lut.x);
	return float4(display, 1);
}
#endif
