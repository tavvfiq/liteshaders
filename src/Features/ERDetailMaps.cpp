// ER Detail Maps: fine tiling surface detail (stone grit, wood grain, leather pores, fabric weave) up close.
// Base = Bottled Shaders' Detail Maps (src/Features/DetailMaps.cpp + State.cpp Begin/UpdateLightingVariant), the
// working reference: content from the Detail Maps Pack (Data\Shaders\DetailMaps\Sets\*.dds, Rules\*.json), rules
// matched on the draw's diffuse path, and the detail code compiled ONLY into a separate Lighting variant (pixel bit
// ShaderDefines::kLightingDetailMaps = Bottled LightingShaderFlags::DetailMaps). Per draw (SetupGeometry): an eligible
// draw with a rule binds PS t23 (set) + b8 (DetailMapsPerDraw, one dynamic buffer updated on change) and switches to
// the variant; any other draw goes back to the technique's base replica PS. Same eligibility as Bottled (technique
// list, no model-space normals / seams / reflections / decals, distance cull at fade end).
// ER on top: the replica's DETAIL_MAPS hook blends the detail albedo as an ER overlay (LS_ER_DETAIL,
// LiteShaders/ERMaterials.hlsli DetailOverlay) instead of Bottled's multiply; bump / roughness as Bottled.
// The pack is read on the first frame the feature is on.
#include "D3D.h"
#include "Feature.h"
#include "PostProcess.h"
#include "ShaderCache.h"
#include "ShaderDefines.h"
#include "SharedData.h"

#include <directxtk/DDSTextureLoader.h>
#include <imgui.h>

namespace
{
	// ---- DetailMaps/DetailMaps.hlsli cbuffer DetailMapsPerDraw (b8) ----
	struct PerDraw
	{
		float scale;
		float albedo;
		float normal;
		float roughness;
		float fadeEnd;
		float fadeInvRange;
		float transpose;
		float pad;
	};
	static_assert(sizeof(PerDraw) == 32);

	constexpr UINT kTextureSlot = 23;
	constexpr UINT kPerDrawSlot = 8;
	constexpr std::size_t kMaxEntries = 8192;
	constexpr std::int32_t kNoMatch = -1;
	constexpr std::int32_t kExcluded = -2;
	constexpr std::uint32_t kNoSet = std::numeric_limits<std::uint32_t>::max();
	const std::filesystem::path kSetsDir = std::filesystem::path("Data") / "Shaders" / "DetailMaps" / "Sets";
	const std::filesystem::path kRulesDir = std::filesystem::path("Data") / "Shaders" / "DetailMaps" / "Rules";

	// lower case, '/' -> '\' (patterns and paths compare in this form)
	std::string ToLower(std::string_view a_text)
	{
		std::string text(a_text);
		std::ranges::transform(text, text.begin(), [](char c) { return c == '/' ? '\\' : static_cast<char>(std::tolower(static_cast<unsigned char>(c))); });
		return text;
	}

	// textures\... form; PBR sets match like their non-PBR originals
	std::string NormalizePath(const char* a_path)
	{
		std::string path = ToLower(a_path);
		if (path.starts_with("data\\"))
			path.erase(0, 5);
		if (!path.starts_with("textures\\"))
			path.insert(0, "textures\\");
		if (path.starts_with("textures\\pbr\\"))
			path.erase(9, 4);
		return path;
	}

	// '*' = within one folder / name, '**' = across folders, '?' = one character; the whole path must match
	bool WildcardMatch(std::string_view a_text, std::string_view a_pattern)
	{
		while (!a_pattern.empty()) {
			if (a_pattern.starts_with("**")) {
				a_pattern.remove_prefix(2);
				if (a_pattern.empty())
					return true;
				if (a_pattern.front() == '\\' && WildcardMatch(a_text, a_pattern.substr(1)))
					return true;
				for (std::size_t i = 0; i <= a_text.size(); ++i)
					if (WildcardMatch(a_text.substr(i), a_pattern))
						return true;
				return false;
			}
			if (a_pattern.front() == '*') {
				a_pattern.remove_prefix(1);
				for (std::size_t i = 0; i <= a_text.size(); ++i) {
					if (WildcardMatch(a_text.substr(i), a_pattern))
						return true;
					if (i < a_text.size() && a_text[i] == '\\')
						break;
				}
				return false;
			}
			if (a_text.empty() || (a_pattern.front() == '?' ? a_text.front() == '\\' : a_pattern.front() != a_text.front()))
				return false;
			a_pattern.remove_prefix(1);
			a_text.remove_prefix(1);
		}
		return a_text.empty();
	}

