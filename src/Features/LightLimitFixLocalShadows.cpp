// Light Limit Fix local shadow cache (see LightLimitFixLocalShadows.h). A line-by-line port of Bottled Shaders'
// local light shadows; every function names its Bottled source as "B <file>:<lines>" (B = bottled-shaders,
// src/Features/LightLimitFix.cpp unless another file is named). Differences from Bottled, all plumbing:
//   - std containers instead of eastl / ankerl, LiteShaders' D3D / SharedData / ShaderCompiler helpers.
//   - 0.24.9: the copy runs at Bottled's point again (Main_RenderShadowMaps call-site hook, B src/Deferred.h:209). Until
//     0.24.8 it ran at the first opaque batch on the assumption that nothing changes in between; runtime (0.24.8 query)
//     showed no light passing the rendered / render-info checks there, so nothing was cached (local-shadow flicker). The
//     old point stays as the fallback when the call site does not verify.
//   - Hooks are verified before anything is written (address-library IDs resolve, targets lie in the game's code
//     segment) and a failed step leaves the cache disabled with the reason in the log; Bottled installs unchecked.
//   - Schedule only runs while LLF is active (LiteShaders' LLF can be switched off; Bottled's is a core feature).
#include "Features/LightLimitFixLocalShadows.h"

#include "D3D.h"
#include "Hook.h"
#include "PerfOverlay.h"
#include "PostProcess.h"
#include "ShaderCompiler.h"
#include "SharedData.h"

#include <DirectXMath.h>
#include <imgui.h>

#include <bit>
#include <cmath>

bool LLFActive();  // Features/LightLimitFix.cpp: LLF hooks in, enabled, Lighting replaced
// Features/GrassOptimizations/GrassBucketCulling.cpp (Bottled Util::ComputeFrustumPlanes, B src/Utils/Game.cpp:442-488)
void ComputeFrustumPlanes(RE::NiFrustumPlanes& out, const RE::NiFrustum& viewFrustum, const RE::NiTransform& transform, float edgePadding);

namespace
{
	// ---- B src/Features/LightLimitFix.h:111-165 ----
	constexpr std::uint32_t SHADOW_MASK_CHANNEL_COUNT = 4;
	constexpr std::uint32_t NO_SHADOW_MASK_INDEX = 255;
	constexpr std::uint32_t ENGINE_SHADOW_MAP_SLICES = 8;
	constexpr std::uint32_t MIN_LOCAL_SHADOW_SLOTS = 4;
	constexpr std::uint32_t MAX_LOCAL_SHADOW_SLOTS = 64;
	constexpr std::uint32_t LOCAL_SHADOW_ALLOC_RETRY_FRAMES = 600;
	constexpr std::uint32_t LOCAL_SHADOW_SWEEP_INTERVAL = 30;
	constexpr std::uint32_t LOCAL_SHADOW_EVICT_AGE = 120;
	constexpr std::uint32_t LOCAL_SHADOW_REJECT_MAX_FRAMES = 120;
	constexpr std::uint32_t LOCAL_SHADOW_CAMERA_HOLD_FRAMES = 60;
	constexpr std::uint32_t LOCAL_SHADOW_SCREEN_HOLD_FRAMES = 30;
	constexpr float         LOCAL_SHADOW_FADE_IN_FRAMES = 10.0f;
	constexpr std::uint32_t LOCAL_SHADOW_STATIC_STARVE_FRAMES = 60;
	constexpr float         LOCAL_SHADOW_AGE_URGENCY = 64.0f;
	constexpr float         LOCAL_SHADOW_ACTOR_SCORE = 1000.0f;
	constexpr std::uint32_t LOCAL_SHADOW_TYPE_SPOT = 0;
	constexpr std::uint32_t LOCAL_SHADOW_TYPE_HEMISPHERE = 1;
	constexpr std::uint32_t LOCAL_SHADOW_TYPE_OMNI = 2;
	constexpr float         LOCAL_SHADOW_ACTOR_EXTENT = 96.0f;
	constexpr float         LOCAL_SHADOW_ANIMATION_SPEED = 90.0f;
	constexpr float         LOCAL_SHADOW_MAX_SLACK = 24.0f;
	constexpr float         LOCAL_SHADOW_DEFAULT_POISSON_RADIUS = 4.0f;
	constexpr float         LOCAL_SHADOW_TELEPORT_DISTANCE = 128.0f;
	constexpr float         LOCAL_SHADOW_TELEPORT_RADIUS_FRACTION = 0.25f;
	constexpr std::array<std::uint32_t, 3> LOCAL_SHADOW_RESOLUTION_OPTIONS = { 512, 1024, 2048 };
	constexpr std::array<std::uint32_t, 3> LOCAL_SHADOW_SAMPLE_OPTIONS = { 1, 4, 8 };
	constexpr std::uint32_t LOCAL_SHADOW_MIN_RESOLUTION = 128;
	constexpr float         LOCAL_SHADOW_FILTER_SCALE_MIN = 0.25f;
	constexpr float         LOCAL_SHADOW_FILTER_SCALE_MAX = 2.0f;
	constexpr float         LOCAL_SHADOW_MAX_POISSON_RADIUS = 16.0f;
	constexpr float         LOCAL_SHADOW_DEPTH_BIAS = 0.00025f;
	constexpr float         LOCAL_SHADOW_DEFAULT_SPOT_FALLOFF = 2.0f;
	constexpr float         LOCAL_SHADOW_NEWCOMER_SCORE = 1000000.0f;
	constexpr float         LOCAL_SHADOW_MOVED_SCORE = 100000.0f;
	constexpr float         LOCAL_SHADOW_MOVE_THRESHOLD = 12.0f;
	constexpr float         LOCAL_SHADOW_MOVE_RADIUS_FRACTION = 0.02f;
	constexpr float         LOCAL_SHADOW_STATIC_IMPORTANCE_BASE = 0.25f;
	constexpr float         LOCAL_SHADOW_ACTOR_MAX_SPEED = 64.0f;
	constexpr float         LOCAL_SHADOW_ACTOR_REST_SPEED = 0.5f;
	constexpr float         LOCAL_SHADOW_ACTOR_PROXIMITY_DISTANCE = 512.0f;
	constexpr float         LOCAL_SHADOW_ACTOR_EDGE_WEIGHT = 0.25f;
	constexpr float         LOCAL_SHADOW_ACTOR_STALENESS_WEIGHT = 0.15f;
	constexpr float         LOCAL_SHADOW_ACTOR_STICKY_BONUS = 0.5f;
	constexpr float         LOCAL_SHADOW_INTERVAL_EMA_WEIGHT = 0.3f;
	constexpr float         LOCAL_SHADOW_INTERVAL_EMA_MAX = 60.0f;
	constexpr std::uint32_t LOCAL_SHADOW_REJECT_BASE_FRAMES = 15;
	constexpr std::uint32_t LOCAL_SHADOW_REJECT_MAX_STREAK = 4;
	constexpr float         LOCAL_SHADOW_MAX_FRAME_TIME = 0.1f;
	constexpr std::uint32_t LOCAL_SHADOW_LOG_INTERVAL_FRAMES = 600;
	constexpr std::uint32_t LOCAL_SHADOW_COPY_GROUP_SIZE = 8;  // must match numthreads in LocalShadowCopyCS.hlsl

	constexpr UINT kLocalShadowSlot = 102;  // LightLimitFix.hlsli LocalShadows t102, LocalShadowMaps t103

	// ---- B LightLimitFix.h:167-217: GPU layouts (LightLimitFix.hlsli LocalShadowData, LocalShadowCopyCS.hlsl CopyCB) ----
	struct alignas(16) LocalShadowData
	{
		DirectX::XMFLOAT4X4 ShadowProj;  // column_major in HLSL: the engine's row-major bytes unchanged, as Bottled
		float               Params[4];
		float               Params2[4];
		float               Origin[4];
	};
	static_assert(sizeof(LocalShadowData) == 112, "LightLimitFix.hlsli LocalShadowData");

	struct alignas(16) LocalShadowCopyCB
	{
		std::uint32_t SourceSlice, TargetSlice, Scale, TargetSize;
	};

	struct LocalShadowCaster
	{
		RE::BSShadowLight* light = nullptr;
		RE::NiLight*       niLight = nullptr;
		std::int32_t       slice = -1;
		std::uint32_t      lastSeenFrame = 0;
		std::uint32_t      lastEvaluatedFrame = 0;
		std::uint32_t      lastEligibleFrame = 0;
		std::uint32_t      lastRenderedFrame = 0;
		std::uint32_t      lastOnScreenFrame = 0;
		std::uint32_t      shadowReadyFrame = 0;  // first render into the current slice: starts the fade-in
		std::uint32_t      slotDeniedFrame = 0;   // rendered by the engine but no slice was free (not an engine rejection)
		std::uint32_t      rejectUntilFrame = 0;
		std::uint32_t      rejectStreak = 0;
		RE::NiPoint3       position{};
		RE::NiPoint3       renderedPosition{};
		RE::NiMatrix3      rotation{};
		RE::NiMatrix3      renderedRotation{};
		float              radius = 0.0f;
		float              importance = 0.0f;
		float              score = -1.0f;
		float              actorImportance = 0.0f;
		float              actorSpeed = 0.0f;
		float              intervalEma = 1.0f;
		bool               hidden = false;
		bool               dynamic = false;
		DirectX::XMFLOAT4X4 shadowProj{};
		std::array<float, 4> shadowParams{};
		std::array<float, 4> shadowParams2{};
	};

