// ERAOShadows: ER AO + contact shadows (roadmap step 3). The Community Shaders ports it replaces (ScreenSpaceGI,
// ScreenSpaceShadows) ask these before doing anything, so the ER and CS versions never apply at once: while ER AO
// runs, SSGI stands down; while ER contact shadows run, CS contact shadows stand down.
#pragma once

namespace ERAOShadows
{
	bool AOActive();       // feature enabled, not failed, AO ticked
	bool ShadowsActive();  // feature enabled, not failed, contact shadows ticked
}
