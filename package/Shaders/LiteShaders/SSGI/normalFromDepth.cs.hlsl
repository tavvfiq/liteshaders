// LiteShaders forward SSGI (src/Features/ScreenSpaceGI.cpp): view-space normals reconstructed from depth.
// Forward rendering has no normal G-buffer, and the engine's normal target mixes encodings (and can hold SSR
// colour), so the SSGI normal input is rebuilt here from the main depth buffer. Output = the octahedral encoding
// (Common/GBuffer.hlsli) that prefilterNormal.cs.hlsl and blur.cs.hlsl read in place of CS's NORMALROUGHNESS.

#include "Common/GBuffer.hlsli"
#include "LiteShaders/SSGI/common.hlsli"

Texture2D<float> srcNDCDepth : register(t0);  // main depth (hardware, full precision)

RWTexture2D<unorm float2> outNormal : register(u0);

float3 ViewPosition(int2 px)
{
	px = clamp(px, 0, int2(FrameDim) - 1);
	return ScreenToViewPosition((px + 0.5) * RcpFrameDim, ScreenToViewDepth(srcNDCDepth[px]));
}

[numthreads(8, 8, 1)] void main(const uint2 dtid : SV_DispatchThreadID) {
	if (any(dtid >= uint2(FrameDim)))
		return;
	const int2 px = dtid;
	const float3 c = ViewPosition(px);
	const float3 l = ViewPosition(px - int2(1, 0));
	const float3 r = ViewPosition(px + int2(1, 0));
	const float3 u = ViewPosition(px - int2(0, 1));
	const float3 d = ViewPosition(px + int2(0, 1));

	// best of neighbours: per axis take the side whose depth continues the centre surface, so silhouettes
	// do not bend the normal toward the background
	const float3 dx = abs(r.z - c.z) < abs(c.z - l.z) ? r - c : c - l;
	const float3 dy = abs(d.z - c.z) < abs(c.z - u.z) ? d - c : c - u;
	const float3 n = cross(dy, dx);
	const float len2 = dot(n, n);

	// sky / degenerate pixels: a camera-facing normal (gi.cs.hlsl skips them by depth anyway)
	float3 normal = (len2 > 1e-12 && len2 < 1e30) ? n * rsqrt(len2) : float3(0, 0, -1);
	if (dot(normal, c) > 0)
		normal = -normal;  // face the camera (view space: +z forward)
	outNormal[px] = GBuffer::EncodeNormal(normal);
}
