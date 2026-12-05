// Targeted ImageSpace pixel-shader replacement. See ImageSpaceShaders.h for why.
//
// Per BSImagespaceShader object (the engine has one object per variant, e.g. ISSAOCompositeSAO / Fog / SAOFog):
//   1. defines = the engine's own macros for that object (BSImagespaceShader::GetShaderMacros, as CS
//      GetImagespaceShaderDefines) + PSHADER + ENABLE_LL; file = Data\Shaders\<originalShaderName>.hlsl.
//   2. compiled off-thread, then reflected: the used variables of the b2 (PerGeometry) cbuffer, any other
//      per-shader cbuffer slot, and the pixel-shader input signature.
//   3. first use (render thread, with the vanilla objects the engine just bound) - accepted only if:
//      - every used b2 variable is in psConstantNames and sits at the vanilla constant-table offset (so the
//        engine's writes land where the replica reads; a name the engine does not write would read stale data);
//      - no cbuffer at b0/b1/b3/b7-b11 (the engine fills only its own group; b4-b6/b13 are LiteShaders',
//        b12 is the engine's per-frame buffer);
//      - every replica PS input is a vanilla VS output (semantic, index, register, components).
//   When: see Wanted() (per replica: Linear Lighting, Volumetric Lighting, our RGBA16F water history).
#include "ImageSpaceShaders.h"

#include "Config.h"
#include "D3D.h"
#include "Deferred.h"
#include "Features/ERVolumetricFog.h"
#include "Features/LinearLighting.h"
#include "Features/VolumetricLighting.h"
#include "ShaderCompiler.h"

#include <d3d11shader.h>

namespace
{
	// originalShaderName values with a verified-layout replica in Data\Shaders. ISSAOComposite only under Linear Lighting
	// (its purpose); the Volumetric Lighting pair whenever that feature runs (0.10.0, Bottled replicas); ISWaterBlend
	// while the water history targets are our RGBA16F ones (review FX-1(a): Bottled's replica stores premultiplied
	// coverage there, the vanilla shader does not know that layout; Deferred clears the history before each render).
	constexpr std::array<std::string_view, 4> kSupported{ "ISSAOComposite", "ISApplyVolumetricLighting", "ISCompositeLensFlareVolumetricLighting", "ISWaterBlend" };

	bool Wanted(std::string_view a_name)
	{
		if (a_name == kSupported[0])
			return LinearLighting::Active();
		if (a_name == kSupported[3])
			return Deferred::WaterHistoryOurs();
		return VolumetricLighting_ReplicasWanted();
	}

	struct Var
	{
		std::string name;
		UINT        offset = 0;  // bytes
	};

	struct Input
	{
		std::string semantic;
		UINT        index = 0;
		UINT        reg = 0;
		BYTE        used = 0;  // components the replica reads
	};

	struct Entry
	{
		std::atomic<int>          state{ 0 };  // 0 compiling, 1 compiled, 2 failed
		ComPtr<ID3D11PixelShader> ps;
		std::vector<Var>          vars;    // used b2 variables
		std::vector<Input>        inputs;  // PS input signature
		std::string               error;   // reflection-time rejection reason
		int                       verdict = 0;  // render thread only: 0 unchecked, 1 accepted, 2 rejected
		bool                      linear = false;  // compiled with ENABLE_LL (rebuilt when Linear Lighting switches)
		const void*               verifiedVS = nullptr;  // vanilla pair the verdict was made against
		const void*               verifiedPS = nullptr;
	};

	std::mutex                                                      g_lock;
	std::unordered_map<const RE::BSShader*, std::shared_ptr<Entry>> g_entries;
	std::uint32_t                                                   g_generation = 0;

	bool Supported(const RE::BSImagespaceShader& a_shader)
	{
		if (!a_shader.originalShaderName)
			return false;
		const std::string_view name{ a_shader.originalShaderName };
		return std::ranges::find(kSupported, name) != kSupported.end();
	}

	const char* NameOf(const RE::BSImagespaceShader& a_shader)
	{
		return a_shader.name ? a_shader.name : (a_shader.originalShaderName ? a_shader.originalShaderName : "?");
	}

