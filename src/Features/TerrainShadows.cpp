// Terrain Shadows: port of Bottled Shaders src/Features/TerrainShadows.cpp (GPL-3.0). Mountains cast sun shadows past
// the shadow-map range: a per-worldspace heightmap (xLODGen "<ws>.Terrain.HeightMap.W.S.E.N.zmin.zmax.dds" under
// textures\Terrain\<dir>, or Bottled's "<ws>.HeightMap.W.S.E.N.zblack.zwhite.zmin.zmax.dds" under textures\heightmaps)
// is swept along the sun direction by TerrainShadows/ShadowUpdate.cs.hlsl into a "shadow height" map (R16G16: upper /
// lower penumbra height per texel). Replaced shaders read it through Common/ShadowSampling.hlsli GetWorldShadow
// (TERRAIN_SHADOWS define, PS t60, b6 FeatureData.terraOccSettings).
// Differences from Bottled: the compute shader compiles on the pool (review LIGHT-1); a time jump (wait, sleep, fast
// travel, console / Papyrus GameHour) is detected from the sun direction itself instead of four event sinks and two
// engine hooks; the view goes through SharedData (re-bound after the engine's ResetState) and is published only once
// b6 carries the matching map's transform.
#include "D3D.h"
#include "Feature.h"
#include "PostProcess.h"
#include "ShaderCompiler.h"
#include "SharedData.h"

#include <charconv>
#include <directxtk/DDSTextureLoader.h>
#include <imgui.h>

namespace
{
	constexpr std::size_t kTerraOccOffset = 128;  // FeatureData.terraOccSettings (fxc; tools/compile_test.py)
	constexpr UINT        kUpdateLength = 128;    // pixels per strip: NTHREADS in ShadowUpdate.cs.hlsl
	// a sun move larger than this between two sweeps is a time jump: re-sweep the whole map in one frame. Normal time
	// moves the sun ~0.1 degree per second (timescale 20), a sweep takes ~30 frames.
	const float kJumpCos = std::cos(2.0f * 3.14159265f / 180.0f);

	// Common/SharedData.hlsli TerraOccSettings (Bottled TerrainShadows::PerFrame), 48 B
	struct PerFrame
	{
		std::uint32_t EnableTerrainShadow = 0;
		float         Scale[3]{};
		float         ZRange[2]{};
		float         Offset[2]{};
		float         ZBlur = 0;
		float         pad0[3]{};
	};
	static_assert(sizeof(PerFrame) == 48);

	// TerrainShadows/ShadowUpdate.cs.hlsl ShadowUpdateCB, 48 B
	struct UpdateCB
	{
		float         LightPxDir[2]{};
		float         LightDeltaZ[2]{};
		std::uint32_t StartPxCoord = 0;
		float         PxSize[2]{};
		float         BlendWeight = 0;
		float         PosRange[2]{};
		float         ZRange[2]{};
	};
	static_assert(sizeof(UpdateCB) == 48);

	// one heightmap file: world rectangle (game units), stored height range and the range shadows are encoded in
	struct HeightMap
	{
		std::string           worldspace;  // lower-case EditorID
		std::filesystem::path path;
		float                 pos0[3]{};  // west, north edge (texture u = 0, v = 0), min stored z
		float                 pos1[3]{};  // east, south edge, max stored z
		float                 zRange[2]{};
	};

