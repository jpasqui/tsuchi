// Generalized stacked property applier and restorer for the unified change format.
//
// Generalizes map_values.cpp to any UObject (actors, components, assets, added objects):
//   - supports scalars, text, enums by name, nested structs, asset/class references, null, and arrays
//   - stacks writes across mods and batches (higher mod_rank, then later order, wins)
//   - retains replaced UObject references until restored or the owner disappears
//   - routes material slots through SetMaterial and applies tiered post-set refresh
#pragma once
#include <stdint.h>

#include "tsuchi/core.h"

namespace tsuchi {

struct Json;
struct Text;

struct ChangeSetCounts {
    uint32_t set = 0;     // properties applied
    uint32_t skipped = 0; // properties absent on the game class (e.g. editor-only)
    uint32_t failed = 0;  // properties that existed but failed conversion or write
};

struct ChangeValueStats {
    uint32_t set = 0;
    uint32_t put_back = 0;
    uint32_t skipped = 0;
    uint32_t failed = 0;
    uint32_t refresh_transform = 0;
    uint32_t refresh_render_state = 0;
    uint32_t refresh_reregister = 0;
    uint32_t refresh_material = 0;
};

// True when `value` is a valid JSON value for a change "set": scalar, text, null, array, or struct object.
bool change_value_well_formed(const Json& value, uint32_t depth = 0);

// Resolves a class path ("/Script/Engine.PointLightComponent", "PointLightComponent", or "/Game/...") to a class address.
uint64_t change_resolve_class(TSUCHI_Mod* mod, const char* path);

// Applies every property in `values` (a JSON object) to `target` (an object handle).
// `owner` identifies the owning change batch; `source` is the actor/object handle for lifecycle cleanup.
void change_values_apply(uint64_t owner, TSUCHI_Mod* mod, uint64_t source, uint64_t target,
                         const Json& values, bool early, ChangeSetCounts& counts, Text* last_error = nullptr);

// Withdraws every say belonging to `owner`, restoring the next stacked say or the original value.
void change_values_end_owner(uint64_t owner);

// Withdraws every say whose `source` matches `handle` (e.g. an actor leaving play or returning to a pool).
void change_values_end_source(uint64_t handle);

// Restores all originals that outlast a world (or forgets dead objects) when a world is left.
void change_values_reset_world();

ChangeValueStats change_value_stats();
void change_value_stats_reset();

} // namespace tsuchi
