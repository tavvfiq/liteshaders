// Snow Cover: seasonal / altitude / weather snow on terrain, objects, trees and grass, with fire melt.
// Base = Bottled Shaders' Snow Cover (src/Features/SnowCover.cpp/.h), the working reference. The replica HLSL already
// carries its shader path (SNOW_COVER in Lighting / RunGrass / DistantTree, SnowCover/SnowCover.hlsli); this file
// supplies what the Bottled C++ supplies:
//   - per worldspace config Data\Shaders\SnowCover\<worldspace EditorID>.json (no config = no snow there), read when
//     the worldspace changes, editable and savable from the menu: nothing world-specific is compiled in;
//   - its textures (snow / alt albedo, _n, _rmaos, altitude map) at PS t38-t44 (SharedData::SetSnowCoverViews);
//   - per frame: snowing time from the weather's snow / rain flags and the game clock, snowfall density, the seasonal
//     snow-line altitude, fire-melt spheres from placed fires near the player -> b6 FeatureData snowCoverSettings
//     (offset 1984, 336 bytes);
//   - per draw (BSLightingShader::SetupGeometry): ExtraFlags NoSnow (animated / movable objects, blacklist),
//     NoFoliageTint (harvestable flora), SnowRooftop (architecture / dungeon statics), SnowLODTree (object-LOD trees);
//   - define SNOW_COVER, and Bottled's glint-bit lookup strip for True PBR (ShaderDefines.cpp LightingLookup).
// Not ported (Bottled-only): Survival Mode cold integration (needs ccqdrsse001-survivalmode.esl), the CPU snow map
// that feeds it and Bottled's "lite" snow-free variant pick (IsSnowFree, a perf shortcut on its deferred path).
#include "D3D.h"
#include "Feature.h"
#include "ShaderDefines.h"
#include "SharedData.h"

#include <directxtk/DDSTextureLoader.h>
#include <imgui.h>
#include <wrl/client.h>

namespace
{
	using Microsoft::WRL::ComPtr;

	// Bottled SnowCover.h defaults
	constexpr float         kDefaultFoliageEffectOffset = -2048.0f;
	constexpr float         kDefaultUVScale = 0.5f;
	constexpr float         kDefaultPeakMainAngle = 0.45f;
	constexpr float         kDefaultPeakAltAngle = 0.9f;
	constexpr float         kDefaultMinAngle = 0.3f;
	constexpr float         kDefaultMaxAngle = 0.9f;
	constexpr float         kDefaultMainSpec = 0.02f;
	constexpr float         kDefaultAltSpec = 0.02f;
	constexpr float         kDefaultMapZscale = 75000.0f;
	constexpr float         kDefaultGlint[4] = { 1.2f, 33.0f, 0.15f, 2.0f };
	constexpr float         kDefaultBlendSmoothness = 5000.0f;
	constexpr float         kDefaultWeatherFadeStart = 60000.0f;
	constexpr float         kDefaultWeatherFadeEnd = 150000.0f;
	constexpr float         kDefaultObjectFadeStart = 6144.0f;
	constexpr float         kDefaultObjectFadeEnd = 9192.0f;
	constexpr float         kDefaultObjectFadeAmount = 0.5f;
	constexpr float         kDefaultMapMin[2] = { -233472.0f, 208896.0f };
	constexpr float         kDefaultMapMax[2] = { 253952.0f, -176128.0f };
	constexpr float         kDefaultSummerHeightOffset = 20000.0f;
	constexpr float         kDefaultWinterHeightOffset = -20000.0f;
	constexpr std::uint32_t kDefaultPeakSummerMonth = 6;
	constexpr std::uint32_t kDefaultPeakWinterMonth = 0;
	constexpr std::uint32_t kMaxFireMeltSources = 8;
	constexpr std::uint32_t kMaxTrackedFires = 64;
	constexpr std::uint32_t kMaxFireBaseClassificationsPerScan = 512;
	constexpr float         kFireMeltMaxDistance = 16384.0f;
	constexpr float         kFireMeltDistanceFade = 2048.0f;
	constexpr float         kFireMeltSlotFade = 512.0f;
	constexpr float         kFireMeltMinRadius = 16.0f;
	constexpr float         kFireMeltMaxRadius = 512.0f;
	constexpr float         kFireMeltClusterDistance = 256.0f;
	constexpr float         kFireMeltMaxRefOffset = 4096.0f;
	constexpr float         kFireMeltScanInterval = 0.25f;
	constexpr std::uint32_t kFireMeltGraceScans = 3;
	constexpr float         kFireMeltFadeTime = 1.0f;
	constexpr std::uint32_t kFireMeltFootprintSamples = 32;
	constexpr float         kFireMeltFootprintSmoothing = 0.5f;
	constexpr float         kDefaultRooftopSnow = 3000.0f;
	constexpr float         kDefaultRooftopHeight = 192.0f;
	constexpr float         kDefaultRooftopExposure = 0.7f;
	constexpr float         kMaxRooftopSnow = 20000.0f;

	constexpr std::size_t kSnowOffset = 1984;  // Common/SharedData.hlsli FeatureData.snowCoverSettings

	// Permutation ExtraFlags (Common/Permutation.hlsli, Bottled State::ExtraShaderDescriptors)
	constexpr std::uint32_t kNoSnow = 1u << 8, kNoFoliageTint = 1u << 9, kSnowRooftop = 1u << 13, kSnowLODTree = 1u << 14;

	const std::filesystem::path kDir = std::filesystem::path("Data") / "Shaders" / "SnowCover";

	// Bottled SnowCover::UserSettings (32 B, GPU order)
	struct UserSettings
	{
		std::uint32_t EnableExpensiveFoliage = 1;
		float         SnowHeightOffset = 0.0f;
		std::uint32_t AffectHavok = 0;
		std::uint32_t AffectFloraTint = 0;

		float         RooftopSnow = kDefaultRooftopSnow;
		float         RooftopHeight = kDefaultRooftopHeight;
		float         RooftopExposure = kDefaultRooftopExposure;
		std::uint32_t pad = 0;
	};
	static_assert(sizeof(UserSettings) == 32);
	NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(UserSettings, EnableExpensiveFoliage, AffectHavok, AffectFloraTint, SnowHeightOffset, RooftopSnow,
		RooftopHeight, RooftopExposure)

	// Bottled SnowCover::WorldSettings (144 B, GPU order): one worldspace config
	struct WorldSettings
	{
		std::uint32_t EnableSnowCover = 0;
		std::uint32_t AffectGrassTint = 1;
		std::uint32_t AffectTreeTint = 1;
		float         FoliageHeightOffset = kDefaultFoliageEffectOffset;

		float UVScale = kDefaultUVScale;
		float PeakMainAngle = kDefaultPeakMainAngle;
		float PeakAltAngle = kDefaultPeakAltAngle;
		float MinAngle = kDefaultMinAngle;

		float MaxAngle = kDefaultMaxAngle;
		float MainSpec = kDefaultMainSpec;
		float AltSpec = kDefaultAltSpec;
		float mapZscale = kDefaultMapZscale;

		float mapScale[2]{};
		float mapOffset[2]{};

		float ScreenSpaceScale = kDefaultGlint[0];
		float LogMicrofacetDensity = kDefaultGlint[1];
		float MicrofacetRoughness = kDefaultGlint[2];
		float DensityRandomization = kDefaultGlint[3];

