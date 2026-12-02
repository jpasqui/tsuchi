// Story caves that mods add: the "new_caves" section of a manifest (docs/internals/added-maps.md).
#pragma once

#include "tsuchi/core.h"

namespace tsuchi {
void new_caves_start(TSUCHI_Mod* framework);
// How many cave records Tsuchi has added to stories.
unsigned new_cave_records_made();
// Does now what each world of the story that loads does: makes and fills the running caves' records.
void new_caves_ready_records();
}
