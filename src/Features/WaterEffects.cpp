// Water Effects: sun caustics on terrain / objects / grass under water, and parallax on the water surface normals.
// Base = Bottled Shaders' Water Effects (src/Features/WaterEffects.cpp/.h, a core feature there: always on, no settings).
// The replica HLSL already carries its shader path (WATER_EFFECTS in Lighting / RunGrass -> WaterEffects/WaterCaustics.hlsli,
// Water -> WaterEffects/WaterParallax.hlsli); this file supplies what the Bottled C++ supplies:
//   - the caustics texture Data\Shaders\WaterEffects\watercaustics.dds (Bottled's file, same path) at PS t65
//     (Bottled Prepass binds it there; here SharedData::SetWaterCausticsView keeps it bound like the other slots);
//   - define WATER_EFFECTS (Bottled HasShaderDefine: every class).
// Caustics follow the b5 WaterData tiles (SharedData.cpp, Bottled TryGetWaterData): under a cell's water height only.
// A missing texture fails the feature: the HLSL would read 0 caustics and black out sunlight under water.
#include "D3D.h"
#include "Feature.h"
#include "SharedData.h"

#include <directxtk/DDSTextureLoader.h>
#include <imgui.h>
#include <wrl/client.h>

class WaterEffects final : public Feature
{
public:
	std::string_view Id() const override { return "WaterEffects"; }
	std::string_view DisplayName() const override { return "Water Effects"; }

	void SetupResources() override
	{
		if (caustics)
			return;
		// Bottled: CreateDDSTextureFromFile(L"Data\\Shaders\\WaterEffects\\watercaustics.dds")
		if (FAILED(DirectX::CreateDDSTextureFromFile(D3D::device, D3D::context, L"Data\\Shaders\\WaterEffects\\watercaustics.dds", nullptr, caustics.GetAddressOf())))
			throw std::runtime_error("Data\\Shaders\\WaterEffects\\watercaustics.dds missing or unreadable");
		SharedData::SetWaterCausticsView(caustics.Get());
		logger::info("[WaterEffects] caustics texture loaded (PS t{})", SharedData::kWaterCausticsSlot);
	}

	void DrawSettings() override
	{
		ImGui::TextWrapped("Sun caustics under water (Lighting, grass) and water-surface parallax. Bottled core feature: no settings.");
		ImGui::Text("Caustics texture: %s", caustics ? "loaded" : "missing");
	}

	void ShaderDefines(std::vector<std::pair<std::string, std::string>>& a_out) const override { a_out.emplace_back("WATER_EFFECTS", ""); }

private:
	Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> caustics;
};

static Feature::Registrar<WaterEffects> reg;