		float MainTint[4]{ 1.0f, 1.0f, 1.0f, 1.0f };
		float AltTint[4]{ 1.0f, 1.0f, 1.0f, 1.0f };

		float BlendSmoothness = kDefaultBlendSmoothness;
		float WeatherFadeStart = kDefaultWeatherFadeStart;
		float WeatherFadeEnd = kDefaultWeatherFadeEnd;
		float ObjectFadeStart = kDefaultObjectFadeStart;

		float         ObjectFadeEnd = kDefaultObjectFadeEnd;
		float         ObjectFadeAmount = kDefaultObjectFadeAmount;
		std::uint32_t pad[2]{};
	};
	static_assert(sizeof(WorldSettings) == 144);

	struct FireMeltData
	{
		std::uint32_t Count = 0;
		float         Strength = 0.0f;
		float         RadiusScale = 1.0f;
		std::uint32_t pad = 0;
		float         Spheres[kMaxFireMeltSources][4]{};
	};
	static_assert(sizeof(FireMeltData) == 16 + 16 * kMaxFireMeltSources);

	// Bottled SnowCover::PerFrame = SharedData.hlsli SnowCoverSettings (336 B)
	struct PerFrame
	{
		float         Month = 0.0f;
		float         TimeSnowing = 0.0f;
		float         SnowingDensity = 0.0f;
		float         SeasonalAltitude = 0.0f;
		UserSettings  settings;
		WorldSettings wsettings;
		FireMeltData  fireMelt;
	};
	static_assert(offsetof(PerFrame, wsettings) == 48 && offsetof(PerFrame, fireMelt) == 192 && sizeof(PerFrame) == 336);

	struct FireMeltSettings
	{
		bool  Enabled = true;
		float RadiusScale = 4.0f;
		float Strength = 1.0f;
	};

	// Bottled FormIdParser::fnv_hash / parseTriNameFile: node names, one per line, # comments
	std::uint64_t FnvHash(const char* a_key)
	{
		std::uint64_t h = 14695981039346656037ull;
		for (; *a_key; ++a_key)
			h = (h ^ static_cast<std::uint64_t>(*a_key)) * 1099511628211ull;
		return h;
	}

	std::unordered_set<std::uint64_t> ParseTriNameFile(const std::filesystem::path& a_path)
	{
		std::unordered_set<std::uint64_t> out;
		std::ifstream                     file(a_path);
		if (!file.is_open())
			return out;
		std::string line;
		while (std::getline(file, line)) {
			if (const auto hash = line.find('#'); hash != std::string::npos)
				line.resize(hash);
			const auto first = line.find_first_not_of(" \t\r\n");
			if (first == std::string::npos)
				continue;
			const auto last = line.find_last_not_of(" \t\r\n");
			out.insert(FnvHash(line.substr(first, last - first + 1).c_str()));
		}
		return out;
	}

	// Bottled IsObjectLODTree: object-LOD tree meshes (no reference, two-sided "obj"/"objHD"/... or treepassthru)
	bool IsObjectLODTree(const char* a_name, const RE::BSShaderProperty* a_property)
	{
		if (!a_name)
			return false;
		if (_strnicmp(a_name, "treepassthru", 12) == 0)
			return true;
		if (!a_property || !a_property->flags.any(RE::BSShaderProperty::EShaderPropertyFlag::kTwoSided))
			return false;
		std::string_view           name(a_name);
		constexpr std::string_view largeRef = "-LargeRef";
		if (name.size() > largeRef.size() && _strnicmp(name.data() + name.size() - largeRef.size(), largeRef.data(), largeRef.size()) == 0)
			name.remove_suffix(largeRef.size());
		for (const std::string_view category : { std::string_view("obj"), std::string_view("objHD"), std::string_view("objpassthru") }) {
			if (name.size() == category.size() && _strnicmp(name.data(), category.data(), name.size()) == 0)
				return true;
		}
		return false;
	}

	// Bottled GetWorldspace: the interior cell's or the worldspace's EditorID ("none" without one)
	std::string CurrentWorldspace()
	{
		const char* id = nullptr;
		if (auto* tes = RE::TES::GetSingleton()) {
			if (tes->interiorCell)
				id = tes->interiorCell->GetFormEditorID();
			else if (auto* world = tes->GetRuntimeData2().worldSpace)
				id = world->GetFormEditorID();
		}
		return (id && *id) ? std::string(id) : std::string("none");
	}

	bool MenuOpen(std::string_view a_menu)
	{
		auto* ui = RE::UI::GetSingleton();
		return ui && ui->IsMenuOpen(a_menu);
	}

	void Tooltip(const char* a_text)
	{
		if (ImGui::IsItemHovered())
			ImGui::SetTooltip("%s", a_text);
	}
}

class SnowCover final : public Feature
{
public:
	// Heat Haze (HeatHaze.cpp) reuses the fire finder, as Bottled HeatHaze::ScanFires calls SnowCover's statics
	friend bool SnowCover_IsWorldFireSource(RE::TESBoundObject*);
	friend void SnowCover_CollectFireGeometry(RE::NiAVObject*, std::vector<RE::NiBound>&, bool&);

	std::string_view Id() const override { return "SnowCover"; }
	std::string_view DisplayName() const override { return "Snow Cover"; }

	void LoadSettings(const nlohmann::json& a_j) override
	{
		settings = a_j.value("settings", UserSettings{});
		const FireMeltSettings defaults{};
		fireMelt.Enabled = a_j.value("FireMeltEnabled", defaults.Enabled);
		fireMelt.RadiusScale = a_j.value("FireMeltRadiusScale", defaults.RadiusScale);
		fireMelt.Strength = a_j.value("FireMeltStrength", defaults.Strength);
		Sanitize();
	}

	void SaveSettings(nlohmann::json& a_j) const override
	{
		a_j["settings"] = settings;
		a_j["FireMeltEnabled"] = fireMelt.Enabled;
		a_j["FireMeltRadiusScale"] = fireMelt.RadiusScale;
		a_j["FireMeltStrength"] = fireMelt.Strength;
	}

	// Bottled LoadSettings clamps
	void Sanitize() override
	{
		const auto fit = [](float& a_value, float a_default, float a_min, float a_max) {
			a_value = std::clamp(std::isfinite(a_value) ? a_value : a_default, a_min, a_max);
		};
		fit(settings.RooftopSnow, kDefaultRooftopSnow, 0.0f, kMaxRooftopSnow);
		fit(settings.RooftopHeight, kDefaultRooftopHeight, 32.0f, 1024.0f);
		fit(settings.RooftopExposure, kDefaultRooftopExposure, 0.0f, 0.95f);
		fit(settings.SnowHeightOffset, 0.0f, -60000.0f, 60000.0f);
		fit(fireMelt.RadiusScale, 4.0f, 1.0f, 16.0f);
		fit(fireMelt.Strength, 1.0f, 0.0f, 1.0f);
	}

	void ShaderDefines(std::vector<std::pair<std::string, std::string>>& a_out) const override { a_out.emplace_back("SNOW_COVER", ""); }

	void DrawOverlayStats() override { ImGui::Text("Snow: %s, snowing %.2f", world.EnableSnowCover ? lastWorldspace.c_str() : "no config", perFrame.TimeSnowing); }

