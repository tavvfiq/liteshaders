// Shader cache implementation. Per-class file/defines/lookup come from ShaderDefines.
// Thread model: lookups happen on the render thread; compiles run on ShaderCompiler's pool and
// publish into shared_ptr<Entry> objects, so dropping the map (Clear, hot reload) never races
// a worker that is still compiling into an old entry.
#include "ShaderCache.h"

#include "Config.h"
#include "D3D.h"
#include "Feature.h"
#include "ShaderCompiler.h"
#include "ImageSpaceShaders.h"
#include "ShaderDefines.h"
#include "Deferred.h"
#include "Features/ReverseZ.h"

#include <d3d11shader.h>

namespace
{
	struct Entry
	{
		std::atomic<int>           state{ 0 };  // 0 pending, 1 ready, 2 failed
		// precompile: a background job may be overtaken by a foreground copy when a draw asks first; the first to
		// claim the entry compiles, the other returns
		std::atomic<bool>          claimed{ false };
		std::atomic<bool>          promoted{ false };
		std::function<void()>      job;  // set once before the first Enqueue; kept for promotion
		ComPtr<ID3D11VertexShader> vs;
		ComPtr<ID3D11PixelShader>  ps;

		// ---- engine-object stand-in (pixel permutations the engine has no BSGraphics object for: TruePbr) ----
		bool                                         wantsObject = false;
		std::array<std::size_t, 3>                   bufferSizes{};    // PerTechnique/Material/Geometry, float4 registers
		std::array<std::uint8_t, 64>                 constantTable{};  // engine constant index -> float offset
		std::unique_ptr<RE::BSGraphics::PixelShader> object;           // built on the render thread on first use
	};

	constexpr std::uint32_t kLightingTruePbr = 1u << 3;  // CS LightingShaderFlags::TruePbr

	// Lighting PS constant indices (CS ShaderConstants::LightingPS / GetVariableIndices): 0-35 are the engine's
	// own order (its SetupGeometry/SetupMaterial index the constant table with them), 36-50 are CS's PBR additions.
	const std::unordered_map<std::string_view, int>& LightingPSIndices()
	{
		static const std::unordered_map<std::string_view, int> names{
			{ "NumLightNumShadowLight", 0 }, { "PointLightPosition", 1 }, { "PointLightColor", 2 }, { "DirLightDirection", 3 },
			{ "DirLightColor", 4 }, { "DirectionalAmbient", 5 }, { "AmbientSpecularTintAndFresnelPower", 6 }, { "MaterialData", 7 },
			{ "EmitColor", 8 }, { "AlphaTestRef", 9 }, { "ShadowLightMaskSelect", 10 }, { "VPOSOffset", 11 },
			{ "ProjectedUVParams", 12 }, { "ProjectedUVParams2", 13 }, { "ProjectedUVParams3", 14 }, { "SplitDistance", 15 },
			{ "SSRParams", 16 }, { "WorldMapOverlayParametersPS", 17 }, { "AmbientColor", 18 }, { "FogColor", 19 },
			{ "ColourOutputClamp", 20 }, { "EnvmapData", 21 }, { "ParallaxOccData", 22 }, { "TintColor", 23 },
			{ "LODTexParams", 24 }, { "SpecularColor", 25 }, { "SparkleParams", 26 }, { "MultiLayerParallaxData", 27 },
			{ "LightingEffectParams", 28 }, { "IBLParams", 29 }, { "LandscapeTexture1to4IsSnow", 30 },
			{ "LandscapeTexture5to6IsSnow", 31 }, { "LandscapeTexture1to4IsSpecPower", 32 }, { "LandscapeTexture5to6IsSpecPower", 33 },
			{ "SnowRimLightParameters", 34 }, { "CharacterLightParams", 35 }, { "PBRFlags", 36 }, { "PBRParams1", 37 },
			{ "LandscapeTexture2PBRParams", 38 }, { "LandscapeTexture3PBRParams", 39 }, { "LandscapeTexture4PBRParams", 40 },
			{ "LandscapeTexture5PBRParams", 41 }, { "LandscapeTexture6PBRParams", 42 }, { "PBRParams2", 43 },
			{ "LandscapeTexture1GlintParameters", 44 }, { "LandscapeTexture2GlintParameters", 45 },
			{ "LandscapeTexture3GlintParameters", 46 }, { "LandscapeTexture4GlintParameters", 47 },
			{ "LandscapeTexture5GlintParameters", 48 }, { "LandscapeTexture6GlintParameters", 49 }, { "MaterialObjectRGBScale", 50 },
		};
		return names;
	}

