// ReverseZ: reversed, floating-point main depth buffer against distant z-fighting (LOD flicker).
// Port of Bottled Shaders src/Features/ReverseZ.cpp (GPL-3.0, a Community Shaders fork): the depth-target conversion,
// the world-camera projection reversal (BSGraphics::State::BuildCameraStateData / SetCameraData), and the D3D11
// context hooks that flip depth tests, depth bias, viewport depth ranges and depth clears while a converted target is
// bound under a reversed projection. Reduced: no near-plane override, no viewport-bias setting (scale 1), no camera
// trace log.
//
// LiteShaders addition (Bottled instead ships REVERSE_Z-aware replicas of every vanilla ImageSpace shader that reads
// depth; LiteShaders replaces only one): a forward "mirror" per converted target (ForwardDepthCS, 1 - depth) plus a
// standardized PerFrame copy. Engine draws that are not LiteShaders replicas get them in place of the reversed depth
// SRVs and of PerFrame b12 (BeforeDraw, from SetDirtyStates), and LiteShaders' own passes request them (ForwardDepth /
// ForwardPerFrame). So vanilla readers and LiteShaders' own shaders see the vanilla convention unchanged, and only the
// replica forward shaders (compiled with REVERSE_Z) see the reversed one. See docs/REVERSEZ_PORT.md.
#include "Features/ReverseZ.h"

#include "Config.h"
#include "D3D.h"
#include "Feature.h"
#include "Hook.h"
#include "PostProcess.h"
#include "SharedData.h"

#include <imgui.h>

namespace
{
	using DS = RE::RENDER_TARGETS_DEPTHSTENCIL;

	// ---------------- settings / status (Feature) ----------------
	class ReverseZFeature final : public Feature
	{
	public:
		ReverseZFeature() { enabled = false; }  // opt-in until tested in game (docs/REVERSEZ_PORT.md)

		std::string_view Id() const override { return "ReverseZ"; }
		std::string_view DisplayName() const override { return "Reverse Z-Buffer"; }
		void DrawSettings() override;
	};
	Feature::Registrar<ReverseZFeature> reg;
	ReverseZFeature& Self() { return Feature::Registrar<ReverseZFeature>::instance; }

	// ---------------- converted targets and their forward mirrors ----------------
	constexpr DS::RENDER_TARGET_DEPTHSTENCIL kTargets[] = { DS::kMAIN, DS::kMAIN_COPY, DS::kDECAL_OCCLUSION, DS::kPOST_ZPREPASS_COPY, DS::kPOST_WATER_COPY };
	constexpr int kTargetCount = static_cast<int>(std::size(kTargets));

	struct Target
	{
		ID3D11Texture2D*                  texture = nullptr;  // engine-owned, converted
		ID3D11ShaderResourceView*         srv = nullptr;      // engine-owned depth SRV
		ComPtr<ID3D11Texture2D>           mirror;
		ComPtr<ID3D11ShaderResourceView>  mirrorSrv;
		ComPtr<ID3D11UnorderedAccessView> mirrorUav;
		bool                              dirty = true;  // native depth may have changed since the last conversion
	};
	std::array<Target, kTargetCount> g_targets;

	bool                        g_latched = false;  // Settings.json + hooks at boot say "on"
	bool                        g_active = false;   // depth targets converted: the reversed chain is live
	std::string                 g_status = "off at startup";
	ComPtr<ID3D11ComputeShader> g_mirrorCS;

	// projection-state (Bottled)
	std::atomic<bool> g_reversalActive{ false };  // the world camera was reversed at least once
	bool              g_projectionReversed = false;  // the camera published last is reversed
	bool              g_reverseBound = false;        // a converted DSV is bound
	int               g_boundTarget = -1;            // its target index
	bool              g_boundWritable = false;       // ... through a writable view

	bool ShouldFlip() { return g_reverseBound && g_projectionReversed; }

	ID3D11Buffer* EnginePerFrame()
	{
		static REL::Relocation<ID3D11Buffer**> perFrame{ REL::RelocationID(524768, 411384) };
		return *perFrame.get();
	}

	// ---------------- projection math (Bottled) ----------------
	enum class ZAxis
	{
		kUnknown,
		kRow2,
		kCol2,
	};

	ZAxis DetectZAxis(const Matrix& a_proj)
	{
		if (std::abs(a_proj.m[3][3]) > 1e-4f)
			return ZAxis::kUnknown;
		const float colDeviation = std::abs(std::abs(a_proj.m[3][2]) - 1.0f);
		const float rowDeviation = std::abs(std::abs(a_proj.m[2][3]) - 1.0f);
		const bool  col2 = colDeviation < 1e-3f;
		const bool  row2 = rowDeviation < 1e-3f;
		if (row2 && (!col2 || rowDeviation <= colDeviation))
			return ZAxis::kRow2;
		return col2 ? ZAxis::kCol2 : ZAxis::kUnknown;
	}

	bool AlreadyReversed(const Matrix& a_proj, ZAxis a_axis)
	{
		const float perspective = a_axis == ZAxis::kCol2 ? a_proj.m[3][2] : a_proj.m[2][3];
		return a_proj.m[2][2] * perspective <= 0.0f;
	}

	// clip z' = w - z
	void ReverseClipZ(Matrix& a_m, ZAxis a_axis)
	{
		if (a_axis == ZAxis::kCol2) {
			for (int c = 0; c < 4; ++c)
				a_m.m[2][c] = a_m.m[3][c] - a_m.m[2][c];
		} else {
			for (int r = 0; r < 4; ++r)
				a_m.m[r][2] = a_m.m[r][3] - a_m.m[r][2];
		}
	}

	void ReverseViewData(RE::BSGraphics::ViewData& a_view, ZAxis a_axis)
	{
		ReverseClipZ(a_view.projMat, a_axis);
		ReverseClipZ(a_view.projMatrixUnjittered, a_axis);
		ReverseClipZ(a_view.viewProjMat, a_axis);
		ReverseClipZ(a_view.viewProjMatrixUnjittered, a_axis);
	}

	// PerFrame b12 as uploaded: row_major float4x4 at c<register>, clip = M * v. Both flips are involutions.
	using Rows = float[4][4];
	Rows& Reg(std::uint8_t* a_frame, int a_register) { return *reinterpret_cast<Rows*>(a_frame + a_register * 16); }
	void FlipUploadedProjection(Rows& a_m)
	{
		for (int c = 0; c < 4; ++c)
			a_m[2][c] = a_m[3][c] - a_m[2][c];
	}
	void FlipUploadedInverse(Rows& a_m)
	{
		for (int r = 0; r < 4; ++r) {
			const float z = a_m[r][2];
			a_m[r][2] = -z;
			a_m[r][3] += z;
		}
	}
	bool UploadedPerspective(const Rows& a_proj) { return std::abs(a_proj[3][3]) < 1e-4f && std::abs(std::abs(a_proj[3][2]) - 1.0f) < 1e-3f; }
	bool UploadedReversed(const Rows& a_proj) { return UploadedPerspective(a_proj) && a_proj[2][2] * a_proj[3][2] < 0.0f; }

	// FrameBuffer.hlsli registers: CameraProj c4, ViewProj c8, ViewProjUnjittered c12, PreviousViewProjUnjittered c16,
	// ProjUnjittered c20, ProjUnjitteredInverse c24, ViewProjInverse c32, ProjInverse c36
	void FlipPerFrame(std::uint8_t* a_frame, bool a_previous)
	{
		for (int r : { 4, 8, 12, 20 })
			FlipUploadedProjection(Reg(a_frame, r));
		if (a_previous)
			FlipUploadedProjection(Reg(a_frame, 16));
		for (int r : { 24, 32, 36 })
			FlipUploadedInverse(Reg(a_frame, r));
	}

