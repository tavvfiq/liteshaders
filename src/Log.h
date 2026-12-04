// Logging: one file at My Games\Skyrim Special Edition\SKSE\LiteShaders.log.
// Quiet (info) by default; Settings.json "debugLog": true switches to debug level at runtime.
#pragma once

namespace Log
{
	void Init();                    // called first in SKSEPluginLoad (after SKSE::Init)
	void SetDebug(bool a_enabled);  // flips spdlog level; logged so the log shows when it changed
	std::filesystem::path Path();
}
