// Heat Haze: the air shimmers above campfires, hearths, braziers and forges.
// Port of Bottled Shaders src/Features/HeatHaze.cpp/.h (GPL-3.0) with its unchanged HLSL (Data\Shaders\HeatHaze\
// HeatHazeVS.hlsl / HeatHazePS.hlsl, Bottled features/Heat Haze/Shaders). Same plumbing as Bottled:
//   - Prepass (CS Prepass, main world): every 0.5 s find placed fires near the player with Snow Cover's fire finder
//     (Bottled SnowCover::IsWorldFireSource / CollectFireGeometry, here SnowCover_* in SnowCover.cpp), then pick the
//     nearest 12 on or near screen as plumes;
//   - BSShaderAccumulator::RenderEffects entry detour (Bottled 99940 / 106585): before the effects of the main world
//     accumulator (not first person, not cubemaps, once per frame), copy the plume rectangles of kMAIN, then draw one
//     camera-facing quad per plume (instanced, 4-vertex strip) that alpha-blends a noise-offset read of the copy;
//     depth keeps nearer objects sharp.
// LiteShaders differences: kMAIN is the forward target (Bottled forwardRenderTargets[0] without deferred); depth and
// the b12 camera come from SharedData::BindForPost (forward depth convention under Reverse-Z, main-camera snapshot);
// shaders compile on the ShaderCompiler pool, never on the render thread (0.10.5). Not ported: dynamic resolution
// (full target size), Bottled's GetNearestFireDistance (only its Camera FX weather lens reads it).
// ER look reference (concept only): gxffxshader GXFfxdistortion* (screen-offset distortion in effect quads).
#include "D3D.h"
#include "Feature.h"
#include "Hook.h"
#include "PostProcess.h"
#include "ShaderCompiler.h"
#include "SharedData.h"

#include <imgui.h>

bool SnowCover_IsWorldFireSource(RE::TESBoundObject* a_base);                                                // Features/SnowCover.cpp
void SnowCover_CollectFireGeometry(RE::NiAVObject* a_root, std::vector<RE::NiBound>& a_samples, bool& a_hasFire);  // Features/SnowCover.cpp

namespace
{
	// ---- Bottled HeatHaze.cpp constants ----
	constexpr std::uint32_t kMaxPlumes = 12;
	constexpr float         kScanInterval = 0.5f;
	constexpr std::uint32_t kMaxClassificationsPerScan = 64;
	constexpr float         kMinRadius = 8.0f;
	constexpr float         kMaxRadius = 64.0f;
	constexpr float         kMaxSampleOffset = 128.0f;
	constexpr float         kPlumeHeightScale = 7.0f;
	constexpr float         kDistanceFadeShare = 0.35f;
	constexpr float         kScreenMargin = 0.3f;
	constexpr float         kMinDistance = 512.0f;
	constexpr float         kMaxDistance = 6000.0f;
	constexpr float         kMaxStrength = 3.0f;
	constexpr float         kPlumeWidthScale = 1.6f;
	constexpr float         kCopyBoundsPadding = 1.15f;
	constexpr float         kMaxSampleOffsetUV = 0.006f;
	constexpr float         kCopyMarginPixels = 2.0f;

	using float4 = std::array<float, 4>;

	// HeatHaze/Common.hlsli cbuffer HeatHazeFrame (VS + PS b0)
	struct FrameData
	{
		float4 Plumes[kMaxPlumes];       // xyz fire top centre (world), w radius
		float4 PlumeParams[kMaxPlumes];  // x distance fade, y seed
		float  UVMax[2];
		float  Time;
		float  Strength;
	};
	static_assert(sizeof(FrameData) % 16 == 0);

	struct Fire
	{
		RE::NiPoint3 center;
		float        radius = 0.0f;
		float        seed = 0.0f;
	};

	RE::NiPoint3 EyePosition() { return RE::BSGraphics::RendererShadowState::GetSingleton()->GetRuntimeData().posAdjust.getEye(); }

