// Framework GPU data that the replica (Community Shaders) HLSL expects bound on every draw:
//   PS b4  Permutation::PerShader  - original descriptors (the HLSL reads stripped bits at runtime)
//   PS b5  SharedData              - per-frame lighting/camera data (layout must match Common/SharedData.hlsli)
//   PS b6  FeatureData             - CS feature settings; 64 KB dynamic, CS "no feature loaded" values + SetFeatureData
//                                    (every CS feature off), so its exact layout does not matter
//   PS t17 scene depth             - post-z-prepass depth copy
//   PS t46-t49 SSGI result          - ScreenSpaceGI feature (LiteShaders/SSGI/SSGIApply.hlsli), null when it is off
//   PS t65 water caustics           - Water Effects feature (WaterEffects/WaterCaustics.hlsli), null when it failed
// Layouts are copied from Bottled Shaders src/SharedData.h and src/State.h (PermutationCB).
#pragma once

namespace SharedData
{
	struct float4
	{
		float x = 0, y = 0, z = 0, w = 0;
	};

	struct alignas(16) PermutationCB
	{
		std::uint32_t VertexShaderDescriptor = 0;
		std::uint32_t PixelShaderDescriptor = 0;
		std::uint32_t ExtraShaderDescriptor = 0;
		std::uint32_t ExtraFeatureDescriptor = 0;
		float         EffectRadius = 0;
		std::uint32_t BaseTextureIsWorking = 0;
		std::uint32_t RenderToUI = 0;
		float         GrassCanopyHeight = 0;

		bool operator==(const PermutationCB&) const = default;
	};
	static_assert(sizeof(PermutationCB) == 32);

	struct alignas(16) SharedDataCB
	{
		float4        WaterData[25];
		float4        DirLightDirection;
		float4        DirLightColor;
		float4        SunDirection;
		float4        SunColor;
		float4        MasserDirection;
		float4        MasserColor;
		float4        SecundaDirection;
		float4        SecundaColor;
		float4        CameraData;
		float4        BufferDim;
		float         Timer = 0;
		std::uint32_t FrameCount = 0;
		std::uint32_t FrameCountAlwaysActive = 0;
		std::uint32_t InInterior = 0;
		std::uint32_t HasDirectionalShadows = 0;
		std::uint32_t InMapMenu = 0;
		std::uint32_t HideSky = 0;
		float         MipBias = 0;
		float         WaterSystemHeight = 0;
		std::uint32_t PostWaterComposite = 0;
		std::uint32_t ResetHistory = 0;
		std::uint32_t TonemapOwner = 0;
		float4        AmbientSHR;
		float4        AmbientSHG;
		float4        AmbientSHB;
		float4        HDRData;
		float         PreExposure = 1.0f;
		float         RcpPreExposure = 1.0f;
		float         PreviousPreExposure = 1.0f;
		float         PreExposureHistoryRatio = 1.0f;
	};
	static_assert(sizeof(SharedDataCB) % 16 == 0);

	inline PermutationCB permutation{};  // written by the BeginTechnique hook, uploaded on change

	void Setup();          // create buffers (after device capture)
	void Bind();           // after the engine resets its state (Renderer::ResetState hook)
	void OnDraw();         // SetDirtyStates hook: per-frame SharedData refresh + permutation upload
	void OnFrameEnd();     // Present: advance frame counter

	// Post passes: binds PS+CS b4/b5/b6, the engine's PerFrame camera buffer at b12
	// (Common/FrameBuffer.hlsli layout: CameraView/Proj/ViewProj(+Inverse), CameraPosAdjust, ...) and
	// main depth at t17, so LiteShaders effects can #include "Common/FrameBuffer.hlsli" / "Common/SharedData.hlsli".
	void BindForPost(ID3D11ShaderResourceView* a_depth);

	// Sky sun-glare vertex shader (replica Sky.hlsl technique 1) occludes the glare against scene depth:
	// it needs VS b4/b5 and VS t17 = kMAIN depth, all three together (port of CS BindSkyResources).
	void BindSunGlareVS();
	// review CORE-4: after a sun / moon pass (BindSunGlareVS), the first non-sky draw (SetDirtyStates) gets the default PS
	// t17 back and VS t17 cleared; before, kMAIN depth stayed bound until the next Renderer::ResetState
	void EndSunGlareDepth();

	// LiteShaders tunables for replaced shaders: one 512-byte dynamic buffer bound at VS+PS b13, declared once in
	// HLSL by LiteShaders/LiteParams.hlsli. Copies into a CPU mirror at a_offset that persists; the GPU copy is
	// refreshed on the next frame's OnDraw. Other bytes keep their value. Layout: [0, 112) ERMaterials Params,
	// [112, 128) ScreenSpaceGI apply params, [128, 256) ER light rig + ER AO, [256, 288) ER fog for particles.
	inline constexpr std::size_t kLiteCBSize = 512;  // layout: LiteShaders/LiteParams.hlsli
	inline constexpr std::size_t kLiteSSGIOffset = 112;

