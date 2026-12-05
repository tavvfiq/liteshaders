// All engine hooks. Every site is taken from Community Shaders (Bottled Shaders fork, Hooks.cpp and
// Deferred.h); each hook here is the reduced form LiteShaders needs.
#include "Hooks.h"
#include "Profiler.h"

#include "Config.h"
#include "D3D.h"
#include "DebugQuery.h"
#include "Deferred.h"
#include "Feature.h"
#include "Hook.h"
#include "Menu.h"
#include "PerfOverlay.h"
#include "PostProcess.h"
#include "Reflex.h"
#include "ShaderCache.h"
#include "ShaderDefines.h"
#include "ShaderCompiler.h"
#include "SharedData.h"
#include "Features/LinearLighting.h"
#include "Features/TruePBR.h"
#include "Features/TruePBRGrass.h"
#include "ImageSpaceShaders.h"
#include "EngineFixes.h"
#include "ShadowCapture.h"
#include "Features/ReverseZ.h"
#include "Features/Terrain.h"

// Features/ERDetailMaps.cpp (Bottled State::BeginLightingVariants / UpdateLightingVariant)
void ERDetailMaps_BeginTechnique(const RE::BSShader* a_shader, ID3D11PixelShader* a_basePS, std::uint32_t a_lookupPixel);
void ERDetailMaps_Bind(RE::BSRenderPass* a_pass);
void SnowCover_Bind(RE::BSRenderPass* a_pass);  // Features/SnowCover.cpp
void SubsurfaceScattering_Bind(RE::BSRenderPass* a_pass);  // Features/SubsurfaceScattering.cpp

namespace
{
	// call-site helpers shared with features (Hook.h)
	using hook::CallSite;
	using hook::IsCall;
	using hook::Select;

	// ---- render thread shader state (set in BeginTechnique, read by the set-shader thunks) ----
	const RE::BSShader* g_currentShader = nullptr;
	std::uint32_t       g_lookupVertex = 0;
	std::uint32_t       g_lookupPixel = 0;
	bool                g_inFirstPersonView = false;  // inside Main::RenderFirstPersonView (DebugQuery draws)
	std::uint32_t       g_rawPixel = 0;          // engine pixel descriptor of the current technique (pre-lookup)
	bool                g_skipPixel = false;
	bool                g_replaced = false;     // this technique uses replacement VS+PS (never mixed with vanilla)
	bool                g_ready = false;        // device captured and resources made
	bool                g_shaderHooks = false;  // all shader-replacement hooks installed
	ID3D11PixelShader*  g_pairPS = nullptr;     // PS chosen together with the VS for this technique

	// ---- True PBR (Features/TruePBR.cpp): Lighting pixel descriptors with the CS TruePbr bit have no engine object.
	// BeginTechnique lets the engine bind the matching non-PBR technique; SetPixelShader then swaps in a
	// LiteShaders-owned object (ShaderCache::GetPSObject) whose constant table matches the PBR replica.
	constexpr std::uint32_t      kLightingTruePbr = 1u << 3;
	constexpr std::uint32_t      kLightingAnisoLighting = 1u << 16;  // reused as "glint" with TruePbr
	bool                         g_pbr = false;                 // current technique asked for a PBR pixel shader
	bool                         g_pbrActive = false;           // ... and the PBR object is the engine's current PS
	RE::BSGraphics::PixelShader* g_pairPSObject = nullptr;     // that object, chosen with the VS
	// ---- True PBR grass (Features/TruePBRGrass.cpp): the vanilla FlatLit grass technique stands in for CS technique 9;
	// the replica is looked up as 9 (TRUE_PBR + GRASS_LIGHTING), the engine keeps its FlatLit objects (same layout)
	constexpr std::uint32_t kGrassTechniqueMask = 0xF, kGrassTruePbr = 9;
	bool                    g_grassPbr = false;

	// ---- BSLightingShader::SetupGeometry render-space patch (CS Hooks.cpp "updateEyePosition") ----
	// The replica Lighting VS works in world space, so the engine must upload world-space light/eye constants
	// for non-skinned meshes too: AE `and r15d, 1` at +0x71 becomes `and r15d, 0`. Vanilla shaders expect
	// model space, so the patch is only applied while Lighting replacement is active, and reverted otherwise.
	std::uintptr_t                g_renderSpaceSite = 0;
	std::array<std::uint8_t, 4>   g_renderSpaceOriginal{};
	bool                          g_renderSpaceApplied = false;
	constexpr std::array<std::uint8_t, 4> kRenderSpacePatch{ 0x41, 0x83, 0xE7, 0x00 };

	void SyncRenderSpacePatch(bool a_want)
	{
		if (!g_renderSpaceSite || a_want == g_renderSpaceApplied)
			return;
		const auto& bytes = a_want ? kRenderSpacePatch : g_renderSpaceOriginal;
		REL::safe_write(g_renderSpaceSite, bytes.data(), bytes.size());
		g_renderSpaceApplied = a_want;
		logger::info("lighting render-space patch {}", a_want ? "applied (world space)" : "reverted (vanilla)");
	}
	auto& ShadowState()
	{
		return RE::BSGraphics::RendererShadowState::GetSingleton()->GetRuntimeData();
	}

	Hooks::CubemapFrame g_cubeFrame, g_cubeLast;  // render thread; g_cubeLast = frame just finished

