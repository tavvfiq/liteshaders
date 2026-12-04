// Landscape Seams: port of Bottled Shaders src/Features/LandscapeSeams.cpp (GPL-3.0). Removes the hard lines where
// landscape textures stop at quad borders: each quad's six texture weights are blended into its neighbours' along the
// border (Blend Radius vertices deep), and a quad may borrow up to four textures from its neighbours (ten layers).
//
// Data flow:
//   LAND material built (TruePBR.cpp LAND detour -> OnLandSetup, loader threads)  read the quad's weight grid and
//       textures, then rebuild ("heal") it and every loaded quad within two of it: an immutable 17x17x3 RGBA8 weight
//       array + one QuadData record + the extra layers' textures (Resources).
//   GetRenderPasses (TruePBR.cpp)  a healed quad's MTLand / MTLandLODBlend passes get the CS LandscapeSeams bit (1 << 5),
//       which compiles the replica Lighting PS with LANDSCAPE_SEAMS (ShaderDefines.cpp); while that permutation is still
//       compiling the pass draws the vanilla terrain shader (the engine lookup never sees the bit, Hooks.cpp).
//   SetupGeometry (Hooks.cpp)  PS t104 weights, t105 QuadData, t106-t121 four layers x (colour, normal, aux, height).
//   Present (FrameBoundary)  settings rebuild, release of unloaded quads (the last geometry reference is ours).
// Needs True PBR's hooks and a replaced Lighting class (CS: "True PBR is not loaded, landscape seam blending is disabled").
#include "D3D.h"
#include "Feature.h"
#include "Features/Terrain.h"
#include "Features/TruePBR.h"

#include <imgui.h>

namespace
{
	constexpr std::uint32_t GridSize = 17;
	constexpr std::uint32_t GridVertices = GridSize * GridSize;
	constexpr std::uint32_t PerimeterVertices = 64;
	constexpr std::uint32_t EngineLayers = 6;
	constexpr std::uint32_t MaxExtraLayers = 4;
	constexpr std::uint32_t MaxLayers = EngineLayers + MaxExtraLayers;
	constexpr std::uint32_t TexturesPerExtra = 4;
	constexpr std::uint32_t FirstPSTexture = 104;  // LandscapeSeams/LandscapeSeams.hlsli
	constexpr std::uint32_t NumPSTextures = 2 + MaxExtraLayers * TexturesPerExtra;

	constexpr std::uint32_t FlagPbr = 1u << 0;
	constexpr std::uint32_t FlagDisplacement = 1u << 4;
	constexpr std::uint32_t FlagGlint = 1u << 8;
	constexpr std::uint32_t FlagParallax = 1u << 12;
	constexpr std::uint32_t FlagValid = 1u << 31;

	constexpr int      GridMax = static_cast<int>(GridSize) - 1;
	constexpr float    QuadSize = 2048.0f;
	constexpr float    MinDelta = 6.0f / 255.0f;
	constexpr float    MinLayerWeight = 4.0f / 255.0f;
	constexpr uint32_t MaxBlendRadius = 8;
	constexpr size_t   MaxFieldTextures = 56;

	constexpr auto DiffuseTexture = static_cast<RE::BSTextureSet::Texture>(0);
	constexpr auto NormalTexture = static_cast<RE::BSTextureSet::Texture>(1);
	constexpr auto DisplacementTexture = static_cast<RE::BSTextureSet::Texture>(3);
	constexpr auto RmaosTexture = static_cast<RE::BSTextureSet::Texture>(5);

	struct QuadKey
	{
		uint32_t worldSpace = 0;
		int32_t  x = 0;
		int32_t  y = 0;
		bool     operator==(const QuadKey&) const = default;
	};

	struct QuadKeyHash
	{
		size_t operator()(const QuadKey& a_key) const noexcept
		{
			uint64_t hash = a_key.worldSpace;
			hash = hash * 0x9E3779B97F4A7C15ull + static_cast<uint32_t>(a_key.x);
			hash = hash * 0x9E3779B97F4A7C15ull + static_cast<uint32_t>(a_key.y);
			return static_cast<size_t>(hash ^ (hash >> 32));
		}
	};

	using WeightGrid = std::array<std::array<uint8_t, GridVertices>, EngineLayers>;
	using Border = std::array<std::array<uint8_t, PerimeterVertices>, EngineLayers>;

	// LandscapeSeams.hlsli QuadData
	struct alignas(16) QuadData
	{
		float    Origin[2];
		uint32_t Flags;
		uint32_t ExtraCount;
		float    IsSnow[4];
		float    SpecPower[4];
		float    PBRParams[MaxExtraLayers][4];
		float    GlintParams[MaxExtraLayers][4];
	};
	static_assert(sizeof(QuadData) == 176);

	struct Resources
	{
		ComPtr<ID3D11ShaderResourceView>                                         weights;
		ComPtr<ID3D11ShaderResourceView>                                         data;
		std::array<std::array<RE::NiSourceTexturePtr, TexturesPerExtra>, MaxExtraLayers> extras;
	};

