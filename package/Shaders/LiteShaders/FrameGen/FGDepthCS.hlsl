// Frame generation depth input (src/Features/FrameGeneration.cpp CaptureInputs, at MenuManager::DrawInterfaceStart):
// the raw engine depth (kMAIN depth-stencil SRV: R24 UNORM, or R32 float under Reverse-Z) copied into the R32_FLOAT
// texture shared with D3D12, which Streamline tags as kBufferTypeDepth. No conversion: DLSS-G reads hardware depth and
// is told about Reverse-Z through sl::Constants::depthInverted.
Texture2D<float>   Depth : register(t0);  // kMAIN depth SRV (depth plane)
RWTexture2D<float> Out : register(u0);    // shared R32_FLOAT

cbuffer DepthParams : register(b0)
{
	uint2 Size;  // frame size in pixels
	uint2 pad0;
};

[numthreads(8, 8, 1)] void main(uint3 id : SV_DispatchThreadID)
{
	if (any(id.xy >= Size))
		return;
	Out[id.xy] = Depth[id.xy];
}
