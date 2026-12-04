// Feature registry and settings plumbing. Each feature's state lives at Settings.json features.<Id>.
#include "Feature.h"
#include "Config.h"
#include "PerfOverlay.h"
#include "ShaderCache.h"

std::vector<Feature*>& Feature::All()
{
	static std::vector<Feature*> list;
	return list;
}

Feature* Feature::Find(std::string_view a_id)
{
	for (auto* f : All())
		if (f->Id() == a_id)
			return f;
	return nullptr;
}

void Feature::LoadAll()
{
	auto& raw = Config::Raw();
	for (auto* f : All()) {
		try {
			if (raw.contains("features") && raw["features"].contains(std::string(f->Id()))) {
				const auto& j = raw["features"][std::string(f->Id())];
				f->enabled = j.value("enabled", f->enabled);
				f->LoadSettings(j);
			}
		} catch (const std::exception& e) {
			logger::error("[{}] settings load failed ({}), keeping what was read so far", f->Id(), e.what());
		}
		f->Sanitize();
		logger::info("[{}] registered, enabled={}", f->Id(), f->enabled);
	}
}

void Feature::SaveAll()
{
	auto& features = Config::Raw()["features"];
	if (!features.is_object())
		features = nlohmann::json::object();
	for (auto* f : All()) {
		auto& j = features[std::string(f->Id())];
		j = nlohmann::json::object();
		j["enabled"] = f->enabled;
		f->SaveSettings(j);
	}
}

void Feature::SetupAll()
{
	for (auto* f : All()) {
		try {
			f->SetupResources();
		} catch (const std::exception& e) {
			f->failed = true;
			f->failReason = e.what();
			logger::error("[{}] setup failed: {}", f->Id(), e.what());
		}
	}
}

void Feature::ResizeAll()
{
	for (auto* f : All())
		if (!f->failed)
			f->OnResize();
}

// Per-feature hook/pass calls: a throwing feature is disabled (failed) instead of unwinding into the game.
namespace
{
	std::atomic<bool> g_clearPending{ false };

	template <class F>
	void Guarded(Feature* a_feature, const char* a_what, F&& a_call)
	{
		try {
			a_call();
		} catch (const std::exception& e) {
			a_feature->Fail(std::format("{} failed: {}", a_what, e.what()));
		}
	}
}

void Feature::Fail(std::string a_reason)
{
	if (failed)
		return;
	std::vector<std::pair<std::string, std::string>> defines;
	try {
		ShaderDefines(defines);
	} catch (...) {
		defines.emplace_back("?", "");  // unknown: clear to be safe
	}
	failed = true;
	failReason = std::move(a_reason);
	logger::error("[{}] {}; feature disabled", Id(), failReason);
	if (!defines.empty())
		g_clearPending = true;  // not mid-frame: a technique may hold a shader from the cache right now
}

bool Feature::AnyPrepass()
{
	for (auto* f : All())
		if (f->enabled && !f->failed && f->UsesPrepass())
			return true;
	return false;
}

void Feature::InstallHooksAll()
{
	for (auto* f : All())
		if (!f->failed)
			Guarded(f, "InstallHooks", [f] { f->InstallHooks(); });
}

void Feature::PrepassAll()
{
	// registration happens in static init, so the list is final by the first frame: sort it once
	static const std::vector<Feature*> ordered = [] {
		auto v = All();
		std::ranges::stable_sort(v, {}, [](const Feature* a_f) { return a_f->PrepassOrder(); });
		return v;
	}();
	for (auto* f : ordered)
		if (f->enabled && !f->failed) {
			PerfOverlay::Scope scope("Prepass", f->Id());
			Guarded(f, "Prepass", [f] { f->Prepass(); });
		}
}

void Feature::FrameBoundaryAll()
{
	if (g_clearPending.exchange(false))
		ShaderCache::Clear();
	for (auto* f : All())
		if (!f->failed) {
			PerfOverlay::Scope scope("Frame", f->Id(), false);  // CPU bookkeeping
			Guarded(f, "FrameBoundary", [f] { f->FrameBoundary(); });
		} else
			try {
				f->FailedFrameBoundary();
			} catch (const std::exception& e) {
				logger::error("[{}] FailedFrameBoundary: {}", f->Id(), e.what());
			}
}
