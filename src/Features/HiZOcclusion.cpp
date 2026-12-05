// HiZOcclusion: Hi-Z occlusion culling of world objects (port of Bottled Shaders src/Features/HiZOcclusion.cpp and
// features/HiZ Occlusion/Shaders, GPL-3.0; see docs/HIZ_WATER_PORT.md). Saves CPU draw-call work in the open world:
// objects hidden behind terrain or buildings for several frames are not registered with the main view at all.
//
// Per frame:
//   cull traversal  BSShaderAccumulator::RegisterObject call (hooked): every reference-owned geometry of the main
//                   world view (render mode kNormal, world root camera, not a reflection, not attached to the player)
//                   is collected for testing; one carrying the "occluded" bit (NiAVObject flag bit 30, unused by the
//                   engine) is not registered (skipped before batching, so no draw, no shadow-scene work).
//   Prepass         Hi-Z pyramid (R32_FLOAT, full mip chain, farthest depth) from the z-prepass depth copy; one test
//                   thread per bounding sphere (HiZTestCS) against it; results copied to one of 3 staging buffers.
//   later Prepass   the newest finished staging buffer is read (1-3 frames latency, never stalls). An object is culled
//                   after `consecutiveOccludedThreshold` occluded results in a row; one visible result un-culls it.
// Popping guards (Bottled): the sphere grows by camera movement x motionMarginFrames, a camera cut (>1000 units or
// >30 deg in a frame) drops every culled flag, off-screen / near-plane / screen-edge objects are never culled, and the
// conservative bias lets an object sit that far (relative view depth) behind the occluder and still count as visible.
// Not ported: shadow-caster sweep culling (Bottled default off), debug overlay / Hi-Z viewer, GPU timers.
// Depends on Feature::Prepass (shader replacement on): without it nothing is collected and every flag is cleared.
#include "D3D.h"
#include "Feature.h"
#include "Features/ReverseZ.h"
#include "Hook.h"
#include "PostProcess.h"
#include "ShaderCompiler.h"
#include "SharedData.h"

#include <imgui.h>

namespace
{
	constexpr std::uint32_t kOccludedFlag = 1u << 30;
	constexpr std::uint32_t kMaxGeometry = 16384;
	constexpr std::uint32_t kSlots = 3;  // async readback ring
	constexpr float         kCameraCutDistance = 1000.0f;
	constexpr float         kCameraCutAngle = 30.0f;

	static_assert(sizeof(RE::NiAVObject::NiAVObjectFlags) == sizeof(std::uint32_t));

	// atomic: worker threads may touch other flag bits of the same object
	void SetOccludedFlag(RE::BSGeometry* a_geometry, bool a_occluded)
	{
		std::atomic_ref<std::uint32_t> bits(reinterpret_cast<std::uint32_t&>(a_geometry->GetFlags()));
		if (a_occluded)
			bits.fetch_or(kOccludedFlag, std::memory_order_relaxed);
		else
			bits.fetch_and(~kOccludedFlag, std::memory_order_relaxed);
	}

	bool OccludedFlag(RE::NiAVObject* a_object)
	{
		return (reinterpret_cast<const std::uint32_t&>(a_object->GetFlags()) & kOccludedFlag) != 0;
	}

	float AngleDeg(const RE::NiPoint3& a, const RE::NiPoint3& b)
	{
		return std::acos(std::clamp(a.Dot(b), -1.0f, 1.0f)) * 57.29578f;
	}

	bool MenuOpen(std::string_view a_name)
	{
		auto* ui = RE::UI::GetSingleton();
		return ui && ui->IsMenuOpen(a_name);
	}

	struct alignas(16) HiZCB
	{
		float settings[4];  // mip count, conservative bias, entry count, motion margin
	};

	struct Mip
	{
		ComPtr<ID3D11ShaderResourceView>  srv;
		ComPtr<ID3D11UnorderedAccessView> uav;
	};

