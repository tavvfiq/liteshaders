// ERGIGroundCS.hlsl: ER GI Volume ground colour map (phase 2; src/Features/ERGIVolume.cpp GatherGround,
// docs/ER_GI_VOLUME_DESIGN.md "Ground colour map").
// What: one thread per texel of the 128 x 128 top-down map (one texel per 32-unit world column, toroidal like the static
// volume). Each frame a texel looks at 4 jittered points of its column on the top surface (the Skylighting zenith
// height, the surface the sun bounce lights), projects them into this frame's screen, and keeps the G-buffer albedo of
// the points the camera actually shows there. The mean is blended into a moving average: rgb = albedo x seen share,
// a = seen share (0 never seen). The sun bounce reads rgb + constant x (1 - a).
// Why: the bounce off grass is green and off snow white; a constant grey ground cannot do that.
// A gather (16K threads, no atomics), not a splat from every pixel: near the camera thousands of pixels share a column.
// Runs right after the deferred composite (src/Deferred.cpp Composite): this frame's ALBEDO and finished depth.
// Reference: tools/test_er_gi_math.py ground_seen / ground_blend.

#include "Common/Color.hlsli"
#include "Common/ColorManagement.hlsli"
#include "Common/FrameBuffer.hlsli"
#include "Common/SharedData.hlsli"
#include "LiteShaders/ERGI/ERGIGround.hlsli"  // GroundHeight (zenith t2), Texel / Column

cbuffer GroundCB : register(b0)
{
	int4   MapOrigin;  // xy min column this gather writes, z 1 = cleared (every texel restarts), w frame
	int4   OldOrigin;  // xy min column the last gather wrote
	float4 CornerMS;   // xy the map's min corner minus the eye (camera-relative), z cell size, w unused
};

Texture2D<unorm float3> AlbedoTexture : register(t0);  // G-buffer ALBEDO (scene colour x PBRLightingScale)
Texture2D<float>        DepthTexture : register(t1);   // finished opaque depth, the composite's convention
RWTexture2D<float4>     GroundMapRW : register(u0);

static const float Blend = 0.1;  // tools/test_er_gi_math.py GROUND_BLEND

[numthreads(8, 8, 1)] void main(uint3 tid : SV_DispatchThreadID)
{
	if (any(tid.xy >= uint(LsERGIGround::Dims)))
		return;
	const int2 t = int2(tid.xy);
	const int2 column = LsERGIGround::Column(t, MapOrigin.xy);
	// scrolled onto this texel, or cleared: it held another column (the inject pass's rule)
	const bool   fresh = MapOrigin.z != 0 || any(column < OldOrigin.xy) || any(column >= OldOrigin.xy + LsERGIGround::Dims);
	float4       texel = fresh ? 0.0 : GroundMapRW[t];
	const float  cell = CornerMS.z;
	const float2 baseMS = CornerMS.xy + float2(column - MapOrigin.xy) * cell;
	const uint   hash = ((uint)column.x * 73856093u) ^ ((uint)column.y * 19349663u);
	const float2 rotate = float2(hash & 0xffffu, hash >> 16) / 65536.0;

	uint2 dims;
	AlbedoTexture.GetDimensions(dims.x, dims.y);
	float3 sum = 0.0;
	float  seen = 0.0;
	[unroll] for (uint i = 0; i < 4; i++)
	{
		// R2 low-discrepancy points, shifted per column and per frame: the 4 x frames points cover the column
		const float2 j = frac(rotate + float2(0.7548777, 0.5698403) * (float)((uint)MapOrigin.w * 4u + i));
		const float2 xy = baseMS + j * cell;
		float h;
		if (!LsERGIGround::GroundHeight(xy, h))
			continue;
		const float3 g = float3(xy, h);
		const float4 clip = mul(FrameBuffer::CameraViewProj, float4(g, 1.0));
		if (clip.w <= 0.0)
			continue;
		// the composite's mapping inverted: uv x DynamicResolutionParams2 -> NDC (2 uv.x - 1, 1 - 2 uv.y)
		const float2 uvDR = float2(clip.x / clip.w + 1.0, 1.0 - clip.y / clip.w) * 0.5;
		const float2 uv = uvDR / FrameBuffer::DynamicResolutionParams2.xy;
		if (any(uv <= 0.0) || any(uv >= 1.0))
			continue;
		const int2 px = min(int2(uv * SharedData::BufferDim.xy), int2(dims) - 1);
		// the pixel's own position, rebuilt exactly as the composite does
		const float2 pu = (float2(px) + 0.5) * SharedData::BufferDim.zw * FrameBuffer::DynamicResolutionParams2.xy;
		float4       p = mul(FrameBuffer::CameraViewProjInverse, float4(2.0 * float2(pu.x, -pu.y + 1.0) - 1.0, DepthTexture.Load(int3(px, 0)), 1.0));
		p.xyz /= p.w;
		const float3 albedo = ColorManagement::SceneToLinear(AlbedoTexture.Load(int3(px, 0)) / Color::PBRLightingScale);
		// ground_seen: the camera shows this point (a tree or a wall in front is another surface), albedo written
		if (length(p.xyz - g) >= 48.0 + 0.02 * length(g) || dot(albedo, float3(0.2126, 0.7152, 0.0722)) <= 0.002)
			continue;
		sum += saturate(albedo);
		seen += 1.0;
	}
	[branch] if (seen > 0.0)  // ground_blend: off screen this frame keeps the colour it had
	{
		texel.rgb += (sum / seen - texel.rgb) * Blend;
		texel.a += (1.0 - texel.a) * Blend;
	}
	GroundMapRW[t] = texel;
}