	bool MenuOpen(std::string_view a_menu)
	{
		auto* ui = RE::UI::GetSingleton();
		return ui && ui->IsMenuOpen(a_menu);
	}

	bool IsNearScreen(RE::NiCamera* a_camera, const RE::NiPoint3& a_point)
	{
		float x = 0.0f, y = 0.0f, z = 0.0f;
		return a_camera->WorldPtToScreenPt3(a_point, x, y, z, 1e-5f) && z > 0.0f &&
		       x > -kScreenMargin && x < 1.0f + kScreenMargin && y > -kScreenMargin && y < 1.0f + kScreenMargin;
	}

	// Bottled BSShaderAccumulator_RenderEffects (detour at the function entry)
	struct RenderEffects
	{
		static void                                    thunk(RE::BSShaderAccumulator* a_accumulator, std::uint32_t a_renderFlags);
		static inline REL::Relocation<decltype(thunk)> func;
	};
}

class HeatHaze final : public Feature
{
public:
	std::string_view Id() const override { return "HeatHaze"; }
	std::string_view DisplayName() const override { return "Heat Haze"; }

	struct Settings  // Bottled HeatHaze::Settings defaults
	{
		float Strength = 1.0f;
		float MaxDistance = 2500.0f;
	} settings;

	void LoadSettings(const nlohmann::json& a_j) override
	{
		settings.Strength = a_j.value("Strength", settings.Strength);
		settings.MaxDistance = a_j.value("MaxDistance", settings.MaxDistance);
	}
	void SaveSettings(nlohmann::json& a_j) const override
	{
		a_j["Strength"] = settings.Strength;
		a_j["MaxDistance"] = settings.MaxDistance;
	}
	void Sanitize() override  // Bottled LoadSettings sanitize
	{
		auto clamp = [](float& v, float def, float lo, float hi) { v = std::clamp(std::isfinite(v) ? v : def, lo, hi); };
		clamp(settings.Strength, 1.0f, 0.0f, kMaxStrength);
		clamp(settings.MaxDistance, 2500.0f, kMinDistance, kMaxDistance);
	}
	void DrawSettings() override
	{
		ImGui::TextWrapped("Makes the air shimmer above campfires, hearths, braziers and forges (Bottled Heat Haze). Fires are found "
						   "automatically; no GPU cost while no fire is on screen. Status: %s", status);
		ImGui::SliderFloat("Strength", &settings.Strength, 0.0f, kMaxStrength, "%.2f", ImGuiSliderFlags_AlwaysClamp);
		if (ImGui::IsItemHovered())
			ImGui::SetTooltip("How far the hot air bends what is behind it.");
		ImGui::SliderFloat("Max distance", &settings.MaxDistance, kMinDistance, kMaxDistance, "%.0f", ImGuiSliderFlags_AlwaysClamp);
		if (ImGui::IsItemHovered())
			ImGui::SetTooltip("Fires further than this from the player (in game units) have no haze.");
		ImGui::TextDisabled("Fires tracked: %zu, plumes drawn last frame: %u", fires.size(), lastDrawn);
	}
	void DrawOverlayStats() override { ImGui::Text("Heat Haze: %s, %u plumes", status, lastDrawn); }

	void InstallHooks() override
	{
		if (!hook::detour<RenderEffects>(REL::RelocationID(99940, 106585)))
			throw std::runtime_error("BSShaderAccumulator::RenderEffects detour failed (see log)");
		logger::info("[{}] RenderEffects hook installed", Id());
	}

	bool UsesPrepass() const override { return true; }

	// Bottled HeatHaze::Prepass
	void Prepass() override
	{
		plumeCount = 0;
		lastDrawn = 0;
		if (settings.Strength <= 0.0f || MenuOpen(RE::LoadingMenu::MENU_NAME)) {
			fires.clear();
			scanTimer = kScanInterval;
			return;
		}
		const float frameTime = std::clamp(RE::GetSecondsSinceLastFrame(), 0.0f, 0.1f);
		auto*       ui = RE::UI::GetSingleton();
		if (!(ui && ui->GameIsPaused()))
			time = std::fmod(time + frameTime, 1024.0f);
		scanTimer += frameTime;
		if (scanTimer >= kScanInterval) {
			scanTimer = 0.0f;
			ScanFires();
		}
		if (!fires.empty())
			SelectPlumes();
	}

