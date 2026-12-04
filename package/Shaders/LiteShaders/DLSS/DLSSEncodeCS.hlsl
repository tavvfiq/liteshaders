// DLSS reactive mask (src/Features/DLSS.cpp, dispatched before every DLAA evaluate). Port of the reactive part of
// Bottled Community Shaders' EncodeTexturesCS (features/Upscaling/Shaders/Upscaling/EncodeTexturesCS.hlsl; Bottled hands
// the result to DLSS as kBufferTypeBiasCurrentColorHint, Streamline.cpp:523): the engine's TAA mask marks pixels whose
// history should count less (x: particles / effects at 0.1 weight, y: full reaction). NGX reads it as
// pInBiasCurrentColorMask: 1 = trust this frame's colour, 0 = normal accumulation.
Texture2D<float2>   TAAMask : register(t0);  // kTEMPORAL_AA_MASK
RWTexture2D<float>  ReactiveMask : register(u0);

cbuffer EncodeParams : register(b0)
{
	uint2 Size;  // render size in pixels
	uint2 pad0;
};

[numthreads(8, 8, 1)] void main(uint3 id : SV_DispatchThreadID)
{
	if (any(id.xy >= Size))
		return;
	const float2 mask = TAAMask[id.xy];
	ReactiveMask[id.xy] = saturate(mask.x * 0.1 + mask.y);
}