	struct LocalShadowActor
	{
		RE::NiPoint3 position;
		float        speed = 0.0f;
	};

	// B :1321-1328
	struct LocalShadowRenderInfo
	{
		std::uint32_t       engineSlice = UINT32_MAX;
		std::uint32_t       maskIndex = NO_SHADOW_MASK_INDEX;
		std::int32_t        renderTarget = -1;
		float               biasScale = 0.0f;
		DirectX::XMFLOAT4X4 lightTransform{};
	};

	// ---- state (B LightLimitFix.h:369-409) ----
	std::vector<LocalShadowCaster>                          casters;
	std::unordered_map<RE::BSShadowLight*, std::uint32_t>   casterLookup;
	std::vector<RE::BSShadowLight*>                         allowed;
	std::vector<RE::BSShadowLight*>                         sliceOwner;
	std::vector<LocalShadowActor>                           actors;
	std::unordered_map<RE::FormID, RE::NiPoint3>            actorHistory, actorHistoryNext;
	bool                                                    selecting = false;
	bool                                                    hooksInstalled = false;
	bool                                                    firstPersonPass = false;
	// DebugQuery "llf": last copy's active shadow lights / not rendered (or sun) / no caster or done / no render info / not kSHADOWMAPS
	std::array<std::uint32_t, 5>                            copySkips{};
	std::uint32_t                                           frame = 0;  // B localShadowFrame (advanced by Schedule)
	std::uint32_t                                           engineBudget = SHADOW_MASK_CHANNEL_COUNT - 1;
	RE::NiPoint3                                            cameraPosition{};

	ComPtr<ID3D11Texture2D>           cacheTex;
	ComPtr<ID3D11ShaderResourceView>  cacheSrv;
	ComPtr<ID3D11UnorderedAccessView> cacheUav;
	ComPtr<ID3D11Buffer>              dataBuf;
	ComPtr<ID3D11ShaderResourceView>  dataSrv;
	PostProcess::ConstantBuffer<LocalShadowCopyCB> copyCB;
	ComPtr<ID3D11ComputeShader>       copyCS;
	bool                              copyCSCompiled = false;
	std::uint32_t                     copyCSGeneration = ~0u;
	std::uint32_t                     cacheSlots = 0, requestedSlots = 0, cacheResolution = 0, engineResolution = 0;
	DXGI_FORMAT                       cacheFormat = DXGI_FORMAT_UNKNOWN;
	std::uint32_t                     engineMipLevels = 1, engineSlices = 0;
	bool                              directCopy = false;
	std::uint32_t                     allocFailedFrame = 0;
	std::uint32_t                     renderFrame = 0;  // B globals::state->frameCount (allocation retry only)
	RE::Setting*                      poissonRadiusScaleSetting = nullptr;
	bool                              poissonRadiusScaleLookedUp = false;
	std::uint32_t                     statTracked = 0, statCached = 0, statRendered = 0;

	// B :46-56: index of the largest option not above a_value (0 when all are above); options ascending
	template <std::size_t N>
	int FindOptionIndex(const std::array<std::uint32_t, N>& a_options, std::uint32_t a_value)
	{
		int index = 0;
		for (int i = 1; i < static_cast<int>(N); i++)
			if (a_value >= a_options[i])
				index = i;
		return index;
	}

	// B LightLimitFix.h:423-427
	std::uint64_t SlotBytes(std::uint32_t a_resolution, DXGI_FORMAT a_format)
	{
		return static_cast<std::uint64_t>(a_resolution) * a_resolution * (a_format == DXGI_FORMAT_R16_UNORM ? 2 : 4);
	}
	bool IsCasterOnScreen(const LocalShadowCaster& a_caster, std::uint32_t a_frame) { return a_frame - a_caster.lastOnScreenFrame <= LOCAL_SHADOW_SCREEN_HOLD_FRAMES; }
	float FadeIn(const LocalShadowCaster& a_caster, std::uint32_t a_frame)
	{
		return std::min(static_cast<float>(a_frame - a_caster.shadowReadyFrame + 1) / LOCAL_SHADOW_FADE_IN_FRAMES, 1.0f);
	}

	// B :1330-1335 (a cache format is always R16_UNORM or R32_FLOAT)
	DXGI_FORMAT TypelessCacheFormat(DXGI_FORMAT a_format) { return a_format == DXGI_FORMAT_R16_UNORM ? DXGI_FORMAT_R16_TYPELESS : DXGI_FORMAT_R32_TYPELESS; }

	// B :1337-1350
	bool ReadRenderInfo(RE::BSShadowLight* a_light, LocalShadowRenderInfo& a_info)
	{
		auto& runtimeData = a_light->GetRuntimeData();
		if (runtimeData.shadowmapDescriptors.empty())
			return false;
		auto& descriptor = runtimeData.shadowmapDescriptors[0];
		a_info.engineSlice = descriptor.shadowmapIndex;
		a_info.renderTarget = static_cast<std::int32_t>(descriptor.renderTarget);
		a_info.maskIndex = runtimeData.maskIndex;
		a_info.biasScale = runtimeData.shadowBiasScale;
		static_assert(sizeof(a_info.lightTransform) == sizeof(descriptor.lightTransform));
		std::memcpy(&a_info.lightTransform, &descriptor.lightTransform, sizeof(a_info.lightTransform));
		return true;
	}

	std::uint32_t ShadowMaskIndex(RE::BSShadowLight* a_light) { return a_light ? a_light->GetRuntimeData().maskIndex : NO_SHADOW_MASK_INDEX; }  // B :1353-1356

	// B :1386-1391
	LocalShadowCaster* FindCaster(RE::BSShadowLight* a_light)
	{
		if (auto it = casterLookup.find(a_light); it != casterLookup.end() && it->second < casters.size())
			return &casters[it->second];
		return nullptr;
	}

	// B :1393-1397: shadow maps the engine can render: every mask channel, minus one while the sun takes one
	std::uint32_t EngineLocalShadowBudget()
	{
		static const auto& sunShadowSkipped = *reinterpret_cast<const std::uint8_t*>(REL::RelocationID(528095, 415040).address());
		return sunShadowSkipped ? SHADOW_MASK_CHANNEL_COUNT : SHADOW_MASK_CHANNEL_COUNT - 1;
	}

	// B :1815-1818
	bool IsCasterInView(const LocalShadowCaster& a_caster, std::uint32_t a_frame)
	{
		return a_caster.lastEligibleFrame != 0 && a_frame - a_caster.lastEligibleFrame <= LOCAL_SHADOW_CAMERA_HOLD_FRAMES;
	}

	// B :1820-1827: taking a slice from this owner cannot remove a shadow that is on screen
	bool IsSliceReclaimable(const LocalShadowCaster* a_owner, std::uint32_t a_frame)
	{
		if (!a_owner || a_owner->lastRenderedFrame == 0 || !IsCasterOnScreen(*a_owner, a_frame))
			return true;
		if (a_frame - a_owner->lastRenderedFrame < LOCAL_SHADOW_EVICT_AGE)
			return false;
		return !IsCasterInView(*a_owner, a_frame) || a_owner->hidden || a_owner->radius <= 0.0f || a_frame < a_owner->rejectUntilFrame;
	}

	bool IsLocalShadowsEnabledImpl() { return LLFLocalShadows::settings.EnableLocalShadows && hooksInstalled; }
	bool IsCacheActiveImpl() { return IsLocalShadowsEnabledImpl() && cacheTex; }

