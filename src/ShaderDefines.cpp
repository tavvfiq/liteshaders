// Per-class define builders and lookup stripping for vanilla shader replacement.
// Sources (Bottled Shaders fork of Community Shaders):
//   ShaderCache.h      descriptor flag/technique enums (copied below, vanilla bits only)
//   ShaderCache.cpp    Get<Class>ShaderDefines (feature appends removed; DEFERRED from the Deferred bits, src/Deferred.h)
//   State.cpp          ModifyShaderLookup / GetRuntimePixelBits (the Deferred bit is added in Hooks.cpp BeginTechnique)
//   LegacyGraphicsCompatibility.h  NormalizeLegacyUtilityDescriptor (SE / AE before 1.7.99)
//
// Class support (audited by compiling the replica HLSL and reading its resource bindings; every
// class only reads vanilla slots plus PS b4/b5/b6/t17 and b12, which LiteShaders/engine bind):
//   Lighting, Sky, Water, BloodSplatter, Effect, Particle, DistantTree, Utility: supported.
//   Grass: only on AE 1.7.99+. RunGrass.hlsl's pixel stage reads PerGeometry (b2), which only the
//     1.7.99+ engine binds to the grass pixel shader; CS binds it on older runtimes from a
//     BSGrassShader::SetupGeometry hook (BindLegacyGrassPerGeometryToPixelShader) LiteShaders lacks.
//   ImageSpace: not supported. Its file is per shader instance (originalShaderName), not per class;
//     its descriptor is resolved by shader name; the replica HLSL follows the 1.7 constant contract,
//     which CS adapts on SE/AE 1.6 with vfunc hooks on ~10 BSImagespaceShader vtables; and
//     ISReflectionsRayTracing needs an extra cubemap bind. None of that fits the D3D-only mechanism.
#include "ShaderDefines.h"

#include "Deferred.h"

namespace
{
	// ---------------- runtime ----------------
	// CS LegacyGraphicsCompatibility::IsLegacyVersion: everything before AE 1.7.99
	bool IsLegacyRuntime()
	{
		return !(REL::Module::IsAE() && REL::Module::IsAtLeast(SKSE::RUNTIME_SSE_1_7_99));
	}

	constexpr std::uint32_t Technique(std::uint32_t a_desc) { return 0x3F & (a_desc >> 24); }

	// ---------------- Lighting ----------------
	namespace LightingFlags
	{
		constexpr std::uint32_t Skinned = 1u << 1;
		constexpr std::uint32_t Specular = 1u << 9;
		constexpr std::uint32_t SoftLighting = 1u << 10;
		constexpr std::uint32_t RimLighting = 1u << 11;
		constexpr std::uint32_t BackLighting = 1u << 12;
		constexpr std::uint32_t ShadowDir = 1u << 13;
		constexpr std::uint32_t DefShadow = 1u << 14;
		constexpr std::uint32_t AnisoLighting = 1u << 16;
		constexpr std::uint32_t AmbientSpecular = 1u << 17;
		constexpr std::uint32_t BaseObjectIsSnow = 1u << 19;
		constexpr std::uint32_t DoAlphaTest = 1u << 20;
		constexpr std::uint32_t Snow = 1u << 21;
		constexpr std::uint32_t CharacterLight = 1u << 22;
		constexpr std::uint32_t AdditionalAlphaMask = 1u << 23;
		constexpr std::uint32_t TruePbr = 1u << 3;  // CS bit: PBR material (Features/TruePBR.cpp sets it)
		constexpr std::uint32_t LandscapeSeams = 1u << 5;  // CS bit: seam-blended quad (Features/LandscapeSeams.cpp), pixel only
		// CS-only bits: must never reach the vanilla define function
		constexpr std::uint32_t CSOnly = (1u << 3) | (1u << 4) | (1u << 5) | (1u << 6) | (1u << 7) | (1u << 8) | (1u << 29) | (1u << 30) | (1u << 31);
	}

	// Lighting techniques (descriptor bits 24..29)
	namespace LightingTech
	{
		constexpr std::uint32_t Glowmap = 2, Parallax = 3, Facegen = 4, FacegenRGBTint = 5, Hair = 6, LODLand = 9,
								LODObjects = 13, MultiIndexSparkle = 14, LODObjectHD = 15, Eye = 16, LODLandNoise = 18;
	}

