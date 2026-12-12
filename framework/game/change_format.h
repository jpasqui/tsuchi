// Shared entry checks for manifests and live changes. Only manifests can name a schedule
// or scope a placement list to a map. The game backends check their own property values.
#pragma once

#include <string.h>

#include "change_values.h"
#include "json.h"
#include "map_tools.h"

namespace tsuchi::change_format {

using maps::join;

inline bool whole_text(const Json& v) { return v.kind == Json::Kind::text && v.bytes > 0 && strlen(v.text) == v.bytes; }

inline bool parse_u64_decimal(const char* text, size_t bytes, uint64_t& out) {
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

enum class TargetKind : uint8_t {
    invalid,
    schedule,
    level_actor, // map, optional level, actor, optional component, optional mode
    world_map,   // map, optional level, optional mode (for adding an actor)
    class_rule,  // class, optional component
    added,       // added, optional component
    placement,   // placements, row
    table_row,   // table, row
    text_entry,  // text, key
};

inline TargetKind classify_target(const Json& obj, bool allow_world_only, Text& why, bool manifest = false) {
    if (obj.kind != Json::Kind::object || !obj.count) {
        why.set("target must be a nonempty object");
        return TargetKind::invalid;
    }
    if (manifest && obj.find("schedule")) {
        const Json& schedule = *obj.find("schedule");
        if (obj.count == 1 && whole_text(schedule) && !strcmp(schedule.text, "academy")) return TargetKind::schedule;
        why.set("schedule target must name the academy");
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

    if (manifest && placements) {
        if (!map || !whole_text(*map)) {
            why.set("a placement in a manifest needs a map");
            return TargetKind::invalid;
        }
    } else if (map) {
        if (!whole_text(*map) || cls || added || placements || row || table || text || key) {
            why.set("map target has invalid or conflicting keys");
            return TargetKind::invalid;
        }
        if (level && level->kind != Json::Kind::null && !whole_text(*level)) {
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
        // The map backend includes the placement path and operation in its row diagnostic.
        if (!whole_text(*placements) || !row || !whole_text(*row) || (!manifest && !parse_u64_decimal(row->text, row->bytes, parsed)) ||
            level || actor || component || (!manifest && mode) || cls || added || table || text || key) {
            why.set("placement target needs a placements path and \"row\" as decimal text");
            return TargetKind::invalid;
        }
        return TargetKind::placement;
    }
    if (table) {
        if (!whole_text(*table) || (!manifest && table->text[0] != '/') || !row || !whole_text(*row) ||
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

inline bool validate_attach(const Json& attach, Text& why) {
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

inline bool validate_set_object(const Json& set, Text& why) {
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

// Manifests put row beside "to". Existing live editors put it inside "to".
inline const char* added_row_name(const Json& entry) {
    const Json* to = entry.find("to");
    const Json* row = entry.find("row");
    if (!row && to) row = to->find("row");
    return row ? row->text : entry.name;
}

inline bool check_row(const Json& entry, Text& why) {
    const Json* to = entry.find("to");
    const Json* table = to ? to->find("table") : nullptr;
    const Json* nested = to ? to->find("row") : nullptr;
    const Json* row = entry.find("row");
    if (!table || !whole_text(*table) || table->text[0] != '/' || to->count != (nested ? 2u : 1u)) {
        why.set("table_row needs a table path in to");
        return false;
    }
    if ((row && !whole_text(*row)) || (nested && !whole_text(*nested)) || (row && nested)) {
        why.set("give the row name once, as nonempty text");
        return false;
    }
    return true;
}

inline const Json* text_value(const Json& entry) {
    if (const Json* value = entry.find("value")) return value;
    const Json* set = entry.find("set");
    return set && set->kind == Json::Kind::object ? set->find("value") : set;
}

inline TargetKind check_change(const Json& entry, bool manifest, Text& why) {
    auto fail = [&](const char* message) { why.set(message); return TargetKind::invalid; };
    if (entry.kind != Json::Kind::object) return fail("each change must be an object");
    const Json* target = entry.find("target");
    if (!target) return fail("change requires a target");
    const TargetKind kind = classify_target(*target, false, why, manifest);
    if (kind == TargetKind::invalid) return kind;

    const Json* set = entry.find("set");
    const Json* remove = entry.find("remove");
    const Json* value = entry.find("value");
    const Json* attach = entry.find("attach");
    const Json* file = entry.find("file");
    for (const Json* f = entry.first; f; f = f->next) {
        if (f != target && f != set && f != remove && f != attach && f != value && f != file) {
            join(why, "\"change\": unknown key ", f->name);
            return TargetKind::invalid;
        }
    }
    if (kind == TargetKind::schedule) {
        if (!file || !whole_text(*file) || entry.count != 2) return fail("academy schedule requires a file");
        return kind;
    }
    if (file) return fail("only a schedule accepts file");
    if (kind == TargetKind::text_entry) {
        const Json* text = text_value(entry);
        if (entry.count != 2 || !text || text->kind != Json::Kind::text || strlen(text->text) != text->bytes ||
            (set && set->kind == Json::Kind::object && set->count != 1))
            return fail("\"text\": a key is named, and its new text is text");
        return kind;
    }
    if (value) return fail("only a text change accepts value");
    if (!set && !attach && !remove) return fail("change requires set, attach or remove");
    if (remove && (remove->kind != Json::Kind::boolean || !remove->boolean)) return fail("remove must be true");
    if (kind == TargetKind::table_row && (!set || remove || attach)) return fail("table change requires set only");
    if (manifest && (kind == TargetKind::level_actor || kind == TargetKind::placement)) {
        if (remove && target->find("component")) return fail("a map change cannot remove an individual component");
        if (attach) return fail("a map change cannot attach a component");
    }
    if (attach && !validate_attach(*attach, why)) return TargetKind::invalid;
    if (set) {
        if (set->kind != Json::Kind::object || !set->count) return fail("set must be a nonempty object");
        if ((!manifest || kind == TargetKind::class_rule || kind == TargetKind::added) && !validate_set_object(*set, why))
            return TargetKind::invalid;
    }
    return kind;
}

} // namespace tsuchi::change_format