	void FrameBoundary() override
	{
		++frame;
		plumeCount = 0;  // the next frame's Prepass selects again; no Prepass (menus, replacement off) = no haze
		if (!enabled)
			lastDrawn = 0;
	}

	// Bottled HeatHaze::Render: main world accumulator only, once per frame
	void Render(RE::BSShaderAccumulator* a_accumulator)
	{
		if (!enabled || failed || !a_accumulator || plumeCount == 0)
			return;
		if (SharedData::permutation.ExtraShaderDescriptor & SharedData::kExtraInReflection)
			return;
		const auto& data = a_accumulator->GetRuntimeData();
		if (a_accumulator->GetRuntimeFlags().firstPerson || data.activeShadowSceneNode != RE::BSShaderManager::State::GetSingleton().shadowSceneNode[0])
			return;
		if (lastFrame == frame)
			return;
		lastFrame = frame;
		try {
			Draw();
		} catch (const std::exception& e) {
			Fail(std::string("heat haze pass failed: ") + e.what());
		}
	}

private:
	// Bottled HeatHaze::ScanFires
	void ScanFires()
	{
		fires.clear();
		auto* tes = RE::TES::GetSingleton();
		auto* player = RE::PlayerCharacter::GetSingleton();
		if (!tes || !player)
			return;

		std::uint32_t classified = 0;
		tes->ForEachReferenceInRange(player, settings.MaxDistance, [&](RE::TESObjectREFR* a_ref) {
			if (!a_ref || a_ref->IsDisabled() || a_ref->IsDeleted())
				return RE::BSContainer::ForEachResult::kContinue;
			auto* base = a_ref->GetBaseObject();
			if (!SnowCover_IsWorldFireSource(base))
				return RE::BSContainer::ForEachResult::kContinue;
			const auto cached = fireBaseCache.find(base->GetFormID());
			const bool known = cached != fireBaseCache.end();
			if ((known && !cached->second) || (!known && classified >= kMaxClassificationsPerScan))
				return RE::BSContainer::ForEachResult::kContinue;
			auto* root = a_ref->Get3D();
			if (!root)
				return RE::BSContainer::ForEachResult::kContinue;

			bool hasFire = false;
			fireSamples.clear();
			SnowCover_CollectFireGeometry(root, fireSamples, hasFire);
			if (!known) {
				fireBaseCache.emplace(base->GetFormID(), hasFire);
				++classified;
			}

			const auto     refPosition = a_ref->GetPosition();
			constexpr float kUnbounded = std::numeric_limits<float>::max();
			RE::NiPoint3   boundsMin{ kUnbounded, kUnbounded, kUnbounded };
			RE::NiPoint3   boundsMax{ -kUnbounded, -kUnbounded, -kUnbounded };
			for (const auto& sample : fireSamples) {
				if (sample.center.GetSquaredDistance(refPosition) > kMaxSampleOffset * kMaxSampleOffset)
					continue;
				boundsMin.x = std::min(boundsMin.x, sample.center.x - sample.radius);
				boundsMin.y = std::min(boundsMin.y, sample.center.y - sample.radius);
				boundsMin.z = std::min(boundsMin.z, sample.center.z);
				boundsMax.x = std::max(boundsMax.x, sample.center.x + sample.radius);
				boundsMax.y = std::max(boundsMax.y, sample.center.y + sample.radius);
				boundsMax.z = std::max(boundsMax.z, sample.center.z);
			}
			if (boundsMin.x > boundsMax.x)
				return RE::BSContainer::ForEachResult::kContinue;

			Fire fire;
			fire.center = { (boundsMin.x + boundsMax.x) * 0.5f, (boundsMin.y + boundsMax.y) * 0.5f, boundsMax.z };
			fire.radius = std::clamp(0.5f * std::max(boundsMax.x - boundsMin.x, boundsMax.y - boundsMin.y), kMinRadius, kMaxRadius);
			fire.seed = static_cast<float>((a_ref->GetFormID() * 2654435761u) >> 20) / 4096.0f;
			fires.push_back(fire);
			return RE::BSContainer::ForEachResult::kContinue;
		});
	}

