#pragma once

#include "names.h"
#include "tsuchi/core.h"

namespace tsuchi {

// Qualifies the build and installs the title-screen Dandori Battle list hook.
TSUCHI_Result ensure_local_battle_stage_menu(TSUCHI_Mod* framework);

// Publishes the name of an admitted scene without its SD_ prefix.
TSUCHI_Result register_local_battle_stage(TSUCHI_Mod* mod, game::Name scene);

} // namespace tsuchi