	// (geometry kept alive while a result about it is pending or it is culled)
	using GeoRef = RE::NiPointer<RE::BSGeometry>;
}

class HiZOcclusionFeature final : public Feature
{
public:
	std::string_view Id() const override { return "HiZOcclusion"; }
	std::string_view DisplayName() const override { return "HiZ Occlusion Culling"; }

	// defaults = the user's tuned Bottled Shaders values (more conservative than Bottled's own 1 / 0.025 / 10)
	struct Settings
	{
		int   consecutiveOccludedThreshold = 30;  // occluded results in a row before culling
		float conservativeBias = 0.035f;          // relative view depth an object may be behind and still be visible
		float motionMarginFrames = 8.0f;          // sphere grows by this many frames of camera movement
	} settings;

	void LoadSettings(const nlohmann::json& a_j) override
	{
		auto& s = settings;
		s.consecutiveOccludedThreshold = a_j.value("consecutiveOccludedThreshold", s.consecutiveOccludedThreshold);
		s.conservativeBias = a_j.value("conservativeBias", s.conservativeBias);
		s.motionMarginFrames = a_j.value("motionMarginFrames", s.motionMarginFrames);
	}

	void SaveSettings(nlohmann::json& a_j) const override
	{
		a_j["consecutiveOccludedThreshold"] = settings.consecutiveOccludedThreshold;
		a_j["conservativeBias"] = settings.conservativeBias;
		a_j["motionMarginFrames"] = settings.motionMarginFrames;
	}

	void Sanitize() override
	{
		auto& s = settings;
		const Settings d{};
		s.consecutiveOccludedThreshold = std::clamp(s.consecutiveOccludedThreshold, 1, 100);
		s.conservativeBias = std::isfinite(s.conservativeBias) ? std::clamp(s.conservativeBias, 0.0f, 0.05f) : d.conservativeBias;
		s.motionMarginFrames = std::isfinite(s.motionMarginFrames) ? std::clamp(s.motionMarginFrames, 0.0f, 10.0f) : d.motionMarginFrames;
	}

	void DrawSettings() override
	{
		auto& s = settings;
		if (ImGui::Button("Reset to defaults"))
			s = Settings{};
		ImGui::TextWrapped("Skips drawing world objects hidden behind terrain or buildings (GPU depth pyramid test, "
						   "results 1-3 frames late). Saves CPU draw-call time outdoors. Needs 'Replace vanilla shaders'.");
		ImGui::Text("Status: %s", status);
		ImGui::Text("Tested %u, occluded %u, culled this frame %u", lastTested, static_cast<std::uint32_t>(occluded.size()), lastCulled);
		ImGui::SliderInt("Consecutive occluded frames", &s.consecutiveOccludedThreshold, 1, 100);
		if (ImGui::IsItemHovered())
			ImGui::SetTooltip("Higher = fewer wrongly hidden objects when turning, less saved.");
		ImGui::SliderFloat("Conservative bias", &s.conservativeBias, 0.0f, 0.05f, "%.3f");
		ImGui::SliderFloat("Motion margin (frames)", &s.motionMarginFrames, 0.0f, 10.0f, "%.1f");
		Sanitize();
	}

	void DrawOverlayStats() override
	{
		ImGui::Text("HiZ: %s, tested %u, culled %u this frame", status, lastTested, lastCulled);
	}

	bool UsesPrepass() const override { return true; }