	struct Quad
	{
		std::array<RE::TESLandTexture*, EngineLayers> slots{};
		std::array<RE::TESLandTexture*, MaxLayers>    renderable{};
		Border                                        border{};
		std::unique_ptr<WeightGrid>                   grid;
		RE::BSGeometry*                               geometry = nullptr;
		std::shared_ptr<Resources>                    resources;
		uint64_t                                      generation = 0;
		bool                                          pbr = false;
	};

	struct Healed
	{
		QuadKey                                                key;
		uint64_t                                               generation = 0;
		bool                                                   active = false;
		bool                                                   pbr = false;
		uint32_t                                               extraCount = 0;
		std::array<RE::TESLandTexture*, MaxExtraLayers>        extras{};
		std::array<std::array<uint8_t, GridVertices>, MaxLayers> weights{};
	};

	constexpr int PerimeterIndex(int a_x, int a_y)
	{
		if (a_y == 0)
			return a_x;
		if (a_y == GridMax)
			return 17 + a_x;
		if (a_x == 0)
			return 33 + a_y;
		return 48 + a_y;
	}

	constexpr int VertexIndex(int a_x, int a_y) { return a_y * static_cast<int>(GridSize) + a_x; }

	// perimeter indices are unique and in [0, 64): the shader-side border and Heal rely on it
	constexpr bool PerimeterIndicesValid()
	{
		std::array<bool, PerimeterVertices> seen{};
		for (int y = 0; y <= GridMax; ++y)
			for (int x = 0; x <= GridMax; ++x) {
				if (x != 0 && x != GridMax && y != 0 && y != GridMax)
					continue;
				const int i = PerimeterIndex(x, y);
				if (i < 0 || i >= static_cast<int>(PerimeterVertices) || seen[i])
					return false;
				seen[i] = true;
			}
		return true;
	}
	static_assert(PerimeterIndicesValid());

	RE::BSGeometry* GetQuadGeometry(RE::TESObjectLAND* a_land, uint32_t a_quad)
	{
		auto* node = a_land->loadedData->mesh[a_quad];
		if (node == nullptr)
			return nullptr;
		const auto& children = node->GetChildren();
		return children.empty() ? nullptr : static_cast<RE::BSGeometry*>(children[0].get());
	}

	void ReadQuad(RE::TESObjectLAND* a_land, uint32_t a_quad, Quad& a_out)
	{
		const auto& data = *a_land->loadedData;
		auto*       base = data.defQuadTextures[a_quad];
		a_out.slots[0] = base != nullptr ? base : TruePBR::DefaultLandTexture();
		for (uint32_t layer = 0; layer + 1 < EngineLayers; ++layer)
			a_out.slots[layer + 1] = data.quadTextures[a_quad][layer];

		a_out.grid = std::make_unique<WeightGrid>();
		auto& grid = *a_out.grid;
		for (uint32_t vertex = 0; vertex < GridVertices; ++vertex) {
			int total = 0;
			for (uint32_t layer = 0; layer < EngineLayers; ++layer)
				total += static_cast<uint8_t>(data.percents[a_quad][vertex][layer]);
			grid[0][vertex] = static_cast<uint8_t>(std::clamp(255 - total, 0, 255));
			for (uint32_t layer = 0; layer + 1 < EngineLayers; ++layer)
				grid[layer + 1][vertex] = a_out.slots[layer + 1] != nullptr ? static_cast<uint8_t>(data.percents[a_quad][vertex][layer]) : uint8_t{ 0 };
		}

		for (int y = 0; y <= GridMax; ++y)
			for (int x = 0; x <= GridMax; ++x) {
				if (x != 0 && x != GridMax && y != 0 && y != GridMax)
					continue;
				for (uint32_t layer = 0; layer < EngineLayers; ++layer)
					a_out.border[layer][PerimeterIndex(x, y)] = grid[layer][VertexIndex(x, y)];
			}
	}

	struct FieldTexture
	{
		RE::TESLandTexture*                   texture = nullptr;
		int                                   slot = -1;
		std::array<float, PerimeterVertices> delta{};
	};

	struct FieldTextures
	{
		std::array<FieldTexture, MaxFieldTextures> entries;
		size_t                                     count = 0;

		int FindOrAdd(RE::TESLandTexture* a_texture)
		{
			for (size_t i = 0; i < count; ++i)
				if (entries[i].texture == a_texture)
					return static_cast<int>(i);
			if (count == MaxFieldTextures)
				return -1;
			entries[count].texture = a_texture;
			return static_cast<int>(count++);
		}
	};

	auto& Defaults() { return RE::BSGraphics::State::GetSingleton()->GetRuntimeData(); }
}

class LandscapeSeamsFeature final : public Feature
{
public:
	static LandscapeSeamsFeature& Self() { return Feature::Registrar<LandscapeSeamsFeature>::instance; }

	std::string_view Id() const override { return "LandscapeSeams"; }
	std::string_view DisplayName() const override { return "Landscape Seam Blending"; }

