// ERAOCommon.hlsli: shared declarations of ER AO + contact shadows (src/Features/ERAOShadows.cpp, roadmap step 3).
// Clean-room from the concepts in docs/ER_AO_SHADOWS_DESIGN.md (depth-only SSAO with symmetric sample pairs, a range
// check, temporal reprojection and a bilateral upsample; a short screen-space march toward the sun). No ER code.
// Camera data: engine PerFrame (b12) and LiteShaders SharedData (b5), bound by SharedData::BindForCompute.
#ifndef ERAO_COMMON_HLSLI
#define ERAO_COMMON_HLSLI

#include "Common/Random.hlsli"
#include "Common/SharedData.hlsli"

cbuffer ERAOCB : register(b0)
{
	float4 HalfSize;      // AO target w, h, 1/w, 1/h
	float4 FullSize;      // depth / output w, h, 1/w, 1/h
	float4 AOParams;      // x radius (units), y max radius (full-res px), z intensity, w power
	float4 AOParams2;     // x unused, y temporal weight, z history valid (0/1), w frame index
	float4 ShadowParams;  // x ray length (units), y steps, z thickness (units), w max distance (units)
	float4 Enable;        // x AO on, y contact shadows on (0 = interior / no sun), zw unused
	// last frame's main camera from LiteShaders' snapshot (the engine's PerFrame previous matrices can belong to the
	// other camera it alternates with: reprojection broke while moving, user 0.10.8)
	row_major float4x4 PrevViewProj;
	float4 PrevPosAdjust;
};

Texture2D<float> DepthTex : register(t0);  // z-prepass depth copy, full resolution

namespace ERAO
{
	float DepthAt(float2 uv)
	{
		const int2 px = clamp(int2(uv * FullSize.xy), 0, int2(FullSize.xy) - 1);
		return DepthTex.Load(int3(px, 0));
	}

	// camera-relative world position (camera at the origin) of a depth-buffer sample
	float3 PositionAt(float2 uv, float depth)
	{
		const float4 p = mul(FrameBuffer::CameraViewProjInverse, float4(uv.x * 2 - 1, 1 - uv.y * 2, depth, 1));
		return p.xyz / p.w;
	}

	// full-res pixels per unit at view depth 1 (vertical focal length)
	float FocalPixels()
	{
		return FrameBuffer::CameraProj._m11 * 0.5 * FullSize.y;
	}
}

#endif  // ERAO_COMMON_HLSLI