	// ---- cull-traversal hook (BSShaderAccumulator::RegisterObject call, worker threads) ----
	struct RegisterObject
	{
		static std::uint64_t thunk(RE::BSShaderAccumulator* a_accum, RE::NiAVObject* a_object, std::uint64_t a_flags)
		{
			auto& f = Feature::Registrar<HiZOcclusionFeature>::instance;
			if (f.collecting.load(std::memory_order_relaxed) && f.enabled && !f.failed && a_accum && a_object &&
				a_accum->GetRuntimeData().renderMode == RE::BSShaderAccumulator::RENDER_MODE::kNormal &&
				a_accum->camera == RE::Main::WorldRootCamera() &&
				!(SharedData::permutation.ExtraShaderDescriptor & SharedData::kExtraInReflection)) {
				auto* geo = netimmerse_cast<RE::BSGeometry*>(a_object);
				auto* refr = geo && geo->worldBound.radius > 0.0f ? a_object->GetUserData() : nullptr;
				if (refr && !f.PlayerAttached(geo, refr)) {
					f.Collect(geo);
					if (OccludedFlag(geo)) {
						f.culledThisFrame.fetch_add(1, std::memory_order_relaxed);
						return 0;
					}
				}
			}
			return func(a_accum, a_object, a_flags);
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	// Bottled Hooks.cpp: the cull process' call into RegisterObject; verified as an E8 call to that function
	void InstallHooks() override
	{
		const auto site = REL::RelocationID(74809, 76558).address() + REL::Relocate(0x73, 0xD3);
		const auto target = REL::RelocationID(99923, 106567).address();
		if (!hook::IsCall(site))
			throw std::runtime_error("RegisterObject call site check failed");
		const auto dest = site + 5 + *reinterpret_cast<const std::int32_t*>(site + 1);
		if (dest != target) {
			const auto base = REL::Module::get().base();
			logger::error("hook site {:#x} (base+{:#x}): expected call to base+{:#x}, found base+{:#x}; ABORTED", site, site - base, target - base, dest - base);
			throw std::runtime_error("RegisterObject call site calls something else (another mod hooked it?)");
		}
		hook::CallSite<RegisterObject>("[HiZOcclusion] cull -> BSShaderAccumulator::RegisterObject", site);
		hooked = true;
	}

	void FrameBoundary() override
	{
		const bool ran = lastRunFrame == frame;
		++frame;
		if (enabled && hooked)
			PollShaders(wantedReverse);  // review LIGHT-1: compile from the main menu on (the variant Prepass last wanted)
		ClearThreadLists();  // raw pointers registered after this frame's Prepass may be freed before the next one
		lastCulled = culledThisFrame.exchange(0, std::memory_order_relaxed);

		grabbed = nullptr;
		if (auto* player = RE::PlayerCharacter::GetSingleton())
			if (auto ref = player->GetPlayerRuntimeData().grabData.grabbedObject.get())
				grabbed = ref.get();

		// no Prepass this frame (shader replacement off, no world pass, disabled), or a cell change: stop culling
		// and drop every flag, so nothing stays hidden while the pyramid is not being kept current
		if (!enabled || !ran || MenuOpen(RE::MainMenu::MENU_NAME) || MenuOpen(RE::LoadingMenu::MENU_NAME)) {
			collecting.store(false, std::memory_order_relaxed);
			if (!occluded.empty() || pendingSlots)
				ReleaseAll();
			if (!enabled)
				SetStatus("disabled");
		}
	}

	// failed (Prepass threw): stop collecting, drop held geometry references and bit-30 flags once
	void FailedFrameBoundary() override
	{
		collecting.store(false, std::memory_order_relaxed);
		ClearThreadLists();
		if (!occluded.empty() || pendingSlots)
			ReleaseAll();
	}

	void Prepass() override
	{
		if (!hooked)
			throw std::runtime_error("cull hook not installed");
		auto* depthSRV = d3d_cast<ID3D11ShaderResourceView>(
			RE::BSGraphics::Renderer::GetSingleton()->GetDepthStencilData().depthStencils[RE::RENDER_TARGETS_DEPTHSTENCIL::kPOST_ZPREPASS_COPY].depthSRV);
		if (!depthSRV)
			return SetStatus("idle: no z-prepass depth copy");
		// reversed depth only while Reverse-Z converted the targets (src/Features/ReverseZ.h); the engine PerFrame b12 then
		// holds the reversed main projection too. Not from the format (review LIGHT-4): Terrain Blending's R32F blended copy
		// is forward, only a converted engine target's own view is reversed.
		const bool wantReverse = ReverseZ::IsReversedView(depthSRV);
		wantedReverse = wantReverse;  // FrameBoundary polls the same key (one ready slot: two keys would cancel each other)
		switch (PollShaders(wantReverse)) {
		case PostProcess::AsyncComputeSet::State::kCompiling:
			return SetStatus("compiling");  // no culling meanwhile (FrameBoundary drops the flags)
		case PostProcess::AsyncComputeSet::State::kFailed:
			throw std::runtime_error("compute shaders failed to compile (see log)");
		default:
			break;
		}
		reverse = wantReverse;
		if (!EnsureResources(depthSRV))
			throw std::runtime_error(status);

		BuildPyramid(depthSRV);
		UpdateCameraMotion();
		ReadResults();
		Dispatch(Consolidate());

		lastRunFrame = frame;
		collecting.store(true, std::memory_order_relaxed);
		SetStatus(reverse ? "running (reverse-Z depth)" : "running");
	}

private:
	// ---- collection (thread-local lists, merged on the render thread in Prepass) ----
	void Collect(RE::BSGeometry* a_geo)
	{
		thread_local ThreadList* list = nullptr;
		if (!list) {
			list = new ThreadList();  // lives as long as the engine worker thread (never joined)
			std::lock_guard lock(listsLock);
			lists.push_back(list);
		}
		// review LIGHT-5: the render thread clears / drains this list in ClearThreadLists / Consolidate; uncontended
		// except at those two points per frame
		std::lock_guard guard(list->lock);
		list->items.push_back(a_geo);
	}

	void ClearThreadLists()
	{
		std::lock_guard lock(listsLock);
		for (auto* l : lists) {
			std::lock_guard guard(l->lock);
			l->items.clear();
		}
	}

	std::vector<GeoRef> Consolidate()
	{
		std::vector<GeoRef> out;
		std::unordered_set<RE::BSGeometry*> seen;
		std::lock_guard lock(listsLock);
		for (auto* l : lists) {
			std::lock_guard guard(l->lock);
			for (auto* g : l->items)
				if (out.size() < kMaxGeometry && seen.insert(g).second)
					out.emplace_back(g);
			l->items.clear();
		}
		return out;
	}

	bool PlayerAttached(RE::BSGeometry* a_geo, RE::TESObjectREFR* a_refr) const
	{
		auto* player = RE::PlayerCharacter::GetSingleton();
		if (!player)
			return false;
		if (a_refr == player || (grabbed && a_refr == grabbed))
			return true;
		auto* third = player->Get3D(false);
		auto* first = player->Get3D(true);
		for (auto* node = a_geo->parent; node; node = node->parent)
			if (node == third || node == first)
				return true;
		return false;
	}

	// ---- compute shaders, compiled on the pool (review LIGHT-1); the variant: generation + reversed depth ----
	PostProcess::AsyncComputeSet::State PollShaders(bool a_reverse)
	{
		const std::uint64_t key = (static_cast<std::uint64_t>(ShaderCompiler::Generation()) << 1) | (a_reverse ? 1u : 0u);
		return compileSet.Poll(key, [a_reverse] {
			ShaderCompiler::Defines d;
			if (a_reverse)
				d.emplace_back("REVERSE_Z", "");
			return std::vector<ShaderCompiler::Request>{ { PostProcess::EffectPath("HiZOcclusion\\HiZBuildLevel0CS.hlsl"), "main", "cs_5_0", d },
				{ PostProcess::EffectPath("HiZOcclusion\\HiZDownsampleCS.hlsl"), "main", "cs_5_0", d },
				{ PostProcess::EffectPath("HiZOcclusion\\HiZTestCS.hlsl"), "main", "cs_5_0", d } };
		}, shaders);
	}

	// ---- GPU resources ----
	bool EnsureResources(ID3D11ShaderResourceView* a_depth)
	{
		ComPtr<ID3D11Resource> res;
		a_depth->GetResource(&res);
		ComPtr<ID3D11Texture2D> tex;
		if (FAILED(res.As(&tex))) {
			SetStatus("z-prepass depth copy is not a 2D texture");
			return false;
		}
		D3D11_TEXTURE2D_DESC desc{};
		tex->GetDesc(&desc);
		if (desc.Width != width || desc.Height != height) {
			mips.clear();
			pyramid = nullptr;
			std::uint32_t count = 1;
			for (auto w = desc.Width, h = desc.Height; w > 1 || h > 1; w = std::max(1u, w >> 1), h = std::max(1u, h >> 1))
				++count;
			const D3D11_TEXTURE2D_DESC td{ desc.Width, desc.Height, count, 1, DXGI_FORMAT_R32_FLOAT, { 1, 0 }, D3D11_USAGE_DEFAULT,
				D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS, 0, 0 };
			if (FAILED(D3D::device->CreateTexture2D(&td, nullptr, &pyramid)) || FAILED(D3D::device->CreateShaderResourceView(pyramid.Get(), nullptr, &pyramidSRV)))
				throw std::runtime_error(std::format("Hi-Z pyramid {}x{} creation failed", desc.Width, desc.Height));
			mips.resize(count);
			for (std::uint32_t m = 0; m < count; ++m) {
				D3D11_SHADER_RESOURCE_VIEW_DESC s{ DXGI_FORMAT_R32_FLOAT, D3D11_SRV_DIMENSION_TEXTURE2D };
				s.Texture2D = { m, 1 };
				D3D11_UNORDERED_ACCESS_VIEW_DESC u{ DXGI_FORMAT_R32_FLOAT, D3D11_UAV_DIMENSION_TEXTURE2D };
				u.Texture2D.MipSlice = m;
				if (FAILED(D3D::device->CreateShaderResourceView(pyramid.Get(), &s, &mips[m].srv)) || FAILED(D3D::device->CreateUnorderedAccessView(pyramid.Get(), &u, &mips[m].uav)))
					throw std::runtime_error("Hi-Z pyramid mip views creation failed");
			}
			width = desc.Width;
			height = desc.Height;
			logger::info("[{}] pyramid {}x{}, {} mips", Id(), width, height, count);
		}

		if (!boundsBuffer) {
			D3D11_BUFFER_DESC bd{ kMaxGeometry * 16, D3D11_USAGE_DEFAULT, D3D11_BIND_SHADER_RESOURCE, 0, D3D11_RESOURCE_MISC_BUFFER_STRUCTURED, 16 };
			D3D11_SHADER_RESOURCE_VIEW_DESC bs{ DXGI_FORMAT_UNKNOWN, D3D11_SRV_DIMENSION_BUFFER };
			bs.Buffer.NumElements = kMaxGeometry;
			D3D11_BUFFER_DESC rd{ kMaxGeometry * 4, D3D11_USAGE_DEFAULT, D3D11_BIND_UNORDERED_ACCESS, 0, D3D11_RESOURCE_MISC_BUFFER_STRUCTURED, 4 };
			D3D11_UNORDERED_ACCESS_VIEW_DESC ru{ DXGI_FORMAT_UNKNOWN, D3D11_UAV_DIMENSION_BUFFER };
			ru.Buffer.NumElements = kMaxGeometry;
			D3D11_BUFFER_DESC sd2{ kMaxGeometry * 4, D3D11_USAGE_STAGING, 0, D3D11_CPU_ACCESS_READ, 0, 0 };
			const D3D11_QUERY_DESC qd{ D3D11_QUERY_EVENT, 0 };
			bool ok = SUCCEEDED(D3D::device->CreateBuffer(&bd, nullptr, &boundsBuffer)) &&
			          SUCCEEDED(D3D::device->CreateShaderResourceView(boundsBuffer.Get(), &bs, &boundsSRV)) &&
			          SUCCEEDED(D3D::device->CreateBuffer(&rd, nullptr, &resultsBuffer)) &&
			          SUCCEEDED(D3D::device->CreateUnorderedAccessView(resultsBuffer.Get(), &ru, &resultsUAV));
			for (auto& slot : slots)
				ok = ok && SUCCEEDED(D3D::device->CreateBuffer(&sd2, nullptr, &slot.staging)) && SUCCEEDED(D3D::device->CreateQuery(&qd, &slot.done));
			cbuffer.Create(D3D::device);
			if (!ok || !cbuffer.Get()) {
				boundsBuffer = nullptr;
				throw std::runtime_error("Hi-Z test buffers creation failed");
			}
		}
		return true;
	}

	// ---- pyramid: mip 0 = depth copy, then farthest-depth 2x2 reductions down to 1x1 ----
	void BuildPyramid(ID3D11ShaderResourceView* a_depth)
	{
		auto* c = D3D::context;
		ID3D11ShaderResourceView*  nullSRV = nullptr;
		ID3D11UnorderedAccessView* nullUAV = nullptr;
		ID3D11UnorderedAccessView* uav = mips[0].uav.Get();
		c->CSSetShaderResources(0, 1, &a_depth);
		c->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);
		c->CSSetShader(shaders[kLevel0].Get(), nullptr, 0);
		c->Dispatch((width + 15) / 16, (height + 15) / 16, 1);
		c->CSSetShader(shaders[kDownsample].Get(), nullptr, 0);
		for (std::size_t m = 0; m + 1 < mips.size(); ++m) {
			c->CSSetUnorderedAccessViews(0, 1, &nullUAV, nullptr);
			ID3D11ShaderResourceView* src = mips[m].srv.Get();
			uav = mips[m + 1].uav.Get();
			c->CSSetShaderResources(0, 1, &src);
			c->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);
			const UINT w = std::max(1u, width >> (m + 1)), h = std::max(1u, height >> (m + 1));
			c->Dispatch((w + 15) / 16, (h + 15) / 16, 1);
		}
		c->CSSetUnorderedAccessViews(0, 1, &nullUAV, nullptr);
		c->CSSetShaderResources(0, 1, &nullSRV);
	}

