// Sky Sync (port of Bottled Shaders src/Features/SkySync.cpp, GPL-3.0): entry points other modules need.
// See SkySync.cpp.
#pragma once

// Sky::UpdateColors (VolumetricLighting.cpp owns that detour): night colours and the horizon dim of the sunlight and VL,
// between VL's capture of the engine render data and its god-ray settings (Bottled Hooks.cpp order)
void SkySync_OnSkyUpdateColors(RE::Sky* a_sky);

// SKSE kPostLoadGame / kNewGame: snap the next update instead of fading from the previous save's light
void SkySync_RequestGameLoad();