	void LoadSettings(const nlohmann::json& a_j) override
	{
		blendRadius = a_j.value("BlendRadius", blendRadius);
		extraLayers = a_j.value("ExtraLayers", extraLayers);
	}

	void SaveSettings(nlohmann::json& a_j) const override
	{
		a_j["BlendRadius"] = blendRadius;
		a_j["ExtraLayers"] = extraLayers;
	}

	void Sanitize() override
	{
		blendRadius = std::clamp(blendRadius, 1u, MaxBlendRadius);
		extraLayers = std::min(extraLayers, MaxExtraLayers);
		rebuildRequested = true;
	}

	void DrawSettings() override
	{
		ImGui::TextWrapped("Blends landscape textures across quad borders; untouched quads render exactly as before. Needs True PBR (hooks) and Lighting replacement.");
		int radius = static_cast<int>(blendRadius);
		if (ImGui::SliderInt("Blend Radius", &radius, 1, static_cast<int>(MaxBlendRadius), "%d", ImGuiSliderFlags_AlwaysClamp))
			blendRadius = static_cast<uint32_t>(radius);
		if (ImGui::IsItemDeactivatedAfterEdit())
			rebuildRequested = true;
		if (ImGui::IsItemHovered())
			ImGui::SetTooltip("How far from a quad border the blend reaches, in landscape vertices (128 game units each).");
		int extra = static_cast<int>(extraLayers);
		if (ImGui::SliderInt("Extra Texture Layers", &extra, 0, static_cast<int>(MaxExtraLayers), "%d", ImGuiSliderFlags_AlwaysClamp))
			extraLayers = static_cast<uint32_t>(extra);
		if (ImGui::IsItemDeactivatedAfterEdit())
			rebuildRequested = true;
		if (ImGui::IsItemHovered())
			ImGui::SetTooltip("Textures a quad may borrow from its neighbours on top of its own six. Zero keeps the vanilla limit.");

		uint32_t loadedCount = 0, blendedCount = 0, extraCount = 0;
		{
			const std::shared_lock lock(mutex);
			loadedCount = static_cast<uint32_t>(loadedQuads.size());
			for (const auto& entry : loadedQuads)
				if (const auto it = quads.find(entry.second); it != quads.end() && it->second.resources) {
					++blendedCount;
					if (it->second.resources->extras[0][0] != nullptr)
						++extraCount;
				}
		}
		ImGui::Text("Status: %s | loaded quads %u, blended %u, using extra layers %u", Renderable() ? "active" : "inactive (True PBR hooks / Lighting replacement)",
			loadedCount, blendedCount, extraCount);
	}

	bool Renderable() const { return enabled && !failed && TruePBR::Get().Renderable(); }

	bool IsBlended(RE::BSGeometry* a_geometry)
	{
		if (!Renderable())
			return false;
		const std::shared_lock lock(mutex);
		const auto             loadedIt = loadedQuads.find(a_geometry);
		if (loadedIt == loadedQuads.end())
			return false;
		const auto quadIt = quads.find(loadedIt->second);
		return quadIt != quads.end() && quadIt->second.resources;
	}

	void Bind(RE::BSGeometry* a_geometry)
	{
		std::shared_ptr<Resources> resources;
		{
			const std::shared_lock lock(mutex);
			if (const auto loadedIt = loadedQuads.find(a_geometry); loadedIt != loadedQuads.end())
				if (const auto quadIt = quads.find(loadedIt->second); quadIt != quads.end())
					resources = quadIt->second.resources;
		}
		std::array<ID3D11ShaderResourceView*, NumPSTextures> views{};
		if (resources) {
			views[0] = resources->weights.Get();
			views[1] = resources->data.Get();
			for (uint32_t extra = 0; extra < MaxExtraLayers; ++extra)
				for (uint32_t texture = 0; texture < TexturesPerExtra; ++texture) {
					const auto& source = resources->extras[extra][texture];
					if (source != nullptr && source->rendererTexture != nullptr)
						views[2 + extra * TexturesPerExtra + texture] = d3d_cast<ID3D11ShaderResourceView>(source->rendererTexture->resourceView);
				}
		}
		D3D::context->PSSetShaderResources(FirstPSTexture, NumPSTextures, views.data());
	}

	void LandSetup(RE::TESObjectLAND* a_land);

	// Present: settings rebuild + release of quads whose geometry only we still reference (CS Prepass + Reset)
	void FrameBoundary() override
	{
		if (rebuildRequested.exchange(false))
			RebuildAll();
		Sweep();
	}

private:
	void                       Heal(const QuadKey& a_key, const Quad& a_quad, Healed& a_out, bool a_extrasOnly) const;
	std::shared_ptr<Resources> CreateResources(const Healed& a_healed) const;
	void                       Rebuild(const std::vector<QuadKey>& a_keys);
	void                       RebuildAll();
	void                       Sweep();

	uint32_t blendRadius = 3;
	uint32_t extraLayers = MaxExtraLayers;

