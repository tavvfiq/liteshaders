// Terrain Blending: port of Bottled Shaders src/Features/TerrainBlending.cpp + features/Terrain Blending/Shaders (GPL-3.0).
// Objects sitting in the ground fade into the terrain instead of meeting it at a hard line.
//
// Per frame (main world, Reverse-Z off):
//   Main::Render -> RenderDepth (call site hooked)  the depth pre-pass draws every near terrain pass (within 1024 units)
//       twice: once into a second depth target with the normal VS, once into kMAIN with the Utility OFFSET_DEPTH VS (terrain
//       pushed 10 units back, OnDraw from SetDirtyStates). TerrainBlending/DepthBlend.hlsl then writes min(kMAIN, terrain)
//       to an R32F and an R16 "blended" depth; until the restore below the engine table's kMAIN and z-prepass-copy SRVs
//       point at the R32F one and PS t17 at the R16 one (CS GetCurrentSceneDepthSRV); kMAIN is copied into the second
//       target, which becomes the terrain mask at PS t55.
//   BSBatchRenderer -> RenderPassImmediately (call site hooked)  main-world terrain passes, and Lighting passes flagged
//       kNoTransparencyMultiSample, are held back.
//   RenderWorld -> BlendedDecals (ScreenSpaceGI's call site, BeforeDecals)  the held terrain draws last with alpha blending
//       and LESS_EQUAL depth: the replica Lighting PS (LANDSCAPE + TERRAIN_BLENDING) outputs alpha = how far the object
//       behind it sits below the terrain surface, so terrain fades over buried geometry. Then the no-blend passes, the SRV
//       restore and (LiteShaders, forward) a copy of the final kMAIN into the z-prepass copy, so later passes see the real
//       terrain depth instead of the offset one.
// Deviations from Bottled: forward renderer (the alpha is written by tools/patches/70-terrain-blending-forward.patch);
// stands down under Reverse-Z (the forward depth mirror does not cover the blended copy); the VS the offset draw replaced
// is restored as bound (Hooks.cpp may have bound the replica Utility VS, not the engine object's); no SetCameraData call
// before the pre-pass (the eye is read from the world camera node); leftovers at the end of RenderWorld are dropped.
#include "D3D.h"
#include "Profiler.h"
#include "Config.h"
#include "Feature.h"
#include "Features/ReverseZ.h"
#include "Features/Terrain.h"
#include "Hook.h"
#include "Hooks.h"
#include "PostProcess.h"
#include "ShaderCache.h"
#include "ShaderCompiler.h"
#include "SharedData.h"

#include <imgui.h>

namespace
{
	constexpr std::size_t kTerrainBlendingOffset = 1488;  // FeatureData.terrainBlendingSettings (fxc; tools/compile_test.py)
	constexpr UINT        kMaskSlot = 55;                 // TerrainBlending/TerrainBlending.hlsli
	constexpr float       kNearTerrain = 1024.0f;         // terrain farther than this draws once (no blend data)
	using DS = RE::RENDER_TARGETS_DEPTHSTENCIL;

	auto& ShadowState() { return RE::BSGraphics::RendererShadowState::GetSingleton()->GetRuntimeData(); }
	auto& DepthStencil(DS::RENDER_TARGET_DEPTHSTENCIL a_target) { return RE::BSGraphics::Renderer::GetSingleton()->GetDepthStencilData().depthStencils[a_target]; }

	struct RenderPass
	{
		RE::BSRenderPass* pass;
		std::uint32_t     technique;
		bool              alphaTest;
		std::uint32_t     renderFlags;
	};

	struct Main_RenderDepth
	{
		static void thunk(bool a1, bool a2);
		static inline REL::Relocation<decltype(thunk)> func;
	};

	struct RenderPassImmediately
	{
		static void thunk(RE::BSRenderPass* a_pass, std::uint32_t a_technique, bool a_alphaTest, std::uint32_t a_renderFlags);
		static inline REL::Relocation<decltype(thunk)> func;
	};
}

class TerrainBlendingFeature final : public Feature
{
public:
	static TerrainBlendingFeature& Self() { return Feature::Registrar<TerrainBlendingFeature>::instance; }

	std::string_view Id() const override { return "TerrainBlending"; }
	std::string_view DisplayName() const override { return "Terrain Blending"; }