	bool MatchesAny(std::string_view a_path, const std::vector<std::string>& a_patterns)
	{
		return std::ranges::any_of(a_patterns, [&](const std::string& p) { return WildcardMatch(a_path, p); });
	}

	std::vector<std::string> ReadPatterns(const nlohmann::json& a_object, const char* a_key)
	{
		std::vector<std::string> patterns;
		const auto it = a_object.find(a_key);
		if (it == a_object.end())
			return patterns;
		if (it->is_string())
			patterns.push_back(ToLower(it->get<std::string>()));
		else if (it->is_array())
			for (const auto& v : *it)
				if (v.is_string() && !v.get<std::string>().empty())
					patterns.push_back(ToLower(v.get<std::string>()));
		return patterns;
	}

	float ReadNumber(const nlohmann::json& a_object, const char* a_key, float a_default, float a_min, float a_max)
	{
		const auto  it = a_object.find(a_key);
		const float v = it != a_object.end() && it->is_number() ? it->get<float>() : a_default;
		return std::isfinite(v) ? std::clamp(v, a_min, a_max) : a_default;
	}

	// Bottled IsDetailDescriptor (forward): techniques that take detail, minus model-space normals, seams, reflections
	bool IsDetailDescriptor(std::uint32_t a_desc)
	{
		constexpr std::uint32_t kModelSpaceNormals = 1u << 2, kLandscapeSeams = 1u << 5, kReflections = 1u << 8, kWorldMap = 1u << 18;
		if (a_desc & (kModelSpaceNormals | kLandscapeSeams | kReflections | kWorldMap | ShaderDefines::kLightingDetailMaps))
			return false;
		switch ((a_desc >> 24) & 0x3F) {
		case 0:   // None
		case 1:   // Envmap
		case 2:   // Glowmap
		case 3:   // Parallax
		case 7:   // ParallaxOcc
		case 11:  // MultilayerParallax
		case 12:  // TreeAnim
		case 14:  // MultiIndexSparkle
			return true;
		default:
			return false;
		}
	}

	std::vector<std::filesystem::path> ListFiles(const std::filesystem::path& a_dir, const wchar_t* a_ext)
	{
		std::vector<std::filesystem::path> files;
		std::error_code ec;
		for (const auto& e : std::filesystem::directory_iterator(a_dir, ec))
			if (e.is_regular_file(ec) && _wcsicmp(e.path().extension().c_str(), a_ext) == 0)
				files.push_back(e.path());
		std::ranges::sort(files);
		return files;
	}
}

class ERDetailMaps final : public Feature
{
public:
	std::string_view Id() const override { return "ERDetailMaps"; }
	std::string_view DisplayName() const override { return "Elden Ring Detail Maps"; }


	struct Settings
	{
		float tiling = 1.0f;
		float albedo = 1.0f;
		float normal = 1.0f;
		float roughness = 1.0f;
		float fadeStart = 400.0f;  // game units
		float fadeEnd = 1200.0f;
	} settings;

	void LoadSettings(const nlohmann::json& a_j) override
	{
		auto& s = settings;
		s.tiling = a_j.value("tiling", s.tiling);
		s.albedo = a_j.value("albedo", s.albedo);
		s.normal = a_j.value("normal", s.normal);
		s.roughness = a_j.value("roughness", s.roughness);
		s.fadeStart = a_j.value("fadeStart", s.fadeStart);
		s.fadeEnd = a_j.value("fadeEnd", s.fadeEnd);
		Sanitize();
	}

