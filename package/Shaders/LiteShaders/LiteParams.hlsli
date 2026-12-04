// LiteParams.hlsli: the one declaration of the LiteShaders b13 tunables buffer (SharedData::SetLiteParams,
// bound at VS+PS b13). Every LiteShaders include that reads b13 uses this file: fxc refuses two cbuffers on one
// register in the same shader ("cbuffer bank 13 used more than once"), so ERMaterials and SSGI share it.
// b13 is free in every class LiteShaders replaces; CS only uses it with GRASS_OPTIMIZATIONS / FUR_SHELLS,
// which LiteShaders never defines. Layout (byte offsets, must match the C++ writers):
//   0..111   ERMaterials (src/Features/ERMaterials.cpp Params)
//   112..127 ScreenSpaceGI apply (src/Features/ScreenSpaceGI.cpp ApplyParams)
//   128..223 ER light rig (src/Features/ERLightRig.cpp RigParams)
//   224..239 ER AO + contact shadows apply (src/Features/ERAOShadows.cpp ApplyParams)
//   240..255 ER light rig, particles (src/Features/ERLightRig.cpp)
//   256..303 ER Volumetric Fog: particle light volume + vanilla fog suppression (src/Features/ERVolumetricFog.cpp)
//   304..335 ER grass lighting (src/Features/ERMaterials.cpp GrassLightParams)
//   336..351 ER light rig, character fill (src/Features/ERLightRig.cpp)
//   352..367 deferred lights, phases 1-3 (src/Features/DeferredLights.cpp; written once per deferred frame); .w bits:
//            1 contact shadows, 2 ER AO, 4 Include True PBR (pass variant LS_DL_PBR ready), 8 LS_ER_RIG (PBR lobe),
//            16 shadowed lights (phase 3: LLF local-shadow-cache lights owned; no new bytes)
//   368..431 ER GI Volume (src/Features/ERGIVolume.cpp kParamsOffset; LiteShaders/ERGI/ERGIVolume.hlsli)
//   432..511 free
// Zero = feature off everywhere (the buffer starts zeroed, and stays so for a feature that never pushed).
#ifndef LITESHADERS_PARAMS_HLSLI
#define LITESHADERS_PARAMS_HLSLI

namespace LiteParams
{
	cbuffer LiteShadersParams : register(b13)
	{
		float4 Skin;         // x wrap, y scatter strength, z second-lobe mix, w sheen strength
		float4 SkinScatter;  // rgb scatter colour, w sheen power
		float4 SkinSpec;     // x lobe 1 roughness scale, y lobe 2 roughness scale, z intensity, w F0
		float4 Foliage;      // x transmission strength, y transmission power, z N.L wrap, w vertex-colour influence
		float4 Grass;        // x amplitude, y gust frequency (1/units), z gust scale, w gust speed (units/s)
		float4 Grass2;       // x flutter amount, y flutter frequency (rad/s), zw unused
		float4 Spec;         // x intensity, y roughness scale, z F0, w unused
		float4 SSGI;         // x reprojection view-Z tolerance (relative), y AO amount, z IL amount, w unused
		float4 RigKey;       // x sun angular widening (alpha), y key AO weight, z key contact-shadow weight, w interior opposite scale
		float4 RigOpposite;  // rgb colour x strength (working space, scaled by sun luminance), w AO weight
		float4 RigFillSky;   // rgb colour x strength (scaled by the ambient from above), w AO weight
		float4 RigFillGround;// rgb colour x strength (scaled by the ambient from below), w AO weight
		float4 RigWrap;      // x skin / subsurface wrap, y cloth (fuzz) wrap, z foliage wrap, w transmission strength
		float4 RigMisc;      // x ambient AO weight, y specular AO weight, z fill specular strength, w transmission power
		float4 ERAO;         // x AO strength, y contact-shadow strength, z surface-match tolerance (relative depth), w unused
		float4 RigParticle;  // x particle phase g (forward scattering), y rig strength on lit particles, zw unused
		float4 ERFogGrid;    // injected volume x, y, z, 1/z (LiteShaders/ERFog/ERFogParticle.hlsli)
		float4 ERFogRange;   // near, far, log(far / near), lit-particle weight (0 = no volume this frame)
		float4 ERFogVanilla; // x 1 = ER fog replaces the vanilla distance fog this frame (ISSAOComposite, effects), yzw unused
		float4 GrassLight;   // x root occlusion (light left at the root), y occlusion fade height (units), z vertex-occlusion strength, w sun N.L scale
		float4 GrassLight2;  // x sun transmission strength, y transmission power, zw unused
		float4 RigCharacter; // rgb colour x strength (scaled by the average ambient), w AO weight; skinned actors only
		float4 DeferredLights; // x sun deferred, y point lights deferred, z debug view (0..6), w pass input bits (LiteShaders/ERDeferredLights.hlsli Input*)
		float4 GIEyeMod;     // xyz eye position mod the static volume size (world units), w static cell size
		float4 GIParams;     // x strength (0 = off this frame), y ambient replace, z debug view (0..4), w input bits (1 point lights, 2 sun)
		float4 GIDynEyeMod;  // xyz eye position mod the moving-light volume size, w moving-light cell size
		float4 GIMisc;       // x point bounce, y bounce ambient share, z sun bounce, w 1 = moving volume holds light this frame
	};
}

#endif  // LITESHADERS_PARAMS_HLSLI