	void LightingDefines(std::uint32_t a_desc, ShaderCompiler::Defines& a_out)
	{
		// The game's own descriptor -> D3D_SHADER_MACRO function (CS: VanillaGetLightingShaderDefines).
		// It writes static strings and a null terminator into the array.
		using func_t = void(std::uint32_t, D3D_SHADER_MACRO*);
		static REL::Relocation<func_t> vanillaDefines{ RELOCATION_ID(101631, 108698) };
		std::array<D3D_SHADER_MACRO, 64> macros{};
		vanillaDefines(a_desc & ~LightingFlags::CSOnly, macros.data());
		for (const auto& m : macros) {
			if (!m.Name)
				break;
			a_out.emplace_back(m.Name, m.Definition ? m.Definition : "");
		}
		// CS GetLightingShaderDefines: TruePbr, AnisoLighting reused as glint
		if (a_desc & LightingFlags::TruePbr) {
			a_out.emplace_back("TRUE_PBR", "");
			if (a_desc & LightingFlags::AnisoLighting)
				a_out.emplace_back("GLINT", "");
		}
		if (a_desc & LightingFlags::LandscapeSeams)  // CS GetLightingShaderDefines
			a_out.emplace_back("LANDSCAPE_SEAMS", "");
		if (a_desc & Deferred::kLightingBit)  // Bottled GetLightingShaderDefines (LightingShaderFlags::Deferred)
			a_out.emplace_back("DEFERRED", "");
		if (a_desc & ::ShaderDefines::kLightingDetailMaps) {  // Bottled ShaderCache.cpp: the detail variant only (Features/ERDetailMaps.cpp)
			a_out.emplace_back("DETAIL_MAPS", "");
			a_out.emplace_back("LS_ER_DETAIL", "");
		}
	}

	void LightingLookup(std::uint32_t& a_vertex, std::uint32_t& a_pixel)
	{
		using namespace LightingFlags;
		a_vertex &= ~(AdditionalAlphaMask | AmbientSpecular | DoAlphaTest | ShadowDir | DefShadow | CharacterLight |
					  RimLighting | SoftLighting | BackLighting | Specular | AnisoLighting | BaseObjectIsSnow | Snow | TruePbr | LandscapeSeams);
		a_pixel &= ~(AmbientSpecular | ShadowDir | DefShadow | CharacterLight | BaseObjectIsSnow);

		const auto pixelTech = Technique(a_pixel);
		if (pixelTech != LightingTech::LODLand && pixelTech != LightingTech::LODLandNoise &&
			pixelTech != LightingTech::LODObjects && pixelTech != LightingTech::LODObjectHD)
			a_pixel &= ~(Specular | SoftLighting | RimLighting | BackLighting);

		// Bottled State.cpp: with Snow Cover on, SNOW_COVER defines GLINT for every True PBR material it reaches, so the
		// AnisoLighting (glint) bit only splits identical variants there (Features/SnowCover.cpp)
		if ((a_pixel & TruePbr) && !(a_pixel & Skinned) && pixelTech != LightingTech::Facegen && pixelTech != LightingTech::FacegenRGBTint &&
			pixelTech != LightingTech::Hair && pixelTech != LightingTech::Eye && ::ShaderDefines::SnowCoverActive())
			a_pixel &= ~AnisoLighting;

		if (a_pixel & AdditionalAlphaMask) {
			a_pixel |= DoAlphaTest;
			a_pixel &= ~AdditionalAlphaMask;
		}
		a_pixel &= ~Snow;

		const auto vertexTech = Technique(a_vertex);
		if (vertexTech == LightingTech::Glowmap || vertexTech == LightingTech::Parallax || vertexTech == LightingTech::Facegen ||
			vertexTech == LightingTech::FacegenRGBTint || vertexTech == LightingTech::LODObjects || vertexTech == LightingTech::LODObjectHD ||
			vertexTech == LightingTech::MultiIndexSparkle || vertexTech == LightingTech::Hair)
			a_vertex &= ~(0x3Fu << 24);
		if (Technique(a_pixel) == LightingTech::Glowmap)
			a_pixel &= ~(0x3Fu << 24);
	}

	// ---------------- BloodSplatter ----------------
	bool BloodSplatterDefines(std::uint32_t a_desc, ShaderCompiler::Defines& a_out)
	{
		if (a_desc == 0)
			a_out.emplace_back("SPLATTER", "");
		else if (a_desc == 1)
			a_out.emplace_back("FLARE", "");
		return true;
	}

