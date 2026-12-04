// ERAOShadows: ER AO + contact shadows (roadmap step 3). The CS SSGI port asks AOActive() before doing anything, so
// the ER and CS AO never apply at once: while ER AO runs, SSGI stands down. (CS contact shadows were removed in 0.27.7.)
#pragma once

namespace ERAOShadows
{
	bool AOActive();       // feature enabled, not failed, AO ticked
}
