// HiZBuildLevel0CS.hlsl (port of Bottled Shaders HiZOcclusion/HiZBuildLevel0CS.hlsl, GPL-3.0):
// copies the post z-prepass depth copy into mip 0 of the Hi-Z pyramid (R32_FLOAT).
Texture2D<float> DepthTex : register(t0);
RWTexture2D<float> OutMip0 : register(u0);

[numthreads(16, 16, 1)] void main(uint3 id : SV_DispatchThreadID)
{
	uint w, h;
	OutMip0.GetDimensions(w, h);
	if (id.x >= w || id.y >= h)
		return;
	OutMip0[id.xy] = DepthTex.Load(int3(id.xy, 0));
}