	// ---------------- DistantTree ----------------
	bool DistantTreeDefines(std::uint32_t a_desc, ShaderCompiler::Defines& a_out)
	{
		if (a_desc & Deferred::kDistantTreeBit)  // Bottled GetDistantTreeShaderDefines (DistantTreeShaderFlags::Deferred)
			a_out.emplace_back("DEFERRED", "");
		if ((a_desc & 1) == 1)  // technique Depth
			a_out.emplace_back("RENDER_DEPTH", "");
		if (a_desc & (1u << 16))  // AlphaTest
			a_out.emplace_back("DO_ALPHA_TEST", "");
		return true;
	}

	// ---------------- Sky ----------------
	bool SkyDefines(std::uint32_t a_desc, ShaderCompiler::Defines& a_out)
	{
		if (a_desc >> 8)  // CS uses any higher bit as Deferred; vanilla sets none, LiteShaders does not set it (Deferred.cpp)
			return false;
		auto add = [&](const char* a_name) { a_out.emplace_back(a_name, ""); };
		switch (a_desc & 0xFF) {
		case 0: add("OCCLUSION"); break;                          // SunOcclude
		case 1: add("TEX"), add("DITHER"); break;                 // SunGlare
		case 2: add("TEX"), add("MOONMASK"); break;               // MoonAndStarsMask
		case 3: add("HORIZFADE"); break;                          // Stars
		case 4: add("TEX"), add("CLOUDS"); break;                 // Clouds
		case 5: add("TEX"), add("CLOUDS"), add("TEXLERP"); break;  // CloudsLerp
		case 6: add("TEX"), add("CLOUDS"), add("TEXFADE"); break;  // CloudsFade
		case 7: add("TEX"); break;                                // Texture
		case 8: add("DITHER"); break;                             // Sky
		default: break;
		}
		return true;
	}

	// ---------------- Grass ----------------
	bool GrassDefines(std::uint32_t a_desc, ShaderCompiler::Defines& a_out)
	{
		const auto technique = a_desc & 0xF;
		if (technique == 7 || technique == 8)  // RenderDepthStencil / RenderDepth
			a_out.emplace_back("RENDER_DEPTH", "");
		// CS TruePbr technique (True PBR grass, Hooks.cpp maps it onto the vanilla FlatLit technique): the replica's
		// PBR grass path lives under GRASS_LIGHTING, so only this technique defines it (CS Grass Lighting is not a feature)
		if (technique == 9)
			a_out.emplace_back("TRUE_PBR", ""), a_out.emplace_back("GRASS_LIGHTING", "");
		if (a_desc & 0x10000)  // AlphaTest
			a_out.emplace_back("DO_ALPHA_TEST", "");
		return true;
	}

	// ---------------- Particle ----------------
	bool ParticleDefines(std::uint32_t a_desc, ShaderCompiler::Defines& a_out)
	{
		auto add = [&](const char* a_name) { a_out.emplace_back(a_name, ""); };
		switch (a_desc) {
		case 1: add("GRAYSCALE_TO_COLOR"); break;                        // ParticlesGryColor
		case 2: add("GRAYSCALE_TO_ALPHA"); break;                        // ParticlesGryAlpha
		case 3: add("GRAYSCALE_TO_COLOR"), add("GRAYSCALE_TO_ALPHA"); break;  // ParticlesGryColorAlpha
		case 4: add("ENVCUBE"), add("SNOW"); break;                      // EnvCubeSnow
		case 5: add("ENVCUBE"), add("RAIN"); break;                      // EnvCubeRain
		default: break;                                                  // Particles
		}
		return true;
	}

	// ---------------- Effect ----------------
	namespace EffectFlags
	{
		constexpr std::uint32_t GrayscaleToColor = 1u << 19, GrayscaleToAlpha = 1u << 20, IgnoreTexAlpha = 1u << 21;
	}

