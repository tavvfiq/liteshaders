// Grass Optimizations feature: settings, menu, engine hooks, per-frame update and the bucket draw (port of Bottled
// Shaders src/Features/GrassOptimizations.cpp, GPL-3.0). See GrassOptimizations.h for the overview and
// docs/GRASS_OPT_PORT.md for the hooks, deviations and tests.
#include "Features/GrassOptimizations.h"
#include "Features/TruePBR/BSLightingShaderMaterialPBR.h"
#include "Features/TruePBRGrass.h"

#include "D3D.h"
#include "Hook.h"
#include "Hooks.h"
#include "ShaderCache.h"
#include "ShaderCompiler.h"
#include "SharedData.h"

#include <imgui.h>

namespace
{
	GrassOptimizations& Self() { return Feature::Registrar<GrassOptimizations>::instance; }

	constexpr std::array<std::uint8_t, 13> kDrawLoopOriginal{ 0x45, 0x8B, 0xAE, 0x70, 0x01, 0x00, 0x00,  // mov r13d, [r14+170h]
		0x33, 0xFF,                                                                                       // xor edi, edi
		0x41, 0x0F, 0xB7, 0x86 };                                                                         // movzx eax, word [r14+...
	constexpr std::array<std::uint8_t, 5> kDrawLoopEpilogue{ 0x4C, 0x8B, 0x6C, 0x24, 0x48 };            // mov r13, [rsp+48h]
}

GrassOptimizations& GrassOptimizationsAPI::Get() { return Self(); }

ID3D11ComputeShader* GrassGlobals::CompileCS(const char* a_file)
{
	// no REVERSE_Z: under Reverse-Z the culling sees the forward convention on both sides (D3D::DepthSRV() is the
	// forward depth mirror, the SharedData PerFrame snapshot is standardized), so the forward compares stay right
	const ShaderCompiler::Defines defines;
	ComPtr<ID3D11ComputeShader> cs;
	const auto path = std::filesystem::path("Data") / "Shaders" / "GrassOptimizations" / a_file;
	if (auto code = ShaderCompiler::Compile({ path, "main", "cs_5_0", defines }))
		D3D::device->CreateComputeShader(code->GetBufferPointer(), code->GetBufferSize(), nullptr, &cs);
	if (!cs)
		logger::error("[GrassOptimizations] {} failed to compile", a_file);
	return cs.Detach();
}

// ---------------- settings ----------------
void GrassOptimizations::LoadSettings(const nlohmann::json& a_j)
{
	auto& s = settings;
	s.MinPixelSize = a_j.value("MinPixelSize", s.MinPixelSize);
	s.FullDetailPixelSize = a_j.value("FullDetailPixelSize", s.FullDetailPixelSize);
	s.MinDensity = a_j.value("MinDensity", s.MinDensity);
	s.MeshCostBias = a_j.value("MeshCostBias", s.MeshCostBias);
	s.CostBiasStartDistance = a_j.value("CostBiasStartDistance", s.CostBiasStartDistance);
	s.InvisibleFadeCull = a_j.value("InvisibleFadeCull", s.InvisibleFadeCull);
	s.RenderDistanceOverride = a_j.value("RenderDistanceOverride", s.RenderDistanceOverride);
	s.EdgeFadeStart = a_j.value("EdgeFadeStart", s.EdgeFadeStart);
	s.EnableOcclusionCulling = a_j.value("EnableOcclusionCulling", s.EnableOcclusionCulling);
	s.OcclusionBias = a_j.value("OcclusionBias", s.OcclusionBias);
	s.SimpleShadingPixelSize = a_j.value("SimpleShadingPixelSize", s.SimpleShadingPixelSize);
	s.CollisionDistance = a_j.value("CollisionDistance", s.CollisionDistance);
}

void GrassOptimizations::SaveSettings(nlohmann::json& a_j) const
{
	const auto& s = settings;
	a_j["MinPixelSize"] = s.MinPixelSize;
	a_j["FullDetailPixelSize"] = s.FullDetailPixelSize;
	a_j["MinDensity"] = s.MinDensity;
	a_j["MeshCostBias"] = s.MeshCostBias;
	a_j["CostBiasStartDistance"] = s.CostBiasStartDistance;
	a_j["InvisibleFadeCull"] = s.InvisibleFadeCull;
	a_j["RenderDistanceOverride"] = s.RenderDistanceOverride;
	a_j["EdgeFadeStart"] = s.EdgeFadeStart;
	a_j["EnableOcclusionCulling"] = s.EnableOcclusionCulling;
	a_j["OcclusionBias"] = s.OcclusionBias;
	a_j["SimpleShadingPixelSize"] = s.SimpleShadingPixelSize;
	a_j["CollisionDistance"] = s.CollisionDistance;
}

void GrassOptimizations::Sanitize()
{
	auto& s = settings;
	s.MinPixelSize = std::clamp(s.MinPixelSize, 0.0f, 64.0f);
	s.FullDetailPixelSize = std::clamp(s.FullDetailPixelSize, 1.0f, 256.0f);
	s.MinDensity = std::clamp(s.MinDensity, 0.0f, 1.0f);
	s.MeshCostBias = std::clamp(s.MeshCostBias, 0.0f, 1.0f);
	s.CostBiasStartDistance = std::clamp(s.CostBiasStartDistance, 0.0f, 100000.0f);
	s.InvisibleFadeCull = std::clamp(s.InvisibleFadeCull, 0.0f, 1.0f);
	s.RenderDistanceOverride = std::clamp(s.RenderDistanceOverride, 0.0f, 200000.0f);
	s.EdgeFadeStart = std::clamp(s.EdgeFadeStart, 0.0f, 1.0f);
	s.OcclusionBias = std::clamp(s.OcclusionBias, 0.0f, 0.1f);
	s.SimpleShadingPixelSize = std::clamp(s.SimpleShadingPixelSize, 0.0f, 64.0f);
	s.CollisionDistance = std::clamp(s.CollisionDistance, 0.0f, 8192.0f);
}

