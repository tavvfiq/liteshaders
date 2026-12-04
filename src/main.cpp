// SKSE entry point. Load order mirrors Community Shaders: settings at plugin load, hooks at
// kPostPostLoad (after every plugin loaded, before the renderer initializes), GPU setup inside the
// InitD3D hook. Nothing heavy runs in DllMain.
#include "Config.h"
#include "Feature.h"
#include "Hooks.h"
#include "Features/SkySync.h"
#include "Features/TruePBR.h"
#include "Log.h"
#include "Features/FrameGeneration.h"

void SubsurfaceScattering_DataLoaded();  // Features/SubsurfaceScattering.cpp

namespace
{
	void OnMessage(SKSE::MessagingInterface::Message* a_msg)
	{
		switch (a_msg->type) {
		case SKSE::MessagingInterface::kPostPostLoad:
			Hooks::Install();
			break;
		case SKSE::MessagingInterface::kDataLoaded:
			logger::info("data loaded");
			TruePBR::DataLoaded();
			SubsurfaceScattering_DataLoaded();  // IsBeastRace keyword (Bottled SubsurfaceScattering::DataLoaded)
			break;
		case SKSE::MessagingInterface::kPostLoadGame:
		case SKSE::MessagingInterface::kNewGame:
			SkySync_RequestGameLoad();  // snap the sun / moon light instead of fading from the previous save's
			break;
		default:
			break;
		}
	}
}

SKSEPluginLoad(const SKSE::LoadInterface* a_skse)
{
	// 5-byte call thunks take 14 B, write_call<6> slots 8 B, Linear Lighting material stubs 18 B (~200 B in 0.3.0)
	SKSE::Init(a_skse, { .log = false, .trampoline = true, .trampolineSize = 1024 });
	try {
		Log::Init();
	} catch (...) {
		// log file locked or path unwritable: run without a log rather than fail the load
	}
	logger::info("LiteShaders {} loading (game {}), derived from Community Shaders (GPL-3.0)", SKSE::PluginDeclaration::GetSingleton()->GetVersion().string("."), REL::Module::get().version().string());

	if (REL::Module::IsVR()) {
		logger::critical("Skyrim VR is not supported; LiteShaders inactive");
		return true;
	}

	Config::Load();
	Log::SetDebug(Config::Get().debugLog);
	Feature::LoadAll();
	NvFrameGen::InstallStartupHook();  // before the renderer creates its device; settings decide
	const auto& core = Config::Get();
	logger::info("config: replaceShaders={} postProcess={} hotReload={} throttleWaterCubemap={} menuKey={:#x} perfOverlay={} perfOverlayKey={:#x}", core.replaceShaders, core.postProcess, core.shaderHotReload, core.throttleWaterCubemap, core.menuKey, core.perfOverlay, core.perfOverlayKey);

	SKSE::GetMessagingInterface()->RegisterListener(OnMessage);
	return true;
}