	std::string Lower(std::string a_s)
	{
		std::ranges::transform(a_s, a_s.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
		return a_s;
	}

	// Bottled ParseHeightmapPath: cells are 4096 units, heights are stored in units of 8
	std::optional<HeightMap> ParseHeightmapName(const std::filesystem::path& a_path)
	{
		if (Lower(a_path.extension().string()) != ".dds")
			return std::nullopt;
		const std::string        stem = a_path.stem().string();
		std::vector<std::string> f;
		for (auto part : std::views::split(stem, '.'))
			f.emplace_back(part.begin(), part.end());
		const bool xlodgen = f.size() == 9 && Lower(f[1]) == "terrain" && Lower(f[2]) == "heightmap";
		const bool bottled = f.size() == 10 && Lower(f[1]) == "heightmap";
		if (!xlodgen && !bottled)
			return std::nullopt;
		const std::size_t first = xlodgen ? 3 : 2;
		int               v[8]{};
		for (std::size_t i = first; i < f.size(); ++i) {
			const auto& s = f[i];
			if (std::from_chars(s.data(), s.data() + s.size(), v[i - first]).ec != std::errc{})
				return std::nullopt;
		}
		HeightMap m;
		m.worldspace = Lower(f[0]);
		m.path = a_path;
		m.pos0[0] = v[0] * 4096.0f;        // W
		m.pos1[1] = v[1] * 4096.0f;        // S
		m.pos1[0] = (v[2] + 1) * 4096.0f;  // E
		m.pos0[1] = (v[3] + 1) * 4096.0f;  // N
		if (xlodgen) {
			m.pos0[2] = -32767 * 8.0f;
			m.pos1[2] = 32767 * 8.0f;
			m.zRange[0] = v[4] * 8.0f;
			m.zRange[1] = v[5] * 8.0f;
		} else {
			m.pos0[2] = v[4] * 8.0f;
			m.pos1[2] = v[5] * 8.0f;
			m.zRange[0] = v[6] * 8.0f;
			m.zRange[1] = v[7] * 8.0f;
		}
		if (m.pos1[0] <= m.pos0[0] || m.pos0[1] <= m.pos1[1] || m.zRange[1] <= m.zRange[0])
			return std::nullopt;
		return m;
	}

	// the worldspace whose land is drawn (a child using its parent's land data uses the parent's heightmap)
	RE::TESWorldSpace* TerrainWorldspace()
	{
		auto* tes = RE::TES::GetSingleton();
		auto* ws = tes ? tes->GetRuntimeData2().worldSpace : nullptr;
		while (ws && ws->parentWorld && ws->parentUseFlags.any(RE::TESWorldSpace::ParentUseFlag::kUseLandData))
			ws = ws->parentWorld;
		return ws;
	}

	RE::NiDirectionalLight* SunLight()
	{
		auto* node = RE::BSShaderManager::State::GetSingleton().shadowSceneNode[0];
		auto* sun = node ? node->GetRuntimeData().sunLight : nullptr;
		return sun ? skyrim_cast<RE::NiDirectionalLight*>(sun->light.get()) : nullptr;
	}
}

class TerrainShadows final : public Feature
{
public:
	TerrainShadows() { enabled = false; }  // opt-in until tested in game

	std::string_view Id() const override { return "TerrainShadows"; }
	std::string_view DisplayName() const override { return "Terrain Shadows"; }

	void DrawSettings() override
	{
		ImGui::Text("Status: %s", status);
		ImGui::Text("Heightmaps found: %zu", heightmaps.size());
		if (map)
			ImGui::Text("Loaded: %s (%u x %u)", map->path.filename().string().c_str(), width, height);
		ImGui::TextWrapped("Needs a terrain heightmap per worldspace: xLODGen output (textures\\Terrain\\<World>\\<World>.Terrain.HeightMap.*.dds) "
						   "or textures\\heightmaps\\<World>.HeightMap.*.dds. New files are found after a game restart.");
	}

	void ShaderDefines(std::vector<std::pair<std::string, std::string>>& a_out) const override { a_out.emplace_back("TERRAIN_SHADOWS", ""); }

	void SetupResources() override
	{
		ScanHeightmaps();
		if (!cb.Get())
			cb.Create(D3D::device);
	}

	// b6 every frame; the compile starts from the main menu on (review LIGHT-1), a failed first compile fails here
	void FrameBoundary() override
	{
		if (enabled && PollShaders() == PostProcess::AsyncComputeSet::State::kFailed && shaders.empty())
			return Fail("TerrainShadows/ShadowUpdate.cs.hlsl failed to compile, see the log");
		PerFrame data;
		if (enabled && map && shadowSRV) {
			data.EnableTerrainShadow = 1;
			const float range[3] = { map->pos1[0] - map->pos0[0], map->pos1[1] - map->pos0[1], map->pos1[2] - map->pos0[2] };
			for (int i = 0; i < 3; ++i)
				data.Scale[i] = 1.0f / range[i];
			// texel centres lie on terrain vertices anchored at the south-west corner (Bottled GetCommonBufferData)
			data.Offset[0] = -map->pos0[0] * data.Scale[0] + 0.5f / width;
			data.Offset[1] = -map->pos0[1] * data.Scale[1] - 0.5f / height;
			data.ZRange[0] = map->zRange[0];
			data.ZRange[1] = map->zRange[1];
			// one heightmap step of light descent, so the z blur spans about two texels in xy
			data.ZBlur = -0.5f * (update.LightDeltaZ[0] + update.LightDeltaZ[1]) * (map->zRange[1] - map->zRange[0]);
			b6Map = map;
		} else {
			b6Map = nullptr;
		}
		if (!enabled)
			Publish(false);
		SharedData::SetFeatureData(kTerraOccOffset, &data, sizeof(data));
	}