	void DrawSettings() override
	{
		ImGui::TextWrapped("Objects sitting in the ground fade into the terrain instead of meeting it at a hard line (Bottled Shaders port).");
		ImGui::Text("Status: %s | %u terrain passes deferred last frame", Status(), lastTerrainPasses);
	}

	// every replaced class gets it; only Lighting (LANDSCAPE) has code for it
	void ShaderDefines(std::vector<std::pair<std::string, std::string>>& a_out) const override
	{
		if (hooked && !ReverseZ::Active())
			a_out.emplace_back("TERRAIN_BLENDING", "");
	}

	void InstallHooks() override
	{
		const auto depth = REL::RelocationID(35560, 36559).address() + hook::Select<std::uintptr_t>(0x395, 0x395, 0x3B3);
		const auto immediate = REL::RelocationID(100852, 107642).address() + REL::Relocate(0x29E, 0x28F);
		if (!hook::IsCall(depth) || !hook::IsCall(immediate))
			throw std::runtime_error("Main::RenderDepth / BSBatchRenderer::RenderPassImmediately call sites did not verify on this runtime (see log)");
		hook::CallSite<Main_RenderDepth>("[TerrainBlending] Main::Render -> RenderDepth", depth);
		hook::CallSite<RenderPassImmediately>("[TerrainBlending] BSBatchRenderer -> RenderPassImmediately", immediate);
		hooked = true;
	}

	void OnResize() override { DropResources(); }

	// Present: b6 switch for the replica, vanilla land fade off while blending (CS DataLoaded)
	void FrameBoundary() override
	{
		const bool running = Running();
		const std::uint32_t data[4]{ running ? 1u : 0u, 0, 0, 0 };
		SharedData::SetFeatureData(kTerrainBlendingOffset, data, sizeof(data));
		if (running && !landFadeOff) {
			landFadeOff = true;
			if (auto* ini = RE::INISettingCollection::GetSingleton())
				if (auto* setting = ini->GetSetting("bEnableLandFade:Display"); setting && setting->data.b) {
					setting->data.b = false;
					landFadeChanged = true;
					logger::info("[TerrainBlending] bEnableLandFade turned off");
				}
		}
		if (!running)
			RestoreLandFade();
		lastTerrainPasses = std::exchange(terrainPassCount, 0u);
	}

	// review TERR-6: blending is not running (switch, shader replacement, Lighting class, SSGI, failure): give the engine its
	// land fade back, only if we took it. Running() depends on settings and failure flags only, so this does not flip-flop.
	void RestoreLandFade()
	{
		landFadeOff = false;
		if (!std::exchange(landFadeChanged, false))
			return;
		if (auto* ini = RE::INISettingCollection::GetSingleton())
			if (auto* setting = ini->GetSetting("bEnableLandFade:Display")) {
				setting->data.b = true;
				logger::info("[TerrainBlending] bEnableLandFade restored");
			}
	}

	void FailedFrameBoundary() override
	{
		RestoreLandFade();
		RestoreSRVs();
		const std::uint32_t data[4]{};
		SharedData::SetFeatureData(kTerrainBlendingOffset, data, sizeof(data));
	}

	// the whole chain is live: hooks in, ScreenSpaceGI's BlendedDecals hook in, Lighting replaced, Reverse-Z off
	bool Running() const
	{
		if (!enabled || failed || !hooked || ReverseZ::Active() || !Config::Get().replaceShaders || !ShaderCache::Enabled(RE::BSShader::Type::Lighting))
			return false;
		const auto* ssgi = Feature::Find("ScreenSpaceGI");
		return ssgi && !ssgi->failed;
	}

	const char* Status() const
	{
		if (!hooked)
			return "hooks not installed";
		if (ReverseZ::Active())
			return "inactive under Reverse-Z";
		if (!Running())
			return enabled ? "inactive (Lighting replacement off or the BlendedDecals hook failed)" : "off";
		return resourcesFailed ? "resources failed" : "active";
	}

