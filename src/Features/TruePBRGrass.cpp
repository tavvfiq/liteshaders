// True PBR grass: see TruePBRGrass.h. Port of Bottled Shaders src/TruePBR.cpp (SetupGrassMaterial, SetGrassPBRTextures,
// GetGrassPBRConstants, BSGrassShaderProperty_GetRenderPasses, BSGrassShader_SetupTechnique / SetupMaterial) and
// src/Hooks.cpp GrassExtensions (BSGrassShaderProperty ctor, SetupGeometry grass flags), GPL-3.0.
// LiteShaders differences: technique 9 is set up by the vanilla FlatLit technique (Requested() + Hooks.cpp lookup) instead
// of a CS-owned technique object, and the PerMaterial constants go to PS b1 from a LiteShaders buffer (no PS object).
#include "Features/TruePBRGrass.h"

#include "D3D.h"
#include "Features/LinearLighting.h"
#include "Features/TruePBR.h"
#include "Features/TruePBR/BSLightingShaderMaterialPBR.h"
#include "Hook.h"
#include "Hooks.h"
#include "ShaderCache.h"
#include "SharedData.h"

#include <intrin.h>

namespace
{
	constexpr std::uint32_t kPbrPass = 0x5C000042;      // CS: grass pass enum selecting the TruePbr technique
	constexpr std::uint32_t kFlatLitPass = 0x5C000030;  // vanilla GrassDirOnlyFlatLit: its setup stands in for it
	constexpr std::uint32_t kDepthPass = 0x5C00005C;    // GrassRenderDepth: never PBR
	constexpr std::uint32_t kSphereNormalFlag = 1u << 3, kPbrFlag = 1u << 22;  // Permutation ExtraFlags
	constexpr std::uint32_t kSolidFlag = 1u << 23;                            // ExtraFlags::GrassSolid (LiteShaders)

	bool                 g_requested = false;      // render thread: inside the stand-in SetupTechnique
	bool                 g_bucketMaterial = false;  // Grass Optimizations bound a bucket window at PS b1
	bool                 g_haveConstants = false;
	GrassPBRConstants    g_constants{}, g_uploaded{};
	bool                 g_uploadedValid = false;
	ComPtr<ID3D11Buffer> g_cb;
	std::atomic<std::uint32_t> g_converted{ 0 }, g_sourceMissing{ 0 };

	auto& GraphicsState() { return RE::BSGraphics::State::GetSingleton()->GetRuntimeData(); }

	bool IsPBRMaterial(const RE::BSShaderMaterial* a_material)
	{
		static const void* vtable = [] { BSLightingShaderMaterialPBR m; return *reinterpret_cast<void**>(&m); }();
		return a_material && *reinterpret_cast<void* const*>(a_material) == vtable;
	}

	// PBR grass draws only while True PBR renders and grass replacement is on (else the vanilla FlatLit pass stays)
	bool Renders() { return TruePBR::Get().Renderable() && ShaderCache::Enabled(RE::BSShader::Type::Grass); }

