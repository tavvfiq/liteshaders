// ER local fog volumes (see ERFogVolumes.h, docs/ER_FOG_VOLUMES_DESIGN.md). Clean-room: no Elden Ring code.
#include "Features/ERFogVolumes.h"

#include "D3D.h"
#include "Menu.h"
#include "Features/LinearLighting.h"

#include <imgui.h>

namespace
{
	// ---- GPU record (LiteShaders/ERFog/ERFogInjectCS.hlsl FogVolume), 64 B ----
	struct GpuVolume
	{
		float center[3];
		float shape;  // 0 box, 1 ellipsoid
		float extents[3];
		float density;  // per unit
		float color[3];  // linear albedo tint
		float edge;      // edge falloff (fraction of the shape)
		float cosZ, sinZ, heightFalloff, pad;
	};
	static_assert(sizeof(GpuVolume) == 64);

	struct Volume
	{
		std::string           name;  // "auto: <model>" / "<file>: #i"
		bool                  ellipsoid = true;
		RE::NiPoint3          center, extents;
		float                 rotationZ = 0.0f;  // radians
		float                 density = 1.0f;    // slider units (x unit per Skyrim unit)
		std::array<float, 3>  color{ 1.0f, 1.0f, 1.0f };  // sRGB
		float                 edge = 0.3f;
		float                 heightFalloff = 0.0f;
		RE::ObjectRefHandle   ref;  // auto: the billboard reference
		// JSON location filter (empty = everywhere)
		std::string           worldspace, cell;
		RE::FormID            cellID = 0;
	};

	// auto patterns on the lower-case model path (base-object EditorIDs are not kept at runtime)
	struct Pattern
	{
		const char* token;
		float       density;  // slider units
		float       heightScale;  // z radius = bound radius x this
	};
	constexpr Pattern kPatterns[] = { { "mist", 20.0f, 0.35f }, { "fog", 15.0f, 0.5f } };

	std::vector<Volume>                     g_auto, g_json;
	std::vector<std::pair<std::string, float>> g_active;  // last upload: name, distance (menu)
	std::uint32_t                           g_culled = 0;
	std::unordered_map<std::string, std::uint32_t> g_seenModels;  // logged once
	std::unordered_set<RE::FormID>          g_hidden;              // refs we AppCulled
	ComPtr<ID3D11Buffer>                    g_buffer;
	ComPtr<ID3D11ShaderResourceView>        g_srv;
	std::uint32_t                           g_frame = 0;
	RE::TESObjectCELL*                      g_lastCell = nullptr;
	std::filesystem::file_time_type         g_jsonStamp{};
	std::chrono::steady_clock::time_point   g_lastPoll{};
	bool                                    g_jsonLoaded = false;

	const std::filesystem::path kDir{ "Data/SKSE/Plugins/LiteShaders/FogVolumes" };