	bool EffectDefines(std::uint32_t a_desc, ShaderCompiler::Defines& a_out)
	{
		if (a_desc & Deferred::kEffectBit)  // Bottled GetEffectShaderDefines (EffectShaderFlags::Deferred)
			a_out.emplace_back("DEFERRED", "");
		// bit -> define, CS GetEffectShaderDefines order (bit 9 is unused)
		static constexpr std::pair<std::uint32_t, const char*> flags[] = {
			{ 0, "VC" }, { 1, "TEXCOORD" }, { 2, "TEXCOORD_INDEX" }, { 3, "SKINNED" }, { 4, "NORMALS" },
			{ 5, "BINORMAL_TANGENT" }, { 6, "TEXTURE" }, { 7, "INDEXED_TEXTURE" }, { 8, "FALLOFF" },
			{ 10, "ADDBLEND" }, { 11, "MULTBLEND" }, { 12, "PARTICLES" }, { 13, "STRIP_PARTICLES" }, { 14, "BLOOD" },
			{ 15, "MEMBRANE" }, { 16, "LIGHTING" }, { 17, "PROJECTED_UV" }, { 18, "SOFT" }, { 19, "GRAYSCALE_TO_COLOR" },
			{ 20, "GRAYSCALE_TO_ALPHA" }, { 21, "IGNORE_TEX_ALPHA" }, { 22, "MULTBLEND_DECAL" }, { 23, "ALPHA_TEST" },
			{ 24, "SKY_OBJECT" }, { 25, "MSN_SPU_SKINNED" }, { 26, "MOTIONVECTORS_NORMALS" },
		};
		for (const auto& [bit, name] : flags)
			if (a_desc & (1u << bit))
				a_out.emplace_back(name, "");
		return true;
	}

	// ---------------- Water ----------------
	namespace WaterFlags
	{
		constexpr std::uint32_t Reflections = 1u << 2, Interior = 1u << 5, Wading = 1u << 6, Cubemap = 1u << 8;
	}

	bool WaterDefines(std::uint32_t a_desc, ShaderCompiler::Defines& a_out)
	{
		a_out.emplace_back("WATER", "");
		a_out.emplace_back("FOG", "");
		static constexpr std::pair<std::uint32_t, const char*> flags[] = {
			{ 0, "VC" }, { 1, "NORMAL_TEXCOORD" }, { 2, "REFLECTIONS" }, { 3, "REFRACTIONS" }, { 4, "DEPTH" },
			{ 5, "INTERIOR" }, { 6, "WADING" }, { 7, "VERTEX_ALPHA_DEPTH" }, { 8, "CUBEMAP" }, { 9, "FLOWMAP" },
			{ 10, "BLEND_NORMALS" },
		};
		for (const auto& [bit, name] : flags)
			if (a_desc & (1u << bit))
				a_out.emplace_back(name, "");

		const auto technique = (a_desc >> 11) & 0xF;
		if (technique == 8)
			a_out.emplace_back("UNDERWATER", "");
		else if (technique == 9)
			a_out.emplace_back("LOD", "");
		else if (technique == 10)
			a_out.emplace_back("STENCIL", "");
		else if (technique == 11)
			a_out.emplace_back("SIMPLE", "");
		else if (technique < 8) {
			a_out.emplace_back("SPECULAR", "");
			a_out.emplace_back("NUM_SPECULAR_LIGHTS", std::to_string(technique));
		}
		return true;
	}

	// ---------------- Utility ----------------
	namespace UtilityFlags
	{
		constexpr std::uint32_t Vc = 1u << 0, Texture = 1u << 1, Skinned = 1u << 2, Normals = 1u << 3, AlphaTest = 1u << 7,
								LodLandscape = 1u << 8, RenderNormal = 1u << 9, RenderNormalFalloff = 1u << 10,
								RenderNormalClamp = 1u << 11, RenderNormalClear = 1u << 12, RenderDepth = 1u << 13,
								RenderShadowmap = 1u << 14, RenderShadowmapClamped = 1u << 15, GrayscaleToAlpha = 1u << 15,
								RenderShadowmapPb = 1u << 16, AdditionalAlphaMask = 1u << 16, DepthWriteDecals = 1u << 17,
								DebugShadowSplit = 1u << 18, DebugColor = 1u << 19, GrayscaleMask = 1u << 20,
								RenderShadowmask = 1u << 21, RenderShadowmaskSpot = 1u << 22, RenderShadowmaskPb = 1u << 23,
								RenderShadowmaskDpb = 1u << 24, RenderBaseTexture = 1u << 25, TreeAnim = 1u << 26,
								LodObject = 1u << 27, LocalMapFogOfWar = 1u << 28, OpaqueEffect = 1u << 29,
								TruePbr = 1u << 30;  // CS-only
	}