	mutable std::shared_mutex                         mutex;
	std::unordered_map<QuadKey, Quad, QuadKeyHash>    quads;
	std::unordered_map<RE::BSGeometry*, QuadKey>      loadedQuads;
	std::vector<RE::BSGeometry*>                      retiredGeometry;
	std::atomic_bool                                  rebuildRequested = false;
	uint32_t                                          currentWorldSpace = 0;
};

static Feature::Registrar<LandscapeSeamsFeature> reg;

// ---- heal: target weights along the border = average of every quad sharing that vertex, faded inward ----
void LandscapeSeamsFeature::Heal(const QuadKey& a_key, const Quad& a_quad, Healed& a_out, bool a_extrasOnly) const
{
	a_out.active = false;
	a_out.extraCount = 0;
	const auto& grid = *a_quad.grid;

	FieldTextures                    textures;
	std::array<int, EngineLayers> slotTexture{};
	for (uint32_t slot = 0; slot < EngineLayers; ++slot) {
		slotTexture[slot] = -1;
		if (a_quad.slots[slot] == nullptr)
			continue;
		const int index = textures.FindOrAdd(a_quad.slots[slot]);
		slotTexture[slot] = index;
		if (index >= 0 && textures.entries[index].slot < 0)
			textures.entries[index].slot = static_cast<int>(slot);
	}

	std::array<int, MaxFieldTextures> layerOf{};
	layerOf.fill(-1);

	const auto computeDeltas = [&](bool a_restrict) {
		float maxDelta = 0.0f;
		for (int y = 0; y <= GridMax; ++y) {
			for (int x = 0; x <= GridMax; ++x) {
				if (x != 0 && x != GridMax && y != 0 && y != GridMax)
					continue;
				const int perimeter = PerimeterIndex(x, y);
				const int vertex = VertexIndex(x, y);

				std::array<float, MaxFieldTextures> own{};
				std::array<float, MaxFieldTextures> sum{};
				std::array<const Quad*, 3>          sharers{};
				uint32_t                            sharerCount = 0;

				float ownTotal = 0.0f;
				for (uint32_t slot = 0; slot < EngineLayers; ++slot)
					if (slotTexture[slot] >= 0)
						ownTotal += grid[slot][vertex];
				if (ownTotal <= 0.0f)
					continue;
				for (uint32_t slot = 0; slot < EngineLayers; ++slot)
					if (slotTexture[slot] >= 0)
						own[slotTexture[slot]] += grid[slot][vertex] / ownTotal;
				sum = own;

				int       sharing = 1;
				const int dxMin = x == 0 ? -1 : 0;
				const int dxMax = x == GridMax ? 1 : 0;
				const int dyMin = y == 0 ? -1 : 0;
				const int dyMax = y == GridMax ? 1 : 0;
				for (int dy = dyMin; dy <= dyMax; ++dy) {
					for (int dx = dxMin; dx <= dxMax; ++dx) {
						if (dx == 0 && dy == 0)
							continue;
						const auto neighbourIt = quads.find(QuadKey{ a_key.worldSpace, a_key.x + dx, a_key.y + dy });
						if (neighbourIt == quads.end())
							continue;
						const auto& neighbour = neighbourIt->second;
						const int   neighbourX = dx < 0 ? GridMax : (dx > 0 ? 0 : x);
						const int   neighbourY = dy < 0 ? GridMax : (dy > 0 ? 0 : y);
						const int   neighbourPerimeter = PerimeterIndex(neighbourX, neighbourY);

						float neighbourTotal = 0.0f;
						for (uint32_t slot = 0; slot < EngineLayers; ++slot)
							if (neighbour.slots[slot] != nullptr)
								neighbourTotal += neighbour.border[slot][neighbourPerimeter];
						if (neighbourTotal <= 0.0f)
							continue;

						bool                                complete = true;
						std::array<float, MaxFieldTextures> contribution{};
						for (uint32_t slot = 0; slot < EngineLayers; ++slot) {
							const auto weight = neighbour.border[slot][neighbourPerimeter];
							if (neighbour.slots[slot] == nullptr || weight == 0)
								continue;
							const int index = textures.FindOrAdd(neighbour.slots[slot]);
							if (index < 0) {
								complete = false;
								break;
							}
							contribution[index] += weight / neighbourTotal;
						}
						if (!complete)
							continue;
						for (size_t i = 0; i < textures.count; ++i)
							sum[i] += contribution[i];
						++sharing;
						if (neighbour.geometry != nullptr)
							sharers[sharerCount++] = &neighbour;
					}
				}

				std::array<bool, MaxFieldTextures> allowed{};
				float                              allowedTotal = 0.0f;
				if (a_restrict) {
					for (size_t i = 0; i < textures.count; ++i) {
						allowed[i] = layerOf[i] >= 0;
						for (uint32_t sharer = 0; sharer < sharerCount && allowed[i]; ++sharer) {
							const auto& renderable = sharers[sharer]->renderable;
							allowed[i] = std::find(renderable.begin(), renderable.end(), textures.entries[i].texture) != renderable.end();
						}
						if (allowed[i])
							allowedTotal += sum[i];
					}
				}

				const float inverse = 1.0f / static_cast<float>(sharing);
				for (size_t i = 0; i < textures.count; ++i) {
					const float target = allowedTotal > 0.0f ? (allowed[i] ? sum[i] / allowedTotal : 0.0f) : sum[i] * inverse;
					const float delta = target - own[i];
					textures.entries[i].delta[perimeter] = delta;
					maxDelta = std::max(maxDelta, std::abs(delta));
				}
			}
		}
		return maxDelta;
	};

	if (computeDeltas(false) < MinDelta)
		return;

	const float                 radius = static_cast<float>(std::clamp(blendRadius, 1u, MaxBlendRadius));
	std::array<float, GridSize> falloff{};
	for (int distance = 0; distance <= GridMax; ++distance) {
		const float t = std::min(1.0f, static_cast<float>(distance) / radius);
		falloff[distance] = 1.0f - t * t * (3.0f - 2.0f * t);
	}

	std::vector<std::array<float, GridVertices>> fields(textures.count);
	std::array<float, MaxFieldTextures>          fieldSum{};
	std::array<float, MaxFieldTextures>          fieldMax{};

	const auto buildFields = [&] {
		fieldSum.fill(0.0f);
		fieldMax.fill(0.0f);
		for (size_t i = 0; i < textures.count; ++i) {
			const auto& delta = textures.entries[i].delta;
			const float corner00 = delta[PerimeterIndex(0, 0)];
			const float corner10 = delta[PerimeterIndex(GridMax, 0)];
			const float corner01 = delta[PerimeterIndex(0, GridMax)];
			const float corner11 = delta[PerimeterIndex(GridMax, GridMax)];
			auto&       field = fields[i];
			for (int y = 0; y <= GridMax; ++y) {
				const float fy0 = falloff[y];
				const float fy1 = falloff[GridMax - y];
				const float west = delta[PerimeterIndex(0, y)];
				const float east = delta[PerimeterIndex(GridMax, y)];
				for (int x = 0; x <= GridMax; ++x) {
					const float fx0 = falloff[x];
					const float fx1 = falloff[GridMax - x];
					const int   vertex = VertexIndex(x, y);

					float raw = 0.0f;
					float rawTotal = 0.0f;
					for (uint32_t slot = 0; slot < EngineLayers; ++slot) {
						if (slotTexture[slot] < 0)
							continue;
						rawTotal += grid[slot][vertex];
						if (slotTexture[slot] == static_cast<int>(i))
							raw += grid[slot][vertex];
					}
					raw = rawTotal > 0.0f ? raw / rawTotal : 0.0f;

					float value = fx0 * west + fx1 * east + fy0 * delta[PerimeterIndex(x, 0)] + fy1 * delta[PerimeterIndex(x, GridMax)];
					value -= fx0 * fy0 * corner00 + fx1 * fy0 * corner10 + fx0 * fy1 * corner01 + fx1 * fy1 * corner11;
					value = std::max(0.0f, raw + value);

					field[vertex] = value;
					fieldSum[i] += value;
					fieldMax[i] = std::max(fieldMax[i], value);
				}
			}
		}
	};
	buildFields();

	std::array<int, MaxFieldTextures> candidates{};
	size_t                            candidateCount = 0;
	for (size_t i = 0; i < textures.count; ++i) {
		const auto& entry = textures.entries[i];
		if (entry.slot >= 0) {
			layerOf[i] = entry.slot;
		} else if (fieldMax[i] >= MinLayerWeight && entry.texture->textureSet != nullptr) {
			if (!a_out.pbr && TruePBR::Get().IsPBRTextureSet(TruePBR::SeasonalSwap(entry.texture->textureSet)))
				continue;
			candidates[candidateCount++] = static_cast<int>(i);
		}
	}
	std::sort(candidates.begin(), candidates.begin() + candidateCount, [&](int a_left, int a_right) { return fieldSum[a_left] > fieldSum[a_right]; });

	const uint32_t allowedExtras = std::min(extraLayers, MaxExtraLayers);
	for (size_t i = 0; i < candidateCount && a_out.extraCount < allowedExtras; ++i) {
		layerOf[candidates[i]] = static_cast<int>(EngineLayers + a_out.extraCount);
		a_out.extras[a_out.extraCount++] = textures.entries[candidates[i]].texture;
	}

	if (a_extrasOnly)
		return;

	computeDeltas(true);
	buildFields();

	for (auto& layer : a_out.weights)
		layer.fill(0);
	for (uint32_t vertex = 0; vertex < GridVertices; ++vertex) {
		float total = 0.0f;
		for (size_t i = 0; i < textures.count; ++i)
			if (layerOf[i] >= 0)
				total += fields[i][vertex];
		if (total <= 0.0f) {
			a_out.weights[0][vertex] = 255;
			continue;
		}
		for (size_t i = 0; i < textures.count; ++i)
			if (layerOf[i] >= 0)
				a_out.weights[layerOf[i]][vertex] = static_cast<uint8_t>(std::lround(fields[i][vertex] / total * 255.0f));
	}
	a_out.active = true;
}

