// Generic declarative change applier and `changes` service backend.
//
// Applies unified JSON change batches ("add" and "change") for live editing and
// declarative mods:
//   - targets level actors, components (by object name), classes (with actor-pool
//     enter/return tracking), previously added objects, placement rows (live
//     generator_keeper respawn), data table rows, and localized text entries
//   - topologically orders "add" entries so dependencies run before dependents
//   - keeps active live batches across map reloads and withdraws cleanly on
//     `changes.withdraw` or mod stop
#include "changes.h"

#include <string.h>

#include "actor_events.h"
#include "actors.h"
#include "angles.h"
#include "change_values.h"
#include "changes_service.h"
#include "manifest_backends.h"
#include "content_path.h"
#include "engine_call.h"
#include "flow.h"
#include "frame.h"
#include "game.h"
#include "host.h"
#include "json.h"
#include "list.h"
#include "map_tools.h"
#include "mods.h"
#include "names.h"
#include "objects.h"
#include "object_retention.h"
#include "parts.h"
#include "placement_mode.h"
#include "map_placement_changes.h"
#include "presenter_scene.h"
#include "reflect.h"
#include "reflection.h"
#include "registry.h"
#include "services.h"
#include "text.h"

namespace tsuchi {
namespace {

namespace t = game::table;
namespace g = t::generator;
namespace x = t::engine_transform;
using game::read_or;
using maps::join;

const Kind kChangeBatch{"changes.batch"};
constexpr uint32_t kMaxBatches = 512;
constexpr uint32_t kMaxAddsPerBatch = 256;
constexpr int32_t kMostGenerators = 32768;
constexpr uint32_t kMostActors = 4096;

game::ClassRef actor_class{t::name::engine_actor_class};
game::ClassRef part_class{t::name::actor_component_class};
game::ClassRef class_class{t::name::class_class};
game::ClassRef statics_class{t::name::gameplay_statics_class};
game::ClassRef table_class{t::name::data_table_class};

// ---- Small string helpers --------------------------------------------------------------------------

char lower_ch(char c) { return c >= 'A' && c <= 'Z' ? char(c + 32) : c; }

bool same_ci(const char* a, const char* b) {
    for (;; ++a, ++b) {
        const char x = lower_ch(*a), y = lower_ch(*b);
        if (x != y) return false;
        if (!x) return true;
    }
}

bool whole_text(const Json& v) { return v.kind == Json::Kind::text && v.bytes > 0 && strlen(v.text) == v.bytes; }

bool parse_u64_decimal(const char* text, size_t bytes, uint64_t& out) {
    if (!text || !bytes || bytes > 20) return false;
    uint64_t n = 0;
    for (size_t i = 0; i < bytes; ++i) {
        if (text[i] < '0' || text[i] > '9') return false;
        const uint64_t d = uint64_t(text[i] - '0');
        if (n > (~uint64_t(0) - d) / 10) return false;
        n = n * 10 + d;
    }
    out = n;
    return n != 0;
}

// ---- Runtime state records -------------------------------------------------------------------------

struct CreatedComponent {
    uint64_t batch_id;
    TSUCHI_Mod* mod;
    uint64_t actor;      // handle
    uint64_t component;  // handle
    Text name;           // "add" entry name
    bool from_class_rule;
};

struct CreatedActor {
    uint64_t batch_id;
    TSUCHI_Mod* mod;
    uint64_t actor; // handle
    Text name;      // "add" entry name
};

struct HiddenActor {
    uint64_t batch_id;
    uint64_t actor; // handle
    bool had_hidden;
    bool had_collision;
    bool had_tick;
    bool restored;
};

struct AttachedComponent {
    uint64_t batch_id;
    uint64_t component;     // handle
    uint64_t prev_parent;   // handle, 0 if previously unattached
    Text prev_socket;
};

struct PlacementEdit {
    uint64_t batch_id;
    uint64_t placement;
    uint64_t world, keeper;
    const char* package; // borrowed from the batch until withdrawal
    float saved_loc[3];
    float saved_scale[3];
    float saved_quat[4];
    uint32_t saved_count;
    bool active;
};

// Both backends store one replacement per mod and target. Batches from that
// mod share it, so retain the application order until the last one leaves.
struct PersistentOverride {
    uint64_t batch_id;
    TSUCHI_Mod* mod;
    uint64_t table; // zero for localized text
    // Borrowed from the batch JSON until withdrawal, including across world changes.
    const char* group; // row or namespace
    const char* key;   // field path or text key
    const Json* value;