	// CS LegacyGraphicsCompatibility::NormalizeLegacyUtilityDescriptor: pre-1.7.99 shadow-mask filter selector 3 is 1.7's 4
	std::uint32_t NormalizeLegacyUtility(std::uint32_t a_desc)
	{
		constexpr std::uint32_t shadowMaskTechniques = 0x01E00000;
		constexpr std::uint32_t selectorMask = 0x001E0000;
		if ((a_desc & shadowMaskTechniques) == 0)
			return a_desc;
		auto selector = (a_desc >> 17) & 0x7;
		if (selector == 3)
			selector = 4;
		if (selector != 0 && selector != 1 && selector != 2 && selector != 4)
			selector = 0;
		return (a_desc & ~selectorMask) | (selector << 17);
	}

	bool UtilityDefines(std::uint32_t d, ShaderCompiler::Defines& a_out)
	{
		using namespace UtilityFlags;
		if (d & TruePbr)
			return false;
		auto add = [&](const char* a_name, const char* a_value = "") { a_out.emplace_back(a_name, a_value); };
		const bool hasShadowMask = (d & (RenderShadowmask | RenderShadowmaskDpb | RenderShadowmaskPb | RenderShadowmaskSpot)) != 0;

		if (d & Vc) add("VC");
		if (d & Texture) add("TEXTURE");
		if (d & Skinned) add("SKINNED");
		if (d & Normals) add("NORMALS");
		if (d & AlphaTest) add("ALPHA_TEST");

		if (d & LodLandscape)
			add((d & (RenderShadowmask | RenderShadowmaskSpot)) ? "FOCUS_SHADOW" : "LOD_LANDSCAPE");

		if ((d & RenderNormal) && !(d & RenderNormalClear))
			add("RENDER_NORMAL");
		else if (!(d & RenderNormal) && (d & RenderNormalClear))
			add("RENDER_NORMAL_CLEAR");
		else if ((d & RenderNormal) && (d & RenderNormalClear))
			add("STENCIL_ABOVE_WATER");

		if (d & RenderNormalFalloff) add("RENDER_NORMAL_FALLOFF");
		if (d & RenderNormalClamp) add("RENDER_NORMAL_CLAMP");
		if (d & RenderDepth) add("RENDER_DEPTH");

		if (d & OpaqueEffect) {
			add("OPAQUE_EFFECT");
			if (!(d & RenderShadowmap) && (d & AdditionalAlphaMask)) add("ADDITIONAL_ALPHA_MASK");
			if (d & GrayscaleToAlpha) add("GRAYSCALE_TO_ALPHA");
		} else {
			if (d & RenderShadowmap) {
				add("RENDER_SHADOWMAP");
				if (d & RenderShadowmapPb) add("RENDER_SHADOWMAP_PB");
			} else if (d & AdditionalAlphaMask) {
				add("ADDITIONAL_ALPHA_MASK");
			}
			if (d & RenderShadowmapClamped) add("RENDER_SHADOWMAP_CLAMPED");
		}

		if ((d & GrayscaleMask) && !hasShadowMask) add("GRAYSCALE_MASK");
		if (d & RenderShadowmask) add("RENDER_SHADOWMASK");
		if (d & RenderShadowmaskSpot) add("RENDER_SHADOWMASKSPOT");
		if (d & RenderShadowmaskPb) add("RENDER_SHADOWMASKPB");
		if (d & RenderShadowmaskDpb) add("RENDER_SHADOWMASKDPB");
		if (d & RenderBaseTexture) add("RENDER_BASE_TEXTURE");
		if (d & TreeAnim) add("TREE_ANIM");
		if (d & LodObject) add("LOD_OBJECT");
		if (d & LocalMapFogOfWar) add("LOCALMAP_FOGOFWAR");

		if (hasShadowMask) {
			auto filter = (d >> 17) & 0xFu;
			if (filter != 0 && filter != 1 && filter != 2 && filter != 4 && filter != 8) {
				logger::error("Utility: unsupported shadow filter selector {:#x} in descriptor {:#010x}, using 0", filter, d);
				filter = 0;
			}
			add("SHADOWFILTER", filter == 8 ? "8" : filter == 4 ? "4" : filter == 2 ? "2" : filter == 1 ? "1" : "0");
		} else if ((!(d & OpaqueEffect) && (d & RenderShadowmap)) || (d & RenderDepth)) {
			if (d & DepthWriteDecals) add("DEPTH_WRITE_DECALS");
		} else {
			if (d & (DepthWriteDecals | DebugColor)) add("DEBUG_COLOR");
			if (d & DebugShadowSplit) add("DEBUG_SHADOWSPLIT");
		}

		add("SHADOWSPLITCOUNT", "3");

		// same raw-mask test as CS (vanilla depth/shadow techniques that have no pixel shader)
		if ((d & 0x14000) != 0x14000 && ((d & 0x20004000) == 0x4000 || (d & 0x1E02000) == 0x2000) &&
			!(d & 0x80) && (d & 0x14000) != 0x10000)
			add("NO_PIXEL_SHADER");
		return true;
	}
}

