// ERFogIntegrateCS.hlsl: front-to-back integration of the injected volume (cs_5_0, 8x8x1 groups over x, y).
// u0 slice k = (in-scatter accumulated from the camera to the far end of slice k, transmittance to there).
// u1 = light per unit extinction of the last slice, which colours the analytic tail beyond the volume.
// Per slice the energy-conserving step S += T * L * (1 - exp(-sigma dz)) / sigma is used, so thick slices do not
// over-brighten.

#include "LiteShaders/ERFog/ERFogCommon.hlsli"

Texture3D<float4> Injected : register(t0);
RWTexture3D<float4> Integrated : register(u0);
RWTexture2D<float4> TailLight : register(u1);

[numthreads(8, 8, 1)] void main(uint3 id : SV_DispatchThreadID)
{
	if (any(id.xy >= (uint2)Grid.xy))
		return;

	float3 scatter = 0;
	float transmittance = 1;
	float3 lastLight = 0;
	uint slices = (uint)Grid.z;
	for (uint k = 0; k < slices; ++k) {
		float4 cell = Injected[uint3(id.xy, k)];
		float sigma = max(cell.a, 1e-7);
		float dz = ERFog::SliceToDistance(k + 1) - ERFog::SliceToDistance(k);
		float stepT = exp(-sigma * dz);
		float3 light = cell.rgb / sigma;  // radiance scattered toward the eye per unit extinction
		scatter += transmittance * light * (1 - stepT);
		transmittance *= stepT;
		lastLight = light;
		Integrated[uint3(id.xy, k)] = float4(scatter, transmittance);
	}
	TailLight[id.xy] = float4(lastLight, 1);
}