// ---- GPU data for one healed quad (immutable; replaced wholesale on the next rebuild) ----
std::shared_ptr<Resources> LandscapeSeamsFeature::CreateResources(const Healed& a_healed) const
{
	auto        resources = std::make_shared<Resources>();
	const auto& defaults = Defaults();
	auto&       truePBR = TruePBR::Get();

	QuadData data{};
	data.Origin[0] = static_cast<float>(a_healed.key.x) * QuadSize;
	data.Origin[1] = static_cast<float>(a_healed.key.y) * QuadSize;
	data.Flags = FlagValid;
	data.ExtraCount = a_healed.extraCount;
	for (uint32_t extra = 0; extra < MaxExtraLayers; ++extra) {
		data.PBRParams[extra][0] = 1.0f;
		data.PBRParams[extra][1] = 1.0f;
		data.PBRParams[extra][2] = 0.04f;
	}

	for (uint32_t extra = 0; extra < a_healed.extraCount; ++extra) {
		auto* landTexture = a_healed.extras[extra];
		auto* textureSet = TruePBR::SeasonalSwap(landTexture->textureSet);
		if (textureSet == nullptr)
			continue;
		auto& layer = resources->extras[extra];
		textureSet->SetTexture(DiffuseTexture, layer[0]);
		textureSet->SetTexture(NormalTexture, layer[1]);

		if (a_healed.pbr) {
			if (const auto* pbrData = truePBR.GetPBRTextureSetData(textureSet)) {
				textureSet->SetTexture(RmaosTexture, layer[2]);
				textureSet->SetTexture(DisplacementTexture, layer[3]);
				data.Flags |= FlagPbr << extra;
				if (layer[3] != nullptr && layer[3] != defaults.defaultTextureBlack)
					data.Flags |= FlagDisplacement << extra;
				if (pbrData->glintParameters.enabled)
					data.Flags |= FlagGlint << extra;
				const float pbr[4] = { pbrData->roughnessScale, pbrData->displacementScale, pbrData->specularLevel, 0.0f };
				const float glint[4] = { pbrData->glintParameters.screenSpaceScale, 40.0f - pbrData->glintParameters.logMicrofacetDensity,
					pbrData->glintParameters.microfacetRoughness, pbrData->glintParameters.densityRandomization };
				std::memcpy(data.PBRParams[extra], pbr, sizeof(pbr));
				std::memcpy(data.GlintParams[extra], glint, sizeof(glint));
				if (layer[2] == nullptr)
					layer[2] = defaults.defaultTextureWhite;
			}
		} else {
			data.IsSnow[extra] = landTexture->shaderTextureIndex != 0 ? 1.0f : 0.0f;
			data.SpecPower[extra] = static_cast<float>(static_cast<uint8_t>(landTexture->specularExponent));
			if (TerrainHelper::Active() && textureSet->GetTexturePath(DisplacementTexture) != nullptr) {
				textureSet->SetTexture(DisplacementTexture, layer[2]);
				if (layer[2] != nullptr && layer[2] != defaults.defaultTextureNormalMap)
					data.Flags |= FlagParallax << extra;
			}
		}
		if (layer[0] == nullptr)
			layer[0] = defaults.defaultTextureBlack;
		if (layer[1] == nullptr)
			layer[1] = defaults.defaultTextureNormalMap;
	}

	// A vertex with no weight in any layer draws black (the shader replaces the quad's own weights with these). Seen as
	// whole quads black until a later rebuild (user 0.9.5 screenshot): publish nothing then, the quad keeps its
	// vertex weights (no seam blend) until a rebuild has real data.
	uint32_t emptyVertices = 0;
	for (uint32_t vertex = 0; vertex < GridVertices; ++vertex) {
		uint32_t sum = 0;
		for (uint32_t layer = 0; layer < MaxLayers; ++layer)
			sum += a_healed.weights[layer][vertex];
		emptyVertices += sum == 0;
	}
	if (emptyVertices) {
		logger::warn("[LandscapeSeams] quad {},{}: {} of {} weight-grid vertices empty; seam blend skipped for it", a_healed.key.x, a_healed.key.y, emptyVertices, GridVertices);
		return nullptr;
	}

	constexpr uint32_t                                     sliceCount = 3;
	constexpr uint32_t                                     sliceBytes = GridVertices * 4;
	std::array<std::array<uint8_t, sliceBytes>, sliceCount> pixels{};
	for (uint32_t layer = 0; layer < MaxLayers; ++layer) {
		auto&          slice = pixels[layer / 4];
		const uint32_t channel = layer % 4;
		for (uint32_t vertex = 0; vertex < GridVertices; ++vertex)
			slice[vertex * 4 + channel] = a_healed.weights[layer][vertex];
	}

	auto* device = D3D::device;
	D3D11_TEXTURE2D_DESC textureDesc{ GridSize, GridSize, 1, sliceCount, DXGI_FORMAT_R8G8B8A8_UNORM, { 1, 0 }, D3D11_USAGE_IMMUTABLE, D3D11_BIND_SHADER_RESOURCE, 0, 0 };
	std::array<D3D11_SUBRESOURCE_DATA, sliceCount> textureData{};
	for (uint32_t slice = 0; slice < sliceCount; ++slice) {
		textureData[slice].pSysMem = pixels[slice].data();
		textureData[slice].SysMemPitch = GridSize * 4;
	}
	ComPtr<ID3D11Texture2D> texture;
	if (FAILED(device->CreateTexture2D(&textureDesc, textureData.data(), &texture)))
		return nullptr;
	D3D11_SHADER_RESOURCE_VIEW_DESC textureViewDesc{};
	textureViewDesc.Format = textureDesc.Format;
	textureViewDesc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2DARRAY;
	textureViewDesc.Texture2DArray.MipLevels = 1;
	textureViewDesc.Texture2DArray.ArraySize = sliceCount;
	if (FAILED(device->CreateShaderResourceView(texture.Get(), &textureViewDesc, &resources->weights)))
		return nullptr;

	D3D11_BUFFER_DESC bufferDesc{ sizeof(QuadData), D3D11_USAGE_IMMUTABLE, D3D11_BIND_SHADER_RESOURCE, 0, D3D11_RESOURCE_MISC_BUFFER_STRUCTURED, sizeof(QuadData) };
	D3D11_SUBRESOURCE_DATA bufferData{ &data, 0, 0 };
	ComPtr<ID3D11Buffer>   buffer;
	if (FAILED(device->CreateBuffer(&bufferDesc, &bufferData, &buffer)))
		return nullptr;
	D3D11_SHADER_RESOURCE_VIEW_DESC bufferViewDesc{};
	bufferViewDesc.Format = DXGI_FORMAT_UNKNOWN;
	bufferViewDesc.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
	bufferViewDesc.Buffer.NumElements = 1;
	if (FAILED(device->CreateShaderResourceView(buffer.Get(), &bufferViewDesc, &resources->data)))
		return nullptr;
	return resources;
}