namespace ShaderDefines
{
	const char* File(RE::BSShader::Type a_type)
	{
		using T = RE::BSShader::Type;
		switch (a_type) {
		case T::Lighting: return "Lighting";
		case T::Grass: return IsLegacyRuntime() ? nullptr : "RunGrass";  // see top-of-file note
		case T::Sky: return "Sky";
		case T::Water: return "Water";
		case T::BloodSplatter: return "BloodSplatter";
		case T::Effect: return "Effect";
		case T::Particle: return "Particle";
		case T::DistantTree: return "DistantTree";
		case T::Utility: return "Utility";
		default: return nullptr;  // ImageSpace (see top-of-file note), None
		}
	}

	bool Build(const RE::BSShader& a_shader, bool a_pixel, std::uint32_t a_desc, ShaderCompiler::Defines& a_out)
	{
		using T = RE::BSShader::Type;
		a_out.emplace_back(a_pixel ? "PSHADER" : "VSHADER", "");
		switch (a_shader.shaderType.get()) {
		case T::Lighting: LightingDefines(a_desc, a_out); return true;
		case T::Grass: return GrassDefines(a_desc, a_out);
		case T::Sky: return SkyDefines(a_desc, a_out);
		case T::Water: return WaterDefines(a_desc, a_out);
		case T::BloodSplatter: return BloodSplatterDefines(a_desc, a_out);
		case T::Effect: return EffectDefines(a_desc, a_out);
		case T::Particle: return ParticleDefines(a_desc, a_out);
		case T::DistantTree: return DistantTreeDefines(a_desc, a_out);
		case T::Utility: return UtilityDefines(a_desc, a_out);
		default: return false;
		}
	}

	void ModifyLookup(const RE::BSShader& a_shader, std::uint32_t& a_vertex, std::uint32_t& a_pixel)
	{
		using T = RE::BSShader::Type;
		switch (a_shader.shaderType.get()) {
		case T::Lighting:
			LightingLookup(a_vertex, a_pixel);
			break;
		case T::Water:
			{
				constexpr auto runtime = WaterFlags::Reflections | WaterFlags::Cubemap | WaterFlags::Interior;
				a_vertex &= ~runtime;
				a_pixel &= ~runtime;
			}
			break;
		case T::Effect:
			{
				constexpr auto runtime = EffectFlags::GrayscaleToColor | EffectFlags::GrayscaleToAlpha | EffectFlags::IgnoreTexAlpha;
				a_vertex &= ~runtime;
				a_pixel &= ~runtime;
			}
			break;
		case T::Utility:
			// CS normalizes before ModifyShaderLookup (Hooks.cpp NormalizeLegacyUtilityDescriptors)
			if (IsLegacyRuntime()) {
				a_vertex = NormalizeLegacyUtility(a_vertex);
				a_pixel = NormalizeLegacyUtility(a_pixel);
			}
			a_vertex &= ~UtilityFlags::TruePbr;
			break;
		default:
			break;  // DistantTree / Sky only add CS Deferred bits there; Grass, Particle, BloodSplatter: none
		}
	}

	std::uint32_t RuntimePixelBits(RE::BSShader::Type a_type)
	{
		// Water's pixel stage branches on Wading at runtime though it is also compiled in (CS comment:
		// losing the bit silently skips the wading displacement)
		return a_type == RE::BSShader::Type::Water ? WaterFlags::Wading : 0u;
	}
}