	std::string Lower(std::string_view a)
	{
		std::string s(a);
		std::ranges::transform(s, s.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
		return s;
	}

	void SetHidden(RE::TESObjectREFR* a_ref, bool a_hide)
	{
		if (!a_ref)
			return;
		if (auto* root = a_ref->Get3D())
			root->SetAppCulled(a_hide);
		if (a_hide)
			g_hidden.insert(a_ref->GetFormID());
		else
			g_hidden.erase(a_ref->GetFormID());
	}

	void UnhideAll()
	{
		for (const auto id : std::vector<RE::FormID>(g_hidden.begin(), g_hidden.end()))
			SetHidden(RE::TESForm::LookupByID<RE::TESObjectREFR>(id), false);
		g_hidden.clear();
	}

	// ---- auto: placed mist / fog effects around the player ----
	void ScanAuto(const ERFogVolumes::Settings& a_s, float a_radius)
	{
		auto* player = RE::PlayerCharacter::GetSingleton();
		auto* tes = RE::TES::GetSingleton();
		std::unordered_set<RE::FormID> keep;
		g_auto.clear();
		if (player && tes) {
			tes->ForEachReferenceInRange(player, a_radius, [&](RE::TESObjectREFR* a_ref) {
				auto* base = a_ref ? a_ref->GetBaseObject() : nullptr;
				auto* model = base ? base->As<RE::TESModel>() : nullptr;
				const char* path = model ? model->GetModel() : nullptr;
				auto* root = a_ref && path && *path ? a_ref->Get3D() : nullptr;
				if (!root || a_ref->IsDisabled())
					return RE::BSContainer::ForEachResult::kContinue;
				const auto lower = Lower(path);
				if (lower.find("effects\\") == std::string::npos && lower.find("effects/") == std::string::npos)
					return RE::BSContainer::ForEachResult::kContinue;
				for (const auto& p : kPatterns) {
					if (lower.find(p.token) == std::string::npos)
						continue;
					const auto& b = root->worldBound;
					if (!(b.radius > 1.0f))
						break;
					Volume v;
					v.name = "auto: " + lower;
					v.center = b.center;
					v.extents = { b.radius, b.radius, b.radius * p.heightScale };
					v.density = p.density;
					v.edge = 0.5f;
					v.ref = a_ref->GetHandle();
					g_auto.push_back(std::move(v));
					keep.insert(a_ref->GetFormID());
					if (++g_seenModels[lower] == 1)
						logger::info("[ERFogVolumes] auto: model '{}' matched '{}' (density {}, height x{})", lower, p.token, p.density, p.heightScale);
					break;
				}
				return RE::BSContainer::ForEachResult::kContinue;
			});
		}
		// billboards: hide the matched ones (setting), show any we hid that are no longer matched
		for (const auto id : std::vector<RE::FormID>(g_hidden.begin(), g_hidden.end()))
			if (!a_s.hideBillboards || !keep.contains(id))
				SetHidden(RE::TESForm::LookupByID<RE::TESObjectREFR>(id), false);
		if (a_s.hideBillboards)
			for (const auto id : keep)
				if (!g_hidden.contains(id))
					SetHidden(RE::TESForm::LookupByID<RE::TESObjectREFR>(id), true);
	}

	// ---- JSON ----
	std::array<float, 3> Vec3(const nlohmann::json& a_j, const char* a_key, std::array<float, 3> a_def)
	{
		if (auto it = a_j.find(a_key); it != a_j.end() && it->is_array() && it->size() == 3)
			for (int i = 0; i < 3; ++i)
				a_def[i] = (*it)[i].get<float>();
		return a_def;
	}

	void LoadJson()
	{
		g_json.clear();
		std::error_code ec;
		if (!std::filesystem::is_directory(kDir, ec))
			return;
		for (const auto& file : std::filesystem::directory_iterator(kDir, ec)) {
			if (file.path().extension() != ".json")
				continue;
			try {
				std::ifstream in(file.path());
				const auto    doc = nlohmann::json::parse(in, nullptr, true, true);  // comments allowed
				const auto    list = doc.find("volumes");
				if (list == doc.end() || !list->is_array())
					continue;
				int index = 0;
				for (const auto& j : *list) {
					Volume v;
					v.name = std::format("{}: #{}", file.path().filename().string(), index++);
					v.worldspace = j.value("worldspace", "");
					v.cell = j.value("cell", "");
					if (j.contains("cellFormID")) {
						const auto local = static_cast<RE::FormID>(std::stoul(j["cellFormID"].get<std::string>(), nullptr, 0));
						auto*      dh = RE::TESDataHandler::GetSingleton();
						v.cellID = dh ? dh->LookupFormID(local, j.value("plugin", "Skyrim.esm")) : 0;
						if (!v.cellID)
							logger::warn("[ERFogVolumes] {}: cellFormID {:X} not found in {}", v.name, local, j.value("plugin", "Skyrim.esm"));
					}
					v.ellipsoid = j.value("shape", "sphere") != "box";
					const auto c = Vec3(j, "center", { 0, 0, 0 });
					v.center = { c[0], c[1], c[2] };
					if (j.contains("radius")) {
						const float r = j["radius"].get<float>();
						v.extents = { r, r, r };
					} else {
						const auto e = Vec3(j, "extents", { 512, 512, 256 });
						v.extents = { e[0], e[1], e[2] };
					}
					v.rotationZ = j.value("rotationZ", 0.0f) * std::numbers::pi_v<float> / 180.0f;
					v.density = j.value("density", 10.0f);
					v.color = Vec3(j, "color", { 1, 1, 1 });
					v.edge = std::clamp(j.value("edgeFalloff", 0.3f), 0.001f, 1.0f);
					v.heightFalloff = std::max(j.value("heightFalloff", 0.0f), 0.0f);
					g_json.push_back(std::move(v));
				}
			} catch (const std::exception& e) {
				logger::warn("[ERFogVolumes] {}: {}", file.path().filename().string(), e.what());
			}
		}
		logger::info("[ERFogVolumes] JSON: {} volumes from {}", g_json.size(), kDir.string());
	}

	std::filesystem::file_time_type Stamp()
	{
		std::filesystem::file_time_type newest{};
		std::error_code ec;
		if (std::filesystem::is_directory(kDir, ec))
			for (const auto& f : std::filesystem::directory_iterator(kDir, ec))
				newest = std::max(newest, f.last_write_time(ec));
		return newest;
	}

	bool Here(const Volume& a_v)
	{
		if (a_v.worldspace.empty() && a_v.cell.empty() && !a_v.cellID)
			return true;
		auto* player = RE::PlayerCharacter::GetSingleton();
		auto* cell = player ? player->GetParentCell() : nullptr;
		if (a_v.cellID)
			return cell && cell->GetFormID() == a_v.cellID;
		if (!a_v.cell.empty()) {
			const char* id = cell ? cell->GetFormEditorID() : nullptr;
			return id && _stricmp(id, a_v.cell.c_str()) == 0;
		}
		auto*       ws = player ? player->GetWorldspace() : nullptr;
		const char* id = ws ? ws->GetFormEditorID() : nullptr;
		return id && _stricmp(id, a_v.worldspace.c_str()) == 0;
	}
}

namespace ERFogVolumes
{
	void Load(const nlohmann::json& a_j, Settings& a_s)
	{
		if (auto it = a_j.find("volumes"); it != a_j.end() && it->is_object()) {
			a_s.enabled = it->value("enabled", a_s.enabled);
			a_s.autoDetect = it->value("autoDetect", a_s.autoDetect);
			a_s.hideBillboards = it->value("hideBillboards", a_s.hideBillboards);
			a_s.densityScale = it->value("densityScale", a_s.densityScale);
		}
	}