	void SaveSettings(nlohmann::json& a_j) const override
	{
		const auto& s = settings;
		a_j["tiling"] = s.tiling;
		a_j["albedo"] = s.albedo;
		a_j["normal"] = s.normal;
		a_j["roughness"] = s.roughness;
		a_j["fadeStart"] = s.fadeStart;
		a_j["fadeEnd"] = s.fadeEnd;
	}

	void Sanitize() override
	{
		auto& s = settings;
		const auto fin = [](float v, float d) { return std::isfinite(v) ? v : d; };
		s.tiling = std::clamp(fin(s.tiling, 1.0f), 0.1f, 8.0f);
		s.albedo = std::clamp(fin(s.albedo, 1.0f), 0.0f, 4.0f);
		s.normal = std::clamp(fin(s.normal, 1.0f), 0.0f, 4.0f);
		s.roughness = std::clamp(fin(s.roughness, 1.0f), 0.0f, 4.0f);
		s.fadeStart = std::clamp(fin(s.fadeStart, 400.0f), 0.0f, 8000.0f);
		s.fadeEnd = std::clamp(fin(s.fadeEnd, 1200.0f), s.fadeStart + 1.0f, 8001.0f);  // fadeInvRange divides by the gap
		bindingValid = false;  // per-draw data depends on the settings
	}

	void DrawSettings() override
	{
		auto& s = settings;
		ImGui::TextWrapped("Fine tiling detail on textures up close, blended like Elden Ring (overlay colour, added bump). Content: "
						   "the Detail Maps Pack (Data\\Shaders\\DetailMaps). Terrain, faces, hair and eyes get none. Detail shaders compile on "
						   "first use, so surfaces gain detail a moment after they appear.");
		if (loaded && (sets.empty() || rules.empty()))
			ImGui::TextColored({ 1.0f, 0.7f, 0.3f, 1.0f }, "No detail sets or rules found: install the Detail Maps Pack.");
		bool changed = false;
		changed |= ImGui::SliderFloat("Tiling", &s.tiling, 0.25f, 4.0f, "%.2f");
		changed |= ImGui::SliderFloat("Colour strength", &s.albedo, 0.0f, 2.0f, "%.2f");
		changed |= ImGui::SliderFloat("Bump strength", &s.normal, 0.0f, 2.0f, "%.2f");
		changed |= ImGui::SliderFloat("Roughness strength", &s.roughness, 0.0f, 2.0f, "%.2f");
		changed |= ImGui::SliderFloat("Fade start (units)", &s.fadeStart, 0.0f, 4000.0f, "%.0f");
		changed |= ImGui::SliderFloat("Fade end (units)", &s.fadeEnd, 0.0f, 4000.0f, "%.0f");
		if (changed)
			Sanitize();
		if (ImGui::Button("Reload rules and sets"))
			reloadPending = true;  // render thread, next frame boundary
		ImGui::Text("Sets %zu | rules %zu | exclusions %zu | detail draws last frame %u", sets.size(), rules.size(), excludes.size(), lastDrawCount);
		for (const auto& e : errors)
			ImGui::TextColored({ 1.0f, 0.4f, 0.4f, 1.0f }, "%s", e.c_str());
	}

	void DrawOverlayStats() override { ImGui::Text("ER detail: %u draws", lastDrawCount); }

	void SetupResources() override { perDraw.Create(D3D::device); }

	void FrameBoundary() override
	{
		if (!enabled)
			return;
		if (!loaded || reloadPending) {  // first frame with the feature on (or the menu button): read the pack
			loaded = true;
			reloadPending = false;
			Reload();
		}
		lastDrawCount = std::exchange(drawCount, 0u);  // Bottled Reset
		bindingValid = false;
		lastDiffuse = nullptr;
	}

	// Hooks.cpp, BeginTechnique -> SetPixelShader (Bottled State::BeginLightingVariants): a_basePS = the replica PS
	// just bound for this Lighting technique (nullptr = vanilla PS or another class: no variants)
	void BeginTechnique(const RE::BSShader* a_shader, ID3D11PixelShader* a_basePS, std::uint32_t a_lookupPixel)
	{
		variant = {};
		if (!enabled || failed || !loaded || !a_basePS || !a_shader || a_shader->shaderType.get() != RE::BSShader::Type::Lighting ||
			!IsDetailDescriptor(a_lookupPixel) || sets.empty() || rules.empty())
			return;
		variant.shader = a_shader;
		variant.base = variant.bound = a_basePS;
		variant.descriptor = a_lookupPixel;
	}

