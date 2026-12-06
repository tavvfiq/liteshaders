// SharedData fill: a reduced port of Bottled Shaders State::UpdateSharedData (State.cpp there).
// Only the fields the vanilla-replica paths use with every CS feature off are computed; the rest
// keep neutral values (PreExposure 1, HDRData 0, celestial colors 0).
#include "SharedData.h"
#include "Features/Terrain.h"

#include "D3D.h"
#include "Features/LinearLighting.h"
#include "Features/ReverseZ.h"

bool ERTemporalAA_Active();  // Features/ERTemporalAA.cpp: the engine jitters for ER Temporal AA this frame

namespace
{
	bool g_gameTAA = true;  // bUseTAA:Display, read each frame (UpdateShared); features hold their per-frame noise still without it
	ComPtr<ID3D11Buffer> g_permutationCB, g_sharedCB, g_featureCB, g_frameCB, g_liteCB;

	// b6 FeatureData CPU mirror (features write their CS struct via SetFeatureData), uploaded when dirty
	std::vector<std::uint8_t> g_featureMirror;
	bool g_featureDirty = true;

	// b13 LiteShaders tunables (SetLiteParams): CPU mirror, uploaded when dirty
	std::array<std::uint8_t, SharedData::kLiteCBSize> g_liteMirror{};
	bool g_liteDirty = true;

	// PS t46-t49 SSGI views (SetSSGIViews); the feature owns them and clears them before releasing
	std::array<ID3D11ShaderResourceView*, 4> g_ssgiViews{};
	ID3D11ShaderResourceView*                g_eraoView = nullptr;  // PS t59 (SetERAOView)
	std::array<ID3D11ShaderResourceView*, 6> g_ergiViews{};         // PS t24-t29 (SetERGIViews)
	std::array<ID3D11ShaderResourceView*, 2> g_erfogViews{};  // PS t57 integrated, t58 injected (SetERFogViews)
	std::array<ID3D11ShaderResourceView*, 7> g_snowViews{};   // PS t38-t44 (SetSnowCoverViews)
	ID3D11ShaderResourceView*                g_causticsView = nullptr;  // PS t65 (SetWaterCausticsView)
	ID3D11ShaderResourceView*                g_terrainShadowView = nullptr;  // PS t60 (SetTerrainShadowView)
	std::array<ID3D11ShaderResourceView*, 3> g_llfViews{};         // PS t35-t37 (SetLLFResources)
	ID3D11Buffer*                            g_llfStrictCB = nullptr;  // PS b3
	std::array<ID3D11ShaderResourceView*, 2> g_llfShadowViews{};      // PS t102-t103 (SetLLFLocalShadowViews)

	// PerFrame snapshot: 45 float4 registers (Common/FrameBuffer.hlsli c0..c44)
	constexpr std::size_t kFrameBytes = 45 * 16;
	std::array<std::uint8_t, kFrameBytes> g_frameCache{};
	bool g_frameValid = false;
	std::uint32_t g_frameStamp = ~0u;  // g_frame at the last snapshot
	// the engine's latest PerFrame upload of any view (CS frameBufferCached), forward convention
	std::array<std::uint8_t, kFrameBytes> g_lastUpload{};
	std::uint32_t g_lastUploadStamp = ~0u;
	SharedData::WorldUploadStats g_worldStats;
	std::array<std::uint8_t, 64> g_worldFirstVP{}, g_worldPrevVP{};
	constexpr std::size_t kViewProjOffset = 12 * 16;  // FrameBuffer c12 (view-projection, unjittered)
	void* g_frameMapped = nullptr;

	SharedData::SharedDataCB g_current{};  // last b5 upload (SharedData::Current)

	ID3D11Buffer* EnginePerFrame()
	{
		static auto perFrame = REL::Relocation<ID3D11Buffer**>(REL::RelocationID(524768, 411384));
		return *perFrame.get();
	}
	SharedData::PermutationCB g_uploaded{};
	bool g_uploadedValid = false;
	std::uint32_t g_frame = 0;
	std::uint32_t g_sharedFrame = ~0u;
	std::chrono::steady_clock::time_point g_start = std::chrono::steady_clock::now();

	ComPtr<ID3D11Buffer> MakeCB(UINT a_size, D3D11_USAGE a_usage, const void* a_init = nullptr)
	{
		D3D11_BUFFER_DESC desc{};
		desc.ByteWidth = a_size;
		desc.Usage = a_usage;
		desc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
		desc.CPUAccessFlags = a_usage == D3D11_USAGE_DYNAMIC ? D3D11_CPU_ACCESS_WRITE : 0;
		ComPtr<ID3D11Buffer> buffer;
		if (a_usage == D3D11_USAGE_IMMUTABLE || a_usage == D3D11_USAGE_DEFAULT) {
			std::vector<std::uint8_t> zero(a_size, 0);
			D3D11_SUBRESOURCE_DATA init{ a_init ? a_init : zero.data(), 0, 0 };
			D3D::device->CreateBuffer(&desc, &init, &buffer);
		} else {
			D3D::device->CreateBuffer(&desc, nullptr, &buffer);
		}
		return buffer;
	}

