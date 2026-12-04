// Terrain Helper: port of Bottled Shaders src/Features/TerrainHelper.cpp (GPL-3.0). Landscape texture sets may carry a
// displacement (height) map in slot 3; the engine ignores it. With TerrainHelper.esp loaded (its LandscapeDefault
// texture set marks the install), each quad's six height maps are collected when its LAND material is built and bound
// at PS t92-t97 while that quad draws; ExtraFeatureDescriptor bits 0-5 (+ 9 = any) tell the replica which exist.
// Extended Materials' terrain parallax / height blending (ExtendedMaterials/ExtendedMaterialsTerrain.hlsli) reads them.
// Hooks: none of its own (one hook per site) - TruePBR.cpp's LAND SetupMaterial detour and BSLightingShader::SetupMaterial
// vfunc call OnLandSetup / OnSetupMaterial, Hooks.cpp SetDirtyStates calls OnDraw (Features/Terrain.h).
// Deviation from Bottled: slots are bound from the SetDirtyStates hook like TruePBR's t80-t91, and the descriptor bits are
// cleared on every Lighting material, not only on terrain ones (nothing else in LiteShaders writes that word).
#include "D3D.h"
#include "Feature.h"
#include "Features/Terrain.h"
#include "Features/TruePBR.h"
#include "SharedData.h"

#include <imgui.h>

namespace
{
	constexpr std::uint32_t kFirstSlot = 92;  // Lighting.hlsl TexLandTHDisp0Sampler
	constexpr std::uint32_t kSlots = 6;
	constexpr std::uint32_t kAnyDisplacement = 1u << 9;  // Permutation ExtraFeatureFlags::THLandHasDisplacement
	constexpr std::uint32_t kBits = kAnyDisplacement | ((1u << kSlots) - 1u);
	constexpr auto          kDisplacement = static_cast<RE::BSTextureSet::Texture>(3);

	struct ExtendedSlots
	{
		std::array<RE::NiSourceTexturePtr, kSlots> parallax;
	};
}

class TerrainHelperFeature final : public Feature
{
public:
	static TerrainHelperFeature& Self() { return Feature::Registrar<TerrainHelperFeature>::instance; }

	std::string_view Id() const override { return "TerrainHelper"; }
	std::string_view DisplayName() const override { return "Terrain Helper"; }

	void DrawSettings() override
	{
		ImGui::TextWrapped("Binds the height maps of landscape texture sets for terrain parallax (Extended Materials). Needs TerrainHelper.esp.");
		std::size_t materials = 0;
		{
			const std::shared_lock lock(mutex, std::try_to_lock);
			if (lock.owns_lock())
				materials = slots.size();
		}
		ImGui::Text("Status: %s | %zu terrain materials with height maps", !resolved ? "waiting for data" : (defaultLand ? "active" : "TerrainHelper.esp not loaded"), materials);
	}

	bool Active() const { return enabled && !failed && defaultLand; }

	// loader threads: collect the quad's slot-3 textures, keyed by its vanilla material hash
	void LandSetup(RE::TESObjectLAND* a_land)
	{
		Resolve();
		if (!Active() || !a_land || !a_land->loadedData || !a_land->loadedData->mesh[0])
			return;
		for (std::uint32_t quad = 0; quad < 4; ++quad) {
			auto* node = a_land->loadedData->mesh[quad];
			if (!node)
				continue;
			const auto&     children = node->GetChildren();
			RE::BSGeometry* geometry = children.empty() ? nullptr : static_cast<RE::BSGeometry*>(children[0].get());
			std::uint32_t   hashKey = 0;
			if (geometry) {
				if (auto* property = static_cast<RE::BSLightingShaderProperty*>(geometry->GetGeometryRuntimeData().shaderProperty.get()))
					if (auto* material = property->GetBaseMaterial())
						hashKey = material->hashKey;
			}
			if (hashKey == 0)
				continue;

			std::array<RE::BGSTextureSet*, kSlots> sets{};
			auto*                                  def = a_land->loadedData->defQuadTextures[quad];
			sets[0] = TruePBR::SeasonalSwap(def && def->formID != 0 ? def->textureSet : defaultLand);
			for (std::uint32_t i = 0; i < 5; ++i) {
				auto* tex = a_land->loadedData->quadTextures[quad][i];
				if (tex)
					sets[i + 1] = TruePBR::SeasonalSwap(tex->formID == 0 ? defaultLand : tex->textureSet);
			}

			ExtendedSlots slot;
			{
				const std::shared_lock lock(mutex);
				if (const auto it = slots.find(hashKey); it != slots.end())
					slot = it->second;
			}
			for (std::uint32_t i = 0; i < kSlots; ++i)
				if (sets[i] && sets[i]->GetTexturePath(kDisplacement) != nullptr)
					sets[i]->SetTexture(kDisplacement, slot.parallax[i]);

			const std::unique_lock lock(mutex);
			std::swap(slots[hashKey], slot);
			if (std::ranges::any_of(slot.parallax, [](const RE::NiSourceTexturePtr& a_t) { return a_t != nullptr; }))
				retired.push_back(std::move(slot));
			// the geometry reference tells FrameBoundary when the material can no longer draw
			auto [registered, isNew] = geometries.try_emplace(geometry, hashKey);
			if (isNew) {
				geometry->IncRefCount();
				users[hashKey].push_back(geometry);
			} else if (registered->second != hashKey) {
				std::erase(users[registered->second], geometry);
				registered->second = hashKey;
				users[hashKey].push_back(geometry);
			}
		}
	}