	bool IEquals(std::string_view a, std::string_view b)
	{
		return a.size() == b.size() && std::equal(a.begin(), a.end(), b.begin(), [](char x, char y) { return std::tolower(static_cast<unsigned char>(x)) == std::tolower(static_cast<unsigned char>(y)); });
	}

	// worker thread: reflection of the compiled replica (D3DStripShader in ShaderCompiler keeps RDEF/ISGN)
	void Reflect(ID3DBlob* a_code, Entry& a_entry)
	{
		ComPtr<ID3D11ShaderReflection> refl;
		if (FAILED(D3DReflect(a_code->GetBufferPointer(), a_code->GetBufferSize(), IID_PPV_ARGS(&refl)))) {
			a_entry.error = "replica reflection failed";
			return;
		}
		D3D11_SHADER_DESC desc{};
		refl->GetDesc(&desc);
		for (UINT i = 0; i < desc.ConstantBuffers; ++i) {
			auto*                    cb = refl->GetConstantBufferByIndex(i);
			D3D11_SHADER_BUFFER_DESC cbd{};
			if (FAILED(cb->GetDesc(&cbd)) || cbd.Type != D3D_CT_CBUFFER)
				continue;
			D3D11_SHADER_INPUT_BIND_DESC bind{};
			if (FAILED(refl->GetResourceBindingDescByName(cbd.Name, &bind)))
				continue;  // declared but never bound (unused)
			const UINT slot = bind.BindPoint;
			if (slot == 4 || slot == 5 || slot == 6 || slot == 12 || slot == 13)
				continue;
			if (slot != 2) {
				a_entry.error = std::format("replica uses cbuffer {} at b{} (the engine fills only b2 for ImageSpace)", cbd.Name, slot);
				return;
			}
			for (UINT v = 0; v < cbd.Variables; ++v) {
				D3D11_SHADER_VARIABLE_DESC vd{};
				if (SUCCEEDED(cb->GetVariableByIndex(v)->GetDesc(&vd)) && (vd.uFlags & D3D_SVF_USED))
					a_entry.vars.push_back({ vd.Name, vd.StartOffset });
			}
		}
		for (UINT i = 0; i < desc.InputParameters; ++i) {
			D3D11_SIGNATURE_PARAMETER_DESC p{};
			if (SUCCEEDED(refl->GetInputParameterDesc(i, &p)) && p.ReadWriteMask)
				a_entry.inputs.push_back({ p.SemanticName, p.SemanticIndex, p.Register, p.ReadWriteMask });
		}
	}

	struct OutputElement
	{
		std::string semantic;
		UINT        index = 0;
		UINT        reg = 0;
		BYTE        mask = 0;
	};

	// Output signature of the vanilla VS from its DXBC (BSGraphics::VertexShader keeps the bytecode).
	// Parsed by hand: vanilla blobs carry no RDEF, and only the OSGN/OSG1 chunk is needed.
	std::optional<std::vector<OutputElement>> VertexOutputs(const RE::BSGraphics::VertexShader& a_vs)
	{
		const auto* base = a_vs.rawBytecode;
		const std::size_t size = a_vs.byteCodeSize;
		auto u32 = [&](std::size_t at) -> std::optional<std::uint32_t> {
			if (at + 4 > size)
				return std::nullopt;
			std::uint32_t v;
			std::memcpy(&v, base + at, 4);
			return v;
		};
		if (size < 32 || std::memcmp(base, "DXBC", 4) != 0)
			return std::nullopt;
		const auto chunks = u32(28);
		if (!chunks || *chunks > 64)
			return std::nullopt;
		for (std::uint32_t c = 0; c < *chunks; ++c) {
			const auto at = u32(32 + 4 * c);
			if (!at || *at + 8 > size)
				return std::nullopt;
			const bool osgn = std::memcmp(base + *at, "OSGN", 4) == 0, osg1 = std::memcmp(base + *at, "OSG1", 4) == 0;
			if (!osgn && !osg1)
				continue;
			const std::size_t data = *at + 8, stride = osg1 ? 32 : 24, lead = osg1 ? 4 : 0;  // OSG1: stream index first
			const auto count = u32(data);
			if (!count || *count > 32)
				return std::nullopt;
			std::vector<OutputElement> out;
			for (std::uint32_t e = 0; e < *count; ++e) {
				const std::size_t el = data + 8 + e * stride + lead;
				const auto nameOff = u32(el), index = u32(el + 4), reg = u32(el + 16);
				if (!nameOff || !index || !reg || el + 21 > size || data + *nameOff >= size)
					return std::nullopt;
				const char* name = reinterpret_cast<const char*>(base + data + *nameOff);
				const std::size_t maxLen = size - (data + *nameOff);
				out.push_back({ std::string(name, strnlen(name, maxLen)), *index, *reg, base[el + 20] });
			}
			return out;
		}
		return std::nullopt;
	}