	void UpdateCameraMotion()
	{
		auto* camera = RE::Main::WorldRootCamera();
		if (!camera)
			return;
		const auto& r = camera->world.rotate;
		const RE::NiPoint3 forward{ r.entry[0][0], r.entry[1][0], r.entry[2][0] };
		const RE::NiPoint3 eye = RE::BSGraphics::RendererShadowState::GetSingleton()->GetRuntimeData().posAdjust.getEye();
		if (hasHistory) {
			const float moved = eye.GetDistance(lastEye);
			if (moved > kCameraCutDistance || AngleDeg(forward, lastForward) > kCameraCutAngle) {
				ReleaseAll();  // camera cut: last results describe another view
				motionMargin = 0.0f;
			} else {
				motionMargin = moved * settings.motionMarginFrames;
			}
		}
		lastForward = forward;
		lastEye = eye;
		hasHistory = true;
	}

	// ---- readback: newest finished slot only, never waits on the GPU ----
	void ReadResults()
	{
		auto* c = D3D::context;
		int newest = -1;
		while (pendingSlots) {
			auto& slot = slots[readIndex];
			BOOL done = FALSE;
			if (c->GetData(slot.done.Get(), &done, sizeof(done), D3D11_ASYNC_GETDATA_DONOTFLUSH) != S_OK || !done)
				break;
			if (newest >= 0)
				ReleaseSlot(newest);
			newest = static_cast<int>(readIndex);
			readIndex = (readIndex + 1) % kSlots;
		}
		if (newest < 0)
			return;
		D3D11_MAPPED_SUBRESOURCE mapped{};
		if (SUCCEEDED(c->Map(slots[newest].staging.Get(), 0, D3D11_MAP_READ, 0, &mapped))) {
			Process(static_cast<const std::uint32_t*>(mapped.pData), slots[newest].geometry);
			c->Unmap(slots[newest].staging.Get(), 0);
		}
		ReleaseSlot(newest);
	}