	// CS ReflectConstantBuffers, pixel stage, Lighting names only (worker thread)
	bool ReflectPixelConstants(ID3DBlob* a_code, Entry& a_entry)
	{
		ComPtr<ID3D11ShaderReflection> refl;
		if (FAILED(D3DReflect(a_code->GetBufferPointer(), a_code->GetBufferSize(), IID_PPV_ARGS(&refl))))
			return false;
		const auto& names = LightingPSIndices();
		const char* groups[3] = { "PerTechnique", "PerMaterial", "PerGeometry" };
		for (int g = 0; g < 3; ++g) {
			auto*                    cb = refl->GetConstantBufferByName(groups[g]);
			D3D11_SHADER_BUFFER_DESC desc{};
			if (!cb || FAILED(cb->GetDesc(&desc)))
				continue;  // the shader does not declare this group (GetConstantBufferByName returns a dummy)
			for (UINT v = 0; v < desc.Variables; ++v) {
				D3D11_SHADER_VARIABLE_DESC vd{};
				if (FAILED(cb->GetVariableByIndex(v)->GetDesc(&vd)))
					continue;
				if (const auto it = names.find(vd.Name); it != names.end())
					a_entry.constantTable[it->second] = static_cast<std::uint8_t>(vd.StartOffset / 4);
			}
			a_entry.bufferSizes[g] = ((desc.Size + 15) & ~15u) / 16;
		}
		return true;
	}

	// Objects handed to the engine (it keeps them as "current" across frames): freed only once retired (see ReleaseRetired)
	std::vector<std::shared_ptr<Entry>> g_pinned;
	std::vector<std::uint32_t>          g_pinnedIdle;  // per g_pinned entry: Presents since it was retired and not current


	// key = type(8) | pixel(1) | descriptor(32)
	std::uint64_t Key(RE::BSShader::Type a_type, bool a_pixel, std::uint32_t a_desc)
	{
		return (static_cast<std::uint64_t>(a_type) << 40) | (static_cast<std::uint64_t>(a_pixel) << 32) | a_desc;
	}

	std::mutex g_lock;
	std::unordered_map<std::uint64_t, std::shared_ptr<Entry>> g_entries;
	// replica compile failures per class since the last Clear (a late result from before a Clear may still count:
	// errs toward "failed", which only keeps optional paths like the grass draw-loop patch off)
	std::array<std::atomic<std::uint32_t>, static_cast<std::size_t>(RE::BSShader::Type::Total)> g_compileFailed{};
	std::uint32_t g_generation = 0;  // ShaderCompiler generation the map was built for

	// Class defines (ShaderDefines) + LiteShaders feature defines. Utility takes no feature defines,
	// like CS (feature defines would fork shadow/depth permutations for nothing).
	// Runs inside the BeginTechnique hook: a throwing feature is disabled instead of unwinding into the game.
	bool BuildDefines(const RE::BSShader& a_shader, bool a_pixel, std::uint32_t a_desc, ShaderCompiler::Defines& a_out)
	{
		if (!ShaderDefines::Build(a_shader, a_pixel, a_desc, a_out))
			return false;
		if (ReverseZ::Active())  // every class, Utility included (Bottled ShaderCache adds it to Utility explicitly)
			a_out.emplace_back("REVERSE_Z", "");
		if (a_shader.shaderType.get() == RE::BSShader::Type::Utility)
			return true;
		for (auto* f : Feature::All()) {
			if (!f->enabled || f->failed)
				continue;
			try {
				f->ShaderDefines(a_out);
			} catch (const std::exception& e) {
				f->failed = true;
				f->failReason = e.what();
				logger::error("feature {} ShaderDefines threw ({}); feature disabled", f->Id(), e.what());
			}
		}
		return true;
	}

	void CheckGeneration()
	{
		const auto gen = ShaderCompiler::Generation();
		if (gen != g_generation) {
			std::scoped_lock lock(g_lock);
			g_entries.clear();
			g_generation = gen;
		}
	}

