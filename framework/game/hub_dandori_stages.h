// The hub's Dandori Battle and Dandori Challenge stages that mods add: Corgwin's and Jin's lists, the story's
// record of each stage, and starting one without its list. docs/internals/added-maps.md has the limits.
#pragma once

#include "ids.h"
#include "names.h"
#include "tsuchi/core.h"

namespace tsuchi {

TSUCHI_Result ensure_hub_dandori_stage_menu(TSUCHI_Mod* framework);

// The admitted assets and UI row stay pinned for the process. The key names the
// cave, the floor key names its first child, and the world key names that child's
// cooked level. The game's scene array must contain both scenes before admission.
// `id` is the stage's ID in the mod's manifest and `area` the ID of the area whose
// story record holds the stage's cave record, as story.travel takes one. With `unlocked`, a cave record made
// for the stage starts cleared, so the hub lists it before the player has won it.
TSUCHI_Result register_hub_dandori_stage(TSUCHI_Mod* mod, const char* id, const char* area, bool battle,
                                        game::Name key, game::Name floor_key, game::Name world_key,
                                        uint64_t cave_scene, uint64_t floor_scene, uint64_t ui_row, bool unlocked = false);

// An added cave's row of the cave table (UICaveInfoTable), which the game finds by the cave's key once a stock lookup
// misses, while the mod runs. Needs ensure_hub_dandori_stage_menu first.
TSUCHI_Result register_cave_ui_row(TSUCHI_Mod* mod, game::Name key, uint64_t ui_row);

// For story.play_stage: the running stage with this ID (`<mod>:<stage>`), its cave record made ready in `story`,
// the key of the floor scene the journey opens (its name without `SD_`) and the journey's mode. TSUCHI_NOT_FOUND for no running stage of that ID,
// TSUCHI_NOT_READY while its area has no record in the story, TSUCHI_UNSUPPORTED on a build without the start.
TSUCHI_Result prepare_hub_stage(const char* id, uint64_t story, game::Name& level, uint8_t& mode);
// Whether a running mod has a usable stage with this ID, and whether it is a battle. Nothing in the story changes.
TSUCHI_Result find_hub_stage(const char* id, bool& battle);
// The ID (`<mod>:<stage>`) of the running usable stage whose floor or cave scene key is `key`, and whether it is a battle.
bool hub_stage_id(const char* key, char id[kIdBytes], bool& battle);
// The next journey in `mode` answers its list with `level` instead of showing it, as Start would.
// Lasts until that journey asks or a few seconds pass.
TSUCHI_Result expect_hub_stage(game::Name level, uint8_t mode);
// Drops the expected answer, for a journey that could not be asked for after all.
void forget_hub_stage();

} // namespace tsuchi
