// ERGIVolume.cpp: ER GI Volume (docs/ER_GI_VOLUME_DESIGN.md, plan docs/superpowers/plans/2026-12-04-er-gi-volume.md).
// What: a camera-centred irradiance volume (L1 SH per colour channel) holding one bounce of light: point lights from
// Light Limit Fix (LightLimitFixGI.h) and the sun's ground bounce. The replaced Lighting / RunGrass PS read it at
// t24-t29 (static R, G, B, then moving-light R, G, B) and b13 GI* (LiteShaders/LiteParams.hlsli, offset 368).
// Why: vanilla ambient is one flat colour per cell; the volume gives torch-lit rooms and sunlit ground their bounce.
// Concept from Elden Ring GXGiVolume (L1 SH, toroidal scroll, time-sliced update); no ER code.
// Off by default. Python reference of the CPU logic: tools/test_er_gi_math.py (same names).
#include "Features/ERGIVolume.h"
#include "Features/LightLimitFixGI.h"

#include "D3D.h"
#include "Feature.h"
#include "SharedData.h"

#include <imgui.h>

bool LLFActive();  // Features/LightLimitFix.cpp: LLF hooks in, enabled, Lighting replaced

namespace
{
	// ---- volume layout (plan Global Constraints) ----
	using Int3 = std::array<int, 3>;
	constexpr std::size_t kParamsOffset = 368;  // LiteParams.hlsli GIEyeMod .. GIMisc
	constexpr Int3        kDims{ 128, 128, 64 };  // static volume, 32-unit cells (4096 x 4096 x 2048)
	constexpr float       kCell = 32.0f;
	constexpr Int3        kDynDims{ 64, 64, 32 };  // moving-light volume, same extent
	constexpr float       kDynCell = 64.0f;

	// ---- scroll logic (tools/test_er_gi_math.py origin_cell / exposed_count / needs_clear) ----
	// World cell index of the volume's min corner: the volume is centred on the eye's cell.
	Int3 OriginCell(const double a_eye[3], const Int3& a_dims, double a_cell)
	{
		Int3 o{};
		for (int i = 0; i < 3; ++i)
			o[i] = static_cast<int>(std::floor(a_eye[i] / a_cell)) - a_dims[i] / 2;
		return o;
	}

	// Cells inside the new volume that were outside the old one (recomputed in the frame they appear, no blend).
	std::int64_t ExposedCount(const Int3& a_old, const Int3& a_new, const Int3& a_dims)
	{
		std::int64_t overlap = 1, total = 1;
		for (int i = 0; i < 3; ++i) {
			overlap *= std::max(0, std::min(a_old[i], a_new[i]) + a_dims[i] - std::max(a_old[i], a_new[i]));
			total *= a_dims[i];
		}
		return total - overlap;
	}

	// A jump of more than half the volume on any axis is a teleport: clear everything.
	bool NeedsClear(const Int3& a_old, const Int3& a_new, const Int3& a_dims)
	{
		for (int i = 0; i < 3; ++i)
			if (std::abs(a_new[i] - a_old[i]) > a_dims[i] / 2)
				return true;
		return false;
	}

	// Input bits (1 point lights via LLF, 2 sun bounce) and the menu status.
	enum InputBits : std::uint32_t
	{
		kInputPoint = 1,
		kInputSun = 2,
	};
	std::pair<std::uint32_t, const char*> InputStatus(bool a_llf, bool a_sun)
	{
		const std::uint32_t bits = (a_llf ? kInputPoint : 0) | (a_sun ? kInputSun : 0);
		switch (bits) {
		case kInputPoint | kInputSun:
			return { bits, "active" };
		case kInputPoint:
			return { bits, "point lights only" };
		case kInputSun:
			return { bits, "sun only" };
		default:
			return { bits, "inactive: no Light Limit Fix lights and no sun bounce input" };
		}
	}

	// Positive modulo in double (float loses the fraction far from the origin), as float for the shader.
	std::array<float, 3> EyeMod(const double a_eye[3], const Int3& a_dims, double a_cell)
	{
		std::array<float, 3> m{};
		for (int i = 0; i < 3; ++i) {
			const double size = a_dims[i] * a_cell;
			m[i] = static_cast<float>(a_eye[i] - std::floor(a_eye[i] / size) * size);
		}
		return m;
	}

	// ---- GPU resources ----
	struct Volume
	{
		ComPtr<ID3D11Texture3D>           res;
		ComPtr<ID3D11ShaderResourceView>  srv;
		ComPtr<ID3D11UnorderedAccessView> uav;
	};

