// ERGIVolume.cpp: ER GI Volume (docs/ER_GI_VOLUME_DESIGN.md, plan docs/superpowers/plans/2026-12-04-er-gi-volume.md).
// What: a camera-centred irradiance volume (L1 SH per colour channel) holding one bounce of light: point lights from
// Light Limit Fix (LightLimitFixGI.h) and the sun's ground bounce. The replaced Lighting / RunGrass PS read it at
// t24-t29 (static R, G, B, then moving-light R, G, B) and b13 GI* (LiteShaders/LiteParams.hlsli, offset 368).
// Why: vanilla ambient is one flat colour per cell; the volume gives torch-lit rooms and sunlit ground their bounce.
// Concept from Elden Ring GXGiVolume (L1 SH, toroidal scroll, time-sliced update); no ER code.
// Phase 2 (0.32.0): the sun bounce takes the ground's real colour from a top-down map gathered off the G-buffer after
// the deferred composite (GatherGround, LiteShaders/ERGI/ERGIGroundCS.hlsl); Particle / lit Effect read the volume.
// Off by default. Python reference of the CPU logic: tools/test_er_gi_math.py (same names).
#include "Features/ERGIVolume.h"
#include "Features/LightLimitFixGI.h"
#include "Features/LinearLighting.h"

#include "D3D.h"
#include "Deferred.h"
#include "Feature.h"
#include "PerfOverlay.h"
#include "PostProcess.h"
#include "ShaderCompiler.h"
#include "ShadowCapture.h"
#include "SharedData.h"

#include <imgui.h>