	void Process(const std::uint32_t* a_results, const std::vector<GeoRef>& a_geometry)
	{
		std::unordered_map<RE::BSGeometry*, GeoRef>        nextOccluded;
		std::unordered_map<RE::BSGeometry*, std::uint32_t> nextCounts;
		for (std::size_t i = 0; i < a_geometry.size(); ++i) {
			auto* g = a_geometry[i].get();
			const std::uint32_t r = a_results[i];
			if (r == 0 || (r > 2 && r < 0xFFFFFFFD)) {  // unprocessed: keep the previous state
				if (auto it = occluded.find(g); it != occluded.end())
					nextOccluded.emplace(g, it->second);
				if (auto it = counts.find(g); it != counts.end())
					nextCounts.emplace(g, it->second);
				continue;
			}
			if (r != 2)  // visible, undecidable, invalid, outside the view: never culled
				continue;
			const auto it = counts.find(g);
			const std::uint32_t n = it != counts.end() ? it->second + 1 : 1;
			nextCounts[g] = n;
			if (n >= static_cast<std::uint32_t>(settings.consecutiveOccludedThreshold))
				nextOccluded.emplace(g, a_geometry[i]);
		}
		for (auto& [g, ref] : occluded)
			if (!nextOccluded.contains(g))
				SetOccludedFlag(g, false);
		for (auto& [g, ref] : nextOccluded)
			SetOccludedFlag(g, true);
		occluded = std::move(nextOccluded);
		counts = std::move(nextCounts);
		lastTested = static_cast<std::uint32_t>(a_geometry.size());
	}

