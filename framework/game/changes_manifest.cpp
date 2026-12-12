// Group parsed manifest entries for the game backends. A view borrows strings and
// nested values from the manifest or content declaration. Only the grouping nodes
// and newly joined component paths need storage of their own.
#include "manifest_backends.h"

#include "change_format.h"
#include "mods.h"

namespace tsuchi {
namespace {

using namespace change_format;
using Domain = ManifestDomain;
using Type = Json::Kind;

constexpr uint32_t kDomains = uint32_t(Domain::count);
ManifestBackend backends[kDomains] = {};
const char* disabled_family[kDomains] = {};
bool manifest_sections_registered = false;

const Kind kUnifiedTree{"changes.manifest.tree"};
uint64_t next_tree_id = 1;

struct Node : Json {
    Node* last;
    Text path;
};

struct Page {
    Page* previous;
    uint32_t used;
    Node nodes[32];
};

void end_tree(void* context, uint64_t) {
    Page* page = static_cast<Page*>(context);
    while (page) {
        Page* previous = page->previous;
        for (uint32_t i = 0; i < page->used; ++i) page->nodes[i].path.clear();
        release(page);
        page = previous;
    }
}

bool same_ci(const char* a, const char* b) {
    for (;; ++a, ++b) {
        const char x = *a >= 'A' && *a <= 'Z' ? char(*a + 32) : *a;
        const char y = *b >= 'A' && *b <= 'Z' ? char(*b + 32) : *b;
        if (x != y) return false;
        if (!x) return true;
    }
}

struct Plan {
    Text& problem;
    Page* pages = nullptr;
    TSUCHI_Result result = TSUCHI_OK;
    Node* domains[kDomains]{};
    Node* runtime = nullptr;

    ~Plan() { end_tree(pages, 0); }

    bool fail(const char* message, const char* detail = "") {
        if (result == TSUCHI_OK) {
            result = TSUCHI_INVALID;
            join(problem, message, detail);
        }
        return false;
    }

    Node* make(Type type) {
        if (result != TSUCHI_OK) return nullptr;
        if (!pages || pages->used == 32) {
            auto* page = static_cast<Page*>(allocate(sizeof(Page)));
            if (!page) { result = TSUCHI_NO_MEMORY; return nullptr; }
            page->previous = pages;
            page->used = 0;
            pages = page;
        }
        Node* node = &pages->nodes[pages->used++];
        *node = Node{};
        node->kind = type;
        return node;
    }

    Node* domain(Domain id) {
        const uint32_t i = uint32_t(id);
        if (disabled_family[i]) {
            fail("this build of the game has that family disabled: ", disabled_family[i]);
            return nullptr;
        }
        Node*& root = domains[i];
        const bool list = id == Domain::maps || id == Domain::academy || id == Domain::shaders;
        if (!root) root = make(list ? Type::list : Type::object);
        return root;
    }

    // Only grouping nodes are mutable. A copied value's children stay in the source document.
    Node* append(Node* parent, const char* name, Type type = Type::object) {
        if (!parent) return nullptr;
        Node* node = make(type);
        if (!node) return nullptr;
        node->name = name;
        if (parent->last) parent->last->next = node;
        else parent->first = node;
        parent->last = node;
        ++parent->count;
        return node;
    }

    Node* field(Node* parent, const char* name, Type type = Type::object, bool unique = false) {
        if (!parent) return nullptr;
        if (const Json* prior = parent->find(name)) {
            if (!unique) return static_cast<Node*>(const_cast<Json*>(prior));
            fail("duplicate declaration: ", name);
            return nullptr;
        }
        return append(parent, name, type);
    }

    bool copy(Node* parent, const char* name, const Json& source, bool replace = false) {
        Node* node = name ? field(parent, name, source.kind, !replace) : append(parent, nullptr, source.kind);
        if (!node) return false;
        const char* key = node->name;
        const Json* next = node->next;
        static_cast<Json&>(*node) = source;
        node->name = key;
        node->next = next;
        return true;
    }

    bool runtime_entry(const Json& entry, bool add) {
        if (!runtime) runtime = make(Type::object);
        Node* group = add ? field(runtime, "add") : field(runtime, "change", Type::list);
        return copy(group, add ? entry.name : nullptr, entry);
    }