	std::shared_ptr<Entry> Request(const RE::BSShader& a_shader, bool a_pixel, std::uint32_t a_desc, bool a_background = false)
	{
		CheckGeneration();
		const auto type = a_shader.shaderType.get();
		const auto key = Key(type, a_pixel, a_desc);
		{
			std::scoped_lock lock(g_lock);
			if (auto it = g_entries.find(key); it != g_entries.end()) {
				auto& e = it->second;
				// a draw wants a permutation the precompile only queued: run it in the normal lane now
				if (!a_background && e->state == 0 && e->job && !e->claimed && !e->promoted.exchange(true))
					ShaderCompiler::Enqueue(e->job);
				return e;
			}
		}

		auto entry = std::make_shared<Entry>();
		{
			std::scoped_lock lock(g_lock);
			auto [it, inserted] = g_entries.try_emplace(key, entry);
			if (!inserted)
				return it->second;
		}

		// defines are built here (render thread): the engine define function and feature state are read once
		ShaderCompiler::Request req;
		if (!BuildDefines(a_shader, a_pixel, a_desc, req.defines)) {
			entry->state = 2;  // permutation not replaceable: vanilla stays bound
			logger::debug("shader {} {} {:08X}: not replaceable, vanilla kept", ShaderDefines::File(type), a_pixel ? "PS" : "VS", a_desc);
			return entry;
		}
		req.file = std::filesystem::path("Data") / "Shaders" / (std::string(ShaderDefines::File(type)) + ".hlsl");
		req.target = a_pixel ? "ps_5_0" : "vs_5_0";
		entry->wantsObject = a_pixel && type == RE::BSShader::Type::Lighting && (a_desc & kLightingTruePbr);
		entry->job = [weak = std::weak_ptr<Entry>(entry), req = std::move(req), a_pixel, type, a_desc]() {
			const auto entry = weak.lock();  // the job keeps no entry alive (Entry::job would be a cycle)
			if (!entry || entry->claimed.exchange(true))
				return;
			auto code = ShaderCompiler::Compile(req);
			HRESULT hr = E_FAIL;
			if (code) {
				hr = a_pixel ? D3D::device->CreatePixelShader(code->GetBufferPointer(), code->GetBufferSize(), nullptr, &entry->ps)
				             : D3D::device->CreateVertexShader(code->GetBufferPointer(), code->GetBufferSize(), nullptr, &entry->vs);
				if (SUCCEEDED(hr) && entry->wantsObject && !ReflectPixelConstants(code.Get(), *entry))
					hr = E_FAIL;
			}
			entry->state = SUCCEEDED(hr) ? 1 : 2;
			if (FAILED(hr) && static_cast<std::size_t>(type) < g_compileFailed.size())
				g_compileFailed[static_cast<std::size_t>(type)].fetch_add(1, std::memory_order_relaxed);
			logger::debug("shader {} {} {:08X}: {}", ShaderDefines::File(type), a_pixel ? "PS" : "VS", a_desc, SUCCEEDED(hr) ? "ready" : "FAILED");
		};
		ShaderCompiler::Enqueue(entry->job, a_background);
		return entry;
	}
}

namespace ShaderCache
{
	bool Supports(RE::BSShader::Type a_type)
	{
		return ShaderDefines::File(a_type) != nullptr;
	}

	bool Enabled(RE::BSShader::Type a_type)
	{
		const auto& core = Config::Get();
		// Reverse-Z: the vanilla forward shaders cannot render into the reversed depth chain; their switches are ignored
		if (ReverseZ::Active() && ReverseZ::RequiresClass(a_type))
			return Supports(a_type);
		return core.replaceShaders && a_type > 0 && a_type < RE::BSShader::Type::Total && core.classes[a_type] && Supports(a_type);
	}

	void ModifyLookup(const RE::BSShader& a_shader, std::uint32_t& a_vertex, std::uint32_t& a_pixel)
	{
		ShaderDefines::ModifyLookup(a_shader, a_vertex, a_pixel);
	}

	ID3D11VertexShader* GetVS(const RE::BSShader& a_shader, std::uint32_t a_desc)
	{
		auto entry = Request(a_shader, false, a_desc);
		return entry->state == 1 ? entry->vs.Get() : nullptr;
	}

	ID3D11PixelShader* GetPS(const RE::BSShader& a_shader, std::uint32_t a_desc)
	{
		auto entry = Request(a_shader, true, a_desc);
		return entry->state == 1 ? entry->ps.Get() : nullptr;
	}

