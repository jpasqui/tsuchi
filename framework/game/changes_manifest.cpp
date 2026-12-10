// Unified manifest parser and dispatcher for "add" and "change".
// Replaces all nine legacy game-data manifest sections with a single schema,
// preserving per-target timing (early before_world vs late), per-build family gating,
// and ownership/cleanup lifetimes.
#include "manifest_backends.h"

#include <stdint.h>
#include <string.h>

#include "change_values.h"
#include "changes.h"
#include "host.h"
#include "json.h"
#include "list.h"
#include "map_tools.h"
#include "mods.h"
#include "registry.h"
#include "text.h"

namespace tsuchi {
namespace {

using maps::join;

// Contiguous growing text buffer (unlike JsonBuf, which is NUL-delimited).
struct JsonBuf {
    char* data = nullptr;
    size_t used = 0, capacity = 0;

    bool add_bytes(const char* src, size_t n) {
        if (!n) return true;
        if (used + n + 1 > capacity) {
            size_t next = capacity ? capacity * 2 : 256;
            while (next < used + n + 1) next *= 2;
            char* grown = static_cast<char*>(allocate(next));
            if (!grown) return false;
            if (used && data) memcpy(grown, data, used);
            if (data) release(data);
            data = grown;
            capacity = next;
        }
        memcpy(data + used, src, n);
        used += n;
        data[used] = 0;
        return true;
    }
    bool add(const char* s) { return s ? add_bytes(s, strlen(s)) : true; }
    void clear() {
        if (data) release(data);
        data = nullptr;
        used = capacity = 0;
    }
};

constexpr uint32_t kDomains = uint32_t(ManifestDomain::count);
ManifestBackend backends[kDomains] = {};
const char* disabled_family[kDomains] = {};
bool manifest_sections_registered = false;

const Kind kUnifiedTree{"changes.manifest.tree"};
uint64_t next_tree_id = 1;

void end_tree(void* context, uint64_t) {
    release_json(static_cast<const Json*>(context));
}

// ---- Freestanding JSON serializer ------------------------------------------------------------------

bool append_escaped(JsonBuf& out, const char* text, size_t bytes) {
    if (!out.add("\"")) return false;
    static const char kHex[] = "0123456789abcdef";
    for (size_t i = 0; i < bytes; ++i) {
        const unsigned char c = static_cast<unsigned char>(text[i]);
        char buf[8];
        if (c == '"' || c == '\\') {
            buf[0] = '\\'; buf[1] = char(c); buf[2] = 0;
            if (!out.add(buf)) return false;
        } else if (c == '\b') { if (!out.add("\\b")) return false; }
        else if (c == '\f') { if (!out.add("\\f")) return false; }
        else if (c == '\n') { if (!out.add("\\n")) return false; }
        else if (c == '\r') { if (!out.add("\\r")) return false; }
        else if (c == '\t') { if (!out.add("\\t")) return false; }
        else if (c < 32) {
            buf[0] = '\\'; buf[1] = 'u'; buf[2] = '0'; buf[3] = '0';
            buf[4] = kHex[c >> 4]; buf[5] = kHex[c & 15]; buf[6] = 0;
            if (!out.add(buf)) return false;
        } else {
            buf[0] = char(c); buf[1] = 0;
            if (!out.add(buf)) return false;
        }
    }
    return out.add("\"");
}

bool append_str(JsonBuf& out, const char* text) {
    return append_escaped(out, text ? text : "", text ? strlen(text) : 0);
}

bool append_int(JsonBuf& out, int64_t v) {
    char buf[32];
    char* p = buf + sizeof buf;
    *--p = 0;
    const bool neg = v < 0;
    uint64_t u = neg ? uint64_t(-(v + 1)) + 1 : uint64_t(v);
    do { *--p = char('0' + (u % 10)); u /= 10; } while (u);
    if (neg) *--p = '-';
    return out.add(p);
}

bool append_double(JsonBuf& out, double d) {
    if (d != d) return out.add("0"); // NaN guard
    if (d == 0.0) return out.add("0");
    const bool neg = d < 0.0;
    if (neg) d = -d;
    // Handle exact or near-integer numbers cleanly, plus 9 fractional digits.
    const double max_int = 9007199254740992.0;
    if (d < max_int) {
        const int64_t whole = int64_t(d);
        double frac = d - double(whole);
        if (frac < 1e-9) {
            if (neg && whole > 0 && !out.add("-")) return false;
            return append_int(out, whole);
        }
        if (neg && !out.add("-")) return false;
        if (!append_int(out, whole)) return false;
        if (!out.add(".")) return false;
        char digits[12];
        int len = 0;
        uint64_t scaled = uint64_t(frac * 1000000000.0 + 0.5);
        if (scaled >= 1000000000ull) scaled = 999999999ull;
        for (int i = 8; i >= 0; --i) {
            digits[i] = char('0' + (scaled % 10));
            scaled /= 10;
        }
        len = 9;
        while (len > 1 && digits[len - 1] == '0') --len;
        digits[len] = 0;
        return out.add(digits);
    }
    // Scientific fallback for huge numbers
    int exp = 0;
    while (d >= 10.0 && exp < 308) { d *= 0.1; ++exp; }
    if (neg && !out.add("-")) return false;
    if (!append_double(out, d)) return false;
    if (!out.add("e")) return false;
    return append_int(out, exp);
}

bool append_json(JsonBuf& out, const Json& node) {
    switch (node.kind) {
    case Json::Kind::null: return out.add("null");
    case Json::Kind::boolean: return out.add(node.boolean ? "true" : "false");
    case Json::Kind::number:
        return node.whole ? append_int(out, node.integer) : append_double(out, node.number);
    case Json::Kind::text:
        return append_escaped(out, node.text ? node.text : "", node.bytes);
    case Json::Kind::list:
        if (!out.add("[")) return false;
        for (const Json* item = node.first; item; item = item->next) {
            if (item != node.first && !out.add(",")) return false;
            if (!append_json(out, *item)) return false;
        }
        return out.add("]");
    case Json::Kind::object:
        if (!out.add("{")) return false;
        for (const Json* field = node.first; field; field = field->next) {
            if (field != node.first && !out.add(",")) return false;
            if (!append_str(out, field->name) || !out.add(":") || !append_json(out, *field)) return false;
        }
        return out.add("}");
    }
    return false;
}

// Serializes an object omitting one or two specified keys (e.g. "kind" or "to").
bool append_object_without(JsonBuf& out, const Json& obj, const char* skip1, const char* skip2 = nullptr) {
    if (!out.add("{")) return false;
    bool first = true;
    for (const Json* field = obj.first; field; field = field->next) {
        if ((skip1 && !strcmp(field->name, skip1)) || (skip2 && !strcmp(field->name, skip2))) continue;
        if (!first && !out.add(",")) return false;
        first = false;
        if (!append_str(out, field->name) || !out.add(":") || !append_json(out, *field)) return false;
    }
    return out.add("}");
}

bool whole_text(const Json* value) {
    return value && value->kind == Json::Kind::text && strlen(value->text) == value->bytes;
}

bool non_empty_text(const Json* value) {
    return whole_text(value) && value->bytes > 0;
}

bool same_ci(const char* a, const char* b) {
    for (;; ++a, ++b) {
        const char x = *a >= 'A' && *a <= 'Z' ? char(*a + 32) : *a;
        const char y = *b >= 'A' && *b <= 'Z' ? char(*b + 32) : *b;
        if (x != y) return false;
        if (!x) return true;
    }
}

bool domain_ok(ManifestDomain domain, const char* what, Text& wrong) {
    const uint32_t idx = uint32_t(domain);
    if (disabled_family[idx]) {
        join(wrong, "mod.json uses ", what, ", and this build of the game has that family disabled: ", disabled_family[idx]);
        return false;
    }
    return true;
}

// Parse a synthesized JSON buffer, optionally validate via backend, and either discard or own + apply.
TSUCHI_Result run_domain_json(TSUCHI_Mod* mod, ManifestDomain domain, const JsonBuf& json_buf, Text& problem, bool apply) {
    const ManifestBackend& backend = backends[uint32_t(domain)];
    if (!backend.well_formed || (apply && !backend.begin)) {
        if (disabled_family[uint32_t(domain)]) {
            join(problem, "this build of the game has that family disabled: ", disabled_family[uint32_t(domain)]);
            return TSUCHI_UNSUPPORTED;
        }
        return TSUCHI_NOT_READY;
    }
    JsonError err{};
    const Json* tree = read_json(json_buf.data ? json_buf.data : "", json_buf.used, &err);
    if (!tree) {
        if (err.allocation_failure) return TSUCHI_NO_MEMORY;
        problem.set(err.what ? err.what : "invalid unified manifest translation");
        return TSUCHI_INVALID;
    }
    if (!backend.well_formed(*tree, problem)) {
        release_json(tree);
        return TSUCHI_INVALID;
    }
    if (!apply) {
        release_json(tree);
        return TSUCHI_OK;
    }
    // Own the synthesized Json tree BEFORE calling backend.begin so LIFO cleanup on mod_stop
    // tears down backend structures before releasing the Json tree they borrow pointers into.
    const uint64_t tree_id = next_tree_id++;
    const TSUCHI_Result owned = own(mod, kUnifiedTree, tree_id, end_tree, const_cast<Json*>(tree));
    if (owned != TSUCHI_OK) {
        release_json(tree);
        return owned;
    }
    const TSUCHI_Result r = backend.begin(mod, *tree, problem);
    if (r != TSUCHI_OK) {
        if (disown(mod, kUnifiedTree, tree_id) == TSUCHI_OK) release_json(tree);
        return r;
    }
    return TSUCHI_OK;
}

// ---- Helpers to classify "add" kinds and "change" targets ------------------------------------------

bool is_map_add_kind(const char* kind) {
    return !strcmp(kind, "level") || !strcmp(kind, "placements") || !strcmp(kind, "navigation") || !strcmp(kind, "ai");
}

bool is_content_add_kind(const char* kind) {
    return !strcmp(kind, "treasure_series") || !strcmp(kind, "treasure") || !strcmp(kind, "creature") ||
           !strcmp(kind, "pikmin") || !strcmp(kind, "squad") || !strcmp(kind, "sound_bank");
}

bool is_runtime_add_kind(const char* kind) {
    return !strcmp(kind, "actor") || !strcmp(kind, "component");
}

bool is_known_add_kind(const char* kind) {
    return is_map_add_kind(kind) || is_content_add_kind(kind) || is_runtime_add_kind(kind) ||
           !strcmp(kind, "map") || !strcmp(kind, "stage") || !strcmp(kind, "cave") ||
           !strcmp(kind, "table_row") || !strcmp(kind, "shaders");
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

bool append_vec3_array(JsonBuf& out, const double v[3]) {
    if (!out.add("[")) return false;
    for (int i = 0; i < 3; ++i) {
        if (i && !out.add(",")) return false;
        if (!append_double(out, v[i])) return false;
    }
    return out.add("]");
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

// ---- Synthesize early "maps" array from "add" (level/placements/navigation/ai) ---------------------

struct MapKey {
    const char* map;
    const char* mode; // "" if absent
};

bool same_map_key(const MapKey& a, const MapKey& b) {
    return same_ci(a.map, b.map) && same_ci(a.mode, b.mode);
}

// Appends levels / placements / navigation / ai fields from an "add" section for one (map, mode) key.
bool append_add_fields_for_map(const Json& section, const MapKey& key, JsonBuf& out, Text& wrong) {
    bool any_levels = false, any_placements = false;
    const char* nav_file = nullptr;
    const char* ai_file = nullptr;
    for (const Json* entry = section.first; entry; entry = entry->next) {
        const Json* kind = entry->find("kind");
        if (!non_empty_text(kind) || !is_map_add_kind(kind->text)) continue;
        const Json* to = entry->find("to");
        const Json* map = to->find("map");
        const Json* mode = to->find("mode");
        const MapKey ek{map->text, mode ? mode->text : ""};
        if (!same_map_key(ek, key)) continue;
        if (!strcmp(kind->text, "level")) any_levels = true;
        else if (!strcmp(kind->text, "placements")) any_placements = true;
        else if (!strcmp(kind->text, "navigation")) {
            const Json* file = entry->find("file");
            if (!non_empty_text(file)) { join(wrong, "\"add\": ", entry->name, " needs \"file\""); return false; }
            if (nav_file) { join(wrong, "\"add\": navigation declared twice for ", key.map); return false; }
            nav_file = file->text;
        } else if (!strcmp(kind->text, "ai")) {
            const Json* file = entry->find("file");
            if (!non_empty_text(file)) { join(wrong, "\"add\": ", entry->name, " needs \"file\""); return false; }
            if (ai_file) { join(wrong, "\"add\": ai declared twice for ", key.map); return false; }
            ai_file = file->text;
        }
    }
    auto emit_pkg_list = [&](const char* kind_name, const char* json_key) -> bool {
        if (!out.add(",\"") || !out.add(json_key) || !out.add("\":[")) return false;
        bool first = true;
        for (const Json* entry = section.first; entry; entry = entry->next) {
            const Json* kind = entry->find("kind");
            if (!non_empty_text(kind) || strcmp(kind->text, kind_name)) continue;
            const Json* to = entry->find("to");
            const MapKey ek{to->find("map")->text, to->find("mode") ? to->find("mode")->text : ""};
            if (!same_map_key(ek, key)) continue;
            if (const Json* pkgs = entry->find("packages")) {
                if (pkgs->kind != Json::Kind::list) {
                    join(wrong, "\"add\": ", entry->name, ": \"packages\" must be a list of package paths");
                    return false;
                }
                for (const Json* p = pkgs->first; p; p = p->next) {
                    if (!non_empty_text(p)) { join(wrong, "\"add\": ", entry->name, ": each package path must be text"); return false; }
                    if (!first && !out.add(",")) return false;
                    first = false;
                    if (!append_str(out, p->text)) return false;
                }
            } else {
                const Json* pkg = entry->find("package");
                if (!non_empty_text(pkg)) { join(wrong, "\"add\": ", entry->name, " needs \"package\""); return false; }
                if (!first && !out.add(",")) return false;
                first = false;
                if (!append_str(out, pkg->text)) return false;
            }
        }
        return out.add("]");
    };
    if (any_levels && !emit_pkg_list("level", "levels")) return false;
    if (any_placements && !emit_pkg_list("placements", "placements")) return false;
    if (nav_file && (!out.add(",\"navigation\":") || !append_str(out, nav_file))) return false;
    if (ai_file && (!out.add(",\"ai\":") || !append_str(out, ai_file))) return false;
    return true;
}

// Appends inline "changes" and "placement_changes" fields from a "change" section for one (map, mode) key.
bool append_change_fields_for_map(const Json& section, const MapKey& key, JsonBuf& out, Text& wrong) {
    static const char* const kXYZ[3] = {"X", "Y", "Z"};
    static const char* const kPYR[3] = {"Pitch", "Yaw", "Roll"};
    List<const char*> sublevels;
    List<const char*> plists;
    List<MapKey> keys; // unused sentinel for cleanup macro parity
    (void)keys;
    for (const Json* entry = section.first; entry; entry = entry->next) {
        const Json* target = entry->find("target");
        const Json* map = target ? target->find("map") : nullptr;
        if (!non_empty_text(map)) continue;
        const Json* mode = target->find("mode");
        const MapKey ek{map->text, mode ? mode->text : ""};
        if (!same_map_key(ek, key)) continue;
        if (const Json* plist = target->find("placements")) {
            if (!non_empty_text(plist)) { join(wrong, "\"change\": \"target.placements\" must be text"); sublevels.clear(); plists.clear(); return false; }
            bool seen = false;
            for (uint32_t i = 0; i < plists.count && !seen; ++i) seen = same_ci(plists[i], plist->text);
            if (!seen && !plists.add(plist->text)) { sublevels.clear(); plists.clear(); return false; }
        } else if (target->find("actor")) {
            const Json* lvl = target->find("level");
            const char* lvl_name = non_empty_text(lvl) ? lvl->text : "PersistentLevel";
            bool seen = false;
            for (uint32_t i = 0; i < sublevels.count && !seen; ++i) seen = !strcmp(sublevels[i], lvl_name);
            if (!seen && !sublevels.add(lvl_name)) { sublevels.clear(); plists.clear(); return false; }
        }
    }
    const MapKey single_key[1] = {key};
    const uint32_t k = 0;
    const MapKey* keys_ptr = single_key;
    (void)keys_ptr;
    auto& kref = single_key[k];
    if (sublevels.count) {
        if (!out.add(",\"changes\":{\"levels\":{")) { sublevels.clear(); plists.clear(); return false; }
        for (uint32_t s = 0; s < sublevels.count; ++s) {
            if (s && !out.add(",")) { sublevels.clear(); plists.clear(); return false; }
            if (!append_str(out, sublevels[s]) || !out.add(":{")) { sublevels.clear(); plists.clear(); return false; }
            bool wrote_part = false;
            bool any_remove = false;
            for (const Json* entry = section.first; entry; entry = entry->next) {
                const Json* target = entry->find("target");
                if (!target || target->find("placements") || !target->find("actor")) continue;
                const Json* map = target->find("map");
                const Json* mode = target->find("mode");
                if (!same_map_key({map->text, mode ? mode->text : ""}, kref)) continue;
                const char* lvl = non_empty_text(target->find("level")) ? target->find("level")->text : "PersistentLevel";
                if (strcmp(lvl, sublevels[s])) continue;
                const Json* rm = entry->find("remove");
                if (rm && rm->kind == Json::Kind::boolean && rm->boolean) any_remove = true;
            }
            if (any_remove) {
                if (!out.add("\"remove\":[")) { sublevels.clear(); plists.clear(); return false; }
                bool first = true;
                for (const Json* entry = section.first; entry; entry = entry->next) {
                    const Json* target = entry->find("target");
                    if (!target || target->find("placements") || !target->find("actor")) continue;
                    const Json* map = target->find("map");
                    const Json* mode = target->find("mode");
                    if (!same_map_key({map->text, mode ? mode->text : ""}, kref)) continue;
                    const char* lvl = non_empty_text(target->find("level")) ? target->find("level")->text : "PersistentLevel";
                    if (strcmp(lvl, sublevels[s])) continue;
                    const Json* rm = entry->find("remove");
                    if (!rm || rm->kind != Json::Kind::boolean || !rm->boolean) continue;
                    if (!first && !out.add(",")) { sublevels.clear(); plists.clear(); return false; }
                    first = false;
                    if (!append_str(out, target->find("actor")->text)) { sublevels.clear(); plists.clear(); return false; }
                }
                if (!out.add("]")) { sublevels.clear(); plists.clear(); return false; }
                wrote_part = true;
            }
            bool any_move = false;
            for (const Json* entry = section.first; entry; entry = entry->next) {
                const Json* target = entry->find("target");
                if (!target || target->find("placements") || !target->find("actor") || target->find("component")) continue;
                const Json* map = target->find("map");
                const Json* mode = target->find("mode");
                if (!same_map_key({map->text, mode ? mode->text : ""}, kref)) continue;
                const char* lvl = non_empty_text(target->find("level")) ? target->find("level")->text : "PersistentLevel";
                if (strcmp(lvl, sublevels[s])) continue;
                const Json* set = entry->find("set");
                if (!set || set->kind != Json::Kind::object) continue;
                bool has_loc = false, has_rot = false;
                for (const Json* f = set->first; f; f = f->next) {
                    const char* kind = nullptr;
                    if (is_transform_set_key(f->name, kind)) {
                        if (!strcmp(kind, "location")) has_loc = true;
                        else if (!strcmp(kind, "rotation")) has_rot = true;
                    }
                }
                if (has_loc && has_rot) any_move = true;
            }
            if (any_move) {
                if (wrote_part && !out.add(",")) { sublevels.clear(); plists.clear(); return false; }
                if (!out.add("\"move\":{")) { sublevels.clear(); plists.clear(); return false; }
                bool first = true;
                for (const Json* entry = section.first; entry; entry = entry->next) {
                    const Json* target = entry->find("target");
                    if (!target || target->find("placements") || !target->find("actor") || target->find("component")) continue;
                    const Json* map = target->find("map");
                    const Json* mode = target->find("mode");
                    if (!same_map_key({map->text, mode ? mode->text : ""}, kref)) continue;
                    const char* lvl = non_empty_text(target->find("level")) ? target->find("level")->text : "PersistentLevel";
                    if (strcmp(lvl, sublevels[s])) continue;
                    const Json* set = entry->find("set");
                    if (!set || set->kind != Json::Kind::object) continue;
                    const Json* jloc = nullptr, *jrot = nullptr, *jscale = nullptr;
                    for (const Json* f = set->first; f; f = f->next) {
                        const char* kind = nullptr;
                        if (is_transform_set_key(f->name, kind)) {
                            if (!strcmp(kind, "location")) jloc = f;
                            else if (!strcmp(kind, "rotation")) jrot = f;
                            else if (!strcmp(kind, "scale")) jscale = f;
                        }
                    }
                    if (!jloc || !jrot) continue;
                    double loc[3], rot[3], scale[3];
                    if (!read_vec3_json(*jloc, kXYZ, loc) || !read_vec3_json(*jrot, kPYR, rot) ||
                        (jscale && !read_vec3_json(*jscale, kXYZ, scale))) {
                        join(wrong, "\"change\": invalid transform value for actor ", target->find("actor")->text);
                        sublevels.clear(); plists.clear(); return false;
                    }
                    if (!first && !out.add(",")) { sublevels.clear(); plists.clear(); return false; }
                    first = false;
                    if (!append_str(out, target->find("actor")->text) || !out.add(":{\"location\":") ||
                        !append_vec3_array(out, loc) || !out.add(",\"rotation\":") || !append_vec3_array(out, rot)) {
                        sublevels.clear(); plists.clear(); return false;
                    }
                    if (jscale && (!out.add(",\"scale\":") || !append_vec3_array(out, scale))) {
                        sublevels.clear(); plists.clear(); return false;
                    }
                    if (!out.add("}")) { sublevels.clear(); plists.clear(); return false; }
                }
                if (!out.add("}")) { sublevels.clear(); plists.clear(); return false; }
                wrote_part = true;
            }
            bool any_set = false;
            for (const Json* entry = section.first; entry; entry = entry->next) {
                const Json* target = entry->find("target");
                if (!target || target->find("placements") || !target->find("actor")) continue;
                const Json* map = target->find("map");
                const Json* mode = target->find("mode");
                if (!same_map_key({map->text, mode ? mode->text : ""}, kref)) continue;
                const char* lvl = non_empty_text(target->find("level")) ? target->find("level")->text : "PersistentLevel";
                if (strcmp(lvl, sublevels[s])) continue;
                const Json* set = entry->find("set");
                if (!set || set->kind != Json::Kind::object) continue;
                const bool is_move = !target->find("component") &&
                    (set->find("RootComponent.RelativeLocation") || set->find("RelativeLocation")) &&
                    (set->find("RootComponent.RelativeRotation") || set->find("RelativeRotation"));
                for (const Json* f = set->first; f; f = f->next) {
                    const char* kind = nullptr;
                    if (is_move && is_transform_set_key(f->name, kind)) continue;
                    any_set = true;
                }
            }
            if (any_set) {
                if (wrote_part && !out.add(",")) { sublevels.clear(); plists.clear(); return false; }
                if (!out.add("\"set\":{")) { sublevels.clear(); plists.clear(); return false; }
                bool first_actor = true;
                for (const Json* entry = section.first; entry; entry = entry->next) {
                    const Json* target = entry->find("target");
                    if (!target || target->find("placements") || !target->find("actor")) continue;
                    const Json* map = target->find("map");
                    const Json* mode = target->find("mode");
                    if (!same_map_key({map->text, mode ? mode->text : ""}, kref)) continue;
                    const char* lvl = non_empty_text(target->find("level")) ? target->find("level")->text : "PersistentLevel";
                    if (strcmp(lvl, sublevels[s])) continue;
                    const Json* set = entry->find("set");
                    if (!set || set->kind != Json::Kind::object) continue;
                    const Json* comp = target->find("component");
                    const bool is_move = !comp &&
                        (set->find("RootComponent.RelativeLocation") || set->find("RelativeLocation")) &&
                        (set->find("RootComponent.RelativeRotation") || set->find("RelativeRotation"));
                    bool has_fields = false;
                    for (const Json* f = set->first; f; f = f->next) {
                        const char* kind = nullptr;
                        if (is_move && is_transform_set_key(f->name, kind)) continue;
                        has_fields = true;
                    }
                    if (!has_fields) continue;
                    if (!first_actor && !out.add(",")) { sublevels.clear(); plists.clear(); return false; }
                    first_actor = false;
                    if (!append_str(out, target->find("actor")->text) || !out.add(":{")) { sublevels.clear(); plists.clear(); return false; }
                    bool first_field = true;
                    for (const Json* f = set->first; f; f = f->next) {
                        const char* kind = nullptr;
                        if (is_move && is_transform_set_key(f->name, kind)) continue;
                        if (!first_field && !out.add(",")) { sublevels.clear(); plists.clear(); return false; }
                        first_field = false;
                        if (non_empty_text(comp)) {
                            Text prefixed;
                            if (!join(prefixed, comp->text, ".", f->name) || !append_str(out, prefixed.get())) {
                                prefixed.clear(); sublevels.clear(); plists.clear(); return false;
                            }
                            prefixed.clear();
                        } else {
                            if (!append_str(out, f->name)) { sublevels.clear(); plists.clear(); return false; }
                        }
                        if (!out.add(":") || !append_json(out, *f)) { sublevels.clear(); plists.clear(); return false; }
                    }
                    if (!out.add("}")) { sublevels.clear(); plists.clear(); return false; }
                }
                if (!out.add("}")) { sublevels.clear(); plists.clear(); return false; }
            }
            if (!out.add("}")) { sublevels.clear(); plists.clear(); return false; }
        }
        if (!out.add("}}")) { sublevels.clear(); plists.clear(); return false; }
    }
    if (plists.count) {
        if (!out.add(",\"placement_changes\":{")) { sublevels.clear(); plists.clear(); return false; }
        for (uint32_t p = 0; p < plists.count; ++p) {
            if (p && !out.add(",")) { sublevels.clear(); plists.clear(); return false; }
            if (!append_str(out, plists[p]) || !out.add(":{")) { sublevels.clear(); plists.clear(); return false; }
            bool wrote_part = false;
            bool any_remove = false, any_move = false, any_set = false;
            for (const Json* entry = section.first; entry; entry = entry->next) {
                const Json* target = entry->find("target");
                const Json* pl = target ? target->find("placements") : nullptr;
                if (!non_empty_text(pl) || !same_ci(pl->text, plists[p])) continue;
                const Json* map = target->find("map");
                const Json* mode = target->find("mode");
                if (!same_map_key({map->text, mode ? mode->text : ""}, kref)) continue;
                const Json* row = target->find("row");
                if (!non_empty_text(row)) { join(wrong, "\"change\": placement target needs \"row\" as decimal text"); sublevels.clear(); plists.clear(); return false; }
                const Json* rm = entry->find("remove");
                if (rm && rm->kind == Json::Kind::boolean && rm->boolean) any_remove = true;
                if (const Json* set = entry->find("set"); set && set->kind == Json::Kind::object) {
                    for (const Json* f = set->first; f; f = f->next) {
                        const char* kind = nullptr;
                        if (is_transform_set_key(f->name, kind)) any_move = true;
                        else any_set = true;
                    }
                }
            }
            if (any_move) {
                if (!out.add("\"move\":{")) { sublevels.clear(); plists.clear(); return false; }
                bool first = true;
                for (const Json* entry = section.first; entry; entry = entry->next) {
                    const Json* target = entry->find("target");
                    const Json* pl = target ? target->find("placements") : nullptr;
                    if (!non_empty_text(pl) || !same_ci(pl->text, plists[p])) continue;
                    const Json* map = target->find("map");
                    const Json* mode = target->find("mode");
                    if (!same_map_key({map->text, mode ? mode->text : ""}, kref)) continue;
                    const Json* set = entry->find("set");
                    if (!set || set->kind != Json::Kind::object) continue;
                    const Json* jloc = nullptr, *jrot = nullptr, *jscale = nullptr;
                    for (const Json* f = set->first; f; f = f->next) {
                        const char* kind = nullptr;
                        if (is_transform_set_key(f->name, kind)) {
                            if (!strcmp(kind, "location")) jloc = f;
                            else if (!strcmp(kind, "rotation")) jrot = f;
                            else if (!strcmp(kind, "scale")) jscale = f;
                        }
                    }
                    if (!jloc && !jrot && !jscale) continue;
                    double loc[3]{0, 0, 0}, rot[3]{0, 0, 0}, scale[3]{1, 1, 1};
                    if ((jloc && !read_vec3_json(*jloc, kXYZ, loc)) ||
                        (jrot && !read_vec3_json(*jrot, kPYR, rot)) ||
                        (jscale && !read_vec3_json(*jscale, kXYZ, scale))) {
                        join(wrong, "\"change\": invalid placement transform for row ", target->find("row")->text);
                        sublevels.clear(); plists.clear(); return false;
                    }
                    if (!first && !out.add(",")) { sublevels.clear(); plists.clear(); return false; }
                    first = false;
                    if (!append_str(out, target->find("row")->text) || !out.add(":{\"location\":") ||
                        !append_vec3_array(out, loc) || !out.add(",\"rotation\":") || !append_vec3_array(out, rot)) {
                        sublevels.clear(); plists.clear(); return false;
                    }
                    if (jscale && (!out.add(",\"scale\":") || !append_vec3_array(out, scale))) {
                        sublevels.clear(); plists.clear(); return false;
                    }
                    if (!out.add("}")) { sublevels.clear(); plists.clear(); return false; }
                }
                if (!out.add("}")) { sublevels.clear(); plists.clear(); return false; }
                wrote_part = true;
            }
            if (any_remove) {
                if (wrote_part && !out.add(",")) { sublevels.clear(); plists.clear(); return false; }
                if (!out.add("\"remove\":[")) { sublevels.clear(); plists.clear(); return false; }
                bool first = true;
                for (const Json* entry = section.first; entry; entry = entry->next) {
                    const Json* target = entry->find("target");
                    const Json* pl = target ? target->find("placements") : nullptr;
                    if (!non_empty_text(pl) || !same_ci(pl->text, plists[p])) continue;
                    const Json* map = target->find("map");
                    const Json* mode = target->find("mode");
                    if (!same_map_key({map->text, mode ? mode->text : ""}, kref)) continue;
                    const Json* rm = entry->find("remove");
                    if (!rm || rm->kind != Json::Kind::boolean || !rm->boolean) continue;
                    if (!first && !out.add(",")) { sublevels.clear(); plists.clear(); return false; }
                    first = false;
                    if (!append_str(out, target->find("row")->text)) { sublevels.clear(); plists.clear(); return false; }
                }
                if (!out.add("]")) { sublevels.clear(); plists.clear(); return false; }
                wrote_part = true;
            }
            if (any_set) {
                if (wrote_part && !out.add(",")) { sublevels.clear(); plists.clear(); return false; }
                if (!out.add("\"set\":{")) { sublevels.clear(); plists.clear(); return false; }
                bool first_row = true;
                for (const Json* entry = section.first; entry; entry = entry->next) {
                    const Json* target = entry->find("target");
                    const Json* pl = target ? target->find("placements") : nullptr;
                    if (!non_empty_text(pl) || !same_ci(pl->text, plists[p])) continue;
                    const Json* map = target->find("map");
                    const Json* mode = target->find("mode");
                    if (!same_map_key({map->text, mode ? mode->text : ""}, kref)) continue;
                    const Json* set = entry->find("set");
                    if (!set || set->kind != Json::Kind::object) continue;
                    bool has_blobs = false;
                    for (const Json* f = set->first; f; f = f->next) {
                        const char* kind = nullptr;
                        if (!is_transform_set_key(f->name, kind)) has_blobs = true;
                    }
                    if (!has_blobs) continue;
                    if (!first_row && !out.add(",")) { sublevels.clear(); plists.clear(); return false; }
                    first_row = false;
                    if (!append_str(out, target->find("row")->text) || !out.add(":{")) { sublevels.clear(); plists.clear(); return false; }
                    bool first_blob = true;
                    for (const Json* f = set->first; f; f = f->next) {
                        const char* kind = nullptr;
                        if (is_transform_set_key(f->name, kind)) continue;
                        if (!first_blob && !out.add(",")) { sublevels.clear(); plists.clear(); return false; }
                        first_blob = false;
                        if (!append_str(out, f->name) || !out.add(":") || !append_json(out, *f)) {
                            sublevels.clear(); plists.clear(); return false;
                        }
                    }
                    if (!out.add("}")) { sublevels.clear(); plists.clear(); return false; }
                }
                if (!out.add("}")) { sublevels.clear(); plists.clear(); return false; }
            }
            if (!out.add("}")) { sublevels.clear(); plists.clear(); return false; }
        }
        if (!out.add("}")) { sublevels.clear(); plists.clear(); return false; }
    }
    sublevels.clear();
    plists.clear();
    return true;
}

bool build_maps_combined(const Json* add_sec, const Json* ch_sec, JsonBuf& out, bool& has_any, Text& wrong) {
    has_any = false;
    List<MapKey> keys;
    auto push_key = [&](const MapKey& k) -> bool {
        for (uint32_t i = 0; i < keys.count; ++i)
            if (same_map_key(keys[i], k)) return true;
        return keys.add(k) != nullptr;
    };
    if (add_sec && add_sec->kind == Json::Kind::object) {
        for (const Json* entry = add_sec->first; entry; entry = entry->next) {
            const Json* kind = entry->find("kind");
            if (!non_empty_text(kind) || !is_map_add_kind(kind->text)) continue;
            const Json* to = entry->find("to");
            const Json* map = to && to->kind == Json::Kind::object ? to->find("map") : nullptr;
            const Json* mode = to && to->kind == Json::Kind::object ? to->find("mode") : nullptr;
            if (!non_empty_text(map)) {
                join(wrong, "\"add\": ", entry->name, " needs \"to\": {\"map\": \"/Game/...\"}");
                keys.clear();
                return false;
            }
            if (mode && !non_empty_text(mode)) {
                join(wrong, "\"add\": ", entry->name, ": \"to.mode\" must be text");
                keys.clear();
                return false;
            }
            if (!push_key({map->text, mode ? mode->text : ""})) { keys.clear(); return false; }
        }
    }
    if (ch_sec && ch_sec->kind == Json::Kind::list) {
        for (const Json* entry = ch_sec->first; entry; entry = entry->next) {
            const Json* target = entry->kind == Json::Kind::object ? entry->find("target") : nullptr;
            if (!target || target->kind != Json::Kind::object) continue;
            const Json* map = target->find("map");
            const Json* placements = target->find("placements");
            if (!map && !placements) continue;
            if (!non_empty_text(map)) {
                join(wrong, "\"change\": level actor or placement row change in a manifest needs \"target.map\"");
                keys.clear();
                return false;
            }
            const Json* mode = target->find("mode");
            if (mode && !non_empty_text(mode)) {
                join(wrong, "\"change\": \"target.mode\" must be text");
                keys.clear();
                return false;
            }
            if (!push_key({map->text, mode ? mode->text : ""})) { keys.clear(); return false; }
        }
    }
    if (!keys.count) return true;
    has_any = true;
    if (!out.add("[")) { keys.clear(); return false; }
    for (uint32_t k = 0; k < keys.count; ++k) {
        if (k && !out.add(",")) { keys.clear(); return false; }
        if (!out.add("{\"map\":") || !append_str(out, keys[k].map)) { keys.clear(); return false; }
        if (keys[k].mode[0] && (!out.add(",\"mode\":") || !append_str(out, keys[k].mode))) { keys.clear(); return false; }
        if (add_sec && !append_add_fields_for_map(*add_sec, keys[k], out, wrong)) { keys.clear(); return false; }
        if (ch_sec && !append_change_fields_for_map(*ch_sec, keys[k], out, wrong)) { keys.clear(); return false; }
        if (!out.add("}")) { keys.clear(); return false; }
    }
    keys.clear();
    return out.add("]");
}

bool build_maps_from_add(const Json& section, JsonBuf& out, bool& has_any, Text& wrong) {
    return build_maps_combined(&section, nullptr, out, has_any, wrong);
}

bool build_maps_from_change(const Json& section, JsonBuf& out, bool& has_any, Text& wrong) {
    return build_maps_combined(nullptr, &section, out, has_any, wrong);
}

// ---- Synthesize late sections from "add" & "change" ------------------------------------------------

bool build_keyed_kind(const Json& section, const char* wanted_kind, JsonBuf& out, bool& has_any) {
    has_any = false;
    for (const Json* e = section.first; e; e = e->next) {
        const Json* k = e->find("kind");
        if (non_empty_text(k) && !strcmp(k->text, wanted_kind)) { has_any = true; break; }
    }
    if (!has_any) return true;
    const bool is_stage = !strcmp(wanted_kind, "stage");
    if (!out.add("{")) return false;
    bool first = true;
    for (const Json* e = section.first; e; e = e->next) {
        const Json* k = e->find("kind");
        if (!non_empty_text(k) || strcmp(k->text, wanted_kind)) continue;
        if (!first && !out.add(",")) return false;
        first = false;
        if (!append_str(out, e->name) || !out.add(":{")) return false;
        bool first_f = true;
        for (const Json* f = e->first; f; f = f->next) {
            if (!strcmp(f->name, "kind")) continue;
            const char* out_name = (is_stage && !strcmp(f->name, "stage_kind")) ? "kind" : f->name;
            if (!first_f && !out.add(",")) return false;
            first_f = false;
            if (!append_str(out, out_name) || !out.add(":") || !append_json(out, *f)) return false;
        }
        if (!out.add("}")) return false;
    }
    return out.add("}");
}

bool build_content_from_add(const Json& section, JsonBuf& out, bool& has_any, Text& wrong) {
    has_any = false;
    static const char* const kKinds[] = {"treasure_series", "treasure", "creature", "pikmin", "squad", "sound_bank"};
    for (const Json* e = section.first; e; e = e->next) {
        const Json* k = e->find("kind");
        if (non_empty_text(k) && is_content_add_kind(k->text)) { has_any = true; break; }
    }
    if (!has_any) return true;
    if (!out.add("{")) return false;
    bool first_group = true;
    for (const char* kind : kKinds) {
        bool any = false;
        for (const Json* e = section.first; e; e = e->next) {
            const Json* k = e->find("kind");
            if (non_empty_text(k) && !strcmp(k->text, kind)) { any = true; break; }
        }
        if (!any) continue;
        if (!first_group && !out.add(",")) return false;
        first_group = false;
        const char* group = content_group_for_kind(kind);
        if (!strcmp(kind, "squad")) {
            // Squad is a single object directly under "squad"
            const Json* chosen = nullptr;
            for (const Json* e = section.first; e; e = e->next) {
                const Json* k = e->find("kind");
                if (non_empty_text(k) && !strcmp(k->text, "squad")) {
                    if (chosen) { wrong.set("\"add\": only one squad entry is allowed per mod"); return false; }
                    chosen = e;
                }
            }
            if (!append_str(out, group) || !out.add(":") || !append_object_without(out, *chosen, "kind")) return false;
        } else if (!strcmp(kind, "sound_bank")) {
            if (!append_str(out, group) || !out.add(":{")) return false;
            bool first_item = true;
            for (const Json* e = section.first; e; e = e->next) {
                const Json* k = e->find("kind");
                if (!non_empty_text(k) || strcmp(k->text, "sound_bank")) continue;
                const Json* file = e->find("file");
                if (!non_empty_text(file)) { join(wrong, "\"add\": ", e->name, " needs \"file\""); return false; }
                if (!first_item && !out.add(",")) return false;
                first_item = false;
                if (!append_str(out, e->name) || !out.add(":") || !append_str(out, file->text)) return false;
            }
            if (!out.add("}")) return false;
        } else {
            if (!append_str(out, group) || !out.add(":{")) return false;
            bool first_item = true;
            for (const Json* e = section.first; e; e = e->next) {
                const Json* k = e->find("kind");
                if (!non_empty_text(k) || strcmp(k->text, kind)) continue;
                if (!first_item && !out.add(",")) return false;
                first_item = false;
                if (!append_str(out, e->name) || !out.add(":") || !append_object_without(out, *e, "kind")) return false;
            }
            if (!out.add("}")) return false;
        }
    }
    return out.add("}");
}

bool build_tables_from_add(const Json& section, JsonBuf& out, bool& has_any, Text& wrong) {
    has_any = false;
    List<const char*> tables;
    for (const Json* e = section.first; e; e = e->next) {
        const Json* k = e->find("kind");
        if (!non_empty_text(k) || strcmp(k->text, "table_row")) continue;
        const Json* to = e->find("to");
        const Json* tbl = to && to->kind == Json::Kind::object ? to->find("table") : nullptr;
        if (!non_empty_text(tbl)) {
            join(wrong, "\"add\": ", e->name, " needs \"to\": {\"table\": \"/Game/...\"}");
            tables.clear();
            return false;
        }
        bool seen = false;
        for (uint32_t i = 0; i < tables.count && !seen; ++i) seen = !strcmp(tables[i], tbl->text);
        if (!seen && !tables.add(tbl->text)) { tables.clear(); return false; }
    }
    if (!tables.count) return true;
    has_any = true;
    if (!out.add("{")) { tables.clear(); return false; }
    for (uint32_t t = 0; t < tables.count; ++t) {
        if (t && !out.add(",")) { tables.clear(); return false; }
        if (!append_str(out, tables[t]) || !out.add(":{")) { tables.clear(); return false; }
        bool first_row = true;
        for (const Json* e = section.first; e; e = e->next) {
            const Json* k = e->find("kind");
            if (!non_empty_text(k) || strcmp(k->text, "table_row")) continue;
            const Json* tbl = e->find("to")->find("table");
            if (strcmp(tbl->text, tables[t])) continue;
            const Json* row_name = e->find("row");
            const char* rname = non_empty_text(row_name) ? row_name->text : e->name;
            const Json* from = e->find("from");
            const Json* set = e->find("set");
            if (!first_row && !out.add(",")) { tables.clear(); return false; }
            first_row = false;
            if (!append_str(out, rname) || !out.add(":{")) { tables.clear(); return false; }
            bool first_f = true;
            if (from) {
                first_f = false;
                if (!out.add("\"from\":") || !append_json(out, *from)) { tables.clear(); return false; }
            }
            if (set) {
                if (set->kind != Json::Kind::object) {
                    join(wrong, "\"add\": ", e->name, ": \"set\" must be an object");
                    tables.clear();
                    return false;
                }
                for (const Json* f = set->first; f; f = f->next) {
                    if (!first_f && !out.add(",")) { tables.clear(); return false; }
                    first_f = false;
                    if (!append_str(out, f->name) || !out.add(":") || !append_json(out, *f)) { tables.clear(); return false; }
                }
            }
            if (!out.add("}")) { tables.clear(); return false; }
        }
        if (!out.add("}")) { tables.clear(); return false; }
    }
    tables.clear();
    return out.add("}");
}

bool build_tables_from_change(const Json& section, JsonBuf& out, bool& has_any, Text& wrong) {
    has_any = false;
    List<const char*> tables;
    for (const Json* e = section.first; e; e = e->next) {
        const Json* target = e->kind == Json::Kind::object ? e->find("target") : nullptr;
        const Json* tbl = target && target->kind == Json::Kind::object ? target->find("table") : nullptr;
        if (!tbl) continue;
        if (!non_empty_text(tbl) || !non_empty_text(target->find("row"))) {
            wrong.set("\"change\": table target needs \"table\" and \"row\" text fields");
            tables.clear();
            return false;
        }
        bool seen = false;
        for (uint32_t i = 0; i < tables.count && !seen; ++i) seen = !strcmp(tables[i], tbl->text);
        if (!seen && !tables.add(tbl->text)) { tables.clear(); return false; }
    }
    if (!tables.count) return true;
    has_any = true;
    if (!out.add("{")) { tables.clear(); return false; }
    for (uint32_t t = 0; t < tables.count; ++t) {
        if (t && !out.add(",")) { tables.clear(); return false; }
        if (!append_str(out, tables[t]) || !out.add(":{")) { tables.clear(); return false; }
        bool first_row = true;
        for (const Json* e = section.first; e; e = e->next) {
            const Json* target = e->find("target");
            const Json* tbl = target ? target->find("table") : nullptr;
            if (!tbl || strcmp(tbl->text, tables[t])) continue;
            const Json* set = e->find("set");
            if (!set || set->kind != Json::Kind::object) {
                wrong.set("\"change\": table entry needs \"set\" object");
                tables.clear();
                return false;
            }
            if (!first_row && !out.add(",")) { tables.clear(); return false; }
            first_row = false;
            if (!append_str(out, target->find("row")->text) || !out.add(":") || !append_json(out, *set)) {
                tables.clear();
                return false;
            }
        }
        if (!out.add("}")) { tables.clear(); return false; }
    }
    tables.clear();
    return out.add("}");
}

bool build_text_from_change(const Json& section, JsonBuf& out, bool& has_any, Text& wrong) {
    has_any = false;
    List<const char*> spaces;
    for (const Json* e = section.first; e; e = e->next) {
        const Json* target = e->kind == Json::Kind::object ? e->find("target") : nullptr;
        const Json* space = target && target->kind == Json::Kind::object ? target->find("text") : nullptr;
        if (!space) continue;
        const Json* val = e->find("set") ? e->find("set") : e->find("value");
        if (!non_empty_text(space) || !non_empty_text(target->find("key")) || !val) {
            wrong.set("\"change\": text entry needs \"target\": {\"text\": \"...\", \"key\": \"...\"} and \"set\" text");
            spaces.clear();
            return false;
        }
        bool seen = false;
        for (uint32_t i = 0; i < spaces.count && !seen; ++i) seen = !strcmp(spaces[i], space->text);
        if (!seen && !spaces.add(space->text)) { spaces.clear(); return false; }
    }
    if (!spaces.count) return true;
    has_any = true;
    if (!out.add("{")) { spaces.clear(); return false; }
    for (uint32_t s = 0; s < spaces.count; ++s) {
        if (s && !out.add(",")) { spaces.clear(); return false; }
        if (!append_str(out, spaces[s]) || !out.add(":{")) { spaces.clear(); return false; }
        bool first_k = true;
        for (const Json* e = section.first; e; e = e->next) {
            const Json* target = e->find("target");
            const Json* space = target ? target->find("text") : nullptr;
            if (!space || strcmp(space->text, spaces[s])) continue;
            const Json* val = e->find("set") ? e->find("set") : e->find("value");
            if (!first_k && !out.add(",")) { spaces.clear(); return false; }
            first_k = false;
            if (!append_str(out, target->find("key")->text) || !out.add(":") || !append_json(out, *val)) {
                spaces.clear();
                return false;
            }
        }
        if (!out.add("}")) { spaces.clear(); return false; }
    }
    spaces.clear();
    return out.add("}");
}

// ---- Section validators & appliers -----------------------------------------------------------------

bool add_well_formed(const Json& section, Text& wrong) {
    if (section.kind != Json::Kind::object)
        return wrong.set("\"add\" is an object mapping entry names to declarations"), false;
    bool has_runtime = false;
    for (const Json* e = section.first; e; e = e->next) {
        if (!e->name || !e->name[0] || e->kind != Json::Kind::object)
            return wrong.set("\"add\": each entry is a named object with \"kind\""), false;
        const Json* kind = e->find("kind");
        if (!non_empty_text(kind))
            return join(wrong, "\"add\": ", e->name, " needs a \"kind\" text field"), false;
        if (!is_known_add_kind(kind->text))
            return join(wrong, "\"add\": ", e->name, " has an unknown kind: ", kind->text), false;

        // Per-build family gating by target/kind
        if (is_map_add_kind(kind->text) && !domain_ok(ManifestDomain::maps, kind->text, wrong)) return false;
        if ((!strcmp(kind->text, "map") || !strcmp(kind->text, "stage") || !strcmp(kind->text, "cave")) &&
            !domain_ok(ManifestDomain::new_maps, kind->text, wrong)) return false;
        if (is_content_add_kind(kind->text) && !domain_ok(ManifestDomain::content, kind->text, wrong)) return false;
        if (!strcmp(kind->text, "shaders") && !domain_ok(ManifestDomain::shaders, "shaders", wrong)) return false;

        if (is_runtime_add_kind(kind->text)) has_runtime = true;
    }

    // Validate each translated domain sub-payload using its backend validator.
    auto check_buf = [&](ManifestDomain domain, const JsonBuf& buf, bool has_any) -> bool {
        if (!has_any) return true;
        return run_domain_json(nullptr, domain, buf, wrong, false) == TSUCHI_OK;
    };

    JsonBuf buf;
    bool any = false;
    if (!build_maps_from_add(section, buf, any, wrong) || !check_buf(ManifestDomain::maps, buf, any)) { buf.clear(); return false; }
    buf.clear();
    if (!build_keyed_kind(section, "map", buf, any) || !check_buf(ManifestDomain::new_maps, buf, any)) { buf.clear(); return false; }
    buf.clear();
    if (!build_keyed_kind(section, "stage", buf, any) || !check_buf(ManifestDomain::new_stages, buf, any)) { buf.clear(); return false; }
    buf.clear();
    if (!build_keyed_kind(section, "cave", buf, any) || !check_buf(ManifestDomain::new_caves, buf, any)) { buf.clear(); return false; }
    buf.clear();
    if (!build_content_from_add(section, buf, any, wrong) || !check_buf(ManifestDomain::content, buf, any)) { buf.clear(); return false; }
    buf.clear();
    if (!build_tables_from_add(section, buf, any, wrong) || !check_buf(ManifestDomain::tables, buf, any)) { buf.clear(); return false; }
    buf.clear();

    // Shaders entries
    for (const Json* e = section.first; e; e = e->next) {
        const Json* kind = e->find("kind");
        if (!non_empty_text(kind) || strcmp(kind->text, "shaders")) continue;
        const Json* file = e->find("file");
        JsonBuf sbuf;
        const bool ok = file ? append_json(sbuf, *file) : append_object_without(sbuf, *e, "kind");
        if (!ok || !check_buf(ManifestDomain::shaders, sbuf, true)) { sbuf.clear(); return false; }
        sbuf.clear();
    }

    if (has_runtime) {
        // Basic check on runtime actor/component adds
        for (const Json* e = section.first; e; e = e->next) {
            const Json* kind = e->find("kind");
            if (!non_empty_text(kind) || !is_runtime_add_kind(kind->text)) continue;
            if (!non_empty_text(e->find("class")))
                return join(wrong, "\"add\": ", e->name, " needs \"class\""), false;
            if (const Json* set = e->find("set")) {
                if (set->kind != Json::Kind::object)
                    return join(wrong, "\"add\": ", e->name, ": \"set\" must be an object"), false;
                for (const Json* f = set->first; f; f = f->next)
                    if (!change_value_well_formed(*f, 0))
                        return join(wrong, "\"add\": ", e->name, ": invalid value in \"set\""), false;
            }
        }
    }
    return true;
}

bool change_well_formed(const Json& section, Text& wrong) {
    if (section.kind != Json::Kind::list)
        return wrong.set("\"change\" is a list of change objects, each with a \"target\""), false;
    for (const Json* e = section.first; e; e = e->next) {
        if (e->kind != Json::Kind::object)
            return wrong.set("\"change\": each entry must be an object"), false;
        for (const Json* f = e->first; f; f = f->next) {
            if (strcmp(f->name, "target") && strcmp(f->name, "set") && strcmp(f->name, "remove") &&
                strcmp(f->name, "attach") && strcmp(f->name, "file") && strcmp(f->name, "value"))
                return join(wrong, "\"change\": unknown key ", f->name), false;
        }
        const Json* target = e->find("target");
        if (!target || target->kind != Json::Kind::object || !target->count)
            return wrong.set("\"change\": each entry needs a non-empty \"target\" object"), false;
        if (const Json* rm = e->find("remove")) {
            if (rm->kind != Json::Kind::boolean)
                return wrong.set("\"change\": \"remove\" must be true or false"), false;
        }
        if (const Json* set = e->find("set"); set && !target->find("text")) {
            if (set->kind != Json::Kind::object || !set->count)
                return wrong.set("\"change\": \"set\" must be a non-empty object"), false;
        }
        if (target->find("schedule")) {
            const Json* sched = target->find("schedule");
            if (!non_empty_text(sched) || strcmp(sched->text, "academy"))
                return wrong.set("\"change\": \"target.schedule\" must be \"academy\""), false;
            if (!domain_ok(ManifestDomain::academy, "academy_schedule", wrong)) return false;
            const Json* file = e->find("file");
            if (!non_empty_text(file))
                return wrong.set("\"change\": academy schedule entry needs \"file\""), false;
            JsonBuf abuf;
            const bool ok = append_json(abuf, *file) && run_domain_json(nullptr, ManifestDomain::academy, abuf, wrong, false) == TSUCHI_OK;
            abuf.clear();
            if (!ok) return false;
        } else if (target->find("table") || target->find("text")) {
            // Validated below via build_tables_from_change / build_text_from_change
        } else if (target->find("placements") || target->find("map")) {
            if (!domain_ok(ManifestDomain::maps, "maps", wrong)) return false;
        } else if (target->find("added") || target->find("class")) {
            if (const Json* set = e->find("set")) {
                if (set->kind != Json::Kind::object)
                    return wrong.set("\"change\": \"set\" must be an object"), false;
                for (const Json* f = set->first; f; f = f->next)
                    if (!change_value_well_formed(*f, 0))
                        return wrong.set("\"change\": invalid value in \"set\""), false;
            }
        } else {
            return wrong.set("\"change\": unknown \"target\" shape"), false;
        }
    }

    auto check_buf = [&](ManifestDomain domain, const JsonBuf& buf, bool has_any) -> bool {
        if (!has_any) return true;
        return run_domain_json(nullptr, domain, buf, wrong, false) == TSUCHI_OK;
    };
    JsonBuf buf;
    bool any = false;
    if (!build_maps_from_change(section, buf, any, wrong) || !check_buf(ManifestDomain::maps, buf, any)) { buf.clear(); return false; }
    buf.clear();
    if (!build_tables_from_change(section, buf, any, wrong) || !check_buf(ManifestDomain::tables, buf, any)) { buf.clear(); return false; }
    buf.clear();
    if (!build_text_from_change(section, buf, any, wrong) || !check_buf(ManifestDomain::text, buf, any)) { buf.clear(); return false; }
    buf.clear();
    return true;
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

TSUCHI_Result add_begin_early(TSUCHI_Mod* mod, const Json& section, Text& problem) {
    const Json* parent = enclosing_tree_for(mod, "add", section);
    const Json* paired_change = parent ? parent->find("change") : nullptr;
    JsonBuf buf;
    bool any = false;
    if (!build_maps_combined(&section, paired_change, buf, any, problem)) { buf.clear(); return TSUCHI_INVALID; }
    if (!any) { buf.clear(); return TSUCHI_OK; }
    const TSUCHI_Result r = run_domain_json(mod, ManifestDomain::maps, buf, problem, true);
    buf.clear();
    return r;
}

TSUCHI_Result change_begin_early(TSUCHI_Mod* mod, const Json& section, Text& problem) {
    const Json* parent = enclosing_tree_for(mod, "change", section);
    // If the enclosing manifest or content.add tree also had "add", add_begin_early already
    // merged both into one combined maps pass per (map, mode).
    if (parent && parent->find("add")) return TSUCHI_OK;
    JsonBuf buf;
    bool any = false;
    if (!build_maps_combined(nullptr, &section, buf, any, problem)) { buf.clear(); return TSUCHI_INVALID; }
    if (!any) { buf.clear(); return TSUCHI_OK; }
    const TSUCHI_Result r = run_domain_json(mod, ManifestDomain::maps, buf, problem, true);
    buf.clear();
    return r;
}

TSUCHI_Result add_begin_late(TSUCHI_Mod* mod, const Json& section, Text& problem) {
    auto apply_buf = [&](ManifestDomain domain, const JsonBuf& buf, bool has_any) -> TSUCHI_Result {
        if (!has_any) return TSUCHI_OK;
        return run_domain_json(mod, domain, buf, problem, true);
    };

    // 1. new_maps FIRST so <mod>:<map> area numbers are ready for table_row/table changes.
    JsonBuf buf;
    bool any = false;
    TSUCHI_Result r = TSUCHI_OK;

    if (!build_keyed_kind(section, "map", buf, any)) { buf.clear(); return TSUCHI_NO_MEMORY; }
    r = apply_buf(ManifestDomain::new_maps, buf, any);
    buf.clear();
    if (r != TSUCHI_OK) return r;

    // 2. new_stages & new_caves
    if (!build_keyed_kind(section, "stage", buf, any)) { buf.clear(); return TSUCHI_NO_MEMORY; }
    r = apply_buf(ManifestDomain::new_stages, buf, any);
    buf.clear();
    if (r != TSUCHI_OK) return r;

    if (!build_keyed_kind(section, "cave", buf, any)) { buf.clear(); return TSUCHI_NO_MEMORY; }
    r = apply_buf(ManifestDomain::new_caves, buf, any);
    buf.clear();
    if (r != TSUCHI_OK) return r;

    // 3. content (treasure_series, treasure, creature, pikmin, squad, sound_bank)
    if (!build_content_from_add(section, buf, any, problem)) { buf.clear(); return TSUCHI_INVALID; }
    r = apply_buf(ManifestDomain::content, buf, any);
    buf.clear();
    if (r != TSUCHI_OK) return r;

    // 4. shaders
    for (const Json* e = section.first; e; e = e->next) {
        const Json* kind = e->find("kind");
        if (!non_empty_text(kind) || strcmp(kind->text, "shaders")) continue;
        const Json* file = e->find("file");
        JsonBuf sbuf;
        if (!(file ? append_json(sbuf, *file) : append_object_without(sbuf, *e, "kind"))) { sbuf.clear(); return TSUCHI_NO_MEMORY; }
        r = apply_buf(ManifestDomain::shaders, sbuf, true);
        sbuf.clear();
        if (r != TSUCHI_OK) return r;
    }

    // 5. table_row
    if (!build_tables_from_add(section, buf, any, problem)) { buf.clear(); return TSUCHI_INVALID; }
    r = apply_buf(ManifestDomain::tables, buf, any);
    buf.clear();
    if (r != TSUCHI_OK) return r;

    // 6. runtime actors/components via changes.apply
    bool has_runtime = false;
    for (const Json* e = section.first; e; e = e->next) {
        const Json* k = e->find("kind");
        if (non_empty_text(k) && is_runtime_add_kind(k->text)) { has_runtime = true; break; }
    }
    if (has_runtime) {
        JsonBuf rbuf;
        if (!rbuf.add("{\"add\":{")) { rbuf.clear(); return TSUCHI_NO_MEMORY; }
        bool first = true;
        for (const Json* e = section.first; e; e = e->next) {
            const Json* k = e->find("kind");
            if (!non_empty_text(k) || !is_runtime_add_kind(k->text)) continue;
            if (!first && !rbuf.add(",")) { rbuf.clear(); return TSUCHI_NO_MEMORY; }
            first = false;
            if (!append_str(rbuf, e->name) || !rbuf.add(":") || !append_json(rbuf, *e)) { rbuf.clear(); return TSUCHI_NO_MEMORY; }
        }
        if (!rbuf.add("}}")) { rbuf.clear(); return TSUCHI_NO_MEMORY; }
        TSUCHI_ChangeSet batch{};
        r = host.changes ? host.changes->apply(mod, rbuf.data, false, &batch) : TSUCHI_NOT_READY;
        rbuf.clear();
        if (r != TSUCHI_OK) {
            problem.set("\"add\": runtime actor/component entries failed to apply");
            return r;
        }
    }
    return TSUCHI_OK;
}

TSUCHI_Result change_begin_late(TSUCHI_Mod* mod, const Json& section, Text& problem) {
    JsonBuf buf;
    bool any = false;
    TSUCHI_Result r = TSUCHI_OK;

    // 1. DataTable row changes
    if (!build_tables_from_change(section, buf, any, problem)) { buf.clear(); return TSUCHI_INVALID; }
    if (any) r = run_domain_json(mod, ManifestDomain::tables, buf, problem, true);
    buf.clear();
    if (r != TSUCHI_OK) return r;

    // 2. Text overrides
    if (!build_text_from_change(section, buf, any, problem)) { buf.clear(); return TSUCHI_INVALID; }
    if (any) r = run_domain_json(mod, ManifestDomain::text, buf, problem, true);
    buf.clear();
    if (r != TSUCHI_OK) return r;

    // 3. Academy schedule
    for (const Json* e = section.first; e; e = e->next) {
        const Json* target = e->find("target");
        if (!target || !target->find("schedule")) continue;
        JsonBuf abuf;
        if (!append_json(abuf, *e->find("file"))) { abuf.clear(); return TSUCHI_NO_MEMORY; }
        r = run_domain_json(mod, ManifestDomain::academy, abuf, problem, true);
        abuf.clear();
        if (r != TSUCHI_OK) return r;
    }

    // 4. Runtime added/class targets via changes.apply
    bool has_runtime = false;
    for (const Json* e = section.first; e; e = e->next) {
        const Json* target = e->find("target");
        if (target && (target->find("added") || target->find("class"))) { has_runtime = true; break; }
    }
    if (has_runtime) {
        JsonBuf rbuf;
        if (!rbuf.add("{\"change\":[")) { rbuf.clear(); return TSUCHI_NO_MEMORY; }
        bool first = true;
        for (const Json* e = section.first; e; e = e->next) {
            const Json* target = e->find("target");
            if (!target || (!target->find("added") && !target->find("class"))) continue;
            if (!first && !rbuf.add(",")) { rbuf.clear(); return TSUCHI_NO_MEMORY; }
            first = false;
            if (!append_json(rbuf, *e)) { rbuf.clear(); return TSUCHI_NO_MEMORY; }
        }
        if (!rbuf.add("]}")) { rbuf.clear(); return TSUCHI_NO_MEMORY; }
        TSUCHI_ChangeSet batch{};
        r = host.changes ? host.changes->apply(mod, rbuf.data, false, &batch) : TSUCHI_NOT_READY;
        rbuf.clear();
        if (r != TSUCHI_OK) {
            problem.set("\"change\": runtime entries failed to apply");
            return r;
        }
    }
    return TSUCHI_OK;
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