	void Save(nlohmann::json& a_j, const Settings& a_s)
	{
		a_j["volumes"] = { { "enabled", a_s.enabled }, { "autoDetect", a_s.autoDetect }, { "hideBillboards", a_s.hideBillboards }, { "densityScale", a_s.densityScale } };
	}

	void Sanitize(Settings& a_s)
	{
		a_s.densityScale = std::isfinite(a_s.densityScale) ? std::clamp(a_s.densityScale, 0.0f, 10.0f) : 1.0f;
	}

	void FrameBoundary(const Settings& a_s, bool a_fogOn, float a_maxDistance)
	{
		if (!a_fogOn || !a_s.enabled) {
			if (!g_hidden.empty())
				UnhideAll();
			g_auto.clear();
			return;
		}
		if (!g_jsonLoaded || (Menu::IsOpen() && std::chrono::steady_clock::now() - g_lastPoll > std::chrono::seconds(1))) {
			g_lastPoll = std::chrono::steady_clock::now();
			if (const auto stamp = Stamp(); !g_jsonLoaded || stamp != g_jsonStamp) {
				g_jsonStamp = stamp;
				g_jsonLoaded = true;
				LoadJson();
			}
		}
		auto* player = RE::PlayerCharacter::GetSingleton();
		auto* cell = player ? player->GetParentCell() : nullptr;
		if (a_s.autoDetect && (++g_frame % 60 == 0 || cell != g_lastCell))
			ScanAuto(a_s, a_maxDistance);
		else if (!a_s.autoDetect && !g_auto.empty()) {
			g_auto.clear();
			UnhideAll();
		}
		g_lastCell = cell;
	}