// two-step heal (CS): first pick each quad's extra layers, publish them, then heal again restricted to layers every sharer can draw
void LandscapeSeamsFeature::Rebuild(const std::vector<QuadKey>& a_keys)
{
	std::vector<Healed> pending;
	pending.reserve(a_keys.size());
	{
		const std::unique_lock lock(mutex);
		for (const auto& key : a_keys) {
			const auto it = quads.find(key);
			if (it == quads.end() || !it->second.grid || !it->second.geometry)
				continue;
			auto& quad = it->second;
			auto& healed = pending.emplace_back();
			healed.key = key;
			healed.generation = ++quad.generation;
			healed.pbr = quad.pbr;
		}
	}
	{
		const std::shared_lock lock(mutex);
		for (auto& healed : pending) {
			const auto it = quads.find(healed.key);
			if (it != quads.end() && it->second.grid && it->second.generation == healed.generation)
				Heal(healed.key, it->second, healed, true);
		}
	}
	{
		const std::unique_lock lock(mutex);
		for (const auto& healed : pending) {
			const auto it = quads.find(healed.key);
			if (it == quads.end() || it->second.generation != healed.generation)
				continue;
			auto& quad = it->second;
			quad.renderable.fill(nullptr);
			std::copy(quad.slots.begin(), quad.slots.end(), quad.renderable.begin());
			std::copy_n(healed.extras.begin(), healed.extraCount, quad.renderable.begin() + EngineLayers);
		}
	}
	{
		const std::shared_lock lock(mutex);
		for (auto& healed : pending) {
			const auto it = quads.find(healed.key);
			if (it != quads.end() && it->second.grid && it->second.generation == healed.generation)
				Heal(healed.key, it->second, healed, false);
		}
	}
	std::vector<std::shared_ptr<Resources>> built(pending.size());
	for (size_t i = 0; i < pending.size(); ++i)
		if (pending[i].active)
			built[i] = CreateResources(pending[i]);
	{
		const std::unique_lock lock(mutex);
		for (size_t i = 0; i < pending.size(); ++i) {
			const auto it = quads.find(pending[i].key);
			if (it != quads.end() && it->second.generation == pending[i].generation)
				std::swap(it->second.resources, built[i]);
		}
	}
}