	// the caller's stack slot is a guess tied to the runtime's code: read it only when it is a readable lighting property
	bool IsLightingProperty(const void* a_ptr)
	{
		if (!a_ptr || reinterpret_cast<std::uintptr_t>(a_ptr) & 7)
			return false;
		MEMORY_BASIC_INFORMATION mbi{};
		if (!VirtualQuery(a_ptr, &mbi, sizeof(mbi)) || mbi.State != MEM_COMMIT || (mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD)) ||
			!(mbi.Protect & (PAGE_READONLY | PAGE_READWRITE | PAGE_WRITECOPY | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE)))
			return false;
		static const std::uintptr_t vtable = REL::Relocation<std::uintptr_t>{ RE::VTABLE_BSLightingShaderProperty[0] }.address();
		return *reinterpret_cast<const std::uintptr_t*>(a_ptr) == vtable;
	}

	bool HasFeaturesTexture0(const BSLightingShaderMaterialPBR* m) { return m->featuresTexture0 && m->featuresTexture0 != GraphicsState().defaultTextureWhite; }
	bool HasFeaturesTexture1(const BSLightingShaderMaterialPBR* m) { return m->featuresTexture1 && m->featuresTexture1 != GraphicsState().defaultTextureWhite; }
	bool HasEmissive(const BSLightingShaderMaterialPBR* m) { return m->emissiveTexture && m->emissiveTexture != GraphicsState().defaultTextureBlack; }

	// Bottled TruePBR::SetupGrassMaterial: the grass property gets a PBR copy of its model's material, diffuse kept
	void SetupGrassMaterial(RE::BSLightingShaderProperty* a_source, RE::BSLightingShaderProperty* a_grass)
	{
		using enum RE::BSShaderProperty::EShaderPropertyFlag8;
		if (!a_source->flags.any(RE::BSShaderProperty::EShaderPropertyFlag::kVertexLighting) || !IsPBRMaterial(a_source->material))
			return;
		auto* sourceMaterial = static_cast<BSLightingShaderMaterialPBR*>(a_source->material);
		BSLightingShaderMaterialPBR grassMaterial;
		grassMaterial.CopyMembers(sourceMaterial);
		if (a_grass->material) {
			auto* generated = static_cast<RE::BSLightingShaderMaterialBase*>(a_grass->material);
			grassMaterial.diffuseTexture = generated->diffuseTexture;
			grassMaterial.textureClampMode = generated->textureClampMode;
		}
		const auto& stateData = GraphicsState();
		if (!grassMaterial.diffuseTexture)
			grassMaterial.diffuseTexture = stateData.defaultTextureWhite;
		if (!grassMaterial.normalTexture)
			grassMaterial.normalTexture = stateData.defaultTextureNormalMap;
		if (!grassMaterial.rmaosTexture)
			grassMaterial.rmaosTexture = stateData.defaultTextureWhite;
		a_grass->SetMaterial(&grassMaterial, true);
		a_grass->SetFlags(kMenuScreen, true);
		// GRASS_LIGHTING's sphere normals (Bottled sets this for every grass; here only for PBR grass, vanilla untouched)
		if (a_source->flags.any(RE::BSShaderProperty::EShaderPropertyFlag::kEffectLighting))
			a_grass->SetFlags(kEffectLighting, true);
		g_converted.fetch_add(1, std::memory_order_relaxed);
	}

	// ---- hooks ----
	struct BSGrassShaderProperty_ctor
	{
		static RE::BSLightingShaderProperty* thunk(RE::BSLightingShaderProperty* a_property)
		{
			// Bottled: the caller's source lighting property sits at a fixed stack slot (AE 0x68, SE 0x70)
			const auto stack = reinterpret_cast<std::uintptr_t>(_AddressOfReturnAddress());
			auto* source = *reinterpret_cast<RE::BSLightingShaderProperty**>(stack + (REL::Module::IsAE() ? 0x68 : 0x70));
			auto* grass = func(a_property);
			const auto& pbr = TruePBR::Get();
			if (grass && pbr.enabled && !pbr.failed) {
				if (IsLightingProperty(source))
					SetupGrassMaterial(source, grass);
				else if (g_sourceMissing.fetch_add(1, std::memory_order_relaxed) == 0)
					logger::warn("[TruePBR] grass property: no lighting property at the expected stack slot; PBR grass off for such shapes");
			}
			return grass;
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	struct BSGrassShaderProperty_GetRenderPasses
	{
		static RE::BSShaderProperty::RenderPassArray* thunk(RE::BSLightingShaderProperty* a_property, RE::BSGeometry* a_geometry, std::uint32_t a_flags, RE::BSShaderAccumulator* a_accumulator)
		{
			auto* passes = func(a_property, a_geometry, a_flags, a_accumulator);
			if (!passes || !TruePBRGrass::IsPBRGrass(a_property) || !Renders())
				return passes;
			for (auto* pass = passes->head; pass; pass = pass->next) {
				if (pass->shader && pass->shader->shaderType == RE::BSShader::Type::Grass && pass->passEnum != kDepthPass)
					pass->passEnum = kPbrPass;
			}
			return passes;
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	struct BSGrassShader_SetupTechnique
	{
		static bool thunk(RE::BSShader* a_shader, std::uint32_t a_technique)
		{
			if (a_technique != kPbrPass)
				return func(a_shader, a_technique);
			g_requested = true;  // Hooks.cpp BeginTechnique: replica lookup as technique 9
			const bool result = func(a_shader, kFlatLitPass);
			g_requested = false;
			return result;
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	struct BSGrassShader_SetupMaterial
	{
		static void thunk(RE::BSShader* a_shader, const RE::BSLightingShaderMaterialBase* a_material)
		{
			func(a_shader, a_material);
			TruePBRGrass::SetupMaterial(a_material);
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	struct BSGrassShader_SetupGeometry
	{
		static void thunk(RE::BSShader* a_shader, RE::BSRenderPass* a_pass, std::uint32_t a_flags)
		{
			const auto* property = a_pass && a_pass->geometry ? static_cast<const RE::BSShaderProperty*>(a_pass->geometry->GetGeometryRuntimeData().shaderProperty.get()) : nullptr;
			// Grass Optimizations (inner or outer in the slot-6 chain) overrides both for its buckets in SetupOptimizedPass
			g_bucketMaterial = false;
			bool solid = false;
			if (a_pass && a_pass->geometry) {
				// grass meshes are rooted at the model origin: the bound centre sits about halfway up (Bottled)
				const auto& bound = a_pass->geometry->GetModelData().modelBound;
				SharedData::permutation.GrassCanopyHeight = bound.center.z > 1.0f ? 2.0f * bound.center.z : std::max(bound.center.z + bound.radius, 1.0f);
				solid = TruePBRGrass::IsSolidGrass(bound.center.z, bound.radius);
			}
			TruePBRGrass::SetDrawFlags(property && property->flags.any(RE::BSShaderProperty::EShaderPropertyFlag::kEffectLighting),
				TruePBRGrass::IsPBRGrass(property), solid);
			func(a_shader, a_pass, a_flags);
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};
}

namespace TruePBRGrass
{
	// Sites: Bottled Hooks.cpp (BSGrassShaderProperty ctor call 15214/15383 + 0x45B / 0x4F5 / 0x4FD, E8-checked) and
	// TruePBR.cpp (BSGrassShaderProperty slot 0x2A, BSGrassShader slots 2 / 4); SetupGeometry slot 6 for the b4 flags.
	// Vtable slots chain with GrassCollision (2), GrassOptimizations (4, 6): every thunk calls the previous one.
	void Install()
	{
		const auto site = REL::RelocationID(15214, 15383).address() + hook::Select<std::uintptr_t>(0x45B, 0x4F5, 0x4FD);
		if (!hook::CallSite<BSGrassShaderProperty_ctor>("[TruePBR] grass property ctor", site))
			throw std::runtime_error("the grass property constructor call site is not an E8 call (see log)");
		REL::Relocation<std::uintptr_t> propertyVtbl{ RE::VTABLE_BSGrassShaderProperty[0] };
		BSGrassShaderProperty_GetRenderPasses::func = propertyVtbl.write_vfunc(0x2A, BSGrassShaderProperty_GetRenderPasses::thunk);
		REL::Relocation<std::uintptr_t> shaderVtbl{ RE::VTABLE_BSGrassShader[0] };
		BSGrassShader_SetupTechnique::func = shaderVtbl.write_vfunc(0x2, BSGrassShader_SetupTechnique::thunk);
		BSGrassShader_SetupMaterial::func = shaderVtbl.write_vfunc(0x4, BSGrassShader_SetupMaterial::thunk);
		BSGrassShader_SetupGeometry::func = shaderVtbl.write_vfunc(0x6, BSGrassShader_SetupGeometry::thunk);
		logger::info("[TruePBR] PBR grass hooks installed: property ctor call site, GetRenderPasses, SetupTechnique / Material / Geometry");
	}

	bool Requested() { return g_requested; }

	void SetTextures(const BSLightingShaderMaterialPBR* a_material)
	{
		auto* shadowState = RE::BSGraphics::RendererShadowState::GetSingleton();
		const auto clamp = static_cast<RE::BSGraphics::TextureAddressMode>(a_material->textureClampMode);
		auto bind = [&](std::size_t a_slot, const RE::NiPointer<RE::NiSourceTexture>& a_texture) {
			if (!a_texture)
				return;
			shadowState->SetPSTexture(a_slot, a_texture->rendererTexture);
			shadowState->SetPSTextureAddressMode(a_slot, clamp);
			shadowState->SetPSTextureFilterMode(a_slot, RE::BSGraphics::TextureFilterMode::kAnisotropic);
		};
		bind(2, a_material->normalTexture);
		bind(3, a_material->rmaosTexture);
		if (HasFeaturesTexture0(a_material))
			bind(4, a_material->featuresTexture0);
		if (HasFeaturesTexture1(a_material))
			bind(5, a_material->featuresTexture1);
		if (HasEmissive(a_material))
			bind(6, a_material->emissiveTexture);
	}

	GrassPBRConstants Constants(const BSLightingShaderMaterialPBR* m)
	{
		const auto noLayer = !m->pbrFlags.any(PBRFlags::TwoLayer) && !m->pbrFlags.any(PBRFlags::HairMarschner);
		std::uint32_t flags = 0;
		const bool hasSubsurface = m->pbrFlags.any(PBRFlags::Subsurface) && noLayer;
		if (hasSubsurface) {
			flags |= static_cast<std::uint32_t>(PBRShaderFlags::Subsurface);
			if (HasFeaturesTexture0(m))
				flags |= static_cast<std::uint32_t>(PBRShaderFlags::HasFeaturesTexture0);
		}
		const bool hasFuzz = m->pbrFlags.any(PBRFlags::Fuzz) && noLayer;
		if (hasFuzz) {
			flags |= static_cast<std::uint32_t>(PBRShaderFlags::Fuzz);
			if (HasFeaturesTexture1(m))
				flags |= static_cast<std::uint32_t>(PBRShaderFlags::HasFeaturesTexture1);
		}
		if (HasEmissive(m))
			flags |= static_cast<std::uint32_t>(PBRShaderFlags::HasEmissive);
		const auto& sss = m->GetSubsurfaceColor();
		const auto& fuzz = m->GetFuzzColor();
		const auto& thin = m->GetThinSurfaceParameters();
		GrassPBRConstants c;
		c.flags = flags;
		c.params1 = { m->GetRoughnessScale(), m->GetSpecularLevel(), LinearLighting::EmitColorMult() };
		c.params2 = { hasSubsurface ? sss.red : 0.0f, hasSubsurface ? sss.green : 0.0f, hasSubsurface ? sss.blue : 0.0f, hasSubsurface ? m->GetSubsurfaceOpacity() : 1.0f };
		c.params3 = { hasFuzz ? fuzz.red : 0.0f, hasFuzz ? fuzz.green : 0.0f, hasFuzz ? fuzz.blue : 0.0f, hasFuzz ? m->GetFuzzWeight() : 0.0f };
		c.params4 = { m->GetSubsurfaceBalance(), thin[0], thin[1], thin[2] };
		c.params5 = { m->GetFuzzRoughness(), 0.0f, 0.0f, 0.0f };
		return c;
	}

	void SetupMaterial(const RE::BSLightingShaderMaterialBase* a_material)
	{
		if (!Hooks::GrassPBRTechnique() || !IsPBRMaterial(a_material))
			return;
		const auto* m = static_cast<const BSLightingShaderMaterialPBR*>(a_material);
		SetTextures(m);
		g_constants = Constants(m);
		g_haveConstants = true;
	}

	void SetDrawFlags(bool a_sphereNormal, bool a_pbr, bool a_solid)
	{
		auto& extra = SharedData::permutation.ExtraShaderDescriptor;
		extra = (extra & ~(kSphereNormalFlag | kPbrFlag | kSolidFlag)) | (a_sphereNormal ? kSphereNormalFlag : 0u) | (a_pbr ? kPbrFlag : 0u) |
		        (a_solid ? kSolidFlag : 0u);
	}

	bool IsSolidGrass(float a_centerZ, float a_radius) { return a_radius > 0.0f && a_centerZ < 0.12f * a_radius; }

	void BucketBoundMaterial(bool a_bound) { g_bucketMaterial = a_bound; }

	bool IsPBRGrass(const RE::BSShaderProperty* a_property)
	{
		return a_property && a_property->flags.any(RE::BSShaderProperty::EShaderPropertyFlag::kMenuScreen) && IsPBRMaterial(a_property->material);
	}

	void OnDraw()
	{
		if (!g_haveConstants || g_bucketMaterial || !Hooks::GrassPBRTechnique() || !Hooks::ReplacedTechnique())
			return;
		auto* c = D3D::context;
		if (!g_cb) {
			const D3D11_BUFFER_DESC desc{ sizeof(GrassPBRConstants), D3D11_USAGE_DYNAMIC, D3D11_BIND_CONSTANT_BUFFER, D3D11_CPU_ACCESS_WRITE, 0, 0 };
			if (FAILED(D3D::device->CreateBuffer(&desc, nullptr, &g_cb))) {
				g_haveConstants = false;
				logger::error("[TruePBR] PBR grass constant buffer creation failed");
				return;
			}
		}
		if (!g_uploadedValid || !(g_uploaded == g_constants)) {
			D3D11_MAPPED_SUBRESOURCE mapped{};
			if (FAILED(c->Map(g_cb.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped)))
				return;
			std::memcpy(mapped.pData, &g_constants, sizeof(g_constants));
			c->Unmap(g_cb.Get(), 0);
			g_uploaded = g_constants;
			g_uploadedValid = true;
		}
		ID3D11Buffer* cb = g_cb.Get();
		c->PSSetConstantBuffers(1, 1, &cb);
	}

	std::uint32_t ConvertedCount() { return g_converted.load(std::memory_order_relaxed); }
}