	// Hooks.cpp BSLightingShader::SetupGeometry (Bottled State::UpdateLightingVariant + DetailMaps::BindPass)
	void Bind(RE::BSRenderPass* a_pass)
	{
		if (!variant.shader)
			return;
		ID3D11PixelShader* target = variant.base;
		if (BindPass(a_pass)) {
			if (!variant.detailResolved) {  // async: null until the variant has compiled, then picked up next technique
				variant.detailResolved = true;
				variant.detail = ShaderCache::GetPS(*variant.shader, variant.descriptor | ShaderDefines::kLightingDetailMaps);
			}
			if (variant.detail)
				target = variant.detail;
		}
		if (target != variant.bound) {
			D3D::context->PSSetShader(target, nullptr, 0);
			variant.bound = target;
		}
	}

private:
	struct Set
	{
		std::string                      name;
		ComPtr<ID3D11ShaderResourceView> srv;
	};

	struct Rule
	{
		std::vector<std::string> match, exclude;
		std::uint32_t            set = 0;
		float                    scale = 4.0f, albedo = 1.0f, normal = 1.0f, roughness = 1.0f;
		bool                     transpose = false;
		int                      priority = 0;
		std::size_t              file = 0;
	};

	struct Entry
	{
		RE::BSFixedString name;
		std::int32_t      rule = kNoMatch;
	};

	// Bottled DetailMaps::BindPass: t23 / b8 for a draw that takes detail; false = draw it with the base shader
	bool BindPass(RE::BSRenderPass* a_pass)
	{
		if (!a_pass || !a_pass->geometry || !a_pass->shaderProperty)
			return false;
		if ((SharedData::permutation.ExtraShaderDescriptor & SharedData::kExtraInReflection) != 0)
			return false;
		using F = RE::BSShaderProperty::EShaderPropertyFlag;
		if (a_pass->shaderProperty->flags.any(F::kDecal, F::kDynamicDecal))
			return false;
		const auto& s = settings;
		if (auto* camera = RE::Main::WorldRootCamera()) {
			const auto& bound = a_pass->geometry->worldBound;
			if (std::max(0.0f, bound.center.GetDistance(camera->world.translate) - bound.radius) >= s.fadeEnd)
				return false;
		}
		const std::int32_t index = FindRule(a_pass);
		if (index < 0 || static_cast<std::size_t>(index) >= rules.size())
			return false;
		const auto&   rule = rules[index];
		const PerDraw data{ rule.scale * s.tiling, rule.albedo * s.albedo, rule.normal * s.normal, rule.roughness * s.roughness, s.fadeEnd,
			1.0f / std::max(s.fadeEnd - s.fadeStart, 1.0f), rule.transpose ? 1.0f : 0.0f, 0.0f };
		auto* c = D3D::context;
		if (!bindingValid || std::memcmp(&data, &lastPerDraw, sizeof(PerDraw)) != 0) {
			perDraw.Update(c, data);
			lastPerDraw = data;
		}
		// review ER-12: t23 / b8 can be rebound by other code between detail draws (t23 is also a PhysicalSky slot):
		// compare with what is bound now instead of trusting the per-frame flag (the Get references are dropped at once)
		ID3D11ShaderResourceView* nowView = nullptr;
		ID3D11Buffer*             nowCb = nullptr;
		c->PSGetShaderResources(kTextureSlot, 1, &nowView);
		c->PSGetConstantBuffers(kPerDrawSlot, 1, &nowCb);
		if (nowView)
			nowView->Release();
		if (nowCb)
			nowCb->Release();
		auto* view = sets[rule.set].srv.Get();
		if (nowView != view) {
			c->PSSetShaderResources(kTextureSlot, 1, &view);
			boundView = view;
		}
		if (ID3D11Buffer* cb = perDraw.Get(); nowCb != cb)
			c->PSSetConstantBuffers(kPerDrawSlot, 1, &cb);
		bindingValid = true;
		++drawCount;
		return true;
	}

