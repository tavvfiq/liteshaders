// Settings: one JSON file, Data\SKSE\Plugins\LiteShaders\Settings.json.
// Core keys live here; each feature owns a sub-object under "features" (see Feature.h).
#pragma once

#include <nlohmann/json.hpp>

namespace Config
{
	struct Core
	{
		bool          debugLog = false;
		std::uint32_t menuKey = 0xCF;  // DirectInput scan code (DIK_END); engine keyboard events carry DIK codes
		bool          replaceShaders = true;  // master switch for vanilla shader replacement
		// per BSShader::Type (index = type value), replacement enabled. Off by default except Lighting.
		std::array<bool, RE::BSShader::Type::Total> classes{};
		bool          postProcess = true;  // master switch for the post-process chain
		bool          shaderHotReload = true;  // poll Data\Shaders for edits while the menu is open
		bool          precompileShaders = true;  // compile every vanilla permutation in the background (ShaderCache)
		bool          throttleWaterCubemap = true;  // water reflection cubemap: one face per frame (Hooks.cpp)
		bool          perfOverlay = false;  // performance overlay shown (PerfOverlay.cpp)
		std::uint32_t perfOverlayKey = 0xC7;  // DIK_HOME: toggles the overlay
	};

	Core&                 Get();
	nlohmann::json&       Raw();  // whole document, features read/write their own sub-object
	std::filesystem::path Path();

	void Load();  // missing or broken file: defaults, logged
	void Save();
}
