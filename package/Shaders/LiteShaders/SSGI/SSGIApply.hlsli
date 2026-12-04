// SSGIApply.hlsli: forward application of LiteShaders SSGI (src/Features/ScreenSpaceGI.cpp) in the Lighting and
// RunGrass pixel shaders, included under LS_SSGI by tools/patches/30-ssgi-forward.patch.
// SSGI runs after the opaque pass + decals, so the opaque draws read the PREVIOUS frame's result: the pixel is
// reprojected through the PREVIOUS camera (its previous-frame position x CameraPreviousViewProjUnjittered, the same
// transform the motion vectors use) and rejected (vanilla ambient kept) when it lands off screen or when the depth
// stored for that frame differs from its previous-frame view depth (clip w) by more than LiteParams::SSGI.x.
// Comparing against the previous view depth, not the current one, keeps camera motion from rejecting everything. Applied only while the feature
// sets ExtraShaderDescriptor bit 31 (main world opaque pass with a valid previous result: not first person,
// reflections, menus, or the frame after a reset). Composite follows CS's DeferredCompositeCS (a4085e248^):
// ambient * (SSGI visibility / vertex AO) + indirect light, done in linear and returned in scene space.
#ifndef LITESHADERS_SSGI_APPLY_HLSLI
#define LITESHADERS_SSGI_APPLY_HLSLI

#include "Common/Spherical Harmonics/SphericalHarmonics.hlsli"
#include "LiteShaders/LiteParams.hlsli"

// PS t46-t49: free in Lighting.hlsl, RunGrass.hlsl and everything they include (bound by SharedData::Bind)
Texture2D<float> LsSSGIAo : register(t46);       // occlusion (0 = open), full res
Texture2D<float4> LsSSGIIlY : register(t47);     // indirect light luma as L1 SH (world directions), full res
Texture2D<float2> LsSSGIIlCoCg : register(t48);  // indirect light chroma, full res
Texture2D<float> LsSSGIDepth : register(t49);    // view-space depth the result was computed for (mip 0)

namespace LsSSGI
{
	static const uint ExtraFlag = (1u << 31);  // SharedData::kExtraSSGI

	// a_ambient: diffuse ambient in scene space (before albedo); a_prevWS: this pixel's previous-frame render-space
	// position (the VS PreviousWorldPosition); a_normalWS: the normal the ambient was evaluated with;
	// a_vertexAO: vertex AO the ambient/albedo already carries (1 for grass, like CS's composite).
	float3 Apply(float3 a_ambient, float4 a_prevWS, float3 a_normalWS, float a_vertexAO)
	{
		[branch] if (!(Permutation::ExtraShaderDescriptor & ExtraFlag)) return a_ambient;

		const float4 prevClip = mul(FrameBuffer::CameraPreviousViewProjUnjittered, float4(a_prevWS.xyz, 1));
		[branch] if (prevClip.w <= 0) return a_ambient;
		const float2 prevUV = prevClip.xy / prevClip.w * float2(0.5, -0.5) + 0.5;
		[branch] if (any(prevUV < 0) || any(prevUV > 1)) return a_ambient;

		const int3 px = int3(min(uint2(prevUV * SharedData::BufferDim.xy), uint2(SharedData::BufferDim.xy) - 1), 0);
		const float storedZ = LsSSGIDepth.Load(px);
		const float prevViewZ = prevClip.w;  // perspective projection: clip w = view depth
		[branch] if (!(abs(storedZ - prevViewZ) <= prevViewZ * LiteParams::SSGI.x)) return a_ambient;  // also rejects NaN/inf

		// CS: visibility divided by the vertex AO the ambient already carries, so baked AO is not applied twice
		float ao = saturate((1.0 - LsSSGIAo.Load(px)) / max(a_vertexAO, EPSILON_DIVISION));
		ao = lerp(1.0, ao, LiteParams::SSGI.y);

		const float y = SphericalHarmonics::SHHallucinateZH3Irradiance(LsSSGIIlY.Load(px), a_normalWS);
		const float3 il = max(0, Color::YCoCgToRGB(float3(y, LsSSGIIlCoCg.Load(px)))) * LiteParams::SSGI.z;

		return ColorManagement::SceneColor::ScaleAndAddLinear(a_ambient, ao, il);
	}
}

#endif  // LITESHADERS_SSGI_APPLY_HLSLI