	Volume MakeVolume(const Int3& a_dims)
	{
		Volume v;
		const D3D11_TEXTURE3D_DESC desc{ static_cast<UINT>(a_dims[0]), static_cast<UINT>(a_dims[1]), static_cast<UINT>(a_dims[2]), 1,
			DXGI_FORMAT_R16G16B16A16_FLOAT, D3D11_USAGE_DEFAULT, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS, 0, 0 };
		if (FAILED(D3D::device->CreateTexture3D(&desc, nullptr, &v.res)) || FAILED(D3D::device->CreateShaderResourceView(v.res.Get(), nullptr, &v.srv)) ||
			FAILED(D3D::device->CreateUnorderedAccessView(v.res.Get(), nullptr, &v.uav)))
			throw std::runtime_error(std::format("ER GI volume {}x{}x{} creation failed", a_dims[0], a_dims[1], a_dims[2]));
		return v;
	}

	// GPU time of the feature's passes: timestamp pairs in a ring, read 3 frames later without stalling.
	struct GpuTimer
	{
		struct Slot
		{
			ComPtr<ID3D11Query> disjoint, begin, end;
			bool                pending = false;
		};
		std::array<Slot, 4> ring;
		std::size_t         cur = 0;
		float               ms = 0.0f;

		void Begin()
		{
			auto& s = ring[cur];
			if (!s.disjoint) {
				D3D11_QUERY_DESC d{ D3D11_QUERY_TIMESTAMP_DISJOINT, 0 };
				D3D::device->CreateQuery(&d, &s.disjoint);
				d.Query = D3D11_QUERY_TIMESTAMP;
				D3D::device->CreateQuery(&d, &s.begin);
				D3D::device->CreateQuery(&d, &s.end);
			}
			if (s.disjoint && s.begin && s.end) {
				D3D::context->Begin(s.disjoint.Get());
				D3D::context->End(s.begin.Get());
			}
		}

		void End()
		{
			auto& s = ring[cur];
			if (!s.disjoint || !s.begin || !s.end)
				return;
			D3D::context->End(s.end.Get());
			D3D::context->End(s.disjoint.Get());
			s.pending = true;
			cur = (cur + 1) % ring.size();
			Read(ring[cur]);  // the oldest slot, about to be reused
		}

		void Read(Slot& a_s)
		{
			if (!a_s.pending)
				return;
			a_s.pending = false;
			D3D11_QUERY_DATA_TIMESTAMP_DISJOINT dj{};
			UINT64                              t0 = 0, t1 = 0;
			constexpr UINT                      flags = D3D11_ASYNC_GETDATA_DONOTFLUSH;
			if (D3D::context->GetData(a_s.disjoint.Get(), &dj, sizeof(dj), flags) == S_OK && !dj.Disjoint && dj.Frequency &&
				D3D::context->GetData(a_s.begin.Get(), &t0, sizeof(t0), flags) == S_OK && D3D::context->GetData(a_s.end.Get(), &t1, sizeof(t1), flags) == S_OK)
				ms = static_cast<float>(static_cast<double>(t1 - t0) * 1000.0 / static_cast<double>(dj.Frequency));
		}
	};

	bool MenuOpen(std::string_view a_name)
	{
		auto* ui = RE::UI::GetSingleton();
		return ui && ui->IsMenuOpen(a_name);
	}
}

class ERGIVolumeFeature final : public Feature
{
public:
	ERGIVolumeFeature() { enabled = false; }  // opt-in until tested in game

	std::string_view Id() const override { return "ERGIVolume"; }
	std::string_view DisplayName() const override { return "Elden Ring GI Volume"; }

	// ---- settings (plan Global Constraints; tools/test_er_gi_math.py DEFAULTS / RANGES) ----
	struct Settings
	{
		float strength = 1.0f;
		float pointBounce = 0.35f;
		float ambientShare = 0.5f;  // BounceAmbientShare
		float sunBounce = 1.0f;
		float groundAlbedo[3]{ 0.25f, 0.25f, 0.25f };
		float ambientReplace = 0.0f;
		int   updateSlices = 8;
		int   debugView = 0;  // 0 off, 1 GI only, 2 point only, 3 sun only, 4 volume slice
	} settings;