	// ---------------- swap chain ----------------
	struct SwapChain_Present
	{
		static HRESULT WINAPI thunk(IDXGISwapChain* a_this, UINT a_sync, UINT a_flags)
		{
			if (a_this != D3D::swapChain || !g_ready)  // !g_ready: init stopped (CORE-2), nothing below is set up
				return func(a_this, a_sync, a_flags);
			// between frames: no SetupGeometry is executing, so the code bytes can be swapped safely
			SyncRenderSpacePatch(g_shaderHooks && ShaderCache::Enabled(RE::BSShader::Type::Lighting));
			g_cubeLast = std::exchange(g_cubeFrame, {});
			LinearLighting::FrameBoundary(g_shaderHooks);
			Menu::Render();
			Feature::FrameBoundaryAll();  // after the menu, so settings changed in it apply from the next frame
			if (g_shaderHooks)
				ShaderCache::PrewarmStep();
			ShadowCapture::FrameBoundary();  // last frame's sun cascades are stale from here
			EngineFixes::FrameBoundary();    // sun shadow-slot bits for the next frame's cull (Bottled State::Reset)
			if (g_ready && g_shaderHooks)
				Deferred::EnsureWaterTargets();  // between frames: nothing holds the water targets bound
			PerfOverlay::BeforePresent();
			DebugQuery::Point("present");
			DebugQuery::Poll();
			Reflex::Marker(Reflex::kRenderSubmitEnd);
			Reflex::Marker(Reflex::kPresentStart);
			const auto hr = func(a_this, a_sync, a_flags);
			Reflex::Marker(Reflex::kPresentEnd);
			SharedData::OnFrameEnd();
			PerfOverlay::AfterPresent();
			return hr;
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	struct SwapChain_ResizeBuffers
	{
		static HRESULT WINAPI thunk(IDXGISwapChain* a_this, UINT a_count, UINT a_width, UINT a_height, DXGI_FORMAT a_format, UINT a_flags)
		{
			if (a_this != D3D::swapChain || !g_ready)  // !g_ready: init stopped (CORE-2), no feature was set up
				return func(a_this, a_count, a_width, a_height, a_format, a_flags);
			// DXGI rejects ResizeBuffers while any back-buffer view is alive
			Menu::OnResizeBegin();
			const auto hr = func(a_this, a_count, a_width, a_height, a_format, a_flags);
			DXGI_SWAP_CHAIN_DESC desc{};
			if (SUCCEEDED(hr) && SUCCEEDED(a_this->GetDesc(&desc))) {
				D3D::width = desc.BufferDesc.Width;
				D3D::height = desc.BufferDesc.Height;
				logger::info("swap chain resized to {}x{}", D3D::width, D3D::height);
				PostProcess::OnResize();
				Feature::ResizeAll();
			} else if (FAILED(hr)) {
				logger::warn("ResizeBuffers({}x{}) failed: {:#x}", a_width, a_height, static_cast<std::uint32_t>(hr));
			}
			return hr;
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	// ---------------- immediate context Map/Unmap: PerFrame snapshot ----------------
	struct Context_Map
	{
		static HRESULT STDMETHODCALLTYPE thunk(ID3D11DeviceContext* a_this, ID3D11Resource* a_resource, UINT a_sub, D3D11_MAP a_type, UINT a_flags, D3D11_MAPPED_SUBRESOURCE* a_mapped)
		{
			const HRESULT hr = func(a_this, a_resource, a_sub, a_type, a_flags, a_mapped);
			if (SUCCEEDED(hr) && a_this == D3D::context)
				SharedData::OnContextMap(a_resource, a_mapped);
			return hr;
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	struct Context_Unmap
	{
		static void STDMETHODCALLTYPE thunk(ID3D11DeviceContext* a_this, ID3D11Resource* a_resource, UINT a_sub)
		{
			if (a_this == D3D::context)
				SharedData::OnContextUnmap(a_resource);
			func(a_this, a_resource, a_sub);
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	// ---------------- renderer init ----------------
	struct Renderer_InitD3D
	{
		static void thunk()
		{
			func();
			D3D::Capture();
			if (!D3D::device || !D3D::context || !D3D::swapChain) {
				logger::critical("renderer init: device not captured, LiteShaders inactive");
				return;
			}
			const bool present = hook::detour_vfunc<8, SwapChain_Present>(D3D::swapChain);
			const bool resize = hook::detour_vfunc<13, SwapChain_ResizeBuffers>(D3D::swapChain);
			logger::info("swap chain hooks: Present {} ResizeBuffers {}", present ? "ok" : "FAILED", resize ? "ok" : "FAILED");
			// review CORE-2: every per-frame step (frame counter, feature boundaries, render-space patch sync, menu) runs from
			// Present, and ResizeBuffers keeps the targets in step; without either, shader replacement would run on dead
			// per-frame state. Stay inactive like a failed device capture (the hooks that did install see g_ready false).
			if (!present || !resize) {
				logger::critical("swap chain hooks incomplete (Present {}, ResizeBuffers {}): LiteShaders inactive", present ? "ok" : "FAILED", resize ? "ok" : "FAILED");
				ReverseZ::Abandon("swap chain hooks incomplete");  // targets already converted; BeforeDraw will not run
				return;
			}
			const bool map = hook::detour_vfunc<14, Context_Map>(D3D::context);
			const bool unmap = hook::detour_vfunc<15, Context_Unmap>(D3D::context);
			logger::info("context hooks: Map {} Unmap {}", map ? "ok" : "FAILED", unmap ? "ok" : "FAILED");

			ShaderCompiler::Start();
			SharedData::Setup();
			PostProcess::SetupResources();
			Feature::SetupAll();
			Menu::Init();
			g_ready = true;
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	// ---------------- input ----------------
	struct Input_PollInputDevices
	{
		static void thunk(RE::BSTEventSource<RE::InputEvent*>* a_dispatcher, RE::InputEvent* const* a_events)
		{
			// Reflex frame start (NVIDIA DLSS on): sleep to the driver's pacing point, then the frame's first marker
			Reflex::Sleep();
			Reflex::Marker(Reflex::kSimulationStart);
			Menu::ProcessInput(a_events);
			if (Menu::WantsInput()) {
				// menu open: the game sees an empty batch (same trick as CS)
				constexpr RE::InputEvent* const empty[] = { nullptr };
				func(a_dispatcher, empty);
				return;
			}
			func(a_dispatcher, a_events);
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	// ---------------- shader replacement ----------------
	struct BSShader_BeginTechnique
	{
		static bool thunk(RE::BSShader* a_shader, std::uint32_t a_vertex, std::uint32_t a_pixel, bool a_skipPixel)
		{
			Prof::Scope prof(Prof::kBeginTechnique);
			g_currentShader = a_shader;
			ShaderCache::NoteShader(*a_shader);
			g_skipPixel = a_skipPixel;
			g_lookupVertex = a_vertex;
			g_lookupPixel = a_pixel;
			g_rawPixel = a_pixel;
			ShaderCache::ModifyLookup(*a_shader, g_lookupVertex, g_lookupPixel);
			g_grassPbr = a_shader->shaderType.get() == RE::BSShader::Type::Grass && TruePBRGrass::Requested() && !a_skipPixel;
			if (g_grassPbr) {
				const auto tech = a_pixel & kGrassTechniqueMask;
				if (tech == 7 || tech == 8)  // depth techniques stay vanilla
					g_grassPbr = false;
				else {
					g_lookupVertex = (g_lookupVertex & ~kGrassTechniqueMask) | kGrassTruePbr;
					g_lookupPixel = (g_lookupPixel & ~kGrassTechniqueMask) | kGrassTruePbr;
				}
			}

			// PBR: the engine looks up the non-PBR permutation (it has no PBR one); the PBR object replaces its PS
			g_pbr = a_shader->shaderType.get() == RE::BSShader::Type::Lighting && (a_pixel & kLightingTruePbr) && !a_skipPixel;
			g_pbrActive = false;
			const bool          lighting = a_shader->shaderType.get() == RE::BSShader::Type::Lighting;
			const std::uint32_t enginePixel = lighting ? a_pixel & ~(kLightingTruePbr | LandscapeSeams::kFlag | ((a_pixel & kLightingTruePbr) ? kLightingAnisoLighting : 0u)) : a_pixel;
			// Landscape Seams: the engine has no seams technique; while the replica one compiles the vanilla terrain one draws
			const std::uint32_t engineVertex = lighting ? a_vertex & ~LandscapeSeams::kFlag : a_vertex;

			// b4: original vertex descriptor; pixel = only the bits stripped from the lookup (the HLSL
			// branches on those at runtime). Port of CS Util::ShaderDescriptor::UploadedPixelDescriptor.
			SharedData::permutation.VertexShaderDescriptor = a_vertex;
			SharedData::permutation.PixelShaderDescriptor = a_pixel & ~(g_lookupPixel & ~ShaderDefines::RuntimePixelBits(a_shader->shaderType.get()));
			// Deferred (Bottled State::ModifyShaderLookup): inside the main world's opaque window the replica pixel shader is
			// the DEFERRED variant (lookup only; the engine keeps its forward object, same constant layout)
			if (Deferred::InPass() && !a_skipPixel)
				g_lookupPixel |= Deferred::PixelBit(a_shader->shaderType.get());
			// PBR landscape: its material cannot go through the vanilla shaders, so wait for the PBR object
			if (g_pbr) {
				const auto tech = (a_pixel >> 24) & 0x3F;
				if ((tech == 8 || tech == 19) && !(ShaderCache::GetPSObject(*a_shader, g_lookupPixel) && ShaderCache::GetVS(*a_shader, g_lookupVertex))) {
					static std::unordered_set<std::uint64_t> logged;  // render thread only
					if (logged.insert((std::uint64_t(g_lookupVertex) << 32) | g_lookupPixel).second)
						logger::info("True PBR terrain VS {:08X} / PS {:08X}: replica not ready, quad skipped until it compiles (a FAILED line for it means it stays hidden)", g_lookupVertex, g_lookupPixel);
					return false;
				}
			}
			// Reverse-Z: the vanilla sky VS writes standard far-plane depth, so sky draws wait for the replica (Bottled)
			if (ReverseZ::Active() && a_shader->shaderType.get() == RE::BSShader::Type::Sky &&
				!(ShaderCache::GetVS(*a_shader, g_lookupVertex) && (a_skipPixel || ShaderCache::GetPS(*a_shader, g_lookupPixel)))) {
				static std::unordered_set<std::uint64_t> waited;  // render thread only
				if (waited.insert((std::uint64_t(g_lookupVertex) << 32) | g_lookupPixel).second)
					logger::info("[ReverseZ] sky VS {:08X} / PS {:08X} hidden until its replica is ready (a 'FAILED' compile line for it means it stays hidden)", g_lookupVertex, g_lookupPixel);
				return false;
			}
			bool found = false;
			{
				Prof::Scope engine(Prof::kEngine);
				found = func(a_shader, engineVertex, enginePixel, a_skipPixel);
				if (!found && g_pbr)  // PBR clears Specular; the vanilla permutation with it is the likelier one to exist
					found = func(a_shader, engineVertex, enginePixel | (1u << 9), a_skipPixel);
			}
			if (!found && enginePixel != a_pixel) {
				static std::unordered_set<std::uint32_t> logged;  // render thread only
				if (logged.insert(a_pixel).second)
					logger::warn("True PBR: no vanilla Lighting technique {:08X} to base PBR pixel {:08X} on; draw skipped", enginePixel, a_pixel);
			}
			return found;
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	// Replaces the engine's "set current vertex shader" call inside BeginTechnique. The engine keeps
	// the vanilla object as current (constant tables, input layout); only the D3D shader differs.
	struct BeginTechnique_SetVertexShader
	{
		static void thunk(RE::BSGraphics::Renderer* a_renderer, RE::BSGraphics::VertexShader* a_vertexShader)
		{
			Prof::Scope prof(Prof::kSetShaders);
			if (!g_ready) {  // device capture failed: behave exactly like the engine
				func(a_renderer, a_vertexShader);
				return;
			}
			auto& ss = ShadowState();
			// Replica VS output layout differs from vanilla, so VS and PS are replaced together or not at all.
			// The engine calls SetVertexShader before SetPixelShader inside BeginTechnique.
			ID3D11VertexShader* replacement = nullptr;
			g_replaced = false;
			g_pairPS = nullptr;
			g_pairPSObject = nullptr;
			if (g_shaderHooks && g_currentShader && ShaderCache::Enabled(g_currentShader->shaderType.get())) {
				replacement = ShaderCache::GetVS(*g_currentShader, g_lookupVertex);
				if (g_pbr) {
					g_pairPSObject = ShaderCache::GetPSObject(*g_currentShader, g_lookupPixel);
					g_pairPS = g_pairPSObject ? reinterpret_cast<ID3D11PixelShader*>(g_pairPSObject->shader) : nullptr;
				} else {
					// fetched for skipPixel / depth-only too (Bottled binds the replica whenever the cache has one): with no PS
					// bound here the previous draw's stays, e.g. an alpha-test depth PS that discards the next mesh entirely
					g_pairPS = ShaderCache::GetPS(*g_currentShader, g_lookupPixel);
				}
				if (replacement && (g_skipPixel || g_pairPS))
					g_replaced = true;
				else
					replacement = nullptr;
			}

			ss.stateUpdateFlags.set(RE::BSGraphics::ShaderFlags::DIRTY_VERTEX_DESC);
			ss.currentVertexShader = a_vertexShader;
			D3D::context->VSSetShader(replacement ? replacement : d3d_cast<ID3D11VertexShader>(a_vertexShader->shader), nullptr, 0);
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	struct BeginTechnique_SetPixelShader
	{
		static void thunk(RE::BSGraphics::Renderer* a_renderer, RE::BSGraphics::PixelShader* a_pixelShader)
		{
			Prof::Scope prof(Prof::kSetShaders);
			if (!g_ready) {
				func(a_renderer, a_pixelShader);
				return;
			}
			auto& ss = ShadowState();
			// Bottled BeginTechnique_SetPixelShader: the replica is bound even when the engine passes no PS object
			ID3D11PixelShader* replacement = g_replaced ? g_pairPS : nullptr;
			// PBR: the engine's SetupTechnique/Material/Geometry write through the current object's constant table
			RE::BSGraphics::PixelShader* object = a_pixelShader;
			if (replacement && g_pairPSObject) {
				object = g_pairPSObject;
				g_pbrActive = true;
			}
			// ImageSpace: pixel shader only, vanilla VS kept, layout verified against the vanilla objects
			if (!replacement && a_pixelShader && g_shaderHooks && g_currentShader && g_currentShader->shaderType.get() == RE::BSShader::Type::ImageSpace)
				replacement = ImageSpaceShaders::GetPS(*g_currentShader, ss.currentVertexShader, a_pixelShader);

			ss.currentPixelShader = object;
			if (replacement || a_pixelShader)
				D3D::context->PSSetShader(replacement ? replacement : d3d_cast<ID3D11PixelShader>(a_pixelShader->shader), nullptr, 0);
			// detail-map variant selection starts from the replica PS of this technique (vanilla PS: none)
			ERDetailMaps_BeginTechnique(g_currentShader, replacement && g_replaced ? replacement : nullptr, g_lookupPixel);
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	// BSLightingShader::SetupGeometry (vtable slot 6): flag additive (DestBlend = ONE) meshes so the
	// replica skips fog on them (Lighting.hlsl AdditiveLighting). Port of CS UpdateLightingShaderPermutation.
	struct BSLightingShader_SetupGeometry
	{
		static constexpr std::uint32_t kAdditive = 1u << 6;  // Permutation ExtraFlags::AdditiveLighting

		static void thunk(RE::BSShader* a_shader, RE::BSRenderPass* a_pass, std::uint32_t a_flags)
		{
			auto& extra = SharedData::permutation.ExtraShaderDescriptor;
			extra &= ~kAdditive;
			if (a_pass && a_pass->geometry) {
				auto* alpha = a_pass->geometry->GetGeometryRuntimeData().alphaProperty.get();
				if (alpha && alpha->GetAlphaBlending() && alpha->GetDestBlendMode() == RE::NiAlphaProperty::AlphaFunction::kOne)
					extra |= kAdditive;
			}
			if (g_ready) {
				LandscapeSeams::Bind(a_pass);  // PS t104-t121 for a seams pass
				ERDetailMaps_Bind(a_pass);     // detail-map variant + PS t23 / b8 for this draw (ERDetailMaps.cpp)
				SnowCover_Bind(a_pass);        // Snow Cover per-draw ExtraFlags NoSnow / NoFoliageTint / SnowRooftop / SnowLODTree
				SubsurfaceScattering_Bind(a_pass);  // Bottled SSS SetupSkin (same vfunc): deferred skin draws, ExtraFlags IsBeastRace
			}
			func(a_shader, a_pass, a_flags);
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	// BSSkyShader::SetupGeometry (vtable slot 6): sun glare depth occlusion inputs (CS SkyExtensions).
	struct BSSkyShader_SetupGeometry
	{
		static constexpr std::uint32_t kIsSun = 1u << 4, kIsMoon = 1u << 11;  // Permutation ExtraFlags

		static void thunk(RE::BSShader* a_shader, RE::BSRenderPass* a_pass, std::uint32_t a_flags)
		{
			// CS State::UpdateSkyShaderPermutation: sun disc / glare and moons get flags the replica tests
			auto& extra = SharedData::permutation.ExtraShaderDescriptor;
			extra &= ~(kIsSun | kIsMoon);
			using SO = RE::BSSkyShaderProperty::SkyObject;
			const auto* sky = a_pass ? static_cast<const RE::BSSkyShaderProperty*>(a_pass->shaderProperty) : nullptr;
			const auto type = sky ? sky->uiSkyObjectType.get() : SO::SO_SUN_GLARE;
			if (sky && (type == SO::SO_SUN || type == SO::SO_SUN_GLARE))
				extra |= kIsSun;
			if (sky && type == SO::SO_MOON)
				extra |= kIsMoon;

			func(a_shader, a_pass, a_flags);
			ReverseZ::ClearSkyDepthBias();  // no-op unless Reverse-Z reversed this pass
			// these draws depth-test against the scene in the replica: bind VS/PS t17 (+ VS b4/b5)
			if (g_ready && sky && (extra & (kIsSun | kIsMoon)) && ShaderCache::Enabled(RE::BSShader::Type::Sky))
				SharedData::BindSunGlareVS();
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	// Runs before every draw/dispatch: keep b4/b5 current.
	// Terrain probe (user 0.9.5: quads black until later, not in Bottled): a terrain draw (Lighting technique 8 MTLand / 19 MTLandLODBlend)
	// whose six base colour slots are not all bound, or a PBR terrain pass that did not get the PBR shader, is logged
	// once per descriptor + slot mask. Render thread; a handful of terrain draws per frame.
	void ProbeTerrainDraw()
	{
		if (!g_currentShader || g_currentShader->shaderType.get() != RE::BSShader::Type::Lighting)
			return;
		const auto tech = (g_rawPixel >> 24) & 0x3F;
		if (tech != 8 && tech != 19)
			return;
		ID3D11ShaderResourceView* views[6]{};
		D3D::context->PSGetShaderResources(0, 6, views);
		std::uint32_t missing = 0;
		for (std::uint32_t i = 0; i < 6; ++i) {
			if (views[i])
				views[i]->Release();
			else
				missing |= 1u << i;
		}
		const bool pbrMismatch = g_pbr && !g_pbrActive;
		if (!missing && !pbrMismatch)
			return;
		static std::unordered_set<std::uint64_t> logged;  // render thread only
		if (logged.insert((std::uint64_t(g_rawPixel) << 8) | (missing << 1) | static_cast<std::uint64_t>(pbrMismatch)).second)
			logger::warn("terrain probe: PS {:08X} drawn with base colour slots missing {:06b}{}", g_rawPixel, missing,
				pbrMismatch ? ", PBR pass without the PBR shader" : "");
	}

	struct BSGraphics_SetDirtyStates
	{
		static void thunk(bool a_isCompute)
		{
			func(a_isCompute);
			// review CORE-4: a sun / moon pass left kMAIN depth at VS / PS t17; the first non-sky draw gets the default back.
			// Here, not at BeginTechnique: the OM (the sky's z-prepass DSV) is applied by the call above, and D3D nulls an
			// SRV of a bound DSV. Before Reverse-Z's per-draw swap, which picks the forward mirror for vanilla readers.
			if (g_ready && !a_isCompute && g_currentShader && g_currentShader->shaderType.get() != RE::BSShader::Type::Sky)
				SharedData::EndSunGlareDepth();  // no-op unless a sun / moon pass is pending
			// Reverse-Z: non-replica draws/dispatches get forward depth + PerFrame (no-op when inactive)
			if (g_ready) {
				Prof::Scope prof(Prof::kReverseZDraw);
				ReverseZ::BeforeDraw(a_isCompute, g_replaced, g_currentShader && g_currentShader->shaderType.get() == RE::BSShader::Type::ImageSpace);
			}
			Prof::Scope prof(Prof::kSetDirtyStatesRest);
			if (g_ready && !a_isCompute)
				DebugQuery::OnDraw(g_inFirstPersonView, g_currentShader ? static_cast<int>(g_currentShader->shaderType.get()) : -1, g_rawPixel, g_lookupVertex);
			if (g_ready && !a_isCompute) {
				SharedData::OnDraw();
				TruePBR::OnDraw(g_pbrActive);
				ProbeTerrainDraw();
				ShadowCapture::OnDraw(g_currentShader, g_rawPixel);  // grabs the sun cascades on the shadow-mask draw
				TerrainHelper::OnDraw();    // PS t92-t97 terrain height maps (when changed)
				TerrainBlending::OnDraw();  // pre-pass terrain: second depth target / offset VS
				TruePBRGrass::OnDraw();     // PS b1 PerMaterial for a PBR grass draw
			}
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	// The engine resets its pipeline state (and our slots) here; re-bind b4-b6 / t17 after it.
	struct Renderer_ResetState
	{
		static void thunk(void* a_this)
		{
			func(a_this);
			if (g_ready)
				SharedData::Bind();
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	// ---------------- world pass scope ----------------
	// Replica HLSL reads ExtraFlags::InWorld (e.g. Lighting.hlsl directional-shadow condition), so it is
	// set while the main world and first-person views render. Sites from CS Deferred.h.
	bool g_prepassDone = false;  // Feature::PrepassAll ran for the current main world pass

	struct Main_RenderWorld
	{
		static void thunk(bool a1)
		{
			SharedData::permutation.ExtraShaderDescriptor |= SharedData::kExtraInWorld;
			SharedData::inMainWorld = true;
			g_prepassDone = false;
			PerfOverlay::SetMark(PerfOverlay::Mark::kWorldBegin);
			func(a1);
			if (g_ready) {
				Deferred::Abort();            // safety net: no-op when the decal call ended the deferred pass
				TerrainBlending::WorldEnd();  // nothing may stay held back past the world pass
			}
			PerfOverlay::SetMark(PerfOverlay::Mark::kWorldEnd);
			SharedData::inMainWorld = false;
			SharedData::permutation.ExtraShaderDescriptor &= ~SharedData::kExtraInWorld;
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	// First opaque batch of the main world (CS Deferred.h Main_RenderWorld_Start -> StartDeferred -> Prepass):
	// feature compute passes the opaque draws read (Skylighting probes, IBL SH). At most once per main world pass.
	// Bottled StartDeferred order: G-buffer slot swap, PrepassPasses, OverrideBlendStates (each a no-op while deferred is off).
	// perf overlay stage marks (outermost thunks, installed after the feature hooks: LLF on RenderShadowMaps,
	// TerrainBlending on RenderDepth). Signatures as Bottled / TerrainBlending hook them.
	struct Main_RenderShadowMaps_Mark
	{
		static void thunk()
		{
			PerfOverlay::SetMark(PerfOverlay::Mark::kShadowMapsBegin);
			func();
			PerfOverlay::SetMark(PerfOverlay::Mark::kShadowMapsEnd);
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};
	struct Main_RenderDepth_Mark
	{
		static void thunk(bool a1, bool a2)
		{
			PerfOverlay::SetMark(PerfOverlay::Mark::kDepthBegin);
			func(a1, a2);
			PerfOverlay::SetMark(PerfOverlay::Mark::kDepthEnd);
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	struct Main_RenderWorld_Start
	{
		static void thunk(RE::BSBatchRenderer* a_this, std::uint32_t a_start, std::uint32_t a_end, std::uint32_t a_flags, int a_group)
		{
			if (g_ready && g_shaderHooks && SharedData::inMainWorld && !g_prepassDone && Config::Get().replaceShaders) {
				g_prepassDone = true;
				Deferred::Start();
				if (Feature::AnyPrepass()) {
					// engine targets may still hold textures the passes read; the engine re-applies its own (CS PrepassPasses)
					D3D::context->OMSetRenderTargets(0, nullptr, nullptr);
					ShadowState().stateUpdateFlags.set(RE::BSGraphics::ShaderFlags::DIRTY_RENDERTARGET);
					Feature::PrepassAll();
				}
				Deferred::OverrideBlendStates();
			}
			func(a_this, a_start, a_end, a_flags, a_group);
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	// BSCubeMapCamera::RenderCubemap (vtable 0x35, CS Deferred.h): the replica tests ExtraFlags::InReflection
	// (fog applied in the PS, no screen-space inputs such as contact shadows or SSGI).
	// Water cubemap throttle (Bottled Shaders Deferred.cpp BSCubeMapCamera_RenderCubemap, GPL-3.0, core setting
	// throttleWaterCubemap): the engine renders the water reflection cubemap in two calls per frame (a4 = last call);
	// the first is held back and the last renders one face, rotating through all six, so the cost halves and the
	// reflection refreshes over six frames instead of three. Any other call pattern renders as the engine asked.
	struct BSCubeMapCamera_RenderCubemap
	{
		static void Render(RE::NiAVObject* a_camera, int a_faces, bool a3, bool a4, bool a5)
		{
			g_cubeFrame.faces |= static_cast<std::uint32_t>(a_faces);
			g_cubeFrame.lastFaces = static_cast<std::uint32_t>(a_faces);
			++g_cubeFrame.calls;
			auto& extra = SharedData::permutation.ExtraShaderDescriptor;
			const bool was = (extra & SharedData::kExtraInReflection) != 0;
			extra |= SharedData::kExtraInReflection;
			func(a_camera, a_faces, a3, a4, a5);
			if (!was)
				extra &= ~SharedData::kExtraInReflection;
		}

		static void thunk(RE::NiAVObject* a_camera, int a_faces, bool a3, bool a4, bool a5)
		{
			static constexpr int kFaceOrder[6] = { 0, 1, 4, 2, 3, 5 };
			static int           pendingFaces = 0;
			static std::uint32_t batchIndex = 0;
			static std::uint32_t nextFace = 0;

			const std::uint32_t index = batchIndex;
			batchIndex = a4 ? 0 : index + 1;
			if (Config::Get().throttleWaterCubemap && index == 0 && !a4) {
				pendingFaces = a_faces;
				return;
			}
			if (const int held = std::exchange(pendingFaces, 0)) {
				if (index == 1 && a4) {
					a_faces = 1 << kFaceOrder[nextFace];
					nextFace = (nextFace + 1) % 6;
				} else {
					Render(a_camera, held, a3, false, a5);
				}
			}
			Render(a_camera, a_faces, a3, a4, a5);
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	struct Main_RenderFirstPersonView
	{
		static void thunk(bool a1, bool a2)
		{
			SharedData::permutation.ExtraShaderDescriptor |= SharedData::kExtraInWorld;
			g_inFirstPersonView = true;
			func(a1, a2);
			g_inFirstPersonView = false;
			DebugQuery::Point("fp");
			SharedData::permutation.ExtraShaderDescriptor &= ~SharedData::kExtraInWorld;
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	// ---------------- post-processing ----------------
	// The call into the HDR tonemap (ISHDR, "HDRTonemapBlendCinematic") pass. a_in = HDR target
	// (kMAIN or kMAIN_COPY), a_out = LDR target.
	struct ImageSpace_HDRTonemap
	{
		static void thunk(RE::ImageSpaceManager* a_manager, RE::ImageSpaceEffect* a_effect, std::uint32_t a_in, std::uint32_t a_out, RE::ImageSpaceShaderParam* a_param)
		{
			PerfOverlay::SetMark(PerfOverlay::Mark::kPost);
			DebugQuery::Point("post");
			if (g_ready && a_in < RE::RENDER_TARGETS::kTOTAL && a_out < RE::RENDER_TARGETS::kTOTAL) {
				const auto in = D3D::GetTarget(static_cast<RE::RENDER_TARGETS::RENDER_TARGET>(a_in));
				const auto out = D3D::GetTarget(static_cast<RE::RENDER_TARGETS::RENDER_TARGET>(a_out));
				// the HDR target may still be bound for output (ISRefraction keeps kMAIN_COPY bound);
				// unbind so sampling it is legal, and tell the engine its RT cache is stale
				D3D::context->OMSetRenderTargets(0, nullptr, nullptr);
				ShadowState().stateUpdateFlags.set(RE::BSGraphics::ShaderFlags::DIRTY_RENDERTARGET);

				PostProcess::Run(in.texture, in.srv);
				if (PostProcess::RunTonemap(in.texture, in.srv, out.texture, out.rtv)) {
					// leave the RT state the skipped vanilla pass would have left (CS State::HandlePostProcessing)
					ID3D11RenderTargetView* rtv = out.rtv;
					D3D::context->OMSetRenderTargets(1, &rtv, nullptr);
					auto& ss = ShadowState();
					ss.renderTargets[0] = static_cast<RE::RENDER_TARGETS::RENDER_TARGET>(a_out);
					ss.setRenderTargetMode[0] = RE::BSGraphics::SetRenderTargetMode::SRTM_NO_CLEAR;
					for (int i = 1; i < D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT; ++i) {
						ss.renderTargets[i] = RE::RENDER_TARGETS::kNONE;
						ss.setRenderTargetMode[i] = RE::BSGraphics::SetRenderTargetMode::SRTM_NO_CLEAR;
					}
					ss.depthStencil = static_cast<std::uint32_t>(-1);
					return;  // owner wrote the LDR target; vanilla pass skipped
				}
			}
			func(a_manager, a_effect, a_in, a_out, a_param);
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	template <class T>
	bool Detour(const char* a_name, REL::RelocationID a_id)
	{
		const bool ok = hook::detour<T>(a_id);
		logger::info("detour {} at base+{:#x}: {}", a_name, a_id.address() - REL::Module::get().base(), ok ? "ok" : "FAILED");
		return ok;
	}
}

namespace Hooks
{
	bool ReplacedTechnique() { return g_ready && g_replaced && g_pairPS; }
	bool PBRTechniqueActive() { return g_ready && g_pbrActive; }
	bool GrassPBRTechnique() { return g_ready && g_grassPbr; }
	CubemapFrame LastCubemapFrame() { return g_cubeLast; }
	bool InCubemapRender() { return (SharedData::permutation.ExtraShaderDescriptor & SharedData::kExtraInReflection) != 0; }
	std::uint32_t PixelDescriptor() { return g_rawPixel; }

	void Install()
	{
		logger::info("installing hooks (runtime {})", REL::Module::get().version().string());

		// Community Shaders patches the same call sites with thunks that never call the original:
		// running both means one of them silently does nothing. Refuse to share.
		// This DLL itself ships as CommunityShaders.dll (PGLite detects CS by file name), so only a module of
		// that name that is not this one counts.
		HMODULE self = nullptr;
		GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
			reinterpret_cast<LPCWSTR>(&Install), &self);
		const auto foreign = [self](const wchar_t* a_name) {
			const HMODULE m = GetModuleHandleW(a_name);
			return m && m != self;
		};
		if (foreign(L"CommunityShaders.dll") || foreign(L"BottledShaders.dll")) {
			logger::critical("Community Shaders is loaded: LiteShaders disables all its hooks. Run one or the other.");
			return;
		}
		// pre-0.5.1 builds were LiteShaders.dll; such a leftover sees this DLL as CS and disables itself
		if (foreign(L"LiteShaders.dll"))
			logger::warn("an old LiteShaders.dll is also loaded (it disables itself); delete it from SKSE\\Plugins");

		const auto initD3D = REL::RelocationID(75595, 77226).address() + REL::Relocate(0x50, 0x2BC);
		if (!CallSite<Renderer_InitD3D>("Renderer::Init -> InitD3D", initD3D)) {
			logger::critical("cannot hook renderer init: LiteShaders disabled");
			return;
		}

		CallSite<Input_PollInputDevices>("BSInputDeviceManager::PollInputDevices", REL::RelocationID(67315, 68617).address() + REL::Relocate(0x7B, 0x7B));

		// shader replacement: only if every piece installs, otherwise leave vanilla untouched
		const auto begin = REL::RelocationID(101341, 108328);
		const auto setVS = begin.address() + REL::Relocate(0xC3, 0xD5);
		const auto setPS = begin.address() + REL::Relocate(0xD7, 0xEB);
		// The replica HLSL follows the AE 1.7.99+ engine contract; CS needs ~10 adapter hooks
		// (LegacyGraphicsCompatibility) to run it on SE/AE 1.6, which LiteShaders does not port.
		const bool modern = REL::Module::IsAE() && REL::Module::IsAtLeast(SKSE::RUNTIME_SSE_1_7_99);
		// render-space patch site: verify the instruction before ever writing it
		const auto renderSpace = REL::RelocationID(100565, 107300).address() + 0x71;
		const auto* rs = reinterpret_cast<const std::uint8_t*>(renderSpace);
		const bool renderSpaceOk = modern && rs[0] == 0x41 && rs[1] == 0x83 && rs[2] == 0xE7;
		if (!modern) {
			logger::warn("runtime older than AE 1.7.99: vanilla shader replacement unavailable (post effects still work)");
			Config::Get().replaceShaders = false;
		} else if (!renderSpaceOk) {
			logger::error("BSLightingShader::SetupGeometry+0x71: expected 41 83 E7, found {:02X} {:02X} {:02X}; shader replacement disabled", rs[0], rs[1], rs[2]);
			Config::Get().replaceShaders = false;
		} else if (IsCall(setVS) && IsCall(setPS)) {
			std::memcpy(g_renderSpaceOriginal.data(), rs, g_renderSpaceOriginal.size());
			g_renderSpaceSite = renderSpace;
			// call-site thunks first: the detour rewrites the function prologue, not these call sites
			CallSite<BeginTechnique_SetVertexShader>("BeginTechnique -> SetVertexShader", setVS);
			CallSite<BeginTechnique_SetPixelShader>("BeginTechnique -> SetPixelShader", setPS);
			// the set-shader thunks only replace once every piece below is in: without BeginTechnique there is
			// no descriptor, without SetDirtyStates b4 is never uploaded (replica would read descriptor 0)
			const bool ok = Detour<BSShader_BeginTechnique>("BSShader::BeginTechnique", begin) &&
			                Detour<BSGraphics_SetDirtyStates>("BSGraphics::SetDirtyStates", REL::RelocationID(75580, 77386)) &&
			                Detour<Renderer_ResetState>("Renderer::ResetState", REL::RelocationID(75570, 77371));
			if (ok) {
				REL::Relocation<std::uintptr_t> vtbl{ RE::VTABLE_BSLightingShader[0] };
				BSLightingShader_SetupGeometry::func = vtbl.write_vfunc(0x6, BSLightingShader_SetupGeometry::thunk);
				logger::info("vfunc BSLightingShader::SetupGeometry hooked");
				REL::Relocation<std::uintptr_t> skyVtbl{ RE::VTABLE_BSSkyShader[0] };
				BSSkyShader_SetupGeometry::func = skyVtbl.write_vfunc(0x6, BSSkyShader_SetupGeometry::thunk);
				logger::info("vfunc BSSkyShader::SetupGeometry hooked");
				REL::Relocation<std::uintptr_t> cubeVtbl{ RE::VTABLE_BSCubeMapCamera[0] };
				BSCubeMapCamera_RenderCubemap::func = cubeVtbl.write_vfunc(0x35, BSCubeMapCamera_RenderCubemap::thunk);
				logger::info("vfunc BSCubeMapCamera::RenderCubemap hooked (InReflection)");
				g_shaderHooks = true;
				// after the Lighting SetupGeometry hook above, so Linear Lighting's wrapper chains in front of it
				LinearLighting::InstallHooks();
				ReverseZ::Install(true);  // boot-latched; converts the depth targets when the renderer creates them
				Deferred::InstallWaterBlendHook();  // FX-1(a): history clear for the ISWaterBlend replica
			} else {
				logger::error("shader replacement disabled: a required detour failed");
				Config::Get().replaceShaders = false;
			}
		} else {
			logger::error("shader replacement hooks skipped (unexpected code at BeginTechnique)");
			Config::Get().replaceShaders = false;
		}

		const auto mainRender = REL::RelocationID(35560, 36559).address();
		CallSite<Main_RenderFirstPersonView>("Main::Render -> RenderFirstPersonView", mainRender + Select<std::uintptr_t>(0x944, 0x954, 0x971));
		const bool worldHooks = CallSite<Main_RenderWorld>("Main::Render -> RenderWorld", mainRender + Select<std::uintptr_t>(0x831, 0x841, 0x85E)) &&
		                        g_shaderHooks &&
		                        CallSite<Main_RenderWorld_Start>("RenderWorld -> RenderBatches (first opaque)", REL::RelocationID(99938, 106583).address() + REL::Relocate(0x8E, 0x84));
		// feature-owned engine hooks (Skylighting, IBL, SSGI) feed replica shaders and run from the world-pass hooks:
		// without both world hooks their Prepass never runs, so they must not install (or add defines) at all
		if (worldHooks) {
			Feature::InstallHooksAll();
			EngineFixes::Install();      // Bottled sun-shadow engine fixes (after TruePBR: chains over its GetRenderPasses vfunc)
			// perf overlay stage marks (RelocationID 35560 / 36559: RenderShadowMaps +0x2EC/0x2EC/0x30A, RenderDepth
			// +0x395/0x395/0x3B3, skyrim_re RENDER_RE.md 8.1 rows 6-7)
			CallSite<Main_RenderShadowMaps_Mark>("[PerfOverlay] Main::Render -> RenderShadowMaps", mainRender + Select<std::uintptr_t>(0x2EC, 0x2EC, 0x30A));
			CallSite<Main_RenderDepth_Mark>("[PerfOverlay] Main::Render -> RenderDepth", mainRender + Select<std::uintptr_t>(0x395, 0x395, 0x3B3));
		} else if (g_shaderHooks) {
			for (auto* f : Feature::All())
				if (f->UsesPrepass())
					f->Fail("world-pass hooks unavailable");
		}

		const auto hdr = REL::RelocationID(99023, 105674).address();
		CallSite<ImageSpace_HDRTonemap>("ImageSpace HDR tonemap", hdr + REL::Relocate(0x1EA, 0x178));
		if (REL::Module::IsSE())
			CallSite<ImageSpace_HDRTonemap>("ImageSpace HDR tonemap (SE 2nd)", hdr + 0x230);
	}
}