	void Reload()
	{
		errors.clear();
		LoadSets();
		LoadRules();
		entries.clear();
		lastDiffuse = nullptr;
		bindingValid = false;
		boundView = nullptr;
	}

	void LoadSets()
	{
		sets.clear();
		for (const auto& path : ListFiles(kSetsDir, L".dds")) {
			ComPtr<ID3D11Resource>           res;
			ComPtr<ID3D11ShaderResourceView> srv;
			// linear data (albedo multiplier, normal, roughness shift): never read through an sRGB view
			const HRESULT hr = DirectX::CreateDDSTextureFromFileEx(D3D::device, path.c_str(), 0, D3D11_USAGE_IMMUTABLE, D3D11_BIND_SHADER_RESOURCE, 0, 0,
				DirectX::DDS_LOADER_IGNORE_SRGB, &res, &srv);
			D3D11_RESOURCE_DIMENSION dim{};
			if (SUCCEEDED(hr))
				res->GetType(&dim);
			if (FAILED(hr) || dim != D3D11_RESOURCE_DIMENSION_TEXTURE2D) {
				errors.push_back(std::format("{}: cannot load as a 2D texture ({:#010x})", path.filename().string(), static_cast<std::uint32_t>(hr)));
				continue;
			}
			sets.push_back({ ToLower(path.stem().string()), srv });
		}
		logger::info("[{}] {} detail sets from {}", Id(), sets.size(), kSetsDir.string());
	}

	void LoadRules()
	{
		rules.clear();
		excludes.clear();
		const auto files = ListFiles(kRulesDir, L".json");
		for (std::size_t fileIndex = 0; fileIndex < files.size(); ++fileIndex) {
			const auto     name = files[fileIndex].filename().string();
			nlohmann::json data;
			try {
				std::ifstream stream(files[fileIndex]);
				data = nlohmann::json::parse(stream, nullptr, true, true);  // comments allowed, like Bottled
			} catch (const std::exception& e) {
				errors.push_back(std::format("{}: {}", name, e.what()));
				continue;
			}
			if (!data.is_object()) {
				errors.push_back(std::format("{}: expected a JSON object", name));
				continue;
			}
			for (auto& p : ReadPatterns(data, "exclude"))
				excludes.push_back(std::move(p));
			const auto list = data.find("rules");
			if (list == data.end() || !list->is_array())
				continue;
			for (const auto& item : *list) {
				if (!item.is_object())
					continue;
				Rule r;
				r.file = fileIndex;
				r.match = ReadPatterns(item, "match");
				r.exclude = ReadPatterns(item, "exclude");
				const auto setName = item.contains("set") && item["set"].is_string() ? ToLower(item["set"].get<std::string>()) : std::string();
				const auto set = std::ranges::find(sets, setName, &Set::name);
				if (r.match.empty() || (set == sets.end() && setName != "none")) {
					errors.push_back(std::format("{}: skipped a rule without patterns or with unknown set \"{}\"", name, setName));
					continue;
				}
				r.set = set == sets.end() ? kNoSet : static_cast<std::uint32_t>(std::distance(sets.begin(), set));
				r.scale = ReadNumber(item, "scale", 4.0f, 0.01f, 256.0f);
				r.albedo = ReadNumber(item, "albedo", 1.0f, 0.0f, 4.0f);
				r.normal = ReadNumber(item, "normal", 1.0f, 0.0f, 4.0f);
				r.roughness = ReadNumber(item, "roughness", 1.0f, 0.0f, 4.0f);
				r.transpose = item.contains("transpose") && item["transpose"].is_boolean() && item["transpose"].get<bool>();
				r.priority = static_cast<int>(ReadNumber(item, "priority", 0.0f, -1000.0f, 1000.0f));
				rules.push_back(std::move(r));
			}
		}
		// highest priority first; ties: later file first, then file order
		std::ranges::stable_sort(rules, [](const Rule& a, const Rule& b) { return a.priority != b.priority ? a.priority > b.priority : a.file > b.file; });
		logger::info("[{}] {} rules, {} exclusions from {} files in {}", Id(), rules.size(), excludes.size(), files.size(), kRulesDir.string());
		for (const auto& e : errors)
			logger::warn("[{}] {}", Id(), e);
	}

