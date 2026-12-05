// Targeted ImageSpace pixel-shader replacement (only the replica files listed in ImageSpaceShaders.cpp).
//
// Why: under Linear Lighting the vanilla ISSAOComposite blends the raw sRGB fog colour into the linear scene
// (the fog then reads about twice too bright: a white veil). The Community Shaders replica converts it
// (ISSAOComposite.hlsl, ColorManagement::SRGBToWorking). Full ImageSpace support (CS: a ~100-entry name table
// plus rebuilt constant tables) is not ported, so this swaps only the pixel shader and keeps the vanilla vertex
// shader, BSGraphics objects and constant tables - after proving at runtime that the replica reads exactly what
// the engine writes (see ImageSpaceShaders.cpp). Anything that does not verify keeps vanilla and is logged once.
#pragma once

namespace ImageSpaceShaders
{
	// Called from the BeginTechnique SetPixelShader hook for ImageSpace shaders. Returns the verified replica
	// pixel shader, or nullptr (vanilla stays bound) while compiling, when not wanted, or when it failed a check.
	ID3D11PixelShader* GetPS(const RE::BSShader& a_shader, const RE::BSGraphics::VertexShader* a_vanillaVS, const RE::BSGraphics::PixelShader* a_vanillaPS);

	// Drop every compiled replica (settings / Linear Lighting switch / hot reload); they rebuild on demand.
	void Clear();

	// Shader names (BSImagespaceShader::originalShaderName) this module can replace, for the menu.
	std::string_view SupportedList();

	// true when the replica ISSAOComposite was handed out since the last call (render thread). ER Volumetric Fog asks
	// once per frame: only the replica ISSAOComposite can drop the vanilla fog it replaces.
	bool ConsumeReplicaUsed();

	// true while a verified replica of a_name (BSImagespaceShader::originalShaderName) is compiled, accepted and wanted,
	// so the engine draws with it (Deferred's ISWaterBlend history clear asks before the engine's Render)
	bool ReplicaActive(std::string_view a_name);
}