	// render thread, first use: the replica against the vanilla objects the engine bound for this technique
	std::string Verify(const RE::BSImagespaceShader& a_shader, const Entry& a_entry, const RE::BSGraphics::VertexShader& a_vs, const RE::BSGraphics::PixelShader& a_ps)
	{
		for (const auto& var : a_entry.vars) {
			std::optional<std::size_t> index;
			for (std::size_t i = 0; i < a_shader.psConstantNames.size(); ++i) {
				const std::string_view n{ a_shader.psConstantNames[static_cast<std::uint32_t>(i)].c_str() };
				if (n == var.name || (n.starts_with(var.name) && n.size() > var.name.size() && n[var.name.size()] == '[')) {
					index = i;
					break;
				}
			}
			if (!index)
				return std::format("replica reads {}, which the engine never writes for this shader", var.name);
			if (*index >= a_ps.constantTable.size())
				return std::format("{} is constant #{}, past the constant table", var.name, *index);
			const UINT vanilla = a_ps.constantTable[*index] * 4u;
			if (vanilla != var.offset)
				return std::format("{} at byte {} in the replica, {} in vanilla", var.name, var.offset, vanilla);
		}
		const auto outputs = VertexOutputs(a_vs);
		if (!outputs)
			return "vanilla vertex shader output signature unreadable";
		for (const auto& in : a_entry.inputs) {
			const bool found = std::ranges::any_of(*outputs, [&](const OutputElement& o) {
				return IEquals(o.semantic, in.semantic) && o.index == in.index && o.reg == in.reg && (o.mask & in.used) == in.used;
			});
			if (!found)
				return std::format("replica input {}{} (v{}) is not a vanilla VS output", in.semantic, in.index, in.reg);
		}
		return {};
	}

	std::shared_ptr<Entry> Request(RE::BSImagespaceShader& a_shader)
	{
		const auto gen = ShaderCompiler::Generation();
		std::scoped_lock lock(g_lock);
		if (gen != g_generation) {
			g_entries.clear();
			g_generation = gen;
		}
		if (auto it = g_entries.find(&a_shader); it != g_entries.end() && it->second->linear == LinearLighting::Active())
			return it->second;
		g_entries.erase(&a_shader);
		auto entry = std::make_shared<Entry>();
		g_entries.emplace(&a_shader, entry);

		// the engine's macros for this variant (APPLY_SAO / APPLY_FOG ...), read on the render thread
		std::array<RE::BSImagespaceShader::ShaderMacro, 64> macros{};
		a_shader.GetShaderMacros(macros.data());
		ShaderCompiler::Request req;
		req.defines.emplace_back("PSHADER", "");
		for (const auto& m : macros) {
			if (!m.name)
				break;
			req.defines.emplace_back(m.name, m.definition ? m.definition : "");
		}
		entry->linear = LinearLighting::Active();
		if (entry->linear)
			req.defines.emplace_back("ENABLE_LL", "");
		req.file = std::filesystem::path("Data") / "Shaders" / (std::string(a_shader.originalShaderName) + ".hlsl");
		req.target = "ps_5_0";
		if (!std::filesystem::exists(req.file)) {
			entry->state = 2;
			logger::warn("[ImageSpace] {}: {} missing, vanilla kept", NameOf(a_shader), req.file.string());
			return entry;
		}
		std::string name = NameOf(a_shader);
		ShaderCompiler::Enqueue([entry, req = std::move(req), name = std::move(name)]() {
			auto code = ShaderCompiler::Compile(req);
			if (code && SUCCEEDED(D3D::device->CreatePixelShader(code->GetBufferPointer(), code->GetBufferSize(), nullptr, &entry->ps))) {
				Reflect(code.Get(), *entry);
				entry->state = 1;
			} else {
				entry->state = 2;
				logger::warn("[ImageSpace] {}: replica failed to compile, vanilla kept", name);
			}
		});
		return entry;
	}
}