	// Bottled HeatHaze::SelectPlumes
	void SelectPlumes()
	{
		auto* camera = RE::Main::WorldRootCamera();
		if (!camera)
			return;
		const RE::NiPoint3 eye = EyePosition();
		const float        maxDistance = settings.MaxDistance;

		fireOrder.clear();
		for (std::uint32_t i = 0; i < fires.size(); ++i) {
			const auto& fire = fires[i];
			const float distance = eye.GetDistance(fire.center);
			if (distance >= maxDistance)
				continue;
			const RE::NiPoint3 top = fire.center + RE::NiPoint3{ 0.0f, 0.0f, fire.radius * kPlumeHeightScale };
			if (distance < fire.radius * 4.0f || IsNearScreen(camera, fire.center) || IsNearScreen(camera, top))
				fireOrder.emplace_back(distance, i);
		}

		const std::size_t count = std::min<std::size_t>(fireOrder.size(), kMaxPlumes);
		std::partial_sort(fireOrder.begin(), fireOrder.begin() + count, fireOrder.end());
		for (std::size_t i = 0; i < count; ++i) {
			const auto [distance, index] = fireOrder[i];
			const auto& fire = fires[index];
			frameData.Plumes[i] = { fire.center.x, fire.center.y, fire.center.z, fire.radius };
			const float fade = std::clamp((maxDistance - distance) / (maxDistance * kDistanceFadeShare), 0.0f, 1.0f);
			frameData.PlumeParams[i] = { fade, fire.seed, 0.0f, 0.0f };
		}
		plumeCount = static_cast<std::uint32_t>(count);
	}

	// Bottled HeatHaze::BuildCopyBoxes: screen rectangles of the plumes (false = copy the whole target)
	bool BuildCopyBoxes(float a_width, float a_height)
	{
		copyBoxes.clear();
		auto* camera = RE::Main::WorldRootCamera();
		if (!camera)
			return false;
		const RE::NiPoint3 eye = EyePosition();
		const float        marginX = std::ceil(kMaxSampleOffsetUV * a_width) + kCopyMarginPixels;
		const float        marginY = std::ceil(kMaxSampleOffsetUV * a_height) + kCopyMarginPixels;

		for (std::uint32_t i = 0; i < plumeCount; ++i) {
			const auto&        plume = frameData.Plumes[i];
			const RE::NiPoint3 center{ plume[0], plume[1], plume[2] };
			const RE::NiPoint3 toPlume = center - eye;
			RE::NiPoint3       side{ toPlume.y, -toPlume.x, 0.0f };
			const float        sideLength = side.Length();
			if (sideLength < 1e-3f)
				return false;
			side *= plume[3] * kPlumeWidthScale * kCopyBoundsPadding / sideLength;
			const RE::NiPoint3 up{ 0.0f, 0.0f, plume[3] * kPlumeHeightScale * kCopyBoundsPadding };

			float              minX = std::numeric_limits<float>::max(), minY = std::numeric_limits<float>::max();
			float              maxX = std::numeric_limits<float>::lowest(), maxY = std::numeric_limits<float>::lowest();
			const RE::NiPoint3 corners[4] = { center - side, center + side, center - side + up, center + side + up };
			for (const auto& corner : corners) {
				float x = 0.0f, y = 0.0f, z = 0.0f;
				if (!camera->WorldPtToScreenPt3(corner, x, y, z, 1e-5f) || z <= 0.0f)
					return false;
				minX = std::min(minX, x);
				maxX = std::max(maxX, x);
				minY = std::min(minY, 1.0f - y);
				maxY = std::max(maxY, 1.0f - y);
			}

			const float left = std::clamp(std::floor(minX * a_width) - marginX, 0.0f, a_width);
			const float right = std::clamp(std::ceil(maxX * a_width) + marginX, 0.0f, a_width);
			const float top = std::clamp(std::floor(minY * a_height) - marginY, 0.0f, a_height);
			const float bottom = std::clamp(std::ceil(maxY * a_height) + marginY, 0.0f, a_height);
			if (right <= left || bottom <= top)
				continue;
			copyBoxes.push_back({ static_cast<UINT>(left), static_cast<UINT>(top), 0, static_cast<UINT>(right), static_cast<UINT>(bottom), 1 });
		}
		return true;
	}