	void LoadSettings(const nlohmann::json& a_j) override
	{
		auto& s = settings;
		s.strength = a_j.value("strength", s.strength);
		s.pointBounce = a_j.value("pointBounce", s.pointBounce);
		s.ambientShare = a_j.value("ambientShare", s.ambientShare);
		s.sunBounce = a_j.value("sunBounce", s.sunBounce);
		if (auto it = a_j.find("groundAlbedo"); it != a_j.end() && it->is_array() && it->size() == 3)
			for (int i = 0; i < 3; ++i)
				if ((*it)[i].is_number())
					s.groundAlbedo[i] = (*it)[i].get<float>();
		s.ambientReplace = a_j.value("ambientReplace", s.ambientReplace);
		s.updateSlices = a_j.value("updateSlices", s.updateSlices);
		s.debugView = a_j.value("debugView", s.debugView);
	}

	void SaveSettings(nlohmann::json& a_j) const override
	{
		const auto& s = settings;
		a_j["strength"] = s.strength;
		a_j["pointBounce"] = s.pointBounce;
		a_j["ambientShare"] = s.ambientShare;
		a_j["sunBounce"] = s.sunBounce;
		a_j["groundAlbedo"] = { s.groundAlbedo[0], s.groundAlbedo[1], s.groundAlbedo[2] };
		a_j["ambientReplace"] = s.ambientReplace;
		a_j["updateSlices"] = s.updateSlices;
		a_j["debugView"] = s.debugView;
	}

	// tools/test_er_gi_math.py sanitize: NaN / inf keep the default, everything else is clamped
	void Sanitize() override
	{
		auto&          s = settings;
		const Settings d{};
		auto clamp = [](auto& v, auto def, auto lo, auto hi) { v = std::isfinite(static_cast<double>(v)) ? std::clamp(v, lo, hi) : def; };
		clamp(s.strength, d.strength, 0.0f, 4.0f);
		clamp(s.pointBounce, d.pointBounce, 0.0f, 4.0f);
		clamp(s.ambientShare, d.ambientShare, 0.0f, 1.0f);
		clamp(s.sunBounce, d.sunBounce, 0.0f, 4.0f);
		for (int i = 0; i < 3; ++i)
			clamp(s.groundAlbedo[i], d.groundAlbedo[i], 0.0f, 1.0f);
		clamp(s.ambientReplace, d.ambientReplace, 0.0f, 1.0f);
		clamp(s.updateSlices, d.updateSlices, 1, 64);
		clamp(s.debugView, d.debugView, 0, 4);
	}

	void DrawSettings() override
	{
		auto& s = settings;
		bool  changed = false;
		if (ImGui::Button("Reset to defaults")) {
			s = Settings{};
			changed = true;
		}
		ImGui::TextWrapped("One bounce of diffuse light from a volume around the camera: torch and lamp light bouncing off "
						   "walls and floors (needs Light Limit Fix), and sunlight bouncing off the ground outdoors.");
		ImGui::Text("Status: %s", status);
		ImGui::Text("Lights seen: %zu   rooms: %zu (%s)%s", LLFGI::Lights().size(), LLFGI::Rooms().size(),
			LLFGI::RoomsVerified() ? "verified" : "unverified: portal-strict lights skipped",
			LLFGI::RoomsDropped() ? std::format(", {} past the 128 cap", LLFGI::RoomsDropped()).c_str() : "");
		ImGui::Text("GPU: %.3f ms", timer.ms);
		changed |= ImGui::SliderFloat("Strength", &s.strength, 0.0f, 4.0f, "%.2f");
		changed |= ImGui::SliderFloat("Point light bounce", &s.pointBounce, 0.0f, 4.0f, "%.2f");
		changed |= ImGui::SliderFloat("Bounce ambient share", &s.ambientShare, 0.0f, 1.0f, "%.2f");
		changed |= ImGui::SliderFloat("Sun bounce", &s.sunBounce, 0.0f, 4.0f, "%.2f");
		changed |= ImGui::ColorEdit3("Ground albedo", s.groundAlbedo);
		changed |= ImGui::SliderFloat("Ambient replace", &s.ambientReplace, 0.0f, 1.0f, "%.2f");
		changed |= ImGui::SliderInt("Update slices per frame", &s.updateSlices, 1, 64);
		static constexpr const char* kViews[] = { "Off", "GI only", "Point only", "Sun only", "Volume slice" };
		changed |= ImGui::Combo("Debug view", &s.debugView, kViews, IM_ARRAYSIZE(kViews));
		if (changed)
			Sanitize();
	}

	void DrawOverlayStats() override { ImGui::Text("ER GI Volume: %s, %.3f ms", status, timer.ms); }

	void ShaderDefines(std::vector<std::pair<std::string, std::string>>& a_out) const override { a_out.emplace_back("LS_ER_GI", "1"); }

