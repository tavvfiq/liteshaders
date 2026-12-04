// HiZDownsampleCS.hlsl (port of Bottled Shaders HiZOcclusion/HiZDownsampleCS.hlsl, GPL-3.0):
// mip N -> mip N+1 keeping the farthest depth of each footprint (odd edges fold in the extra row/column),
// so a coarse texel never claims an occluder nearer than any pixel it covers.
#include "LiteShaders/HiZOcclusion/HiZCommon.hlsli"

Texture2D<float> SrcMip : register(t0);
RWTexture2D<float> DstMip : register(u0);

[numthreads(16, 16, 1)] void main(uint3 id : SV_DispatchThreadID)
{
	uint w, h, sw, sh;
	DstMip.GetDimensions(w, h);
	SrcMip.GetDimensions(sw, sh);
	const uint2 dst = id.xy;
	if (dst.x >= w || dst.y >= h)
		return;

	const uint2 srcBase = dst * 2;
	uint2 srcLast = srcBase + 1;
	if (dst.x == w - 1 && (sw & 1))
		srcLast.x += 1;
	if (dst.y == h - 1 && (sh & 1))
		srcLast.y += 1;
	srcLast = min(srcLast, uint2(sw - 1, sh - 1));

	float farthest = SrcMip.Load(int3(srcBase, 0));
	for (uint y = srcBase.y; y <= srcLast.y; ++y)
		for (uint x = srcBase.x; x <= srcLast.x; ++x)
			farthest = FarthestDepth(farthest, SrcMip.Load(int3(x, y, 0)));
	DstMip[dst] = farthest;
}