	constexpr std::size_t kFrameBytes = 45 * 16;
	ComPtr<ID3D11Buffer>                g_stdCB;  // standardized PerFrame
	std::array<std::uint8_t, kFrameBytes> g_stdData{};
	std::array<std::uint8_t, kFrameBytes> g_lastUpload{};  // DebugQuery: engine PerFrame as last uploaded (after the fix-up)
	std::uint32_t                         g_uploads = 0;
	bool                                  g_lastAware = false;  // DebugQuery: the draw uses LiteShaders' replica shaders
	bool                                g_stdDirty = false;
	bool                                g_stdValid = false;

	void UploadStd()
	{
		if (!g_stdDirty || !g_stdCB)
			return;
		D3D11_MAPPED_SUBRESOURCE mapped{};
		if (SUCCEEDED(D3D::context->Map(g_stdCB.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) {
			std::memcpy(mapped.pData, g_stdData.data(), kFrameBytes);
			D3D::context->Unmap(g_stdCB.Get(), 0);
			g_stdDirty = false;
		}
	}

	// ---------------- depth views ----------------
	// DSV -> (target index, writable); views not found in the engine tables are probed once by their resource
	struct DsvInfo
	{
		int  target = -1;
		bool writable = false;
	};
	std::unordered_map<ID3D11DepthStencilView*, DsvInfo> g_dsvs;

	DsvInfo Classify(ID3D11DepthStencilView* a_view)
	{
		if (!a_view || !g_active)
			return {};
		if (auto it = g_dsvs.find(a_view); it != g_dsvs.end())
			return it->second;
		DsvInfo info;
		ComPtr<ID3D11Resource> resource;
		a_view->GetResource(&resource);
		for (int i = 0; i < kTargetCount; ++i) {
			if (g_targets[i].texture && resource.Get() == g_targets[i].texture) {
				D3D11_DEPTH_STENCIL_VIEW_DESC desc{};
				a_view->GetDesc(&desc);
				info = { i, (desc.Flags & D3D11_DSV_READ_ONLY_DEPTH) == 0 };
			}
		}
		// not cached: views registered at conversion are engine-owned and persistent, but an unknown view's address
		// can be reused by another view after release, so probe those each time (shadow/cubemap DSVs, a few per frame)
		return info;
	}

	int TargetOfSRV(ID3D11ShaderResourceView* a_view, bool& a_mirror)
	{
		if (!a_view)
			return -1;
		for (int i = 0; i < kTargetCount; ++i) {
			if (a_view == g_targets[i].srv) {
				a_mirror = false;
				return i;
			}
			if (a_view == g_targets[i].mirrorSrv.Get()) {
				a_mirror = true;
				return i;
			}
		}
		return -1;
	}

	// ---------------- per-stage binding records (render thread) ----------------
	enum Stage
	{
		kVS,
		kPS,
		kCS,
		kStageCount
	};
	constexpr std::uint8_t kNative = 0, kMirror = 1, kUnknown = 2;
	struct StageState
	{
		std::array<std::int8_t, D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT>  target;  // -1: not a converted depth view
		std::array<std::uint8_t, D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT> bound{};
		std::uint64_t mask[2]{};             // slots with target >= 0
		ID3D11Buffer* requested12 = nullptr;  // what the caller asked for at b12
		bool          std12 = false;          // the standardized copy is bound there instead
		bool          queried12 = false;      // b12 read back once (the engine may have bound it before the hooks)
		StageState() { target.fill(-1); }
	};
	std::array<StageState, kStageCount> g_stages;

	void RecordSRVs(Stage a_stage, UINT a_start, UINT a_count, ID3D11ShaderResourceView* const* a_views)
	{
		auto& st = g_stages[a_stage];
		for (UINT k = 0; k < a_count; ++k) {
			const UINT slot = a_start + k;
			if (slot >= D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT)
				break;
			bool mirror = false;
			const int t = TargetOfSRV(a_views ? a_views[k] : nullptr, mirror);
			st.target[slot] = static_cast<std::int8_t>(t);
			st.bound[slot] = mirror ? kMirror : kNative;
			const std::uint64_t bit = 1ull << (slot & 63);
			if (t >= 0)
				st.mask[slot >> 6] |= bit;
			else
				st.mask[slot >> 6] &= ~bit;
		}
	}

	void RecordCB(Stage a_stage, UINT a_start, UINT a_count, ID3D11Buffer* const* a_buffers)
	{
		if (12 < a_start || 12 >= a_start + a_count)
			return;
		auto& st = g_stages[a_stage];
		ID3D11Buffer* b = a_buffers ? a_buffers[12 - a_start] : nullptr;
		st.std12 = b && b == g_stdCB.Get();
		st.requested12 = st.std12 ? EnginePerFrame() : b;
	}

	// ---------------- D3D11 context hooks ----------------
	struct OMSetDepthStencilState;
	struct RSSetState;
	struct RSSetViewports;

	// flipped depth-stencil / rasterizer states, keyed by the engine's object (kept alive so the key is never reused)
	template <class T>
	struct Flipped
	{
		ComPtr<T> original;
		ComPtr<T> flipped;  // null: same as original
	};
	std::unordered_map<ID3D11DepthStencilState*, Flipped<ID3D11DepthStencilState>> g_dsStates;
	std::unordered_map<ID3D11RasterizerState*, Flipped<ID3D11RasterizerState>>     g_rsStates;

	D3D11_COMPARISON_FUNC FlipComparison(D3D11_COMPARISON_FUNC a_func)
	{
		switch (a_func) {
		case D3D11_COMPARISON_LESS:
			return D3D11_COMPARISON_GREATER;
		case D3D11_COMPARISON_LESS_EQUAL:
			return D3D11_COMPARISON_GREATER_EQUAL;
		case D3D11_COMPARISON_GREATER:
			return D3D11_COMPARISON_LESS;
		case D3D11_COMPARISON_GREATER_EQUAL:
			return D3D11_COMPARISON_LESS_EQUAL;
		default:
			return a_func;
		}
	}

	ID3D11DepthStencilState* FlippedState(ID3D11DepthStencilState* a_state)
	{
		if (!a_state)
			return nullptr;
		auto [it, inserted] = g_dsStates.try_emplace(a_state);
		if (inserted) {
			it->second.original = a_state;
			D3D11_DEPTH_STENCIL_DESC desc{};
			a_state->GetDesc(&desc);
			desc.DepthFunc = FlipComparison(desc.DepthFunc);
			if (FAILED(D3D::device->CreateDepthStencilState(&desc, &it->second.flipped)))
				it->second.flipped = nullptr;
		}
		return it->second.flipped ? it->second.flipped.Get() : a_state;
	}

	ID3D11RasterizerState* FlippedRaster(ID3D11RasterizerState* a_state)
	{
		if (!a_state)
			return nullptr;
		auto [it, inserted] = g_rsStates.try_emplace(a_state);
		if (inserted) {
			it->second.original = a_state;
			D3D11_RASTERIZER_DESC desc{};
			a_state->GetDesc(&desc);
			if (desc.DepthBias != 0 || desc.SlopeScaledDepthBias != 0.0f || desc.DepthBiasClamp != 0.0f) {
				desc.DepthBias = -desc.DepthBias;
				desc.SlopeScaledDepthBias = -desc.SlopeScaledDepthBias;
				desc.DepthBiasClamp = -desc.DepthBiasClamp;
				if (FAILED(D3D::device->CreateRasterizerState(&desc, &it->second.flipped)))
					it->second.flipped = nullptr;
			}
		}
		return it->second.flipped ? it->second.flipped.Get() : a_state;
	}

	// viewport depth range (Bottled; bias scale fixed at 1): requested ranges are canonicalized, then mirrored
	D3D11_VIEWPORT CanonicalViewport(const D3D11_VIEWPORT& a_vp)
	{
		D3D11_VIEWPORT v = a_vp;
		if (a_vp.MinDepth > 0.0f && a_vp.MinDepth != a_vp.MaxDepth) {
			v.MinDepth = 0.0f;
			v.MaxDepth = a_vp.MaxDepth >= 1.0f ? 1.0f - a_vp.MinDepth : a_vp.MaxDepth;
		}
		return v;
	}
	D3D11_VIEWPORT MirrorViewport(const D3D11_VIEWPORT& a_vp)
	{
		D3D11_VIEWPORT v = a_vp;
		v.MinDepth = 1.0f - a_vp.MaxDepth;
		v.MaxDepth = 1.0f - a_vp.MinDepth;
		return v;
	}

	ID3D11DepthStencilState* g_requestedState = nullptr;
	ID3D11DepthStencilState* g_boundState = nullptr;
	UINT                     g_stencilRef = 0;
	ID3D11RasterizerState*   g_requestedRaster = nullptr;
	ID3D11RasterizerState*   g_boundRaster = nullptr;
	D3D11_VIEWPORT           g_requestedViewports[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE]{};
	UINT                     g_viewportCount = 0;

	struct OMSetDepthStencilState
	{
		static void STDMETHODCALLTYPE thunk(ID3D11DeviceContext* a_this, ID3D11DepthStencilState* a_state, UINT a_ref)
		{
			if (a_this != D3D::context) {
				func(a_this, a_state, a_ref);
				return;
			}
			g_requestedState = a_state;
			g_stencilRef = a_ref;
			g_boundState = ShouldFlip() ? FlippedState(a_state) : a_state;
			func(a_this, g_boundState, a_ref);
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	struct RSSetState
	{
		static void STDMETHODCALLTYPE thunk(ID3D11DeviceContext* a_this, ID3D11RasterizerState* a_state)
		{
			if (a_this != D3D::context) {
				func(a_this, a_state);
				return;
			}
			g_requestedRaster = a_state;
			g_boundRaster = ShouldFlip() ? FlippedRaster(a_state) : a_state;
			func(a_this, g_boundRaster);
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	struct RSSetViewports
	{
		static void STDMETHODCALLTYPE thunk(ID3D11DeviceContext* a_this, UINT a_count, const D3D11_VIEWPORT* a_viewports)
		{
			// inactive (conversion failed after the hooks went in): vanilla depth ranges pass through untouched
			if (!g_active || a_this != D3D::context || !a_viewports || a_count == 0 || a_count > D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE) {
				func(a_this, a_count, a_viewports);
				return;
			}
			D3D11_VIEWPORT mapped[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE];
			const bool     flip = ShouldFlip();
			for (UINT i = 0; i < a_count; ++i) {
				g_requestedViewports[i] = CanonicalViewport(a_viewports[i]);
				mapped[i] = flip ? MirrorViewport(g_requestedViewports[i]) : g_requestedViewports[i];
			}
			g_viewportCount = a_count;
			func(a_this, a_count, mapped);
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	// re-apply the three mapped states after the flip condition changed (Bottled ReapplyMappedStates)
	void ReapplyMappedStates(ID3D11DeviceContext* a_this)
	{
		const bool flip = ShouldFlip();
		if (g_requestedState) {
			g_boundState = flip ? FlippedState(g_requestedState) : g_requestedState;
			OMSetDepthStencilState::func(a_this, g_boundState, g_stencilRef);
		}
		if (g_requestedRaster) {
			g_boundRaster = flip ? FlippedRaster(g_requestedRaster) : g_requestedRaster;
			RSSetState::func(a_this, g_boundRaster);
		}
		if (g_viewportCount > 0) {
			D3D11_VIEWPORT mapped[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE];
			for (UINT i = 0; i < g_viewportCount; ++i)
				mapped[i] = flip ? MirrorViewport(g_requestedViewports[i]) : g_requestedViewports[i];
			RSSetViewports::func(a_this, g_viewportCount, mapped);
		}
	}

	void UpdateBoundDepthTarget(ID3D11DeviceContext* a_this, ID3D11DepthStencilView* a_view)
	{
		const auto info = Classify(a_view);
		g_boundTarget = info.target;
		g_boundWritable = info.writable;
		const bool reverse = info.target >= 0;
		if (reverse == g_reverseBound)
			return;
		g_reverseBound = reverse;
		ReapplyMappedStates(a_this);
	}

	void SetProjectionReversed(bool a_reversed)
	{
		if (a_reversed == g_projectionReversed)
			return;
		g_projectionReversed = a_reversed;
		ReapplyMappedStates(D3D::context);
	}

	struct ClearDepthStencilView
	{
		static void STDMETHODCALLTYPE thunk(ID3D11DeviceContext* a_this, ID3D11DepthStencilView* a_view, UINT a_flags, FLOAT a_depth, UINT8 a_stencil)
		{
			if (a_this == D3D::context) {
				if (const auto info = Classify(a_view); info.target >= 0) {
					g_targets[info.target].dirty = true;
					if (g_projectionReversed)
						a_depth = 1.0f - a_depth;
				}
			}
			func(a_this, a_view, a_flags, a_depth, a_stencil);
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	// cubemap reflection faces render with the (converted) main DSV bound; they get the cubemap depth instead (Bottled)
	ID3D11RenderTargetView* g_lastClearedFace = nullptr;
	ID3D11DepthStencilView* ResolveFaceDepth(ID3D11DeviceContext* a_this, ID3D11RenderTargetView* a_rtv, ID3D11DepthStencilView* a_dsv)
	{
		if (!a_rtv || !a_dsv || Classify(a_dsv).target < 0)
			return a_dsv;
		auto*       renderer = RE::BSGraphics::Renderer::GetSingleton();
		const auto& cubemap = renderer->GetRendererData().cubemapRenderTargets[RE::RENDER_TARGETS_CUBEMAP::kREFLECTIONS];
		for (auto* face : cubemap.cubeSideRTV) {
			if (d3d_cast<ID3D11RenderTargetView>(face) != a_rtv)
				continue;
			auto* depth = d3d_cast<ID3D11DepthStencilView>(renderer->GetDepthStencilData().depthStencils[DS::kCUBEMAP_REFLECTIONS].views[0]);
			if (!depth)
				return a_dsv;
			if (a_rtv != g_lastClearedFace) {
				g_lastClearedFace = a_rtv;
				ClearDepthStencilView::func(a_this, depth, D3D11_CLEAR_DEPTH | D3D11_CLEAR_STENCIL, 1.0f, 0);
			}
			return depth;
		}
		g_lastClearedFace = nullptr;
		return a_dsv;
	}

	struct OMSetRenderTargets
	{
		static void STDMETHODCALLTYPE thunk(ID3D11DeviceContext* a_this, UINT a_count, ID3D11RenderTargetView* const* a_rtvs, ID3D11DepthStencilView* a_dsv)
		{
			if (a_this != D3D::context) {
				func(a_this, a_count, a_rtvs, a_dsv);
				return;
			}
			if (a_count > 0 && a_rtvs)
				a_dsv = ResolveFaceDepth(a_this, a_rtvs[0], a_dsv);
			func(a_this, a_count, a_rtvs, a_dsv);
			UpdateBoundDepthTarget(a_this, a_dsv);
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	struct OMSetRenderTargetsAndUnorderedAccessViews
	{
		static void STDMETHODCALLTYPE thunk(ID3D11DeviceContext* a_this, UINT a_count, ID3D11RenderTargetView* const* a_rtvs, ID3D11DepthStencilView* a_dsv,
			UINT a_uavStart, UINT a_uavCount, ID3D11UnorderedAccessView* const* a_uavs, const UINT* a_counts)
		{
			if (a_this != D3D::context) {
				func(a_this, a_count, a_rtvs, a_dsv, a_uavStart, a_uavCount, a_uavs, a_counts);
				return;
			}
			const bool keep = a_count == D3D11_KEEP_RENDER_TARGETS_AND_DEPTH_STENCIL;
			if (!keep && a_count > 0 && a_rtvs)
				a_dsv = ResolveFaceDepth(a_this, a_rtvs[0], a_dsv);
			func(a_this, a_count, a_rtvs, a_dsv, a_uavStart, a_uavCount, a_uavs, a_counts);
			if (!keep)
				UpdateBoundDepthTarget(a_this, a_dsv);
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	// read-backs return what the caller asked for, not the flipped objects / mirrored ranges
	struct OMGetDepthStencilState
	{
		static void STDMETHODCALLTYPE thunk(ID3D11DeviceContext* a_this, ID3D11DepthStencilState** a_state, UINT* a_ref)
		{
			func(a_this, a_state, a_ref);
			if (a_this != D3D::context || !a_state || !*a_state || *a_state != g_boundState || !g_requestedState || g_requestedState == g_boundState)
				return;
			g_requestedState->AddRef();
			(*a_state)->Release();
			*a_state = g_requestedState;
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	struct RSGetState
	{
		static void STDMETHODCALLTYPE thunk(ID3D11DeviceContext* a_this, ID3D11RasterizerState** a_state)
		{
			func(a_this, a_state);
			if (a_this != D3D::context || !a_state || !*a_state || *a_state != g_boundRaster || !g_requestedRaster || g_requestedRaster == g_boundRaster)
				return;
			g_requestedRaster->AddRef();
			(*a_state)->Release();
			*a_state = g_requestedRaster;
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	struct RSGetViewports
	{
		static void STDMETHODCALLTYPE thunk(ID3D11DeviceContext* a_this, UINT* a_count, D3D11_VIEWPORT* a_viewports)
		{
			func(a_this, a_count, a_viewports);
			if (!g_active || a_this != D3D::context || !a_count || !a_viewports)
				return;
			const UINT n = std::min<UINT>(*a_count, D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE);
			for (UINT i = 0; i < n; ++i)
				a_viewports[i] = CanonicalViewport(a_viewports[i]);
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	// ---- binding records + mirror invalidation ----
	template <Stage S>
	struct SetShaderResources
	{
		static void STDMETHODCALLTYPE thunk(ID3D11DeviceContext* a_this, UINT a_start, UINT a_count, ID3D11ShaderResourceView* const* a_views)
		{
			func(a_this, a_start, a_count, a_views);
			if (a_this == D3D::context)
				RecordSRVs(S, a_start, a_count, a_views);
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	template <Stage S>
	struct SetConstantBuffers
	{
		static void STDMETHODCALLTYPE thunk(ID3D11DeviceContext* a_this, UINT a_start, UINT a_count, ID3D11Buffer* const* a_buffers)
		{
			func(a_this, a_start, a_count, a_buffers);
			if (a_this == D3D::context)
				RecordCB(S, a_start, a_count, a_buffers);
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	void MarkDirty(ID3D11Resource* a_dst)
	{
		for (auto& t : g_targets)
			if (t.texture && a_dst == t.texture)
				t.dirty = true;
	}

	struct CopySubresourceRegion
	{
		static void STDMETHODCALLTYPE thunk(ID3D11DeviceContext* a_this, ID3D11Resource* a_dst, UINT a_dstSub, UINT a_x, UINT a_y, UINT a_z,
			ID3D11Resource* a_src, UINT a_srcSub, const D3D11_BOX* a_box)
		{
			func(a_this, a_dst, a_dstSub, a_x, a_y, a_z, a_src, a_srcSub, a_box);
			if (a_this == D3D::context)
				MarkDirty(a_dst);
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	struct CopyResource
	{
		static void STDMETHODCALLTYPE thunk(ID3D11DeviceContext* a_this, ID3D11Resource* a_dst, ID3D11Resource* a_src)
		{
			func(a_this, a_dst, a_src);
			if (a_this == D3D::context)
				MarkDirty(a_dst);
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	void BindSRV(Stage a_stage, UINT a_slot, ID3D11ShaderResourceView* a_view)
	{
		switch (a_stage) {
		case kVS:
			SetShaderResources<kVS>::func(D3D::context, a_slot, 1, &a_view);
			break;
		case kPS:
			SetShaderResources<kPS>::func(D3D::context, a_slot, 1, &a_view);
			break;
		default:
			SetShaderResources<kCS>::func(D3D::context, a_slot, 1, &a_view);
			break;
		}
	}

	void BindCB12(Stage a_stage, ID3D11Buffer* a_buffer)
	{
		switch (a_stage) {
		case kVS:
			SetConstantBuffers<kVS>::func(D3D::context, 12, 1, &a_buffer);
			break;
		case kPS:
			SetConstantBuffers<kPS>::func(D3D::context, 12, 1, &a_buffer);
			break;
		default:
			SetConstantBuffers<kCS>::func(D3D::context, 12, 1, &a_buffer);
			break;
		}
	}

	// ---------------- forward mirror ----------------
	bool EnsureMirror(int a_t)
	{
		auto& t = g_targets[a_t];
		if (t.mirrorSrv)
			return true;
		if (!t.texture || !g_mirrorCS)
			return false;
		D3D11_TEXTURE2D_DESC desc{};
		t.texture->GetDesc(&desc);
		desc.Format = DXGI_FORMAT_R32_FLOAT;
		desc.MipLevels = 1;
		desc.ArraySize = 1;
		desc.SampleDesc = { 1, 0 };
		desc.Usage = D3D11_USAGE_DEFAULT;
		desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
		desc.CPUAccessFlags = 0;
		desc.MiscFlags = 0;
		if (FAILED(D3D::device->CreateTexture2D(&desc, nullptr, &t.mirror)) ||
			FAILED(D3D::device->CreateShaderResourceView(t.mirror.Get(), nullptr, &t.mirrorSrv)) ||
			FAILED(D3D::device->CreateUnorderedAccessView(t.mirror.Get(), nullptr, &t.mirrorUav))) {
			logger::error("[ReverseZ] forward mirror for depth target {} could not be created; its vanilla readers see reversed depth", static_cast<int>(kTargets[a_t]));
			t.mirror.Reset();
			t.mirrorSrv.Reset();
			t.mirrorUav.Reset();
			t.texture = nullptr;  // never retried
			return false;
		}
		t.dirty = true;
		logger::info("[ReverseZ] forward mirror for depth target {}: {}x{}", static_cast<int>(kTargets[a_t]), desc.Width, desc.Height);
		return true;
	}

	void Convert(int a_t)
	{
		auto& t = g_targets[a_t];
		// its writable DSV is bound: reading it is a hazard (D3D would null the SRV); keep the last mirror
		if (g_boundTarget == a_t && g_boundWritable)
			return;
		auto* c = D3D::context;
		ID3D11ComputeShader*       oldCS = nullptr;
		ID3D11ShaderResourceView*  oldSrv = nullptr;
		ID3D11UnorderedAccessView* oldUav = nullptr;
		c->CSGetShader(&oldCS, nullptr, nullptr);
		c->CSGetShaderResources(0, 1, &oldSrv);
		c->CSGetUnorderedAccessViews(0, 1, &oldUav);

		D3D11_TEXTURE2D_DESC desc{};
		t.mirror->GetDesc(&desc);
		c->CSSetShader(g_mirrorCS.Get(), nullptr, 0);
		BindSRV(kCS, 0, t.srv);
		ID3D11UnorderedAccessView* uav = t.mirrorUav.Get();
		c->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);
		c->Dispatch((desc.Width + 7) / 8, (desc.Height + 7) / 8, 1);

		const UINT keep = static_cast<UINT>(-1);
		c->CSSetUnorderedAccessViews(0, 1, &oldUav, &keep);
		BindSRV(kCS, 0, oldSrv);
		c->CSSetShader(oldCS, nullptr, 0);
		if (oldCS)
			oldCS->Release();
		if (oldSrv)
			oldSrv->Release();
		if (oldUav)
			oldUav->Release();
		t.dirty = false;
		// binding the mirror as a UAV unbound its SRV everywhere: every slot of this target must be re-bound
		for (auto& st : g_stages)
			for (UINT slot = 0; slot < D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT; ++slot)
				if (st.target[slot] == a_t)
					st.bound[slot] = kUnknown;
	}

	ID3D11ShaderResourceView* Mirror(int a_t)
	{
		if (!EnsureMirror(a_t))
			return nullptr;
		if (g_targets[a_t].dirty)
			Convert(a_t);
		return g_targets[a_t].mirrorSrv.Get();
	}

	// put each tracked depth slot (and b12) of a stage into the wanted convention
	void ApplyStage(Stage a_stage, bool a_forward)
	{
		auto& st = g_stages[a_stage];
		for (int word = 0; word < 2; ++word) {
			std::uint64_t bits = st.mask[word];
			while (bits) {
				unsigned long bit = 0;
				_BitScanForward64(&bit, bits);
				bits &= bits - 1;
				const UINT slot = word * 64 + bit;
				const int  t = st.target[slot];
				ID3D11ShaderResourceView* view = g_targets[t].srv;
				std::uint8_t              want = kNative;
				if (a_forward) {
					if (auto* mirror = Mirror(t)) {  // may convert (resets bound to kUnknown)
						view = mirror;
						want = kMirror;
					}
				}
				if (st.bound[slot] != want) {
					BindSRV(a_stage, slot, view);
					st.bound[slot] = want;
				}
			}
		}
		if (!st.requested12 && !st.queried12) {
			st.queried12 = true;
			ID3D11Buffer* current = nullptr;
			if (a_stage == kVS)
				D3D::context->VSGetConstantBuffers(12, 1, &current);
			else if (a_stage == kPS)
				D3D::context->PSGetConstantBuffers(12, 1, &current);
			else
				D3D::context->CSGetConstantBuffers(12, 1, &current);
			if (current) {
				RecordCB(a_stage, 12, 1, &current);
				current->Release();
			}
		}
		if (st.requested12 && st.requested12 == EnginePerFrame()) {
			const bool want = a_forward && g_stdValid;
			if (want)
				UploadStd();
			if (st.std12 != want) {
				BindCB12(a_stage, want ? g_stdCB.Get() : st.requested12);
				st.std12 = want;
			}
		}
	}

	// ---------------- engine hooks ----------------
	// BSGraphics::State::BuildCameraStateData: reverse the world camera's freshly built projection (Bottled)
	struct BuildCameraStateData
	{
		static void thunk(RE::BSGraphics::State* a_state, void* a_entry, RE::NiCamera* a_camera, char a_jitter)
		{
			func(a_state, a_entry, a_camera, a_jitter);
			if (!g_active || !a_entry || !a_camera || a_camera != RE::Main::WorldRootCamera())
				return;
			constexpr std::ptrdiff_t kViewDataOffset = 0x10;
			auto& view = *reinterpret_cast<RE::BSGraphics::ViewData*>(static_cast<std::byte*>(a_entry) + kViewDataOffset);
			const auto axis = DetectZAxis(view.projMat);
			if (axis == ZAxis::kUnknown || AlreadyReversed(view.projMat, axis))
				return;
			if (!g_reversalActive.exchange(true))
				logger::info("[ReverseZ] world camera projection reversed (z axis {}, m22 {:.6f} m32 {:.6f})", axis == ZAxis::kRow2 ? "row" : "column",
					view.projMat.m[2][2], view.projMat.m[3][2]);
			ReverseViewData(view, axis);
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	bool ExpectPublishedReversal(const RE::NiCamera* a_camera, bool a_cubemap)
	{
		if (!a_camera || !g_reversalActive.load(std::memory_order_relaxed))
			return false;
		if (a_camera == RE::Main::WorldRootCamera())
			return true;  // kMAIN is converted whenever g_active
		if (a_cubemap)
			return false;
		const auto target = RE::BSGraphics::RendererShadowState::GetSingleton()->GetRuntimeData().depthStencil;
		const bool converted = target < static_cast<std::uint32_t>(DS::kTOTAL) &&
		                       std::ranges::any_of(kTargets, [&](auto a_t) { return static_cast<std::uint32_t>(a_t) == target; });
		return converted && !a_camera->GetRuntimeData2().viewFrustum.bOrtho;
	}

	// a non-world camera published for a converted depth target (inventory/menu 3D, ...): reverse it too
	void ReversePublishedProjection()
	{
		auto&      rd = RE::BSGraphics::RendererShadowState::GetSingleton()->GetRuntimeData();
		const auto target = rd.depthStencil;
		if (!std::ranges::any_of(kTargets, [&](auto a_t) { return static_cast<std::uint32_t>(a_t) == target; }))
			return;
		auto&      view = *reinterpret_cast<RE::BSGraphics::ViewData*>(&rd.cameraData);
		const auto axis = DetectZAxis(view.projMat);
		if (axis == ZAxis::kUnknown || AlreadyReversed(view.projMat, axis))
			return;
		static bool logged = false;
		if (!std::exchange(logged, true))
			logger::info("[ReverseZ] reversing a non-world camera published for depth target {}", target);
		ReverseViewData(view, axis);
	}

	bool PublishedProjectionIsReversed()
	{
		const auto& proj = RE::BSGraphics::RendererShadowState::GetSingleton()->GetRuntimeData().cameraData.getEye().projMat;
		const auto  axis = DetectZAxis(proj);
		return axis != ZAxis::kUnknown && AlreadyReversed(proj, axis);
	}

	// BSGraphics::State::SetCameraData: publishes a camera to the shadow state (Bottled)
	struct SetCameraData
	{
		static void thunk(RE::BSGraphics::State* a_state, const RE::NiCamera* a_camera, std::uint32_t a_flags)
		{
			if (!g_active) {
				func(a_state, a_camera, a_flags);
				return;
			}
			const bool cubemap = (SharedData::permutation.ExtraShaderDescriptor & SharedData::kExtraInReflection) != 0;
			SetProjectionReversed(ExpectPublishedReversal(a_camera, cubemap));
			func(a_state, a_camera, a_flags);
			if (!cubemap && g_reversalActive.load(std::memory_order_relaxed))
				ReversePublishedProjection();
			SetProjectionReversed(g_reversalActive.load(std::memory_order_relaxed) && PublishedProjectionIsReversed());
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	// BSEffectShader::SetupGeometry (vtable slot 6): sky objects drawn by the effect shader (Bottled EffectExtensions)
	struct BSEffectShader_SetupGeometry
	{
		static constexpr std::uint32_t kSkyObject = 1u << 24;  // CS EffectShaderFlags::SkyObject (vertex descriptor)

		static void thunk(RE::BSShader* a_shader, RE::BSRenderPass* a_pass, std::uint32_t a_flags)
		{
			func(a_shader, a_pass, a_flags);
			if (SharedData::permutation.VertexShaderDescriptor & kSkyObject)
				ReverseZ::ClearSkyDepthBias();
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	template <std::size_t Index, class T>
	bool ContextHook(const char* a_name)
	{
		const bool ok = hook::detour_vfunc<Index, T>(D3D::context);
		if (!ok)
			logger::error("[ReverseZ] context hook {} (vtable {}) FAILED", a_name, Index);
		return ok;
	}

	bool InstallContextHooks()
	{
		static int done = 0;  // 0 not tried, 1 ok, 2 failed
		if (done)
			return done == 1;
		// every hook is required: a missing one leaves part of the pipeline in the wrong convention
		const bool ok = ContextHook<33, OMSetRenderTargets>("OMSetRenderTargets") &&
		                ContextHook<34, OMSetRenderTargetsAndUnorderedAccessViews>("OMSetRenderTargetsAndUnorderedAccessViews") &&
		                ContextHook<36, OMSetDepthStencilState>("OMSetDepthStencilState") &&
		                ContextHook<43, RSSetState>("RSSetState") &&
		                ContextHook<44, RSSetViewports>("RSSetViewports") &&
		                ContextHook<53, ClearDepthStencilView>("ClearDepthStencilView") &&
		                ContextHook<92, OMGetDepthStencilState>("OMGetDepthStencilState") &&
		                ContextHook<94, RSGetState>("RSGetState") &&
		                ContextHook<95, RSGetViewports>("RSGetViewports") &&
		                ContextHook<25, SetShaderResources<kVS>>("VSSetShaderResources") &&
		                ContextHook<8, SetShaderResources<kPS>>("PSSetShaderResources") &&
		                ContextHook<67, SetShaderResources<kCS>>("CSSetShaderResources") &&
		                ContextHook<7, SetConstantBuffers<kVS>>("VSSetConstantBuffers") &&
		                ContextHook<16, SetConstantBuffers<kPS>>("PSSetConstantBuffers") &&
		                ContextHook<71, SetConstantBuffers<kCS>>("CSSetConstantBuffers") &&
		                ContextHook<46, CopySubresourceRegion>("CopySubresourceRegion") &&
		                ContextHook<47, CopyResource>("CopyResource");
		done = ok ? 1 : 2;
		if (ok)
			logger::info("[ReverseZ] 17 context hooks installed (depth state/bias/viewport/clear, read-backs, SRV/b12 records, copies)");
		return ok;
	}

	// Converts every target or none (two phases: build all, then swap): a half-converted set would break the engine's
	// depth copies (CopyResource between targets needs equal formats).
	bool ConvertDepthTargets()
	{
		auto* renderer = RE::BSGraphics::Renderer::GetSingleton();
		auto* device = D3D::device;
		struct Built
		{
			int                                                     index;
			ComPtr<ID3D11Texture2D>                                 texture;
			std::array<ComPtr<ID3D11DepthStencilView>, 8>           views, readOnly;
			ComPtr<ID3D11ShaderResourceView>                        depth, stencil;
		};
		std::vector<Built> built;
		const auto floatFormat = [](DXGI_FORMAT f) {
			switch (f) {
			case DXGI_FORMAT_R24G8_TYPELESS:
				return DXGI_FORMAT_R32G8X24_TYPELESS;
			case DXGI_FORMAT_D24_UNORM_S8_UINT:
				return DXGI_FORMAT_D32_FLOAT_S8X24_UINT;
			case DXGI_FORMAT_R24_UNORM_X8_TYPELESS:
				return DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS;
			case DXGI_FORMAT_X24_TYPELESS_G8_UINT:
				return DXGI_FORMAT_X32_TYPELESS_G8X24_UINT;
			default:
				return f;
			}
		};
		for (int i = 0; i < kTargetCount; ++i) {
			auto& data = renderer->GetDepthStencilData().depthStencils[kTargets[i]];
			auto* texture = d3d_cast<ID3D11Texture2D>(data.texture);
			if (!texture) {
				logger::debug("[ReverseZ] depth target {} not allocated", static_cast<int>(kTargets[i]));
				continue;
			}
			D3D11_TEXTURE2D_DESC desc{};
			texture->GetDesc(&desc);
			if (desc.Format != DXGI_FORMAT_R24G8_TYPELESS) {
				g_status = std::format("depth target {} has format {}, expected R24G8_TYPELESS", static_cast<int>(kTargets[i]), static_cast<int>(desc.Format));
				return false;
			}
			Built b{ i };
			desc.Format = DXGI_FORMAT_R32G8X24_TYPELESS;
			bool ok = SUCCEEDED(device->CreateTexture2D(&desc, nullptr, &b.texture));
			for (int v = 0; v < 8 && ok; ++v) {
				for (auto [src, dst] : { std::pair{ data.views[v], std::addressof(b.views[v]) }, std::pair{ data.readOnlyViews[v], std::addressof(b.readOnly[v]) } }) {
					if (!src || !ok)
						continue;
					D3D11_DEPTH_STENCIL_VIEW_DESC d{};
					d3d_cast<ID3D11DepthStencilView>(src)->GetDesc(&d);
					d.Format = floatFormat(d.Format);
					ok = SUCCEEDED(device->CreateDepthStencilView(b.texture.Get(), &d, dst->GetAddressOf()));
				}
			}
			for (auto [src, dst] : { std::pair{ data.depthSRV, std::addressof(b.depth) }, std::pair{ data.stencilSRV, std::addressof(b.stencil) } }) {
				if (!src || !ok)
					continue;
				D3D11_SHADER_RESOURCE_VIEW_DESC d{};
				d3d_cast<ID3D11ShaderResourceView>(src)->GetDesc(&d);
				d.Format = floatFormat(d.Format);
				ok = SUCCEEDED(device->CreateShaderResourceView(b.texture.Get(), &d, dst->GetAddressOf()));
			}
			if (!ok) {
				g_status = std::format("float depth for target {} could not be created", static_cast<int>(kTargets[i]));
				return false;
			}
			built.push_back(std::move(b));
		}
		if (built.empty() || built.front().index != 0) {
			g_status = "main depth target missing";
			return false;
		}

		// phase 2: swap into the engine tables (the engine owns the new references from here)
		g_dsvs.clear();
		for (auto& t : g_targets)
			t = Target{};
		const auto swap = [](auto*& a_slot, auto& a_new) {
			if (!a_slot)
				return;
			reinterpret_cast<IUnknown*>(a_slot)->Release();
			a_slot = reinterpret_cast<std::remove_reference_t<decltype(a_slot)>>(a_new.Detach());
		};
		for (auto& b : built) {
			auto& data = renderer->GetDepthStencilData().depthStencils[kTargets[b.index]];
			for (int v = 0; v < 8; ++v) {
				swap(data.views[v], b.views[v]);
				swap(data.readOnlyViews[v], b.readOnly[v]);
				if (data.views[v])
					g_dsvs[d3d_cast<ID3D11DepthStencilView>(data.views[v])] = { b.index, true };
				if (data.readOnlyViews[v])
					g_dsvs[d3d_cast<ID3D11DepthStencilView>(data.readOnlyViews[v])] = { b.index, false };
			}
			swap(data.depthSRV, b.depth);
			swap(data.stencilSRV, b.stencil);
			swap(data.texture, b.texture);
			g_targets[b.index].texture = d3d_cast<ID3D11Texture2D>(data.texture);
			g_targets[b.index].srv = d3d_cast<ID3D11ShaderResourceView>(data.depthSRV);
			logger::info("[ReverseZ] depth target {} converted to D32_FLOAT_S8X24_UINT", static_cast<int>(kTargets[b.index]));
		}
		for (auto& st : g_stages)
			st = StageState{};
		return true;
	}

	// mirror shader + PerFrame copy buffer; the Create hook may run inside InitD3D, before Feature::SetupAll
	void EnsureGpu()
	{
		if (!D3D::device || !D3D::context)
			D3D::Capture();
		if (!D3D::device)
			return;
		if (!g_mirrorCS)
			g_mirrorCS = PostProcess::CompileCS("ReverseZ/ForwardDepthCS.hlsl");
		if (!g_stdCB) {
			D3D11_BUFFER_DESC desc{ static_cast<UINT>(kFrameBytes), D3D11_USAGE_DYNAMIC, D3D11_BIND_CONSTANT_BUFFER, D3D11_CPU_ACCESS_WRITE, 0, 0 };
			D3D::device->CreateBuffer(&desc, nullptr, &g_stdCB);
		}
	}

	// BSShaderRenderTargets::Create (Bottled hook site): the engine just allocated its depth targets
	struct BSShaderRenderTargets_Create
	{
		static void thunk()
		{
			func();
			if (!g_latched)
				return;
			EnsureGpu();
			if (!D3D::device || !D3D::context) {
				g_status = "device not captured";
			} else if (!g_mirrorCS) {
				g_status = "ReverseZ/ForwardDepthCS.hlsl failed to compile";
			} else if (!g_stdCB) {
				g_status = "PerFrame copy buffer could not be created";
			} else if (!InstallContextHooks()) {
				g_status = "a D3D11 context hook failed";
			} else if (ConvertDepthTargets()) {
				g_active = true;
				g_status = "active";
				logger::info("[ReverseZ] active: reversed float depth, forward mirrors for vanilla and LiteShaders readers");
				return;
			}
			g_active = false;
			logger::error("[ReverseZ] inactive: {}", g_status);
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	void ReverseZFeature::DrawSettings()
	{
		ImGui::TextWrapped("Reversed floating-point depth buffer: removes distant z-fighting (LOD flicker). Needs a game restart; "
						   "while active every forward shader class is replaced (the class switches are ignored).");
		ImGui::Text("Status: %s", g_status.c_str());
		if (enabled != g_latched)
			ImGui::TextColored({ 1.0f, 0.7f, 0.2f, 1.0f }, "Restart the game to apply.");
	}
}

namespace ReverseZ
{
	void Install(bool a_shaderHooks)
	{
		auto& self = Self();
		if (!self.enabled) {
			logger::info("[ReverseZ] inactive: off in the settings");
			return;
		}
		if (!a_shaderHooks || !Config::Get().replaceShaders) {
			g_status = "vanilla shader replacement unavailable or off at startup";
			logger::warn("[ReverseZ] inactive: {}", g_status);
			return;
		}
		const auto detour = [](const char* a_name, REL::RelocationID a_id, auto a_install) {
			const bool ok = a_install(a_id);
			logger::info("[ReverseZ] detour {} at base+{:#x}: {}", a_name, a_id.address() - REL::Module::get().base(), ok ? "ok" : "FAILED");
			return ok;
		};
		const bool ok =
			detour("BSGraphics::State::BuildCameraStateData", REL::RelocationID(75711, 77520), [](auto id) { return hook::detour<BuildCameraStateData>(id); }) &&
			detour("BSGraphics::State::SetCameraData", REL::RelocationID(75694, 77503), [](auto id) { return hook::detour<SetCameraData>(id); }) &&
			detour("BSShaderRenderTargets::Create", REL::RelocationID(100458, 107175), [](auto id) { return hook::detour<BSShaderRenderTargets_Create>(id); });
		if (!ok) {
			g_status = "an engine detour failed";
			logger::error("[ReverseZ] inactive: {}", g_status);
			return;  // installed ones stay inert (g_latched / g_active false)
		}
		REL::Relocation<std::uintptr_t> effectVtbl{ RE::VTABLE_BSEffectShader[0] };
		BSEffectShader_SetupGeometry::func = effectVtbl.write_vfunc(0x6, BSEffectShader_SetupGeometry::thunk);
		g_latched = true;
		g_status = "waiting for the render targets";
		logger::info("[ReverseZ] latched on: depth targets convert when the renderer creates them");
	}

	bool Active() { return g_active; }

	bool RequiresClass(RE::BSShader::Type a_type)
	{
		using T = RE::BSShader::Type;
		switch (a_type) {
		case T::Lighting:
		case T::Grass:
		case T::Sky:
		case T::Water:
		case T::BloodSplatter:
		case T::Effect:
		case T::Particle:
		case T::DistantTree:
		case T::Utility:
			return true;
		default:
			return false;
		}
	}

	void BeforeDraw(bool a_compute, bool a_aware, bool a_imageSpace)
	{
		g_lastAware = a_aware;
		if (!g_active)
			return;
		if (a_compute) {
			ApplyStage(kCS, true);
			return;
		}
		// (0.23.x first-person depth overrides removed in 0.25.1: the hands' prepass failed on a stale pixel shader,
		// fixed in Hooks.cpp 0.24.7, not on Reverse-Z depth; Bottled has no first-person special case either)
		// rasterizing into reversed depth needs the reversed PerFrame; ImageSpace passes only read depth
		const bool forward = !a_aware && (a_imageSpace || !ShouldFlip());
		ApplyStage(kVS, forward);
		ApplyStage(kPS, forward);
		if (g_boundTarget >= 0 && g_boundWritable)
			g_targets[g_boundTarget].dirty = true;  // this draw may write it
	}

	// DebugQuery detail: what the VS sees (PerFrame b12, camera matrix / position) plus stencil and raster state
	std::string DrawExtra(const D3D11_DEPTH_STENCIL_DESC& a_req)
	{
		ID3D11Buffer* vsCB = nullptr;
		D3D::context->VSGetConstantBuffers(12, 1, &vsCB);
		const char* kind = !vsCB ? "none" : vsCB == EnginePerFrame() ? "engine" : vsCB == g_stdCB.Get() ? "standardized" : "other";
		if (vsCB)
			vsCB->Release();
		const auto* f = reinterpret_cast<const float*>(g_lastUpload.data());
		std::string vp;
		for (int i = 0; i < 16; ++i)
			vp += std::format("{}{:.5g}", i ? (i % 4 ? " " : " | ") : "", f[32 + i]);  // CameraViewProj c8
		D3D11_RASTERIZER_DESC r{ D3D11_FILL_SOLID, D3D11_CULL_BACK, FALSE, 0, 0.0f, 0.0f, TRUE, FALSE, FALSE, FALSE };
		ID3D11RasterizerState* rs = nullptr;
		D3D::context->RSGetState(&rs);  // read-back hook: the requested state
		if (rs) {
			rs->GetDesc(&r);
			rs->Release();
		}
		// what the GPU really has bound (original getters: the hooked ones answer with the requested state)
		D3D11_DEPTH_STENCIL_DESC ad{};
		ID3D11DepthStencilState* ads = nullptr;
		UINT                     aref = 0;
		OMGetDepthStencilState::func(D3D::context, &ads, &aref);
		if (ads) {
			ads->GetDesc(&ad);
			ads->Release();
		}
		D3D11_RASTERIZER_DESC  ar{};
		ID3D11RasterizerState* ars = nullptr;
		RSGetState::func(D3D::context, &ars);
		if (ars) {
			ars->GetDesc(&ar);
			ars->Release();
		}
		UINT           avpCount = 1;
		D3D11_VIEWPORT avp{};
		RSGetViewports::func(D3D::context, &avpCount, &avp);
		ID3D11DepthStencilView* adsv = nullptr;
		D3D::context->OMGetRenderTargets(0, nullptr, &adsv);
		int adsvTarget = adsv ? -2 : -1;  // -2: a depth view that is none of the converted targets
		if (adsv) {
			ComPtr<ID3D11Resource> res;
			adsv->GetResource(&res);
			for (int t = 0; t < kTargetCount; ++t)
				if (g_targets[t].texture && res.Get() == g_targets[t].texture)
					adsvTarget = t;
			D3D11_DEPTH_STENCIL_VIEW_DESC dd{};
			adsv->GetDesc(&dd);
			if (dd.Flags & D3D11_DSV_READ_ONLY_DEPTH)
				adsvTarget += 100;  // read-only depth view
			adsv->Release();
		}
		ComPtr<ID3D11VertexShader> avs;
		ComPtr<ID3D11PixelShader>  aps;
		D3D::context->VSGetShader(&avs, nullptr, nullptr);
		D3D::context->PSGetShader(&aps, nullptr, nullptr);
		const auto actual = std::format("\n      GPU-bound: VS {} PS {} | dsv target {} |", static_cast<void*>(avs.Get()), static_cast<void*>(aps.Get()), adsvTarget) + std::format(" depth enable {} write {} func {} stencil {} | vp [{:.4f},{:.4f}] {}x{} | cull {} clip {} scissor {} bias {} slope {} clamp {}",
			ad.DepthEnable, static_cast<int>(ad.DepthWriteMask), static_cast<int>(ad.DepthFunc), ad.StencilEnable, avp.MinDepth, avp.MaxDepth,
			avp.Width, avp.Height, static_cast<int>(ar.CullMode), ar.DepthClipEnable, ar.ScissorEnable, ar.DepthBias, ar.SlopeScaledDepthBias, ar.DepthBiasClamp);
		return actual + std::format("\n      aware {} | VS b12 {} uploads {} | stencil {} func {} ref {} | cull {} ccw {} clip {} | PerFrame posAdjust {:.4g} {:.4g} {:.4g} | viewProj {}",
			g_lastAware, kind, g_uploads, a_req.StencilEnable, static_cast<int>(a_req.FrontFace.StencilFunc), g_stencilRef, static_cast<int>(r.CullMode),
			r.FrontCounterClockwise, r.DepthClipEnable, f[160], f[161], f[162], vp);
	}

	std::string DrawState(bool& a_firstPersonRange)
	{
		a_firstPersonRange = g_viewportCount > 0 && g_requestedViewports[0].MinDepth == 0.0f && g_requestedViewports[0].MaxDepth < 0.999f;
		if (!g_active)
			return "reverse-z off";
		D3D11_DEPTH_STENCIL_DESC req{}, bound{};
		if (g_requestedState)
			g_requestedState->GetDesc(&req);
		if (auto* b = g_boundState)
			b->GetDesc(&bound);
		const auto vp = g_viewportCount > 0 ? g_requestedViewports[0] : D3D11_VIEWPORT{};
		return std::format("target {} writable {} flip {} proj-reversed {} vp [{:.4f},{:.4f}] depth req enable {} write {} func {} | bound func {} write {}{}",
			g_boundTarget, g_boundWritable, ShouldFlip(), g_projectionReversed, vp.MinDepth, vp.MaxDepth, req.DepthEnable,
			static_cast<int>(req.DepthWriteMask), static_cast<int>(req.DepthFunc), static_cast<int>(bound.DepthFunc),
			static_cast<int>(bound.DepthWriteMask), "") + DrawExtra(req);
	}

	std::string DescribeSRV(ID3D11ShaderResourceView* a_view)
	{
		bool      mirror = false;
		const int t = TargetOfSRV(a_view, mirror);
		if (t < 0)
			return {};
		return std::format("depth {} {}{}", static_cast<int>(kTargets[t]), mirror ? "mirror" : "native", g_targets[t].dirty ? " (dirty)" : "");
	}

	bool IsReversedView(ID3D11ShaderResourceView* a_view)
	{
		bool mirror = false;
		return g_active && a_view && TargetOfSRV(a_view, mirror) >= 0 && !mirror;
	}

	void Abandon(std::string_view a_reason)
	{
		if (!g_active)
			return;
		g_active = false;  // every reversal path checks it: standard projection, depth tests and clears on the float targets
		g_latched = false;  // a later BSShaderRenderTargets::Create must not convert again (review M-3)
		g_status = std::format("inactive: {}", a_reason);
		logger::error("[ReverseZ] {}", g_status);
	}

	ID3D11ShaderResourceView* ForwardDepth(ID3D11ShaderResourceView* a_engineDepth)
	{
		if (!g_active || !a_engineDepth)
			return a_engineDepth;
		bool      mirror = false;
		const int t = TargetOfSRV(a_engineDepth, mirror);
		if (t < 0 || mirror)
			return a_engineDepth;
		auto* view = Mirror(t);
		return view ? view : a_engineDepth;
	}

	ID3D11Buffer* ForwardPerFrame(ID3D11Buffer* a_enginePerFrame)
	{
		if (!g_active || !g_stdValid)
			return a_enginePerFrame;
		UploadStd();
		return g_stdCB.Get();
	}

	void OnPerFrameUnmap(void* a_mapped)
	{
		if (!g_active || !a_mapped)
			return;
		std::array<std::uint8_t, kFrameBytes> frame;
		std::memcpy(frame.data(), a_mapped, kFrameBytes);
		// Bottled FixupMappedFrameBuffer: a standard projection uploaded while a reversed pass is set up
		if (g_reversalActive.load(std::memory_order_relaxed) && g_projectionReversed && UploadedPerspective(Reg(frame.data(), 4)) &&
			!UploadedReversed(Reg(frame.data(), 4))) {
			static bool logged = false;
			if (!std::exchange(logged, true))
				logger::info("[ReverseZ] reversing an uploaded standard projection for a reversed pass");
			FlipPerFrame(frame.data(), false);
			std::memcpy(a_mapped, frame.data(), kFrameBytes);
		}
		g_lastUpload = frame;
		++g_uploads;
		g_stdData = frame;
		Standardize(g_stdData.data());
		g_stdDirty = true;
		g_stdValid = true;
	}

	void Standardize(void* a_perFrame)
	{
		auto* frame = static_cast<std::uint8_t*>(a_perFrame);
		if (g_active && frame && UploadedReversed(Reg(frame, 4)))
			FlipPerFrame(frame, true);
	}

	void ClearSkyDepthBias()
	{
		if (!g_active || !g_projectionReversed)
			return;
		auto* ss = RE::BSGraphics::RendererShadowState::GetSingleton();
		auto& rd = ss->GetRuntimeData();
		if (rd.rasterStateDepthBiasMode == 0)
			return;
		rd.rasterStateDepthBiasMode = 0;
		rd.stateUpdateFlags.set(RE::BSGraphics::ShaderFlags::DIRTY_RASTER_DEPTH_BIAS);
	}
}