	// CS ShaderCache CreatePixelShader: the engine's per-size constant buffer of each group, or its scratch data
	// pointer when the shader has no such group. Render thread.
	RE::BSGraphics::PixelShader* GetPSObject(const RE::BSShader& a_shader, std::uint32_t a_desc)
	{
		auto entry = Request(a_shader, true, a_desc);
		if (entry->state != 1 || !entry->wantsObject)
			return nullptr;
		if (!entry->object) {
			static const REL::Relocation<ID3D11Buffer**> buffers[3]{ REL::Relocation<ID3D11Buffer**>{ RELOCATION_ID(524761, 411377) }, REL::Relocation<ID3D11Buffer**>{ RELOCATION_ID(524763, 411379) }, REL::Relocation<ID3D11Buffer**>{ RELOCATION_ID(524765, 411381) } };
			static const REL::Relocation<void*>          scratch{ RELOCATION_ID(524967, 411448) };
			constexpr std::size_t                        kMaxRegisters = 64;  // shortcut: engine pool length not read; PBR groups use <= 30
			auto object = std::make_unique<RE::BSGraphics::PixelShader>();
			object->id = a_desc;
			object->shader = reinterpret_cast<REX::W32::ID3D11PixelShader*>(entry->ps.Get());
			object->constantTable = entry->constantTable;
			for (int g = 0; g < 3; ++g) {
				const auto size = entry->bufferSizes[g];
				if (size > kMaxRegisters) {
					entry->state = 2;
					logger::error("shader Lighting PS {:08X}: constant group {} needs {} registers; vanilla kept", a_desc, g, size);
					return nullptr;
				}
				if (size != 0) {
					object->constantBuffers[g].buffer = reinterpret_cast<REX::W32::ID3D11Buffer*>(buffers[g].get()[size]);
				} else {
					object->constantBuffers[g].buffer = nullptr;
					object->constantBuffers[g].data = scratch.get();
				}
			}
			entry->object = std::move(object);
			// the engine keeps the object as its current pixel shader: pinned past Clear / hot reload until ReleaseRetired
			std::scoped_lock lock(g_lock);
			g_pinned.push_back(entry);
		}
		return entry->object.get();
	}

	// ---- precompile: every permutation in the vanilla shader tables, in the background ----
	// Bottled compiles them all at load (BSShader::LoadShaders hook, ~13.6k files); LiteShaders compiled only what a
	// draw asked for, and that draw used the vanilla shader until its replica was ready (objects looking
	// "unconverted" for a while after a cache wipe or a feature toggle). Classes are picked up at their first
	// BeginTechnique; their tables are fixed by then. PBR / seams variants the engine has no table entry for stay
	// on demand. shortcut: no Bottled GenerateShaderPermutations equivalent; add one if those variants pop visibly.
	struct PrewarmItem
	{
		const RE::BSShader* shader;
		bool                pixel;
		std::uint32_t       desc;
	};
	std::array<const RE::BSShader*, static_cast<std::size_t>(RE::BSShader::Type::Total)> g_noted{};  // render thread
	std::vector<PrewarmItem> g_prewarm;                                                                // render thread
	std::size_t              g_prewarmNext = 0;
	std::uint32_t            g_prewarmGeneration = 0;
	bool                     g_prewarmRestart = false;

	void QueueTables(const RE::BSShader& a_shader)
	{
		const auto before = g_prewarm.size();
		std::vector<PrewarmItem> terrain;  // queued ahead of the rest of the tables
		// Deferred on: the main view's opaque draws use the DEFERRED variant (Deferred.cpp), queued next to the forward one
		const std::uint32_t deferredBit = Deferred::Enabled() ? Deferred::PixelBit(a_shader.shaderType.get()) : 0u;
		for (const auto& vs : a_shader.vertexShaders) {
			if (!vs)
				continue;
			std::uint32_t v = vs->id, p = vs->id;
			ModifyLookup(a_shader, v, p);
			g_prewarm.push_back({ &a_shader, false, v });
		}
		for (const auto& ps : a_shader.pixelShaders) {
			if (!ps)
				continue;
			std::uint32_t v = ps->id, p = ps->id;
			ModifyLookup(a_shader, v, p);
			g_prewarm.push_back({ &a_shader, true, p });
			if (deferredBit)
				g_prewarm.push_back({ &a_shader, true, p | deferredBit });
			// terrain (technique 8 / 19): the PBR and Landscape Seams variants have no table entry, and a PBR quad cannot
			// draw until its PS exists (a PBR quad is skipped until then; 0.9.6 log: 5-8 s render-thread compiles after a cache wipe)
			const auto tech = (p >> 24) & 0x3F;
			if (a_shader.shaderType.get() == RE::BSShader::Type::Lighting && (tech == 8 || tech == 19)) {
				constexpr std::uint32_t kTruePbr = 1u << 3, kSeams = 1u << 5;  // CS LightingShaderFlags
				for (const auto extra : { kTruePbr, kTruePbr | kSeams, kSeams }) {
					terrain.push_back({ &a_shader, true, p | extra });
					if (deferredBit)
						terrain.push_back({ &a_shader, true, p | extra | deferredBit });
				}
			}
		}
		g_prewarm.insert(g_prewarm.begin() + static_cast<std::ptrdiff_t>(g_prewarmNext), terrain.begin(), terrain.end());
		logger::info("precompile: {} {} permutations queued", ShaderDefines::File(a_shader.shaderType.get()), g_prewarm.size() - before);
	}

