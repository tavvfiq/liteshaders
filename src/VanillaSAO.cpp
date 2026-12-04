// VanillaSAO: shared save / restore of the vanilla SAO switch (see VanillaSAO.h).
#include "VanillaSAO.h"

namespace
{
	std::uint32_t g_owners = 0;
	bool          g_saved = false;
	bool          g_original = true;
}

namespace VanillaSAO
{
	void Request(std::uint32_t a_owner, bool a_suppress, std::string_view a_tag)
	{
		// CS DrawSSGI: BSImagespaceShaderISSAOBlurH is really SAOEffectParams (CommonLib ImageSpaceManager.h)
		auto* ism = RE::ImageSpaceManager::GetSingleton();
		auto* sao = ism ? ism->GetRuntimeData().BSImagespaceShaderISSAOBlurH : nullptr;
		if (!sao)
			return;
		g_owners = a_suppress ? (g_owners | a_owner) : (g_owners & ~a_owner);
		if (g_owners) {
			if (!g_saved) {
				g_original = sao->enableSAO;
				g_saved = true;
				logger::info("[{}] vanilla SAO off (was {})", a_tag, g_original);
			}
			sao->enableSAO = false;
		} else if (g_saved) {
			sao->enableSAO = g_original;
			g_saved = false;
			logger::info("[{}] vanilla SAO restored ({})", a_tag, g_original);
		}
	}
}