	// ---- RenderDepth: the z-prepass with terrain drawn twice ----
	void RenderDepth(bool a1, bool a2)
	{
		if (!Running() || !EnsureResources()) {
			RestoreSRVs();
			Main_RenderDepth::func(a1, a2);
			return;
		}
		auto& mainDepth = DepthStencil(DS::kMAIN);
		auto& zCopy = DepthStencil(DS::kPOST_ZPREPASS_COPY);
		mainBackup = d3d_cast<ID3D11ShaderResourceView>(mainDepth.depthSRV) == blended.srv.Get() ? mainBackup : d3d_cast<ID3D11ShaderResourceView>(mainDepth.depthSRV);
		zCopyBackup = d3d_cast<ID3D11ShaderResourceView>(zCopy.depthSRV) == blended.srv.Get() ? zCopyBackup : d3d_cast<ID3D11ShaderResourceView>(zCopy.depthSRV);
		if (auto* camera = RE::Main::WorldRootCamera())
			eye = camera->world.translate;

		D3D::context->ClearDepthStencilView(terrainDsv.Get(), D3D11_CLEAR_DEPTH, 1.0f, 0);
		renderDepth = true;
		Main_RenderDepth::func(a1, a2);
		renderDepth = false;
		if (renderTerrainDepth) {
			renderTerrainDepth = false;
			ResetTerrainDepth();
		}
		BlendPrepassDepths();

		mainDepth.depthSRV = reinterpret_cast<REX::W32::ID3D11ShaderResourceView*>(blended.srv.Get());
		zCopy.depthSRV = reinterpret_cast<REX::W32::ID3D11ShaderResourceView*>(blended.srv.Get());
		swapped = true;
		ID3D11ShaderResourceView* t17 = blended16.srv.Get();
		D3D::context->PSSetShaderResources(17, 1, &t17);
	}

	// ---- RenderPassImmediately: double near terrain in the pre-pass, hold back terrain in the main world ----
	void Immediate(RE::BSRenderPass* a_pass, std::uint32_t a_technique, bool a_alphaTest, std::uint32_t a_renderFlags)
	{
		using Flag = RE::BSShaderProperty::EShaderPropertyFlag;
		if (a_pass && swappedOrDepth() && Running()) {
			if (renderDepth) {
				bool inTerrain = a_pass->shaderProperty && a_pass->shaderProperty->flags.all(Flag::kMultiTextureLandscape);
				if (inTerrain && a_pass->geometry && a_pass->geometry->worldBound.center.GetDistance(eye) - a_pass->geometry->worldBound.radius > kNearTerrain)
					inTerrain = false;
				if (renderTerrainDepth != inTerrain) {
					if (!inTerrain)
						ResetTerrainDepth();
					renderTerrainDepth = inTerrain;
				}
				if (inTerrain) {  // review TERR-1: braced, or every z-prepass draw went out twice
					Prof::Scope engine(Prof::kEngine);
					RenderPassImmediately::func(a_pass, a_technique, a_alphaTest, a_renderFlags);  // first of two draws
				}
			} else if (SharedData::inMainWorld && !Hooks::InCubemapRender() && a_pass->shaderProperty && a_pass->shader &&
					   a_pass->shader->shaderType.get() == RE::BSShader::Type::Lighting) {
				if (a_pass->shaderProperty->flags.all(Flag::kMultiTextureLandscape)) {
					terrainPasses.push_back({ a_pass, a_technique, a_alphaTest, a_renderFlags });
					return;
				}
				// meshes that opt out of blending carry an unused flag (CS convention)
				if (a_pass->shaderProperty->flags.any(Flag::kNoTransparencyMultiSample)) {
					noBlendPasses.push_back({ a_pass, a_technique, a_alphaTest, a_renderFlags });
					return;
				}
			}
		}
		Prof::Scope engine(Prof::kEngine);
		RenderPassImmediately::func(a_pass, a_technique, a_alphaTest, a_renderFlags);
	}

	// ---- SetDirtyStates of a pre-pass terrain draw: alternate second target / kMAIN + offset VS (CS TerrainShaderHacks) ----
	void Draw()
	{
		if (!renderTerrainDepth)
			return;
		auto* c = D3D::context;
		if (renderAltTerrain) {
			ID3D11DepthStencilView* dsv = d3d_cast<ID3D11DepthStencilView>(DepthStencil(DS::kMAIN).views[0]);
			c->OMSetRenderTargets(0, nullptr, dsv);
			ComPtr<ID3D11VertexShader> bound;
			c->VSGetShader(&bound, nullptr, nullptr);
			if (bound.Get() != offsetVS.Get())
				replacedVS = bound;
			c->VSSetShader(offsetVS.Get(), nullptr, 0);
		} else {
			c->OMSetRenderTargets(0, nullptr, terrainDsv.Get());
			RestoreVS();
		}
		renderAltTerrain = !renderAltTerrain;
	}