	// ---- B :1399-1644 ScheduleLocalShadowCasters: picks which casters the engine may render this frame so the cache
	// covers every caster over time; runs before the engine selects its point / spot shadow lights ----
	void Schedule()
	{
		allowed.clear();
		selecting = false;

		if (!LLFActive())  // B: `if (!loaded) return;`
			return;
		if (!IsCacheActiveImpl())
			return;

		auto* shadowSceneNode = RE::BSShaderManager::State::GetSingleton().shadowSceneNode[0];
		if (!shadowSceneNode)
			return;

		frame++;
		const std::uint32_t f = frame;

		if (f == 1) {
			const auto eye = RE::BSGraphics::RendererShadowState::GetSingleton()->GetRuntimeData().posAdjust.getEye();  // B frameBufferCached CameraPosAdjust
			cameraPosition = { eye.x, eye.y, eye.z };
		}

		actors.clear();
		actorHistoryNext.clear();
		auto addActor = [&](RE::Actor* a_actor) {
			if (!a_actor || !a_actor->Get3D())
				return;
			const auto formID = a_actor->GetFormID();
			const auto position = a_actor->GetPosition();
			float speed = 0.0f;
			if (auto it = actorHistory.find(formID); it != actorHistory.end())
				speed = std::min(it->second.GetDistance(position), LOCAL_SHADOW_ACTOR_MAX_SPEED);
			actorHistoryNext.insert_or_assign(formID, position);
			if (a_actor->IsDead() && speed < LOCAL_SHADOW_ACTOR_REST_SPEED)
				return;
			actors.push_back({ position, speed });
		};
		addActor(RE::PlayerCharacter::GetSingleton());
		if (auto* processLists = RE::ProcessLists::GetSingleton()) {
			for (auto& handle : processLists->highActorHandles)
				if (auto actor = handle.get())
					addActor(actor.get());
		}
		std::swap(actorHistory, actorHistoryNext);

		const auto*         camera = RE::Main::WorldRootCamera();
		RE::NiFrustumPlanes viewFrustum{};
		if (camera)
			ComputeFrustumPlanes(viewFrustum, camera->GetRuntimeData2().viewFrustum, camera->world, 0.0f);
		const auto inFrustum = [&](const RE::NiPoint3& a_center, float a_radius) {  // B Util::IsSphereInFrustum (src/Utils/Game.cpp:490-495)
			return std::ranges::all_of(viewFrustum.cullingPlanes, [&](const RE::NiPlane& a_plane) { return a_plane.normal.Dot(a_center) - a_plane.constant >= -a_radius; });
		};

		for (auto& entry : shadowSceneNode->GetRuntimeData().activeShadowLights) {
			auto* light = entry.get();
			if (!light)
				continue;
			auto* niLight = light->light.get();
			if (!niLight)
				continue;

			LocalShadowCaster* caster = FindCaster(light);
			if (!caster) {
				casterLookup[light] = static_cast<std::uint32_t>(casters.size());
				caster = &casters.emplace_back();
				caster->light = light;
			}

			const float teleportDistance = std::max(LOCAL_SHADOW_TELEPORT_DISTANCE, niLight->GetLightRuntimeData().radius.x * LOCAL_SHADOW_TELEPORT_RADIUS_FRACTION);
			const bool  teleported = caster->lastRenderedFrame != 0 &&
			                        caster->renderedPosition.GetSquaredDistance(niLight->world.translate) > teleportDistance * teleportDistance;
			if (caster->niLight != niLight || teleported) {
				const std::int32_t slice = caster->slice;
				*caster = LocalShadowCaster{};
				caster->light = light;
				caster->slice = slice;
			}
			caster->niLight = niLight;

			caster->lastSeenFrame = f;
			caster->position = niLight->world.translate;
			caster->rotation = niLight->world.rotate;
			caster->radius = niLight->GetLightRuntimeData().radius.x;
			caster->hidden = niLight->GetFlags().any(RE::NiAVObject::Flag::kHidden);
			if (!camera || inFrustum(caster->position, caster->radius))
				caster->lastOnScreenFrame = f;

			caster->dynamic = false;
			caster->actorImportance = 0.0f;
			caster->actorSpeed = 0.0f;
			const float radiusSquared = std::max(caster->radius * caster->radius, 1.0f);
			const float actorRange = caster->radius + LOCAL_SHADOW_ACTOR_EXTENT;
			const float actorRangeSquared = actorRange * actorRange;
			for (const auto& actor : actors) {
				const float distanceSquared = actor.position.GetSquaredDistance(caster->position);
				if (distanceSquared >= actorRangeSquared)
					continue;
				caster->dynamic = true;
				caster->actorSpeed = std::max(caster->actorSpeed, actor.speed);
				const float falloff = std::clamp(1.0f - distanceSquared / radiusSquared, 0.0f, 1.0f);
				const float proximity = LOCAL_SHADOW_ACTOR_PROXIMITY_DISTANCE / std::max(actor.position.GetDistance(cameraPosition), LOCAL_SHADOW_ACTOR_PROXIMITY_DISTANCE);
				caster->actorImportance = std::max(caster->actorImportance, std::lerp(LOCAL_SHADOW_ACTOR_EDGE_WEIGHT, 1.0f, falloff) * proximity);
			}
		}

		for (std::size_t i = 0; i < casters.size();) {
			auto& caster = casters[i];
			if (caster.lastSeenFrame == f) {
				i++;
				continue;
			}
			if (caster.slice >= 0 && static_cast<std::size_t>(caster.slice) < sliceOwner.size())
				sliceOwner[caster.slice] = nullptr;
			casterLookup.erase(caster.light);
			if (i + 1 < casters.size()) {
				caster = std::move(casters.back());
				casterLookup[caster.light] = static_cast<std::uint32_t>(i);
			}
			casters.pop_back();
		}

		statTracked = static_cast<std::uint32_t>(casters.size());

		const bool  limitAdmission = !sliceOwner.empty();
		std::size_t admissionBudget = 0;
		bool        hasFreeSlice = false;
		for (auto* owner : sliceOwner) {
			auto* ownerCaster = owner ? FindCaster(owner) : nullptr;
			hasFreeSlice |= !ownerCaster;
			if (IsSliceReclaimable(ownerCaster, f))
				admissionBudget++;
		}

		auto byScore = [&](std::uint32_t a_lhs, std::uint32_t a_rhs) { return casters[a_lhs].score > casters[a_rhs].score; };

		static std::vector<std::uint32_t> order;
		static std::vector<std::uint32_t> newcomers;
		order.clear();
		newcomers.clear();
		bool needsSweep = false;
		for (std::uint32_t i = 0; i < casters.size(); i++) {
			auto& caster = casters[i];
			caster.score = -1.0f;
			caster.importance = caster.radius / std::max(caster.position.GetDistance(cameraPosition), caster.radius);
			if (caster.hidden || caster.radius <= 0.0f)
				continue;
			if (caster.lastEvaluatedFrame == 0 || f - caster.lastEvaluatedFrame > LOCAL_SHADOW_SWEEP_INTERVAL)
				needsSweep = true;
			if (!IsCasterInView(caster, f))
				continue;

			const bool everRendered = caster.slice >= 0 && caster.lastRenderedFrame != 0;
			const bool onScreen = IsCasterOnScreen(caster, f);
			// off-screen casters only pre-warm free slices; cached ones refresh once they are back on screen
			if (!onScreen && (everRendered || !hasFreeSlice))
				continue;
			const float staleness = everRendered ? static_cast<float>(f - caster.lastRenderedFrame) : 0.0f;
			const float importance = caster.importance;
			const float moveThreshold = std::max(LOCAL_SHADOW_MOVE_THRESHOLD, caster.radius * LOCAL_SHADOW_MOVE_RADIUS_FRACTION);
			float       axisDelta = 0.0f;
			for (std::uint32_t row = 0; row < 3; row++)
				for (std::uint32_t column = 0; column < 3; column++)
					axisDelta = std::max(axisDelta, std::abs(caster.rotation.entry[row][column] - caster.renderedRotation.entry[row][column]));
			const bool moved = everRendered &&
			                   (caster.position.GetSquaredDistance(caster.renderedPosition) > moveThreshold * moveThreshold ||
								   caster.radius * axisDelta > moveThreshold);

			if (f < caster.rejectUntilFrame && !(moved && caster.rejectStreak <= 1))
				continue;

			if (!everRendered) {
				caster.score = (onScreen ? LOCAL_SHADOW_NEWCOMER_SCORE : 0.0f) + importance;
				newcomers.push_back(i);
				continue;
			}
			if (moved) {
				caster.score = LOCAL_SHADOW_MOVED_SCORE + importance;
			} else if (caster.dynamic) {
				const float sticky = staleness <= 1.0f ? LOCAL_SHADOW_ACTOR_STICKY_BONUS : 0.0f;
				caster.score = LOCAL_SHADOW_ACTOR_SCORE + caster.actorImportance * (1.0f + LOCAL_SHADOW_ACTOR_STALENESS_WEIGHT * staleness + sticky);
			} else {
				const float urgency = LOCAL_SHADOW_AGE_URGENCY * staleness * (LOCAL_SHADOW_STATIC_IMPORTANCE_BASE + importance);
				caster.score = LOCAL_SHADOW_ACTOR_SCORE * urgency / (urgency + LOCAL_SHADOW_ACTOR_SCORE);
			}
			order.push_back(i);
		}

		if (limitAdmission && newcomers.size() > admissionBudget) {
			std::sort(newcomers.begin(), newcomers.end(), byScore);
			const bool staticOwner = std::any_of(sliceOwner.begin(), sliceOwner.end(), [&](RE::BSShadowLight* a_owner) {
				auto* ownerCaster = a_owner ? FindCaster(a_owner) : nullptr;
				return ownerCaster && !ownerCaster->dynamic;
			});
			auto preempt = std::find_if(newcomers.begin() + admissionBudget, newcomers.end(), [&](std::uint32_t a_index) {
				return casters[a_index].dynamic && IsCasterOnScreen(casters[a_index], f);
			});
			const bool canPreempt = staticOwner && preempt != newcomers.end();
			if (canPreempt)
				std::swap(newcomers[admissionBudget], *preempt);
			newcomers.resize(admissionBudget + (canPreempt ? 1 : 0));
		}
		order.insert(order.end(), newcomers.begin(), newcomers.end());

		engineBudget = std::min(EngineLocalShadowBudget(), std::clamp(LLFLocalShadows::settings.LocalShadowUpdatesPerFrame, 1u, SHADOW_MASK_CHANNEL_COUNT));
		std::size_t engineCapacity = engineBudget;
		// the engine stops evaluating lights once its budget fills, so a sweep leaves one channel free to reach every light
		if (needsSweep && order.size() >= engineCapacity && engineCapacity > 1)
			engineCapacity--;
		const std::size_t allowedCount = std::min<std::size_t>(order.size(), engineCapacity);
		std::partial_sort(order.begin(), order.begin() + allowedCount, order.end(), byScore);

		if (allowedCount > 1 && order.size() > allowedCount) {
			bool staticAllowed = false;
			for (std::size_t i = 0; i < allowedCount && !staticAllowed; i++)
				staticAllowed = casters[order[i]].score < LOCAL_SHADOW_ACTOR_SCORE;

			auto& lastAllowed = casters[order[allowedCount - 1]];
			if (!staticAllowed && lastAllowed.score < LOCAL_SHADOW_MOVED_SCORE) {
				std::size_t   best = order.size();
				std::uint32_t bestStaleness = LOCAL_SHADOW_STATIC_STARVE_FRAMES - 1;
				for (std::size_t i = allowedCount; i < order.size(); i++) {
					const auto& caster = casters[order[i]];
					if (caster.score >= LOCAL_SHADOW_ACTOR_SCORE || caster.lastRenderedFrame == 0)
						continue;
					const std::uint32_t staleness = f - caster.lastRenderedFrame;
					if (staleness > bestStaleness) {
						bestStaleness = staleness;
						best = i;
					}
				}
				if (best != order.size())
					std::swap(order[allowedCount - 1], order[best]);
			}
		}

		for (std::size_t i = 0; i < allowedCount; i++)
			allowed.push_back(casters[order[i]].light);

		selecting = true;
	}

