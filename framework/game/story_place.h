// Where a story loaded from the title starts, when a mod names a place for game.load_story.
#pragma once
#include <stdint.h>

#include "tsuchi/core.h"

namespace tsuchi {

// Checks a place for game.load_story and keeps it for the next story the title loads. An empty place
// keeps nothing. TSUCHI_INVALID, TSUCHI_NOT_FOUND, TSUCHI_NOT_READY or TSUCHI_UNSUPPORTED as load_story fails with.
TSUCHI_Result story_place_choose(const char* place, int32_t base, bool night);
// The title took the load: from now on, the first story that replaces `story` (the story pointer the game
// instance had) is given the place.
void story_place_arm();
// Forgets a place that was never given, for a load that did not start.
void story_place_forget();
// Each frame and each title update: gives a waiting place to the story the title has just loaded.
void story_place_step(TSUCHI_Mod* framework);

} // namespace tsuchi