	// ---- BlendedDecals: the held-back terrain, then the no-blend passes, then the SRV restore ----
	void RenderDeferred()
	{
		if (!swapped)
			return;
		auto* c = D3D::context;
		ID3D11ShaderResourceView* mask = terrainSrv.Get();
		c->PSSetShaderResources(kMaskSlot, 1, &mask);
		auto& ss = ShadowState();
		terrainPassCount += static_cast<std::uint32_t>(terrainPasses.size());
		if (!terrainPasses.empty() || !noBlendPasses.empty()) {
			ss.alphaBlendWriteMode = 1;
			ss.alphaBlendMode = 1;
			ss.stateUpdateFlags.set(RE::BSGraphics::ShaderFlags::DIRTY_ALPHA_BLEND);
			c->OMSetDepthStencilState(depthState.Get(), 0xFF);  // draw where the terrain is in front of the offset copy
			for (const auto& p : terrainPasses)
				RenderPassImmediately::func(p.pass, p.technique, p.alphaTest, p.renderFlags);
			ss.alphaBlendMode = 0;
			ss.stateUpdateFlags.set(RE::BSGraphics::ShaderFlags::DIRTY_ALPHA_BLEND);
			ss.depthStencilDepthMode = RE::BSGraphics::DepthStencilDepthMode::kTestEqual;
			ss.stateUpdateFlags.set(RE::BSGraphics::ShaderFlags::DIRTY_DEPTH_MODE);
			for (const auto& p : noBlendPasses)
				RenderPassImmediately::func(p.pass, p.technique, p.alphaTest, p.renderFlags);
			terrainPasses.clear();
			noBlendPasses.clear();
		}
		RestoreSRVs();
		// forward: nothing re-copies the z-prepass depth after the opaque pass; give later passes the real terrain depth
		auto& mainDepth = DepthStencil(DS::kMAIN);
		auto& zCopy = DepthStencil(DS::kPOST_ZPREPASS_COPY);
		if (mainDepth.texture && zCopy.texture) {
			c->OMSetRenderTargets(0, nullptr, nullptr);
			ss.stateUpdateFlags.set(RE::BSGraphics::ShaderFlags::DIRTY_RENDERTARGET);
			c->CopyResource(d3d_cast<ID3D11Texture2D>(zCopy.texture), d3d_cast<ID3D11Texture2D>(mainDepth.texture));
		}
	}

	void WorldEnd()
	{
		if (!terrainPasses.empty() || !noBlendPasses.empty()) {
			static bool warned = false;  // render thread only
			if (!warned) {
				warned = true;
				logger::warn("[TerrainBlending] {} terrain passes were still held back when RenderWorld returned (BlendedDecals did not run); dropped", terrainPasses.size());
			}
			terrainPasses.clear();
			noBlendPasses.clear();
		}
		if (swapped)
			RestoreSRVs();
	}

	ID3D11ShaderResourceView* MainBackup() const { return swapped ? mainBackup : nullptr; }
	ID3D11ShaderResourceView* Depth16() const { return swapped ? blended16.srv.Get() : nullptr; }

private:
	struct Target
	{
		ComPtr<ID3D11Texture2D>           texture;
		ComPtr<ID3D11ShaderResourceView>  srv;
		ComPtr<ID3D11UnorderedAccessView> uav;
	};

	bool swappedOrDepth() const { return renderDepth || swapped; }