namespace
{
	bool g_replicaUsed = false;  // render thread only (ConsumeReplicaUsed)
}

namespace ImageSpaceShaders
{
	ID3D11PixelShader* GetPS(const RE::BSShader& a_shader, const RE::BSGraphics::VertexShader* a_vanillaVS, const RE::BSGraphics::PixelShader* a_vanillaPS)
	{
		const auto& core = Config::Get();
		if (!a_vanillaVS || !a_vanillaPS || a_shader.shaderType.get() != RE::BSShader::Type::ImageSpace ||
			!core.replaceShaders || !core.classes[RE::BSShader::Type::ImageSpace])
			return nullptr;
		// GetShaderMacros is a non-const virtual that only fills the array (CS const_casts the same way)
		auto& shader = const_cast<RE::BSImagespaceShader&>(static_cast<const RE::BSImagespaceShader&>(a_shader));
		if (shader.isComputeShader || !Supported(shader) || !Wanted(shader.originalShaderName))
			return nullptr;

		auto entry = Request(shader);
		if (entry->state != 1)
			return nullptr;
		if (entry->verifiedVS != a_vanillaVS || entry->verifiedPS != a_vanillaPS) {
			entry->verdict = 0;  // first use, or the engine bound another vanilla pair for this object: check again
			entry->verifiedVS = a_vanillaVS;
			entry->verifiedPS = a_vanillaPS;
		}
		if (entry->verdict == 0) {
			std::string reason = entry->error.empty() ? Verify(shader, *entry, *a_vanillaVS, *a_vanillaPS) : entry->error;
			entry->verdict = reason.empty() ? 1 : 2;
			if (reason.empty())
				logger::info("[ImageSpace] {}: replica pixel shader active ({} constants + {} inputs verified)", NameOf(shader), entry->vars.size(), entry->inputs.size());
			else
				logger::warn("[ImageSpace] {}: replica rejected ({}); vanilla kept", NameOf(shader), reason);
		}
		if (entry->verdict != 1)
			return nullptr;
		if (std::string_view{ shader.originalShaderName } == kSupported[0]) {
			g_replicaUsed = true;  // ER fog asks about the fog composite only
			ERVolumetricFog_BeforeFogComposite();  // its b13 flag must be this frame's before the draw (review ER-6)
		}
		return entry->ps.Get();
	}

	bool ReplicaActive(std::string_view a_name)
	{
		const auto& core = Config::Get();
		if (!core.replaceShaders || !core.classes[RE::BSShader::Type::ImageSpace] || !Wanted(a_name))
			return false;
		std::scoped_lock lock(g_lock);
		return std::ranges::any_of(g_entries, [&](const auto& a_kv) {
			const auto& shader = static_cast<const RE::BSImagespaceShader&>(*a_kv.first);
			return shader.originalShaderName && a_name == shader.originalShaderName && a_kv.second->state == 1 && a_kv.second->verdict == 1;
		});
	}

	bool ConsumeReplicaUsed()
	{
		return std::exchange(g_replicaUsed, false);
	}

	void Clear()
	{
		std::scoped_lock lock(g_lock);
		g_entries.clear();
	}

	std::string_view SupportedList()
	{
		return "SSAO composite (vanilla fog, Linear Lighting only); volumetric lighting apply + composite (Volumetric Lighting); water blend (RGBA16F water history)";
	}
}