void LandscapeSeamsFeature::RebuildAll()
{
	std::vector<QuadKey> keys;
	{
		const std::shared_lock lock(mutex);
		keys.reserve(loadedQuads.size());
		for (const auto& entry : loadedQuads)
			keys.push_back(entry.second);
	}
	Rebuild(keys);
}

void LandscapeSeamsFeature::LandSetup(RE::TESObjectLAND* a_land)
{
	if (failed || !TruePBR::Get().hooksInstalled || a_land == nullptr || a_land->loadedData == nullptr || a_land->parentCell == nullptr)
		return;
	auto* cell = a_land->parentCell;
	if (!cell->IsExteriorCell())
		return;
	const auto* coordinates = cell->GetCoordinates();
	const auto* worldSpace = cell->GetRuntimeData().worldSpace;
	if (coordinates == nullptr || worldSpace == nullptr)
		return;

	struct LoadedQuad
	{
		QuadKey key;
		Quad    quad;
	};
	std::vector<LoadedQuad> loadedNow;
	loadedNow.reserve(4);
	const bool pbr = TruePBR::Get().IsPBRLand(a_land);
	for (uint32_t quadIndex = 0; quadIndex < 4; ++quadIndex) {
		auto* geometry = GetQuadGeometry(a_land, quadIndex);
		if (geometry == nullptr)
			continue;
		auto& entry = loadedNow.emplace_back();
		entry.key = { worldSpace->GetFormID(), coordinates->cellX * 2 + static_cast<int32_t>(quadIndex & 1), coordinates->cellY * 2 + static_cast<int32_t>(quadIndex >> 1) };
		ReadQuad(a_land, quadIndex, entry.quad);
		geometry->IncRefCount();
		entry.quad.geometry = geometry;
		entry.quad.pbr = pbr;
	}
	if (loadedNow.empty())
		return;

	std::vector<QuadKey>                    keys;
	std::vector<std::shared_ptr<Resources>> staleResources;  // released after the lock
	keys.reserve(36);
	{
		const std::unique_lock lock(mutex);
		const uint32_t         worldSpaceID = worldSpace->GetFormID();
		if (worldSpaceID != currentWorldSpace) {
			currentWorldSpace = worldSpaceID;
			std::erase_if(quads, [&](const auto& a_entry) { return a_entry.first.worldSpace != worldSpaceID && a_entry.second.geometry == nullptr; });
		}
		for (auto& entry : loadedNow) {
			auto& quad = quads[entry.key];
			if (quad.geometry != nullptr) {
				loadedQuads.erase(quad.geometry);
				retiredGeometry.push_back(quad.geometry);
			}
			loadedQuads[entry.quad.geometry] = entry.key;
			quad.slots = entry.quad.slots;
			quad.renderable.fill(nullptr);
			std::copy(quad.slots.begin(), quad.slots.end(), quad.renderable.begin());
			quad.border = entry.quad.border;
			quad.grid = std::move(entry.quad.grid);
			quad.geometry = entry.quad.geometry;
			quad.pbr = entry.quad.pbr;
			staleResources.push_back(std::move(quad.resources));
			keys.push_back(entry.key);
		}
		for (const auto& entry : loadedNow)
			for (int dy = -2; dy <= 2; ++dy)
				for (int dx = -2; dx <= 2; ++dx) {
					if (dx == 0 && dy == 0)
						continue;
					const QuadKey neighbourKey{ entry.key.worldSpace, entry.key.x + dx, entry.key.y + dy };
					if (std::find(keys.begin(), keys.end(), neighbourKey) != keys.end())
						continue;
					const auto it = quads.find(neighbourKey);
					if (it != quads.end() && it->second.grid && it->second.geometry)
						keys.push_back(neighbourKey);
				}
	}
	Rebuild(keys);
}