	bool EnsureResources()
	{
		if (terrainDsv && blended.uav && blended16.uav && depthState && offsetVS && blendCS && compiledGeneration == ShaderCompiler::Generation())
			return true;
		if (resourcesFailed && compiledGeneration == ShaderCompiler::Generation())
			return false;
		compiledGeneration = ShaderCompiler::Generation();
		resourcesFailed = true;
		auto& mainDepth = DepthStencil(DS::kMAIN);
		auto* mainTex = d3d_cast<ID3D11Texture2D>(mainDepth.texture);
		auto* mainSrv = d3d_cast<ID3D11ShaderResourceView>(mainDepth.depthSRV);
		auto* mainDsv = d3d_cast<ID3D11DepthStencilView>(mainDepth.views[0]);
		if (!mainTex || !mainSrv || !mainDsv)
			return false;
		auto* device = D3D::device;
		if (!terrainDsv) {
			D3D11_TEXTURE2D_DESC td{};
			mainTex->GetDesc(&td);
			D3D11_SHADER_RESOURCE_VIEW_DESC sd{};
			mainSrv->GetDesc(&sd);
			D3D11_DEPTH_STENCIL_VIEW_DESC dd{};
			mainDsv->GetDesc(&dd);
			if (FAILED(device->CreateTexture2D(&td, nullptr, &terrainTex)) || FAILED(device->CreateShaderResourceView(terrainTex.Get(), &sd, &terrainSrv)) ||
				FAILED(device->CreateDepthStencilView(terrainTex.Get(), &dd, &terrainDsv)))
				return Failed("terrain depth target creation failed");
			width = td.Width;
			height = td.Height;
			for (auto [target, format] : { std::pair{ &blended, DXGI_FORMAT_R32_FLOAT }, std::pair{ &blended16, DXGI_FORMAT_R16_UNORM } }) {
				const D3D11_TEXTURE2D_DESC bd{ td.Width, td.Height, 1, 1, format, { 1, 0 }, D3D11_USAGE_DEFAULT, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS, 0, 0 };
				if (FAILED(device->CreateTexture2D(&bd, nullptr, &target->texture)) || FAILED(device->CreateShaderResourceView(target->texture.Get(), nullptr, &target->srv)) ||
					FAILED(device->CreateUnorderedAccessView(target->texture.Get(), nullptr, &target->uav)))
					return Failed("blended depth creation failed");
			}
			D3D11_DEPTH_STENCIL_DESC ds{};
			ds.DepthEnable = TRUE;
			ds.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ALL;
			ds.DepthFunc = D3D11_COMPARISON_LESS_EQUAL;
			if (FAILED(device->CreateDepthStencilState(&ds, &depthState)))
				return Failed("depth-stencil state creation failed");
		}
		offsetVS.Reset();
		if (auto code = ShaderCompiler::Compile({ std::filesystem::path("Data") / "Shaders" / "Utility.hlsl", "main", "vs_5_0", { { "VSHADER", "" }, { "SHADOWSPLITCOUNT", "3" }, { "RENDER_DEPTH", "" }, { "OFFSET_DEPTH", "" } } }))  // stage + Utility class defines as ShaderCache builds them
			device->CreateVertexShader(code->GetBufferPointer(), code->GetBufferSize(), nullptr, &offsetVS);
		// ships at Data\Shaders\TerrainBlending\ (Bottled layout), not under LiteShaders\ where PostProcess::CompileCS looks
		blendCS.Reset();
		if (auto code = ShaderCompiler::Compile({ std::filesystem::path("Data") / "Shaders" / "TerrainBlending" / "DepthBlend.hlsl", "main", "cs_5_0", { { "COMPUTESHADER", "" } } }))
			device->CreateComputeShader(code->GetBufferPointer(), code->GetBufferSize(), nullptr, &blendCS);
		if (!offsetVS || !blendCS)
			return Failed("Utility.hlsl OFFSET_DEPTH VS or TerrainBlending/DepthBlend.hlsl failed to compile");
		resourcesFailed = false;
		logger::info("[TerrainBlending] resources ready ({}x{}), offset VS + depth blend CS compiled", width, height);
		return true;
	}

	bool Failed(const char* a_why)
	{
		logger::error("[TerrainBlending] {}; blending skipped", a_why);
		return false;
	}

	void DropResources()
	{
		RestoreSRVs();
		terrainTex.Reset();
		terrainSrv.Reset();
		terrainDsv.Reset();
		blended = {};
		blended16 = {};
		resourcesFailed = false;
	}

	void RestoreVS()
	{
		if (!replacedVS)
			return;
		ComPtr<ID3D11VertexShader> bound;
		D3D::context->VSGetShader(&bound, nullptr, nullptr);
		if (bound.Get() == offsetVS.Get())  // a new technique since the offset draw bound its own VS: keep that one
			D3D::context->VSSetShader(replacedVS.Get(), nullptr, 0);
		replacedVS.Reset();
	}

	void ResetTerrainDepth()
	{
		ShadowState().stateUpdateFlags.set(RE::BSGraphics::ShaderFlags::DIRTY_RENDERTARGET);
		RestoreVS();
		renderAltTerrain = false;
	}

