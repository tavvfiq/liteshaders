// HiZTestCS.hlsl (port of Bottled Shaders HiZOcclusion/HiZTestCS.hlsl v3.0, GPL-3.0): one thread per bounding sphere
// registered by the main world view. The sphere's screen rect picks the pyramid level where it spans at most 2x2
// texels; it is occluded when its nearest view depth lies behind the farthest scene depth of those texels by more
// than the conservative bias. Camera pass only: the debug overlay and the shadow-caster sweep are not ported.
// Camera: engine PerFrame b12 (main camera at the start of the world pass), same convention as the pyramid.
#include "Common/FrameBuffer.hlsli"
#include "LiteShaders/HiZOcclusion/HiZCommon.hlsli"

// RESULT CODES: -3 visible, -2 undecidable (near plane / screen edge / far plane), -1 invalid radius,
// 0 unprocessed, 1 outside the view, 2 occluded
Texture2D<float> HiZBuffer : register(t0);
StructuredBuffer<float4> Bounds : register(t1);  // xyz world centre, w radius
RWStructuredBuffer<uint> VisibilityResults : register(u0);

cbuffer HiZParams : register(b0)
{
	float4 HiZSettings;  // x mip count, y conservative bias, z entry count, w motion margin (units)
};

static const uint RESULT_VISIBLE = 0xFFFFFFFD;
static const uint RESULT_UNDECIDED = 0xFFFFFFFE;
static const uint RESULT_INVALID = 0xFFFFFFFF;
static const uint RESULT_OUTSIDE = 1;
static const uint RESULT_OCCLUDED = 2;

float LinearizeHiZDepth(float depth)
{
	return FrameBuffer::CameraProj[2][3] / (depth - FrameBuffer::CameraProj[2][2]);
}

float NearPlaneZ()
{
#ifdef REVERSE_Z
	return LinearizeHiZDepth(1.0);
#else
	return LinearizeHiZDepth(0.0);
#endif
}

float SampleFarthestLinearDepth(float2 uvMin, float2 uvMax)
{
	uint width, height, levels;
	HiZBuffer.GetDimensions(0, width, height, levels);
	const float2 pxMin = uvMin * float2(width, height);
	const float2 pxMax = uvMax * float2(width, height);

	const float extent = max(max(pxMax.x - pxMin.x, pxMax.y - pxMin.y), 1.0);
	int level = min((int)ceil(log2(extent)), (int)HiZSettings.x - 1);
	if (level > 0) {
		const float finer = exp2(-(float)(level - 1));
		const int2 span = int2(floor(pxMax * finer)) - int2(floor(pxMin * finer));
		if (all(span <= 1))
			level -= 1;
	}

	uint mipW, mipH, mipLevels;
	HiZBuffer.GetDimensions(level, mipW, mipH, mipLevels);
	const int2 lastTexel = int2(mipW, mipH) - 1;
	const float scale = exp2(-(float)level);
	const int2 t0 = min(int2(floor(pxMin * scale)), lastTexel);
	const int2 t1 = min(int2(floor(pxMax * scale)), lastTexel);

	float depth = HiZBuffer.Load(int3(t0, level));
	depth = FarthestDepth(depth, HiZBuffer.Load(int3(t1.x, t0.y, level)));
	depth = FarthestDepth(depth, HiZBuffer.Load(int3(t0.x, t1.y, level)));
	depth = FarthestDepth(depth, HiZBuffer.Load(int3(t1, level)));
	return LinearizeHiZDepth(depth);
}

uint Resolve(float4 bounds)
{
	float radius = bounds.w;
	if (radius <= 0.0)
		return RESULT_INVALID;
	radius += HiZSettings.w;

	// world positions are relative to CameraPosAdjust in the engine's view matrix
	const float3 centerVS = mul(FrameBuffer::CameraView, float4(bounds.xyz - FrameBuffer::CameraPosAdjust.xyz, 1)).xyz;
	if (length(centerVS) <= radius)
		return RESULT_UNDECIDED;

	const float zMin = centerVS.z - radius;
	const float zMax = centerVS.z + radius;
	const float nearZ = NearPlaneZ();
	if (zMax <= nearZ)
		return RESULT_OUTSIDE;
	if (zMin <= nearZ)
		return RESULT_UNDECIDED;

	float2 uvMin = 1e30, uvMax = -1e30;
	[unroll] for (uint i = 0; i < 8; ++i)
	{
		const float3 corner = centerVS + float3((i & 1) ? radius : -radius, (i & 2) ? radius : -radius, (i & 4) ? radius : -radius);
		const float2 uv = FrameBuffer::ViewToUV(corner, true);
		uvMin = min(uvMin, uv);
		uvMax = max(uvMax, uv);
	}
	if (any(uvMax < 0.0) || any(uvMin > 1.0))
		return RESULT_OUTSIDE;
	if (any(uvMin < 0.0) || any(uvMax > 1.0))
		return RESULT_UNDECIDED;
	if (zMin >= LinearizeHiZDepth(FrameBuffer::FarPlaneDepth()))
		return RESULT_UNDECIDED;

	const float sceneZ = SampleFarthestLinearDepth(uvMin, uvMax);
	return zMin <= sceneZ * (1.0 + HiZSettings.y) ? RESULT_VISIBLE : RESULT_OCCLUDED;
}

[numthreads(256, 1, 1)] void main(uint3 id : SV_DispatchThreadID)
{
	if (id.x >= (uint)HiZSettings.z)
		return;
	VisibilityResults[id.x] = Resolve(Bounds[id.x]);
}
