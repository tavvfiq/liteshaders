// ERSharpen.hlsl: Robust Contrast Adaptive Sharpening (RCAS) on the display image, after ER Anti-Aliasing, before the UI.
// Port of Bottled Shaders features/Upscaling/Shaders/Upscaling/RCAS/RCAS.hlsl (AMD FidelityFX FSR1 RCAS, MIT, below):
// the math is unchanged; Bottled runs it as a compute shader on the DLSS output, LiteShaders as a full-screen pixel pass
// (the LDR target may have no UAV) reading a copy of the target. Elden Ring's SharpenFilter (gxposteffect) uses the same
// 5-tap cross footprint. Bound by src/Features/ERSharpen.cpp: t0 = copy of the target, b0 = RCASConfig.
//
// FidelityFX Super Resolution - Robust Contrast Adaptive Sharpening (RCAS)
// Based on https://github.com/GPUOpen-Effects/FidelityFX-FSR/blob/master/ffx-fsr/ffx_fsr1.h
//
// Copyright (c) 2021 Advanced Micro Devices, Inc. All rights reserved.
//
// Permission is hereby granted, free of charge, to any person obtaining a copy
// of this software and associated documentation files(the "Software"), to deal
// in the Software without restriction, including without limitation the rights
// to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
// copies of the Software, and to permit persons to whom the Software is
// furnished to do so, subject to the following conditions:
//
// The above copyright notice and this permission notice shall be included in
// all copies or substantial portions of the Software.
//
// THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
// IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
// FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT.IN NO EVENT SHALL THE
// AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
// LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
// OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN
// THE SOFTWARE.

#define FSR_RCAS_LIMIT (0.25 - (1.0 / 16.0))

cbuffer RCASConfig : register(b0)
{
	float sharpness;  // RCAS attenuation, already converted from the menu slider (ERSharpen.cpp)
	float debugView;  // 1 = show the sharpening amount
	float2 pad;
};

Texture2D<float4> Source : register(t0);

struct PSIn
{
	float4 pos : SV_Position;
	float2 uv : TEXCOORD0;
};

float4 main(PSIn input) : SV_Target
{
	uint2 texDim;
	Source.GetDimensions(texDim.x, texDim.y);
	const int2 hi = int2(texDim) - 1;

	// Algorithm uses minimal 3x3 pixel neighborhood.
	//    b
	//  d e f
	//    h
	int2 sp = int2(input.pos.xy);
	float3 b = Source.Load(int3(clamp(sp + int2(0, -1), 0, hi), 0)).rgb;
	float3 d = Source.Load(int3(clamp(sp + int2(-1, 0), 0, hi), 0)).rgb;
	float4 e4 = Source.Load(int3(sp, 0));
	float3 e = e4.rgb;
	float3 f = Source.Load(int3(clamp(sp + int2(1, 0), 0, hi), 0)).rgb;
	float3 h = Source.Load(int3(clamp(sp + int2(0, 1), 0, hi), 0)).rgb;

	// Luma times 2.
	float bL = b.b * 0.5 + (b.r * 0.5 + b.g);
	float dL = d.b * 0.5 + (d.r * 0.5 + d.g);
	float eL = e.b * 0.5 + (e.r * 0.5 + e.g);
	float fL = f.b * 0.5 + (f.r * 0.5 + f.g);
	float hL = h.b * 0.5 + (h.r * 0.5 + h.g);

	// Noise detection.
	float nz = 0.25 * bL + 0.25 * dL + 0.25 * fL + 0.25 * hL - eL;
	nz = saturate(abs(nz) * rcp(max(max(max(bL, dL), max(eL, fL)), hL) - min(min(min(bL, dL), min(eL, fL)), hL)));
	nz = -0.5 * nz + 1.0;

	// Min and max of ring.
	float3 mn4 = min(min(min(b, d), f), h);
	float3 mx4 = max(max(max(b, d), f), h);

	// Immediate constants for peak range.
	float2 peakC = float2(1.0, -1.0 * 4.0);

	// Limiters, these need to be high precision RCPs.
	float3 hitMin = min(mn4, e) * rcp(4.0 * mx4);
	float3 hitMax = (peakC.x - max(mx4, e)) * rcp(4.0 * mn4 + peakC.y);
	float3 lobe3 = max(-hitMin, hitMax);
	float  lobe = max(-FSR_RCAS_LIMIT, min(max(lobe3.r, max(lobe3.g, lobe3.b)), 0.0)) * sharpness;

	// Apply noise removal.
	lobe *= nz;

	// Resolve, which needs the medium precision rcp approximation to avoid visible tonality changes.
	float  rcpL = rcp(4.0 * lobe + 1.0);
	float3 pix = (lobe * (b + d + h + f) + e) * rcpL;

	if (debugView > 0.5)
		return float4(saturate(-lobe * 8.0).xxx, 1.0);  // brighter = sharpened more
	return float4(pix, e4.a);
}
