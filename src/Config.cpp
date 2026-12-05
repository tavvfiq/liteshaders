// Settings load/save. Never throws to the caller: a bad file falls back to defaults and is logged.
#include "Config.h"

namespace
{
	Config::Core   g_core{};
	nlohmann::json g_raw = nlohmann::json::object();

	void DefaultClasses()
	{
		// Forward-rendered world classes on by default (each falls back to vanilla per permutation
		// until its replica compiles). Grass is skipped automatically on runtimes before AE 1.7.99
		// (ShaderDefines::File). Utility (shadow maps / shadow mask / depth) is on since 0.5.2: PBR meshes need the
		// replica's Utility permutations (user: white PBR armour with it off). ImageSpace is on but only replaces
		// the verified shaders in ImageSpaceShaders.cpp, and only under Linear Lighting.
		g_core.classes.fill(false);
		for (auto t : { RE::BSShader::Type::ImageSpace, RE::BSShader::Type::Lighting, RE::BSShader::Type::Grass, RE::BSShader::Type::Sky,
				 RE::BSShader::Type::Water, RE::BSShader::Type::BloodSplatter, RE::BSShader::Type::Effect,
				 RE::BSShader::Type::Particle, RE::BSShader::Type::DistantTree, RE::BSShader::Type::Utility })
			g_core.classes[t] = true;
	}

	// one core key, type-checked (review CORE-3): a wrong type keeps the default and is logged; json::value threw
	// type_error instead, and the catch below then discarded the whole file, every feature's settings included
	template <class T>
	void Read(const nlohmann::json& a_j, const char* a_key, T& a_out)
	{
		if (!a_j.contains(a_key))
			return;
		const auto& v = a_j[a_key];
		bool ok = false;
		if constexpr (std::is_same_v<T, bool>)
			ok = v.is_boolean();
		else
			ok = v.is_number_integer() && v.get<std::int64_t>() >= 0 && v.get<std::uint64_t>() <= std::numeric_limits<T>::max();
		if (ok)
			a_out = v.get<T>();
		else
			logger::warn("settings: '{}' has the wrong type ({}), default {} kept", a_key, v.dump(), a_out);
	}
}

namespace Config
{
	Core& Get() { return g_core; }
	nlohmann::json& Raw() { return g_raw; }

	std::filesystem::path Path()
	{
		return std::filesystem::path("Data") / "SKSE" / "Plugins" / "LiteShaders" / "Settings.json";
	}

	void Load()
	{
		DefaultClasses();
		const auto path = Path();
		if (!std::filesystem::exists(path)) {
			logger::info("settings: {} not found, using defaults", path.string());
			return;
		}
		try {
			std::ifstream in(path);
			g_raw = nlohmann::json::parse(in, nullptr, true, true);
			if (!g_raw.is_object())  // an array / string root: Save's ["features"] would throw inside the Present hook
				throw std::runtime_error("the top level is not a JSON object");
			const auto& j = g_raw;
			Read(j, "debugLog", g_core.debugLog);
			Read(j, "menuKey", g_core.menuKey);
			Read(j, "replaceShaders", g_core.replaceShaders);
			Read(j, "postProcess", g_core.postProcess);
			Read(j, "shaderHotReload", g_core.shaderHotReload);
			Read(j, "precompileShaders", g_core.precompileShaders);
			Read(j, "throttleWaterCubemap", g_core.throttleWaterCubemap);
			Read(j, "perfOverlay", g_core.perfOverlay);
			Read(j, "perfOverlayKey", g_core.perfOverlayKey);
			if (j.contains("classes") && j["classes"].is_object()) {
				// older files saved a class's old default; keep the new default instead:
				// classesVersion < 2: ImageSpace (was unsupported, always false); < 3: Utility (was opt-in)
				std::uint32_t classesVersion = 1;
				Read(j, "classesVersion", classesVersion);
				for (auto& [name, value] : j["classes"].items()) {
					for (int t = 1; t < RE::BSShader::Type::Total; ++t) {
						if ((t == RE::BSShader::Type::ImageSpace && classesVersion < 2) ||
							(t == RE::BSShader::Type::Utility && classesVersion < 3))
							continue;
						if (name == std::to_string(t) && value.is_boolean())
							g_core.classes[t] = value.get<bool>();
					}
				}
			}
			logger::info("settings: loaded {}", path.string());
		} catch (const std::exception& e) {
			logger::error("settings: {} unreadable ({}), using defaults", path.string(), e.what());
			g_raw = nlohmann::json::object();
			g_core = {};
			DefaultClasses();
		}
	}

	void Save()
	{
		g_raw["debugLog"] = g_core.debugLog;
		g_raw["menuKey"] = g_core.menuKey;
		g_raw["replaceShaders"] = g_core.replaceShaders;
		g_raw["postProcess"] = g_core.postProcess;
		g_raw["shaderHotReload"] = g_core.shaderHotReload;
		g_raw["precompileShaders"] = g_core.precompileShaders;
		g_raw["throttleWaterCubemap"] = g_core.throttleWaterCubemap;
		g_raw["perfOverlay"] = g_core.perfOverlay;
		g_raw["perfOverlayKey"] = g_core.perfOverlayKey;
		g_raw["classesVersion"] = 3;
		auto& classes = g_raw["classes"] = nlohmann::json::object();
		for (int t = 1; t < RE::BSShader::Type::Total; ++t)
			classes[std::to_string(t)] = g_core.classes[t];

		const auto path = Path();
		try {
			std::filesystem::create_directories(path.parent_path());
			// write-then-rename so a crash mid-write cannot destroy the previous settings
			const auto tmp = std::filesystem::path(path).concat(".tmp");
			{
				std::ofstream out(tmp, std::ios::trunc);
				out << g_raw.dump(2);
				out.flush();
				if (!out.good())  // disk full / blocked: keep the previous file instead of renaming a truncated one over it
					throw std::runtime_error("write to " + tmp.string() + " failed");
			}
			std::filesystem::rename(tmp, path);
			logger::info("settings: saved {}", path.string());
		} catch (const std::exception& e) {
			logger::error("settings: save to {} failed ({})", path.string(), e.what());
		}
	}
}