bool                                     LLFActive();  // Features/LightLimitFix.cpp: LLF hooks in, enabled, Lighting replaced
bool                                     Skylighting_CompositeActive();  // Features/Skylighting.cpp
std::array<ID3D11ShaderResourceView*, 3> Skylighting_CompositeSRVs();    // probes, coverage, zenith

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

	// phase 2 ground colour map: 128 x 128 RGBA16F, rgb = seen albedo x a, a = seen share (ERGIGroundCS.hlsl)
	struct GroundMap
	{
		ComPtr<ID3D11Texture2D>           res;
		ComPtr<ID3D11ShaderResourceView>  srv;
		ComPtr<ID3D11UnorderedAccessView> uav;
	};

	GroundMap MakeGroundMap()
	{
		GroundMap m;
		const D3D11_TEXTURE2D_DESC desc{ 128, 128, 1, 1, DXGI_FORMAT_R16G16B16A16_FLOAT, { 1, 0 }, D3D11_USAGE_DEFAULT,
			D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS, 0, 0 };
		if (FAILED(D3D::device->CreateTexture2D(&desc, nullptr, &m.res)) || FAILED(D3D::device->CreateShaderResourceView(m.res.Get(), nullptr, &m.srv)) ||
			FAILED(D3D::device->CreateUnorderedAccessView(m.res.Get(), nullptr, &m.uav)))
			throw std::runtime_error("ER GI ground colour map creation failed");
		return m;
	}

	// ---- injection inputs (LiteShaders/ERGI/ERGIInjectCS.hlsl; same layouts) ----
	constexpr std::uint32_t kMaxStaticLights = 256;
	constexpr std::uint32_t kFlagLightning = 1u << 5;  // LightLimitFix/Common.hlsli LightFlags
	constexpr std::uint32_t kFlagDisabled = 1u << 9;

	struct GPULight
	{
		float         position[3];  // relative to the volume's min corner
		float         radius;
		float         color[3];
		float         fade;
		std::uint32_t flags;
		std::uint32_t rooms[4];
		std::int32_t  localShadowIndex;
		float         pad[2];
	};
	static_assert(sizeof(GPULight) == 64);

	struct GPURoom
	{
		float         centre[3];  // relative to the volume's min corner
		std::uint32_t index;
		float         halfExtents[3];
		float         pad0;
		float         axes[3][4];  // box axes in world space, xyz + pad
	};
	static_assert(sizeof(GPURoom) == 80);

	struct alignas(16) InjectCB
	{
		std::int32_t  origin[4];     // xyz min corner world cell, w frame
		std::int32_t  oldOrigin[4];  // xyz last frame's min corner, w 1 = cleared
		float         params[4];     // point bounce, ambient share, cell size, update slices
		std::uint32_t counts[4];     // lights, rooms, rooms verified, local shadow cache bound
		float         cornerWS[4];   // min corner world position (GetLocalShadow eye), w terms (1 point, 2 sun)
		float         cornerMS[4];   // min corner minus the eye (zenith lookups), w sun bounce
		float         sunAlbedo[4];  // rgb ground albedo (the constant setting)
		std::int32_t  mapOrigin[4];  // xy ground colour map min column, z 1 = the map holds this place
	};
	static_assert(sizeof(InjectCB) == 128);

	// ground colour gather (LiteShaders/ERGI/ERGIGroundCS.hlsl GroundCB)
	constexpr int kGroundDims = 128;  // = the static volume's XY: one texel per 32-unit column
	struct alignas(16) GroundCB
	{
		std::int32_t mapOrigin[4];  // xy min column this gather writes, z 1 = cleared, w frame
		std::int32_t oldOrigin[4];  // xy min column the last gather wrote
		float        cornerMS[4];   // xy map min corner minus the eye, z cell size
	};
	static_assert(sizeof(GroundCB) == 48);

	// tools/test_er_gi_rooms.py select_static_lights: not disabled / lightning / moving, fade > 0, sphere touching the
	// volume box; brightest (luminance(color x fade) x radius^2) first, at most 256. Returns the number dropped.
	std::size_t SelectStaticLights(std::span<const LLFGI::GILight> a_lights, const double a_min[3], const double a_max[3], std::vector<const LLFGI::GILight*>& a_out)
	{
		constexpr std::uint32_t skip = kFlagDisabled | kFlagLightning | LLFGI::kLightFlagGIDynamic;
		a_out.clear();
		for (const auto& l : a_lights) {
			if ((l.flags & skip) || !(l.fade > 0.0f))
				continue;
			double d2 = 0.0;
			for (int i = 0; i < 3; ++i) {
				const double e = std::max({ a_min[i] - l.position[i], 0.0, l.position[i] - a_max[i] });
				d2 += e * e;
			}
			if (d2 < static_cast<double>(l.radius) * l.radius)
				a_out.push_back(&l);
		}
		auto weight = [](const LLFGI::GILight* a_l) {
			return (0.2126f * a_l->color[0] + 0.7152f * a_l->color[1] + 0.0722f * a_l->color[2]) * a_l->fade * a_l->radius * a_l->radius;
		};
		std::ranges::stable_sort(a_out, std::greater{}, weight);
		const std::size_t dropped = a_out.size() > kMaxStaticLights ? a_out.size() - kMaxStaticLights : 0;
		a_out.resize(a_out.size() - dropped);
		return dropped;
	}

	struct DynamicStructured
	{
		ComPtr<ID3D11Buffer>             buffer;
		ComPtr<ID3D11ShaderResourceView> srv;
	};

	// tools/test_er_gi_rooms.py select_dynamic_lights: GI-dynamic lights (not disabled / lightning, fade > 0), nearest to
	// the eye first, at most 16. Returns the number dropped.
	constexpr std::uint32_t kMaxDynamicLights = 16;
	std::size_t SelectDynamicLights(std::span<const LLFGI::GILight> a_lights, const double a_eye[3], std::vector<const LLFGI::GILight*>& a_out)
	{
		a_out.clear();
		for (const auto& l : a_lights)
			if ((l.flags & LLFGI::kLightFlagGIDynamic) && !(l.flags & (kFlagDisabled | kFlagLightning)) && l.fade > 0.0f)
				a_out.push_back(&l);
		auto dist2 = [&](const LLFGI::GILight* a_l) {
			double d = 0.0;
			for (int i = 0; i < 3; ++i)
				d += (a_l->position[i] - a_eye[i]) * (a_l->position[i] - a_eye[i]);
			return d;
		};
		std::ranges::stable_sort(a_out, std::less{}, dist2);
		const std::size_t dropped = a_out.size() > kMaxDynamicLights ? a_out.size() - kMaxDynamicLights : 0;
		a_out.resize(a_out.size() - dropped);
		return dropped;
	}

	DynamicStructured MakeDynamicStructured(UINT a_stride, UINT a_count)
	{
		DynamicStructured b;
		const D3D11_BUFFER_DESC desc{ a_stride * a_count, D3D11_USAGE_DYNAMIC, D3D11_BIND_SHADER_RESOURCE, D3D11_CPU_ACCESS_WRITE,
			D3D11_RESOURCE_MISC_BUFFER_STRUCTURED, a_stride };
		D3D11_SHADER_RESOURCE_VIEW_DESC srv{};
		srv.Format = DXGI_FORMAT_UNKNOWN;
		srv.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
		srv.Buffer.NumElements = a_count;
		if (FAILED(D3D::device->CreateBuffer(&desc, nullptr, &b.buffer)) || FAILED(D3D::device->CreateShaderResourceView(b.buffer.Get(), &srv, &b.srv)))
			throw std::runtime_error(std::format("ER GI structured buffer ({} x {} B) creation failed", a_count, a_stride));
		return b;
	}

	template <class T>
	void Upload(const DynamicStructured& a_b, const std::vector<T>& a_data)
	{
		D3D11_MAPPED_SUBRESOURCE mapped{};
		if (!a_data.empty() && SUCCEEDED(D3D::context->Map(a_b.buffer.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) {
			std::memcpy(mapped.pData, a_data.data(), sizeof(T) * a_data.size());
			D3D::context->Unmap(a_b.buffer.Get(), 0);
		}
	}

	// the inject pass reads back its own texels (temporal blend): typed UAV loads of RGBA16F are optional in D3D11
	bool TypedLoadSupported()
	{
		D3D11_FEATURE_DATA_FORMAT_SUPPORT2 s2{ DXGI_FORMAT_R16G16B16A16_FLOAT, 0 };
		return SUCCEEDED(D3D::device->CheckFeatureSupport(D3D11_FEATURE_FORMAT_SUPPORT2, &s2, sizeof(s2))) &&
		       (s2.OutFormatSupport2 & D3D11_FORMAT_SUPPORT2_UAV_TYPED_LOAD);
	}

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
		float sunBounce = 2.0f;  // 0.32.9: picked in game (the physical 1.0 is ~5% on shadowed walls under the vanilla ambient)
		float groundAlbedo[3]{ 0.25f, 0.25f, 0.25f };
		float ambientReplace = 0.0f;
		int   updateSlices = 8;
		int   debugView = 0;  // 0 off, 1 GI only, 2 point only, 3 sun only, 4 volume slice
		bool  groundFromScreen = true;  // phase 2: sun bounce colour from the ground the camera saw (needs Deferred)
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
		s.groundFromScreen = a_j.value("groundFromScreen", s.groundFromScreen);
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
		a_j["groundFromScreen"] = s.groundFromScreen;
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
		if (sunWhy)
			ImGui::Text("Sun bounce off: %s", sunWhy);
		ImGui::Text("Lights seen: %zu   rooms: %zu (%s)%s", LLFGI::Lights().size(), LLFGI::Rooms().size(),
			LLFGI::RoomsVerified() ? "verified" : "unverified: portal-strict lights skipped",
			LLFGI::RoomsDropped() ? std::format(", {} past the 128 cap", LLFGI::RoomsDropped()).c_str() : "");
		ImGui::Text("Static lights injected: %u, dropped past the 256 cap: %u", lightsInjected, lightsDropped);
		ImGui::Text("Moving lights injected: %u, dropped past the 16 cap: %u (GPU time: perf overlay, \"ER GI Volume\")", dynInjected, dynDropped);
		changed |= ImGui::SliderFloat("Strength", &s.strength, 0.0f, 4.0f, "%.2f");
		changed |= ImGui::SliderFloat("Point light bounce", &s.pointBounce, 0.0f, 4.0f, "%.2f");
		changed |= ImGui::SliderFloat("Bounce ambient share", &s.ambientShare, 0.0f, 1.0f, "%.2f");
		changed |= ImGui::SliderFloat("Sun bounce", &s.sunBounce, 0.0f, 4.0f, "%.2f");
		changed |= ImGui::Checkbox("Ground colour from the screen", &s.groundFromScreen);
		ImGui::SameLine();
		ImGui::TextDisabled("(%s)", GroundStatus().c_str());
		changed |= ImGui::ColorEdit3(s.groundFromScreen ? "Ground albedo (where unseen)" : "Ground albedo", s.groundAlbedo);
		changed |= ImGui::SliderFloat("Ambient replace", &s.ambientReplace, 0.0f, 1.0f, "%.2f");
		changed |= ImGui::SliderInt("Update slices per frame", &s.updateSlices, 1, 64);
		static constexpr const char* kViews[] = { "Off", "GI only", "Point only", "Sun only", "Volume slice" };
		changed |= ImGui::Combo("Debug view", &s.debugView, kViews, IM_ARRAYSIZE(kViews));
		if (changed)
			Sanitize();
	}

	void DrawOverlayStats() override { ImGui::Text("ER GI Volume: %s, %u lights", status, lightsInjected); }

	void ShaderDefines(std::vector<std::pair<std::string, std::string>>& a_out) const override { a_out.emplace_back("LS_ER_GI", "1"); }

	void SetupResources() override
	{
		BindZero();
		PushParams(false);
		const auto& s = settings;
		logger::info("[{}] setup: static {}x{}x{} @ {:.0f} units ({} MB), moving {}x{}x{} @ {:.0f} units ({} MB); strength {:.2f} point {:.2f} "
					 "ambient share {:.2f} sun {:.2f} albedo {:.2f},{:.2f},{:.2f} ambient replace {:.2f} slices {} debug view {} ground from screen {}",
			Id(), kDims[0], kDims[1], kDims[2], kCell, 3 * kDims[0] * kDims[1] * kDims[2] * 8 / (1024 * 1024), kDynDims[0], kDynDims[1], kDynDims[2],
			kDynCell, 3 * kDynDims[0] * kDynDims[1] * kDynDims[2] * 8 / (1024 * 1024), s.strength, s.pointBounce, s.ambientShare, s.sunBounce,
			s.groundAlbedo[0], s.groundAlbedo[1], s.groundAlbedo[2], s.ambientReplace, s.updateSlices, s.debugView, s.groundFromScreen);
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
			ground = {};
			mapValid = false;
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
	ID3D11Texture2D* GroundTexture() const { return ground.res.Get(); }

	// Phase 2: gathers the colour of the ground the camera shows into the ground map (LiteShaders/ERGI/ERGIGroundCS.hlsl).
	// Called by the deferred composite right after its dispatch (src/Deferred.cpp): this frame's ALBEDO and depth. The
	// sun bounce reads the map next frame. Only when this frame's Prepass ran with the sun input and the setting is on.
	void GatherGround(ID3D11ShaderResourceView* a_albedo, ID3D11ShaderResourceView* a_depth)
	{
		if (!settings.groundFromScreen || lastRunFrame != frame || !(inputBits & kInputSun) || !groundCS || !ground.uav || !a_albedo || !a_depth)
			return;
		const Int3 next = OriginCell(eyeWS, kDims, kCell);
		const bool cleared = mapClearPending || !mapValid || NeedsClear(mapOrigin, next, kDims);
		const auto corner = Corner(next, kCell);
		GroundCB   cb{};
		cb.mapOrigin[0] = next[0];
		cb.mapOrigin[1] = next[1];
		cb.mapOrigin[2] = cleared ? 1 : 0;
		cb.mapOrigin[3] = static_cast<std::int32_t>(frame);
		cb.oldOrigin[0] = mapOrigin[0];
		cb.oldOrigin[1] = mapOrigin[1];
		cb.cornerMS[0] = static_cast<float>(corner[0] - eyeWS[0]);
		cb.cornerMS[1] = static_cast<float>(corner[1] - eyeWS[1]);
		cb.cornerMS[2] = kCell;
		groundCB.Update(D3D::context, cb);

		PerfOverlay::Scope scope("World", "ER GI ground colour");
		auto*              c = D3D::context;
		D3D::StateBackup   backup;
		SharedData::BindForCompute();  // b4-b6 (Skylighting zenith, BufferDim) + b12 (CameraViewProj)
		ID3D11ShaderResourceView* srvs[3]{ a_albedo, a_depth, Skylighting_CompositeSRVs()[2] };
		c->CSSetShaderResources(0, 3, srvs);
		ID3D11Buffer* cbs[1]{ groundCB.buffer.Get() };
		c->CSSetConstantBuffers(0, 1, cbs);
		ID3D11UnorderedAccessView* uav = ground.uav.Get();
		c->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);
		c->CSSetShader(groundCS.Get(), nullptr, 0);
		c->Dispatch(kGroundDims / 8, kGroundDims / 8, 1);  // numthreads(8, 8, 1)
		ID3D11UnorderedAccessView* nullUav = nullptr;
		c->CSSetUnorderedAccessViews(0, 1, &nullUav, nullptr);

		mapOrigin = next;
		mapValid = true;
		mapClearPending = false;
		++gathers;
		lastGatherFrame = frame;
	}

	std::vector<std::string> DebugLines() const
	{
		std::vector<std::string> out;
		out.push_back(std::format("  status: {} (enabled {} failed {}), inputs {} (1 point, 2 sun){}{}", status, enabled, failed, inputBits,
			sunWhy ? "; sun off: " : "", sunWhy ? sunWhy : ""));
		out.push_back(std::format("  origin cell {},{},{} eye mod {:.1f},{:.1f},{:.1f}; exposed cells last frame {}, clears {}", originCell[0],
			originCell[1], originCell[2], eyeMod[0], eyeMod[1], eyeMod[2], exposedCells, clears));
		out.push_back(std::format("  LLF lights {}, static injected {} dropped {}, moving injected {} dropped {}; rooms {} ({}), rooms dropped {}",
			LLFGI::Lights().size(), lightsInjected, lightsDropped, dynInjected, dynDropped, LLFGI::Rooms().size(),
			LLFGI::RoomsVerified() ? "verified" : "unverified", LLFGI::RoomsDropped()));
		out.push_back(std::format("  ground colour map: {}", GroundStatus()));
		return out;
	}

private:
	void Run()
	{
		EnsureResources();  // throws -> Fail
		sunWhy = SunInput();
		const auto [bits, why] = InputStatus(LLFActive(), sunWhy == nullptr);
		inputBits = bits;
		SetStatus(why);
		if (!bits) {
			BindZero();  // every term off: the PS reads zeros, b13 strength stays 0
			clearPending = true;  // the volume stops following the camera: stale when an input returns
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

		std::copy_n(eye, 3, eyeWS);
		if (Terms() != lastTerms)  // debug views 2 / 3 hold one term in the volume: rebuild it whole on a switch
			clearPending = true;
		lastTerms = Terms();
		const Int3 next = OriginCell(eye, kDims, kCell);
		if (!originValid || NeedsClear(originCell, next, kDims))
			clearPending = true;
		exposedCells = originValid && !clearPending ? ExposedCount(originCell, next, kDims) : 0;
		const Int3 old = originCell;
		originCell = next;
		originValid = true;
		eyeMod = EyeMod(eye, kDims, kCell);
		dynEyeMod = EyeMod(eye, kDynDims, kDynCell);

		if (clearPending) {  // a new place / teleport / term switch: the map's colours belong to the old one
			mapClearPending = true;
			mapValid = false;
		}
		{
			PerfOverlay::Scope scope("World", "ER GI Volume");
			BindZero();  // the volumes are UAVs below; the PS slots get them back after the passes
			InjectStatic(old, std::exchange(clearPending, false));
			InjectDynamic();
		}

		BindVolumes();
		PushParams(true);
		SharedData::FlushLiteParams();  // this frame's eye offset for this frame's draws
		lastRunFrame = frame;
	}

	// Static volume pass (ERGIInjectCS): exposed / cleared texels written, this frame's z slice blended, point lights only
	// (the sun term joins in plan Task 6). A cleared volume is fully rewritten here, so no separate clear.
	void InjectStatic(const Int3& a_old, bool a_cleared)
	{
		if (a_cleared)
			++clears;
		const auto corner = Corner(originCell, kCell);
		double     cornerMax[3];
		for (int i = 0; i < 3; ++i)
			cornerMax[i] = corner[i] + kDims[i] * static_cast<double>(kCell);
		lightsDropped = static_cast<std::uint32_t>(SelectStaticLights(LLFGI::Lights(), corner.data(), cornerMax, selected));
		lightsInjected = static_cast<std::uint32_t>(selected.size());
		const bool     sun = (inputBits & kInputSun) != 0;
		const InjectCB cb = MakeCB(originCell, a_old, a_cleared, corner, kCell, static_cast<float>(settings.updateSlices));
		Dispatch(sun ? injectSunCS.Get() : injectCS.Get(), staticCB, cb, lightBuffer, corner, statics, kDims, sun);
	}

	// Moving-light volume pass (ERGIDynamicCS): every texel, every frame, from the 16 moving lights nearest the eye.
	void InjectDynamic()
	{
		const Int3 origin = OriginCell(eyeWS, kDynDims, kDynCell);
		const auto corner = Corner(origin, kDynCell);
		dynDropped = static_cast<std::uint32_t>(SelectDynamicLights(LLFGI::Lights(), eyeWS, selected));
		dynInjected = static_cast<std::uint32_t>(selected.size());
		const InjectCB cb = MakeCB(origin, origin, true, corner, kDynCell, 1.0f);
		Dispatch(dynamicCS.Get(), dynamicCB, cb, dynLightBuffer, corner, movings, kDynDims, false);
	}

	static std::array<double, 3> Corner(const Int3& a_origin, float a_cell)
	{
		return { a_origin[0] * static_cast<double>(a_cell), a_origin[1] * static_cast<double>(a_cell), a_origin[2] * static_cast<double>(a_cell) };
	}

	InjectCB MakeCB(const Int3& a_origin, const Int3& a_old, bool a_cleared, const std::array<double, 3>& a_corner, float a_cell, float a_slices) const
	{
		const auto& shadow = SharedData::LLFLocalShadowViews();
		InjectCB    cb{};
		for (int i = 0; i < 3; ++i) {
			cb.origin[i] = a_origin[i];
			cb.oldOrigin[i] = a_old[i];
			cb.cornerWS[i] = static_cast<float>(a_corner[i]);
		}
		cb.origin[3] = static_cast<std::int32_t>(frame);
		cb.oldOrigin[3] = a_cleared ? 1 : 0;
		cb.params[0] = settings.pointBounce;
		cb.params[1] = settings.ambientShare;
		cb.params[2] = a_cell;
		cb.params[3] = a_slices;
		cb.counts[0] = static_cast<std::uint32_t>(selected.size());
		cb.counts[1] = static_cast<std::uint32_t>(LLFGI::Rooms().size());
		cb.counts[2] = LLFGI::RoomsVerified() ? 1u : 0u;
		cb.counts[3] = shadow[0] && shadow[1] ? 1u : 0u;
		for (int i = 0; i < 3; ++i) {
			cb.cornerMS[i] = static_cast<float>(a_corner[i] - eyeWS[i]);
			cb.sunAlbedo[i] = settings.groundAlbedo[i];
		}
		cb.cornerMS[3] = settings.sunBounce;
		cb.mapOrigin[0] = mapOrigin[0];
		cb.mapOrigin[1] = mapOrigin[1];
		cb.mapOrigin[2] = mapValid && settings.groundFromScreen ? 1 : 0;
		cb.cornerWS[3] = static_cast<float>(Terms());
		return cb;
	}

	// Uploads `selected` (positions relative to a_corner) and the room boxes, then runs one inject pass into a_volumes.
	void Dispatch(ID3D11ComputeShader* a_cs, PostProcess::ConstantBuffer<InjectCB>& a_cbuffer, const InjectCB& a_cb, const DynamicStructured& a_lights,
		const std::array<double, 3>& a_corner, std::array<Volume, 3>& a_volumes, const Int3& a_dims, bool a_sun)
	{
		gpuLights.clear();
		for (const auto* l : selected) {
			GPULight g{};
			for (int i = 0; i < 3; ++i)
				g.position[i] = static_cast<float>(l->position[i] - a_corner[i]);
			g.radius = l->radius;
			std::copy_n(l->color, 3, g.color);
			g.fade = l->fade;
			g.flags = l->flags;
			std::copy_n(l->roomFlags, 4, g.rooms);
			g.localShadowIndex = l->localShadowIndex;
			gpuLights.push_back(g);
		}
		gpuRooms.clear();
		for (const auto& r : LLFGI::Rooms()) {
			GPURoom g{};
			for (int i = 0; i < 3; ++i) {
				g.centre[i] = static_cast<float>(r.center[i] - a_corner[i]);
				g.halfExtents[i] = r.halfExtents[i];
				for (int k = 0; k < 3; ++k)
					g.axes[k][i] = r.axes[3 * i + k];  // column k of the row-major matrix = box axis k
			}
			g.index = r.index;
			gpuRooms.push_back(g);
		}
		Upload(a_lights, gpuLights);
		Upload(roomBuffer, gpuRooms);
		a_cbuffer.Update(D3D::context, a_cb);

		auto*            c = D3D::context;
		D3D::StateBackup backup;
		SharedData::BindForCompute();  // b4-b6 + b12: LLF local shadow settings for GetLocalShadow
		ID3D11ShaderResourceView* srvs[2]{ a_lights.srv.Get(), roomBuffer.srv.Get() };
		c->CSSetShaderResources(0, 2, srvs);
		c->CSSetShaderResources(SharedData::kLLFLocalShadowSlot, 2, SharedData::LLFLocalShadowViews().data());
		ID3D11SamplerState* linear = PostProcess::LinearClamp();
		c->CSSetSamplers(0, 1, &linear);
		if (a_sun) {  // LS_ERGI_SUN: zenith height map t2, sun cascades t3 + t98, comparison sampler s1
			// t4 ground colour map (unread unless mapOrigin.z: GroundAlbedoAt falls back to the constant)
			ID3D11ShaderResourceView* sunSrvs[3]{ Skylighting_CompositeSRVs()[2], ShadowCapture::ShadowMap(), ground.srv.Get() };
			c->CSSetShaderResources(2, 3, sunSrvs);
			ID3D11ShaderResourceView* lightData = ShadowCapture::LightData();
			c->CSSetShaderResources(ShadowCapture::kLightDataSlot, 1, &lightData);
			ID3D11SamplerState* cmp = shadowCmp.Get();
			c->CSSetSamplers(1, 1, &cmp);
		}
		ID3D11Buffer* cbs[1]{ a_cbuffer.buffer.Get() };
		c->CSSetConstantBuffers(0, 1, cbs);
		ID3D11UnorderedAccessView* uavs[3]{ a_volumes[0].uav.Get(), a_volumes[1].uav.Get(), a_volumes[2].uav.Get() };
		c->CSSetUnorderedAccessViews(0, 3, uavs, nullptr);
		c->CSSetShader(a_cs, nullptr, 0);
		c->Dispatch(a_dims[0] / 4, a_dims[1] / 4, a_dims[2] / 4);  // numthreads(4, 4, 4)

		ID3D11ShaderResourceView*  nullSrvs[2]{};
		ID3D11UnorderedAccessView* nullUavs[3]{};
		c->CSSetShaderResources(SharedData::kLLFLocalShadowSlot, 2, nullSrvs);  // outside StateBackup's CS t0-t17
		if (a_sun)
			c->CSSetShaderResources(ShadowCapture::kLightDataSlot, 1, nullSrvs);
		c->CSSetUnorderedAccessViews(0, 3, nullUavs, nullptr);
	}

	// Sun ground bounce input: nullptr when every input is there, else why it is off (menu / gi query).
	// The term needs open sky, the Skylighting zenith height map and a sun cascade capture this frame.
	static const char* SunInput()
	{
		if (SharedData::InInterior())
			return "interior (no sky)";
		if (!Skylighting_CompositeActive() || !Skylighting_CompositeSRVs()[2])
			return "Skylighting is not running (it supplies the ground height map)";
		if (!ShadowCapture::ShadowMap() || !ShadowCapture::LightData())
			return "no sun shadow capture this frame";
		return nullptr;
	}

	// menu / gi query line for the ground colour map
	std::string GroundStatus() const
	{
		if (!settings.groundFromScreen)
			return "off: the sun bounce uses the ground albedo setting";
		if (gathers && frame - lastGatherFrame <= 1)  // the menu and the query may read it after the frame counter moved on
			return std::format("filling (gathers {}, origin column {},{})", gathers, mapOrigin[0], mapOrigin[1]);
		if (mapValid)
			return std::format("held, not filled this frame (gathers {}); needs Deferred and the sun bounce", gathers);
		return "empty: needs Deferred and the sun bounce (the setting fills the unseen ground)";
	}

	void SetStatus(const char* a_status)
	{
		if (a_status != status)
			logger::debug("[{}] status: {}", Id(), a_status);
		status = a_status;
	}

	void PushParams(bool a_active)
	{
		const auto& s = settings;
		// GIParams.w bit 4 (0.33.0): the deferred composite adds the bounce this frame, so the Lighting (DEFERRED) / RunGrass
		// PS skip it (LsERGIApply::CompositeOwns). Off while a debug view is on: the views stay on the PS path.
		const std::uint32_t ownedBit = a_active && s.debugView == 0 && Deferred::CompositeAppliesGI() ? 4u : 0u;
		const std::array<float, 16> p{
			eyeMod[0], eyeMod[1], eyeMod[2], kCell,                                                                          // GIEyeMod
			a_active ? s.strength : 0.0f, s.ambientReplace, static_cast<float>(s.debugView), static_cast<float>(inputBits | ownedBit),  // GIParams
			dynEyeMod[0], dynEyeMod[1], dynEyeMod[2], kDynCell,                                                              // GIDynEyeMod
			s.pointBounce, s.ambientShare, s.sunBounce, MovingLive(a_active) ? 1.0f : 0.0f,                                  // GIMisc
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

	// the moving volume holds light this frame: the PS skips its 24 Loads otherwise (no moving light nearby = most frames)
	bool MovingLive(bool a_active) const { return a_active && dynInjected > 0 && (Terms() & 1u) != 0; }

	// debug view 2 = point lights only, 3 = sun only; otherwise both
	std::uint32_t Terms() const { return settings.debugView == 2 ? 1u : settings.debugView == 3 ? 2u : 3u; }

	void BindVolumes()
	{
		const bool moving = (Terms() & 1u) != 0;  // the moving volume holds point lights only
		auto*      z = zero.Get();
		SharedData::SetERGIViews({ statics[0].srv.Get(), statics[1].srv.Get(), statics[2].srv.Get(), moving ? movings[0].srv.Get() : z,
			moving ? movings[1].srv.Get() : z, moving ? movings[2].srv.Get() : z });
	}

	void EnsureResources()
	{
		if (ShaderCompiler::Generation() != compiledGeneration || LinearLighting::Active() != compiledLinear) {
			compiledGeneration = ShaderCompiler::Generation();
			compiledLinear = LinearLighting::Active();
			// COMPUTESHADER opens Color::PointLight / DirectionalLight (ColorManagement.hlsli); ENABLE_LL as the Lighting PS
			// are compiled (DeferredLights.cpp does the same), so the bounce is in the colour space they light in
			std::vector<std::pair<std::string, std::string>> base{ { "COMPUTESHADER", "" } };
			if (compiledLinear)
				base.emplace_back("ENABLE_LL", "");
			auto sunDefines = base;
			sunDefines.emplace_back("LS_ERGI_SUN", "");
			// CompileCS prefixes Data\Shaders\LiteShaders (tools/compile_test.py check_cs_paths)
			injectCS = PostProcess::CompileCS("ERGI\\ERGIInjectCS.hlsl", base);
			injectSunCS = PostProcess::CompileCS("ERGI\\ERGIInjectCS.hlsl", sunDefines);
			dynamicCS = PostProcess::CompileCS("ERGI\\ERGIDynamicCS.hlsl", base);
			groundCS = PostProcess::CompileCS("ERGI\\ERGIGroundCS.hlsl", base);
		}
		if (!injectCS || !injectSunCS || !dynamicCS || !groundCS)
			throw std::runtime_error("ERGIInjectCS / ERGIDynamicCS / ERGIGroundCS failed to compile (see the shader compiler log lines)");
		if (!shadowCmp) {  // as ERVolumetricFog: outside the cascade = lit
			D3D11_SAMPLER_DESC sd{};
			sd.Filter = D3D11_FILTER_COMPARISON_MIN_MAG_LINEAR_MIP_POINT;
			sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_BORDER;
			sd.BorderColor[0] = sd.BorderColor[1] = sd.BorderColor[2] = sd.BorderColor[3] = 1.0f;
			sd.ComparisonFunc = D3D11_COMPARISON_LESS_EQUAL;
			sd.MaxLOD = D3D11_FLOAT32_MAX;
			if (FAILED(D3D::device->CreateSamplerState(&sd, &shadowCmp)))
				throw std::runtime_error("ER GI shadow sampler creation failed");
		}
		if (statics[0].res)
			return;
		if (!TypedLoadSupported())
			throw std::runtime_error("the GPU cannot read RGBA16F through a UAV (the volume's temporal blend needs it)");
		BindZero();
		lightBuffer = MakeDynamicStructured(sizeof(GPULight), kMaxStaticLights);
		dynLightBuffer = MakeDynamicStructured(sizeof(GPULight), kMaxDynamicLights);
		roomBuffer = MakeDynamicStructured(sizeof(GPURoom), LLFGI::kMaxRooms);
		staticCB.Create(D3D::device);
		dynamicCB.Create(D3D::device);
		for (auto& v : statics)
			v = MakeVolume(kDims);
		for (auto& v : movings)
			v = MakeVolume(kDynDims);
		ground = MakeGroundMap();
		groundCB.Create(D3D::device);
		mapValid = false;
		clearPending = true;
		originValid = false;
		logger::info("[{}] volumes created", Id());
	}

	std::array<Volume, 3>            statics, movings;  // R, G, B
	ComPtr<ID3D11ShaderResourceView> zero;
	DynamicStructured                lightBuffer, dynLightBuffer, roomBuffer;
	PostProcess::ConstantBuffer<InjectCB> staticCB, dynamicCB;  // one each: both passes run in one frame
	ComPtr<ID3D11ComputeShader>      injectCS, injectSunCS, dynamicCS, groundCS;
	GroundMap                        ground;
	PostProcess::ConstantBuffer<GroundCB> groundCB;
	Int3                             mapOrigin{};
	bool                             mapValid = false, mapClearPending = true;
	std::uint64_t                    gathers = 0;
	std::uint32_t                    lastGatherFrame = ~0u;
	ComPtr<ID3D11SamplerState>       shadowCmp;
	const char*                      sunWhy = "waiting for the first world frame";
	double                           eyeWS[3]{};
	std::uint32_t                    compiledGeneration = ~0u;
	bool                             compiledLinear = false;
	std::vector<const LLFGI::GILight*> selected;
	std::vector<GPULight>            gpuLights;
	std::vector<GPURoom>             gpuRooms;
	std::uint32_t                    lightsInjected = 0, lightsDropped = 0, dynInjected = 0, dynDropped = 0;
	Int3                             originCell{};
	bool                             originValid = false;
	bool                             clearPending = true;
	std::int64_t                     exposedCells = 0;
	std::uint64_t                    clears = 0;
	std::array<float, 3>             eyeMod{}, dynEyeMod{};
	std::uint32_t                    inputBits = 0;
	std::uint32_t                    lastTerms = 3;
	const void*                      lastSpace = nullptr;
	std::uint32_t                    frame = 0;
	std::uint32_t                    lastRunFrame = ~0u;
	const char*                      status = "waiting for the first world frame";
};

static Feature::Registrar<ERGIVolumeFeature> reg;

namespace ERGIVolume
{
	bool                     Active() { return Feature::Registrar<ERGIVolumeFeature>::instance.Active(); }
	bool                     Wanted()
	{
		const auto& f = Feature::Registrar<ERGIVolumeFeature>::instance;
		return f.enabled && !f.failed;
	}
	std::vector<std::string> DebugLines() { return Feature::Registrar<ERGIVolumeFeature>::instance.DebugLines(); }
	ID3D11Texture2D*         GroundMap() { return Feature::Registrar<ERGIVolumeFeature>::instance.GroundTexture(); }
}

// src/Deferred.cpp ShadersReady: the composite compiles its LS_ER_GI variant while the feature is on
bool ERGIVolume_CompositeWanted()
{
	auto& f = Feature::Registrar<ERGIVolumeFeature>::instance;
	return f.enabled && !f.failed;
}

// src/Deferred.cpp Composite, after its dispatch (phase 2 ground colour)
void ERGIVolume_GatherGround(ID3D11ShaderResourceView* a_albedo, ID3D11ShaderResourceView* a_depth)
{
	auto& f = Feature::Registrar<ERGIVolumeFeature>::instance;
	if (f.enabled && !f.failed)
		f.GatherGround(a_albedo, a_depth);
}