	// B :1646-1673: records the engine's own range test for a caster and hides casters not scheduled this frame
	bool FilterCaster(RE::BSShadowLight* a_light, const RE::NiCamera* a_camera, bool a_result)
	{
		if (!selecting || !a_light)
			return a_result;

		if (a_light->lodDimmer == 0.0f)
			a_light->lodDimmer = 1.0f;

		if (a_camera)
			cameraPosition = a_camera->world.translate;

		auto* caster = FindCaster(a_light);
		if (!caster)
			return a_result;

		caster->lastEvaluatedFrame = frame;
		if (a_result)
			caster->lastEligibleFrame = frame;

		if (!a_result)
			return false;

		for (auto* light : allowed)
			if (light == a_light)
				return true;
		return false;
	}

	// B :2077-2087 (+ LiteShaders hot reload: recompiled when the shader generation changes)
	bool EnsureCopyShader()
	{
		if (copyCSGeneration != ShaderCompiler::Generation()) {
			copyCSGeneration = ShaderCompiler::Generation();
			copyCSCompiled = false;
		}
		if (!copyCSCompiled) {
			copyCSCompiled = true;
			copyCS.Reset();
			const auto path = std::filesystem::path("Data") / "Shaders" / "LightLimitFix" / "LocalShadowCopyCS.hlsl";
			if (auto code = ShaderCompiler::Compile({ path, "main", "cs_5_0", {} }))
				D3D::device->CreateComputeShader(code->GetBufferPointer(), code->GetBufferSize(), nullptr, &copyCS);
			if (!copyCS)
				logger::error("[LLF] LocalShadowCopyCS.hlsl failed to compile: a downsampled local shadow cache cannot be filled");
			if (!copyCB.Get())
				copyCB.Create(D3D::device);
		}
		return copyCS && copyCB.Get();
	}

	// B :1675-1693
	void ReleaseResources()
	{
		if (cacheTex || dataBuf)
			SharedData::SetLLFLocalShadowViews({});
		cacheTex.Reset();
		cacheSrv.Reset();
		cacheUav.Reset();
		dataBuf.Reset();
		dataSrv.Reset();
		cacheSlots = 0;
		requestedSlots = 0;
		cacheResolution = 0;
		engineResolution = 0;
		cacheFormat = DXGI_FORMAT_UNKNOWN;
		sliceOwner.clear();
		for (auto& caster : casters) {
			caster.slice = -1;
			caster.lastRenderedFrame = 0;
		}
	}

	// B :1695-1813: creates or recreates the cache texture and projection buffer for the settings and the engine map
	void EnsureResources(ID3D11Texture2D* a_engineShadowMaps)
	{
		const auto& s = LLFLocalShadows::settings;
		D3D11_TEXTURE2D_DESC engineDesc{};
		a_engineShadowMaps->GetDesc(&engineDesc);

		const std::uint32_t engineRes = std::max(engineDesc.Width, 1u);
		const std::uint32_t requestedResolution = s.LocalShadowResolution == 0 ? engineRes : std::max(s.LocalShadowResolution, LOCAL_SHADOW_MIN_RESOLUTION);
		std::uint32_t       cacheRes = std::min(requestedResolution, engineRes);
		// LocalShadowCopyCS tree-reduces, so the downsample ratio must be a power of two
		if (engineRes % cacheRes != 0 || !std::has_single_bit(engineRes / cacheRes))
			cacheRes = engineRes;
		const std::uint32_t wantSlots = std::clamp(s.LocalShadowSlots, MIN_LOCAL_SHADOW_SLOTS, MAX_LOCAL_SHADOW_SLOTS);

		auto* device = D3D::device;

		DXGI_FORMAT format = DXGI_FORMAT_R32_FLOAT;
		if (engineDesc.Format == DXGI_FORMAT_R16_TYPELESS || engineDesc.Format == DXGI_FORMAT_D16_UNORM || engineDesc.Format == DXGI_FORMAT_R16_UNORM) {
			UINT formatSupport = 0;
			if (SUCCEEDED(device->CheckFormatSupport(DXGI_FORMAT_R16_UNORM, &formatSupport)) && (formatSupport & D3D11_FORMAT_SUPPORT_TYPED_UNORDERED_ACCESS_VIEW))
				format = DXGI_FORMAT_R16_UNORM;
		}

		// a typed depth format (D16_UNORM, D32_FLOAT) cannot be copied into a colour format, only its typeless parent can
		directCopy = cacheRes == engineRes && engineDesc.Height == engineDesc.Width &&
		             (engineDesc.Format == format || engineDesc.Format == TypelessCacheFormat(format));
		engineMipLevels = std::max(engineDesc.MipLevels, 1u);
		engineSlices = engineDesc.ArraySize;

		// without LocalShadowCopyCS a downsampled cache can never be filled, so don't hold its memory
		if (!directCopy && !EnsureCopyShader()) {
			if (cacheTex)
				ReleaseResources();
			return;
		}

		const bool retryDue = !cacheTex && renderFrame - allocFailedFrame >= LOCAL_SHADOW_ALLOC_RETRY_FRAMES;
		if (!retryDue && wantSlots == requestedSlots && cacheRes == cacheResolution && engineRes == engineResolution && format == cacheFormat)
			return;

		ReleaseResources();

		std::uint32_t slots = wantSlots;

		D3D11_TEXTURE2D_DESC texDesc{};
		texDesc.Width = cacheRes;
		texDesc.Height = cacheRes;
		texDesc.MipLevels = 1;
		texDesc.Format = format;
		texDesc.SampleDesc.Count = 1;
		texDesc.Usage = D3D11_USAGE_DEFAULT;
		texDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;

		ComPtr<ID3D11Texture2D> texture;
		while (true) {
			texDesc.ArraySize = slots;
			texture.Reset();
			if (SUCCEEDED(device->CreateTexture2D(&texDesc, nullptr, &texture)) && texture)
				break;
			texture.Reset();
			if (slots <= MIN_LOCAL_SHADOW_SLOTS)
				break;
			slots = std::max(slots / 2, MIN_LOCAL_SHADOW_SLOTS);
		}

		requestedSlots = wantSlots;
		cacheResolution = cacheRes;
		engineResolution = engineRes;
		cacheFormat = format;

		if (!texture) {
			allocFailedFrame = renderFrame;
			logger::warn("[LLF] Local shadow cache: could not allocate {} slots at {}x{}; using the game's shadow masks instead", wantSlots, cacheRes, cacheRes);
			return;
		}

		D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc{};
		srvDesc.Format = format;
		srvDesc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2DARRAY;
		srvDesc.Texture2DArray.MostDetailedMip = 0;
		srvDesc.Texture2DArray.MipLevels = 1;
		srvDesc.Texture2DArray.FirstArraySlice = 0;
		srvDesc.Texture2DArray.ArraySize = slots;

		D3D11_UNORDERED_ACCESS_VIEW_DESC uavDesc{};
		uavDesc.Format = format;
		uavDesc.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2DARRAY;
		uavDesc.Texture2DArray.MipSlice = 0;
		uavDesc.Texture2DArray.FirstArraySlice = 0;
		uavDesc.Texture2DArray.ArraySize = slots;

		D3D11_BUFFER_DESC bufferDesc{};
		bufferDesc.Usage = D3D11_USAGE_DYNAMIC;
		bufferDesc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
		bufferDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
		bufferDesc.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
		bufferDesc.StructureByteStride = sizeof(LocalShadowData);
		bufferDesc.ByteWidth = slots * sizeof(LocalShadowData);

		D3D11_SHADER_RESOURCE_VIEW_DESC bufferSrvDesc{};
		bufferSrvDesc.Format = DXGI_FORMAT_UNKNOWN;
		bufferSrvDesc.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
		bufferSrvDesc.Buffer.FirstElement = 0;
		bufferSrvDesc.Buffer.NumElements = slots;

		// Bottled throws on a view / buffer failure (DX::ThrowIfFailed); here the cache just stays off (retried later)
		if (FAILED(device->CreateShaderResourceView(texture.Get(), &srvDesc, &cacheSrv)) || FAILED(device->CreateUnorderedAccessView(texture.Get(), &uavDesc, &cacheUav)) ||
			FAILED(device->CreateBuffer(&bufferDesc, nullptr, &dataBuf)) || FAILED(device->CreateShaderResourceView(dataBuf.Get(), &bufferSrvDesc, &dataSrv))) {
			cacheSrv.Reset();
			cacheUav.Reset();
			dataBuf.Reset();
			dataSrv.Reset();
			allocFailedFrame = renderFrame;
			logger::warn("[LLF] Local shadow cache: view / projection buffer creation failed; using the game's shadow masks instead");
			return;
		}
		cacheTex = texture;

		sliceOwner.assign(slots, nullptr);
		cacheSlots = slots;

		logger::info("[LLF] Local shadow cache: {} slots (requested {}) at {}x{} ({}, {} MB), engine shadow maps {}x{} (format {}, {} slices), {}", slots, wantSlots, cacheRes, cacheRes,
			format == DXGI_FORMAT_R16_UNORM ? "R16_UNORM" : "R32_FLOAT", (slots * SlotBytes(cacheRes, format)) >> 20, engineRes, engineRes, static_cast<std::uint32_t>(engineDesc.Format),
			engineDesc.ArraySize, directCopy ? "direct copy" : "compute copy");
	}