	void BlendPrepassDepths()
	{
		auto* c = D3D::context;
		c->OMSetRenderTargets(0, nullptr, nullptr);
		ID3D11ShaderResourceView*  views[2]{ d3d_cast<ID3D11ShaderResourceView>(DepthStencil(DS::kMAIN).depthSRV), terrainSrv.Get() };
		ID3D11UnorderedAccessView* uavs[2]{ blended.uav.Get(), blended16.uav.Get() };
		if (views[0] == blended.srv.Get())
			views[0] = mainBackup;
		c->CSSetShaderResources(0, 2, views);
		c->CSSetUnorderedAccessViews(0, 2, uavs, nullptr);
		c->CSSetShader(blendCS.Get(), nullptr, 0);
		c->Dispatch((width + 7) / 8, (height + 7) / 8, 1);
		ID3D11ShaderResourceView*  nullViews[2]{};
		ID3D11UnorderedAccessView* nullUavs[2]{};
		c->CSSetShaderResources(0, 2, nullViews);
		c->CSSetUnorderedAccessViews(0, 2, nullUavs, nullptr);
		c->CSSetShader(nullptr, nullptr, 0);
		ShadowState().stateUpdateFlags.set(RE::BSGraphics::ShaderFlags::DIRTY_RENDERTARGET);
		c->CopyResource(terrainTex.Get(), d3d_cast<ID3D11Texture2D>(DepthStencil(DS::kMAIN).texture));  // the mask: kMAIN with offset terrain
	}

	void RestoreSRVs()
	{
		if (!swapped)
			return;
		swapped = false;
		DepthStencil(DS::kMAIN).depthSRV = reinterpret_cast<REX::W32::ID3D11ShaderResourceView*>(mainBackup);
		DepthStencil(DS::kPOST_ZPREPASS_COPY).depthSRV = reinterpret_cast<REX::W32::ID3D11ShaderResourceView*>(zCopyBackup);
		if (D3D::context)
			D3D::context->PSSetShaderResources(17, 1, &zCopyBackup);
	}

	bool          hooked = false;
	bool          landFadeOff = false;
	bool landFadeChanged = false;  // we turned bEnableLandFade off (restore on disable)
	bool          renderDepth = false;
	bool          renderTerrainDepth = false;
	bool          renderAltTerrain = false;
	bool          swapped = false;
	bool          resourcesFailed = false;
	std::uint32_t compiledGeneration = ~0u;
	std::uint32_t width = 0, height = 0;
	std::uint32_t terrainPassCount = 0, lastTerrainPasses = 0;
	RE::NiPoint3  eye;

	std::vector<RenderPass> terrainPasses;
	std::vector<RenderPass> noBlendPasses;

	ComPtr<ID3D11Texture2D>          terrainTex;
	ComPtr<ID3D11ShaderResourceView> terrainSrv;
	ComPtr<ID3D11DepthStencilView>   terrainDsv;
	Target                           blended, blended16;
	ComPtr<ID3D11DepthStencilState>  depthState;
	ComPtr<ID3D11VertexShader>       offsetVS;
	ComPtr<ID3D11VertexShader>       replacedVS;
	ComPtr<ID3D11ComputeShader>      blendCS;
	ID3D11ShaderResourceView*        mainBackup = nullptr;   // engine-owned
	ID3D11ShaderResourceView*        zCopyBackup = nullptr;  // engine-owned
};

static Feature::Registrar<TerrainBlendingFeature> reg;

namespace
{
	void Main_RenderDepth::thunk(bool a1, bool a2) { TerrainBlendingFeature::Self().RenderDepth(a1, a2); }

	void RenderPassImmediately::thunk(RE::BSRenderPass* a_pass, std::uint32_t a_technique, bool a_alphaTest, std::uint32_t a_renderFlags)
	{
		Prof::Scope prof(Prof::kTerrainBlending);
		TerrainBlendingFeature::Self().Immediate(a_pass, a_technique, a_alphaTest, a_renderFlags);
	}
}

namespace TerrainBlending
{
	void OnDraw() { TerrainBlendingFeature::Self().Draw(); }
	void BeforeDecals() { TerrainBlendingFeature::Self().RenderDeferred(); }
	void WorldEnd() { TerrainBlendingFeature::Self().WorldEnd(); }
	ID3D11ShaderResourceView* MainDepthBackup() { return TerrainBlendingFeature::Self().MainBackup(); }
	ID3D11ShaderResourceView* SceneDepth16() { return TerrainBlendingFeature::Self().Depth16(); }
}