	void SetupResources() override
	{
		BindZero();
		PushParams(false);
		const auto& s = settings;
		logger::info("[{}] setup: static {}x{}x{} @ {:.0f} units ({} MB), moving {}x{}x{} @ {:.0f} units ({} MB); strength {:.2f} point {:.2f} "
					 "ambient share {:.2f} sun {:.2f} albedo {:.2f},{:.2f},{:.2f} ambient replace {:.2f} slices {} debug view {}",
			Id(), kDims[0], kDims[1], kDims[2], kCell, 3 * kDims[0] * kDims[1] * kDims[2] * 8 / (1024 * 1024), kDynDims[0], kDynDims[1], kDynDims[2],
			kDynCell, 3 * kDynDims[0] * kDynDims[1] * kDynDims[2] * 8 / (1024 * 1024), s.strength, s.pointBounce, s.ambientShare, s.sunBounce,
			s.groundAlbedo[0], s.groundAlbedo[1], s.groundAlbedo[2], s.ambientReplace, s.updateSlices, s.debugView);
	}

	void ResetHistory() override { clearPending = true; }

	bool UsesPrepass() const override { return true; }
	int  PrepassOrder() const override { return 10; }  // after LLF (order 0), whose light list this reads

	void FrameBoundary() override
	{
		++frame;
		if (MenuOpen(RE::LoadingMenu::MENU_NAME))
			clearPending = true;  // new cell: the old bounce is somewhere else
		// strength 0 until this frame's Prepass ran (b13 is uploaded at the first draw; Prepass flushes its own values)
		PushParams(false);
		if (!enabled && statics[0].res) {
			BindZero();
			statics = {};
			movings = {};
			originValid = false;
			clearPending = true;
			SetStatus("off");
		}
	}

	void Prepass() override
	{
		try {
			Run();
		} catch (...) {
			// Fail() follows (Feature::PrepassAll): the PS must not keep reading a half-written volume
			BindZero();
			PushParams(false);
			throw;
		}
	}

	bool Active() const { return enabled && !failed && lastRunFrame == frame; }

	std::vector<std::string> DebugLines() const
	{
		std::vector<std::string> out;
		out.push_back(std::format("  status: {} (enabled {} failed {}), inputs {} (1 point, 2 sun)", status, enabled, failed, inputBits));
		out.push_back(std::format("  origin cell {},{},{} eye mod {:.1f},{:.1f},{:.1f}; exposed cells last frame {}, clears {}", originCell[0],
			originCell[1], originCell[2], eyeMod[0], eyeMod[1], eyeMod[2], exposedCells, clears));
		out.push_back(std::format("  LLF lights {}, rooms {} ({}), rooms dropped {}; GPU {:.3f} ms", LLFGI::Lights().size(), LLFGI::Rooms().size(),
			LLFGI::RoomsVerified() ? "verified" : "unverified", LLFGI::RoomsDropped(), timer.ms));
		return out;
	}

private:
	void Run()
	{
		EnsureResources();  // throws -> Fail
		const auto [bits, why] = InputStatus(LLFActive(), SunInput());
		inputBits = bits;
		SetStatus(why);
		if (!bits) {
			BindZero();  // every term off: the PS reads zeros, b13 strength stays 0
			return;
		}

		double eye[3]{};
		float  posAdjust[4]{};
		if (SharedData::PerFrameSnapshot(640, posAdjust, sizeof(posAdjust))) {  // FrameBuffer CameraPosAdjust (c40), like LLF
			std::copy_n(posAdjust, 3, eye);
		} else {
			const auto e = RE::BSGraphics::RendererShadowState::GetSingleton()->GetRuntimeData().posAdjust.getEye();
			eye[0] = e.x, eye[1] = e.y, eye[2] = e.z;
		}

		// a new interior, or another worldspace: the old bounce belongs to another place (exterior cell crossings keep it)
		auto*       player = RE::PlayerCharacter::GetSingleton();
		auto*       cell = player ? player->GetParentCell() : nullptr;
		const void* space = cell && cell->IsInteriorCell() ? static_cast<const void*>(cell) : player ? static_cast<const void*>(player->GetWorldspace()) : nullptr;
		if (space != lastSpace)
			clearPending = true;
		lastSpace = space;

		const Int3 next = OriginCell(eye, kDims, kCell);
		if (!originValid || NeedsClear(originCell, next, kDims))
			clearPending = true;
		exposedCells = originValid && !clearPending ? ExposedCount(originCell, next, kDims) : 0;
		originCell = next;
		originValid = true;
		eyeMod = EyeMod(eye, kDims, kCell);
		dynEyeMod = EyeMod(eye, kDynDims, kDynCell);

		timer.Begin();
		if (clearPending) {
			constexpr FLOAT kZero[4]{};
			for (auto& v : statics)
				D3D::context->ClearUnorderedAccessViewFloat(v.uav.Get(), kZero);
			clearPending = false;
			++clears;
		}
		for (auto& v : movings) {  // rebuilt every frame (Task 5 injects; empty until then)
			constexpr FLOAT kZero[4]{};
			D3D::context->ClearUnorderedAccessViewFloat(v.uav.Get(), kZero);
		}
		timer.End();

		BindVolumes();
		PushParams(true);
		SharedData::FlushLiteParams();  // this frame's eye offset for this frame's draws
		lastRunFrame = frame;
	}