	// B :1829-1876: a free slice, or the least recently rendered reclaimable one; an actor-lit caster may take the least
	// important static caster's slice
	std::int32_t AcquireSlice(RE::BSShadowLight* a_light, std::uint32_t a_frame)
	{
		std::int32_t  evictSlice = -1;
		std::uint32_t evictFrame = UINT32_MAX;
		for (std::size_t slice = 0; slice < sliceOwner.size(); slice++) {
			auto* owner = sliceOwner[slice];
			auto* ownerCaster = owner ? FindCaster(owner) : nullptr;
			if (!ownerCaster) {
				sliceOwner[slice] = a_light;
				return static_cast<std::int32_t>(slice);
			}
			if (!IsSliceReclaimable(ownerCaster, a_frame))
				continue;
			if (ownerCaster->lastRenderedFrame < evictFrame) {
				evictFrame = ownerCaster->lastRenderedFrame;
				evictSlice = static_cast<std::int32_t>(slice);
			}
		}

		auto* acquirer = FindCaster(a_light);
		if (acquirer && !IsCasterOnScreen(*acquirer, a_frame))
			return -1;
		if (evictSlice < 0 && acquirer && acquirer->dynamic) {
			bool  victimInView = true;
			float victimImportance = std::numeric_limits<float>::max();
			for (std::size_t slice = 0; slice < sliceOwner.size(); slice++) {
				auto* ownerCaster = FindCaster(sliceOwner[slice]);
				if (!ownerCaster || ownerCaster->dynamic || ownerCaster->lastRenderedFrame == a_frame)
					continue;
				const bool inView = IsCasterInView(*ownerCaster, a_frame);
				if (evictSlice < 0 || (victimInView && !inView) || (inView == victimInView && ownerCaster->importance < victimImportance)) {
					evictSlice = static_cast<std::int32_t>(slice);
					victimInView = inView;
					victimImportance = ownerCaster->importance;
				}
			}
		}

		if (evictSlice < 0)
			return -1;

		if (auto* evicted = FindCaster(sliceOwner[evictSlice])) {
			evicted->slice = -1;
			evicted->lastRenderedFrame = 0;
		}
		sliceOwner[evictSlice] = a_light;
		return evictSlice;
	}

	// B :1878-2067: copies this frame's engine shadow map slices into the cache and uploads the projection data
	void CopyShadowMaps(const RE::NiPoint3& a_eye)
	{
		statRendered = 0;
		statCached = 0;

		auto* renderer = RE::BSGraphics::Renderer::GetSingleton();
		auto* shadowSceneNode = RE::BSShaderManager::State::GetSingleton().shadowSceneNode[0];
		if (!renderer || !shadowSceneNode)
			return;

		const auto& depthStencil = renderer->GetDepthStencilData().depthStencils[RE::RENDER_TARGETS_DEPTHSTENCIL::kSHADOWMAPS];
		auto*       engineTexture = d3d_cast<ID3D11Texture2D>(depthStencil.texture);
		auto*       engineSrv = d3d_cast<ID3D11ShaderResourceView>(depthStencil.depthSRV);
		if (!engineTexture || !engineSrv)
			return;

		EnsureResources(engineTexture);
		if (!cacheTex || !dataBuf || (!directCopy && (!copyCS || !copyCB.Get())))
			return;

		auto*               context = D3D::context;
		const std::uint32_t f = frame;
		auto&               runtimeData = shadowSceneNode->GetRuntimeData();
		auto*               sunLight = static_cast<RE::BSShadowLight*>(runtimeData.sunShadowDirLight);
		const std::uint32_t scale = std::max(engineResolution / cacheResolution, 1u);
		const std::uint32_t threadsPerTexel = std::min(scale, LOCAL_SHADOW_COPY_GROUP_SIZE);
		const std::uint32_t groups = (cacheResolution * threadsPerTexel + LOCAL_SHADOW_COPY_GROUP_SIZE - 1) / LOCAL_SHADOW_COPY_GROUP_SIZE;

		bool        computeBound = false;
		static bool loggedMapping = false;
		static std::uint32_t missingSliceLogFrame = 0, collisionLogFrame = 0;  // B Util::FrameThrottle(LOCAL_SHADOW_LOG_INTERVAL_FRAMES)

		const std::uint32_t engineSliceCount = std::min(ENGINE_SHADOW_MAP_SLICES, engineSlices);

		struct PendingCopy
		{
			RE::BSShadowLight*    light;
			LocalShadowCaster*    caster;
			LocalShadowRenderInfo info;
		};
		static std::vector<PendingCopy> pending;
		pending.clear();
		std::uint32_t sliceClaims[ENGINE_SHADOW_MAP_SLICES] = {};

		copySkips = {};
		for (auto& entry : runtimeData.activeShadowLights) {
			auto* light = entry.get();
			copySkips[0]++;
			if (!light || light == sunLight || !LLFLocalShadows::IsShadowMapRendered(shadowSceneNode, light)) {
				copySkips[1]++;
				continue;
			}

			auto* caster = FindCaster(light);
			if (!caster || caster->lastRenderedFrame == f) {
				copySkips[2]++;
				continue;
			}

			LocalShadowRenderInfo info{};
			if (!ReadRenderInfo(light, info)) {
				copySkips[3]++;
				continue;
			}

			if (info.renderTarget != static_cast<std::int32_t>(RE::RENDER_TARGETS_DEPTHSTENCIL::kSHADOWMAPS)) {
				copySkips[4]++;
				continue;
			}

			if (info.engineSlice >= engineSliceCount) {
				if (f - missingSliceLogFrame >= LOCAL_SHADOW_LOG_INTERVAL_FRAMES || missingSliceLogFrame == 0) {
					missingSliceLogFrame = f;
					logger::debug("[LLF] Shadow caster without a usable engine slice (shadowmapIndex {}, maskIndex {}, renderTarget {})", info.engineSlice, info.maskIndex, info.renderTarget);
				}
				continue;
			}
			if (!std::exchange(loggedMapping, true))
				logger::info("[LLF] Local shadow slice mapping: shadowmapIndex {}, maskIndex {}, renderTarget {}, parabolic {}, shadowMapCount {}", info.engineSlice, info.maskIndex,
					info.renderTarget, light->GetIsParabolicLight(), light->shadowMapCount);

			sliceClaims[info.engineSlice]++;
			pending.push_back({ light, caster, info });
		}

		for (auto& entry : pending) {
			auto*               light = entry.light;
			auto*               caster = entry.caster;
			const auto&         info = entry.info;
			const std::uint32_t engineSlice = info.engineSlice;

			if (sliceClaims[engineSlice] > 1) {
				if (f - collisionLogFrame >= LOCAL_SHADOW_LOG_INTERVAL_FRAMES || collisionLogFrame == 0) {
					collisionLogFrame = f;
					logger::debug("[LLF] Engine shadow slice {} claimed by {} casters this frame; skipping the copy", engineSlice, sliceClaims[engineSlice]);
				}
				continue;
			}

			if (caster->slice < 0) {
				caster->slice = AcquireSlice(light, f);
				if (caster->slice < 0) {
					caster->slotDeniedFrame = f;
					continue;
				}
			}
			if (directCopy) {
				context->CopySubresourceRegion(cacheTex.Get(), D3D11CalcSubresource(0, static_cast<UINT>(caster->slice), 1), 0, 0, 0, engineTexture,
					D3D11CalcSubresource(0, engineSlice, engineMipLevels), nullptr);
			} else {
				if (!computeBound) {
					ID3D11ShaderResourceView*  srv = engineSrv;
					ID3D11UnorderedAccessView* uav = cacheUav.Get();
					ID3D11Buffer*              buffer = copyCB.Get();
					context->CSSetShaderResources(0, 1, &srv);
					context->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);
					context->CSSetConstantBuffers(0, 1, &buffer);
					context->CSSetShader(copyCS.Get(), nullptr, 0);
					computeBound = true;
				}
				copyCB.Update(context, LocalShadowCopyCB{ engineSlice, static_cast<std::uint32_t>(caster->slice), scale, cacheResolution });
				context->Dispatch(groups, groups, 1);
			}

			caster->shadowProj = info.lightTransform;

			std::uint32_t type = LOCAL_SHADOW_TYPE_SPOT;
			float         spotFalloff = LOCAL_SHADOW_DEFAULT_SPOT_FALLOFF;
			if (light->GetIsParabolicLight()) {
				type = light->shadowMapCount == 2 ? LOCAL_SHADOW_TYPE_OMNI : LOCAL_SHADOW_TYPE_HEMISPHERE;
			} else if (light->GetIsFrustumLight()) {
				const float falloff = static_cast<RE::BSShadowFrustumLight*>(light)->GetShadowFrustumLightRuntimeData().falloff;
				if (std::isfinite(falloff) && falloff > 0.0f)
					spotFalloff = falloff;
			}

			const float biasTexelScale = static_cast<float>(scale);
			caster->shadowParams = { static_cast<float>(type), caster->radius, info.biasScale * LOCAL_SHADOW_DEPTH_BIAS * biasTexelScale, 1.0f };
			caster->shadowParams2 = { spotFalloff, 0.0f, 0.0f, 0.0f };
			if (caster->lastRenderedFrame != 0)
				caster->intervalEma += LOCAL_SHADOW_INTERVAL_EMA_WEIGHT * (std::min(static_cast<float>(f - caster->lastRenderedFrame), LOCAL_SHADOW_INTERVAL_EMA_MAX) - caster->intervalEma);
			else
				caster->shadowReadyFrame = f;
			caster->lastRenderedFrame = f;
			caster->renderedPosition = caster->position;
			caster->renderedRotation = caster->rotation;
			caster->rejectStreak = 0;
			statRendered++;
		}

