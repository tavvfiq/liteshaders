// DLSS debug views (src/Features/DLSS.cpp; drawn over kMAIN after the DLAA copy, before bloom / tonemap, so they reach
// the screen through the normal post chain). For judging ghosting on the character and on grass:
//   view 1  motion vectors: hue = direction, brightness = length (50 px = full); black = no motion
//   view 2  reactive mask: white = DLSS trusts this frame (no history), black = normal accumulation
Texture2D<float2> MotionTex : register(t0);    // kMOTION_VECTOR (UV deltas)
Texture2D<float>  ReactiveTex : register(t1);  // DLSSEncodeCS output (null view reads 0)

cbuffer DebugParams : register(b0)
{
	float4 SizeView;  // w, h, view (1 or 2), unused
};

struct PSIn
{
	float4 pos : SV_Position;
	float2 uv : TEXCOORD0;
};

float3 Hue(float h)
{
	return saturate(abs(frac(h + float3(0.0, 2.0 / 3.0, 1.0 / 3.0)) * 6.0 - 3.0) - 1.0);
}

float4 main(PSIn input) : SV_Target
{
	const uint2 px = uint2(input.pos.xy);
	if (SizeView.z > 1.5)
		return float4(ReactiveTex[px].xxx, 1.0);
	const float2 mv = MotionTex[px] * SizeView.xy;  // pixels
	const float  len = length(mv);
	if (len < 1e-3)
		return float4(0.0, 0.0, 0.0, 1.0);
	const float angle = atan2(mv.y, mv.x) / 6.2831853 + 0.5;
	return float4(Hue(angle) * saturate(len / 50.0), 1.0);
}
