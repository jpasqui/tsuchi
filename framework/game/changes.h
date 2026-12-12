// Generic declarative change applier and the `changes` service backend.
#pragma once
#include <stdint.h>

namespace tsuchi {

void changes_start();

// Resets all internal state (for isolated host fixtures).
void changes_reset_for_test();

// Counts for tests and diagnostics.
struct ChangesStats {
    uint32_t active_batches = 0;
    uint32_t created_components = 0;
    uint32_t created_actors = 0;
    uint32_t hidden_actors = 0;
    uint32_t placement_edits = 0;
    uint32_t reload_replays = 0;
    uint32_t pool_cleanups = 0;
};
ChangesStats changes_stats();

} // namespace tsuchi