	std::uint32_t Upload(const Settings& a_s, float a_maxDistance, float a_densityUnit)
	{
		g_active.clear();
		g_culled = 0;
		auto* cam = RE::Main::WorldRootCamera();
		if (!a_s.enabled || !cam)
			return 0;
		const RE::NiPoint3 eye = cam->world.translate;
		const RE::NiPoint3 fwd{ cam->world.rotate.entry[0][0], cam->world.rotate.entry[1][0], cam->world.rotate.entry[2][0] };
		struct Candidate
		{
			const Volume* v;
			float         dist;
		};
		std::vector<Candidate> list;
		auto consider = [&](const Volume& v) {
			const float radius = std::max({ v.extents.x, v.extents.y, v.extents.z });
			const auto  d = v.center - eye;
			const float dist = d.Length() - radius;
			if (dist > a_maxDistance || d.Dot(fwd) < -radius) {  // beyond the froxel volume, or wholly behind the camera
				++g_culled;
				return;
			}
			list.push_back({ &v, std::max(dist, 0.0f) });
		};
		for (const auto& v : g_auto)
			consider(v);
		for (const auto& v : g_json)
			if (Here(v))
				consider(v);
		std::ranges::sort(list, {}, &Candidate::dist);
		if (list.size() > kMaxVolumes) {
			g_culled += static_cast<std::uint32_t>(list.size() - kMaxVolumes);
			list.resize(kMaxVolumes);
		}
		if (list.empty())
			return 0;

		if (!g_buffer) {
			D3D11_BUFFER_DESC desc{ sizeof(GpuVolume) * kMaxVolumes, D3D11_USAGE_DYNAMIC, D3D11_BIND_SHADER_RESOURCE, D3D11_CPU_ACCESS_WRITE,
				D3D11_RESOURCE_MISC_BUFFER_STRUCTURED, sizeof(GpuVolume) };
			if (FAILED(D3D::device->CreateBuffer(&desc, nullptr, &g_buffer)) || FAILED(D3D::device->CreateShaderResourceView(g_buffer.Get(), nullptr, &g_srv))) {
				g_buffer.Reset();
				logger::error("[ERFogVolumes] structured buffer creation failed; volumes off");
				return 0;
			}
		}
		D3D11_MAPPED_SUBRESOURCE mapped{};
		if (FAILED(D3D::context->Map(g_buffer.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped)))
			return 0;
		auto* out = static_cast<GpuVolume*>(mapped.pData);
		for (std::size_t i = 0; i < list.size(); ++i) {
			const auto& v = *list[i].v;
			const auto  linear = LinearLighting::ToWorking(RE::NiColor{ v.color[0], v.color[1], v.color[2] });
			out[i] = { { v.center.x, v.center.y, v.center.z }, v.ellipsoid ? 1.0f : 0.0f, { std::max(v.extents.x, 1.0f), std::max(v.extents.y, 1.0f), std::max(v.extents.z, 1.0f) },
				v.density * a_s.densityScale * a_densityUnit, { linear.red, linear.green, linear.blue }, std::max(v.edge, 0.001f), std::cos(v.rotationZ),
				std::sin(v.rotationZ), v.heightFalloff, 0.0f };
			g_active.emplace_back(v.name, list[i].dist);
		}
		D3D::context->Unmap(g_buffer.Get(), 0);
		return static_cast<std::uint32_t>(list.size());
	}

	ID3D11ShaderResourceView* SRV() { return g_srv.Get(); }

	void DrawSettings(Settings& a_s, bool a_fogRunning)
	{
		ImGui::SeparatorText("Local fog volumes");
		if (!a_fogRunning)
			ImGui::TextDisabled("Only while ER Volumetric Fog runs (it is not running now).");
		ImGui::Checkbox("Fog volumes", &a_s.enabled);
		ImGui::Checkbox("Auto: placed mist / fog effects", &a_s.autoDetect);
		if (ImGui::IsItemHovered())
			ImGui::SetTooltip("Placed references whose model is under meshes\\effects\\ with 'mist' or 'fog' in the name\nget a fog volume from their bounds. Matches are listed in the log.");
		ImGui::Checkbox("Hide the matched mist billboards", &a_s.hideBillboards);
		ImGui::SliderFloat("Volume density scale", &a_s.densityScale, 0.0f, 10.0f, "%.2f");
		ImGui::Text("JSON: %zu volumes from Data\\SKSE\\Plugins\\LiteShaders\\FogVolumes (re-read while this menu is open)", g_json.size());
		ImGui::Text("Active %zu, culled %u (max %u per frame, nearest first)", g_active.size(), g_culled, kMaxVolumes);
		if (!g_active.empty() && ImGui::TreeNode("Active volumes")) {
			for (const auto& [name, dist] : g_active)
				ImGui::Text("%6.0f  %s", dist, name.c_str());
			ImGui::TreePop();
		}
	}

	void DrawOverlay()
	{
		ImGui::Text("  fog volumes: %zu active, %u culled (auto %zu, JSON %zu)", g_active.size(), g_culled, g_auto.size(), g_json.size());
	}

	void Release()
	{
		UnhideAll();
		g_auto.clear();
		g_active.clear();
	}
}