	// ---- test dispatch + copy into the next staging slot ----
	void Dispatch(std::vector<GeoRef> a_geometry)
	{
		if (a_geometry.empty())
			return;
		std::vector<std::array<float, 4>> bounds;
		bounds.reserve(a_geometry.size());
		for (auto& g : a_geometry) {
			const auto& b = g->worldBound;
			bounds.push_back({ b.center.x, b.center.y, b.center.z, b.radius });
		}
		const auto count = static_cast<UINT>(bounds.size());
		auto* c = D3D::context;
		const D3D11_BOX box{ 0, 0, 0, count * 16u, 1, 1 };
		c->UpdateSubresource(boundsBuffer.Get(), 0, &box, bounds.data(), 0, 0);
		cbuffer.Update(c, HiZCB{ { static_cast<float>(mips.size()), settings.conservativeBias, static_cast<float>(count), motionMargin } });

		static REL::Relocation<ID3D11Buffer**> perFrame{ REL::RelocationID(524768, 411384) };  // engine PerFrame (SharedData.cpp)
		ID3D11Buffer* cbs[1] = { cbuffer.Get() };
		ID3D11Buffer* frameCB = *perFrame.get();
		ID3D11ShaderResourceView*  srvs[2] = { pyramidSRV.Get(), boundsSRV.Get() };
		ID3D11UnorderedAccessView* uav = resultsUAV.Get();
		c->CSSetConstantBuffers(0, 1, cbs);
		c->CSSetConstantBuffers(12, 1, &frameCB);
		c->CSSetShaderResources(0, 2, srvs);
		c->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);
		c->CSSetShader(shaders[kTest].Get(), nullptr, 0);
		c->Dispatch((count + 255) / 256, 1, 1);