	void NoteShader(const RE::BSShader& a_shader)
	{
		const auto t = static_cast<std::size_t>(a_shader.shaderType.get());
		if (t >= g_noted.size() || g_noted[t] == &a_shader || !Supports(a_shader.shaderType.get()))
			return;
		g_noted[t] = &a_shader;
		if (!g_prewarmGeneration)
			g_prewarmGeneration = ShaderCompiler::Generation();  // first sight is not a restart
		if (Config::Get().precompileShaders)
			QueueTables(a_shader);
	}

	// review CORE-7: every Clear (define-changing toggle, Reload, Linear Lighting flip) pinned new PBR objects and kept the
	// old ones forever. An entry only g_pinned still holds (use_count 1: the permutation map dropped it) and that is not
	// the engine's current pixel shader for kRetireFrames Presents in a row is freed. Present, render thread.
	constexpr std::uint32_t kRetireFrames = 8;
	static void ReleaseRetired()
	{
		const auto* current = RE::BSGraphics::RendererShadowState::GetSingleton()->GetRuntimeData().currentPixelShader;
		std::scoped_lock lock(g_lock);
		g_pinnedIdle.resize(g_pinned.size(), 0);
		std::size_t out = 0;
		for (std::size_t i = 0; i < g_pinned.size(); ++i) {
			auto&      e = g_pinned[i];
			const bool retired = e.use_count() == 1 && e->object.get() != current;
			const auto idle = retired ? g_pinnedIdle[i] + 1 : 0;
			if (idle > kRetireFrames)
				continue;  // dropped: the entry (object + shader) is freed here
			g_pinned[out] = std::move(e);
			g_pinnedIdle[out++] = idle;
		}
		g_pinned.resize(out);
		g_pinnedIdle.resize(out);
	}

	void PrewarmStep()
	{
		ReleaseRetired();
		if (!Config::Get().precompileShaders)
			return;
		// feature toggle / hot reload dropped every permutation: walk the tables again
		if (g_prewarmRestart || g_prewarmGeneration != ShaderCompiler::Generation()) {
			g_prewarmRestart = false;
			g_prewarmGeneration = ShaderCompiler::Generation();
			g_prewarm.clear();
			g_prewarmNext = 0;
			for (const auto* s : g_noted)
				if (s)
					QueueTables(*s);
		}
		// Request builds defines on this thread (engine define function): a bounded slice per frame
		constexpr std::size_t kPerFrame = 64;
		const auto end = std::min(g_prewarm.size(), g_prewarmNext + kPerFrame);
		for (; g_prewarmNext < end; ++g_prewarmNext) {
			const auto& item = g_prewarm[g_prewarmNext];
			if (Enabled(item.shader->shaderType.get()))
				Request(*item.shader, item.pixel, item.desc, true);
		}
		if (g_prewarmNext == g_prewarm.size() && !g_prewarm.empty()) {
			logger::info("precompile: {} permutations handed to the compiler", g_prewarm.size());
			g_prewarm.clear();
			g_prewarmNext = 0;
		}
	}

	void Clear()
	{
		std::scoped_lock lock(g_lock);
		g_prewarmRestart = true;
		g_entries.clear();
		for (auto& n : g_compileFailed)
			n.store(0, std::memory_order_relaxed);
		ImageSpaceShaders::Clear();
		logger::info("shader cache cleared");
	}

	std::uint32_t CompileFailures(RE::BSShader::Type a_type)
	{
		const auto i = static_cast<std::size_t>(a_type);
		return i < g_compileFailed.size() ? g_compileFailed[i].load(std::memory_order_relaxed) : 0;
	}

	Counts Stats()
	{
		Counts c;
		std::scoped_lock lock(g_lock);
		for (auto& [k, e] : g_entries) {
			if (e->state == 1)
				++c.ready;
			else if (e->state == 2)
				++c.failed;
		}
		return c;
	}
}