	// render thread, vanilla Lighting material bound
	void SetupMaterial(const RE::BSLightingShaderMaterialBase* a_material)
	{
		auto& extra = SharedData::permutation.ExtraFeatureDescriptor;
		extra &= ~kBits;
		if (!Active() || !a_material)
			return;
		const std::shared_lock lock(mutex);  // read in place: copying would add/release a reference per texture per draw
		const auto             it = slots.find(a_material->hashKey);
		if (it == slots.end())
			return;
		const auto& normalDefault = RE::BSGraphics::State::GetSingleton()->GetRuntimeData().defaultTextureNormalMap;
		for (std::uint32_t i = 0; i < kSlots; ++i) {
			const auto& t = it->second.parallax[i];
			const bool  has = t && t != normalDefault && t->rendererTexture;
			SetSlot(i, has ? d3d_cast<ID3D11ShaderResourceView>(t->rendererTexture->resourceView) : nullptr);
			if (has)
				extra |= (1u << i) | kAnyDisplacement;
		}
	}

	void Draw()
	{
		std::uint32_t mask = dirty;
		dirty = 0;
		while (mask) {
			const std::uint32_t start = std::countr_zero(mask);
			const std::uint32_t count = std::countr_one(mask >> start);
			D3D::context->PSSetShaderResources(kFirstSlot + start, count, &views[start]);
			mask &= ~(((1u << count) - 1u) << start);
		}
	}

	// Present: release slots whose quads unloaded (the last reference is ours). Same as Bottled Reset().
	void FrameBoundary() override
	{
		std::vector<RE::BSGeometry*> released;
		std::vector<ExtendedSlots>   dropped;
		std::vector<ExtendedSlots>   old;
		{
			const std::unique_lock lock(mutex, std::try_to_lock);
			if (!lock.owns_lock())
				return;
			old.swap(retired);
			for (auto it = users.begin(); it != users.end();) {
				std::erase_if(it->second, [&](RE::BSGeometry* a_geometry) {
					if (a_geometry->GetRefCount() > 1)
						return false;
					geometries.erase(a_geometry);
					released.push_back(a_geometry);
					return true;
				});
				if (!it->second.empty()) {
					++it;
					continue;
				}
				if (auto slotIt = slots.find(it->first); slotIt != slots.end()) {
					dropped.push_back(std::move(slotIt->second));
					slots.erase(slotIt);
				}
				it = users.erase(it);
			}
		}
		if (!dropped.empty() || !old.empty()) {  // a bound view may belong to a texture freed below
			views.fill(nullptr);
			dirty = (1u << kSlots) - 1u;
		}
		for (auto* geometry : released)
			geometry->DecRefCount();
	}

private:
	void Resolve()
	{
		std::call_once(resolveOnce, [this] {
			defaultLand = RE::TESForm::LookupByEditorID<RE::BGSTextureSet>("LandscapeDefault");
			resolved = true;
			if (defaultLand)
				logger::info("[TerrainHelper] LandscapeDefault texture set found (TerrainHelper.esp): active");
			else
				logger::warn("[TerrainHelper] LandscapeDefault texture set from TerrainHelper.esp not found: inactive");
		});
	}

	void SetSlot(std::uint32_t a_index, ID3D11ShaderResourceView* a_view)
	{
		if (views[a_index] != a_view) {
			views[a_index] = a_view;
			dirty |= 1u << a_index;
		}
	}

	std::shared_mutex                                            mutex;
	std::unordered_map<std::uint32_t, ExtendedSlots>              slots;
	std::unordered_map<std::uint32_t, std::vector<RE::BSGeometry*>> users;
	std::unordered_map<RE::BSGeometry*, std::uint32_t>            geometries;
	std::vector<ExtendedSlots>                                    retired;
	std::array<ID3D11ShaderResourceView*, kSlots>                  views{};
	std::uint32_t                                                 dirty = 0;
	RE::BGSTextureSet*                                            defaultLand = nullptr;
	std::once_flag                                                resolveOnce;
	std::atomic<bool>                                             resolved{ false };
};

static Feature::Registrar<TerrainHelperFeature> reg;

namespace TerrainHelper
{
	void OnLandSetup(RE::TESObjectLAND* a_land) { TerrainHelperFeature::Self().LandSetup(a_land); }
	void OnSetupMaterial(const RE::BSLightingShaderMaterialBase* a_material) { TerrainHelperFeature::Self().SetupMaterial(a_material); }
	void OnDraw() { TerrainHelperFeature::Self().Draw(); }
	bool Active() { return TerrainHelperFeature::Self().Active(); }
}