void GrassOptimizations::DrawSettings()
{
	auto& s = settings;
	if (!hooksInstalled)
		ImGui::TextWrapped("Hooks are not installed (the feature was off at startup, or the runtime is older than AE 1.7.99). Enable it and restart the game.");
	else
		ImGui::Text("Status: %s", frameActive ? "active" : (!ShaderCache::Enabled(RE::BSShader::Type::Grass) ? "inactive (Grass shaders not replaced)" : "inactive"));

	ImGui::SeparatorText("Culling");
	ImGui::Checkbox("Occlusion culling (Hi-Z)", &s.EnableOcclusionCulling);
	if (ImGui::IsItemHovered())
		ImGui::SetTooltip("Skips grass hidden behind rocks, buildings and hills. Turn off if grass flickers while moving.");
	ImGui::SliderFloat("Occlusion bias", &s.OcclusionBias, 0.0f, 0.05f, "%.4f");
	ImGui::SliderFloat("Render distance (0 = INI)", &s.RenderDistanceOverride, 0.0f, 100000.0f, "%.0f");
	ImGui::SliderFloat("Edge fade start", &s.EdgeFadeStart, 0.0f, 1.0f, "%.2f");
	ImGui::SliderFloat("Full-detail pixel size", &s.FullDetailPixelSize, 4.0f, 128.0f, "%.1f px");
	if (ImGui::IsItemHovered())
		ImGui::SetTooltip("Instances smaller than this on screen are thinned toward Minimum density over the grass distance.");
	ImGui::SliderFloat("Min pixel size", &s.MinPixelSize, 1.0f, 32.0f, "%.1f px");
	ImGui::SliderFloat("Minimum density", &s.MinDensity, 0.0f, 1.0f, "%.2f");
	ImGui::SliderFloat("Mesh cost bias", &s.MeshCostBias, 0.0f, 1.0f, "%.2f");
	ImGui::SliderFloat("Cost bias start distance", &s.CostBiasStartDistance, 0.0f, 20000.0f, "%.0f");
	ImGui::SliderFloat("Invisible fade cull", &s.InvisibleFadeCull, 0.0f, 0.5f, "%.2f");
	ImGui::SliderFloat("Simple shading below", &s.SimpleShadingPixelSize, 0.0f, 32.0f, "%.1f px");
	ImGui::SliderFloat("Collision distance", &s.CollisionDistance, 0.0f, 8192.0f, "%.0f");
	if (ImGui::IsItemHovered())
		ImGui::SetTooltip("Grass beyond this distance skips Grass Collision. 0 = no collision on optimized grass.");

	ImGui::SeparatorText("Stats");
	ImGui::Text("Buckets %u, captured instances %llu", stats.buckets, static_cast<unsigned long long>(stats.residentInstances));
	ImGui::Text("Last cull: %u visible buckets, %llu submitted, %llu drawn (%llu culled on the GPU)", stats.visibleBuckets,
		static_cast<unsigned long long>(stats.submitted), static_cast<unsigned long long>(stats.drawn),
		static_cast<unsigned long long>(stats.submitted > stats.drawn ? stats.submitted - stats.drawn : 0));
	ImGui::Text("Per frame: %u indirect draws replace %u engine group draws (%u engine draws left)", stats.indirectDraws, stats.nativeSkipped, stats.nativeDraws);
	Sanitize();
}

void GrassOptimizations::DrawOverlayStats()
{
	ImGui::Text("Grass: %s, %u indirect draws replace %u engine draws (%u left), %llu of %llu instances drawn", frameActive ? "active" : "inactive",
		stats.indirectDraws, stats.nativeSkipped, stats.nativeDraws, static_cast<unsigned long long>(stats.drawn), static_cast<unsigned long long>(stats.submitted));
	if (!stats.nativeDraws)
		return;
	// RE::RENDER_TARGETS_DEPTHSTENCIL order (SE/AE), shifted by one for kNONE
	static constexpr const char* kDepthNames[] = { "none", "MAIN", "MAIN_COPY", "SHADOWMAPS_ESRAM", "VOLUMETRIC_SHADOWMAPS_ESRAM", "SHADOWMAPS",
		"DECAL_OCCLUSION", "CUBEMAP_REFLECTIONS", "POST_ZPREPASS_COPY", "POST_WATER_COPY", "BOOK_TEXT", "PRECIPITATION_OCCLUSION_MAP", "FOCUS_NEO" };
	std::string where;
	for (std::size_t i = 0; i < stats.nativeByDepth.size(); ++i)
		if (stats.nativeByDepth[i])
			where += std::format(" {}={}", i < std::size(kDepthNames) ? kDepthNames[i] : "?", stats.nativeByDepth[i]);
	ImGui::Text("  engine draws left: no cull yet %u, vanilla technique %u, uncaptured %u | depth target:%s", stats.nativeNoCull, stats.nativeNotReplaced,
		stats.nativeUncaptured, where.c_str());
}