	void FailedFrameBoundary() override
	{
		Publish(false);
		const PerFrame off;
		SharedData::SetFeatureData(kTerraOccOffset, &off, sizeof(off));
	}

	// main world, before the opaque pass: load the worldspace's heightmap, sweep one strip (all of them after a load
	// or a sun jump), publish t60
	bool UsesPrepass() const override { return true; }

	void Prepass() override
	{
		switch (PollShaders()) {
		case PostProcess::AsyncComputeSet::State::kFailed:
			if (shaders.empty())
				throw std::runtime_error("TerrainShadows/ShadowUpdate.cs.hlsl failed to compile, see the log");
			break;
		case PostProcess::AsyncComputeSet::State::kCompiling:
			if (shaders.empty())
				return SetStatus("compiling");
			break;
		default:
			break;
		}
		// idle: t60 off, so a loaded map never shades another worldspace
		const auto idle = [this](const char* a_status) {
			Publish(false);
			SetStatus(a_status);
		};
		auto* ws = TerrainWorldspace();
		if (!ws)
			return idle("idle: no worldspace (interior)");
		const auto it = heightmaps.find(Lower(ws->GetFormEditorID()));
		if (it == heightmaps.end())
			return idle("idle: no heightmap for this worldspace");
		if (map != &it->second && !Load(it->second))
			return;

		auto* sun = SunLight();
		if (!sun)
			return idle("idle: no sun light");
		const auto& d = sun->GetWorldDirection();
		RE::NiPoint3 dir{ d.x, d.y, d.z };
		if (dir.z > 0)
			dir = -dir;
		const bool refresh = fresh || SunJumped(dir);
		UpdateShadow(dir, refresh);
		Publish(b6Map == map);  // b6 holds this map's transform from the last FrameBoundary on
		fresh = false;
		SetStatus("running");
	}

private:
	void ScanHeightmaps()
	{
		heightmaps.clear();
		try {
			ScanFolders();
		} catch (const std::exception& e) {  // directory_iterator increment throws on a vanished folder
			logger::warn("[{}] heightmap scan stopped: {}", Id(), e.what());
		}
		for (const auto& [ws, m] : heightmaps)
			logger::info("[{}] heightmap {}: {}", Id(), ws, m.path.filename().string());
		if (heightmaps.empty())
			logger::info("[{}] no heightmaps found (textures\\Terrain\\<World>\\*.Terrain.HeightMap.*.dds, textures\\heightmaps)", Id());
	}

	void ScanFolders()
	{
		std::error_code ec;
		const auto add = [&](const std::filesystem::path& a_file) {
			try {  // path::string() throws on a name the code page cannot represent: skip that file only
				if (auto m = ParseHeightmapName(a_file)) {
					if (heightmaps.contains(m->worldspace))
						logger::warn("[{}] {} has more than one heightmap, using {}", Id(), m->worldspace, a_file.filename().string());
					heightmaps[m->worldspace] = std::move(*m);
				}
			} catch (const std::exception&) {
				logger::warn("[{}] skipped a file with an unreadable name in {}", Id(), a_file.parent_path().string());
			}
		};
		// xLODGen: textures\Terrain\<worldspace>\<ws>.Terrain.HeightMap.*.dds
		for (const auto& dir : std::filesystem::directory_iterator(L"Data\\textures\\terrain", ec))
			if (dir.is_directory(ec))
				for (const auto& file : std::filesystem::directory_iterator(dir.path(), ec))
					add(file.path());
		// Bottled readme: textures\heightmaps\<ws>.HeightMap.*.dds
		for (const auto& file : std::filesystem::directory_iterator(L"Data\\textures\\heightmaps", ec))
			add(file.path());
	}