	// sun ground bounce input (exterior, sun capture available): wired in plan Task 6
	bool SunInput() const { return false; }

	void SetStatus(const char* a_status)
	{
		if (a_status != status)
			logger::debug("[{}] status: {}", Id(), a_status);
		status = a_status;
	}

	void PushParams(bool a_active)
	{
		const auto&                 s = settings;
		const std::array<float, 16> p{
			eyeMod[0], eyeMod[1], eyeMod[2], kCell,                                                                          // GIEyeMod
			a_active ? s.strength : 0.0f, s.ambientReplace, static_cast<float>(s.debugView), static_cast<float>(inputBits),  // GIParams
			dynEyeMod[0], dynEyeMod[1], dynEyeMod[2], kDynCell,                                                              // GIDynEyeMod
			s.pointBounce, s.ambientShare, s.sunBounce, 0.0f,                                                                // GIMisc
		};
		SharedData::SetLiteParams(p.data(), sizeof(p), kParamsOffset);
	}

	// 1x1x1 zero volume in all six slots: Load returns 0, so a missing input or an off feature adds nothing
	void BindZero()
	{
		if (!zero) {
			const std::uint16_t                texel[4]{};
			const D3D11_TEXTURE3D_DESC         desc{ 1, 1, 1, 1, DXGI_FORMAT_R16G16B16A16_FLOAT, D3D11_USAGE_IMMUTABLE, D3D11_BIND_SHADER_RESOURCE, 0, 0 };
			const D3D11_SUBRESOURCE_DATA       data{ texel, sizeof(texel), sizeof(texel) };
			ComPtr<ID3D11Texture3D>            tex;
			if (SUCCEEDED(D3D::device->CreateTexture3D(&desc, &data, &tex)))
				D3D::device->CreateShaderResourceView(tex.Get(), nullptr, &zero);
		}
		SharedData::SetERGIViews({ zero.Get(), zero.Get(), zero.Get(), zero.Get(), zero.Get(), zero.Get() });
	}

	void BindVolumes()
	{
		SharedData::SetERGIViews({ statics[0].srv.Get(), statics[1].srv.Get(), statics[2].srv.Get(), movings[0].srv.Get(), movings[1].srv.Get(),
			movings[2].srv.Get() });
	}

	void EnsureResources()
	{
		if (statics[0].res)
			return;
		BindZero();
		for (auto& v : statics)
			v = MakeVolume(kDims);
		for (auto& v : movings)
			v = MakeVolume(kDynDims);
		clearPending = true;
		originValid = false;
		logger::info("[{}] volumes created", Id());
	}

	std::array<Volume, 3>            statics, movings;  // R, G, B
	ComPtr<ID3D11ShaderResourceView> zero;
	GpuTimer                         timer;
	Int3                             originCell{};
	bool                             originValid = false;
	bool                             clearPending = true;
	std::uint32_t                    sliceCursor = 0;  // next static slab to re-update (plan Task 4)
	std::int64_t                     exposedCells = 0;
	std::uint64_t                    clears = 0;
	std::array<float, 3>             eyeMod{}, dynEyeMod{};
	std::uint32_t                    inputBits = 0;
	const void*                      lastSpace = nullptr;
	std::uint32_t                    frame = 0;
	std::uint32_t                    lastRunFrame = ~0u;
	const char*                      status = "waiting for the first world frame";
};

static Feature::Registrar<ERGIVolumeFeature> reg;

namespace ERGIVolume
{
	bool                     Active() { return Feature::Registrar<ERGIVolumeFeature>::instance.Active(); }
	std::vector<std::string> DebugLines() { return Feature::Registrar<ERGIVolumeFeature>::instance.DebugLines(); }
}