	template <class T>
	void Upload(ID3D11Buffer* a_buffer, const T& a_data)
	{
		D3D11_MAPPED_SUBRESOURCE mapped{};
		if (a_buffer && SUCCEEDED(D3D::context->Map(a_buffer, 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) {
			std::memcpy(mapped.pData, &a_data, sizeof(T));
			D3D::context->Unmap(a_buffer, 0);
		}
	}

	void UploadBytes(ID3D11Buffer* a_buffer, const void* a_data, std::size_t a_size)
	{
		D3D11_MAPPED_SUBRESOURCE mapped{};
		if (a_buffer && SUCCEEDED(D3D::context->Map(a_buffer, 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) {
			std::memcpy(mapped.pData, a_data, a_size);
			D3D::context->Unmap(a_buffer, 0);
		}
	}

	bool IsInterior()
	{
		auto* tes = RE::TES::GetSingleton();
		if (tes && !tes->interiorCell) {
			if (auto* ws = tes->GetRuntimeData2().worldSpace) {
				if (!ws->flags.any(RE::TESWorldSpace::Flag::kNoSky, RE::TESWorldSpace::Flag::kFixedDimensions))
					return false;
			}
		}
		return true;
	}

	// DALC (directional ambient: 6 axis colors stored as a 3x3 + translate) -> L1 spherical harmonics.
	// Same math as CS SphericalHarmonics::DALCToSH.
	void DalcToSH(const RE::NiTransform& a_dalc, SharedData::SharedDataCB& a_out)
	{
		const auto& m = a_dalc.rotate;
		const auto& t = a_dalc.translate;
		const float colors[6][3] = {
			{ m.entry[0][0] + t.x, m.entry[1][0] + t.y, m.entry[2][0] + t.z },
			{ -m.entry[0][0] + t.x, -m.entry[1][0] + t.y, -m.entry[2][0] + t.z },
			{ m.entry[0][1] + t.x, m.entry[1][1] + t.y, m.entry[2][1] + t.z },
			{ -m.entry[0][1] + t.x, -m.entry[1][1] + t.y, -m.entry[2][1] + t.z },
			{ m.entry[0][2] + t.x, m.entry[1][2] + t.y, m.entry[2][2] + t.z },
			{ -m.entry[0][2] + t.x, -m.entry[1][2] + t.y, -m.entry[2][2] + t.z },
		};
		const float dirs[6][3] = { { 1, 0, 0 }, { -1, 0, 0 }, { 0, 1, 0 }, { 0, -1, 0 }, { 0, 0, 1 }, { 0, 0, -1 } };
		constexpr float weight = (4.0f * 3.14159265358979f) / 6.0f;
		constexpr float c0 = 0.28209479177387814f, c1 = 0.48860251190291992f;
		float sh[3][4]{};
		for (int i = 0; i < 6; ++i) {
			const float basis[4] = { c0, -c1 * dirs[i][1], c1 * dirs[i][2], -c1 * dirs[i][0] };
			for (int ch = 0; ch < 3; ++ch)
				for (int k = 0; k < 4; ++k)
					sh[ch][k] += basis[k] * colors[i][ch] * weight;
		}
		a_out.AmbientSHR = { sh[0][0], sh[0][1], sh[0][2], sh[0][3] };
		a_out.AmbientSHG = { sh[1][0], sh[1][1], sh[1][2], sh[1][3] };
		a_out.AmbientSHB = { sh[2][0], sh[2][1], sh[2][2], sh[2][3] };
	}

	// One b5 WaterData tile: port of Bottled Util::TryGetWaterData (src/Utils/Game.cpp). Runtime only: the loaded cell at
	// main-camera eye + offset (TES::GetCell, null outside the loaded grid). xyz = average of the cell water's (or the worldspace
	// water's) deep and shallow colour x the weather's water multiplier; w = cell water height - eye z
	// (GetExteriorWaterHeight: -NI_INFINITY without water). No cell = (1, 1, 1, -FLT_MAX), Bottled's "no water".
	SharedData::float4 TryGetWaterData(float a_offsetX, float a_offsetY)
	{
		const SharedData::float4 none{ 1.0f, 1.0f, 1.0f, -FLT_MAX };
		auto*                    shadowState = RE::BSGraphics::RendererShadowState::GetSingleton();
		auto*                    tes = RE::TES::GetSingleton();
		if (!shadowState || !tes)
			return none;
		// main camera eye, the camera Lighting / grass shade with (CameraPosAdjust). Not posAdjust: UpdateShared runs at the
		// frame's first draw, which can be the water-reflection camera (eye mirrored under the water: the height came out
		// above the main camera, caustics / wetness on dry ground, worse the steeper the third-person camera looks down)
		// or the sun shadow camera (other cell grid). posAdjust is the fallback before the camera exists.
		auto position = shadowState->GetRuntimeData().posAdjust.getEye();
		if (const auto* camera = RE::Main::WorldRootCamera())
			position = camera->world.translate;
		position.x += a_offsetX;
		position.y += a_offsetY;
		auto* cell = tes->GetCell(position);
		if (!cell)
			return none;

		const auto waterColor = [](const RE::TESWaterForm* a_water) {
			const auto& d = a_water->data;
			return SharedData::float4{ (d.deepWaterColor.red + d.shallowWaterColor.red) / 255.0f * 0.5f,
				(d.deepWaterColor.green + d.shallowWaterColor.green) / 255.0f * 0.5f,
				(d.deepWaterColor.blue + d.shallowWaterColor.blue) / 255.0f * 0.5f, 0.0f };
		};
		SharedData::float4 data = none;
		const auto*        extraWater = cell->extraList.GetByType<RE::ExtraCellWaterType>();
		if (extraWater && extraWater->water)
			data = waterColor(extraWater->water);
		else if (auto* ws = tes->GetRuntimeData2().worldSpace; ws && ws->worldWater)
			data = waterColor(ws->worldWater);
		if (auto* sky = RE::Sky::GetSingleton()) {
			const auto& m = sky->skyColor[RE::TESWeather::ColorTypes::kWaterMultiplier];
			data.x *= m.red;
			data.y *= m.green;
			data.z *= m.blue;
		}
		data.w = cell->GetExteriorWaterHeight() - position.z;
		return data;
	}

	void UpdateShared()
	{
		SharedData::SharedDataCB data{};

		auto& sm = RE::BSShaderManager::State::GetSingleton();
		if (auto* ssn = sm.shadowSceneNode[0]) {
			if (auto* sun = ssn->GetRuntimeData().sunLight; sun && sun->light) {
				if (auto* dir = skyrim_cast<RE::NiDirectionalLight*>(sun->light.get())) {
					const auto& rd = dir->GetLightRuntimeData();
					const auto& d = dir->GetWorldDirection();
					float len = std::sqrt(d.x * d.x + d.y * d.y + d.z * d.z);
					len = len > 0 ? len : 1;
					data.DirLightDirection = { -d.x / len, -d.y / len, -d.z / len, 0 };
					// CS State::UpdateSharedData: colour (working space under Linear Lighting) x fade x the
					// ImageSpace HDR sunlight scale; alpha = that intensity
					const auto color = LinearLighting::LightColor(dir);
					const float intensity = rd.fade * LinearLighting::SunlightScale();
					data.DirLightColor = { color.red * intensity, color.green * intensity, color.blue * intensity, intensity };
				}
			}
		}
		DalcToSH(sm.directionalAmbientTransform, data);

		// SunDirection = the sun disc (the directional light is the moon at night and is clamped near the
		// horizon). Same source as CS SkySync: sun root world translate relative to the sky root.
		if (auto* sky = RE::Sky::GetSingleton(); sky && sky->root && sky->sun && sky->sun->root) {
			auto d = sky->sun->root->world.translate - sky->root->world.translate;
			if (d.Unitize() > 1e-6f)
				data.SunDirection = { d.x, d.y, d.z, 0 };
		}

		// camera near/far: same globals CS reads (Util::GetCameraData)
		static auto* cameraNear = reinterpret_cast<float*>(REL::RelocationID(517032, 403540).address() + 0x40);
		static auto* cameraFar = reinterpret_cast<float*>(REL::RelocationID(517032, 403540).address() + 0x44);
		data.CameraData = { *cameraFar, *cameraNear, *cameraFar - *cameraNear, *cameraFar * *cameraNear };

		auto* gs = RE::BSGraphics::State::GetSingleton();
		const float w = gs ? static_cast<float>(gs->screenWidth) : static_cast<float>(D3D::width);
		const float h = gs ? static_cast<float>(gs->screenHeight) : static_cast<float>(D3D::height);
		data.BufferDim = { w, h, w > 0 ? 1.0f / w : 0, h > 0 ? 1.0f / h : 0 };

		data.Timer = std::chrono::duration<float>(std::chrono::steady_clock::now() - g_start).count();
		// Per-frame screen noise (shadow PCF rotation, IGN dithers) assumes temporal AA blends it; with the game's TAA off
		// it shows as single-frame specks (user video 08-36-19, TLP bUseTAA=0). Hold the pattern still then.
		// FrameCountAlwaysActive keeps counting: Skylighting's probe update cycles through it.
		static RE::Setting* taa = nullptr;
		if (!taa)
			if (auto* prefs = RE::INIPrefSettingCollection::GetSingleton())
				taa = prefs->GetSetting("bUseTAA:Display");
		// ER Temporal AA drives the engine's TAA itself (bUseTAA may stay 0): it averages the noise like the game's TAA would
		const bool temporalAA = !taa || taa->data.b || ERTemporalAA_Active();
		g_gameTAA = temporalAA;
		data.FrameCount = temporalAA ? g_frame : 0;
		data.FrameCountAlwaysActive = g_frame;
		if (static bool lastTAA = true; temporalAA != lastTAA) {
			lastTAA = temporalAA;
			logger::info("shared data: game TAA {}, per-frame shader noise {}", temporalAA ? "on" : "off", temporalAA ? "animated" : "held still");
		}
		data.InInterior = IsInterior();
		data.HasDirectionalShadows = !data.InInterior;
		if (auto* sky = RE::Sky::GetSingleton())
			data.HideSky = sky->flags.any(RE::Sky::Flags::kHideSky);
		if (auto* ui = RE::UI::GetSingleton())
			data.InMapMenu = ui->IsMenuOpen(RE::MapMenu::MENU_NAME);
		data.WaterSystemHeight = -RE::NI_INFINITY;
		// 5x5 water tiles around the eye, one per exterior cell (Bottled State::UpdateSharedData): tile (i + 2) + (k + 2) * 5
		// = the cell at eye + (i, k) * 4096. Common/SharedData.hlsli GetWaterData blends them (shore wetness, caustics,
		// snow / skylight water tests). Exterior worldspace only (Bottled fills it on its in-world pass; an interior gives
		// no water tile there either: GetExteriorWaterHeight is -NI_INFINITY for interior cells).
		auto*      tes = RE::TES::GetSingleton();
		const bool exterior = tes && !tes->interiorCell && tes->GetRuntimeData2().worldSpace;
		for (int i = -2; i <= 2; i++)
			for (int k = -2; k <= 2; k++)
				data.WaterData[(i + 2) + (k + 2) * 5] = exterior ? TryGetWaterData(static_cast<float>(i) * 4096.0f, static_cast<float>(k) * 4096.0f) : SharedData::float4{ 1, 1, 1, -FLT_MAX };
		// log the number of cells with water when it changes (cell / worldspace change), not every frame
		static int lastWaterTiles = -1;
		const int  waterTiles = static_cast<int>(std::ranges::count_if(data.WaterData, [](const SharedData::float4& t) { return t.w > -1e9f; }));
		if (waterTiles != lastWaterTiles) {
			lastWaterTiles = waterTiles;
			logger::info("shared data: water tiles {} of 25 ({})", waterTiles, exterior ? "exterior" : "not in an exterior worldspace");
		}

		Upload(g_sharedCB.Get(), data);
		g_current = data;
	}
}

namespace
{
	// b6 FeatureData as CS uploads it with no CS feature loaded (FeatureBuffer.cpp GetFeatureBufferData).
	// Zero is NOT neutral for every struct: the replica shaders multiply all light by the Linear Lighting
	// multipliers and LOD color by the LOD Blending brightness, so zeros render the world black.
	// Offsets come from fxc reflection of Common/SharedData.hlsli; tools/compile_test.py fails if they move.
	// Structs not listed here are zero in CS too (ENB/Effects11 returns {} when not loaded).
	std::vector<std::uint8_t> NeutralFeatureData(std::size_t a_size)
	{
		std::vector<std::uint8_t> data(a_size, 0);
		const auto put = [&](std::size_t a_offset, std::initializer_list<float> a_values) {
			std::memcpy(data.data() + a_offset, a_values.begin(), a_values.size() * sizeof(float));
		};
		// GrassLightingSettings @0 (Bottled GrassLighting defaults): read by both RunGrass PS paths (the replica's
		// non-PBR path too; solid grass objects skip SSS / canopy, 0.32.5): glossiness, specular, SSS amount, override (uint 0), basic brightness, complex threshold,
		// mid / far LOD brightness, PBR wrap, SSS balance, canopy occlusion, clump shading
		put(0, { 20.0f, 0.5f, 1.0f, 0.0f, 1.0f, 0.03f, 1.0f, 1.0f, 0.5f, 1.0f, 0.5f, 0.5f });
		// VolumetricLightingSettings @2320: god-ray gain 0, exponent 1 (pow(0, 0) would be NaN in the replica generate CS)
		put(2320, { 0.0f, 1.0f });
		// LODBlendingSettings @736: brightness x3, DisableTerrainVertexColors (uint 0), gamma x3
		put(736, { 1.0f, 1.0f, 1.0f, 0.0f, 1.0f, 1.0f, 1.0f });
		// LinearLightingSettings @944 (LinearLighting::GetCommonBufferData, feature not loaded):
		// isMainOrLoadingMenu stays 0 (only the unreplaced ISHDR reads it)
		const float diffuseGamma = 2.2f, white = 1.0f, mid = 0.2871746f;
		const float midpoint = std::pow(0.5f, diffuseGamma);
		const float diffuseCurve = mid * (1.0f - midpoint) / (midpoint * (white - mid));
		put(948, { diffuseGamma,
					 1.0f, 1.0f, 1.0f, 1.0f, 1.0f,         // directional, point, ambient, glowmap, effectLighting
					 1.0f, 1.0f, 1.0f, 1.0f, 1.0f, 1.0f,   // membrane, blood, projected, deferred, other, particle
					 1.0f, 1.0f, 1.0f,                     // lightSprite, fire, fireCurve
					 diffuseCurve, white, 1.0f });         // diffuseCurve, diffuseWhiteReflectance, waterGamma
		// PostProcessingSettings @2640: EnableFire 0, fire/light-sprite intensity and curve 1
		put(2644, { 1.0f, 1.0f, 1.0f, 1.0f });
		return data;
	}
}

namespace SharedData
{
	void Setup()
	{
		g_permutationCB = MakeCB(sizeof(PermutationCB), D3D11_USAGE_DYNAMIC);
		g_sharedCB = MakeCB(sizeof(SharedDataCB), D3D11_USAGE_DYNAMIC);
		// D3D11 maximum constant buffer size (4096 float4), filled with CS's "no feature loaded" values
		if (g_featureMirror.empty())
			g_featureMirror = NeutralFeatureData(4096 * 16);
		g_featureCB = MakeCB(4096 * 16, D3D11_USAGE_DYNAMIC);
		g_featureDirty = true;
		g_frameCB = MakeCB(static_cast<UINT>(kFrameBytes), D3D11_USAGE_DYNAMIC);
		g_liteCB = MakeCB(static_cast<UINT>(kLiteCBSize), D3D11_USAGE_DYNAMIC);
		g_liteDirty = true;
		if (!g_permutationCB || !g_sharedCB || !g_featureCB || !g_liteCB)
			logger::error("shared data: constant buffer creation failed");
		else
			logger::info("shared data: b4 {} B, b5 {} B, b6 {} B, b13 {} B", sizeof(PermutationCB), sizeof(SharedDataCB), 4096 * 16, kLiteCBSize);
	}

	ID3D11ShaderResourceView* DefaultSceneDepth();
	bool g_sunDepthBound = false;  // review CORE-4: set by BindSunGlareVS, cleared by EndSunGlareDepth / Bind (render thread)

	void Bind()
	{
		if (!g_sharedCB)
			return;
		ID3D11Buffer* buffers[] = { g_permutationCB.Get(), g_sharedCB.Get(), g_featureCB.Get() };
		D3D::context->PSSetConstantBuffers(4, 3, buffers);
		D3D::context->CSSetConstantBuffers(5, 2, buffers + 1);
		ID3D11Buffer* lite = g_liteCB.Get();
		D3D::context->VSSetConstantBuffers(13, 1, &lite);
		D3D::context->PSSetConstantBuffers(13, 1, &lite);
		auto* depth = DefaultSceneDepth();
		D3D::context->PSSetShaderResources(17, 1, &depth);
		g_sunDepthBound = false;  // the default is back (ResetState / first draw)
		D3D::context->PSSetShaderResources(kSSGISlot, static_cast<UINT>(g_ssgiViews.size()), g_ssgiViews.data());
		D3D::context->PSSetShaderResources(kERAOSlot, 1, &g_eraoView);
		D3D::context->PSSetShaderResources(kERGISlot, static_cast<UINT>(g_ergiViews.size()), g_ergiViews.data());
		D3D::context->PSSetShaderResources(kERFogSlot, 2, g_erfogViews.data());
		D3D::context->PSSetShaderResources(kSnowCoverSlot, static_cast<UINT>(g_snowViews.size()), g_snowViews.data());
		D3D::context->PSSetShaderResources(kLLFSlot, static_cast<UINT>(g_llfViews.size()), g_llfViews.data());
		D3D::context->PSSetShaderResources(kLLFLocalShadowSlot, static_cast<UINT>(g_llfShadowViews.size()), g_llfShadowViews.data());
		D3D::context->PSSetShaderResources(kWaterCausticsSlot, 1, &g_causticsView);
		D3D::context->PSSetShaderResources(kTerrainShadowSlot, 1, &g_terrainShadowView);
		D3D::context->PSSetConstantBuffers(3, 1, &g_llfStrictCB);
	}

	void SetTerrainShadowView(ID3D11ShaderResourceView* a_view)
	{
		g_terrainShadowView = a_view;
		if (D3D::context)
			D3D::context->PSSetShaderResources(kTerrainShadowSlot, 1, &g_terrainShadowView);
	}

	void SetWaterCausticsView(ID3D11ShaderResourceView* a_view)
	{
		g_causticsView = a_view;
		if (D3D::context)
			D3D::context->PSSetShaderResources(kWaterCausticsSlot, 1, &g_causticsView);
	}

	void SetSnowCoverViews(const std::array<ID3D11ShaderResourceView*, 7>& a_views)
	{
		g_snowViews = a_views;
		if (D3D::context)
			D3D::context->PSSetShaderResources(kSnowCoverSlot, static_cast<UINT>(g_snowViews.size()), g_snowViews.data());
	}

	void SetLLFResources(const std::array<ID3D11ShaderResourceView*, 3>& a_views, ID3D11Buffer* a_strictCB)
	{
		g_llfViews = a_views;
		g_llfStrictCB = a_strictCB;
		if (D3D::context) {
			D3D::context->PSSetShaderResources(kLLFSlot, static_cast<UINT>(g_llfViews.size()), g_llfViews.data());
			D3D::context->PSSetConstantBuffers(3, 1, &g_llfStrictCB);
		}
	}

	void SetLLFLocalShadowViews(const std::array<ID3D11ShaderResourceView*, 2>& a_views)
	{
		g_llfShadowViews = a_views;
		if (D3D::context)
			D3D::context->PSSetShaderResources(kLLFLocalShadowSlot, static_cast<UINT>(g_llfShadowViews.size()), g_llfShadowViews.data());
	}

	void SetERFogViews(ID3D11ShaderResourceView* a_injected, ID3D11ShaderResourceView* a_integrated)
	{
		g_erfogViews = { a_integrated, a_injected };
		if (D3D::context)
			D3D::context->PSSetShaderResources(kERFogSlot, 2, g_erfogViews.data());
	}

	void SetERGIViews(const std::array<ID3D11ShaderResourceView*, 6>& a_views)
	{
		g_ergiViews = a_views;
		if (D3D::context)
			D3D::context->PSSetShaderResources(kERGISlot, static_cast<UINT>(g_ergiViews.size()), g_ergiViews.data());
	}

	const std::array<ID3D11ShaderResourceView*, 2>& LLFLocalShadowViews() { return g_llfShadowViews; }

	std::array<ID3D11ShaderResourceView*, 6> ERGIViews() { return g_ergiViews; }
	ID3D11ShaderResourceView*                ERAOView() { return g_eraoView; }

	void SetERAOView(ID3D11ShaderResourceView* a_view)
	{
		g_eraoView = a_view;
		if (D3D::context)
			D3D::context->PSSetShaderResources(kERAOSlot, 1, &g_eraoView);
	}

	void SetSSGIViews(const std::array<ID3D11ShaderResourceView*, 4>& a_views)
	{
		g_ssgiViews = a_views;
		if (D3D::context)
			D3D::context->PSSetShaderResources(kSSGISlot, static_cast<UINT>(g_ssgiViews.size()), g_ssgiViews.data());
	}

	void OnDraw()
	{
		if (!g_sharedCB)
			return;
		if (g_sharedFrame != g_frame) {
			g_sharedFrame = g_frame;
			UpdateShared();
			if (g_liteDirty && g_liteCB) {
				g_liteDirty = false;
				Upload(g_liteCB.Get(), g_liteMirror);
			}
			if (g_featureDirty && g_featureCB) {
				g_featureDirty = false;
				UploadBytes(g_featureCB.Get(), g_featureMirror.data(), g_featureMirror.size());
			}
			Bind();  // re-assert slots once per frame in case something unbound them
		}
		if (!g_uploadedValid || !(g_uploaded == permutation)) {
			g_uploaded = permutation;
			g_uploadedValid = true;
			Upload(g_permutationCB.Get(), g_uploaded);
		}
	}

	WorldUploadStats WorldUploads() { return g_worldStats; }

	void OnFrameEnd()
	{
		g_worldStats = {};
		++g_frame;
	}

	void BindForPost(ID3D11ShaderResourceView* a_depth)
	{
		if (!g_sharedCB)
			return;
		// main-camera snapshot when we have one, else the engine buffer (standardized under Reverse-Z: the depth
		// handed to post passes is the forward copy)
		ID3D11Buffer* buffers[] = { g_permutationCB.Get(), g_sharedCB.Get(), g_featureCB.Get() };
		ID3D11Buffer* frame = MainCameraPerFrame();
		auto* c = D3D::context;
		c->PSSetConstantBuffers(4, 3, buffers);
		c->CSSetConstantBuffers(4, 3, buffers);
		c->PSSetConstantBuffers(12, 1, &frame);
		c->CSSetConstantBuffers(12, 1, &frame);
		c->PSSetShaderResources(17, 1, &a_depth);
		c->CSSetShaderResources(17, 1, &a_depth);
		ID3D11Buffer* lite = g_liteCB.Get();
		c->VSSetConstantBuffers(13, 1, &lite);
		c->PSSetConstantBuffers(13, 1, &lite);
	}

	void SetFeatureData(std::size_t a_offset, const void* a_data, std::size_t a_size)
	{
		if (g_featureMirror.empty())
			g_featureMirror = NeutralFeatureData(4096 * 16);
		if (!a_data || a_offset + a_size > g_featureMirror.size()) {
			logger::error("shared data: SetFeatureData [{}, +{}) outside b6", a_offset, a_size);
			return;
		}
		if (std::memcmp(g_featureMirror.data() + a_offset, a_data, a_size) == 0)
			return;
		std::memcpy(g_featureMirror.data() + a_offset, a_data, a_size);
		g_featureDirty = true;
	}

	// the main-camera snapshot (first world upload, standardized) in g_frameCB while it is fresh, else the engine buffer
	// (standardized copy under Reverse-Z)
	ID3D11Buffer* MainCameraPerFrame()
	{
		if (CameraAge() <= kMaxPostCameraAge && g_frameCB) {
			D3D11_MAPPED_SUBRESOURCE mapped{};
			if (SUCCEEDED(D3D::context->Map(g_frameCB.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) {
				std::memcpy(mapped.pData, g_frameCache.data(), kFrameBytes);
				D3D::context->Unmap(g_frameCB.Get(), 0);
				return g_frameCB.Get();
			}
		}
		return ReverseZ::ForwardPerFrame(EnginePerFrame());
	}

	void BindForCompute(bool a_mainCamera)
	{
		if (!g_sharedCB)
			return;
		if (g_featureDirty && g_featureCB) {
			g_featureDirty = false;
			UploadBytes(g_featureCB.Get(), g_featureMirror.data(), g_featureMirror.size());
		}
		ID3D11Buffer* buffers[] = { g_permutationCB.Get(), g_sharedCB.Get(), g_featureCB.Get() };
		D3D::context->CSSetConstantBuffers(4, 3, buffers);
		// standardized copy under Reverse-Z; a_mainCamera: the snapshot (review ER-1: the last upload can be another camera)
		ID3D11Buffer* frame = a_mainCamera ? MainCameraPerFrame() : ReverseZ::ForwardPerFrame(EnginePerFrame());
		D3D::context->CSSetConstantBuffers(12, 1, &frame);
	}

	void BindPerFramePS(bool a_mainCamera)
	{
		ID3D11Buffer* frame = a_mainCamera ? MainCameraPerFrame() : ReverseZ::ForwardPerFrame(EnginePerFrame());
		D3D::context->PSSetConstantBuffers(12, 1, &frame);
	}

	ID3D11Buffer* LiteCB() { return g_liteCB.Get(); }

	void FlushLiteParams()
	{
		if (g_liteDirty && g_liteCB && D3D::context) {
			g_liteDirty = false;
			Upload(g_liteCB.Get(), g_liteMirror);
		}
	}
	bool          InInterior() { return IsInterior(); }

	void SetLiteParams(const void* a_data, std::size_t a_size, std::size_t a_offset)
	{
		if (!a_data || a_offset >= kLiteCBSize)
			return;
		if (a_offset + a_size > kLiteCBSize) {
			logger::error("shared data: SetLiteParams [{}, +{}) exceeds the {} B b13 buffer; truncated", a_offset, a_size, kLiteCBSize);
			a_size = kLiteCBSize - a_offset;
		}
		if (std::memcmp(g_liteMirror.data() + a_offset, a_data, a_size) == 0)
			return;
		std::memcpy(g_liteMirror.data() + a_offset, a_data, a_size);
		g_liteDirty = true;
	}

	void OnContextMap(ID3D11Resource* a_resource, const D3D11_MAPPED_SUBRESOURCE* a_mapped)
	{
		if (a_mapped && a_resource && a_resource == EnginePerFrame())
			g_frameMapped = a_mapped->pData;
	}

	void OnContextUnmap(ID3D11Resource* a_resource)
	{
		if (!g_frameMapped || !a_resource || a_resource != EnginePerFrame())
			return;
		// render thread only (immediate context); copy before the engine's Unmap invalidates the pointer
		ReverseZ::OnPerFrameUnmap(g_frameMapped);  // Reverse-Z projection fixup + standardized copy (no-op when inactive)
		std::memcpy(g_lastUpload.data(), g_frameMapped, kFrameBytes);
		ReverseZ::Standardize(g_lastUpload.data());  // feeds LiteShaders' own passes: forward convention
		g_lastUploadStamp = g_frame;
		if (inMainWorld.load(std::memory_order_relaxed)) {
			const auto* vp = g_lastUpload.data() + kViewProjOffset;
			if (g_worldStats.uploads == 0)
				std::memcpy(g_worldFirstVP.data(), vp, 64);
			else if (std::memcmp(g_worldPrevVP.data(), vp, 64) != 0)
				++g_worldStats.cameraChanges;
			std::memcpy(g_worldPrevVP.data(), vp, 64);
			g_worldStats.lastDiffersFromFirst = std::memcmp(g_worldFirstVP.data(), vp, 64) != 0;
			// snapshot = the FIRST upload of the world pass (the main view). The engine re-uploads PerFrame several
			// times inside the pass and on some frames ends on another camera: post passes reconstructing distance
			// from the last one made ER Atmosphere's haze on far LOD flick between two levels (user video 03-27-48:
			// every brighter frame = "last differs from first", every darker one = "last = first")
			if (g_worldStats.uploads++ == 0) {
				g_frameCache = g_lastUpload;
				g_frameValid = true;
				g_frameStamp = g_frame;
			}
		}
		g_frameMapped = nullptr;
	}

	ID3D11ShaderResourceView* DefaultSceneDepth()
	{
		auto* renderer = RE::BSGraphics::Renderer::GetSingleton();
		auto* depth = d3d_cast<ID3D11ShaderResourceView>(renderer->GetDepthStencilData().depthStencils[RE::RENDER_TARGETS_DEPTHSTENCIL::kPOST_ZPREPASS_COPY].depthSRV);
		if (auto* blended = TerrainBlending::SceneDepth16())  // Terrain Blending: unorm blended depth, as the replica declares t17
			depth = blended;
		return depth;
	}

	void EndSunGlareDepth()
	{
		if (!g_sunDepthBound)
			return;
		ID3D11ShaderResourceView* none = nullptr;
		D3D::context->VSSetShaderResources(17, 1, &none);
		auto* depth = DefaultSceneDepth();
		D3D::context->PSSetShaderResources(17, 1, &depth);
		// D3D nulls the bind while that depth is still the writable DSV (review I-1): retry at the next non-sky draw
		ID3D11ShaderResourceView* held = nullptr;
		D3D::context->PSGetShaderResources(17, 1, &held);
		if (held)
			held->Release();
		g_sunDepthBound = depth && held != depth;
	}

	void BindSunGlareVS()
	{
		if (!g_sharedCB)
			return;
		ID3D11Buffer* buffers[] = { g_permutationCB.Get(), g_sharedCB.Get() };
		D3D::context->VSSetConstantBuffers(4, 2, buffers);
		// the sky draws with the z-prepass copy as DSV (an SRV of it would be nulled); kMAIN holds the same depth
		auto* renderer = RE::BSGraphics::Renderer::GetSingleton();
		auto* depth = d3d_cast<ID3D11ShaderResourceView>(renderer->GetDepthStencilData().depthStencils[RE::RENDER_TARGETS_DEPTHSTENCIL::kMAIN].depthSRV);
		D3D::context->VSSetShaderResources(17, 1, &depth);
		D3D::context->PSSetShaderResources(17, 1, &depth);  // sun-disc / moon depth reject (ExtraFlags IsSun/IsMoon)
		g_sunDepthBound = true;  // the first non-sky technique puts the default back (EndSunGlareDepth)
	}

	bool GameTAA() { return g_gameTAA; }

	std::uint32_t CameraAge()
	{
		return g_frameValid ? g_frame - g_frameStamp : ~0u;
	}

	bool CameraValidThisFrame()
	{
		return g_frameValid && g_frameStamp == g_frame;
	}

	bool PerFrameSnapshot(std::size_t a_offset, void* a_out, std::size_t a_size)
	{
		if (!CameraValidThisFrame() || !a_out || a_offset + a_size > kFrameBytes)
			return false;
		std::memcpy(a_out, g_frameCache.data() + a_offset, a_size);
		return true;
	}

	bool LastPerFrameUpload(std::size_t a_offset, void* a_out, std::size_t a_size)
	{
		if (g_lastUploadStamp != g_frame || !a_out || a_offset + a_size > kFrameBytes)
			return false;
		std::memcpy(a_out, g_lastUpload.data() + a_offset, a_size);
		return true;
	}

	const SharedDataCB& Current() { return g_current; }
}
