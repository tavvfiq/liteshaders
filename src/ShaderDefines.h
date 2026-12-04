// Vanilla descriptor -> replica HLSL defines, per BSShader class. Port of Community Shaders
// (Bottled Shaders fork) ShaderCache.cpp Get*ShaderDefines and State::ModifyShaderLookup, reduced to
// what LiteShaders' D3D-only mechanism can use: no CS feature defines and no CS-only descriptor bits the engine
// would see. DEFERRED comes from LiteShaders' own lookup bits (src/Deferred.h), never sent to the engine.
#pragma once

#include "ShaderCompiler.h"

namespace ShaderDefines
{
	// Replica file stem under Data\Shaders (e.g. "RunGrass"), or nullptr when the class is not replaceable.
	const char* File(RE::BSShader::Type a_type);

	// Defines for one stage of one lookup descriptor (stage define VSHADER/PSHADER included).
	// false = this permutation cannot be replaced (the cache then keeps the vanilla shader).
	bool Build(const RE::BSShader& a_shader, bool a_pixel, std::uint32_t a_lookupDescriptor, ShaderCompiler::Defines& a_out);

	// Strips descriptor bits the replica HLSL reads at runtime from Permutation (b4) instead of
	// compiling them in (port of CS State::ModifyShaderLookup, forward path only).
	void ModifyLookup(const RE::BSShader& a_shader, std::uint32_t& a_vertex, std::uint32_t& a_pixel);

	// Pixel bits that stay compiled into the lookup AND must still reach b4 (CS State::GetRuntimePixelBits).
	std::uint32_t RuntimePixelBits(RE::BSShader::Type a_type);

	// Lighting pixel-descriptor bit of the detail-map variant (Bottled LightingShaderFlags::DetailMaps): never sent to
	// the engine, only used for LiteShaders' own lookup; compiles DETAIL_MAPS + LS_ER_DETAIL (Features/ERDetailMaps.cpp)
	inline constexpr std::uint32_t kLightingDetailMaps = 1u << 31;

	// Snow Cover enabled and not failed (Features/SnowCover.cpp): its lookup strip (LightingLookup) follows it
	bool SnowCoverActive();
}
