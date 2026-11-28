#pragma once

#include "names.h"

namespace tsuchi {

constexpr uint32_t kNightPresetLimit = 3;

bool night_presets_supported();
TSUCHI_Result publish_night_preset(const void* owner, game::Name area_level, uint32_t index,
                                  TSUCHI_Object table, const char* row, uint32_t camp);
TSUCHI_Result publish_dandori_preset(const void* owner, game::Name floor, TSUCHI_Object table, const char* row);
bool night_area_ready(void* story, game::Name area_level, uint32_t stage_count);
// For an area never visited by day: opens its expeditions with the game's setter once every declared preset is
// registered, as the game opens those of an area visited by day. True when the area is open.
bool night_area_open(void* story, game::Name area_level, uint32_t stage_count);

// The native route can still read a stopped mod's preset until it leaves the menu or journey.
void remove_night_presets(const void* owner);
void reap_night_presets();

} // namespace tsuchi