	// shaders on the compile pool (no render-thread compile, 0.10.5); hot reload recompiles. false = not ready yet.
	bool ShadersReady(ID3D11ShaderResourceView* a_depth)
	{
		if (compileGeneration != ShaderCompiler::Generation()) {
			compileGeneration = ShaderCompiler::Generation();
			if (compileState != 1)
				compileState = 0;
		}
		if (compileState == 0) {
			compileState = 1;
			// Bottled defines TERRAIN_BLENDING when its depth is a float copy: here when the depth view is R32_FLOAT
			// (Reverse-Z forward mirror); the engine depth is UNORM
			D3D11_SHADER_RESOURCE_VIEW_DESC desc{};
			a_depth->GetDesc(&desc);
			ShaderCompiler::Request vsReq{ std::filesystem::path("Data") / "Shaders" / "HeatHaze" / "HeatHazeVS.hlsl", "main", "vs_5_0", {} };
			ShaderCompiler::Request psReq{ std::filesystem::path("Data") / "Shaders" / "HeatHaze" / "HeatHazePS.hlsl", "main", "ps_5_0", {} };
			if (desc.Format == DXGI_FORMAT_R32_FLOAT)
				psReq.defines.emplace_back("TERRAIN_BLENDING", "");
			ShaderCompiler::Enqueue([this, vsReq = std::move(vsReq), psReq = std::move(psReq)]() {
				ComPtr<ID3D11VertexShader> newVs;
				ComPtr<ID3D11PixelShader>  newPs;
				auto                       vsCode = ShaderCompiler::Compile(vsReq);
				auto                       psCode = ShaderCompiler::Compile(psReq);
				if (vsCode && psCode &&
					SUCCEEDED(D3D::device->CreateVertexShader(vsCode->GetBufferPointer(), vsCode->GetBufferSize(), nullptr, &newVs)) &&
					SUCCEEDED(D3D::device->CreatePixelShader(psCode->GetBufferPointer(), psCode->GetBufferSize(), nullptr, &newPs))) {
					vs = std::move(newVs);  // the render thread reads vs / ps only while compileState == 2
					ps = std::move(newPs);
					compileState = 2;
					logger::info("[HeatHaze] shaders ready");
				} else {
					compileState = 3;
					logger::error("[HeatHaze] HeatHaze/HeatHazeVS.hlsl or HeatHazePS.hlsl failed to compile (see log above)");
				}
			});
		}
		if (compileState == 3)
			throw std::runtime_error("shader compile failed");
		return compileState == 2;
	}

