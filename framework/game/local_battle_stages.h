#pragma once

#include "names.h"
#include "tsuchi/core.h"

namespace tsuchi {

// Qualifies the build and installs the title-screen Dandori Battle list hook.
TSUCHI_Result ensure_local_battle_stage_menu(TSUCHI_Mod* framework);

// Publishes the name of an admitted scene without its SD_ prefix. With `unlocked`, a config record made for the
// stage starts unlocked, so the title list shows it before the stage ahead of it is won.
TSUCHI_Result register_local_battle_stage(TSUCHI_Mod* mod, game::Name scene, bool unlocked = false);

} // namespace tsuchi