		ID3D11ShaderResourceView*  nullSRVs[2]{};
		ID3D11UnorderedAccessView* nullUAV = nullptr;
		ID3D11Buffer*              nullCB = nullptr;
		c->CSSetShaderResources(0, 2, nullSRVs);
		c->CSSetUnorderedAccessViews(0, 1, &nullUAV, nullptr);
		c->CSSetConstantBuffers(0, 1, &nullCB);
		c->CSSetShader(nullptr, nullptr, 0);

		if (pendingSlots == kSlots) {  // GPU far behind: drop the oldest
			ReleaseSlot(readIndex);
			readIndex = (readIndex + 1) % kSlots;
		}
		auto& slot = slots[writeIndex];
		const D3D11_BOX copy{ 0, 0, 0, count * 4u, 1, 1 };
		c->CopySubresourceRegion(slot.staging.Get(), 0, 0, 0, 0, resultsBuffer.Get(), 0, &copy);
		c->End(slot.done.Get());
		slot.geometry = std::move(a_geometry);
		slot.pending = true;
		++pendingSlots;
		writeIndex = (writeIndex + 1) % kSlots;
	}

	void ReleaseSlot(std::uint32_t a_index)
	{
		auto& slot = slots[a_index];
		if (!slot.pending)
			return;
		slot.pending = false;
		slot.geometry.clear();
		--pendingSlots;
	}

	// un-cull everything and forget pending results (render thread)
	void ReleaseAll()
	{
		for (auto& [g, ref] : occluded)
			SetOccludedFlag(g, false);
		occluded.clear();
		counts.clear();
		for (std::uint32_t i = 0; i < kSlots; ++i)
			ReleaseSlot(i);
		readIndex = writeIndex;
	}

	void SetStatus(const char* a_status)
	{
		if (a_status != status)
			logger::debug("[{}] status: {}", Id(), a_status);
		status = a_status;
	}

	struct Slot
	{
		ComPtr<ID3D11Buffer> staging;
		ComPtr<ID3D11Query>  done;
		std::vector<GeoRef>  geometry;  // index i = result i
		bool                 pending = false;
	};

	// hook / thread state
	std::atomic<bool>                   collecting{ false };
	std::atomic<std::uint32_t>          culledThisFrame{ 0 };
	std::mutex                          listsLock;
	struct ThreadList
	{
		std::mutex                    lock;
		std::vector<RE::BSGeometry*> items;
	};
	std::vector<ThreadList*> lists;
	RE::TESObjectREFR*                  grabbed = nullptr;
	bool                                hooked = false;

	// render thread state
	std::unordered_map<RE::BSGeometry*, GeoRef>        occluded;
	std::unordered_map<RE::BSGeometry*, std::uint32_t> counts;
	std::array<Slot, kSlots>                           slots;
	std::uint32_t                                      readIndex = 0, writeIndex = 0, pendingSlots = 0;
	RE::NiPoint3                                       lastForward, lastEye;
	bool                                               hasHistory = false;
	float                                              motionMargin = 0.0f;
	std::uint32_t                                      frame = 0, lastRunFrame = ~0u;
	std::uint32_t                                      lastTested = 0, lastCulled = 0;
	const char*                                        status = "waiting for the first world frame";

	// GPU
	ComPtr<ID3D11Texture2D>                 pyramid;
	ComPtr<ID3D11ShaderResourceView>        pyramidSRV;
	std::vector<Mip>                        mips;
	UINT                                    width = 0, height = 0;
	bool                                    reverse = false;
	enum : std::size_t
	{
		kLevel0,
		kDownsample,
		kTest
	};
	PostProcess::AsyncComputeSet             compileSet;  // review LIGHT-1: compiled on the pool
	std::vector<ComPtr<ID3D11ComputeShader>> shaders;     // kLevel0, kDownsample, kTest (the set for `reverse` once ready)
	bool                                     wantedReverse = ReverseZ::Active();  // Prepass's last key (before it: the latch)
	ComPtr<ID3D11Buffer>                    boundsBuffer, resultsBuffer;
	ComPtr<ID3D11ShaderResourceView>        boundsSRV;
	ComPtr<ID3D11UnorderedAccessView>       resultsUAV;
	PostProcess::ConstantBuffer<HiZCB>      cbuffer;
};

static Feature::Registrar<HiZOcclusionFeature> reg;