void GrassOptimizations::ShaderDefines(std::vector<std::pair<std::string, std::string>>& a_out) const
{
	// only with the hooks in: the optimized RunGrass VS needs the engine-path marker the draw hook binds
	if (hooksInstalled)
		a_out.emplace_back("GRASS_OPTIMIZATIONS", "");
}

// ---------------- hooks ----------------
struct GrassOptimizationsHooks
{
	struct BSMultiStreamInstanceTriShape_dtor
	{
		static void* thunk(RE::BSMultiStreamInstanceTriShape* a_this, std::uint32_t a_flags)
		{
			Self().bucketStore.StageRemoval(a_this);
			return func(a_this, a_flags);
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	// The engine parents every grass shape directly under one node, so culling visits each shape every pass.
	struct NiNode_OnVisible
	{
		static void thunk(RE::NiNode* This, RE::NiCullingProcess* process, std::int32_t alphaGroupIndex)
		{
			auto& self = Self();
			if (This != grassRoot.load(std::memory_order_relaxed) || !self.Active())
				return func(This, process, alphaGroupIndex);

			// Match vanilla gate
			if (std::bit_cast<std::uint32_t>(This->worldBound.radius) == 0 && !This->GetFlags().any(RE::NiAVObject::Flag::kAlwaysDraw))
				return;

			// Queue optimized buckets for the main view, or for any view after two frames without a main-view visit.
			const auto frame = GrassGlobals::Frame();
			const bool mainView = process->camera && process->camera == RE::Main::WorldRootCamera();
			if (mainView)
				mainViewVisitFrame.store(frame, std::memory_order_relaxed);

			const bool queueOptimized = mainView || frame - mainViewVisitFrame.load(std::memory_order_relaxed) > 2;

			const auto* snapshot = self.bucketStore.GetCullSnapshot();
			const auto cull = [&](RE::NiAVObject* child) {
				const auto* native = snapshot ? snapshot->Find(child) : nullptr;
				if (!native || !native->direct)
					child->Cull(process, alphaGroupIndex);
				else if (queueOptimized)
					process->AppendVirtual(*static_cast<RE::BSGeometry*>(child), alphaGroupIndex);
			};

			// Visit direct shapes before shapes in child nodes, matching the engine's flattened grass order.
			auto& rootChildren = This->GetChildren();
			const std::span children(rootChildren.begin(), rootChildren.free_idx());
			for (const auto& child : children) {
				if (child && !child->AsNode())
					cull(child.get());
			}

			for (const auto& child : children) {
				if (auto* childNode = child ? child->AsNode() : nullptr) {
					auto& nodeChildren = childNode->GetChildren();
					for (const auto& shape : std::span(nodeChildren.begin(), nodeChildren.free_idx())) {
						if (shape)
							cull(shape.get());
					}
				}
			}

			if (snapshot && queueOptimized) {
				for (const auto& proxy : snapshot->proxies)
					process->AppendVirtual(*proxy, alphaGroupIndex);
			}
		}
		static inline REL::Relocation<decltype(thunk)> func;
		static inline std::atomic<RE::NiNode*>  grassRoot{ nullptr };
		static inline std::atomic<std::uint32_t> mainViewVisitFrame{ 0 };
	};

	// Vanilla grass shapes are shared by every cell in a 12x12 block, so a cell unload removes its groups here.
	struct RemoveGroup
	{
		static void thunk(RE::BSMultiStreamInstanceTriShape* shape, std::uint32_t index)
		{
			Self().bucketStore.RemoveEngineGroup(shape, index, func.get());
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	struct AddGroup
	{
		static std::uint32_t thunk(RE::BSMultiStreamInstanceTriShape* shape, std::uint32_t count, std::uint16_t* instanceData, std::uint32_t instanceShorts, float boundPadding)
		{
			const auto index = func(shape, count, instanceData, instanceShorts, boundPadding);
			Self().bucketStore.CaptureEngineGroup(shape, index);
			return index;
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	struct AttachQueuedGroups
	{
		static void thunk()
		{
			const bool pending = pendingCapture.exchange(false, std::memory_order_acq_rel);
			func();

			// Keep work queued during attachment pending for the next batch as well.
			if (pending || pendingCapture.load(std::memory_order_acquire))
				Self().bucketStore.CaptureQueuedGroups();
		}
		static inline REL::Relocation<decltype(thunk)> func;
		static inline std::atomic<bool>               pendingCapture{ false };
	};

	struct DoneAddingInstances
	{
		static void thunk(RE::BSMultiStreamInstanceTriShape* shape, RE::BSTArray<std::uint32_t>& groupIndices)
		{
			AttachQueuedGroups::pendingCapture.store(true, std::memory_order_release);
			func(shape, groupIndices);
			AttachQueuedGroups::pendingCapture.store(true, std::memory_order_release);
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	struct AddGroupGIDBuffer
	{
		static std::uint32_t thunk(RE::BSMultiStreamInstanceTriShape* a1, RE::BSMultiStreamInstanceTriShape::GroupHeader* a2, std::uint16_t* a3)
		{
			const auto index = func(a1, a2, a3);
			Self().bucketStore.CaptureEngineGroup(a1, index);
			return index;
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	struct AddQueuedGroupGIDBuffer
	{
		static void thunk(RE::BSMultiStreamInstanceTriShape* shape, RE::BSMultiStreamInstanceTriShape::GroupHeader* header, std::uint16_t* instanceData, RE::BSTArray<std::uint32_t>& groupIndices)
		{
			AttachQueuedGroups::pendingCapture.store(true, std::memory_order_release);
			func(shape, header, instanceData, groupIndices);
			AttachQueuedGroups::pendingCapture.store(true, std::memory_order_release);
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	struct AddQueuedGroupGIDFile
	{
		static void thunk(RE::BSMultiStreamInstanceTriShape* shape, RE::BSStream* stream, RE::BSTArray<std::uint32_t>& groupIndices)
		{
			AttachQueuedGroups::pendingCapture.store(true, std::memory_order_release);
			func(shape, stream, groupIndices);
			AttachQueuedGroups::pendingCapture.store(true, std::memory_order_release);
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	struct AddGroupGIDFile
	{
		static void thunk(RE::BSMultiStreamInstanceTriShape* a1, RE::BSStream* a2)
		{
			// The file loader does not return a group index, so identify the first changed slot.
			static thread_local std::vector<void*> groupsBefore;
			const auto& groups = a1->GetMultiStreamTrishapeRuntimeData().instanceGroups;
			groupsBefore.assign(groups.begin(), groups.end());

			func(a1, a2);

			std::uint32_t index = 0;
			while (index < groups.size() && (!groups[index] || (index < groupsBefore.size() && groups[index] == groupsBefore[index])))
				++index;

			if (index < groups.size())
				Self().bucketStore.CaptureEngineGroup(a1, index);
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	// Record each grass type's source .nif path alongside its shape.
	struct LoadGrassType
	{
		static RE::BSMultiStreamInstanceTriShape* thunk(RE::BGSGrassManager* grassManager, RE::GrassParam* a_param, std::uint32_t cellX, std::uint32_t cellY, std::uint64_t* typeKey, RE::BSFixedString* modelPath)
		{
			auto* shape = func(grassManager, a_param, cellX, cellY, typeKey, modelPath);
			if (shape && modelPath)
				Self().bucketStore.RegisterModel(shape, modelPath->c_str());
			return shape;
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	// Update from a main-view pass, so occlusion and fades see the main camera's PerFrame data.
	struct BSGrassShader_SetupGeometry
	{
		static void thunk(RE::BSShader* This, RE::BSRenderPass* a2, std::uint32_t flags)
		{
			auto& self = Self();
			if (!self.Active())
				return func(This, a2, flags);

			const auto frame = GrassGlobals::Frame();
			if (self.lastFrame != frame) {
				// first main-camera grass draw of the frame: the world pass, or the engine's earlier pass into the main
				// depth target (Bottled has no world-pass condition; the depth check keeps shadow / cubemap views out)
				const auto* cam = RE::Main::WorldRootCamera();
				const bool mainView = SharedData::inMainWorld.load(std::memory_order_relaxed) ||
				                      RE::BSGraphics::RendererShadowState::GetSingleton()->GetRuntimeData().depthStencil == RE::RENDER_TARGETS_DEPTHSTENCIL::kMAIN;
				if (!cam || (mainView && GrassOptimizations::IsMainCameraPerFrame(cam->world.translate))) {
					self.UpdateGrass(cam);
					self.lastFrame = frame;
				}
			}

			// Grass Optimizations' setup replaces the engine's for its buckets, and covered shapes draw nothing.
			if (self.SetupGrassPass(This, a2) == GrassOptimizations::GrassPassSetup::kNative)
				func(This, a2, flags);

			auto* shadowState = RE::BSGraphics::RendererShadowState::GetSingleton();
			shadowState->SetPSTextureAddressMode(0, RE::BSGraphics::TextureAddressMode::kClampSClampT);
			shadowState->SetPSTextureFilterMode(0, RE::BSGraphics::TextureFilterMode::kAnisotropic);
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	// While active, material setup moves into SetupGrassPass (native passes) or SetupOptimizedPass (buckets).
	struct BSGrassShader_SetupMaterial
	{
		static void thunk(RE::BSShader* This, const RE::BSLightingShaderMaterialBase* material)
		{
			if (!Self().Active())
				func(This, material);
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	// Replaces the engine's per-group draw loop (patched in only while active, see SyncDrawPatch).
	struct DrawInstanceTriShape
	{
		static void thunk(RE::BSRenderPass*, RE::BSMultiStreamInstanceTriShape* geometry)
		{
			auto& self = Self();
			if (auto* bucket = self.bucketStore.FindBucket(geometry)) {
				// a bucket draw needs the replica VS (GRASS_OPTIMIZATIONS); vanilla fallback while compiling draws nothing
				if (Hooks::ReplacedTechnique() && self.HasCurrentCull() && bucket->optimizedReady && bucket->sliceTableCount)
					self.DrawBucket(*bucket);
			} else {
				self.DrawVanilla(geometry);
			}
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};
};

void GrassOptimizations::InstallHooks()
{
	if (!enabled) {
		logger::info("[{}] disabled at startup: hooks not installed (enable it and restart to use it)", Id());
		return;
	}
	if (!REL::Module::IsAE() || !REL::Module::IsAtLeast(SKSE::RUNTIME_SSE_1_7_99))
		throw std::runtime_error("needs AE 1.7.99+ (LiteShaders replaces grass shaders only there)");

	using H = GrassOptimizationsHooks;
	// Sites: Bottled GrassOptimizations::Hooks::Install, AE 1.7.99+ offsets; all checked offline against SkyrimSE
	// 1.7.104 + the address library (docs/GRASS_OPT_PORT.md). Everything is verified before anything is written.
	const std::uintptr_t queuedBuffer = REL::ID(15373).address() + 0x768;
	const std::uintptr_t queuedFile = REL::ID(15374).address() + 0x384;
	const std::uintptr_t addBuffer = REL::ID(15373).address() + 0x76F;
	const std::uintptr_t addFile = REL::ID(15374).address() + 0x38B;
	const std::array<std::uintptr_t, 3> loadType{ REL::ID(15372).address() + 0x305, REL::ID(15373).address() + 0x590, REL::ID(15374).address() + 0x25C };
	const std::uintptr_t drawFunc = REL::ID(107637).address();
	const std::uintptr_t drawSite = drawFunc + 0x648;
	const std::uintptr_t drawExit = drawFunc + 0x73A;

	for (const auto site : { queuedBuffer, queuedFile, addBuffer, addFile, loadType[0], loadType[1], loadType[2] })
		if (!hook::IsCall(site))
			throw std::runtime_error("a grass load call site is not the expected call (see log)");
	if (std::memcmp(reinterpret_cast<const void*>(drawSite), kDrawLoopOriginal.data(), kDrawLoopOriginal.size()) != 0 ||
		std::memcmp(reinterpret_cast<const void*>(drawExit), kDrawLoopEpilogue.data(), kDrawLoopEpilogue.size()) != 0) {
		logger::error("hook site {:#x} (base+{:#x}): grass draw loop bytes differ from SkyrimSE 1.7.104; ABORTED", drawSite, drawSite - REL::Module::get().base());
		throw std::runtime_error("the grass draw loop is not the expected code (see log)");
	}
	if (!hook::detour<H::AttachQueuedGroups>(REL::ID(76335).address()))
		throw std::runtime_error("AttachQueuedGroups detour failed (see log)");

	REL::Relocation<std::uintptr_t> shapeVtbl{ RE::VTABLE_BSMultiStreamInstanceTriShape[0] };
	H::BSMultiStreamInstanceTriShape_dtor::func = shapeVtbl.write_vfunc(0x0, H::BSMultiStreamInstanceTriShape_dtor::thunk);
	H::DoneAddingInstances::func = shapeVtbl.write_vfunc(0x3A, H::DoneAddingInstances::thunk);
	H::AddGroup::func = shapeVtbl.write_vfunc(0x3C, H::AddGroup::thunk);
	H::RemoveGroup::func = shapeVtbl.write_vfunc(0x3D, H::RemoveGroup::thunk);
	REL::Relocation<std::uintptr_t> nodeVtbl{ RE::VTABLE_NiNode[0] };
	H::NiNode_OnVisible::func = nodeVtbl.write_vfunc(0x34, H::NiNode_OnVisible::thunk);
	REL::Relocation<std::uintptr_t> grassVtbl{ RE::VTABLE_BSGrassShader[0] };
	H::BSGrassShader_SetupGeometry::func = grassVtbl.write_vfunc(0x6, H::BSGrassShader_SetupGeometry::thunk);
	H::BSGrassShader_SetupMaterial::func = grassVtbl.write_vfunc(0x4, H::BSGrassShader_SetupMaterial::thunk);

	hook::CallSite<H::AddQueuedGroupGIDBuffer>("grass AddQueuedGroup (GID buffer)", queuedBuffer);
	hook::CallSite<H::AddQueuedGroupGIDFile>("grass AddQueuedGroup (GID file)", queuedFile);
	hook::CallSite<H::AddGroupGIDBuffer>("grass AddGroup (GID buffer)", addBuffer);
	hook::CallSite<H::AddGroupGIDFile>("grass AddGroup (GID file)", addFile);
	for (const auto site : loadType)
		hook::CallSite<H::LoadGrassType>("grass LoadGrassType", site);

	// draw loop: build the patched bytes once (mov rdx, r14 / call thunk via the trampoline / jmp to the epilogue),
	// then put the original back; SyncDrawPatch swaps between the two at Present
	drawPatchSite = drawSite;
	std::memcpy(drawPatchOriginal.data(), reinterpret_cast<const void*>(drawSite), drawPatchOriginal.size());
	constexpr std::uint8_t movRdxR14[]{ 0x4C, 0x89, 0xF2 };
	REL::safe_write(drawSite, movRdxR14, sizeof(movRdxR14));
	// the bytes at +3 are mid-instruction now: write_call's own site check does not apply (verified above)
	H::DrawInstanceTriShape::func = SKSE::GetTrampoline().write_call<5>(drawSite + 3, H::DrawInstanceTriShape::thunk, true);
	std::array<std::uint8_t, 5> jmp{ 0xE9 };
	const auto rel = static_cast<std::int32_t>(static_cast<std::intptr_t>(drawExit) - static_cast<std::intptr_t>(drawSite + 13));
	std::memcpy(jmp.data() + 1, &rel, sizeof(rel));
	REL::safe_write(drawSite + 8, jmp.data(), jmp.size());
	std::memcpy(drawPatchBytes.data(), reinterpret_cast<const void*>(drawSite), drawPatchBytes.size());
	REL::safe_write(drawSite, drawPatchOriginal.data(), drawPatchOriginal.size());
	drawPatchApplied = false;

	hooksInstalled = true;
	logger::info("[{}] hooks installed: 8 call sites, 7 vfuncs, 1 detour, draw-loop patch at base+{:#x} (applied while active)", Id(), drawSite - REL::Module::get().base());
}

void GrassOptimizations::SyncDrawPatch(bool a_want)
{
	if (!drawPatchSite || a_want == drawPatchApplied)
		return;
	const auto& bytes = a_want ? drawPatchBytes : drawPatchOriginal;
	REL::safe_write(drawPatchSite, bytes.data(), bytes.size());
	drawPatchApplied = a_want;
	logger::info("[{}] grass draw-loop patch {}", Id(), a_want ? "applied (optimized)" : "reverted (vanilla)");
}

// ---------------- per frame (Present, render thread: no grass draw is executing) ----------------
void GrassOptimizations::FrameBoundary()
{
	GrassGlobals::frameCount.fetch_add(1, std::memory_order_relaxed);
	if (!hooksInstalled)
		return;

	// hot reload: the compute shaders recompile on next use
	if (ShaderCompiler::Generation() != compiledGeneration) {
		compiledGeneration = ShaderCompiler::Generation();
		cullCS = nullptr;
		cullCSFailed = false;
		hiZ.ClearShaderCache();
	}

	// Bottled Reset: apply completed lifecycle events and publish the next cull snapshot
	bucketStore.EndFrame();

	// a RunGrass permutation that failed to compile draws with the vanilla shader all session, and the patched loop
	// skips the per-group fade constant vanilla needs: keep the engine loop then
	const bool grassCompileFailed = ShaderCache::CompileFailures(RE::BSShader::Type::Grass) != 0;
	if (grassCompileFailed && !loggedCompileFailure) {
		loggedCompileFailure = true;
		logger::warn("[{}] a RunGrass permutation failed to compile; engine grass draw loop kept", Id());
	}
	const bool want = enabled && !failed && !grassCompileFailed && ctx1 && cullParamsCB && vanillaDrawCB && ShaderCache::Enabled(RE::BSShader::Type::Grass);
	SyncDrawPatch(want);
	frameActive = want && drawPatchApplied;

	UpdateStats(D3D::context);
}

// failed at runtime: the GRASS_OPTIMIZATIONS shaders are cleared with the cache, so the engine draw loop must be back
void GrassOptimizations::FailedFrameBoundary()
{
	SyncDrawPatch(false);
	frameActive = false;
}

void GrassOptimizations::UpdateStats(ID3D11DeviceContext* ctx)
{
	frameStats.buckets = 0;
	frameStats.residentInstances = 0;
	for (const auto& [key, bucket] : bucketStore.buckets) {
		if (bucket.residentInstances) {
			++frameStats.buckets;
			frameStats.residentInstances += bucket.totalInstances;
		}
	}
	// finished args readback (requested by UploadCullState): sum each record's instance count (second DWORD)
	if (statsPendingArgs && statsStaging) {
		D3D11_MAPPED_SUBRESOURCE mapped{};
		if (SUCCEEDED(ctx->Map(statsStaging.get(), 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &mapped))) {
			std::uint64_t drawn = 0;
			const auto* words = static_cast<const std::uint32_t*>(mapped.pData);
			for (std::uint32_t i = 0; i < statsPendingArgs; ++i)
				drawn += words[i * (kArgsStride / 4) + 1];
			ctx->Unmap(statsStaging.get(), 0);
			frameStats.drawn = drawn;
			frameStats.submitted = statsPendingSubmitted;
			statsPendingArgs = 0;
		}
	}
	const auto keep = frameStats;
	stats = frameStats;
	frameStats = {};
	frameStats.drawn = keep.drawn;
	frameStats.submitted = keep.submitted;
	frameStats.visibleBuckets = keep.visibleBuckets;
	++statsFrame;
}

// ---------------- grass update (first main-view grass setup of a frame) ----------------
RE::NiDirectionalLight* GrassOptimizations::GetSunLight()
{
	auto* sceneNode = GrassGlobals::ShaderState().shadowSceneNode[0];
	auto* sun = sceneNode ? sceneNode->GetRuntimeData().sunLight : nullptr;
	return sun ? skyrim_cast<RE::NiDirectionalLight*>(sun->light.get()) : nullptr;
}

void GrassOptimizations::UpdateGrass(const RE::NiCamera* cam)
{
	auto* ctx = D3D::context;
	auto& sm = GrassGlobals::ShaderState();

	const bool canCull = GetCullCS() && ctx1 && cullParamsCB && GetSunLight() && !sm.liteBrite;

	if (auto* grassManager = RE::BGSGrassManager::GetSingleton())
		GrassOptimizationsHooks::NiNode_OnVisible::grassRoot.store(grassManager->grassNode.get(), std::memory_order_relaxed);

	timeAccum += sm.timerValues[1];
	prevTimeBase = timeBase;
	timeBase = sm.timerValues[4] * 0.0016666667f * 6.2831802f;

	const auto iniFloat = [](const char* name, float fallback) {
		auto* setting = RE::GetINISetting(name);
		return setting ? setting->GetFloat() : fallback;
	};

	if (fadeInTimeRcp == 0.0f) {
		const float t = iniFloat("fGrassFadeInTime:Grass", 0.0f);
		fadeInTimeRcp = t > 0.0f ? 1.0f / t : 1e6f;
	}

	if (vanillaMaxDistance == 0.0f) {
		grassStartFadeDistance = iniFloat("fGrassStartFadeDistance:Grass", 6000.0f);
		vanillaMaxDistance = grassStartFadeDistance + iniFloat("fGrassFadeRange:Grass", 2000.0f);
	}

	maxGrassDistance = settings.RenderDistanceOverride > 0.0f ? settings.RenderDistanceOverride : vanillaMaxDistance;
	maxDistSq = maxGrassDistance * maxGrassDistance;

	// Start the fade one frame early, matching the engine and avoiding a gap when grass is replaced.
	bucketStore.BeginFrame({ false, false, false, timeAccum - sm.timerValues[1] });
	bucketStore.UploadPending(ctx);

	if (!canCull || !cam) {
		// Clear stale cull results before returning to engine draws.
		DisableOptimizedDraws();
		return;
	}

	CullGrass(cam);
}

// ---------------- per pass ----------------
GrassOptimizations::GrassPassSetup GrassOptimizations::SetupGrassPass(RE::BSShader* shader, RE::BSRenderPass* pass)
{
	// a vanilla shader bound (replica still compiling, depth-only pass): buckets draw nothing, natives draw as vanilla
	const bool replaced = Hooks::ReplacedTechnique();
	if (auto* bucket = bucketStore.FindBucket(pass->geometry)) {
		if (!replaced || !HasCurrentCull() || !bucket->optimizedReady || !bucket->sliceTableCount)
			return GrassPassSetup::kCovered;

		SetupOptimizedPass(*bucket);
		return GrassPassSetup::kOptimized;
	}

	if (replaced && HasCurrentCull() && pass->geometry->GetType().get() == RE::BSGeometry::Type::kMultiStreamInstanceTriShape) {
		const auto* snapshot = bucketStore.GetCullSnapshot();
		if (const auto* native = snapshot ? snapshot->Find(pass->geometry) : nullptr; native && bucketStore.IsShapeOptimized(*native, GrassGlobals::Frame()))
			return GrassPassSetup::kCovered;
	}

	// Native coverage owns its material setup because optimized passes bind their own material state.
	const auto* shaderProperty = pass->shaderProperty;
	TruePBRGrass::BucketBoundMaterial(false);
	if (shaderProperty && shaderProperty->material)
		GrassOptimizationsHooks::BSGrassShader_SetupMaterial::func(shader, static_cast<const RE::BSLightingShaderMaterialBase*>(shaderProperty->material));
	return GrassPassSetup::kNative;
}

void GrassOptimizations::SetupOptimizedPass(const GrassBucket& b)
{
	ID3D11Buffer* bucketCB = cullBucketCB->CB();
	UINT windowFirst = (b.cullSlot * kSlotBytes + kSlotMaterialOffset) / 16;
	UINT geometryNum = 32;

	ctx1->VSSetConstantBuffers1(2, 1, &bucketCB, &windowFirst, &geometryNum);
	ctx1->PSSetConstantBuffers1(2, 1, &bucketCB, &windowFirst, &geometryNum);
	// BSGrassShader_SetupGeometry sets this texture's address and filter modes once the hook chain returns.
	RE::BSGraphics::RendererShadowState::GetSingleton()->SetPSTexture(0, b.asset.diffuseTexture->rendererTexture);
	// True PBR grass: b4 flags, PBR textures and the bucket's material window at PS b1 (Bottled SetupOptimizedPass)
	TruePBRGrass::SetDrawFlags(b.asset.key.draw.sphereNormal, b.asset.key.draw.pbrMaterial,
		TruePBRGrass::IsSolidGrass(b.asset.key.draw.boundCenter[2], b.asset.key.draw.modelRadius));
	if (b.asset.key.draw.pbrMaterial) {
		TruePBRGrass::SetTextures(static_cast<const BSLightingShaderMaterialPBR*>(b.asset.material.get()));
		UINT materialNum = 16;
		ctx1->PSSetConstantBuffers1(1, 1, &bucketCB, &windowFirst, &materialNum);
	}
	TruePBRGrass::BucketBoundMaterial(b.asset.key.draw.pbrMaterial);
}

void GrassOptimizations::DrawBucket(GrassBucket& b)
{
	auto* ctx = D3D::context;
	const uint64_t descVal = b.asset.key.descVal;
	auto* meshVB = b.asset.vertexBuffer.get();
	auto* indexB = b.asset.indexBuffer.get();
	const UINT meshStride = VertexStrideFromDesc(descVal);
	if (!meshVB || !indexB || !meshStride)
		return;

	auto& shadowState = GrassGlobals::ShadowState();
	static REL::Relocation<void (*)(uint32_t)> SetDirtyStates{ REL::RelocationID(75580, 77386) };
	if (shadowState.topology != REX::W32::D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST) {
		shadowState.topology = REX::W32::D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST;
		shadowState.stateUpdateFlags.set(RE::BSGraphics::ShaderFlags::DIRTY_PRIMITIVE_TOPO);
	}

	if (shadowState.vertexDesc != descVal) {
		shadowState.vertexDesc = descVal;
		shadowState.stateUpdateFlags.set(RE::BSGraphics::ShaderFlags::DIRTY_VERTEX_DESC);
	}

	// Batch material texture bindings instead of letting SetDirtyStates bind each slot separately.
	constexpr uint32_t kMaterialTextureBits = 0x7F;
	const uint32_t materialTextures = shadowState.PSResourceModifiedBits & kMaterialTextureBits;
	shadowState.PSResourceModifiedBits &= ~kMaterialTextureBits;
	SetDirtyStates(0);
	if (materialTextures) {
		const uint32_t firstTexture = std::countr_zero(materialTextures);
		const uint32_t textureCount = std::bit_width(materialTextures) - firstTexture;
		ctx->PSSetShaderResources(firstTexture, textureCount, reinterpret_cast<ID3D11ShaderResourceView* const*>(&shadowState.PSTexture[firstTexture]));
	}

	// Bind complexity and canopy heights for all tiers; the vertex shader selects each record's tier.
	ID3D11Buffer* bucketCB = cullBucketCB->CB();
	UINT bucketFirst = b.cullSlot * (kSlotBytes / 16);
	UINT bucketNum = 16;
	ctx1->VSSetConstantBuffers1(kBucketSlot, 1, &bucketCB, &bucketFirst, &bucketNum);

	for (uint32_t tier = 0; tier < kTierCount; ++tier) {
		ID3D11Buffer* vertexBuffer = meshVB;
		ID3D11Buffer* indexBuffer = indexB;
		UINT stride = meshStride;

		if (tier) {
			const auto* lod = b.lodMeshes[tier - 1];
			if (!lod)
				continue;

			vertexBuffer = lod->vertexBuffer;
			indexBuffer = lod->indexBuffer;
			stride = lod->meshStride;

			if (shadowState.vertexDesc != lod->descVal) {
				shadowState.vertexDesc = lod->descVal;
				shadowState.stateUpdateFlags.set(RE::BSGraphics::ShaderFlags::DIRTY_VERTEX_DESC);
				SetDirtyStates(0);
			}
		}

		// A zero-stride instance stream satisfies the input layout while the shader reads cull records.
		ID3D11Buffer* vbs[2] = { vertexBuffer, vertexBuffer };
		const UINT strides[2] = { stride, 0 };
		const UINT offsets[2] = { 0, 0 };
		ID3D11ShaderResourceView* instanceViews[4] = { b.output->compactedSRVs[tier].get(), b.source.instances->srv.get(), b.groups->srv.get(), b.complexSRV };

		ctx->IASetIndexBuffer(indexBuffer, DXGI_FORMAT_R16_UINT, 0);
		ctx->IASetVertexBuffers(0, 2, vbs, strides, offsets);
		ctx->VSSetShaderResources(2, 4, instanceViews);

		ctx->DrawIndexedInstancedIndirect(bucketStore.arguments->resource.get(), (b.cullSlot * kTierCount + tier) * kArgsStride);
		++frameStats.indirectDraws;
	}
}

void GrassOptimizations::DrawVanilla(RE::BSMultiStreamInstanceTriShape* geometry)
{
	const auto* snapshot = bucketStore.GetCullSnapshot();
	const auto* native = snapshot ? snapshot->Find(geometry) : nullptr;
	// optimized coverage only counts while the replica VS (which also draws the buckets) is bound
	const bool current = native && HasCurrentCull() && Hooks::ReplacedTechnique();
	auto& groups = geometry->GetMultiStreamTrishapeRuntimeData().instanceGroups;
	if (current && bucketStore.IsShapeOptimized(*native, GrassGlobals::Frame())) {
		frameStats.nativeSkipped += groups.size();
		return;
	}

	// perf overlay: why this shape drew natively, and into which depth target (the pass)
	const auto& ss = RE::BSGraphics::RendererShadowState::GetSingleton()->GetRuntimeData();
	const std::size_t depthIndex = std::min<std::size_t>(static_cast<std::size_t>(static_cast<std::int32_t>(ss.depthStencil) + 1), frameStats.nativeByDepth.size() - 1);
	std::uint32_t& reason = !native ? frameStats.nativeUncaptured : !HasCurrentCull() ? frameStats.nativeNoCull : !Hooks::ReplacedTechnique() ? frameStats.nativeNotReplaced : frameStats.nativeDraws;

	const auto* shape = current && native->registration->registered.load(std::memory_order_acquire) ? native->registration.get() : nullptr;

	auto* ctx = D3D::context;
	const bool direct = native && native->direct;

	if (vanillaDrawCB) {
		ID3D11Buffer* marker = vanillaDrawCB->CB();
		ctx->VSSetConstantBuffers(kBucketSlot, 1, &marker);
	}

	static REL::Relocation<void (*)(RE::BSGraphics::Renderer*, RE::BSGraphics::TriShape*, uint32_t, uint32_t, uint32_t, RE::BSGraphics::VertexDesc, RE::BSGraphics::VertexBuffer*)> DrawInstancedTriShape{ REL::RelocationID(75479, 77265) };
	for (uint32_t i = 0; i < groups.size(); ++i) {
		auto* curInstanceGroup = groups[i];
		if (!curInstanceGroup || (!direct && !curInstanceGroup->isVisible))
			continue;

		if (shape && bucketStore.IsGroupOptimized(*shape, i)) {
			++frameStats.nativeSkipped;
			continue;
		}

		DrawInstancedTriShape(GrassGlobals::Renderer(), geometry->GetGeometryRuntimeData().rendererData, 0, geometry->GetTrishapeRuntimeData().triangleCount, curInstanceGroup->instanceCount, geometry->GetGeometryRuntimeData().vertexDesc, curInstanceGroup->vertexBuffer);
		++frameStats.nativeDraws;
		++frameStats.nativeByDepth[depthIndex];
		if (&reason != &frameStats.nativeDraws)
			++reason;
	}
}

static Feature::Registrar<GrassOptimizations> reg;