    TSUCHI_Result visit(TSUCHI_Mod* mod, Domain id, const Json& root) {
        const ManifestBackend& backend = backends[uint32_t(id)];
        if (!backend.well_formed || (mod && !backend.begin)) return TSUCHI_NOT_READY;
        if (!backend.well_formed(root, problem)) return TSUCHI_INVALID;
        if (!mod) return TSUCHI_OK;
        const auto status = backend.begin(mod, root, problem);
        // A backend may stop the mod, releasing even the next sibling in this view.
        if (status == TSUCHI_OK && !mod_usable(mod)) return TSUCHI_NOT_READY;
        return status;
    }

    TSUCHI_Result run(TSUCHI_Mod* mod) {
        if (result != TSUCHI_OK || !pages) return result;
        // Own the views before any backend registers its cleanup. Reverse order then
        // drops the backend's references before the views, and the source tree last.
        if (mod) {
            const auto owned = own(mod, kUnifiedTree, next_tree_id++, end_tree, pages);
            if (owned != TSUCHI_OK) return owned;
            pages = nullptr;
        }
        // Reserve area numbers before rows can refer to them.
        constexpr Domain order[] = {
            Domain::maps, Domain::new_maps, Domain::new_stages, Domain::new_caves,
            Domain::content, Domain::shaders, Domain::tables, Domain::text, Domain::academy
        };
        for (Domain id : order) {
            const Node* root = domains[uint32_t(id)];
            if (!root) continue;
            if (id == Domain::shaders || id == Domain::academy) {
                for (const Json* item = root->first; item; item = item->next) {
                    const auto status = visit(mod, id, *item);
                    if (status != TSUCHI_OK) return status;
                }
            } else {
                const auto status = visit(mod, id, *root);
                if (status != TSUCHI_OK) return status;
            }
        }
        return runtime ? manifest_runtime_changes(mod, *runtime, problem) : TSUCHI_OK;
    }
};

bool named(const Json* node) { return node && whole_text(*node); }

Node* map_for(Plan& plan, const Json& target) {
    const Json* map = target.find("map");
    const Json* mode = target.find("mode");
    if (!named(map) || (mode && !named(mode))) {
        plan.fail("a map entry needs a map path and an optional mode");
        return nullptr;
    }
    Node* maps = plan.domain(Domain::maps);
    if (!maps) return nullptr;
    for (const Json* part = maps->first; part; part = part->next) {
        const Json* other = part->find("mode");
        if (same_ci(part->find("map")->text, map->text) &&
            same_ci(other ? other->text : "", mode ? mode->text : ""))
            return static_cast<Node*>(const_cast<Json*>(part));
    }
    Node* part = plan.append(maps, nullptr);
    if (!plan.copy(part, "map", *map) || (mode && !plan.copy(part, "mode", *mode))) return nullptr;
    return part;
}

bool add_map_part(Plan& plan, const Json& entry, const char* kind) {
    const Json* to = entry.find("to");
    if (!to || to->kind != Type::object) return join(plan.problem, "\"add\": ", entry.name, " needs \"to\" with a map"), false;
    Node* part = map_for(plan, *to);
    if (!part) return false;
    if (!strcmp(kind, "navigation") || !strcmp(kind, "ai")) {
        const Json* file = entry.find("file");
        if (!named(file)) return join(plan.problem, "\"add\": ", entry.name, " needs \"file\""), false;
        return plan.copy(part, kind, *file);
    }
    Node* list = plan.field(part, !strcmp(kind, "level") ? "levels" : "placements", Type::list);
    if (!list) return false;
    if (const Json* packages = entry.find("packages")) {
        if (packages->kind != Type::list) return join(plan.problem, "\"add\": ", entry.name, ": \"packages\" must be a list of package paths"), false;
        for (const Json* p = packages->first; p; p = p->next) {
            if (!named(p)) return plan.fail("invalid package in ", entry.name);
            if (!plan.copy(list, nullptr, *p)) return false;
        }
        return true;
    }
    const Json* package = entry.find("package");
    if (!named(package)) return plan.fail("missing package for ", entry.name);
    return plan.copy(list, nullptr, *package);
}

// Reads a 3-component vector from either [x,y,z] or {"X":x,"Y":y,"Z":z} (or Pitch/Yaw/Roll).
bool read_vec3_json(const Json& node, const char* const keys[3], double out[3]) {
    out[0] = out[1] = out[2] = 0.0;
    if (node.kind == Json::Kind::list && node.count == 3) {
        for (uint32_t i = 0; i < 3; ++i) {
            const Json* e = node.at(i);
            if (!e || e->kind != Json::Kind::number) return false;
            out[i] = e->whole ? double(e->integer) : e->number;
        }
        return true;
    }
    if (node.kind == Json::Kind::object) {
        bool any = false;
        for (const Json* f = node.first; f; f = f->next) {
            int idx = -1;
            for (int k = 0; k < 3; ++k) if (same_ci(f->name, keys[k])) idx = k;
            if (idx < 0 || f->kind != Json::Kind::number) return false;
            out[idx] = f->whole ? double(f->integer) : f->number;
            any = true;
        }
        return any;
    }
    return false;
}

bool is_transform_set_key(const char* key, const char*& base_field) {
    if (same_ci(key, "RootComponent.RelativeLocation") || same_ci(key, "RelativeLocation")) {
        base_field = "location"; return true;
    }
    if (same_ci(key, "RootComponent.RelativeRotation") || same_ci(key, "RelativeRotation")) {
        base_field = "rotation"; return true;
    }
    if (same_ci(key, "RootComponent.RelativeScale3D") || same_ci(key, "RelativeScale3D")) {
        base_field = "scale"; return true;
    }
    return false;
}

bool vector_field(Plan& plan, Node* move, const char* name, const Json* source, bool rotation = false) {
    static const char* const xyz[] = {"X", "Y", "Z"};
    static const char* const pyr[] = {"Pitch", "Yaw", "Roll"};
    double values[3]{};
    if (source && !read_vec3_json(*source, rotation ? pyr : xyz, values)) return false;
    Node* list = plan.field(move, name, Type::list);
    for (double value : values) {
        Node* number = plan.append(list, nullptr, Type::number);
        if (!number) return false;
        number->number = value;
    }
    return true;
}

bool change_map_part(Plan& plan, const Json& entry, const Json& target) {
    Node* part = map_for(plan, target);
    if (!part) return false;
    const Json* placements = target.find("placements");
    const Json* component = target.find("component");
    const Json* id = target.find(placements ? "row" : "actor");
    Node* group = nullptr;
    if (placements) {
        Node* lists = plan.field(part, "placement_changes");
        if (!lists) return false;
        const char* key = placements->text;
        for (const Json* list = lists->first; list; list = list->next)
            if (same_ci(list->name, key)) { key = list->name; break; }
        group = plan.field(lists, key);
    } else {
        Node* levels = plan.field(plan.field(part, "changes"), "levels");
        const Json* level = target.find("level");
        group = plan.field(levels, named(level) ? level->text : "PersistentLevel");
    }
    if (!group) return false;
    if (entry.find("remove") && !plan.copy(plan.field(group, "remove", Type::list), nullptr, *id)) return false;
    const Json* set = entry.find("set");
    if (!set) return true;

    const Json* location = nullptr;
    const Json* rotation = nullptr;
    const Json* scale = nullptr;
    if (!component) {
        for (const Json* f = set->first; f; f = f->next) {
            const char* key = nullptr;
            if (!is_transform_set_key(f->name, key)) continue;
            if (!strcmp(key, "location")) location = f;
            else if (!strcmp(key, "rotation")) rotation = f;
            else scale = f;
        }
    }
    // A partial actor transform remains an ordinary property edit. Placement rows
    // use the map backend's complete pose even if only one coordinate set changed.
    const bool moving = placements ? (location || rotation || scale) : (location && rotation);
    if (moving) {
        Node* move = plan.field(plan.field(group, "move"), id->text, Type::object, true);
        if (!move || !vector_field(plan, move, "location", location) ||
            !vector_field(plan, move, "rotation", rotation, true) ||
            (scale && !vector_field(plan, move, "scale", scale)))
            return plan.fail(placements ? "invalid placement transform for row " : "invalid transform value for actor ", id->text);
    }

    Node* fields = nullptr;
    for (const Json* f = set->first; f; f = f->next) {
        const char* key = nullptr;
        if (moving && is_transform_set_key(f->name, key)) continue;
        if (!fields) fields = plan.field(plan.field(group, "set"), id->text, Type::object, placements != nullptr);
        if (!fields) return false;
        // Component targets and dotted paths share one slot. The last edit wins.
        if (!component) {
            if (!plan.copy(fields, f->name, *f, true)) return false;
        } else {
            Text path;
            if (!join(path, component->text, ".", f->name)) { plan.result = TSUCHI_NO_MEMORY; return false; }
            const bool fresh = !fields->find(path.get());
            const bool copied = plan.copy(fields, path.get(), *f, true);
            if (fresh && copied) fields->last->path = path;
            else path.clear();
            if (!copied) return false;
        }
    }
    return true;
}

bool is_map_add_kind(const char* kind) {
    return !strcmp(kind, "level") || !strcmp(kind, "placements") || !strcmp(kind, "navigation") || !strcmp(kind, "ai");
}

const char* content_group_for_kind(const char* kind) {
    if (!strcmp(kind, "treasure_series")) return "treasure_series";
    if (!strcmp(kind, "treasure")) return "treasures";
    if (!strcmp(kind, "creature")) return "creatures";
    if (!strcmp(kind, "pikmin")) return "pikmin";
    if (!strcmp(kind, "squad")) return "squad";
    if (!strcmp(kind, "sound_bank")) return "sound_banks";
    return nullptr;
}

bool add_row(Plan& plan, const Json& entry) {
    if (!check_row(entry, plan.problem)) return false;
    const Json* table = entry.find("to")->find("table");
    Node* rows = plan.field(plan.domain(Domain::tables), table->text);
    Node* row = plan.field(rows, added_row_name(entry), Type::object, true);
    if (!row) return false;
    if (const Json* from = entry.find("from"))
        if (!plan.copy(row, "from", *from)) return false;
    if (const Json* set = entry.find("set")) {
        if (set->kind != Type::object) return plan.fail("expected a set object for ", entry.name);
        for (const Json* f = set->first; f; f = f->next)
            if (!plan.copy(row, f->name, *f)) return false;
    }
    return true;
}

bool add_declaration(Plan& plan, const Json& entry, const char* kind) {
    if (!strcmp(kind, "actor") || !strcmp(kind, "component")) return plan.runtime_entry(entry, true);
    if (!strcmp(kind, "table_row")) return add_row(plan, entry);

    Node* object = nullptr;
    const bool stage = !strcmp(kind, "stage");
    if (!strcmp(kind, "map") || stage || !strcmp(kind, "cave")) {
        if (const char* family = disabled_family[uint32_t(Domain::new_maps)])
            return plan.fail("this build of the game has that family disabled: ", family);
        const Domain domain = stage ? Domain::new_stages : !strcmp(kind, "cave") ? Domain::new_caves : Domain::new_maps;
        object = plan.field(plan.domain(domain), entry.name);
    } else if (!strcmp(kind, "shaders")) {
        Node* shaders = plan.domain(Domain::shaders);
        if (const Json* file = entry.find("file")) return plan.copy(shaders, nullptr, *file);
        object = plan.append(shaders, nullptr);
    } else if (const char* group = content_group_for_kind(kind)) {
        const bool squad = !strcmp(kind, "squad");
        Node* items = plan.field(plan.domain(Domain::content), group, Type::object, squad);
        if (!strcmp(kind, "sound_bank")) {
            const Json* file = entry.find("file");
            if (!named(file)) return plan.fail("missing file for ", entry.name);
            return plan.copy(items, entry.name, *file);
        }
        object = squad ? items : plan.field(items, entry.name);
    } else {
        return join(plan.problem, "\"add\": ", entry.name, " has an unknown kind: ", kind), false;
    }
    if (!object) return false;
    for (const Json* f = entry.first; f; f = f->next) {
        if (!strcmp(f->name, "kind")) continue;
        const char* name = stage && !strcmp(f->name, "stage_kind") ? "kind" : f->name;
        if (!plan.copy(object, name, *f)) return false;
    }
    return true;
}

enum class Phase { check, early, late };

bool additions(Plan& plan, const Json& section, Phase phase) {
    if (section.kind != Type::object) return plan.fail("\"add\" is an object mapping entry names to declarations");
    for (const Json* e = section.first; e; e = e->next) {
        if (!e->name || !e->name[0] || e->kind != Type::object)
            return plan.fail("\"add\": each entry is a named object with \"kind\"");
        if (!named(e->find("kind")))
            return join(plan.problem, "\"add\": ", e->name, " needs a \"kind\" text field"), false;
        const char* kind = e->find("kind")->text;
        if (is_map_add_kind(kind)) {
            if (phase != Phase::late && !add_map_part(plan, *e, kind)) return false;
        } else if (phase != Phase::early && !add_declaration(plan, *e, kind)) return false;
    }
    return true;
}

bool edits(Plan& plan, const Json& section, Phase phase) {
    if (section.kind != Type::list) return plan.fail("\"change\" is a list of change objects, each with a \"target\"");
    for (const Json* e = section.first; e; e = e->next) {
        const TargetKind kind = check_change(*e, true, plan.problem);
        if (kind == TargetKind::invalid) return false;
        const Json& target = *e->find("target");
        if (kind == TargetKind::level_actor || kind == TargetKind::placement) {
            if (phase != Phase::late && !change_map_part(plan, *e, target)) return false;
        } else if (phase != Phase::early) {
            if (kind == TargetKind::schedule) {
                if (!plan.copy(plan.domain(Domain::academy), nullptr, *e->find("file"))) return false;
            } else if (kind == TargetKind::text_entry) {
                Node* space = plan.field(plan.domain(Domain::text), target.find("text")->text);
                if (!plan.copy(space, target.find("key")->text, *text_value(*e))) return false;
            } else if (kind == TargetKind::table_row) {
                Node* table = plan.field(plan.domain(Domain::tables), target.find("table")->text);
                if (!plan.copy(table, target.find("row")->text, *e->find("set"))) return false;
            } else if (!plan.runtime_entry(*e, false)) return false;
        }
    }
    return true;
}

TSUCHI_Result process(TSUCHI_Mod* mod, Phase phase, const Json* add, const Json* change, Text& problem) {
    Plan plan{problem};
    if ((add && !additions(plan, *add, phase)) || (change && !edits(plan, *change, phase)))
        return plan.result == TSUCHI_OK ? TSUCHI_INVALID : plan.result;
    return plan.run(mod);
}

bool add_well_formed(const Json& section, Text& problem) {
    return process(nullptr, Phase::check, &section, nullptr, problem) == TSUCHI_OK;
}

bool change_well_formed(const Json& section, Text& problem) {
    return process(nullptr, Phase::check, nullptr, &section, problem) == TSUCHI_OK;
}

const Json* enclosing_tree_for(TSUCHI_Mod* mod, const char* key, const Json& section) {
    if (const Json* active = active_declaration_tree()) {
        if (active->find(key) == &section) return active;
    }
    if (declaring_from_manifest()) {
        if (const ModRecord* rec = find_mod(mod_id(mod))) {
            if (rec->manifest && rec->manifest->find(key) == &section) return rec->manifest;
        }
    }
    return nullptr;
}

// Group both sections once per map and mode, even when a declaration comes from code.
TSUCHI_Result add_begin_early(TSUCHI_Mod* mod, const Json& section, Text& problem) {
    const Json* parent = enclosing_tree_for(mod, "add", section);
    return process(mod, Phase::early, &section, parent ? parent->find("change") : nullptr, problem);
}

TSUCHI_Result change_begin_early(TSUCHI_Mod* mod, const Json& section, Text& problem) {
    const Json* parent = enclosing_tree_for(mod, "change", section);
    if (parent && parent->find("add")) return TSUCHI_OK;
    return process(mod, Phase::early, nullptr, &section, problem);
}

TSUCHI_Result add_begin_late(TSUCHI_Mod* mod, const Json& section, Text& problem) {
    return process(mod, Phase::late, &section, nullptr, problem);
}

TSUCHI_Result change_begin_late(TSUCHI_Mod* mod, const Json& section, Text& problem) {
    return process(mod, Phase::late, nullptr, &section, problem);
}

bool nop_well_formed(const Json&, Text&) { return true; }

} // namespace

void register_manifest_backend(ManifestDomain domain, ManifestBackend backend) {
    const uint32_t idx = uint32_t(domain);
    if (idx < kDomains) backends[idx] = backend;
}

void disable_manifest_domain(ManifestDomain domain, const char* family) {
    const uint32_t idx = uint32_t(domain);
    if (idx < kDomains) disabled_family[idx] = family;
}

void changes_manifest_start() {
    if (manifest_sections_registered) return;
    manifest_sections_registered = true;
    // Register ONLY "add" and "change" — early pass for map streaming/edits, late pass for content/tables/text/runtime.
    add_manifest_section({"add", add_well_formed, add_begin_early, true});
    add_manifest_section({"change", change_well_formed, change_begin_early, true});
    add_manifest_section({"add", nop_well_formed, add_begin_late, false});
    add_manifest_section({"change", nop_well_formed, change_begin_late, false});
}

void changes_manifest_reset_for_test() {
    for (uint32_t i = 0; i < kDomains; ++i) {
        backends[i] = ManifestBackend{};
        disabled_family[i] = nullptr;
    }
    manifest_sections_registered = false;
    next_tree_id = 1;
}

} // namespace tsuchi
