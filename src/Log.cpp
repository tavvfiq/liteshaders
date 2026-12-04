// Logging setup: spdlog file sink in the SKSE log directory, flushed on every info+ line so a crash
// still leaves the last messages on disk.
#include "Log.h"

namespace
{
	std::filesystem::path g_path;
}

namespace Log
{
	void Init()
	{
		auto dir = SKSE::log::log_directory();
		if (!dir) {
			return;  // no My Games folder: SKSE itself would have failed earlier; run without a log
		}
		g_path = *dir / "LiteShaders.log";
		auto sink = std::make_shared<spdlog::sinks::basic_file_sink_mt>(g_path.string(), true);
		auto log = std::make_shared<spdlog::logger>("global", std::move(sink));
		log->set_level(spdlog::level::info);
		log->flush_on(spdlog::level::info);
		log->set_pattern("[%H:%M:%S.%e] [%l] [%t] %v");
		spdlog::set_default_logger(std::move(log));
	}

	void SetDebug(bool a_enabled)
	{
		spdlog::set_level(a_enabled ? spdlog::level::debug : spdlog::level::info);
		spdlog::default_logger()->flush_on(a_enabled ? spdlog::level::debug : spdlog::level::info);
		logger::info("debug log {}", a_enabled ? "ON" : "off");
	}

	std::filesystem::path Path()
	{
		return g_path;
	}
}