	void EnsureResources()
	{
		if (blendState)
			return;
		frameCb.Create(D3D::device);
		D3D11_BLEND_DESC blendDesc{};  // Bottled HeatHaze::SetupResources: alpha blend, alpha channel kept
		auto&            target = blendDesc.RenderTarget[0];
		target.BlendEnable = TRUE;
		target.SrcBlend = D3D11_BLEND_SRC_ALPHA;
		target.DestBlend = D3D11_BLEND_INV_SRC_ALPHA;
		target.BlendOp = D3D11_BLEND_OP_ADD;
		target.SrcBlendAlpha = D3D11_BLEND_ZERO;
		target.DestBlendAlpha = D3D11_BLEND_ONE;
		target.BlendOpAlpha = D3D11_BLEND_OP_ADD;
		target.RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_RED | D3D11_COLOR_WRITE_ENABLE_GREEN | D3D11_COLOR_WRITE_ENABLE_BLUE;
		D3D11_RASTERIZER_DESC rasterDesc{};
		rasterDesc.FillMode = D3D11_FILL_SOLID;
		rasterDesc.CullMode = D3D11_CULL_NONE;
		rasterDesc.DepthClipEnable = TRUE;
		D3D11_DEPTH_STENCIL_DESC depthDesc{};
		depthDesc.DepthEnable = FALSE;
		depthDesc.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ZERO;
		depthDesc.DepthFunc = D3D11_COMPARISON_ALWAYS;
		if (!frameCb.Get() || FAILED(D3D::device->CreateRasterizerState(&rasterDesc, &rasterState)) ||
			FAILED(D3D::device->CreateDepthStencilState(&depthDesc, &depthState)) || FAILED(D3D::device->CreateBlendState(&blendDesc, &blendState))) {
			blendState.Reset();
			throw std::runtime_error("pipeline state creation failed");
		}
	}

	void EnsureCopy(const D3D11_TEXTURE2D_DESC& a_main)
	{
		if (sceneCopy && copyDesc.Width == a_main.Width && copyDesc.Height == a_main.Height && copyDesc.Format == a_main.Format)
			return;
		sceneCopy.Reset();
		sceneCopySrv.Reset();
		D3D11_TEXTURE2D_DESC desc{ a_main.Width, a_main.Height, 1, 1, a_main.Format, { 1, 0 }, D3D11_USAGE_DEFAULT, D3D11_BIND_SHADER_RESOURCE, 0, 0 };
		if (FAILED(D3D::device->CreateTexture2D(&desc, nullptr, &sceneCopy)) || FAILED(D3D::device->CreateShaderResourceView(sceneCopy.Get(), nullptr, &sceneCopySrv)))
			throw std::runtime_error("scene copy creation failed");
		copyDesc = desc;
	}

