#pragma once

#include "names.h"
#include "tsuchi/core.h"

namespace tsuchi {

TSUCHI_Result ensure_hub_dandori_stage_menu(TSUCHI_Mod* framework);

// The admitted assets and UI row stay pinned for the process. The key names the
// cave, the floor key names its first child, and the world key names that child's
// cooked level. The game's scene array must contain both scenes before admission.
TSUCHI_Result register_hub_dandori_stage(TSUCHI_Mod* mod, bool battle, game::Name key,
                                        game::Name floor_key, game::Name world_key,
                                        uint64_t cave_scene, uint64_t floor_scene, uint64_t ui_row);

} // namespace tsuchi