void LandscapeSeamsFeature::Sweep()
{
	std::vector<RE::BSGeometry*>            released;
	std::vector<std::shared_ptr<Resources>> releasedResources;
	{
		const std::unique_lock lock(mutex, std::try_to_lock);
		if (!lock.owns_lock())
			return;
		released.swap(retiredGeometry);
		for (auto it = loadedQuads.begin(); it != loadedQuads.end();) {
			const auto quadIt = quads.find(it->second);
			if (quadIt == quads.end()) {
				it = loadedQuads.erase(it);
				continue;
			}
			auto& quad = quadIt->second;
			if (quad.geometry == nullptr || quad.geometry != it->first) {
				it = loadedQuads.erase(it);
				continue;
			}
			if (quad.geometry->GetRefCount() <= 1) {
				released.push_back(quad.geometry);
				releasedResources.push_back(std::move(quad.resources));
				quad.geometry = nullptr;
				quad.grid.reset();
				++quad.generation;
				it = loadedQuads.erase(it);
				continue;
			}
			++it;
		}
	}
	for (auto* geometry : released)
		geometry->DecRefCount();
}

namespace LandscapeSeams
{
	void OnLandSetup(RE::TESObjectLAND* a_land) { LandscapeSeamsFeature::Self().LandSetup(a_land); }
	bool Blended(RE::BSGeometry* a_geometry) { return LandscapeSeamsFeature::Self().IsBlended(a_geometry); }
	void Bind(const RE::BSRenderPass* a_pass)
	{
		if (a_pass && a_pass->shader && a_pass->shader->shaderType.get() == RE::BSShader::Type::Lighting &&
			((a_pass->passEnum - 0x4800002Du) & kFlag) != 0)
			LandscapeSeamsFeature::Self().Bind(a_pass->geometry);
	}
}