		if (statRendered < engineBudget) {
			for (auto* light : allowed) {
				auto* caster = FindCaster(light);
				if (!caster || caster->lastRenderedFrame == f || caster->slotDeniedFrame == f)
					continue;
				caster->rejectStreak = std::min(caster->rejectStreak + 1, LOCAL_SHADOW_REJECT_MAX_STREAK);
				caster->rejectUntilFrame = f + std::min(LOCAL_SHADOW_REJECT_BASE_FRAMES << caster->rejectStreak, LOCAL_SHADOW_REJECT_MAX_FRAMES);
			}
		}

		if (computeBound) {
			ID3D11ShaderResourceView*  nullSrv = nullptr;
			ID3D11UnorderedAccessView* nullUav = nullptr;
			ID3D11Buffer*              nullBuffer = nullptr;
			context->CSSetShaderResources(0, 1, &nullSrv);
			context->CSSetUnorderedAccessViews(0, 1, &nullUav, nullptr);
			context->CSSetConstantBuffers(0, 1, &nullBuffer);
			context->CSSetShader(nullptr, nullptr, 0);
		}

		const float frameTime = std::clamp(RE::GetSecondsSinceLastFrame(), 0.0f, LOCAL_SHADOW_MAX_FRAME_TIME);  // B globals::game::deltaTime
		// unwritten slots are left undefined by WRITE_DISCARD; no light flagged LocalShadow points at them
		D3D11_MAPPED_SUBRESOURCE mapped{};
		if (FAILED(context->Map(dataBuf.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) {
			// B throws; here the cache is dropped (no light gets LocalShadow with stale projections) and remade next frame
			logger::warn("[LLF] Local shadow cache: projection upload failed; cache released");
			ReleaseResources();
			return;
		}
		auto* upload = static_cast<LocalShadowData*>(mapped.pData);
		for (auto& caster : casters) {
			if (caster.slice < 0 || caster.lastRenderedFrame == 0 || static_cast<std::uint32_t>(caster.slice) >= cacheSlots)
				continue;
			LocalShadowData data{};
			data.ShadowProj = caster.shadowProj;
			// rebase the projection onto this frame's eye: the shaders pass camera-relative positions (double: large worlds)
			for (int column = 0; column < 4; column++)
				data.ShadowProj.m[3][column] = static_cast<float>(static_cast<double>(a_eye.x) * caster.shadowProj.m[0][column] + static_cast<double>(a_eye.y) * caster.shadowProj.m[1][column] +
																  static_cast<double>(a_eye.z) * caster.shadowProj.m[2][column] + static_cast<double>(caster.shadowProj.m[3][column]));
			std::copy_n(caster.shadowParams.data(), 4, data.Params);
			if (static_cast<std::uint32_t>(caster.shadowParams[0]) != LOCAL_SHADOW_TYPE_SPOT)
				data.Params[3] = FadeIn(caster, f);
			std::copy_n(caster.shadowParams2.data(), 4, data.Params2);
			if (caster.dynamic) {
				const float expectedInterval = std::max(caster.intervalEma, static_cast<float>(f - caster.lastRenderedFrame) + 1.0f);
				data.Params2[1] = std::min((expectedInterval - 1.0f) * (caster.actorSpeed + LOCAL_SHADOW_ANIMATION_SPEED * frameTime), LOCAL_SHADOW_MAX_SLACK);
			}
			data.Origin[0] = a_eye.x;
			data.Origin[1] = a_eye.y;
			data.Origin[2] = a_eye.z;
			upload[caster.slice] = data;
			statCached++;
		}
		context->Unmap(dataBuf.Get(), 0);
	}

	// ---- hooks (B :2105-2131, B LightLimitFix.h:578-600) ----
	struct CalculateActiveShadowCasterLights  // detour of AccumulateShadowLights (skyrim_re engine/LIGHTS_SHADOWS_SKY.md:230)
	{
		static void thunk()
		{
			PerfOverlay::SetMark(PerfOverlay::Mark::kShadowLights);
			Schedule();
			func();
			selecting = false;
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	// B src/Deferred.h:209 + Deferred.cpp:878-884 (Main_RenderShadowMaps -> EarlyPrepasses): the copy runs right after the
	// engine rendered this frame's shadow maps. 0.24.8 runtime: at the first opaque batch (the 0.9-0.24 copy point) no
	// light passed the rendered / render-info checks any more, so nothing was ever cached and every rejected light
	// flashed its shadow for one frame on each retry (the local-shadow flicker).
	bool earlyCopyHooked = false;
	struct Main_RenderShadowMaps
	{
		static void thunk()
		{
			func();
			LLFLocalShadows::EarlyPrepass();
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	struct Main_RenderFirstPersonView
	{
		static void thunk(bool a1, bool a2)
		{
			firstPersonPass = IsCacheActiveImpl();
			func(a1, a2);
			firstPersonPass = false;
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	struct BSShadowParabolicLight_UpdateCamera
	{
		static bool thunk(RE::BSShadowLight* a_this, const RE::NiCamera* a_camera)
		{
			const bool result = func(a_this, a_camera);
			return FilterCaster(a_this, a_camera, result);
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	struct BSShadowFrustumLight_UpdateCamera
	{
		static bool thunk(RE::BSShadowLight* a_this, const RE::NiCamera* a_camera)
		{
			const bool result = func(a_this, a_camera);
			return FilterCaster(a_this, a_camera, result);
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};
}

namespace LLFLocalShadows
{
	// B :23-43 (the local-shadow keys of NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT)
	void Load(const nlohmann::json& a_j)
	{
		auto& s = settings;
		s.EnableLocalShadows = a_j.value("EnableLocalShadows", s.EnableLocalShadows);
		s.LocalShadowSlots = a_j.value("LocalShadowSlots", s.LocalShadowSlots);
		s.LocalShadowResolution = a_j.value("LocalShadowResolution", s.LocalShadowResolution);
		s.LocalShadowSamples = a_j.value("LocalShadowSamples", s.LocalShadowSamples);
		s.LocalShadowFilterScale = a_j.value("LocalShadowFilterScale", s.LocalShadowFilterScale);
		s.LocalShadowUpdatesPerFrame = a_j.value("LocalShadowUpdatesPerFrame", s.LocalShadowUpdatesPerFrame);
	}

	void Save(nlohmann::json& a_j)
	{
		const auto& s = settings;
		a_j["EnableLocalShadows"] = s.EnableLocalShadows;
		a_j["LocalShadowSlots"] = s.LocalShadowSlots;
		a_j["LocalShadowResolution"] = s.LocalShadowResolution;
		a_j["LocalShadowSamples"] = s.LocalShadowSamples;
		a_j["LocalShadowFilterScale"] = s.LocalShadowFilterScale;
		a_j["LocalShadowUpdatesPerFrame"] = s.LocalShadowUpdatesPerFrame;
	}

	// Bottled clamps where the values are used (EnsureLocalShadowResources, GetCommonBufferData, the sliders); the same
	// ranges here, once, so a hand-edited Settings.json cannot reach the GPU
	void Sanitize()
	{
		auto& s = settings;
		s.LocalShadowSlots = std::clamp(s.LocalShadowSlots, MIN_LOCAL_SHADOW_SLOTS, MAX_LOCAL_SHADOW_SLOTS);
		s.LocalShadowUpdatesPerFrame = std::clamp(s.LocalShadowUpdatesPerFrame, 1u, SHADOW_MASK_CHANNEL_COUNT);
		s.LocalShadowSamples = LOCAL_SHADOW_SAMPLE_OPTIONS[FindOptionIndex(LOCAL_SHADOW_SAMPLE_OPTIONS, s.LocalShadowSamples)];
		if (s.LocalShadowResolution != 0)
			s.LocalShadowResolution = LOCAL_SHADOW_RESOLUTION_OPTIONS[FindOptionIndex(LOCAL_SHADOW_RESOLUTION_OPTIONS, s.LocalShadowResolution)];
		s.LocalShadowFilterScale = std::isfinite(s.LocalShadowFilterScale) ? std::clamp(s.LocalShadowFilterScale, LOCAL_SHADOW_FILTER_SCALE_MIN, LOCAL_SHADOW_FILTER_SCALE_MAX) : 1.0f;
	}

	// B :59-109 DrawLocalShadowSettings (texts as Bottled's defaults)
	void DrawSettings()
	{
		auto& s = settings;
		ImGui::SeparatorText("Local Light Shadows");
		ImGui::Checkbox("(Experimental) Enable Local Light Shadows", &s.EnableLocalShadows);
		if (ImGui::IsItemHovered())
			ImGui::SetTooltip("Keeps a cache of the shadow maps the game renders for shadow-casting lights and rotates which lights the game renders each frame.\n"
							  "More than four lights can cast shadows at once for less than the vanilla rendering cost. Lights with characters inside their radius are refreshed first, nearest to the camera first.\n"
							  "Upstream (Community Shaders PR #2757) was not tested in game by its author.");
		if (s.EnableLocalShadows && !hooksInstalled)
			ImGui::TextColored(ImVec4(1.0f, 0.6f, 0.2f, 1.0f), "Requires restart to enable Local Light Shadows (or the hooks were refused, see the log).");
		if (!s.EnableLocalShadows)
			return;

		const std::uint64_t slotsMegabytes = (s.LocalShadowSlots * SlotBytes(cacheResolution, cacheFormat)) >> 20;
		const std::string   slotsFormat = cacheResolution ? std::format("%d ({} MB)", slotsMegabytes) : "%d";
		int slots = static_cast<int>(s.LocalShadowSlots);
		if (ImGui::SliderInt("Shadow Cache Slots", &slots, MIN_LOCAL_SHADOW_SLOTS, MAX_LOCAL_SHADOW_SLOTS, slotsFormat.c_str(), ImGuiSliderFlags_AlwaysClamp))
			s.LocalShadowSlots = static_cast<std::uint32_t>(slots);
		if (ImGui::IsItemHovered())
			ImGui::SetTooltip("Maximum number of lights that can hold a cached shadow map at the same time. Each slot costs video memory at the cache resolution.");

		int updates = static_cast<int>(s.LocalShadowUpdatesPerFrame);
		if (ImGui::SliderInt("Shadow Updates Per Frame", &updates, 1, static_cast<int>(SHADOW_MASK_CHANNEL_COUNT), "%d", ImGuiSliderFlags_AlwaysClamp))
			s.LocalShadowUpdatesPerFrame = static_cast<std::uint32_t>(updates);
		if (ImGui::IsItemHovered())
			ImGui::SetTooltip("Shadow maps the game renders each frame; the rest reuse their cached map.\nEach update redraws every object in the light's radius, so lower values are much faster in lit rooms but update moving shadows less often.\nWhile the sun casts shadows it takes one of the four, so at most 3 apply outdoors.");

		const char* resolutionOptions[] = { "Match Game", "512", "1024", "2048" };
		int resolutionIndex = s.LocalShadowResolution == 0 ? 0 : 1 + FindOptionIndex(LOCAL_SHADOW_RESOLUTION_OPTIONS, s.LocalShadowResolution);
		if (ImGui::Combo("Shadow Cache Resolution", &resolutionIndex, resolutionOptions, static_cast<int>(std::size(resolutionOptions))))
			s.LocalShadowResolution = resolutionIndex == 0 ? 0u : LOCAL_SHADOW_RESOLUTION_OPTIONS[resolutionIndex - 1];
		if (ImGui::IsItemHovered())
			ImGui::SetTooltip("Resolution of each cached shadow map. Match Game uses the shadow map resolution from the game INI, the same detail as the game's own shadow-casting lights. Lower values save video memory but soften shadows.");

		const char* sampleOptions[] = { "1", "4", "8" };
		int sampleIndex = FindOptionIndex(LOCAL_SHADOW_SAMPLE_OPTIONS, s.LocalShadowSamples);
		if (ImGui::Combo("Shadow Filter Samples", &sampleIndex, sampleOptions, static_cast<int>(std::size(sampleOptions))))
			s.LocalShadowSamples = LOCAL_SHADOW_SAMPLE_OPTIONS[sampleIndex];
		if (ImGui::IsItemHovered())
			ImGui::SetTooltip("Filter taps per shadow lookup. More taps give softer edges at a higher cost per shadowed light.");

		ImGui::SliderFloat("Shadow Filter Scale", &s.LocalShadowFilterScale, LOCAL_SHADOW_FILTER_SCALE_MIN, LOCAL_SHADOW_FILTER_SCALE_MAX, "%.2f", ImGuiSliderFlags_AlwaysClamp);
		if (ImGui::IsItemHovered())
			ImGui::SetTooltip("Scales the softening radius set by fPoissonRadiusScale in the game INI. 1.0 matches the game's own shadow-casting lights.");
		ImGui::TextUnformatted(Stats().c_str());
	}

	// B DrawDebugSection :194-205
	std::string Stats()
	{
		if (!Enabled())
			return {};
		std::string text = std::format("Shadow casters: {} tracked, {} cached, {} rendered this frame", statTracked, statCached, statRendered);
		if (cacheTex)
			text += std::format("; cache {} x {}x{}, {} MB", cacheSlots, cacheResolution, cacheResolution, (cacheSlots * SlotBytes(cacheResolution, cacheFormat)) >> 20);
		return text;
	}

	std::string DebugFrame()
	{
		if (!Enabled())
			return "  local shadows off\n";
		std::string out = std::format("  frame {} render {} | {} | copy at {}: active {} not-rendered {} no-caster {} no-info {} not-shadowmaps {}\n", frame, renderFrame,
			Stats(), earlyCopyHooked ? "RenderShadowMaps" : "first opaque batch", copySkips[0], copySkips[1], copySkips[2], copySkips[3], copySkips[4]);
		for (const auto& c : casters) {
			if (c.lastSeenFrame + 2 < frame)
				continue;  // not seen recently
			out += std::format("    light {:04X} {} r {:.0f} slice {} | rendered {} ago, ready {} ago, onscreen {} ago | denied {} reject {} streak {} | hidden {} dynamic {} score {:.0f} fade {:.2f}\n",
				reinterpret_cast<std::uintptr_t>(c.light) & 0xFFFF, c.light && c.light->GetIsFrustumLight() ? "spot" : "omni", c.radius, c.slice,
				c.lastRenderedFrame ? static_cast<std::int64_t>(frame) - c.lastRenderedFrame : -1, c.shadowReadyFrame ? static_cast<std::int64_t>(frame) - c.shadowReadyFrame : -1,
				c.lastOnScreenFrame ? static_cast<std::int64_t>(frame) - c.lastOnScreenFrame : -1, c.slotDeniedFrame == frame, c.rejectUntilFrame > frame, c.rejectStreak,
				c.hidden, c.dynamic, c.score, FadeIn(c, frame));
		}
		return out;
	}

	// B :2158-2166 InstallLocalShadows, checked first (LiteShaders hook rule): every address-library ID must resolve and
	// every target (2 function entries, 2 vtable slots 0x10 = BSShadowLight::UpdateCamera, CommonLib BSShadowLight.h) must
	// lie in the game's code segment; otherwise nothing is written and the cache stays off. Function-entry detours have
	// no call instruction to check: MS Detours decodes the prologue and refuses (logged) what it cannot relocate.
	void InstallHooks()
	{
		const auto text = REL::Module::get().segment(REL::Segment::textx);
		const auto inText = [&](std::uintptr_t a_addr) { return a_addr >= text.address() && a_addr < text.address() + text.size(); };
		std::uintptr_t accumulate = 0, firstPerson = 0, parabolicSlot = 0, frustumSlot = 0;
		try {
			accumulate = REL::RelocationID(100419, 107137).address();   // B :2160 CalculateActiveShadowCasterLights
			firstPerson = REL::RelocationID(100411, 107129).address();  // B :2163 Main_RenderFirstPersonView
			parabolicSlot = REL::Relocation<std::uintptr_t*>{ RE::VTABLE_BSShadowParabolicLight[0] }.get()[0x10];  // B :2161
			frustumSlot = REL::Relocation<std::uintptr_t*>{ RE::VTABLE_BSShadowFrustumLight[0] }.get()[0x10];      // B :2162
		} catch (const std::exception& e) {
			logger::error("[LLF] Local shadow hooks NOT installed: an address-library ID did not resolve ({}); local light shadows stay off", e.what());
			return;
		}
		for (const auto [name, addr] : { std::pair{ "AccumulateShadowLights", accumulate }, std::pair{ "RenderFirstPersonView", firstPerson },
				 std::pair{ "BSShadowParabolicLight::UpdateCamera", parabolicSlot }, std::pair{ "BSShadowFrustumLight::UpdateCamera", frustumSlot } }) {
			if (!inText(addr)) {
				logger::error("[LLF] Local shadow hooks NOT installed: {} target {:#x} is outside the game's code segment; local light shadows stay off", name, addr);
				return;
			}
		}
		// detours first: a refused detour leaves nothing behind but itself, and every thunk passes through until all four are in
		if (!hook::detour<CalculateActiveShadowCasterLights>(accumulate) || !hook::detour<Main_RenderFirstPersonView>(firstPerson)) {
			logger::error("[LLF] Local shadow hooks NOT installed: a detour was refused (see above); local light shadows stay off");
			return;
		}
		BSShadowParabolicLight_UpdateCamera::func = REL::Relocation<std::uintptr_t>{ RE::VTABLE_BSShadowParabolicLight[0] }.write_vfunc(0x10, BSShadowParabolicLight_UpdateCamera::thunk);
		BSShadowFrustumLight_UpdateCamera::func = REL::Relocation<std::uintptr_t>{ RE::VTABLE_BSShadowFrustumLight[0] }.write_vfunc(0x10, BSShadowFrustumLight_UpdateCamera::thunk);
		hooksInstalled = true;
		// optional, Bottled's copy point; without it the copy stays at the LLF Prepass (old behaviour)
		const auto shadowMaps = REL::RelocationID(35560, 36559).address() + hook::Select<std::uintptr_t>(0x2EC, 0x2EC, 0x30A);
		earlyCopyHooked = hook::CallSite<Main_RenderShadowMaps>("[LLF] Main::Render -> RenderShadowMaps (local shadow copy)", shadowMaps);
		if (!earlyCopyHooked)
			logger::warn("[LLF] RenderShadowMaps call site did not verify; local shadow copy stays at the first opaque batch");
		logger::info("[LLF] Installed local shadow hooks:AccumulateShadowLights base+{:#x}, RenderFirstPersonView base+{:#x} (detours), UpdateCamera vfunc 0x10 on "
					 "BSShadowParabolicLight / BSShadowFrustumLight",
			accumulate - REL::Module::get().base(), firstPerson - REL::Module::get().base());
	}

	bool Enabled() { return IsLocalShadowsEnabledImpl(); }
	bool CacheActive() { return IsCacheActiveImpl(); }
	bool FirstPersonPass() { return firstPersonPass; }

	// B :2089-2103 EarlyPrepass (+ :2069-2075 BindLocalShadowResources through SharedData, so its per-frame rebind keeps them)
	void Prepass(const RE::NiPoint3& a_eye)
	{
		if (earlyCopyHooked && LLFActive()) {  // copied in EarlyPrepass this frame: only re-hand the views to SharedData
			if (Enabled() && cacheTex && dataBuf)
				SharedData::SetLLFLocalShadowViews({ dataSrv.Get(), cacheSrv.Get() });
			return;
		}
		++renderFrame;
		if (!Enabled()) {
			if (cacheTex)
				ReleaseResources();
			return;
		}
		CopyShadowMaps(a_eye);
		if (cacheTex && dataBuf)  // after the copy: binding the cache as a CS UAV unbound its PS view
			SharedData::SetLLFLocalShadowViews({ dataSrv.Get(), cacheSrv.Get() });
	}

	// B Deferred::EarlyPrepasses -> LightLimitFix::EarlyPrepass; eye = the cached PerFrame CameraPosAdjust (B :2041
	// frameBufferCached), engine posAdjust when no snapshot exists yet
	void EarlyPrepass()
	{
		if (!LLFActive())
			return;
		++renderFrame;
		if (!Enabled()) {
			if (cacheTex)
				ReleaseResources();
			return;
		}
		float posAdjust[4];
		const RE::NiPoint3 eye = SharedData::PerFrameSnapshot(640, posAdjust, sizeof(posAdjust)) ? RE::NiPoint3{ posAdjust[0], posAdjust[1], posAdjust[2] } :
		                                                                                         RE::BSGraphics::RendererShadowState::GetSingleton()->GetRuntimeData().posAdjust.getEye();
		CopyShadowMaps(eye);
		if (cacheTex && dataBuf)
			SharedData::SetLLFLocalShadowViews({ dataSrv.Get(), cacheSrv.Get() });
	}

	void Release()
	{
		if (cacheTex || dataBuf)
			ReleaseResources();
	}

	// B :791-803 (the LocalShadow branch of UpdateLights)
	bool Slice(RE::BSShadowLight* a_light, std::uint32_t& a_slice, float& a_spotFadeIn)
	{
		const auto* caster = FindCaster(a_light);
		if (!CacheActive() || !caster || caster->slice < 0 || caster->lastRenderedFrame == 0)
			return false;
		a_slice = static_cast<std::uint32_t>(caster->slice);
		a_spotFadeIn = a_light->GetIsFrustumLight() ? FadeIn(*caster, frame) : 1.0f;
		return true;
	}

	// B :1368-1375
	bool IsShadowMapRendered(RE::ShadowSceneNode* a_node, RE::BSShadowLight* a_light)
	{
		if (!a_node || ShadowMaskIndex(a_light) >= SHADOW_MASK_CHANNEL_COUNT)
			return false;
		// RemoveLight nulls a light's accumulator entries without resetting maskIndex, so a re-added light keeps a stale channel
		const auto& accumulated = a_node->GetRuntimeData().shadowLightsAccum;
		return std::find(accumulated.begin(), accumulated.end(), a_light) != accumulated.end();
	}

	// B :1358-1366
	float LightLODDimmer(float a_distanceSquared)
	{
		static float& lightFadeStart = *reinterpret_cast<float*>(REL::RelocationID(527668, 414582).address());
		static float& lightFadeEnd = *reinterpret_cast<float*>(REL::RelocationID(527669, 414583).address());
		if (a_distanceSquared < lightFadeStart || lightFadeEnd == 0.0f || lightFadeEnd <= lightFadeStart)
			return 1.0f;
		return a_distanceSquared <= lightFadeEnd ? 1.0f - (a_distanceSquared - lightFadeStart) / (lightFadeEnd - lightFadeStart) : 0.0f;
	}

	// B :276-293
	PerFrameFields PerFrame()
	{
		PerFrameFields out{};
		if (!Enabled())
			return out;
		const auto sanitize = [](float a_value, float a_min, float a_max) { return std::isfinite(a_value) ? std::clamp(a_value, a_min, a_max) : a_min; };
		out.enable = 1;
		const float texelSize = 1.0f / static_cast<float>(std::max(cacheResolution, 1u));
		if (!poissonRadiusScaleLookedUp) {
			if (auto* ini = RE::INISettingCollection::GetSingleton()) {
				poissonRadiusScaleLookedUp = true;
				poissonRadiusScaleSetting = ini->GetSetting("fPoissonRadiusScale:Display");
				if (!poissonRadiusScaleSetting)
					if (auto* prefs = RE::INIPrefSettingCollection::GetSingleton())
						poissonRadiusScaleSetting = prefs->GetSetting("fPoissonRadiusScale:Display");
			}
		}
		const float poissonRadiusScale = poissonRadiusScaleSetting ? sanitize(poissonRadiusScaleSetting->data.f, 0.0f, LOCAL_SHADOW_MAX_POISSON_RADIUS) : LOCAL_SHADOW_DEFAULT_POISSON_RADIUS;
		const float filterRadius = engineResolution ? poissonRadiusScale / static_cast<float>(engineResolution) : poissonRadiusScale * texelSize;
		out.samples = LOCAL_SHADOW_SAMPLE_OPTIONS[FindOptionIndex(LOCAL_SHADOW_SAMPLE_OPTIONS, settings.LocalShadowSamples)];
		out.filterRadius = filterRadius * sanitize(settings.LocalShadowFilterScale, LOCAL_SHADOW_FILTER_SCALE_MIN, LOCAL_SHADOW_FILTER_SCALE_MAX);
		out.texelSize = texelSize;
		return out;
	}
}