	// Bottled HeatHaze::Draw
	void Draw()
	{
		const auto main = D3D::GetTarget(RE::RENDER_TARGETS::kMAIN);
		if (!main.texture || !main.rtv || !D3D::DepthSRV()) {
			status = "idle: no kMAIN / depth";
			return;
		}
		EnsureResources();
		D3D11_TEXTURE2D_DESC desc{};
		main.texture->GetDesc(&desc);
		EnsureCopy(desc);
		const float width = static_cast<float>(desc.Width), height = static_cast<float>(desc.Height);

		const bool partialCopy = BuildCopyBoxes(width, height);
		if (partialCopy && copyBoxes.empty())
			return;

		auto*              c = D3D::context;
		D3D::StateBackup   backup;
		// StateBackup keeps PS / CS buffers only. Restored and released by the destructor, so the ShadersReady
		// exception (compile failure) cannot leak the two references (review FX-7).
		struct VsRestore
		{
			ID3D11Buffer* saved[2]{};
			VsRestore()
			{
				D3D::context->VSGetConstantBuffers(0, 1, &saved[0]);
				D3D::context->VSGetConstantBuffers(12, 1, &saved[1]);
			}
			~VsRestore()
			{
				D3D::context->VSSetConstantBuffers(0, 1, &saved[0]);
				D3D::context->VSSetConstantBuffers(12, 1, &saved[1]);
				for (auto* b : saved)
					if (b)
						b->Release();
			}
		} vsRestore;

		c->OMSetRenderTargets(0, nullptr, nullptr);  // depth is read below
		RE::BSGraphics::RendererShadowState::GetSingleton()->GetRuntimeData().stateUpdateFlags.set(RE::BSGraphics::ShaderFlags::DIRTY_RENDERTARGET);
		auto* depth = D3D::DepthSRV();  // with the DSV unbound the Reverse-Z forward mirror can refresh
		if (ShadersReady(depth)) {
			SharedData::BindForPost(depth);  // PS b4-b6, b12 main-camera snapshot (forward convention), t17
			ID3D11Buffer* perFrame = nullptr;
			c->PSGetConstantBuffers(12, 1, &perFrame);
			c->VSSetConstantBuffers(12, 1, &perFrame);
			if (perFrame)
				perFrame->Release();

			frameData.UVMax[0] = std::max(width - 1.0f, 0.5f) / width;
			frameData.UVMax[1] = std::max(height - 1.0f, 0.5f) / height;
			frameData.Time = time;
			frameData.Strength = settings.Strength;
			frameCb.Update(c, frameData);

			if (partialCopy) {
				for (const auto& box : copyBoxes)
					c->CopySubresourceRegion(sceneCopy.Get(), 0, box.left, box.top, 0, main.texture, 0, &box);
			} else {
				c->CopyResource(sceneCopy.Get(), main.texture);
			}

			const D3D11_VIEWPORT viewport{ 0.0f, 0.0f, width, height, 0.0f, 1.0f };
			c->RSSetViewports(1, &viewport);
			c->OMSetRenderTargets(1, &main.rtv, nullptr);
			c->OMSetBlendState(blendState.Get(), nullptr, 0xFFFFFFFF);
			c->OMSetDepthStencilState(depthState.Get(), 0);
			c->RSSetState(rasterState.Get());
			c->IASetInputLayout(nullptr);
			c->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);

			ID3D11Buffer*             cb = frameCb.Get();
			ID3D11SamplerState*       sampler = PostProcess::LinearClamp();
			ID3D11ShaderResourceView* srvs[2] = { sceneCopySrv.Get(), depth };
			c->VSSetConstantBuffers(0, 1, &cb);
			c->VSSetShader(vs.Get(), nullptr, 0);
			c->PSSetConstantBuffers(0, 1, &cb);
			c->PSSetShaderResources(0, 2, srvs);
			c->PSSetSamplers(0, 1, &sampler);
			c->PSSetShader(ps.Get(), nullptr, 0);
			c->DrawInstanced(4, plumeCount, 0, 0);

			ID3D11ShaderResourceView* nullSrv[2]{};
			c->PSSetShaderResources(0, 2, nullSrv);
			lastDrawn = plumeCount;
			status = "running";
		} else {
			status = "compiling shaders";
		}
	}

	std::vector<Fire>                         fires;
	std::vector<RE::NiBound>                  fireSamples;
	std::vector<std::pair<float, std::uint32_t>> fireOrder;
	std::unordered_map<RE::FormID, bool>      fireBaseCache;
	std::vector<D3D11_BOX>                    copyBoxes;
	FrameData                                 frameData{};
	std::uint32_t                             plumeCount = 0, lastDrawn = 0;
	float                                     time = 0.0f, scanTimer = 0.0f;
	std::uint64_t                             frame = 1, lastFrame = 0;
	const char*                               status = "idle";

	PostProcess::ConstantBuffer<FrameData> frameCb;
	ComPtr<ID3D11BlendState>               blendState;
	ComPtr<ID3D11RasterizerState>          rasterState;
	ComPtr<ID3D11DepthStencilState>        depthState;
	ComPtr<ID3D11Texture2D>                sceneCopy;
	ComPtr<ID3D11ShaderResourceView>       sceneCopySrv;
	D3D11_TEXTURE2D_DESC                   copyDesc{};

	ComPtr<ID3D11VertexShader>  vs;
	ComPtr<ID3D11PixelShader>   ps;
	std::atomic<int>            compileState{ 0 };  // 0 none, 1 compiling, 2 ready, 3 failed
	std::uint32_t               compileGeneration = 0;
};

static Feature::Registrar<HeatHaze> reg;

void RenderEffects::thunk(RE::BSShaderAccumulator* a_accumulator, std::uint32_t a_renderFlags)
{
	Feature::Registrar<HeatHaze>::instance.Render(a_accumulator);
	func(a_accumulator, a_renderFlags);
}