	std::int32_t MatchRule(const char* a_path) const
	{
		if (!a_path || !*a_path)
			return kNoMatch;
		const auto path = NormalizePath(a_path);
		if (MatchesAny(path, excludes))
			return kExcluded;
		for (std::size_t i = 0; i < rules.size(); ++i)
			if (MatchesAny(path, rules[i].match) && !MatchesAny(path, rules[i].exclude))
				return rules[i].set == kNoSet ? kExcluded : static_cast<std::int32_t>(i);
		return kNoMatch;
	}

	// rule for a draw: no detail in cubemap renders or on decals; cached per diffuse texture
	std::int32_t FindRule(RE::BSRenderPass* a_pass)
	{
		if (!a_pass || !a_pass->shaderProperty || rules.empty())
			return kNoMatch;
		if ((SharedData::permutation.ExtraShaderDescriptor & SharedData::kExtraInReflection) != 0)
			return kNoMatch;
		using F = RE::BSShaderProperty::EShaderPropertyFlag;
		if (a_pass->shaderProperty->flags.any(F::kDecal, F::kDynamicDecal))
			return kNoMatch;
		auto* material = static_cast<RE::BSLightingShaderMaterialBase*>(a_pass->shaderProperty->material);
		auto* diffuse = material ? material->diffuseTexture.get() : nullptr;
		if (!diffuse)
			return kNoMatch;
		if (diffuse == lastDiffuse)
			return lastRule;
		auto it = entries.find(diffuse);
		if (it == entries.end() || it->second.name != diffuse->name) {
			std::int32_t rule = MatchRule(diffuse->name.c_str());
			if (rule == kNoMatch && material->textureSet)
				rule = MatchRule(material->textureSet->GetTexturePath(RE::BSTextureSet::Texture::kDiffuse));
			if (entries.size() >= kMaxEntries)
				entries.clear();
			it = entries.insert_or_assign(diffuse, Entry{ diffuse->name, rule }).first;
		}
		lastDiffuse = diffuse;
		lastRule = it->second.rule;
		return lastRule;
	}

	// the technique being drawn (Bottled State lightingVariant)
	struct Variant
	{
		const RE::BSShader* shader = nullptr;
		ID3D11PixelShader* base = nullptr;    // replica PS of the technique
		ID3D11PixelShader* detail = nullptr;  // DETAIL_MAPS variant (null until compiled)
		ID3D11PixelShader* bound = nullptr;
		std::uint32_t      descriptor = 0;
		bool               detailResolved = false;
	};

	std::vector<Set>                                sets;
	std::vector<Rule>                               rules;
	std::vector<std::string>                        excludes;
	std::vector<std::string>                        errors;
	std::unordered_map<RE::NiSourceTexture*, Entry> entries;
	RE::NiSourceTexture*                            lastDiffuse = nullptr;
	std::int32_t                                    lastRule = kNoMatch;
	PostProcess::ConstantBuffer<PerDraw>            perDraw;
	PerDraw                                         lastPerDraw{};
	ID3D11ShaderResourceView*                       boundView = nullptr;
	bool                                            bindingValid = false;
	Variant                                         variant;
	std::uint32_t                                   drawCount = 0, lastDrawCount = 0;
	bool                                            reloadPending = false;
	bool                                            loaded = false;  // pack read (first enabled frame)
};

static Feature::Registrar<ERDetailMaps> reg;

// Hooks.cpp
void ERDetailMaps_BeginTechnique(const RE::BSShader* a_shader, ID3D11PixelShader* a_basePS, std::uint32_t a_lookupPixel)
{
	Feature::Registrar<ERDetailMaps>::instance.BeginTechnique(a_shader, a_basePS, a_lookupPixel);
}

void ERDetailMaps_Bind(RE::BSRenderPass* a_pass)
{
	Feature::Registrar<ERDetailMaps>::instance.Bind(a_pass);
}