	// b6 FeatureData: overwrite a CS feature struct (offset per Common/SharedData.hlsli, guarded by
	// tools/compile_test.py). Starts as CS's "no feature loaded" values; uploaded on the next frame's OnDraw.
	inline constexpr std::size_t kSkylightingOffset = 496;     // SkylightingSettings, 224 B
	inline constexpr std::size_t kIBLOffset = 864;             // IBLSettings, 64 B
	inline constexpr std::size_t kLinearLightingOffset = 944;
	void SetFeatureData(std::size_t a_offset, const void* a_data, std::size_t a_size);
	void SetLiteParams(const void* a_data, std::size_t a_size, std::size_t a_offset = 0);
	// Upload b13 now if dirty: for a Prepass value the main world's draws need this frame, not next (ER GI eye offset).
	// Draws already issued keep the old contents (dynamic buffer, map-discard).
	void FlushLiteParams();
	// the b13 buffer itself, for a LiteShaders compute pass that reads LiteParams (deferred composite: CS b13)
	ID3D11Buffer* LiteCB();
	// interior or a sky-less / fixed worldspace (the b5 InInterior rule; Bottled Util::IsInterior)
	bool InInterior();

	// ScreenSpaceGI result for the replaced Lighting/RunGrass PS: AO, IL Y, IL CoCg, view depth at PS t46-t49.
	// Bound now and re-bound by Bind(); pass nulls before a compute pass writes the textures.
	inline constexpr UINT kSSGISlot = 46;
	void SetSSGIViews(const std::array<ID3D11ShaderResourceView*, 4>& a_views);

	// ER AO + contact shadows (ERAOShadows.cpp) for the replaced Lighting/RunGrass PS at t59: R8G8, x = AO, y = sun
	// contact shadow (LiteShaders/ERAO/ERAOApply.hlsli). Same lifetime rules as the SSGI views.
	inline constexpr UINT kERAOSlot = 59;  // t38-t44 belong to Snow Cover (SnowCover.hlsli); t57-t59 are only used by PhysicalSky compute
	void SetERAOView(ID3D11ShaderResourceView* a_view);

	// ER GI Volume (ERGIVolume.cpp) for the replaced Lighting/RunGrass PS at t24-t29: static volume R, G, B then the
	// moving-light volume R, G, B (LiteShaders/ERGI/ERGIVolume.hlsli). Free in every PS permutation of every replaced
	// class (fxc binding-table audit, DECISIONS 76). Same lifetime rules as the ER AO view; the feature binds 1x1x1 zero
	// textures whenever it has no result, so the slots never read an unbound view.
	inline constexpr UINT kERGISlot = 24;
	void SetERGIViews(const std::array<ID3D11ShaderResourceView*, 6>& a_views);
	// the views as last set (the deferred composite binds the same volumes at CS t30-t35, Deferred.cpp)
	std::array<ID3D11ShaderResourceView*, 6> ERGIViews();
	// the ER AO view as last set (nullptr = ER AO never ran; the composite reads AO 1 then, ERGIComposite.hlsli)
	ID3D11ShaderResourceView* ERAOView();
	// LLF local shadow cache views as last set (t102 depth array, t103 light data), for compute passes that need them.
	const std::array<ID3D11ShaderResourceView*, 2>& LLFLocalShadowViews();

	// ER Volumetric Fog volumes for blended geometry drawn after the fog pass (LiteShaders/ERFog/ERFogParticle.hlsli):
	// integrated (in-scatter, transmittance) at PS t57, injected light at PS t58. Same lifetime rules as the SSS view.
	inline constexpr UINT kERFogSlot = 57;  // 2 slots (t57, t58)
	void SetERFogViews(ID3D11ShaderResourceView* a_injected, ID3D11ShaderResourceView* a_integrated);

	// Snow Cover (Features/SnowCover.cpp, SnowCover/SnowCover.hlsli): snow albedo / normal / rmaos, alt (ice) albedo /
	// normal / rmaos, altitude map at PS t38-t44 (Bottled FIRST_SRV_SLOT). Same lifetime rules as the SSS view.
	inline constexpr UINT kSnowCoverSlot = 38;  // 7 slots
	void SetSnowCoverViews(const std::array<ID3D11ShaderResourceView*, 7>& a_views);

	// Water Effects (Features/WaterEffects.cpp, WaterEffects/WaterCaustics.hlsli): caustics texture at PS t65 (Bottled
	// WaterEffects::Prepass slot). Same lifetime rules as the SSS view.
	inline constexpr UINT kWaterCausticsSlot = 65;
	void SetWaterCausticsView(ID3D11ShaderResourceView* a_view);

	// Terrain Shadows (Features/TerrainShadows.cpp, TerrainShadows/TerrainShadows.hlsli): shadow heights at PS t60 (Bottled
	// TERRAIN_SHADOW_REGISTER; the other t60 user, PhysicalSky/CloudVoxel.hlsli, is never compiled). Same lifetime rules
	// as the SSS view.
	inline constexpr UINT kTerrainShadowSlot = 60;
	void SetTerrainShadowView(ID3D11ShaderResourceView* a_view);

