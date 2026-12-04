// ForwardDepthCS.hlsl: reverse-Z forward mirror (cs_5_0, 8x8 groups; src/Features/ReverseZ.cpp).
// The main depth targets hold reversed float depth (near = 1, far = 0). Every reader written for the vanilla convention
// (vanilla ImageSpace / engine compute shaders, LiteShaders' own post and compute passes) is given this copy instead:
// 1 - d is exactly the depth the standard projection would have produced, so those readers need no change.
Texture2D<float> Depth : register(t0);      // engine depth SRV (R32_FLOAT_X8X24_TYPELESS)
RWTexture2D<float> Forward : register(u0);  // mirror, R32_FLOAT, same size

[numthreads(8, 8, 1)] void main(uint3 id : SV_DispatchThreadID)
{
	uint width, height;
	Forward.GetDimensions(width, height);
	if (id.x >= width || id.y >= height)
		return;
	Forward[id.xy] = 1.0 - Depth.Load(int3(id.xy, 0));
}
