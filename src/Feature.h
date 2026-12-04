// Feature: the unit of extension, modelled on Community Shaders' Feature (src/Feature.h there) but
// much smaller. A feature can (a) add HLSL defines to replaced vanilla shaders, (b) run a
// post-process pass on the HDR frame, (c) draw an ImGui settings panel. Features self-register
// with a static Registrar so adding one is a single .cpp file.
#pragma once

#include <nlohmann/json.hpp>

struct PostContext;
struct TonemapContext;

class Feature
{
public:
	virtual ~Feature() = default;

	// stable id: settings key and log tag ("ERTonemap")
	virtual std::string_view Id() const = 0;
	virtual std::string_view DisplayName() const = 0;

	// settings (sub-object of Settings.json "features"); enabled is handled by the base
	virtual void LoadSettings(const nlohmann::json&) {}
	virtual void SaveSettings(nlohmann::json&) const {}
	virtual void DrawSettings() {}
	// one or two ImGui lines for the performance overlay (PerfOverlay.cpp); enabled, non-failed features only
	virtual void DrawOverlayStats() {}
	// clamp every setting to a safe range; called after LoadSettings, also when loading threw halfway
	virtual void Sanitize() {}

	// GPU lifetime: called once after the device exists, and on swap-chain resize
	virtual void SetupResources() {}
	virtual void OnResize() {}

	// defines appended to every replaced vanilla shader while the feature is enabled.
	// Changing these (or toggling the feature) recompiles the shader cache.
	virtual void ShaderDefines(std::vector<std::pair<std::string, std::string>>&) const {}

	// post-process: order in the chain (lower first) and the pass itself. Return false = not a post effect.
	virtual bool IsPostEffect() const { return false; }
	virtual int  PostOrder() const { return 0; }
	// returns true when ctx.output was fully written; false = skipped (the chain keeps the input)
	virtual bool PostProcess(PostContext&) { return false; }

	// tonemap owner: when enabled, replaces the engine's HDR tonemap pass (ISHDR) and writes the
	// display-referred (gamma-encoded, LDR) image itself. Only one owner runs: the first enabled one.
	virtual bool OwnsTonemap() const { return false; }
	virtual void Tonemap(TonemapContext&) {}

	// drop temporal history (adaptation, accumulation): the scene changed colour space or teleported
	virtual void ResetHistory() {}

	// engine hooks the feature owns: once at kPostPostLoad, only when shader replacement hooks installed.
	// Hooks must behave like vanilla while the feature is disabled. Throw when a site does not verify.
	virtual void InstallHooks() {}
	// main world, before the first opaque batch (CS Prepass): compute passes the replaced shaders read this frame.
	// At most once per frame, enabled features only.
	virtual void Prepass() {}
	virtual bool UsesPrepass() const { return false; }  // true when Prepass does work (skips the RT unbind otherwise)
	// Prepass runs in ascending order (stable: equal orders keep registration order). A feature that reads another
	// feature's Prepass output this frame returns a higher number (ERGIVolume reads LLF's light list).
	virtual int PrepassOrder() const { return 0; }
	// Present, after the menu: per-frame bookkeeping (menu state, b6 settings). Every non-failed feature, enabled or not.
	virtual void FrameBoundary() {}
	// Present, for a feature that has failed (FrameBoundary no longer runs): undo code patches and drop object
	// references it still holds. Called every frame while failed, so it must be cheap and idempotent.
	virtual void FailedFrameBoundary() {}

	bool enabled = true;
	bool failed = false;  // set when SetupResources or a shader compile failed; feature is skipped
	std::string failReason;

	// disable at runtime: logs, and when the feature contributed shader defines schedules a shader-cache clear
	// at the next frame boundary (shaders compiled with its define would keep reading its unbound resources)
	void Fail(std::string a_reason);

	// registry
	static std::vector<Feature*>& All();
	static Feature*               Find(std::string_view a_id);
	static void                   LoadAll();
	static void                   SaveAll();
	static void                   SetupAll();
	static void                   ResizeAll();
	static void                   InstallHooksAll();
	static void                   PrepassAll();
	static void                   FrameBoundaryAll();
	static bool                   AnyPrepass();  // an enabled, non-failed feature does Prepass work

	template <class T>
	struct Registrar
	{
		Registrar() { All().push_back(&instance); }
		static inline T instance{};
	};
};