	// Light Limit Fix (Features/LightLimitFix.cpp, LightLimitFix/LightLimitFix.hlsli): clustered lights at PS t35-t37
	// (lights, light index list, light grid) and the per-draw strict-light buffer at PS b3. Same lifetime rules as
	// the SSGI views; nulls unbind.
	inline constexpr UINT kLLFSlot = 35;
	void SetLLFResources(const std::array<ID3D11ShaderResourceView*, 3>& a_views, ID3D11Buffer* a_strictCB);
	// LLF local shadow cache (Features/LightLimitFixLocalShadows.cpp, Bottled BindLocalShadowResources): projection buffer
	// and cache Texture2DArray at PS t102-t103 (LightLimitFix.hlsli LocalShadows / LocalShadowMaps). Same lifetime rules;
	// nulls unbind.
	inline constexpr UINT kLLFLocalShadowSlot = 102;
	void SetLLFLocalShadowViews(const std::array<ID3D11ShaderResourceView*, 2>& a_views);

	// Feature compute passes in the middle of a frame (Feature::Prepass): uploads a dirty b6 now instead of on the
	// next frame, so the dispatch and this frame's draws see the same data, and binds CS b4-b6 plus the engine's
	// PerFrame at b12 (main camera at the start of the world pass; CS StartDeferred binds the same buffer).
	void BindForCompute(bool a_mainCamera = false);  // true: b12 = main-camera snapshot (as BindForPost), not the last upload
	// PS b12 = main-camera PerFrame in the forward depth convention (Reverse-Z), for a LiteShaders pixel pass that
	// reads depth inside the world pass (the caller's StateBackup restores the slot)
	void BindPerFramePS(bool a_mainCamera = false);
	// the main-camera PerFrame snapshot (first world upload, forward depth convention) while fresh, else the engine buffer
	ID3D11Buffer* MainCameraPerFrame();

	// Main-camera PerFrame snapshot. The engine rewrites its PerFrame buffer for first-person and other
	// views after the world pass, so post passes get a copy taken at the last world-pass upload
	// (CS does the same with its Map/Unmap hooks, Globals.cpp CacheFramebuffer).
	inline std::atomic<bool> inMainWorld{ false };  // set by the RenderWorld hook (not first-person)
	void OnContextMap(ID3D11Resource* a_resource, const D3D11_MAPPED_SUBRESOURCE* a_mapped);
	void OnContextUnmap(ID3D11Resource* a_resource);
	bool CameraValidThisFrame();  // a main-world PerFrame snapshot was taken during the current frame
	// frames since the main-world snapshot was taken (0 = this frame, ~0u = none). Post passes accept up to
	// kMaxPostCameraAge: some frames upload no PerFrame inside the world pass, and skipping the post chain there
	// dropped ER Atmosphere's haze for that frame (far-LOD flicker, user-confirmed by turning ER Atmosphere off)
	inline constexpr std::uint32_t kMaxPostCameraAge = 2;
	std::uint32_t CameraAge();
	// the game's TAA (bUseTAA:Display). Off: per-frame noise patterns must stay still, nothing blends them (0.9.3 / 0.10.8)
	bool GameTAA();

	// perf overlay probe (distant LOD flicker): engine PerFrame uploads during the current frame's world pass,
	// how many changed the camera (c12 view-projection) from the previous one, and whether the pass ended on another
	// camera than its first (post passes use the first)
	struct WorldUploadStats
	{
		std::uint32_t uploads = 0, cameraChanges = 0;
		bool          lastDiffersFromFirst = false;
	};
	WorldUploadStats WorldUploads();
	// Bytes of this frame's main-camera PerFrame snapshot (Common/FrameBuffer.hlsli offsets); false if none yet.
	bool PerFrameSnapshot(std::size_t a_offset, void* a_out, std::size_t a_size);
	// Bytes of the engine's latest PerFrame upload this frame, whatever view it was for (forward convention).
	bool LastPerFrameUpload(std::size_t a_offset, void* a_out, std::size_t a_size);

	// b5 as uploaded for the current frame (built at the frame's first draw; zero before the first frame).
	const SharedDataCB& Current();

	// Permutation ExtraShaderDescriptor bits LiteShaders sets (Common/Permutation.hlsli ExtraFlags)
	inline constexpr std::uint32_t kExtraInWorld = 1u << 0;
	inline constexpr std::uint32_t kExtraInReflection = 1u << 1;  // cubemap renders (Hooks BSCubeMapCamera_RenderCubemap)
	// LiteShaders-only (CS ExtraFlags stop at bit 22): main-world opaque pass reads the SSGI result (SSGIApply.hlsli)
	inline constexpr std::uint32_t kExtraSSGI = 1u << 31;
}