    bool matches(const PersistentOverride& other) const {
        if (mod != other.mod || table != other.table) return false;
        if (table) return same_ci(group, other.group) && same_ci(key, other.key);
        return !strcmp(group, other.group) && !strcmp(key, other.key);
    }
};

struct Batch {
    uint64_t id;
    TSUCHI_Mod* mod;
    const Json* root;
    bool live;
    bool busy;
    uint32_t add_order[kMaxAddsPerBatch];
    uint32_t add_count;
    uint32_t applied;
    uint32_t deferred;
    uint32_t skipped;
    uint32_t failed;
    Text last_error;
};

List<Batch*> batches;
List<CreatedComponent> created_components;
List<CreatedActor> created_actors;
List<HiddenActor> hidden_actors;
List<AttachedComponent> attached_components;
List<PlacementEdit> placement_edits;
List<PersistentOverride> overrides;

uint64_t next_batch_id = 1;
uint64_t world_now = 0;
bool resetting_world = false;
Text world_path{};
bool actor_hooks_registered = false;
uint32_t reload_replays = 0;
uint32_t pool_cleanups = 0;

Batch* find_batch(uint64_t id) {
    for (uint32_t i = 0; i < batches.count; ++i)
        if (batches[i]->id == id) return batches[i];
    return nullptr;
}

void set_error(Batch& b, const char* msg) {
    if (msg && msg[0]) b.last_error.set(msg);
}

// ---- Target classification & validation ------------------------------------------------------------

enum class TargetKind : uint8_t {
    invalid,
    level_actor, // map, optional level, actor, optional component, optional mode
    world_map,   // map, optional level, optional mode (for adding an actor)
    class_rule,  // class, optional component
    added,       // added, optional component
    placement,   // placements, row
    table_row,   // table, row
    text_entry,  // text, key
};

TargetKind classify_target(const Json& obj, bool allow_world_only, Text& why) {
    if (obj.kind != Json::Kind::object || !obj.count) {
        why.set("target must be a nonempty object");
        return TargetKind::invalid;
    }
    const Json* map = obj.find("map");
    const Json* level = obj.find("level");
    const Json* actor = obj.find("actor");
    const Json* component = obj.find("component");
    const Json* mode = obj.find("mode");
    const Json* cls = obj.find("class");
    const Json* added = obj.find("added");
    const Json* placements = obj.find("placements");
    const Json* row = obj.find("row");
    const Json* table = obj.find("table");
    const Json* text = obj.find("text");
    const Json* key = obj.find("key");

    for (const Json* m = obj.first; m; m = m->next) {
        if (m != map && m != level && m != actor && m != component && m != mode &&
            m != cls && m != added && m != placements && m != row && m != table && m != text && m != key) {
            join(why, "unknown target key: ", m->name);
            return TargetKind::invalid;
        }
    }

    if (mode) {
        if (!whole_text(*mode) || (strcmp(mode->text, "story") && strcmp(mode->text, "night") && strcmp(mode->text, "olimar"))) {
            why.set("mode must be \"story\", \"night\", or \"olimar\"");
            return TargetKind::invalid;
        }
    }
    if (component && !whole_text(*component)) {
        why.set("component must be a nonempty component object name");
        return TargetKind::invalid;
    }

    if (map) {
        if (!whole_text(*map) || cls || added || placements || row || table || text || key) {
            why.set("map target has invalid or conflicting keys");
            return TargetKind::invalid;
        }
        if (level && level->kind != Json::Kind::text && level->kind != Json::Kind::null) {
            why.set("level must be a string or null");
            return TargetKind::invalid;
        }
        if (actor) {
            if (!whole_text(*actor)) { why.set("actor must be a nonempty string"); return TargetKind::invalid; }
            return TargetKind::level_actor;
        }
        if (allow_world_only && !component) return TargetKind::world_map;
        why.set("map target requires actor");
        return TargetKind::invalid;
    }
    if (cls) {
        if (!whole_text(*cls) || level || actor || mode || added || placements || row || table || text || key) {
            why.set("class target has invalid or conflicting keys");
            return TargetKind::invalid;
        }
        return TargetKind::class_rule;
    }
    if (added) {
        if (!whole_text(*added) || level || actor || mode || cls || placements || row || table || text || key) {
            why.set("added target has invalid or conflicting keys");
            return TargetKind::invalid;
        }
        return TargetKind::added;
    }
    if (placements) {
        uint64_t parsed = 0;
        if (!whole_text(*placements) || !row || !whole_text(*row) || !parse_u64_decimal(row->text, row->bytes, parsed) ||
            level || actor || component || mode || cls || added || table || text || key) {
            why.set("placement target requires placements path and decimal row number");
            return TargetKind::invalid;
        }
        return TargetKind::placement;
    }
    if (table) {
        if (!whole_text(*table) || table->text[0] != '/' || !row || !whole_text(*row) ||
            level || actor || component || mode || cls || added || placements || text || key) {
            why.set("table target requires table path and row name");
            return TargetKind::invalid;
        }
        return TargetKind::table_row;
    }
    if (text) {
        if (!whole_text(*text) || !key || !whole_text(*key) ||
            level || actor || component || mode || cls || added || placements || row || table) {
            why.set("text target requires text namespace and key");
            return TargetKind::invalid;
        }
        return TargetKind::text_entry;
    }
    why.set("unrecognized target");
    return TargetKind::invalid;
}

bool validate_attach(const Json& attach, Text& why) {
    if (attach.kind != Json::Kind::object || !attach.count) {
        why.set("attach must be an object with parent");
        return false;
    }
    const Json* parent = attach.find("parent");
    const Json* socket = attach.find("socket");
    for (const Json* m = attach.first; m; m = m->next) {
        if (m != parent && m != socket) {
            join(why, "unknown attach key: ", m->name);
            return false;
        }
    }
    if (!parent || !whole_text(*parent)) { why.set("attach.parent must be a nonempty string"); return false; }
    if (socket && (socket->kind != Json::Kind::text || strlen(socket->text) != socket->bytes)) {
        why.set("attach.socket must be a string");
        return false;
    }
    return true;
}

bool validate_set_object(const Json& set, Text& why) {
    if (set.kind != Json::Kind::object || !set.count) {
        why.set("set must be a nonempty object");
        return false;
    }
    for (const Json* field = set.first; field; field = field->next) {
        if (!field->name || !field->name[0] || !change_value_well_formed(*field)) {
            join(why, "invalid value in set for ", field->name ? field->name : "");
            return false;
        }
    }
    return true;
}

bool mod_has_added_name(TSUCHI_Mod* mod, const char* name) {
    for (uint32_t i = 0; i < batches.count; ++i) {
        const Batch& b = *batches[i];
        if (b.mod != mod) continue;
        const Json* adds = b.root ? b.root->find("add") : nullptr;
        if (adds && adds->kind == Json::Kind::object && adds->find(name)) return true;
    }
    return false;
}

// Validates the whole JSON document and computes a topological execution order for `add` entries.
TSUCHI_Result validate_document(TSUCHI_Mod* mod, const Json& root, uint32_t (&add_order)[kMaxAddsPerBatch],
                                uint32_t& add_count, Text& why) {
    add_count = 0;
    if (root.kind != Json::Kind::object || !root.count) {
        why.set("change definition must be a nonempty JSON object");
        return TSUCHI_INVALID;
    }
    const Json* add = root.find("add");
    const Json* change = root.find("change");
    for (const Json* m = root.first; m; m = m->next) {
        if (m != add && m != change) {
            join(why, "unknown top-level key: ", m->name);
            return TSUCHI_INVALID;
        }
    }
    if (!add && !change) {
        why.set("change definition must have \"add\", \"change\", or both");
        return TSUCHI_INVALID;
    }

    const Json* add_items[kMaxAddsPerBatch]{};
    int32_t dep_index[kMaxAddsPerBatch]{};
    if (add) {
        if (add->kind != Json::Kind::object) { why.set("\"add\" must be an object keyed by entry name"); return TSUCHI_INVALID; }
        if (add->count > kMaxAddsPerBatch) { why.set("too many add entries in one batch"); return TSUCHI_CAPACITY; }
        uint32_t idx = 0;
        for (const Json* entry = add->first; entry; entry = entry->next, ++idx) {
            if (!entry->name || !entry->name[0] || entry->kind != Json::Kind::object) {
                why.set("each \"add\" entry must be a named object");
                return TSUCHI_INVALID;
            }
            add_items[idx] = entry;
            dep_index[idx] = -1;
        }
        add_count = idx;

        auto find_local_add = [&](const char* name) -> int32_t {
            for (uint32_t i = 0; i < add_count; ++i)
                if (!strcmp(add_items[i]->name, name)) return int32_t(i);
            return -1;
        };

        for (uint32_t i = 0; i < add_count; ++i) {
            const Json& entry = *add_items[i];
            const Json* kind = entry.find("kind");
            if (!kind || !whole_text(*kind)) {
                join(why, "add.", entry.name, " requires string \"kind\"");
                return TSUCHI_INVALID;
            }
            const bool is_comp = !strcmp(kind->text, "component");
            const bool is_actor = !strcmp(kind->text, "actor");
            const bool is_row = !strcmp(kind->text, "table_row");
            if (!is_comp && !is_actor && !is_row) {
                if (!strcmp(kind->text, "map") || !strcmp(kind->text, "stage") || !strcmp(kind->text, "cave") ||
                    !strcmp(kind->text, "level") || !strcmp(kind->text, "content")) {
                    join(why, "add kind not supported in live changes: ", kind->text);
                    return TSUCHI_UNSUPPORTED;
                }
                join(why, "unknown add kind: ", kind->text);
                return TSUCHI_INVALID;
            }
            const Json* cls = entry.find("class");
            const Json* to = entry.find("to");
            const Json* attach = entry.find("attach");
            const Json* set = entry.find("set");
            const Json* from = entry.find("from");
            for (const Json* m = entry.first; m; m = m->next) {
                if (m != kind && m != cls && m != to && m != attach && m != set && m != from) {
                    join(why, "unknown key in add.", entry.name, ": ", m->name);
                    return TSUCHI_INVALID;
                }
            }
            if (is_comp) {
                if (!cls || !whole_text(*cls)) { why.set("component add requires \"class\""); return TSUCHI_INVALID; }
                if (!to) { why.set("component add requires \"to\""); return TSUCHI_INVALID; }
                const TargetKind tk = classify_target(*to, false, why);
                if (tk != TargetKind::level_actor && tk != TargetKind::class_rule && tk != TargetKind::added) {
                    why.set("component \"to\" must be an actor, class, or added target");
                    return TSUCHI_INVALID;
                }
                if (tk == TargetKind::added) {
                    const char* ref = to->find("added")->text;
                    const int32_t local = find_local_add(ref);
                    if (local >= 0) dep_index[i] = local;
                    else if (!mod_has_added_name(mod, ref)) {
                        join(why, "add.", entry.name, " targets unknown added entry: ", ref);
                        return TSUCHI_INVALID;
                    }
                }
                if (attach && !validate_attach(*attach, why)) return TSUCHI_INVALID;
                if (set && !validate_set_object(*set, why)) return TSUCHI_INVALID;
            } else if (is_actor) {
                if (!cls || !whole_text(*cls)) { why.set("actor add requires \"class\""); return TSUCHI_INVALID; }
                if (to) {
                    const TargetKind tk = classify_target(*to, true, why);
                    if (tk != TargetKind::world_map) {
                        why.set("actor \"to\" must name a map");
                        return TSUCHI_INVALID;
                    }
                }
                if (attach) { why.set("actor add does not accept \"attach\""); return TSUCHI_INVALID; }
                if (set && !validate_set_object(*set, why)) return TSUCHI_INVALID;
            } else if (is_row) {
                if (!to || classify_target(*to, false, why) != TargetKind::table_row) {
                    why.set("table_row add requires \"to\" with table and row");
                    return TSUCHI_INVALID;
                }
                if (!from || !whole_text(*from)) { why.set("table_row add requires \"from\" row name"); return TSUCHI_INVALID; }
                if (set && !validate_set_object(*set, why)) return TSUCHI_INVALID;
            }
        }

        // Topological sort of local `add` entries (detecting any dependency cycle).
        uint8_t state[kMaxAddsPerBatch]{}; // 0=unvisited, 1=visiting, 2=done
        uint32_t out_n = 0;
        for (uint32_t start = 0; start < add_count; ++start) {
            if (state[start] == 2) continue;
            uint32_t chain[kMaxAddsPerBatch];
            uint32_t depth = 0;
            int32_t cur = int32_t(start);
            while (cur >= 0 && state[cur] == 0) {
                state[cur] = 1;
                chain[depth++] = uint32_t(cur);
                cur = dep_index[cur];
            }
            if (cur >= 0 && state[cur] == 1) {
                why.set("cyclic dependency among \"add\" entries");
                return TSUCHI_INVALID;
            }
            while (depth > 0) {
                const uint32_t node = chain[--depth];
                state[node] = 2;
                add_order[out_n++] = node;
            }
        }
    }

    if (change) {
        if (change->kind != Json::Kind::list) { why.set("\"change\" must be an array"); return TSUCHI_INVALID; }
        for (const Json* item = change->first; item; item = item->next) {
            if (item->kind != Json::Kind::object) { why.set("each \"change\" entry must be an object"); return TSUCHI_INVALID; }
            const Json* target = item->find("target");
            const Json* set = item->find("set");
            const Json* attach = item->find("attach");
            const Json* remove = item->find("remove");
            const Json* value = item->find("value");
            for (const Json* m = item->first; m; m = m->next) {
                if (m != target && m != set && m != attach && m != remove && m != value) {
                    join(why, "unknown key in change entry: ", m->name);
                    return TSUCHI_INVALID;
                }
            }
            if (!target) { why.set("change entry requires \"target\""); return TSUCHI_INVALID; }
            const TargetKind tk = classify_target(*target, false, why);
            if (tk == TargetKind::invalid) return TSUCHI_INVALID;
            if (tk == TargetKind::added) {
                const char* ref = target->find("added")->text;
                const bool in_local = add && add->find(ref) != nullptr;
                if (!in_local && !mod_has_added_name(mod, ref)) {
                    join(why, "change targets unknown added entry: ", ref);
                    return TSUCHI_INVALID;
                }
            }
            if (!set && !attach && !remove && !value) {
                why.set("change entry must specify \"set\", \"attach\", \"remove\", or \"value\"");
                return TSUCHI_INVALID;
            }
            if (remove && (remove->kind != Json::Kind::boolean || !remove->boolean)) {
                why.set("\"remove\" must be true");
                return TSUCHI_INVALID;
            }
            if (tk == TargetKind::text_entry) {
                const Json* txt = value ? value : (set && set->kind == Json::Kind::text ? set : (set && set->kind == Json::Kind::object ? set->find("value") : nullptr));
                if (!txt || txt->kind != Json::Kind::text || strlen(txt->text) != txt->bytes) {
                    why.set("text change requires a UTF-8 string value");
                    return TSUCHI_INVALID;
                }
            } else {
                if (set && !validate_set_object(*set, why)) return TSUCHI_INVALID;
                if (attach && !validate_attach(*attach, why)) return TSUCHI_INVALID;
            }
        }
    }
    return TSUCHI_OK;
}

// ---- World & object lookup helpers -----------------------------------------------------------------

bool current_world_path(uint64_t world, Text& out) {
    char buf[1024];
    uint64_t needed = 0;
    const uint64_t pkg = world ? game::outer_of(world) : 0;
    if (!pkg || game::object_path(pkg, buf, sizeof buf, &needed) != TSUCHI_OK) return false;
    return out.set(buf);
}

bool map_target_matches(const Json& target, uint64_t world) {
    if (!world) return false;
    const Json* map = target.find("map");
    if (!map) return true;
    Text path;
    const bool got = current_world_path(world, path);
    const bool same = got && content_path::same(map->text, path.get());
    path.clear();
    if (!same) return false;
    if (const Json* mode = target.find("mode")) {
        const PlacementMode cur = current_placement_mode();
        if (cur == PlacementMode::invalid) return false;
        if (!strcmp(mode->text, "story") && cur != PlacementMode::story) return false;
        if (!strcmp(mode->text, "night") && cur != PlacementMode::night) return false;
        if (!strcmp(mode->text, "olimar") && cur != PlacementMode::olimar) return false;
    }
    return true;
}

uint64_t find_level_actor(uint64_t world, const char* sublevel_name, const char* actor_name) {
    if (!world || !actor_name || !actor_name[0]) return 0;
    const uint64_t persistent = read_or<uint64_t>(world + t::world::persistent_level);
    const uint64_t levels_data = read_or<uint64_t>(world + t::world::levels + t::array::data);
    const int32_t level_count = read_or<int32_t>(world + t::world::levels + t::array::count, -1);

    auto search_level = [&](uint64_t level) -> uint64_t {
        if (!level || !game::live(level)) return 0;
        const uint64_t actors_data = read_or<uint64_t>(level + t::engine_level::actors + t::array::data);
        const int32_t count = read_or<int32_t>(level + t::engine_level::actors + t::array::count, -1);
        if (count <= 0 || uint32_t(count) > t::constant::max_objects || !game::readable(actors_data, uint64_t(count) * 8)) return 0;
        for (int32_t i = 0; i < count; ++i) {
            const uint64_t a = read_or<uint64_t>(actors_data + uint64_t(i) * 8);
            char name[game::kNameBytes];
            if (a && game::live(a) && game::name_text(game::name_of(a), name, sizeof name) && !strcmp(name, actor_name))
                return a;
        }
        return 0;
    };

    if (!sublevel_name || !sublevel_name[0]) return search_level(persistent);

    if (level_count > 0 && uint32_t(level_count) <= t::constant::max_objects && game::readable(levels_data, uint64_t(level_count) * 8)) {
        for (int32_t i = 0; i < level_count; ++i) {
            const uint64_t lvl = read_or<uint64_t>(levels_data + uint64_t(i) * 8);
            if (!lvl || !game::live(lvl)) continue;
            const uint64_t outer = game::outer_of(lvl);
            char lname[game::kNameBytes];
            if (outer && game::name_text(game::name_of(outer), lname, sizeof lname) && same_ci(lname, sublevel_name)) {
                if (const uint64_t found = search_level(lvl)) return found;
            }
        }
    }
    return 0;
}

uint64_t find_component_on_actor(TSUCHI_Mod* mod, uint64_t actor, const char* comp_name) {
    if (!actor || !comp_name || !comp_name[0]) return 0;
    const uint64_t actor_handle = game::to_handle(actor);
    // First check components added under this logical name on this actor.
    for (uint32_t i = created_components.count; i-- > 0;) {
        const CreatedComponent& c = created_components[i];
        if (c.mod == mod && c.actor == actor_handle && !strcmp(c.name.get(), comp_name)) {
            if (const uint64_t addr = game::from_handle(c.component)) return addr;
        }
    }
    // Otherwise search the actor's components by UObject name.
    struct Search { const char* name; uint64_t found; } s{comp_name, 0};
    game::each_part(actor, [](void* ctx, uint64_t part) {
        auto& q = *static_cast<Search*>(ctx);
        if (q.found) return;
        char name[game::kNameBytes];
        if (game::name_text(game::name_of(part), name, sizeof name) && same_ci(name, q.name)) q.found = part;
    }, &s);
    return s.found;
}

uint64_t find_added_object(TSUCHI_Mod* mod, const char* name) {
    for (uint32_t i = created_components.count; i-- > 0;) {
        if (created_components[i].mod == mod && !created_components[i].from_class_rule &&
            !strcmp(created_components[i].name.get(), name)) {
            if (const uint64_t addr = game::from_handle(created_components[i].component)) return addr;
        }
    }
    for (uint32_t i = created_actors.count; i-- > 0;) {
        if (created_actors[i].mod == mod && !strcmp(created_actors[i].name.get(), name)) {
            if (const uint64_t addr = game::from_handle(created_actors[i].actor)) return addr;
        }
    }
    return 0;
}

// ---- Component & actor creation, attach, remove ----------------------------------------------------

bool attach_component_to(uint64_t batch_id, TSUCHI_Mod* mod, uint64_t comp, uint64_t actor, const Json& attach, bool record_undo) {
    const char* parent_name = attach.find("parent")->text;
    const Json* socket_json = attach.find("socket");
    const char* socket = socket_json ? socket_json->text : "";
    const uint64_t parent = find_component_on_actor(mod, actor, parent_name);
    if (!parent || !game::is_scene_part(parent) || !game::is_scene_part(comp)) return false;

    if (record_undo) {
        AttachedComponent rec{};
        rec.batch_id = batch_id;
        rec.component = game::to_handle(comp);
        TSUCHI_Value prev{};
        if (read_at(game::type_of(comp), comp, "AttachParent", &prev) == TSUCHI_OK && prev.kind == TSUCHI_VALUE_OBJECT)
            rec.prev_parent = prev.as.object.id;
        char sock_buf[game::kNameBytes]{};
        uint64_t needed = 0;
        if (text_at(game::type_of(comp), comp, "AttachSocketName", sock_buf, sizeof sock_buf, &needed) == TSUCHI_OK)
            rec.prev_socket.set(sock_buf);
        attached_components.add(rec);
    }

    game::EngineCall call(comp, "K2_AttachToComponent");
    if (call.ready() != TSUCHI_OK) return false;
    game::Value ok{};
    if (call.set("Parent", game::object_value(game::to_handle(parent))) != TSUCHI_OK) return false;
    if (socket && socket[0] && call.set_text("SocketName", socket) != TSUCHI_OK) return false;
    return call.invoke() == TSUCHI_OK && call.get("ReturnValue", ok) == TSUCHI_OK &&
           ok.kind == game::ValueKind::boolean && ok.boolean;
}

void fill_transform_from_component(game::EngineCall& call, const char* prefix, uint64_t comp_addr) {
    double loc[3]{0, 0, 0};
    float angles[3]{0, 0, 0};
    float quat[4]{0, 0, 0, 1};
    double scale[3]{1, 1, 1};
    if (comp_addr && game::is_scene_part(comp_addr)) {
        const uint64_t type = game::type_of(comp_addr);
        auto read_num = [&](const char* path, double& out) {
            TSUCHI_Value v{};
            if (read_at(type, comp_addr, path, &v) != TSUCHI_OK) return false;
            if (v.kind == TSUCHI_VALUE_NUMBER) { out = v.as.number; return true; }
            if (v.kind == TSUCHI_VALUE_INTEGER) { out = double(v.as.integer); return true; }
            return false;
        };
        read_num("RelativeLocation.X", loc[0]);
        read_num("RelativeLocation.Y", loc[1]);
        read_num("RelativeLocation.Z", loc[2]);
        double p = 0, y = 0, r = 0;
        const bool hp = read_num("RelativeRotation.Pitch", p);
        const bool hy = read_num("RelativeRotation.Yaw", y);
        const bool hr = read_num("RelativeRotation.Roll", r);
        if (hp || hy || hr) {
            angles[0] = float(p);
            angles[1] = float(y);
            angles[2] = float(r);
            math::to_quaternion(angles, quat);
        }
        read_num("RelativeScale3D.X", scale[0]);
        read_num("RelativeScale3D.Y", scale[1]);
        read_num("RelativeScale3D.Z", scale[2]);
    }
    auto set_f = [&](const char* suffix, double v) {
        Text full;
        if (join(full, prefix, suffix)) call.set(full.get(), game::number_value(v));
        full.clear();
    };
    set_f(".Translation.X", loc[0]);
    set_f(".Translation.Y", loc[1]);
    set_f(".Translation.Z", loc[2]);
    set_f(".Rotation.X", quat[0]);
    set_f(".Rotation.Y", quat[1]);
    set_f(".Rotation.Z", quat[2]);
    set_f(".Rotation.W", quat[3]);
    set_f(".Scale3D.X", scale[0]);
    set_f(".Scale3D.Y", scale[1]);
    set_f(".Scale3D.Z", scale[2]);
}

bool create_component_on_actor(Batch& batch, const Json& add_entry, uint64_t actor, bool from_class_rule) {
    const uint64_t comp_class = change_resolve_class(batch.mod, add_entry.find("class")->text);
    const uint64_t base_part = game::find_class(part_class);
    if (!comp_class || !base_part || !game::is_a(comp_class, class_class) || !game::derives_from(comp_class, base_part)) {
        set_error(batch, "component class could not be resolved");
        ++batch.failed;
        return false;
    }

    const uint64_t actor_handle = game::to_handle(actor);
    const bool has_deferred = game::find_function(game::class_of(actor), "FinishAddComponent") != 0;
    const Json* attach = add_entry.find("attach");
    const Json* set = add_entry.find("set");

    uint64_t part = 0;
    {
        game::EngineCall call(actor, "AddComponentByClass");
        if (call.ready() != TSUCHI_OK) {
            set_error(batch, "AddComponentByClass unavailable");
            ++batch.failed;
            return false;
        }
        const bool ok = call.set("Class", game::object_value(game::to_handle(comp_class))) == TSUCHI_OK &&
                        call.set("bManualAttachment", game::boolean_value(attach != nullptr)) == TSUCHI_OK &&
                        call.set("RelativeTransform.Rotation.W", game::number_value(1)) == TSUCHI_OK &&
                        call.set("RelativeTransform.Scale3D.X", game::number_value(1)) == TSUCHI_OK &&
                        call.set("RelativeTransform.Scale3D.Y", game::number_value(1)) == TSUCHI_OK &&
                        call.set("RelativeTransform.Scale3D.Z", game::number_value(1)) == TSUCHI_OK &&
                        call.set("bDeferredFinish", game::boolean_value(has_deferred)) == TSUCHI_OK;
        game::Value ret{};
        if (!ok || call.invoke() != TSUCHI_OK || call.get("ReturnValue", ret) != TSUCHI_OK || ret.kind != game::ValueKind::object) {
            set_error(batch, "AddComponentByClass failed");
            ++batch.failed;
            return false;
        }
        part = game::from_handle(ret.object);
    }
    if (!part) {
        set_error(batch, "AddComponentByClass returned null");
        ++batch.failed;
        return false;
    }

    const uint64_t part_handle = game::to_handle(part);

    // If FinishAddComponent exists, write properties before registration, then finish.
    if (has_deferred && set) {
        ChangeSetCounts sc{};
        change_values_apply(batch.id, batch.mod, actor_handle, part_handle, *set, true, sc, &batch.last_error);
        batch.skipped += sc.skipped;
        batch.failed += sc.failed;
    }

    if (has_deferred) {
        game::EngineCall finish(actor, "FinishAddComponent");
        if (finish.ready() == TSUCHI_OK) {
            finish.set("Component", game::object_value(part_handle));
            finish.set("bManualAttachment", game::boolean_value(attach != nullptr));
            fill_transform_from_component(finish, "RelativeTransform", part);
            finish.invoke();
        }
    }

    if (attach && !attach_component_to(batch.id, batch.mod, part, actor, *attach, false)) {
        game::destroy_part(part);
        set_error(batch, "failed to attach added component");
        ++batch.failed;
        return false;
    }

    if (!has_deferred && set) {
        ChangeSetCounts sc{};
        change_values_apply(batch.id, batch.mod, actor_handle, part_handle, *set, false, sc, &batch.last_error);
        batch.skipped += sc.skipped;
        batch.failed += sc.failed;
    }

    CreatedComponent rec{};
    rec.batch_id = batch.id;
    rec.mod = batch.mod;
    rec.actor = actor_handle;
    rec.component = part_handle;
    rec.from_class_rule = from_class_rule;
    if (!rec.name.set(add_entry.name) || !created_components.add(rec)) {
        rec.name.clear();
        game::destroy_part(part);
        set_error(batch, "out of memory recording added component");
        ++batch.failed;
        return false;
    }
    ++batch.applied;
    return true;
}

bool spawn_actor_in_world(Batch& batch, const Json& add_entry, uint64_t world) {
    const uint64_t cls = change_resolve_class(batch.mod, add_entry.find("class")->text);
    const uint64_t base_actor = game::find_class(actor_class);
    const uint64_t statics = game::find_class(statics_class);
    if (!cls || !base_actor || !statics || !game::is_a(cls, class_class) || !game::derives_from(cls, base_actor)) {
        set_error(batch, "actor class could not be resolved");
        ++batch.failed;
        return false;
    }
    uint64_t spawned = 0;
    {
        game::EngineCall begin(statics, "BeginDeferredActorSpawnFromClass");
        if (begin.ready() != TSUCHI_OK) {
            set_error(batch, "BeginDeferredActorSpawnFromClass unavailable");
            ++batch.failed;
            return false;
        }
        const bool ok = begin.set("WorldContextObject", game::object_value(game::to_handle(world))) == TSUCHI_OK &&
                        begin.set("ActorClass", game::object_value(game::to_handle(cls))) == TSUCHI_OK &&
                        begin.set("SpawnTransform.Rotation.W", game::number_value(1)) == TSUCHI_OK &&
                        begin.set("SpawnTransform.Scale3D.X", game::number_value(1)) == TSUCHI_OK &&
                        begin.set("SpawnTransform.Scale3D.Y", game::number_value(1)) == TSUCHI_OK &&
                        begin.set("SpawnTransform.Scale3D.Z", game::number_value(1)) == TSUCHI_OK;
        game::Value ret{};
        if (!ok || begin.invoke() != TSUCHI_OK || begin.get("ReturnValue", ret) != TSUCHI_OK || ret.kind != game::ValueKind::object) {
            set_error(batch, "BeginDeferredActorSpawnFromClass failed");
            ++batch.failed;
            return false;
        }
        spawned = game::from_handle(ret.object);
    }
    if (!spawned) {
        set_error(batch, "BeginDeferredActorSpawnFromClass returned null");
        ++batch.failed;
        return false;
    }
    const uint64_t actor_handle = game::to_handle(spawned);
    {
        game::EngineCall finish(statics, "FinishSpawningActor");
        if (finish.ready() == TSUCHI_OK) {
            finish.set("Actor", game::object_value(actor_handle));
            finish.set("SpawnTransform.Rotation.W", game::number_value(1));
            finish.set("SpawnTransform.Scale3D.X", game::number_value(1));
            finish.set("SpawnTransform.Scale3D.Y", game::number_value(1));
            finish.set("SpawnTransform.Scale3D.Z", game::number_value(1));
            finish.invoke();
        }
    }
    // Apply properties after FinishSpawningActor so ExecuteConstruction/RegisterAllComponents
    // cannot reset transforms or mesh components, and mobility toggling + live refresh run cleanly.
    if (const Json* set = add_entry.find("set")) {
        ChangeSetCounts sc{};
        change_values_apply(batch.id, batch.mod, actor_handle, actor_handle, *set, false, sc, &batch.last_error);
        batch.skipped += sc.skipped;
        batch.failed += sc.failed;
    }
    CreatedActor rec{};
    rec.batch_id = batch.id;
    rec.mod = batch.mod;
    rec.actor = actor_handle;
    if (!rec.name.set(add_entry.name) || !created_actors.add(rec)) {
        rec.name.clear();
        game::EngineCall destroy(spawned, "K2_DestroyActor");
        if (destroy.ready() == TSUCHI_OK) destroy.invoke();
        set_error(batch, "out of memory recording spawned actor");
        ++batch.failed;
        return false;
    }
    ++batch.applied;
    return true;
}

bool live_hide_actor(uint64_t batch_id, uint64_t actor) {
    const uint64_t handle = game::to_handle(actor);
    if (!handle) return false;
    // Every owner shares the state from before the first removal.
    for (uint32_t i = 0; i < hidden_actors.count; ++i) {
        HiddenActor hold = hidden_actors[i];
        if (hold.actor != handle) continue;
        if (hold.batch_id == batch_id) return true;
        hold.batch_id = batch_id;
        return hidden_actors.add(hold) != nullptr;
    }
    HiddenActor rec{batch_id, handle, false, true, true, false};
    TSUCHI_Value hv{};
    if (read_at(game::type_of(actor), actor, "bHidden", &hv) == TSUCHI_OK && hv.kind == TSUCHI_VALUE_BOOLEAN)
        rec.had_hidden = hv.as.boolean;
    {
        game::EngineCall get_col(actor, "GetActorEnableCollision");
        game::Value v{};
        if (get_col.ready() == TSUCHI_OK && get_col.invoke() == TSUCHI_OK &&
            get_col.get("ReturnValue", v) == TSUCHI_OK && v.kind == game::ValueKind::boolean)
            rec.had_collision = v.boolean;
    }
    {
        game::EngineCall get_tick(actor, "IsActorTickEnabled");
        game::Value v{};
        if (get_tick.ready() == TSUCHI_OK && get_tick.invoke() == TSUCHI_OK &&
            get_tick.get("ReturnValue", v) == TSUCHI_OK && v.kind == game::ValueKind::boolean)
            rec.had_tick = v.boolean;
    }
    if (!hidden_actors.add(rec)) return false;

    {
        game::EngineCall call(actor, "SetActorHiddenInGame");
        if (call.ready() == TSUCHI_OK && call.set("bNewHidden", game::boolean_value(true)) == TSUCHI_OK) call.invoke();
        else {
            TSUCHI_Value b{};
            b.kind = TSUCHI_VALUE_BOOLEAN;
            b.as.boolean = true;
            write_at(game::type_of(actor), actor, "bHidden", &b);
        }
    }
    {
        game::EngineCall call(actor, "SetActorEnableCollision");
        if (call.ready() == TSUCHI_OK && call.set("bNewActorEnableCollision", game::boolean_value(false)) == TSUCHI_OK) call.invoke();
    }
    {
        game::EngineCall call(actor, "SetActorTickEnabled");
        if (call.ready() == TSUCHI_OK && call.set("bEnabled", game::boolean_value(false)) == TSUCHI_OK) call.invoke();
    }
    return true;
}

void restore_hidden_actor(const HiddenActor& rec) {
    const uint64_t actor = game::from_handle(rec.actor);
    if (!actor) return;
    {
        game::EngineCall call(actor, "SetActorHiddenInGame");
        if (call.ready() == TSUCHI_OK && call.set("bNewHidden", game::boolean_value(rec.had_hidden)) == TSUCHI_OK) call.invoke();
        else {
            TSUCHI_Value b{};
            b.kind = TSUCHI_VALUE_BOOLEAN;
            b.as.boolean = rec.had_hidden;
            write_at(game::type_of(actor), actor, "bHidden", &b);
        }
    }
    {
        game::EngineCall call(actor, "SetActorEnableCollision");
        if (call.ready() == TSUCHI_OK && call.set("bNewActorEnableCollision", game::boolean_value(rec.had_collision)) == TSUCHI_OK) call.invoke();
    }
    {
        game::EngineCall call(actor, "SetActorTickEnabled");
        if (call.ready() == TSUCHI_OK && call.set("bEnabled", game::boolean_value(rec.had_tick)) == TSUCHI_OK) call.invoke();
    }
}

bool destroy_actor_now(uint64_t actor) {
    game::EngineCall destroy(actor, "K2_DestroyActor");
    if (destroy.ready() != TSUCHI_OK) return false;
    destroy.invoke();
    return true;
}

// ---- Placement row live edit + respawn via generator_keeper ----------------------------------------

struct GenArray {
    uint64_t data;
    int32_t count, max;
};

GenArray gen_array_at(uint64_t at) {
    return {read_or<uint64_t>(at + t::array::data), read_or<int32_t>(at + t::array::count), read_or<int32_t>(at + t::array::max)};
}

uint64_t find_generator_keeper() {
    const uint64_t fw = game::game_framework();
    const uint64_t found = fw ? read_or<uint64_t>(fw + t::game_framework::generators) : 0;
    return found && game::writable(found + t::generator_keeper::generators, t::array::size) ? found : 0;
}

uint64_t find_generator_slot(uint64_t keeper, uint64_t placement_number) {
    const GenArray all = gen_array_at(keeper + t::generator_keeper::generators);
    if (all.count <= 0 || all.count > kMostGenerators || all.max < all.count ||
        !game::readable(all.data, uint64_t(all.count) * g::size)) return 0;
    uint64_t match = 0;
    for (int32_t i = 0; i < all.count; ++i) {
        const uint64_t slot = all.data + uint64_t(i) * g::size;
        if (read_or<uint64_t>(slot + g::placement) != placement_number) continue;
        if (match) return 0;
        match = slot;
    }
    return match;
}

void destroy_generator_actors(uint64_t slot) {
    const GenArray actors = gen_array_at(slot + g::actors);
    if (actors.count <= 0 || actors.count > int32_t(kMostActors) || !game::readable(actors.data, uint64_t(actors.count) * 8)) return;
    uint64_t handles[64];
    const uint32_t n = uint32_t(actors.count) < 64 ? uint32_t(actors.count) : 64;
    for (uint32_t i = 0; i < n; ++i) handles[i] = game::to_handle(read_or<uint64_t>(actors.data + uint64_t(i) * 8));
    for (uint32_t i = 0; i < n; ++i) {
        if (const uint64_t a = game::from_handle(handles[i])) destroy_actor_now(a);
    }
    game::write<int32_t>(slot + g::actors + t::array::count, 0);
}

void respawn_generator_slot(uint64_t keeper, uint64_t placement_number, uint64_t world) {
    if (!t::bound(t::fn::generator_spawn)) return;
    uint64_t slot = find_generator_slot(keeper, placement_number);
    if (!slot) return;
    const uint32_t count = read_or<uint32_t>(slot + g::count);
    if (!count) return;
    game::write<uint32_t>(slot + g::left, count);
    t::fn::generator_spawn(reinterpret_cast<void*>(slot), reinterpret_cast<void*>(world), 0);
    slot = find_generator_slot(keeper, placement_number);
    if (!slot) return;
    const uint64_t type = read_or<uint64_t>(slot + g::class_);
    const GenArray actors = gen_array_at(slot + g::actors);
    if (!type || actors.count <= 0 || actors.count > int32_t(kMostActors) || !game::readable(actors.data, uint64_t(actors.count) * 8)) return;
    for (int32_t i = 0; i < actors.count; ++i) {
        const uint64_t a = read_or<uint64_t>(actors.data + uint64_t(i) * 8);
        if (a && game::live(a) && game::is_game_actor(a)) game::start_made(a, type);
    }
}

bool apply_placement_change(Batch& batch, const Json& change, uint64_t world) {
    const uint64_t keeper = find_generator_keeper();
    if (!keeper || !world) {
        ++batch.deferred;
        return false;
    }
    const Json* row = change.find("target")->find("row");
    uint64_t number = 0;
    if (!parse_u64_decimal(row->text, row->bytes, number)) {
        ++batch.failed;
        return false;
    }
    const char* package = change.find("target")->find("placements")->text;
    uint64_t slot = find_generator_slot(keeper, number);
    if (!slot || !game::to_handle(world) || !placement_row_matches(world, package, number)) {
        ++batch.deferred;
        return false;
    }
    // Capture original generator state once per batch+placement.
    bool saved = false;
    for (uint32_t i = 0; i < placement_edits.count; ++i)
        if (placement_edits[i].batch_id == batch.id && placement_edits[i].placement == number) saved = true;
    if (!saved) {
        PlacementEdit edit{};
        edit.batch_id = batch.id;
        edit.placement = number;
        edit.world = game::to_handle(world);
        edit.keeper = keeper;
        edit.package = package;
        edit.active = true;
        if (!game::read(slot + g::transform + x::translation, edit.saved_loc) ||
            !game::read(slot + g::transform + x::scale, edit.saved_scale) ||
            !game::read(slot + g::transform + x::rotation, edit.saved_quat)) {
            ++batch.failed;
            return false;
        }
        edit.saved_count = read_or<uint32_t>(slot + g::count);
        if (!placement_edits.add(edit)) {
            ++batch.failed;
            return false;
        }
    }

    destroy_generator_actors(slot);
    if (world != game::loaded_world() || keeper != find_generator_keeper() ||
        !placement_row_matches(world, package, number)) { ++batch.failed; return false; }
    slot = find_generator_slot(keeper, number);
    if (!slot) { ++batch.failed; return false; }

    if (change.find("remove")) {
        game::write<uint32_t>(slot + g::count, 0);
        game::write<uint32_t>(slot + g::left, 0);
        ++batch.applied;
        return true;
    }

    if (const Json* set = change.find("set")) {
        float loc[3]{}, scale[3]{1, 1, 1}, quat[4]{0, 0, 0, 1};
        game::read(slot + g::transform + x::translation, loc);
        game::read(slot + g::transform + x::scale, scale);
        game::read(slot + g::transform + x::rotation, quat);

        auto read_xyz = [](const Json* obj, float out[3]) {
            if (!obj || obj->kind != Json::Kind::object) return;
            if (const Json* v = obj->find("X"); v && v->kind == Json::Kind::number) out[0] = float(v->number);
            if (const Json* v = obj->find("Y"); v && v->kind == Json::Kind::number) out[1] = float(v->number);
            if (const Json* v = obj->find("Z"); v && v->kind == Json::Kind::number) out[2] = float(v->number);
        };
        if (const Json* l = set->find("RelativeLocation")) read_xyz(l, loc);
        if (const Json* l = set->find("Location")) read_xyz(l, loc);
        if (const Json* s = set->find("RelativeScale3D")) read_xyz(s, scale);
        if (const Json* s = set->find("Scale")) read_xyz(s, scale);
        if (const Json* r = set->find("RelativeRotation"); r && r->kind == Json::Kind::object) {
            float angles[3]{};
            math::to_angles(quat, angles);
            if (const Json* v = r->find("Pitch"); v && v->kind == Json::Kind::number) angles[0] = float(v->number);
            if (const Json* v = r->find("Yaw"); v && v->kind == Json::Kind::number) angles[1] = float(v->number);
            if (const Json* v = r->find("Roll"); v && v->kind == Json::Kind::number) angles[2] = float(v->number);
            math::to_quaternion(angles, quat);
        }
        game::write(slot + g::transform + x::translation, loc);
        game::write(slot + g::transform + x::scale, scale);
        game::write(slot + g::transform + x::rotation, quat);
    }

    respawn_generator_slot(keeper, number, world);
    ++batch.applied;
    return true;
}

// ---- DataTable & Text targets ----------------------------------------------------------------------

TSUCHI_Result write_override(const PersistentOverride& edit) {
    const Json& f = *edit.value;
    if (!edit.table) return host.text->override(edit.mod, edit.group, edit.key, f.text);
    const TSUCHI_Object asset{edit.table};
    if (f.kind == Json::Kind::text)
        return host.datatable->override_text(edit.mod, asset, edit.group, edit.key, f.text);
    if (f.kind != Json::Kind::boolean && f.kind != Json::Kind::number) return TSUCHI_UNSUPPORTED;
    TSUCHI_Value val{};
    if (f.kind == Json::Kind::boolean) { val.kind = TSUCHI_VALUE_BOOLEAN; val.as.boolean = f.boolean; }
    else if (f.whole) { val.kind = TSUCHI_VALUE_INTEGER; val.as.integer = f.integer; }
    else { val.kind = TSUCHI_VALUE_NUMBER; val.as.number = f.number; }
    return host.datatable->override(edit.mod, asset, edit.group, edit.key, &val);
}

TSUCHI_Result push_override(PersistentOverride edit) {
    if (!overrides.add(edit)) return TSUCHI_NO_MEMORY;
    const auto result = write_override(edit);
    if (result != TSUCHI_OK) --overrides.count;
    return result;
}

bool apply_table_set(Batch& batch, const Json& target, const Json& set, const Json* from_row) {
    const char* table_path = target.find("table")->text;
    const char* row_name = target.find("row")->text;
    TSUCHI_Object asset{};
    if (!host.asset || !host.datatable || host.asset->load(batch.mod, table_path, &asset) != TSUCHI_OK) {
        set_error(batch, "could not load data table");
        ++batch.failed;
        return false;
    }
    const uint64_t obj = game::from_handle(asset.id);
    if (!obj || !game::is_a(obj, table_class)) {
        set_error(batch, "target asset is not a DataTable");
        ++batch.failed;
        return false;
    }
    if (from_row) {
        const TSUCHI_Result ar = host.datatable->add_row(batch.mod, asset, row_name, from_row->text);
        if (ar != TSUCHI_OK && ar != TSUCHI_BUSY) {
            set_error(batch, "could not add DataTable row");
            ++batch.failed;
            return false;
        }
    }
    for (const Json* f = set.first; f; f = f->next) {
        const auto r = push_override({batch.id, batch.mod, asset.id, row_name, f->name, f});
        if (r == TSUCHI_OK) continue;
        if (r == TSUCHI_NOT_FOUND) {
            ++batch.skipped;
        } else {
            set_error(batch, "could not override DataTable field");
            ++batch.failed;
        }
    }
    ++batch.applied;
    return true;
}

bool apply_text_change(Batch& batch, const Json& change) {
    const Json* target = change.find("target");
    const char* space = target->find("text")->text;
    const char* key = target->find("key")->text;
    const Json* val = change.find("value");
    if (!val) {
        const Json* set = change.find("set");
        val = (set && set->kind == Json::Kind::text) ? set : (set ? set->find("value") : nullptr);
    }
    if (!val || !host.text) { ++batch.failed; return false; }
    if (push_override({batch.id, batch.mod, 0, space, key, val}) != TSUCHI_OK) {
        set_error(batch, "text override refused");
        ++batch.failed;
        return false;
    }
    ++batch.applied;
    return true;
}

// ---- Applying entries to actors / worlds -----------------------------------------------------------

void apply_change_to_actor_or_comp(Batch& batch, const Json& change, uint64_t actor, const char* comp_name) {
    const uint64_t actor_handle = game::to_handle(actor);
    uint64_t target_obj = actor;
    if (comp_name && comp_name[0]) {
        target_obj = find_component_on_actor(batch.mod, actor, comp_name);
        if (!target_obj) {
            set_error(batch, "target component not found on actor");
            ++batch.failed;
            return;
        }
    }
    const uint64_t target_handle = game::to_handle(target_obj);
    if (change.find("remove")) {
        if (comp_name && comp_name[0]) {
            if (game::destroy_part(target_obj)) ++batch.applied;
            else { set_error(batch, "could not remove component"); ++batch.failed; }
        } else if (batch.live) {
            if (live_hide_actor(batch.id, actor)) ++batch.applied;
            else { set_error(batch, "could not hide actor"); ++batch.failed; }
        } else {
            if (destroy_actor_now(actor)) ++batch.applied;
            else { set_error(batch, "could not destroy actor"); ++batch.failed; }
        }
        return;
    }
    if (const Json* attach = change.find("attach")) {
        if (!attach_component_to(batch.id, batch.mod, target_obj, actor, *attach, true)) {
            set_error(batch, "attach failed");
            ++batch.failed;
            return;
        }
    }
    if (const Json* set = change.find("set")) {
        ChangeSetCounts sc{};
        change_values_apply(batch.id, batch.mod, actor_handle, target_handle, *set, false, sc, &batch.last_error);
        batch.skipped += sc.skipped;
        batch.failed += sc.failed;
    }
    ++batch.applied;
}

// Lists all alive actors of `cls` in the current world (GameplayStatics first, then world->Levels fallback).
void each_actor_of_class(uint64_t world, uint64_t cls, void (*visit)(void*, uint64_t), void* ctx) {
    if (!world || !cls) return;
    const uint64_t statics = game::find_class(statics_class);
    if (statics) {
        game::EngineCall call(statics, "GetAllActorsOfClass");
        uint32_t count = 0;
        if (call.ready() == TSUCHI_OK &&
            call.set("WorldContextObject", game::object_value(game::to_handle(world))) == TSUCHI_OK &&
            call.set("ActorClass", game::object_value(game::to_handle(cls))) == TSUCHI_OK &&
            call.invoke() == TSUCHI_OK && call.objects("OutActors", count) == TSUCHI_OK) {
            for (uint32_t i = 0; i < count; ++i)
                if (const uint64_t a = call.object_at("OutActors", i); a && game::live(a)) visit(ctx, a);
            return;
        }
    }
    const uint64_t levels_data = read_or<uint64_t>(world + t::world::levels + t::array::data);
    const int32_t level_count = read_or<int32_t>(world + t::world::levels + t::array::count, -1);
    if (level_count <= 0 || uint32_t(level_count) > t::constant::max_objects || !game::readable(levels_data, uint64_t(level_count) * 8)) return;
    for (int32_t l = 0; l < level_count; ++l) {
        const uint64_t lvl = read_or<uint64_t>(levels_data + uint64_t(l) * 8);
        if (!lvl || !game::live(lvl)) continue;
        const uint64_t actors_data = read_or<uint64_t>(lvl + t::engine_level::actors + t::array::data);
        const int32_t acount = read_or<int32_t>(lvl + t::engine_level::actors + t::array::count, -1);
        if (acount <= 0 || uint32_t(acount) > t::constant::max_objects || !game::readable(actors_data, uint64_t(acount) * 8)) continue;
        for (int32_t i = 0; i < acount; ++i) {
            const uint64_t a = read_or<uint64_t>(actors_data + uint64_t(i) * 8);
            if (a && game::live(a) && game::derives_from(game::class_of(a), cls)) visit(ctx, a);
        }
    }
}

void apply_class_rules_to_actor(Batch& batch, uint64_t actor) {
    if (!actor || !game::live(actor)) return;
    const uint64_t actor_cls = game::class_of(actor);
    if (const Json* add = batch.root->find("add")) {
        for (uint32_t k = 0; k < batch.add_count; ++k) {
            const Json* entry = add->at(batch.add_order[k]);
            if (!entry || strcmp(entry->find("kind")->text, "component")) continue;
            const Json* to = entry->find("to");
            if (!to || !to->find("class")) continue;
            const uint64_t want = change_resolve_class(batch.mod, to->find("class")->text);
            if (want && game::derives_from(actor_cls, want))
                create_component_on_actor(batch, *entry, actor, true);
        }
    }
    if (const Json* change = batch.root->find("change")) {
        for (const Json* item = change->first; item; item = item->next) {
            const Json* target = item->find("target");
            if (!target || !target->find("class")) continue;
            const uint64_t want = change_resolve_class(batch.mod, target->find("class")->text);
            if (!want || !game::derives_from(actor_cls, want)) continue;
            const Json* comp = target->find("component");
            apply_change_to_actor_or_comp(batch, *item, actor, comp ? comp->text : nullptr);
        }
    }
}

void apply_batch_to_world(Batch& batch, uint64_t world, bool is_reload) {
    batch.busy = true;
    struct BusyGuard { Batch& b; ~BusyGuard() { b.busy = false; } } guard{batch};

    if (const Json* add = batch.root->find("add")) {
        for (uint32_t k = 0; k < batch.add_count; ++k) {
            const Json* entry = add->at(batch.add_order[k]);
            if (!entry) continue;
            const char* kind = entry->find("kind")->text;
            if (!strcmp(kind, "table_row")) {
                if (!is_reload) {
                    const Json* set = entry->find("set");
                    Json empty{};
                    empty.kind = Json::Kind::object;
                    apply_table_set(batch, *entry->find("to"), set ? *set : empty, entry->find("from"));
                }
                continue;
            }
            if (!world) { ++batch.deferred; continue; }
            if (!strcmp(kind, "actor")) {
                const Json* to = entry->find("to");
                if (to && !map_target_matches(*to, world)) { ++batch.deferred; continue; }
                spawn_actor_in_world(batch, *entry, world);
                continue;
            }
            if (!strcmp(kind, "component")) {
                const Json* to = entry->find("to");
                if (to->find("class")) {
                    const uint64_t want = change_resolve_class(batch.mod, to->find("class")->text);
                    if (!want) { ++batch.deferred; continue; }
                    struct Ctx { Batch* b; const Json* e; uint32_t hits; } ctx{&batch, entry, 0};
                    each_actor_of_class(world, want, [](void* p, uint64_t a) {
                        auto& c = *static_cast<Ctx*>(p);
                        create_component_on_actor(*c.b, *c.e, a, true);
                        ++c.hits;
                    }, &ctx);
                    if (!ctx.hits) ++batch.deferred;
                } else if (to->find("added")) {
                    const uint64_t actor = find_added_object(batch.mod, to->find("added")->text);
                    if (!actor || !game::is_engine_actor(actor)) { ++batch.deferred; continue; }
                    create_component_on_actor(batch, *entry, actor, false);
                } else if (to->find("map")) {
                    if (!map_target_matches(*to, world)) { ++batch.deferred; continue; }
                    const Json* lvl = to->find("level");
                    const char* lvl_name = (lvl && lvl->kind == Json::Kind::text) ? lvl->text : nullptr;
                    const uint64_t actor = find_level_actor(world, lvl_name, to->find("actor")->text);
                    if (!actor) { ++batch.deferred; continue; }
                    create_component_on_actor(batch, *entry, actor, false);
                }
            }
        }
    }

    if (const Json* change = batch.root->find("change")) {
        for (const Json* item = change->first; item; item = item->next) {
            const Json* target = item->find("target");
            if (target->find("table")) {
                if (!is_reload && item->find("set")) apply_table_set(batch, *target, *item->find("set"), nullptr);
                continue;
            }
            if (target->find("text")) {
                if (!is_reload) apply_text_change(batch, *item);
                continue;
            }
            if (!world) { ++batch.deferred; continue; }
            if (target->find("placements")) {
                apply_placement_change(batch, *item, world);
                continue;
            }
            if (target->find("class")) {
                const uint64_t want = change_resolve_class(batch.mod, target->find("class")->text);
                if (!want) { ++batch.deferred; continue; }
                const Json* comp = target->find("component");
                struct Ctx { Batch* b; const Json* item; const char* comp; uint32_t hits; } ctx{&batch, item, comp ? comp->text : nullptr, 0};
                each_actor_of_class(world, want, [](void* p, uint64_t a) {
                    auto& c = *static_cast<Ctx*>(p);
                    apply_change_to_actor_or_comp(*c.b, *c.item, a, c.comp);
                    ++c.hits;
                }, &ctx);
                if (!ctx.hits) ++batch.deferred;
                continue;
            }
            if (target->find("added")) {
                const uint64_t obj = find_added_object(batch.mod, target->find("added")->text);
                if (!obj) { ++batch.deferred; continue; }
                const Json* comp = target->find("component");
                if (game::is_engine_actor(obj)) {
                    apply_change_to_actor_or_comp(batch, *item, obj, comp ? comp->text : nullptr);
                } else {
                    const uint64_t owner_actor = game::is_part(obj) ? game::part_owner(obj) : 0;
                    const uint64_t src_handle = owner_actor ? game::to_handle(owner_actor) : game::to_handle(obj);
                    if (item->find("remove")) {
                        if (game::is_part(obj) && game::destroy_part(obj)) ++batch.applied;
                        else ++batch.failed;
                    } else {
                        if (const Json* attach = item->find("attach"); attach && owner_actor)
                            attach_component_to(batch.id, batch.mod, obj, owner_actor, *attach, true);
                        if (const Json* set = item->find("set")) {
                            ChangeSetCounts sc{};
                            change_values_apply(batch.id, batch.mod, src_handle, game::to_handle(obj), *set, false, sc, &batch.last_error);
                            batch.skipped += sc.skipped;
                            batch.failed += sc.failed;
                        }
                        ++batch.applied;
                    }
                }
                continue;
            }
            if (target->find("map")) {
                if (!map_target_matches(*target, world)) { ++batch.deferred; continue; }
                const Json* lvl = target->find("level");
                const char* lvl_name = (lvl && lvl->kind == Json::Kind::text) ? lvl->text : nullptr;
                const uint64_t actor = find_level_actor(world, lvl_name, target->find("actor")->text);
                if (!actor) {
                    if (batch.live) {
                        set_error(batch, "target actor not found in level");
                        ++batch.failed;
                    } else {
                        ++batch.deferred;
                    }
                    continue;
                }
                const Json* comp = target->find("component");
                apply_change_to_actor_or_comp(batch, *item, actor, comp ? comp->text : nullptr);
            }
        }
    }
}

// ---- Withdrawal & cleanup --------------------------------------------------------------------------

void withdraw_world_records_for(uint64_t batch_id) {
    // 1. Restore stacked property values first (while added objects still exist if needed).
    change_values_end_owner(batch_id);

    // 2. Restore attachments made by `change.attach`.
    for (uint32_t i = attached_components.count; i-- > 0;) {
        if (attached_components[i].batch_id != batch_id) continue;
        const AttachedComponent rec = attached_components[i];
        attached_components[i].prev_socket = Text{};
        attached_components.remove(&attached_components[i]);
        if (const uint64_t comp = game::from_handle(rec.component)) {
            if (game::from_handle(rec.prev_parent)) {
                game::EngineCall call(comp, "K2_AttachToComponent");
                if (call.ready() == TSUCHI_OK) {
                    call.set("Parent", game::object_value(rec.prev_parent));
                    if (rec.prev_socket.get()[0]) call.set_text("SocketName", rec.prev_socket.get());
                    call.invoke();
                }
            } else {
                game::EngineCall detach(comp, "K2_DetachFromComponent");
                if (detach.ready() == TSUCHI_OK) detach.invoke();
            }
        }
        Text sock = rec.prev_socket;
        sock.clear();
    }

    // 3. Destroy components created by this batch.
    for (uint32_t i = created_components.count; i-- > 0;) {
        if (created_components[i].batch_id != batch_id) continue;
        const uint64_t comp_handle = created_components[i].component;
        created_components[i].name.clear();
        created_components.remove(&created_components[i]);
        if (const uint64_t comp = game::from_handle(comp_handle)) game::destroy_part(comp);
    }

    // 4. Destroy actors spawned by this batch.
    for (uint32_t i = created_actors.count; i-- > 0;) {
        if (created_actors[i].batch_id != batch_id) continue;
        const uint64_t actor_handle = created_actors[i].actor;
        created_actors[i].name.clear();
        created_actors.remove(&created_actors[i]);
        if (const uint64_t actor = game::from_handle(actor_handle)) destroy_actor_now(actor);
    }

    // 5. Unhide live-removed actors.
    for (uint32_t i = hidden_actors.count; i-- > 0;) {
        if (hidden_actors[i].batch_id != batch_id) continue;
        const HiddenActor rec = hidden_actors[i];
        hidden_actors.remove(&hidden_actors[i]);
        bool held = false;
        for (uint32_t j = 0; j < hidden_actors.count; ++j)
            if (hidden_actors[j].actor == rec.actor) held = true;
        if (!held) restore_hidden_actor(rec);
        i = hidden_actors.count;
    }

    // 6. Restore live placement edits and respawn original actors.
    const uint64_t world = game::loaded_world();
    const uint64_t keeper = world ? find_generator_keeper() : 0;
    for (uint32_t i = placement_edits.count; i-- > 0;) {
        if (placement_edits[i].batch_id != batch_id) continue;
        const PlacementEdit edit = placement_edits[i];
        placement_edits.remove(&placement_edits[i]);
        if (keeper && keeper == edit.keeper && world == game::from_handle(edit.world) &&
            placement_row_matches(world, edit.package, edit.placement)) {
            if (uint64_t slot = find_generator_slot(keeper, edit.placement)) {
                destroy_generator_actors(slot);
                if (world != game::loaded_world() || keeper != find_generator_keeper() ||
                    !placement_row_matches(world, edit.package, edit.placement)) continue;
                slot = find_generator_slot(keeper, edit.placement);
                if (slot) {
                    game::write(slot + g::transform + x::translation, edit.saved_loc);
                    game::write(slot + g::transform + x::scale, edit.saved_scale);
                    game::write(slot + g::transform + x::rotation, edit.saved_quat);
                    game::write<uint32_t>(slot + g::count, edit.saved_count);
                    respawn_generator_slot(keeper, edit.placement, world);
                }
            }
        }
    }
}

void withdraw_persistent_records_for(uint64_t batch_id) {
    for (uint32_t i = overrides.count; i-- > 0;) {
        if (overrides[i].batch_id != batch_id) continue;
        const PersistentOverride rec = overrides[i];
        // List::remove swaps in the last item, which would change the winning batch.
        for (uint32_t j = i + 1; j < overrides.count; ++j) overrides[j - 1] = overrides[j];
        --overrides.count;
        if (!mod_usable(rec.mod) || (rec.table ? !host.datatable : !host.text)) continue;
        uint32_t next = overrides.count;
        while (next && !rec.matches(overrides[next - 1])) --next;
        if (next > i) continue; // a newer batch is still in force
        if (next) write_override(overrides[next - 1]);
        else if (rec.table) host.datatable->restore(rec.mod, TSUCHI_Object{rec.table}, rec.group, rec.key);
        else host.text->restore(rec.mod, rec.group, rec.key);
    }
}

void destroy_batch(uint64_t id) {
    Batch* batch = find_batch(id);
    if (!batch) return;
    for (uint32_t i = 0; i < batches.count; ++i) {
        if (batches[i] == batch) { batches.remove(&batches[i]); break; }
    }
    withdraw_world_records_for(id);
    withdraw_persistent_records_for(id);
    release_json(batch->root);
    batch->last_error.clear();
    release(batch);
}

void on_batch_stop(void*, uint64_t id) { destroy_batch(id); }

// ---- Actor pool / spawn hooks & map reload replay --------------------------------------------------

void on_actor_arrived(uint64_t actor, uint64_t) {
    if (!batches.count || !actor || !game::live(actor)) return;
    for (uint32_t i = 0; i < batches.count; ++i) {
        Batch* b = batches[i];
        if (!b || b->busy) continue;
        apply_class_rules_to_actor(*b, actor);
    }
}

void on_actor_departed(uint64_t, uint64_t actor_handle, ActorLeft how) {
    change_values_end_source(actor_handle);
    for (uint32_t i = hidden_actors.count; i-- > 0;) {
        if (hidden_actors[i].actor != actor_handle) continue;
        const HiddenActor rec = hidden_actors[i];
        hidden_actors.remove(&hidden_actors[i]);
        if (how == ActorLeft::put_away) {
            for (uint32_t j = hidden_actors.count; j-- > 0;)
                if (hidden_actors[j].actor == actor_handle) hidden_actors.remove(&hidden_actors[j]);
            restore_hidden_actor(rec);
            break;
        }
    }
    for (uint32_t i = created_components.count; i-- > 0;) {
        if (created_components[i].actor != actor_handle) continue;
        const uint64_t comp_handle = created_components[i].component;
        const bool pooled = how == ActorLeft::put_away;
        created_components[i].name.clear();
        created_components.remove(&created_components[i]);
        if (pooled) {
            if (const uint64_t comp = game::from_handle(comp_handle)) game::destroy_part(comp);
            ++pool_cleanups;
        }
    }
}

void clear_stale_world_records() {
    change_values_reset_world();
    for (uint32_t i = 0; i < created_components.count; ++i) created_components[i].name.clear();
    created_components.clear();
    for (uint32_t i = 0; i < created_actors.count; ++i) created_actors[i].name.clear();
    created_actors.clear();
    hidden_actors.clear();
    for (uint32_t i = 0; i < attached_components.count; ++i) attached_components[i].prev_socket.clear();
    attached_components.clear();
    placement_edits.clear();
}

void step() {
    const uint64_t world = game::loaded_world();
    const uint64_t handle = world ? game::to_handle(world) : 0;
    if (handle == world_now) return;
    world_now = handle;
    world_path.clear();
    resetting_world = true;
    clear_stale_world_records();
    resetting_world = false;
    if (!world) return;
    current_world_path(world, world_path);
    if (!batches.count) return;
    ++reload_replays;
    // Removing a batch swaps the last element into its slot. Replay by creation order,
    // resolving each ID again because a setter may withdraw a different batch.
    const uint64_t ceiling = next_batch_id;
    uint64_t after = 0;
    for (;;) {
        Batch* next = nullptr;
        for (uint32_t i = 0; i < batches.count; ++i) {
            Batch* b = batches[i];
            if (b->id > after && b->id < ceiling && (!next || b->id < next->id)) next = b;
        }
        if (!next || world_now != handle) break;
        after = next->id;
        if (!next->busy) apply_batch_to_world(*next, world, true);
    }
}

void ensure_hooks() {
    if (actor_hooks_registered) return;
    on_actor_entered(on_actor_arrived);
    on_actor_left(on_actor_departed);
    actor_hooks_registered = true;
}

// ---- Public `changes` service backend --------------------------------------------------------------

TSUCHI_Result svc_apply(TSUCHI_Mod* mod, const char* definition, bool live, TSUCHI_ChangeSet* out) {
    *out = {};
    if (!definition || !definition[0]) return TSUCHI_INVALID;
    if (resetting_world) return TSUCHI_BUSY;
    step(); // Replay older batches before this one can publish a new world.
    if (batches.count >= kMaxBatches) return TSUCHI_CAPACITY;
    ensure_hooks();

    JsonError err{};
    const Json* parsed = read_json(definition, strlen(definition), &err);
    if (!parsed) return err.allocation_failure ? TSUCHI_NO_MEMORY : TSUCHI_INVALID;

    uint32_t add_order[kMaxAddsPerBatch]{};
    uint32_t add_count = 0;
    Text why;
    const TSUCHI_Result vr = validate_document(mod, *parsed, add_order, add_count, why);
    if (vr != TSUCHI_OK) {
        if (host.mod && why.get()[0]) host.mod->log(mod, why.get());
        why.clear();
        release_json(parsed);
        return vr;
    }
    why.clear();

    auto* batch = static_cast<Batch*>(allocate(sizeof(Batch)));
    if (!batch) {
        release_json(parsed);
        return TSUCHI_NO_MEMORY;
    }
    memset(batch, 0, sizeof(Batch));
    batch->id = next_batch_id++;
    batch->mod = mod;
    batch->root = parsed;
    batch->live = live;
    batch->add_count = add_count;
    memcpy(batch->add_order, add_order, sizeof(uint32_t) * add_count);

    if (!batches.add(batch)) {
        release_json(parsed);
        release(batch);
        return TSUCHI_NO_MEMORY;
    }
    const TSUCHI_Result owned = own(mod, kChangeBatch, batch->id, on_batch_stop, nullptr);
    if (owned != TSUCHI_OK) {
        for (uint32_t i = 0; i < batches.count; ++i)
            if (batches[i] == batch) { batches.remove(&batches[i]); break; }
        release_json(parsed);
        release(batch);
        return owned;
    }

    const uint64_t world = game::loaded_world();
    apply_batch_to_world(*batch, world, false);
    out->id = batch->id;
    return TSUCHI_OK;
}

TSUCHI_Result svc_withdraw(TSUCHI_Mod* mod, TSUCHI_ChangeSet handle) {
    Batch* batch = find_batch(handle.id);
    if (!batch) return TSUCHI_NOT_FOUND;
    if (batch->mod != mod) return TSUCHI_DENIED;
    if (batch->busy) return TSUCHI_BUSY;
    disown(mod, kChangeBatch, batch->id);
    destroy_batch(batch->id);
    return TSUCHI_OK;
}

TSUCHI_Result svc_summary(TSUCHI_Mod* mod, TSUCHI_ChangeSet handle, TSUCHI_ChangeSummary* out) {
    *out = {};
    Batch* batch = find_batch(handle.id);
    if (!batch) return TSUCHI_NOT_FOUND;
    if (batch->mod != mod) return TSUCHI_DENIED;
    out->applied = batch->applied;
    out->deferred = batch->deferred;
    out->skipped = batch->skipped;
    out->failed = batch->failed;
    out->last_error = batch->last_error.get();
    return TSUCHI_OK;
}

const changes::Backend service{svc_apply, svc_withdraw, svc_summary};

} // namespace

void changes_start() {
    changes::set_backend(&service);
    changes_manifest_start();
    each_frame(step);
}

void changes_reset_for_test() {
    while (batches.count) destroy_batch(batches[batches.count - 1]->id);
    clear_stale_world_records();
    world_now = 0;
    world_path.clear();
    actor_hooks_registered = false;
    reload_replays = 0;
    pool_cleanups = 0;
    change_value_stats_reset();
}

ChangesStats changes_stats() {
    return {batches.count, created_components.count, created_actors.count,
            hidden_actors.count, placement_edits.count, reload_replays, pool_cleanups};
}

} // namespace tsuchi