	// heightmap texture + the shadow-height target of the same size; the next sweep covers the whole map
	bool Load(const HeightMap& a_map)
	{
		Publish(false);  // the views below are about to be released
		map = nullptr;
		heightSRV.Reset();
		shadowSRV.Reset();
		shadowUAV.Reset();
		ComPtr<ID3D11Resource> res;
		if (FAILED(DirectX::CreateDDSTextureFromFileEx(D3D::device, a_map.path.c_str(), 0, D3D11_USAGE_IMMUTABLE, D3D11_BIND_SHADER_RESOURCE, 0,
				0, DirectX::DDS_LOADER_DEFAULT, &res, &heightSRV))) {
			logger::error("[{}] cannot load {}", Id(), a_map.path.string());
			SetStatus("error: heightmap failed to load");
			const std::string key = a_map.worldspace;  // a_map dies with the erase
			heightmaps.erase(key);                     // no retry every frame; a restart rescans
			return false;
		}
		ComPtr<ID3D11Texture2D> tex;
		D3D11_TEXTURE2D_DESC    desc{};
		if (FAILED(res.As(&tex)))
			throw std::runtime_error("TerrainShadows: heightmap is not a 2D texture");
		tex->GetDesc(&desc);
		width = desc.Width;
		height = desc.Height;
		const D3D11_TEXTURE2D_DESC sd{ width, height, 1, 1, DXGI_FORMAT_R16G16_UNORM, { 1, 0 }, D3D11_USAGE_DEFAULT,
			D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS, 0, 0 };
		ComPtr<ID3D11Texture2D> shadow;
		if (FAILED(D3D::device->CreateTexture2D(&sd, nullptr, &shadow)) || FAILED(D3D::device->CreateShaderResourceView(shadow.Get(), nullptr, &shadowSRV)) ||
			FAILED(D3D::device->CreateUnorderedAccessView(shadow.Get(), nullptr, &shadowUAV)))
			throw std::runtime_error("TerrainShadows: shadow height texture creation failed");
		map = &a_map;
		fresh = true;
		logger::info("[{}] loaded {} ({} x {})", Id(), a_map.path.filename().string(), width, height);
		return true;
	}

	// the sun moved more than a normal sweep's worth since the current sweep started
	bool SunJumped(const RE::NiPoint3& a_dir) const
	{
		const float len = a_dir.Length() * sweepDir.Length();
		return len <= 0.0f || a_dir.Dot(sweepDir) < kJumpCos * len;
	}