	// Bottled DrawSettings (Survival Mode part left out)
	void DrawSettings() override
	{
		bool b = settings.EnableExpensiveFoliage != 0;
		if (ImGui::Checkbox("Enable nicer foliage", &b))
			settings.EnableExpensiveFoliage = b;
		Tooltip("Uses one more texture sample to put snow on edges of tree LODs and grass.");
		b = settings.AffectHavok != 0;
		if (ImGui::Checkbox("Snow on mobile objects", &b))
			settings.AffectHavok = b;
		Tooltip("Movable clutter (Havok rigidbodies) such as barrels and dropped items receives snow. It is projected from world space,\n"
				"so it drifts across a tumbling object. Actors are never affected.");
		b = settings.AffectFloraTint != 0;
		if (ImGui::Checkbox("Tint harvestable plants", &b))
			settings.AffectFloraTint = b;
		Tooltip("Lets the seasonal tree tint recolour harvestable flora. Their petals are not green, so the autumn shift sends them to\n"
				"the wrong colour. Off by default; snow still settles on them.");
		ImGui::SliderFloat("Snow offset", &settings.SnowHeightOffset, -20000.0f, 20000.0f);
		Tooltip("Moves the altitude snow appears at. For testing.");
		ImGui::SliderFloat("Rooftop snow", &settings.RooftopSnow, 0.0f, kMaxRooftopSnow, "%.0f", ImGuiSliderFlags_AlwaysClamp);
		Tooltip("High, sky-exposed parts of buildings collect snow as if they were this many units higher (uses Skylighting). 0 disables it.");
		ImGui::BeginDisabled(settings.RooftopSnow <= 0.0f);
		ImGui::SliderFloat("Rooftop height", &settings.RooftopHeight, 32.0f, 1024.0f, "%.0f", ImGuiSliderFlags_AlwaysClamp);
		Tooltip("Height above the base of a building where the extra snow is fully applied. Keeps it off streets, steps and porches.");
		ImGui::SliderFloat("Rooftop sky exposure", &settings.RooftopExposure, 0.0f, 0.95f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
		Tooltip("How open to the sky a surface must be before it gets extra snow.");
		ImGui::EndDisabled();
		ImGui::Checkbox("Melt snow near fire", &fireMelt.Enabled);
		Tooltip("Clears snow around placed fires (campfires, braziers, hearths). Spells, projectiles and impacts are ignored.");
		if (fireMelt.Enabled) {
			ImGui::SliderFloat("Fire melt radius", &fireMelt.RadiusScale, 1.0f, 16.0f, "%.1fx");
			ImGui::SliderFloat("Fire melt strength", &fireMelt.Strength, 0.0f, 1.0f, "%.2f");
			ImGui::Text("Tracked fires: %u", static_cast<std::uint32_t>(trackedFires.size()));
		}
		ImGui::Separator();
		ImGui::TextWrapped("Each config applies to one worldspace or interior cell: Data\\Shaders\\SnowCover\\<EditorID>.json. Saved configs "
						   "are applied when you enter the worldspace.");

		if (ImGui::TreeNodeEx("Worldspace config", ImGuiTreeNodeFlags_DefaultOpen)) {
			ImGui::Text("Current worldspace/cell: %s", lastWorldspace.c_str());
			ImGui::TextWrapped("Config status: %s", status.c_str());
			if (ImGui::Button("Reload"))
				lastWorldspace.clear();
			Tooltip("Reloads the config for the current worldspace from file. Needed for new texture paths.");
			ImGui::SameLine();
			if (ImGui::Button("Save"))
				SaveConfig();
			Tooltip("Saves the current config to Data\\Shaders\\SnowCover\\<worldspace>.json (MO2: overwrite).");
			ImGui::SameLine();
			if (ImGui::Button("Defaults")) {
				const auto on = world.EnableSnowCover;
				ResetWorldConfig();
				world.EnableSnowCover = on;
			}
			ImGui::Separator();
			b = world.EnableSnowCover != 0;
			if (ImGui::Checkbox("Enable snow cover here", &b))
				world.EnableSnowCover = b;
			Tooltip("Set automatically when a config is found.");
			if (world.EnableSnowCover)
				DrawWorldSettings();
			ImGui::TreePop();
		}
		if (ImGui::TreeNodeEx("Debug info")) {
			ImGui::Text("Month: %.3f", perFrame.Month);
			ImGui::Text("TimeSnowing: %.3f", perFrame.TimeSnowing);
			ImGui::Text("SnowingDensity: %.3f", perFrame.SnowingDensity);
			ImGui::Text("SeasonalAltitude: %.0f", perFrame.SeasonalAltitude);
			ImGui::TreePop();
		}
		Sanitize();
	}

	// Bottled GetCommonBufferData, once per frame
	void FrameBoundary() override
	{
		if (!enabled) {
			if (pushed) {  // switched off: drop the world, zero the GPU struct, unbind the textures
				lastWorldspace.clear();
				ResetWorldConfig();
				ReleaseTextures();
				const PerFrame zero{};
				SharedData::SetFeatureData(kSnowOffset, &zero, sizeof(zero));
				trackedFires.clear();
				pushed = false;
			}
			return;
		}
		Reload();

		bool snowing = false, raining = false;
		snowingDensity = 0.0f;
		if (world.EnableSnowCover) {
			if (auto* sky = RE::Sky::GetSingleton(); sky && sky->currentWeather) {
				auto* weather = sky->currentWeather;
				if (auto* precip = weather->precipitationData) {
					const float density = precip->GetSettingValue(RE::BGSShaderParticleGeometryData::DataID::kParticleDensity).f;
					const float gravity = precip->GetSettingValue(RE::BGSShaderParticleGeometryData::DataID::kGravityVelocity).f;
					snowingDensity = density * gravity;
				}
				if (weather->data.flags.any(RE::TESWeather::WeatherDataFlag::kSnow))
					snowing = true;
				else if (weather->data.flags.any(RE::TESWeather::WeatherDataFlag::kRainy))
					raining = true;
			}
		}
		if (auto* calendar = RE::Calendar::GetSingleton()) {
			const float h = calendar->GetHour();
			if (!hourValid) {
				lastHour = h;
				hourValid = true;
			}
			const float diff = h < lastHour ? h + 24.0f - lastHour : h - lastHour;
			if (snowing)
				timeSnowing += diff * snowingSpeed;
			else if (raining)
				timeSnowing -= 2.0f * diff * meltingSpeed;
			else if (timeSnowing > 0.0f)
				timeSnowing = std::max(timeSnowing - diff * meltingSpeed, 0.0f);
			else if (timeSnowing < 0.0f)
				timeSnowing = std::min(timeSnowing + diff * meltingSpeed, 0.0f);
			timeSnowing = std::clamp(timeSnowing, -2.0f, 2.0f);
			lastHour = h;
			perFrame.Month = MonthNow(*calendar);
		}
		perFrame.SnowingDensity = snowingDensity;
		perFrame.TimeSnowing = timeSnowing;
		perFrame.SeasonalAltitude = SeasonalAltitude();
		perFrame.settings = settings;
		perFrame.wsettings = world;
		UpdateFireMelt();

		if (snowing != wasSnowing)
			logger::info("[{}] snowfall {} in {} (density {:.0f})", Id(), snowing ? "started" : "stopped", lastWorldspace, snowingDensity);
		wasSnowing = snowing;
		SharedData::SetFeatureData(kSnowOffset, &perFrame, sizeof(perFrame));
		pushed = true;
	}

	// Hooks.cpp BSLightingShader::SetupGeometry (Bottled Hooks::BSLightingShader_SetupGeometry + BSLightingShader_Setup)
	void Bind(RE::BSRenderPass* a_pass)
	{
		auto& extra = SharedData::permutation.ExtraShaderDescriptor;
		if (!enabled || failed || !world.EnableSnowCover || !a_pass || !a_pass->geometry) {
			extra &= ~(kNoSnow | kNoFoliageTint | kSnowRooftop | kSnowLODTree);  // review TERR-9: no stale bits from the last draw
			return;
		}
		auto*       userData = a_pass->geometry->GetUserData();
		const char* name = a_pass->geometry->name.c_str();
		// hash once per pass; c_str() can be null
		const std::uint64_t              nameHash = (name && *name) ? FnvHash(name) : 0;
		static const RE::BSFixedString   bsxKey{ "BSX" };
		const auto*                      bsxFlags = a_pass->geometry->GetExtraData<RE::BSXFlags>(bsxKey);
		const bool                       hasAnimation = bsxFlags && (bsxFlags->value & 2) != 0;
		auto*                            baseObject = userData ? userData->GetObjectReference() : nullptr;
		int                              canBeMoved = -1;
		const auto                       movable = [&]() {
            if (canBeMoved < 0)
                canBeMoved = userData->CanBeMoved() ? 1 : 0;
            return canBeMoved == 1;
		};
		if ((hasAnimation || (userData && ((baseObject && baseObject->IsBoundAnimObject()) || movable()))) && !(nameHash && whitelist.contains(nameHash))) {
			if (settings.AffectHavok && userData && userData->GetFormType() != RE::FormType::ActorCharacter && movable())
				extra &= ~kNoSnow;
			else
				extra |= kNoSnow;
		} else if (nameHash && blacklist.contains(nameHash)) {
			extra |= kNoSnow;
		} else {
			extra &= ~kNoSnow;
		}

		if (!settings.AffectFloraTint && IsHarvestableFlora(userData))
			extra |= kNoFoliageTint;
		else
			extra &= ~kNoFoliageTint;

		if (settings.RooftopSnow > 0.0f && IsBuilding(userData))
			extra |= kSnowRooftop;
		else
			extra &= ~kSnowRooftop;

		if (!userData && IsObjectLODTree(name, a_pass->shaderProperty))
			extra |= kSnowLODTree;
		else
			extra &= ~kSnowLODTree;
	}

private:
	void DrawWorldSettings()
	{
		bool b = world.AffectGrassTint != 0;
		if (ImGui::Checkbox("Affect grass tint", &b))
			world.AffectGrassTint = b;
		Tooltip("Should grass turn yellow?");
		b = world.AffectTreeTint != 0;
		if (ImGui::Checkbox("Affect tree tint", &b))
			world.AffectTreeTint = b;
		Tooltip("Should trees turn yellow?");
		ImGui::SliderFloat("Foliage color height offset", &world.FoliageHeightOffset, -8000.0f, 8000.0f);
		Tooltip("How far below/above the snow line the foliage colour starts changing.");
		ImGui::SliderFloat("Blend smoothness", &world.BlendSmoothness, 1.0f, 10000.0f);
		Tooltip("How gradual the snow transition is (game units).");
		if (ImGui::TreeNodeEx("Distance")) {
			ImGui::SliderFloat("Weather fade start", &world.WeatherFadeStart, 0.0f, 200000.0f, "%.0f");
			Tooltip("Camera distance where weather snow starts fading. Keep it above ~10000 or the fade lands on terrain LOD.");
			ImGui::SliderFloat("Weather fade end", &world.WeatherFadeEnd, 0.0f, 300000.0f, "%.0f");
			ImGui::SliderFloat("Object fade start", &world.ObjectFadeStart, 0.0f, 40000.0f, "%.0f");
			ImGui::SliderFloat("Object fade end", &world.ObjectFadeEnd, 0.0f, 40000.0f, "%.0f");
			ImGui::SliderFloat("Object fade amount", &world.ObjectFadeAmount, 0.0f, 1.0f, "%.2f");
			Tooltip("Fraction of snow removed from distant statics and trees. 0 disables the falloff.");
			ImGui::TreePop();
		}
		if (ImGui::TreeNodeEx("Weather and seasons")) {
			int month = static_cast<int>(maxSummerMonth);
			if (ImGui::SliderInt("Peak summer month", &month, 0, 11))
				maxSummerMonth = static_cast<std::uint32_t>(month);
			Tooltip("Month with the highest snow line.");
			month = static_cast<int>(maxWinterMonth);
			if (ImGui::SliderInt("Peak winter month", &month, 0, 11))
				maxWinterMonth = static_cast<std::uint32_t>(month);
			Tooltip("Month with the lowest snow line.");
			ImGui::SliderFloat("Summer snow line", &summerHeightOffset, -60000.0f, 60000.0f, "%.0f");
			Tooltip("Snow-line altitude (game units) in the peak summer month.");
			ImGui::SliderFloat("Winter snow line", &winterHeightOffset, -60000.0f, 60000.0f, "%.0f");
			Tooltip("Snow-line altitude (game units) in the peak winter month.");
			ImGui::SliderFloat("Snowing speed", &snowingSpeed, 0.01f, 10.0f);
			Tooltip("How fast snowy weather accumulates snow.");
			ImGui::SliderFloat("Melting speed", &meltingSpeed, 0.01f, 10.0f);
			Tooltip("How fast weather snow below the snow line disappears when it is not snowing.");
			ImGui::TreePop();
		}
		if (ImGui::TreeNodeEx("Snow map")) {
			ImGui::InputText("Map texture", mapBuf, sizeof(mapBuf));
			Tooltip("Grayscale map of the worldspace that offsets the snow altitude, relative to Data, without .dds. Empty = none.");
			bool bounds = ImGui::InputFloat2("Map min (x, y)", mapMin);
			bounds |= ImGui::InputFloat2("Map max (x, y)", mapMax);
			if (bounds)
				UpdateMapTransform();
			ImGui::SliderFloat("Map Z scale", &world.mapZscale, 0.0f, 100000.0f, "%.0f");
			Tooltip("Altitude offset at black / white (+-half). 0 = the map is ignored.");
			ImGui::TreePop();
		}
		if (ImGui::TreeNodeEx("Material")) {
			ImGui::SliderFloat("Min angle", &world.MinAngle, 0.0f, 1.0f);
			Tooltip("Surface slope snow starts at. 0 = vertical wall, 1 = flat ground (normal z).");
			ImGui::SliderFloat("Max angle", &world.MaxAngle, 0.0f, 1.0f);
			Tooltip("Surface slope snow is fully visible at.");
			ImGui::InputText("Main texture", mainBuf, sizeof(mainBuf));
			Tooltip("PBR texture relative to Data, without .dds: needs the diffuse, _n and _rmaos. Reload to apply.");
			ImGui::InputText("Alt texture", altBuf, sizeof(altBuf));
			Tooltip("Optional second PBR texture (ice), same rules. Reload to apply.");
			ImGui::ColorEdit4("Main tint", world.MainTint);
			Tooltip("Alpha only affects the colour, not roughness etc.");
			ImGui::InputFloat("Main specular", &world.MainSpec, 0.0f, 1.0f);
			ImGui::ColorEdit4("Alt tint", world.AltTint);
			ImGui::InputFloat("Alt specular", &world.AltSpec, 0.0f, 1.0f);
			ImGui::SliderFloat("Peak main angle", &world.PeakMainAngle, 0.0f, 1.0f);
			Tooltip("Slope where the main texture is strongest. The stronger texture wins.");
			ImGui::SliderFloat("Peak alt angle", &world.PeakAltAngle, 0.0f, 1.0f);
			ImGui::SliderFloat("UV scale", &world.UVScale, 0.1f, 10.0f, "%.1f");
			ImGui::Text("Glint");
			ImGui::SliderFloat("Screenspace scale", &world.ScreenSpaceScale, 0.0f, 3.0f, "%.3f");
			ImGui::SliderFloat("Log microfacet density", &world.LogMicrofacetDensity, 0.0f, 40.0f, "%.3f");
			ImGui::SliderFloat("Microfacet roughness", &world.MicrofacetRoughness, 0.0f, 1.0f, "%.3f");
			ImGui::SliderFloat("Density randomization", &world.DensityRandomization, 0.0f, 5.0f, "%.3f");
			ImGui::TreePop();
		}
	}

	static float MonthNow(const RE::Calendar& a_calendar)
	{
		const auto t = a_calendar.GetTime();
		return static_cast<float>(t.tm_mon + (t.tm_mday + (t.tm_hour + (t.tm_min + t.tm_sec / 60.0) / 60.0) / 24.0) / 32.0);
	}

	// Bottled GetSeasonalAltitude
	float SeasonalAltitude() const
	{
		const float maxMonth = static_cast<float>(std::max(maxSummerMonth, maxWinterMonth));
		const float minMonth = static_cast<float>(std::min(maxSummerMonth, maxWinterMonth));
		if (maxMonth == minMonth)  // degenerate cycle: constant midpoint snow line
			return -0.5f * (summerHeightOffset + winterHeightOffset);
		float month = (maxMonth + minMonth) / 2.0f;
		if (auto* calendar = RE::Calendar::GetSingleton())
			month = MonthNow(*calendar);
		float summerToWinter;
		if (month > maxMonth) {
			summerToWinter = (month - maxMonth) / (minMonth + 12.0f - maxMonth);
			if (maxWinterMonth > maxSummerMonth)
				summerToWinter = 1.0f - summerToWinter;
		} else if (month < minMonth) {
			summerToWinter = (12.0f - maxMonth + month) / (minMonth + 12.0f - maxMonth);
			if (maxSummerMonth > maxWinterMonth)
				summerToWinter = 1.0f - summerToWinter;
		} else {
			summerToWinter = (month - minMonth) / (maxMonth - minMonth);
			if (maxSummerMonth > maxWinterMonth)
				summerToWinter = 1.0f - summerToWinter;
		}
		return -std::lerp(summerHeightOffset, winterHeightOffset, summerToWinter);
	}

	void UpdateMapTransform()
	{
		float extent[2] = { mapMax[0] - mapMin[0], mapMax[1] - mapMin[1] };
		for (int i = 0; i < 2; ++i) {
			if (extent[i] == 0.0f)
				extent[i] = kDefaultMapMax[i] - kDefaultMapMin[i];
			world.mapScale[i] = 1.0f / extent[i];
			world.mapOffset[i] = -mapMin[i] * world.mapScale[i];
		}
	}

	void ResetWorldConfig()
	{
		world = WorldSettings{};
		maxSummerMonth = kDefaultPeakSummerMonth;
		maxWinterMonth = kDefaultPeakWinterMonth;
		summerHeightOffset = kDefaultSummerHeightOffset;
		winterHeightOffset = kDefaultWinterHeightOffset;
		snowingSpeed = meltingSpeed = 1.0f;
		std::copy_n(kDefaultMapMin, 2, mapMin);
		std::copy_n(kDefaultMapMax, 2, mapMax);
		UpdateMapTransform();
		mapBuf[0] = mainBuf[0] = altBuf[0] = '\0';
	}

	void ReleaseTextures()
	{
		for (auto& view : views)
			view.Reset();
		SharedData::SetSnowCoverViews({});
	}

	// Bottled loadDDS: through the game's file system (BSA or loose), then a loose file
	ComPtr<ID3D11ShaderResourceView> LoadDDS(const std::string& a_dataRelative) const
	{
		ComPtr<ID3D11ShaderResourceView> view;
		RE::BSResourceNiBinaryStream     stream(a_dataRelative);
		if (stream.good() && stream.stream && stream.stream->totalSize > 0) {
			std::vector<std::uint8_t> buffer(stream.stream->totalSize);
			if (stream.read(buffer.data(), static_cast<std::uint32_t>(buffer.size())) &&
				SUCCEEDED(DirectX::CreateDDSTextureFromMemory(D3D::device, D3D::context, buffer.data(), buffer.size(), nullptr, view.GetAddressOf())))
				return view;
			view.Reset();
		}
		const auto file = std::filesystem::path("Data") / a_dataRelative;
		if (FAILED(DirectX::CreateDDSTextureFromFile(D3D::device, D3D::context, file.c_str(), nullptr, view.GetAddressOf())))
			return nullptr;
		return view;
	}

	// a PBR set: <base>.dds, <base>_n.dds, <base>_rmaos.dds into views[a_first..a_first+2]; false when the diffuse is missing
	bool LoadSet(const std::string& a_base, std::size_t a_first)
	{
		static constexpr const char* kSuffix[3] = { ".dds", "_n.dds", "_rmaos.dds" };
		bool                         all = true;
		for (std::size_t i = 0; i < 3; ++i) {
			views[a_first + i] = a_base.empty() ? nullptr : LoadDDS(a_base + kSuffix[i]);
			if (!views[a_first + i]) {
				if (!a_base.empty())
					logger::warn("[{}] could not load {}{}", Id(), a_base, kSuffix[i]);
				all = false;
			}
		}
		return all;
	}

	// Bottled Reload: on a worldspace / cell change, read <EditorID>.json and its textures
	void Reload()
	{
		const std::string current = CurrentWorldspace();
		if (current == lastWorldspace)
			return;
		lastWorldspace = current;
		ResetWorldConfig();
		ReleaseTextures();
		const auto path = kDir / (current + ".json");
		std::error_code ec;
		if (!std::filesystem::exists(path, ec)) {
			status = std::format("no config ({})", path.generic_string());
			logger::info("[{}] {}: no config, snow off", Id(), current);
			return;
		}
		whitelist = ParseTriNameFile(kDir / "whitelist.txt");
		blacklist = ParseTriNameFile(kDir / "blacklist.txt");
		try {
			std::ifstream  file(path);
			nlohmann::json c = nlohmann::json::parse(file);
			world.AffectGrassTint = c.value("AffectGrassTint", world.AffectGrassTint);
			world.AffectTreeTint = c.value("AffectTreeTint", world.AffectTreeTint);
			world.FoliageHeightOffset = c.value("FoliageHeightOffset", world.FoliageHeightOffset);
			world.UVScale = c.value("UVScale", world.UVScale);
			maxSummerMonth = c.value("MaxSummerMonth", maxSummerMonth) % 12;
			maxWinterMonth = c.value("MaxWinterMonth", maxWinterMonth) % 12;
			summerHeightOffset = c.value("SummerHeightOffset", summerHeightOffset);
			winterHeightOffset = c.value("WinterHeightOffset", winterHeightOffset);
			if (c.contains("MapMin") && c.contains("MapMax")) {
				mapMin[0] = c["MapMin"][0], mapMin[1] = c["MapMin"][1];
				mapMax[0] = c["MapMax"][0], mapMax[1] = c["MapMax"][1];
			}
			UpdateMapTransform();
			world.mapZscale = c.value("MapZscale", world.mapZscale);
			world.BlendSmoothness = std::max(1.0f, c.value("BlendSmoothness", world.BlendSmoothness));
			world.WeatherFadeStart = c.value("WeatherFadeStart", world.WeatherFadeStart);
			world.WeatherFadeEnd = c.value("WeatherFadeEnd", world.WeatherFadeEnd);
			world.ObjectFadeStart = c.value("ObjectFadeStart", world.ObjectFadeStart);
			world.ObjectFadeEnd = c.value("ObjectFadeEnd", world.ObjectFadeEnd);
			world.ObjectFadeAmount = c.value("ObjectFadeAmount", world.ObjectFadeAmount);
			world.ScreenSpaceScale = c.value("ScreenSpaceScale", world.ScreenSpaceScale);
			world.LogMicrofacetDensity = c.value("LogMicrofacetDensity", world.LogMicrofacetDensity);
			world.MicrofacetRoughness = c.value("MicrofacetRoughness", world.MicrofacetRoughness);
			world.DensityRandomization = c.value("DensityRandomization", world.DensityRandomization);
			for (int i = 0; i < 4; ++i) {
				if (c.contains("MainTint"))
					world.MainTint[i] = c["MainTint"][i];
				if (c.contains("AltTint"))
					world.AltTint[i] = c["AltTint"][i];
			}
			snowingSpeed = c.value("SnowingSpeed", snowingSpeed);
			meltingSpeed = c.value("MeltingSpeed", meltingSpeed);
			world.PeakMainAngle = c.value("PeakMainAngle", world.PeakMainAngle);
			world.PeakAltAngle = c.value("PeakAltAngle", world.PeakAltAngle);
			world.MinAngle = c.value("MinAngle", world.MinAngle);
			world.MaxAngle = c.value("MaxAngle", world.MaxAngle);
			world.MainSpec = c.value("MainSpec", world.MainSpec);
			world.AltSpec = c.value("AltSpec", world.AltSpec);
			const std::string mainTex = c.value("MainTexture", std::string());
			const std::string altTex = c.value("AltTexture", std::string());
			const std::string mapTex = c.value("MapTexture", std::string());
			strncpy_s(mainBuf, mainTex.c_str(), _TRUNCATE);
			strncpy_s(altBuf, altTex.c_str(), _TRUNCATE);
			strncpy_s(mapBuf, mapTex.c_str(), _TRUNCATE);

			if (!LoadSet(mainTex, 0)) {  // Bottled: missing main maps fall back to the shipped default set
				const auto keep = std::array{ views[0], views[1], views[2] };
				LoadSet("Shaders\\SnowCover\\default\\main", 0);
				for (std::size_t i = 0; i < 3; ++i)
					if (keep[i])
						views[i] = keep[i];
			}
			if (altTex.empty() || !LoadSet(altTex, 3)) {  // no / partial alt set: missing alt maps use the main ones
				for (std::size_t i = 3; i < 6; ++i)
					if (!views[i])
						views[i] = views[i - 3];
			}
			views[6] = mapTex.empty() ? nullptr : LoadDDS(mapTex + ".dds");
			if (!views[6] && !mapTex.empty())
				logger::warn("[{}] could not load {}.dds: snow map ignored", Id(), mapTex);
			if (!views[6])
				world.mapZscale = 0.0f;  // no map: altitude + season + weather only (the HLSL would read 0 as black)

			std::array<ID3D11ShaderResourceView*, 7> raw{};
			for (std::size_t i = 0; i < views.size(); ++i)
				raw[i] = views[i].Get();
			SharedData::SetSnowCoverViews(raw);
			world.EnableSnowCover = 1;
			status = "loaded";
			logger::info("[{}] {}: config loaded (snow line summer {:.0f} / winter {:.0f}, map {})", Id(), current, summerHeightOffset, winterHeightOffset,
				views[6] ? mapTex : std::string("none"));
		} catch (const std::exception& e) {
			logger::error("[{}] failed to read {}: {}", Id(), path.generic_string(), e.what());
			status = e.what();
			ResetWorldConfig();
			ReleaseTextures();
		}
	}

	// Bottled SaveConfig: the current world settings to <worldspace>.json
	void SaveConfig()
	{
		if (lastWorldspace.empty() || lastWorldspace == "none") {
			status = "not in a named worldspace or cell, nothing to save to";
			return;
		}
		const nlohmann::json c = {
			{ "AffectGrassTint", world.AffectGrassTint },
			{ "AffectTreeTint", world.AffectTreeTint },
			{ "FoliageHeightOffset", world.FoliageHeightOffset },
			{ "UVScale", world.UVScale },
			{ "MaxSummerMonth", maxSummerMonth },
			{ "MaxWinterMonth", maxWinterMonth },
			{ "SummerHeightOffset", summerHeightOffset },
			{ "WinterHeightOffset", winterHeightOffset },
			{ "MapTexture", std::string(mapBuf) },
			{ "MapZscale", world.mapZscale },
			{ "BlendSmoothness", world.BlendSmoothness },
			{ "WeatherFadeStart", world.WeatherFadeStart },
			{ "WeatherFadeEnd", world.WeatherFadeEnd },
			{ "ObjectFadeStart", world.ObjectFadeStart },
			{ "ObjectFadeEnd", world.ObjectFadeEnd },
			{ "ObjectFadeAmount", world.ObjectFadeAmount },
			{ "ScreenSpaceScale", world.ScreenSpaceScale },
			{ "LogMicrofacetDensity", world.LogMicrofacetDensity },
			{ "MicrofacetRoughness", world.MicrofacetRoughness },
			{ "DensityRandomization", world.DensityRandomization },
			{ "MapMin", { mapMin[0], mapMin[1] } },
			{ "MapMax", { mapMax[0], mapMax[1] } },
			{ "MainTexture", std::string(mainBuf) },
			{ "AltTexture", std::string(altBuf) },
			{ "MainTint", { world.MainTint[0], world.MainTint[1], world.MainTint[2], world.MainTint[3] } },
			{ "AltTint", { world.AltTint[0], world.AltTint[1], world.AltTint[2], world.AltTint[3] } },
			{ "SnowingSpeed", snowingSpeed },
			{ "MeltingSpeed", meltingSpeed },
			{ "PeakMainAngle", world.PeakMainAngle },
			{ "PeakAltAngle", world.PeakAltAngle },
			{ "MinAngle", world.MinAngle },
			{ "MaxAngle", world.MaxAngle },
			{ "MainSpec", world.MainSpec },
			{ "AltSpec", world.AltSpec },
		};
		const auto path = kDir / (lastWorldspace + ".json");
		std::ofstream file(path);
		file << c.dump(4);
		file.close();
		status = file ? std::format("saved {}", path.generic_string()) : std::format("failed to save {}", path.generic_string());
		if (!file)
			logger::error("[{}] failed to write {}", Id(), path.generic_string());
	}

	// ---- per-draw classification (Bottled IsBuilding / IsHarvestableFlora) ----
	bool IsBuilding(RE::TESObjectREFR* a_ref)
	{
		auto* base = a_ref ? a_ref->GetObjectReference() : nullptr;
		if (!base)
			return false;
		const auto id = base->GetFormID();
		if (const auto it = buildingCache.find(id); it != buildingCache.end())
			return it->second;
		bool building = false;
		if (base->GetFormType() == RE::FormType::Static || base->GetFormType() == RE::FormType::MovableStatic) {
			if (auto* model = base->As<RE::TESModel>(); model && model->GetModel()) {
				std::string path = model->GetModel();
				std::transform(path.begin(), path.end(), path.begin(), [](unsigned char c) { return static_cast<char>(c == '/' ? '\\' : std::tolower(c)); });
				building = path.find("architecture\\") != std::string::npos || path.find("dungeons\\") != std::string::npos;
			}
		}
		if (buildingCache.size() > 16384)
			buildingCache.clear();
		buildingCache.emplace(id, building);
		return building;
	}

	static bool IsHarvestableFlora(RE::TESObjectREFR* a_ref)
	{
		auto* base = a_ref ? a_ref->GetObjectReference() : nullptr;
		if (!base)
			return false;
		switch (base->GetFormType()) {
		case RE::FormType::Flora:
			return true;
		case RE::FormType::Tree:
			return static_cast<RE::TESObjectTREE*>(base)->produceItem != nullptr;
		default:
			return false;
		}
	}

	// ---- fire melt (Bottled ScanFireSources / UpdateFireMelt / UploadFireMelt) ----
	struct TrackedFire
	{
		RE::FormID    refID = 0;
		std::uint32_t cluster = 0;
		RE::NiPoint3  sampleCenter;
		float         sampleRadius = 0.0f;
		RE::NiPoint3  center;
		float         radius = 0.0f;
		float         strength = 0.0f;
		std::uint32_t missedScans = 0;
		std::uint32_t samples = 0;
	};

	struct FireCluster
	{
		RE::FormID    refID = 0;
		std::uint32_t cluster = 0;
		RE::NiBound   bound;
		float         distanceSq = 0.0f;
	};

	static bool IsWorldFireSource(RE::TESBoundObject* a_base)
	{
		if (!a_base)
			return false;
		switch (a_base->GetFormType()) {
		case RE::FormType::Static:
		case RE::FormType::MovableStatic:
		case RE::FormType::Light:
		case RE::FormType::Activator:
		case RE::FormType::TalkingActivator:
		case RE::FormType::Furniture:
			return true;
		default:
			return false;
		}
	}

	// flame geometry: an effect-shader flipbook particle system or a palette-mapped soft effect
	static bool IsFireGeometry(RE::BSGeometry* a_geometry)
	{
		static REL::Relocation<const RE::NiRTTI*> effectRTTI{ RE::NiRTTI_BSEffectShaderProperty };
		static REL::Relocation<const RE::NiRTTI*> stripRTTI{ RE::NiRTTI_BSStripParticleSystem };
		auto&                                     data = a_geometry->GetGeometryRuntimeData();
		auto*                                     property = data.shaderProperty.get();
		auto*                                     alpha = data.alphaProperty.get();
		if (!property || !alpha || property->GetRTTI() != effectRTTI.get())
			return false;
		if ((alpha->alphaFlags & 0x1E0) != 0)
			return false;
		auto* material = static_cast<RE::BSEffectShaderMaterial*>(property->material);
		if (!material)
			return false;
		using Flag = RE::BSShaderProperty::EShaderPropertyFlag;
		if (property->flags.any(Flag::kSoftEffect))
			return !material->greyscaleTexturePath.empty() && property->flags.all(Flag::kGrayscaleToPaletteColor, Flag::kGrayscaleToPaletteAlpha);
		auto* particles = a_geometry->AsParticlesGeom();
		if (!particles || a_geometry->GetRTTI() == stripRTTI.get() || material->sourceTexturePath.empty())
			return false;
		auto* particleData = particles->GetParticlesRuntimeData().particleData.get();
		return particleData && particleData->GetParticlesRuntimeData().subTextureOffsetsCount != 0;
	}

	static void CollectFireGeometry(RE::NiAVObject* a_object, bool a_hidden, bool& a_hasFire, std::vector<RE::NiBound>& a_samples)
	{
		if (!a_object)
			return;
		const bool hidden = a_hidden || a_object->GetAppCulled();
		if (auto* geometry = a_object->AsGeometry()) {
			if (!IsFireGeometry(geometry))
				return;
			a_hasFire = true;
			if (!hidden && geometry->worldBound.radius > 0.0f)
				a_samples.push_back(geometry->worldBound);
			return;
		}
		if (auto* node = a_object->AsNode()) {
			for (auto& child : node->GetChildren())
				CollectFireGeometry(child.get(), hidden, a_hasFire, a_samples);
		}
	}

	bool ScanFireSources()
	{
		for (auto& fire : trackedFires)
			++fire.missedScans;
		auto* tes = RE::TES::GetSingleton();
		auto* player = RE::PlayerCharacter::GetSingleton();
		if (!tes || !player)
			return false;

		const auto merge = [](const RE::NiBound& a_lhs, const RE::NiBound& a_rhs) {
			const RE::NiPoint3 delta = a_rhs.center - a_lhs.center;
			const float        distance = delta.Length();
			if (distance + a_rhs.radius <= a_lhs.radius)
				return a_lhs;
			if (distance + a_lhs.radius <= a_rhs.radius)
				return a_rhs;
			RE::NiBound combined;
			combined.radius = 0.5f * (distance + a_lhs.radius + a_rhs.radius);
			combined.center = a_lhs.center + delta * ((combined.radius - a_lhs.radius) / distance);
			return combined;
		};

		const auto    eye = player->GetPosition();
		std::uint32_t classified = 0;
		fireClusters.clear();
		tes->ForEachReferenceInRange(player, kFireMeltMaxDistance, [&](RE::TESObjectREFR* a_ref) {
			if (!a_ref || a_ref->IsDisabled() || a_ref->IsDeleted())
				return RE::BSContainer::ForEachResult::kContinue;
			auto* base = a_ref->GetBaseObject();
			if (!IsWorldFireSource(base))
				return RE::BSContainer::ForEachResult::kContinue;
			const auto cached = fireBaseCache.find(base->GetFormID());
			const bool known = cached != fireBaseCache.end();
			if ((known && !cached->second) || (!known && classified >= kMaxFireBaseClassificationsPerScan))
				return RE::BSContainer::ForEachResult::kContinue;
			auto* root = a_ref->Get3D();
			if (!root)
				return RE::BSContainer::ForEachResult::kContinue;
			bool hasFire = false;
			fireSamples.clear();
			CollectFireGeometry(root, false, hasFire, fireSamples);
			if (!known) {
				fireBaseCache.emplace(base->GetFormID(), hasFire);
				++classified;
			}
			const auto        refPosition = a_ref->GetPosition();
			const std::size_t first = fireClusters.size();
			for (const auto& sample : fireSamples) {
				if (sample.center.GetSquaredDistance(refPosition) > kFireMeltMaxRefOffset * kFireMeltMaxRefOffset)
					continue;
				auto cluster = std::find_if(fireClusters.begin() + first, fireClusters.end(), [&](const FireCluster& a_cluster) {
					return a_cluster.bound.center.GetSquaredDistance(sample.center) <= kFireMeltClusterDistance * kFireMeltClusterDistance;
				});
				if (cluster != fireClusters.end())
					cluster->bound = merge(cluster->bound, sample);
				else
					fireClusters.push_back({ a_ref->GetFormID(), static_cast<std::uint32_t>(fireClusters.size() - first), sample, 0.0f });
			}
			return RE::BSContainer::ForEachResult::kContinue;
		});

		for (auto& cluster : fireClusters)
			cluster.distanceSq = eye.GetSquaredDistance(cluster.bound.center);
		const std::size_t keep = std::min<std::size_t>(fireClusters.size(), kMaxTrackedFires);
		std::partial_sort(fireClusters.begin(), fireClusters.begin() + keep, fireClusters.end(),
			[](const FireCluster& a, const FireCluster& b) { return a.distanceSq < b.distanceSq; });
		for (std::size_t i = 0; i < keep; ++i) {
			const auto& cluster = fireClusters[i];
			const float radius = std::clamp(cluster.bound.radius, kFireMeltMinRadius, kFireMeltMaxRadius);
			auto        fire = std::find_if(trackedFires.begin(), trackedFires.end(),
					   [&](const TrackedFire& a_fire) { return a_fire.refID == cluster.refID && a_fire.cluster == cluster.cluster; });
			if (fire == trackedFires.end()) {
				trackedFires.push_back(
					{ cluster.refID, cluster.cluster, cluster.bound.center, radius, cluster.bound.center, radius, fireMeltSnap ? 1.0f : 0.0f, 0, 1 });
				continue;
			}
			fire->samples = std::min(fire->samples + 1, kFireMeltFootprintSamples);
			const float sampleBlend = 1.0f / static_cast<float>(fire->samples);
			fire->sampleCenter += (cluster.bound.center - fire->sampleCenter) * sampleBlend;
			fire->sampleRadius += (radius - fire->sampleRadius) * sampleBlend;
			fire->missedScans = 0;
		}
		return classified < kMaxFireBaseClassificationsPerScan;
	}

	void UpdateFireMelt()
	{
		if (!world.EnableSnowCover || !fireMelt.Enabled || fireMelt.Strength <= 0.0f || MenuOpen(RE::LoadingMenu::MENU_NAME)) {
			trackedFires.clear();
			fireScanTimer = kFireMeltScanInterval;
			fireMeltSnap = true;
			UploadFireMelt();
			return;
		}
		const float dt = std::clamp(RE::GetSecondsSinceLastFrame(), 0.0f, 0.1f);
		fireScanTimer += dt;
		if (fireScanTimer >= kFireMeltScanInterval) {
			fireScanTimer = 0.0f;
			if (ScanFireSources())
				fireMeltSnap = false;
		}
		const float footprintBlend = 1.0f - std::exp(-dt / kFireMeltFootprintSmoothing);
		const float fadeStep = dt / kFireMeltFadeTime;
		for (auto& fire : trackedFires) {
			fire.center += (fire.sampleCenter - fire.center) * footprintBlend;
			fire.radius += (fire.sampleRadius - fire.radius) * footprintBlend;
			fire.strength = std::clamp(fire.strength + (fire.missedScans < kFireMeltGraceScans ? fadeStep : -fadeStep), 0.0f, 1.0f);
		}
		std::erase_if(trackedFires, [](const TrackedFire& a_fire) { return a_fire.missedScans >= kFireMeltGraceScans && a_fire.strength <= 0.0f; });
		UploadFireMelt();
	}

	void UploadFireMelt()
	{
		auto& out = perFrame.fireMelt;
		out = {};
		out.Strength = fireMelt.Strength;
		out.RadiusScale = fireMelt.RadiusScale;
		auto* player = RE::PlayerCharacter::GetSingleton();
		if (trackedFires.empty() || !player)
			return;
		const auto eye = player->GetPosition();
		fireOrder.clear();
		for (std::uint32_t i = 0; i < trackedFires.size(); ++i)
			if (trackedFires[i].strength > 0.0f)
				fireOrder.emplace_back(eye.GetDistance(trackedFires[i].center), i);
		const std::size_t ranked = std::min<std::size_t>(fireOrder.size(), kMaxFireMeltSources + 1);
		std::partial_sort(fireOrder.begin(), fireOrder.begin() + ranked, fireOrder.end());
		const float slotCutoff = fireOrder.size() > kMaxFireMeltSources ? fireOrder[kMaxFireMeltSources].first : std::numeric_limits<float>::max();
		for (std::size_t i = 0; i < std::min<std::size_t>(ranked, kMaxFireMeltSources); ++i) {
			const auto [distance, index] = fireOrder[i];
			const auto& fire = trackedFires[index];
			const float weight = fire.strength * std::clamp((kFireMeltMaxDistance - distance) / kFireMeltDistanceFade, 0.0f, 1.0f) *
			                     std::clamp((slotCutoff - distance) / kFireMeltSlotFade, 0.0f, 1.0f);
			const float radius = fire.radius * weight;
			if (radius >= 1.0f) {
				auto& s = out.Spheres[out.Count++];
				s[0] = fire.center.x, s[1] = fire.center.y, s[2] = fire.center.z, s[3] = radius;
			}
		}
	}

	// ---- state ----
	UserSettings     settings;
	FireMeltSettings fireMelt;
	WorldSettings    world;
	PerFrame         perFrame;

	std::array<ComPtr<ID3D11ShaderResourceView>, 7> views;
	std::unordered_set<std::uint64_t>               whitelist, blacklist;
	std::unordered_map<RE::FormID, bool>            buildingCache, fireBaseCache;

	std::string   status = "not loaded";
	std::string   lastWorldspace;
	char          mapBuf[256] = "", mainBuf[256] = "", altBuf[256] = "";
	float         mapMin[2]{ kDefaultMapMin[0], kDefaultMapMin[1] };
	float         mapMax[2]{ kDefaultMapMax[0], kDefaultMapMax[1] };
	float         snowingSpeed = 1.0f, meltingSpeed = 1.0f;
	std::uint32_t maxSummerMonth = kDefaultPeakSummerMonth, maxWinterMonth = kDefaultPeakWinterMonth;
	float         summerHeightOffset = kDefaultSummerHeightOffset, winterHeightOffset = kDefaultWinterHeightOffset;
	float         lastHour = 12.0f;
	bool          hourValid = false;
	float         timeSnowing = 0.0f, snowingDensity = 0.0f;
	bool          wasSnowing = false;
	bool          pushed = false;

	std::vector<TrackedFire>                     trackedFires;
	std::vector<RE::NiBound>                     fireSamples;
	std::vector<FireCluster>                     fireClusters;
	std::vector<std::pair<float, std::uint32_t>> fireOrder;
	float                                        fireScanTimer = kFireMeltScanInterval;
	bool                                         fireMeltSnap = true;
};

static Feature::Registrar<SnowCover> reg;

// Hooks.cpp BSLightingShader::SetupGeometry
void SnowCover_Bind(RE::BSRenderPass* a_pass)
{
	Feature::Registrar<SnowCover>::instance.Bind(a_pass);
}

// ShaderDefines.cpp LightingLookup (Bottled glint-bit strip)
bool ShaderDefines::SnowCoverActive()
{
	const auto& f = Feature::Registrar<SnowCover>::instance;
	return f.enabled && !f.failed;
}

// Heat Haze (Features/HeatHaze.cpp): Bottled SnowCover::IsWorldFireSource / CollectFireGeometry
bool SnowCover_IsWorldFireSource(RE::TESBoundObject* a_base) { return SnowCover::IsWorldFireSource(a_base); }
void SnowCover_CollectFireGeometry(RE::NiAVObject* a_root, std::vector<RE::NiBound>& a_samples, bool& a_hasFire)
{
	SnowCover::CollectFireGeometry(a_root, false, a_hasFire, a_samples);
}
