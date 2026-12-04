// Grass Optimizations mesh library (port of Bottled Shaders GrassOptimizations/GrassMeshLibrary.cpp, GPL-3.0):
// mesh identities by model stem and the per-bucket draw proxy. LOD meshes, the complex-texture probe and PBR grass
// are not ported (see GrassMeshLibrary.h).
#include "Features/GrassOptimizations/GrassMeshLibrary.h"

#include "Features/TruePBR/BSLightingShaderMaterialPBR.h"
#include "Features/TruePBRGrass.h"

std::string GrassMeshLibrary::StemOf(const char* path)
{
	const std::string_view p = path;
	const size_t slash = p.find_last_of("\\/");
	const size_t start = slash == std::string::npos ? 0 : slash + 1;
	const size_t dot = p.find_last_of('.');
	const size_t len = (dot == std::string::npos || dot < start) ? std::string::npos : dot - start;
	return std::string(p.substr(start, len));
}

GrassMeshLibrary::MeshRecord& GrassMeshLibrary::RegisterMesh(const char* modelPath)
{
	const auto stem = StemOf(modelPath);
	std::scoped_lock lock(meshMutex);
	auto [entry, inserted] = meshes.try_emplace(stem);
	if (inserted)
		entry->second.stem = stem;

	return entry->second;
}

// ---- bucket draw proxy: a clone of the first captured shape with the bucket's own property and material ----
bool GrassMeshLibrary::CreateAsset(GrassAsset& asset, RE::BSMultiStreamInstanceTriShape* geometryTemplate)
{
	asset.proxy.reset(static_cast<RE::BSMultiStreamInstanceTriShape*>(geometryTemplate->Clone()));
	if (!asset.proxy)
		return false;

	auto& geometry = asset.proxy->GetGeometryRuntimeData();
	geometry.vertexDesc = std::bit_cast<RE::BSGraphics::VertexDesc>(asset.key.descVal);
	geometry.shaderProperty.reset(static_cast<RE::BSShaderProperty*>(geometry.shaderProperty->Clone()));

	auto* property = static_cast<RE::BSGrassShaderProperty*>(geometry.shaderProperty.get());
	property->SetMaterial(asset.material.get(), false);
	property->wavePeriod = asset.key.draw.wavePeriod;

	if (asset.key.draw.uniformScale)
		property->flags.set(RE::BSShaderProperty::EShaderPropertyFlag::kUniformScale);
	else
		property->flags.reset(RE::BSShaderProperty::EShaderPropertyFlag::kUniformScale);

	if (asset.key.draw.pbrMaterial)
		property->flags.set(RE::BSShaderProperty::EShaderPropertyFlag::kMenuScreen);
	else
		property->flags.reset(RE::BSShaderProperty::EShaderPropertyFlag::kMenuScreen);

	if (asset.key.draw.sphereNormal)
		property->flags.set(RE::BSShaderProperty::EShaderPropertyFlag::kEffectLighting);
	else
		property->flags.reset(RE::BSShaderProperty::EShaderPropertyFlag::kEffectLighting);

	++asset.key.mesh->activeBuckets;

	return true;
}

void GrassMeshLibrary::ReleaseAsset(const GrassAsset& asset)
{
	ReleaseMesh(*asset.key.mesh);
}

GrassMaterialKey GrassMeshLibrary::CaptureMaterial(RE::BSShaderMaterial* material, bool pbr)
{
	auto* m = static_cast<RE::BSLightingShaderMaterialBase*>(material);
	GrassMaterialKey key;
	key.textures[0] = m->diffuseTexture.get();
	if (pbr) {
		auto* pm = static_cast<BSLightingShaderMaterialPBR*>(material);
		key.textures = { m->diffuseTexture.get(), m->normalTexture.get(), pm->rmaosTexture.get(), pm->featuresTexture0.get(), pm->featuresTexture1.get(), pm->emissiveTexture.get() };
		key.clampMode = (uint32_t)m->textureClampMode;
		key.constants = TruePBRGrass::Constants(pm);
	}
	return key;
}
