// Vanilla shader replacement cache. For a BSShader class LiteShaders supports, the engine's own
// technique descriptor is turned into HLSL defines (ShaderDefines; Lighting via the game's own
// define function, exactly as Community Shaders does), the replica HLSL in Data\Shaders is compiled off-thread, and
// the BeginTechnique hooks bind the result instead of the vanilla shader. Until a permutation is
// ready (or if it fails) the vanilla shader is used, so nothing ever renders without a shader.
//
// Only D3D shader objects are created: the engine keeps using the vanilla BSGraphics shader objects
// for constant-table writes, which works because the replica HLSL keeps vanilla cbuffer layouts.
// That is also why descriptor bits Community Shaders invents (TruePBR, Deferred, ...) never reach the engine: they
// exist only in LiteShaders' lookup (Deferred: Hooks.cpp BeginTechnique, same constant layout as the forward PS).
#pragma once

namespace ShaderCache
{
	bool Supports(RE::BSShader::Type a_type);
	bool Enabled(RE::BSShader::Type a_type);  // supported + master switch + per-class switch

	// Strips descriptor bits the replica HLSL reads at runtime from Permutation (b4) instead of
	// compiling them in (port of CS State::ModifyShaderLookup, forward path only).
	void ModifyLookup(const RE::BSShader& a_shader, std::uint32_t& a_vertex, std::uint32_t& a_pixel);

	// Non-blocking: returns the compiled shader, or null while compiling / after failure.
	ID3D11VertexShader* GetVS(const RE::BSShader& a_shader, std::uint32_t a_lookupDescriptor);
	ID3D11PixelShader*  GetPS(const RE::BSShader& a_shader, std::uint32_t a_lookupDescriptor);

	// Lighting pixel permutations the engine has no BSGraphics object for (CS TruePbr bit): a LiteShaders-owned
	// object (constant table from the replica's reflection, the engine's constant buffers) the engine can use as
	// its current pixel shader. Null while compiling or after failure. Objects are never freed.
	RE::BSGraphics::PixelShader* GetPSObject(const RE::BSShader& a_shader, std::uint32_t a_lookupDescriptor);

	void Clear();  // drop all permutations (settings/feature define change); they recompile on demand

	// Background precompile of every vanilla-table permutation (Config precompileShaders). Render thread:
	// NoteShader from BeginTechnique (first sight of a class), PrewarmStep once per frame.
	void NoteShader(const RE::BSShader& a_shader);
	void PrewarmStep();

	struct Counts
	{
		std::size_t ready = 0;
		std::size_t failed = 0;
	};
	Counts Stats();
	std::uint32_t CompileFailures(RE::BSShader::Type a_type);  // replica compile failures of a class since the last Clear
}
