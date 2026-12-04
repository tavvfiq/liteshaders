// Sun shadow cascade capture: port of Community Shaders Deferred::CaptureDirectionalShadowMap +
// Deferred::CopyShadowLightData (bottled-shaders src/Deferred.cpp).
//
// Why: features that need the sun's shadow in world space (volumetric fog light scattering, Skylighting shadow
// visibility) sample the engine's directional shadow cascades. The engine only binds them (PS t4) while it draws
// the screen-space shadow mask (Utility shader, RenderShadowmask technique), so they are grabbed there, together with
// the cascade matrices and split distances, which go into a 1-element structured buffer (Common/ShadowSampling.hlsli
// DirectionalShadowLightData, t98).
#pragma once

namespace ShadowCapture
{
	// SetDirtyStates hook (every draw, after the engine bound its state): captures on the frame's shadow-mask draw.
	void OnDraw(const RE::BSShader* a_shader, std::uint32_t a_rawPixelDescriptor);

	// Present: a new frame starts; last frame's capture is no longer valid.
	void FrameBoundary();

	// The latest cascade array (Texture2DArray, >= 2 slices) captured within the last 8 frames, or nullptr (interior,
	// no shadows). The engine skips the shadow-mask draw before the fog pass on some frames.
	ID3D11ShaderResourceView* ShadowMap();
	// The matching DirectionalShadowLightData (structured buffer, 1 element), same age rule, or nullptr.
	ID3D11ShaderResourceView* LightData();

	inline constexpr UINT kLightDataSlot = 98;  // Common/ShadowSampling.hlsli DirectionalShadowLights
}