	// Bottled UpdateShadow: one 128-pixel strip per frame (blended 50 % with the last sweep), or every strip at once
	bool UpdateShadow(const RE::NiPoint3& a_dir, bool a_refresh)
	{
		if (a_refresh)
			updateIdx = 0;
		const float range[3] = { map->pos1[0] - map->pos0[0], map->pos1[1] - map->pos0[1], map->zRange[1] - map->zRange[0] };
		if (updateIdx == 0) {  // direction only changes at the start of a sweep
			sweepDir = a_dir;
			float px[2] = { a_dir.x / range[0] * width, a_dir.y / range[1] * height };
			if (px[0] == 0.0f && px[1] == 0.0f)
				px[0] = 1.0f;
			const bool alongX = std::abs(px[0]) >= std::abs(px[1]);
			const int  major = alongX ? 0 : 1;
			const UINT size = alongX ? width : height;
			signDir = px[major] > 0 ? 1 : -1;
			edgePxCoord = px[major] > 0 ? 0 : size - 1;
			px[1 - major] /= std::abs(px[major]);
			px[major] = static_cast<float>(signDir);
			maxUpdates = (size + kUpdateLength - 1) / kUpdateLength;
			update.LightPxDir[0] = px[0];
			update.LightPxDir[1] = px[1];

			// soft shadow: +-1 degree around the sun elevation
			const float elevation = std::atan2(-a_dir.z, std::hypot(a_dir.x, a_dir.y));
			const float soft = 3.14159265f / 180.0f;
			const float maxAngle = 3.14159265f * 0.5f - 1e-2f;
			const float upper = std::clamp(elevation - soft, 0.0f, maxAngle);
			const float lower = std::clamp(elevation + soft, 0.0f, maxAngle);
			const float step = std::hypot(px[0] * range[0] / width, px[1] * range[1] / height);
			update.LightDeltaZ[0] = -(step / range[2]) * std::tan(upper);
			update.LightDeltaZ[1] = -(step / range[2]) * std::tan(lower);
		}
		update.PxSize[0] = 1.0f / width;
		update.PxSize[1] = 1.0f / height;
		update.PosRange[0] = map->pos0[2];
		update.PosRange[1] = map->pos1[2];
		update.ZRange[0] = map->zRange[0];
		update.ZRange[1] = map->zRange[1];
		update.BlendWeight = a_refresh ? 1.0f : 0.5f;

		auto*                      c = D3D::context;
		ID3D11ShaderResourceView*  srv = heightSRV.Get();
		ID3D11UnorderedAccessView* uav = shadowUAV.Get();
		ID3D11Buffer*              buffer = cb.Get();
		Publish(false);  // the target is about to be a UAV
		c->CSSetShaderResources(0, 1, &srv);
		c->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);
		c->CSSetConstantBuffers(0, 1, &buffer);
		c->CSSetShader(shaders[0].Get(), nullptr, 0);
		const bool alongX = std::abs(update.LightPxDir[0]) >= std::abs(update.LightPxDir[1]);
		const UINT count = a_refresh ? maxUpdates : 1u;
		for (UINT i = 0; i < count; ++i) {
			update.StartPxCoord = static_cast<std::uint32_t>(static_cast<int>(edgePxCoord) + signDir * static_cast<int>(updateIdx * kUpdateLength));
			cb.Update(c, update);
			c->Dispatch(alongX ? height : width, 1, 1);
			updateIdx = (updateIdx + 1) % maxUpdates;
		}
		ID3D11ShaderResourceView*  noSrv = nullptr;
		ID3D11UnorderedAccessView* noUav = nullptr;
		ID3D11Buffer*              noBuffer = nullptr;
		c->CSSetShaderResources(0, 1, &noSrv);
		c->CSSetUnorderedAccessViews(0, 1, &noUav, nullptr);
		c->CSSetConstantBuffers(0, 1, &noBuffer);
		c->CSSetShader(nullptr, nullptr, 0);
		return true;
	}

	void Publish(bool a_on)
	{
		ID3D11ShaderResourceView* view = a_on ? shadowSRV.Get() : nullptr;
		if (view != published) {
			published = view;
			SharedData::SetTerrainShadowView(view);
		}
	}

	PostProcess::AsyncComputeSet::State PollShaders()
	{
		return compileSet.Poll(ShaderCompiler::Generation(), [] {
			return std::vector<ShaderCompiler::Request>{ { "Data\\Shaders\\TerrainShadows\\ShadowUpdate.cs.hlsl", "main", "cs_5_0", {} } };
		}, shaders);
	}

	void SetStatus(const char* a_status)
	{
		if (a_status != status)
			logger::info("[{}] {}", Id(), a_status);
		status = a_status;
	}

	std::unordered_map<std::string, HeightMap> heightmaps;  // lower-case worldspace EditorID -> file
	const HeightMap*                           map = nullptr;    // loaded into heightSRV / swept into shadowSRV
	const HeightMap*                           b6Map = nullptr;  // map whose transform the last FrameBoundary wrote
	bool                                       fresh = false;    // loaded, not swept yet
	UINT                                       width = 0, height = 0;
	ComPtr<ID3D11ShaderResourceView>           heightSRV, shadowSRV;
	ComPtr<ID3D11UnorderedAccessView>          shadowUAV;
	ID3D11ShaderResourceView*                  published = nullptr;  // what SharedData binds at t60

	UpdateCB                                 update;
	RE::NiPoint3                             sweepDir;  // sun direction of the current sweep
	UINT                                     updateIdx = 0, maxUpdates = 1, edgePxCoord = 0;
	int                                      signDir = 1;
	PostProcess::ConstantBuffer<UpdateCB>    cb;
	PostProcess::AsyncComputeSet             compileSet;  // review LIGHT-1: compiled on the pool
	std::vector<ComPtr<ID3D11ComputeShader>> shaders;     // [0] ShadowUpdate
	const char*                              status = "idle";
};

static Feature::Registrar<TerrainShadows> reg;
