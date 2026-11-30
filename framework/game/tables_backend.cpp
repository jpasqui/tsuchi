// The game side of the tables service: rows read and changed through the same
// paths reflection uses, with a row's memory in place of an object's.

#include <string.h>

#include "game.h"
#include "academy_internal.h"
#include "list.h"
#include "objects.h"
#include "object_retention.h"
#include "reflect.h"
#include "reflection.h"
#include "frame.h"
#include "registry.h"
#include "services.h"
#include "datatable_service.h"
#include "text.h"

namespace tsuchi {
namespace {

namespace t = game::table;

const Kind kChange{"tables.change"};
game::ClassRef table_class{t::name::data_table_class};

// A mod's say on a field: what it wants the field to hold. Several mods can have a say on the same field. The say
// of the mod started last is in force, and when that mod takes its say back the next one's is.
struct Change {
    uint64_t id;
    TSUCHI_Mod* mod;
    uint64_t table; // a handle
    uint64_t row;   // the row's name, as the game keeps it
    Text path;
    bool is_text;
    TSUCHI_Value wanted;
    Text wanted_text;
};
// What a field held before any mod had a say on it.
struct Original {
    uint64_t table, row;
    Text path;
    bool was_text;
    TSUCHI_Value before;
    Text before_text;
};
List<Change> changes;
List<Original> originals;
uint64_t next_change = 1;

// Field names ignore case, so two spellings of a path are one field.
bool same_path(const char* a, const char* b) {
    for (;; ++a, ++b) {
        const char x = *a >= 'A' && *a <= 'Z' ? char(*a + 32) : *a, y = *b >= 'A' && *b <= 'Z' ? char(*b + 32) : *b;
        if (x != y) return false;
        if (!x) return true;
    }
}

// A mod's say on a field, or with no mod given, the say that is in force: that of the mod started last.
Change* find(TSUCHI_Mod* mod, uint64_t table, uint64_t row, const char* path) {
    Change* found = nullptr;
    for (uint32_t i = 0; i < changes.count; ++i) {
        Change& each = changes[i];
        if (each.table != table || each.row != row || !same_path(each.path.get(), path)) continue;
        if (mod ? each.mod == mod : !found || mod_rank(each.mod) > mod_rank(found->mod)) found = &each;
    }
    return found;
}

Original* find_original(uint64_t table, uint64_t row, const char* path) {
    for (uint32_t i = 0; i < originals.count; ++i)
        if (originals[i].table == table && originals[i].row == row && same_path(originals[i].path.get(), path)) return &originals[i];
    return nullptr;
}

// Where a row is and what describes it.
struct Row {
    uint64_t name = 0, type = 0, base = 0;
};
TSUCHI_Result find_row(TSUCHI_Object handle, const char* row, Row& out) {
    const uint64_t table = game::from_handle(handle.id);
    if (!table || !game::is_a(table, table_class)) return TSUCHI_NOT_FOUND;
    game::Name name{};
    const TSUCHI_Result named = game::name_from_utf8(row, name);
    if (named != TSUCHI_OK) return named == TSUCHI_CAPACITY ? TSUCHI_NOT_FOUND : named; // a name the game cannot store names no row
    if (!t::bound(t::fn::find_table_row)) return TSUCHI_NOT_READY;
    memcpy(&out.name, &name, sizeof name);
    out.type = game::read_or<uint64_t>(table + t::data_table::row_struct);
    out.base = out.name ? reinterpret_cast<uint64_t>(t::fn::find_table_row(reinterpret_cast<void*>(table), out.name)) : 0;
    return out.type && game::live(out.type) && out.base ? TSUCHI_OK : TSUCHI_NOT_FOUND;
}

TSUCHI_Result get(TSUCHI_Object table, const char* row, const char* path, TSUCHI_Value* out) {
    Row at;
    const TSUCHI_Result found = find_row(table, row, at);
    return found == TSUCHI_OK ? read_at(at.type, at.base, path, out) : found;
}

TSUCHI_Result get_text(TSUCHI_Object table, const char* row, const char* path, char* buffer, uint64_t capacity, uint64_t* out) {
    Row at;
    const TSUCHI_Result found = find_row(table, row, at);
    return found == TSUCHI_OK ? text_at(at.type, at.base, path, buffer, capacity, out) : found;
}

TSUCHI_Result field_at(TSUCHI_Object table, const char* row, const char* path, uint32_t index, char* buffer, uint64_t capacity, uint64_t* out) {
    Row at;
    const TSUCHI_Result found = find_row(table, row, at);
    return found == TSUCHI_OK ? field_name_at(at.type, at.base, path, index, true, buffer, capacity, out) : found;
}

// ---- Copies the game keeps of rows ------------------------------------------------------------------
// Some of the game's systems copy rows of a table once and read only their copy from then on. A family that knows
// of such a copy says where it is, and each field written into a row, or put back, is written into its copy too.
constexpr uint32_t kMostRowCopies = 4;
TableRowCopy (*row_copies[kMostRowCopies])(uint64_t table, uint64_t row, uint64_t owner) = {};
uint32_t row_copy_count = 0;

void copy_field(uint64_t handle, uint64_t row, const char* path, bool is_text) {
    const uint64_t table = row_copy_count ? game::from_handle(handle) : 0;
    const uint64_t type = table ? game::read_or<uint64_t>(table + t::data_table::row_struct) : 0;
    const auto base = type && t::bound(t::fn::find_table_row) ? reinterpret_cast<uint64_t>(t::fn::find_table_row(reinterpret_cast<void*>(table), row)) : 0;
    if (!base) return;
    for (uint32_t i = 0; i < row_copy_count; ++i) {
        const uint64_t copy = row_copies[i](table, row, 0).base;
        if (!copy || copy == base) continue;
        if (is_text) {
            char text[512];
            uint64_t needed = 0;
            const TSUCHI_Result read = text_at(type, base, path, text, sizeof text, &needed);
            if (read == TSUCHI_OK) {
                write_text_at(type, copy, path, text);
            } else if (read == TSUCHI_CAPACITY) {
                Text whole; // text longer than the room on the stack
                if (whole.reserve(size_t(needed)) && text_at(type, base, path, whole.data, whole.capacity, &needed) == TSUCHI_OK)
                    write_text_at(type, copy, path, whole.data);
                whole.clear();
            }
        } else {
            TSUCHI_Value value{};
            if (read_at(type, base, path, &value) == TSUCHI_OK) write_at(type, copy, path, &value);
        }
    }
}

// Writes into the row what is in force for a field: the say of the mod started last, or with no say left, what
// the field held at first, which is then forgotten. Nothing is written when the table or the row is gone.
void put_in_force(uint64_t handle, uint64_t row, const char* path) {
    const Change* const last = find(nullptr, handle, row, path);
    Original* const original = find_original(handle, row, path);
    const uint64_t table = game::from_handle(handle);
    const uint64_t type = table ? game::read_or<uint64_t>(table + t::data_table::row_struct) : 0;
    const auto base = table && t::bound(t::fn::find_table_row) ? reinterpret_cast<uint64_t>(t::fn::find_table_row(reinterpret_cast<void*>(table), row)) : 0;
    if (type && base) {
        if (last) {
            if (last->is_text) write_text_at(type, base, path, last->wanted_text.get());
            else write_at(type, base, path, &last->wanted);
        } else if (original) {
            if (original->was_text) write_text_at(type, base, path, original->before_text.get());
            else write_at(type, base, path, &original->before);
        }
    }
    if (last || original) copy_field(handle, row, path, last ? last->is_text : original->was_text);
    if (!last && original) {
        original->path.clear(), original->before_text.clear();
        originals.remove(original);
    }
}

// Takes a mod's say out, and puts in force what is in force without it.
void drop(Change* change) {
    const uint64_t table = change->table, row = change->row;
    Text path = change->path; // kept past the change itself, for the look at what is left
    change->path = Text{};
    change->wanted_text.clear();
    changes.remove(change);
    put_in_force(table, row, path.get());
    path.clear();
}

// The mod stopped while it had a say on the field.
void undo(void*, uint64_t id) {
    for (uint32_t i = 0; i < changes.count; ++i) {
        if (changes[i].id != id) continue;
        drop(&changes[i]);
        return;
    }
}

// A compound write prepares desired values, originals, and ownership before publishing any of them.
struct PendingChange {
    Change change{};
    Original original{};
    bool new_change = false, new_original = false;
};
struct PendingChanges {
    List<PendingChange> items;
    ~PendingChanges() {
        for (uint32_t i = 0; i < items.count; ++i) {
            items[i].change.path.clear(), items[i].change.wanted_text.clear();
            items[i].original.path.clear(), items[i].original.before_text.clear();
        }
        items.clear();
    }
};
TSUCHI_Result stage_original(TSUCHI_Object table, const Row& row, const char* path, const game::Place& place, Original& original) {
    original.table = table.id, original.row = row.name;
    game::Value before;
    TSUCHI_Result result = game::read_value(place, before);
    if (result != TSUCHI_OK) return result;
    original.before.kind = uint32_t(before.kind), original.before.count = before.count;
    switch (before.kind) {
    case game::ValueKind::boolean: original.before.as.boolean = before.boolean; break;
    case game::ValueKind::integer: original.before.as.integer = before.integer; break;
    case game::ValueKind::number: original.before.as.number = before.number; break;
    case game::ValueKind::object: original.before.as.object.id = before.object; break;
    default: break;
    }
    if (original.before.kind == TSUCHI_VALUE_STRUCT || original.before.kind == TSUCHI_VALUE_ARRAY) return TSUCHI_UNSUPPORTED;
    if (original.before.kind == TSUCHI_VALUE_TEXT) {
        size_t needed = 0;
        original.was_text = true;
        if (!original.before_text.reserve(original.before.count ? original.before.count : 1)) return TSUCHI_NO_MEMORY;
        result = game::read_text(place, original.before_text.data, original.before_text.capacity, &needed);
    }
    return result == TSUCHI_OK && !original.path.set(path) ? TSUCHI_NO_MEMORY : result;
}
struct ScriptRank {
    TSUCHI_Mod* mod;
    uint64_t table, row;
};
TSUCHI_Result stage_rank(void* context, game::WritePlan& plan, uint32_t index) {
    const ScriptRank& rank = *static_cast<ScriptRank*>(context);
    const Change* last = find(nullptr, rank.table, rank.row, plan.fields[index].path.get());
    if (!last || last->mod == rank.mod || mod_rank(last->mod) <= mod_rank(rank.mod)) return TSUCHI_OK;
    ScriptWrite effective;
    effective.kind = last->is_text ? ScriptWriteKind::text : ScriptWriteKind::value;
    effective.value = last->wanted;
    effective.text.data = last->wanted_text.data;
    return plan.replace_field(index, effective);
}
TSUCHI_Result script_override(TSUCHI_Mod* mod, const ScriptTarget& target, const char* path, const ScriptWrite& value) {
    if (!mod_usable(mod)) return TSUCHI_INVALID;
    Row row;
    TSUCHI_Result result = find_row(target.object, target.row, row);
    if (result != TSUCHI_OK) return result;
    if (value.kind == ScriptWriteKind::value || value.kind == ScriptWriteKind::text) {
        TSUCHI_Value before{};
        result = read_at(row.type, row.base, path, &before);
        // An existing original may describe a field now deliberately cleared to an unreadable name.
        // Fresh originals still require a successful snapshot after native preparation.
        if (result == TSUCHI_OK && (before.kind == TSUCHI_VALUE_STRUCT || before.kind == TSUCHI_VALUE_ARRAY)) return TSUCHI_UNSUPPORTED;
    }
    game::WritePlan plan;
    ScriptRank rank{mod, target.object.id, row.name};
    plan.field_ready = stage_rank, plan.field_context = &rank;
    if ((result = plan.prepare(row.type, row.base, path, value, false)) != TSUCHI_OK) return result;
    PendingChanges pending;
    uint32_t fresh_changes = 0, fresh_originals = 0;
    for (uint32_t i = 0; i < plan.fields.count; ++i) {
        const game::PreparedField& field = plan.fields[i];
        PendingChange each;
        each.change.mod = mod, each.change.table = target.object.id, each.change.row = row.name;
        each.change.is_text = field.wanted->kind == ScriptWriteKind::text;
        each.change.wanted = field.wanted->value;
        if (!each.change.path.set(field.path.get()) || (each.change.is_text && !each.change.wanted_text.set(field.wanted->text.get()))) {
            each.change.path.clear(), each.change.wanted_text.clear();
            return TSUCHI_NO_MEMORY;
        }
        const Change* existing = find(mod, target.object.id, row.name, field.path.get());
        if (existing && !ownership_update_allowed(mod, kChange, existing->id)) {
            each.change.path.clear(), each.change.wanted_text.clear();
            return TSUCHI_BUSY;
        }
        each.new_change = !existing;
        each.change.id = existing ? existing->id : next_change + fresh_changes++;
        each.new_original = !find_original(target.object.id, row.name, field.path.get());
        if (each.new_original) {
            result = stage_original(target.object, row, field.path.get(), field.destination, each.original);
            if (result != TSUCHI_OK) {
                each.change.path.clear(), each.change.wanted_text.clear();
                each.original.path.clear(), each.original.before_text.clear();
                return result;
            }
            ++fresh_originals;
        }
        if (!pending.items.add(each)) {
            each.change.path.clear(), each.change.wanted_text.clear();
            each.original.path.clear(), each.original.before_text.clear();
            return TSUCHI_NO_MEMORY;
        }
    }
    if (fresh_changes > UINT32_MAX - changes.count || fresh_originals > UINT32_MAX - originals.count) return TSUCHI_CAPACITY;
    if (!changes.reserve(changes.count + fresh_changes) || !originals.reserve(originals.count + fresh_originals)) return TSUCHI_NO_MEMORY;
    if ((result = reserve_owned(mod, fresh_changes)) != TSUCHI_OK) return result;
    if ((result = academy_before_table_change(game::from_handle(target.object.id))) != TSUCHI_OK) return result;
    // Capacity is reserved and no native or script callback runs while records are installed.
    for (uint32_t i = 0; i < pending.items.count; ++i) {
        PendingChange& each = pending.items[i];
        if (each.new_original) { originals.add(each.original); each.original = Original{}; }
        Change* previous = find(mod, target.object.id, row.name, each.change.path.get());
        if (previous) {
            each.change.path.clear();
            each.change.path = previous->path; // retain the established spelling
            previous->wanted_text.clear();
            *previous = each.change;
        } else {
            changes.add(each.change);
            own(mod, kChange, each.change.id, undo, nullptr);
        }
        each.change = Change{};
    }
    next_change += fresh_changes;
    plan.commit();
    for (uint32_t i = 0; i < plan.fields.count; ++i)
        copy_field(target.object.id, row.name, plan.fields[i].path.get(), plan.fields[i].wanted->kind == ScriptWriteKind::text);
    return TSUCHI_OK;
}
TSUCHI_Result set(TSUCHI_Mod* mod, TSUCHI_Object table, const char* row, const char* path, const TSUCHI_Value* value) {
    ScriptWrite wanted;
    wanted.value = *value;
    return script_override(mod, {table, {}, row}, path, wanted);
}
TSUCHI_Result set_text(TSUCHI_Mod* mod, TSUCHI_Object table, const char* row, const char* path, const char* text) {
    if (!text) return TSUCHI_INVALID;
    // An enum's field takes one of its members by name, as a map's entries do, and holds the member's number.
    Row found;
    game::Place place{};
    TSUCHI_Value member{};
    member.kind = TSUCHI_VALUE_INTEGER;
    if (find_row(table, row, found) == TSUCHI_OK && game::find_place(found.type, found.base, path, place) == TSUCHI_OK &&
        game::enum_number(place, text, member.as.integer) == TSUCHI_OK)
        return set(mod, table, row, path, &member);
    ScriptWrite wanted;
    wanted.kind = ScriptWriteKind::text;
    wanted.text.data = const_cast<char*>(text); // borrowed for this synchronous preparation
    return script_override(mod, {table, {}, row}, path, wanted);
}

TSUCHI_Result restore(TSUCHI_Mod* mod, TSUCHI_Object table, const char* row, const char* path) {
    game::Name name{};
    uint64_t packed = 0;
    if (game::name_from_utf8(row, name) != TSUCHI_OK) return TSUCHI_NOT_FOUND;
    memcpy(&packed, &name, sizeof name);
    Change* mine = find(mod, table.id, packed, path);
    if (!mine) { // a field has a change, a length or a map's entries, never two: an array and a map are not changed whole
        const TSUCHI_Result length = table_restore_length(mod, table, row, path);
        return length == TSUCHI_NOT_FOUND ? table_restore_map(mod, table, row, path) : length;
    }
    disown(mod, kChange, mine->id);
    drop(mine);
    return TSUCHI_OK;
}

// True for a table that keeps its rows the plain way: its own functions for
// adding and removing rows are the engine's.
bool plain_table(uint64_t table) {
    namespace f = t::data_table_table;
    const uint64_t functions = game::read_or<uint64_t>(table);
    const auto is = [&](uint64_t slot, auto* function) {
        return function && game::read_or<uint64_t>(functions + slot) == reinterpret_cast<uint64_t>(function);
    };
    return functions && is(f::add_row, t::fn::add_table_row) && is(f::remove_row, t::fn::remove_table_row) &&
           is(f::add_row_internal, t::fn::add_table_row_internal);
}

TSUCHI_Result add_row(TSUCHI_Object handle, const char* row, const char* from) {
    Row source;
    const TSUCHI_Result found = find_row(handle, from, source);
    if (found != TSUCHI_OK) return found;
    const uint64_t table = game::from_handle(handle.id);
    game::Name name{};
    uint64_t packed = 0;
    const TSUCHI_Result named = game::name_from_utf8(row, name);
    if (named != TSUCHI_OK) return named == TSUCHI_CAPACITY ? TSUCHI_INVALID : named;
    memcpy(&packed, &name, sizeof name);
    if (!packed || t::fn::find_table_row(reinterpret_cast<void*>(table), packed)) return TSUCHI_INVALID;
    if (!plain_table(table)) return TSUCHI_UNSUPPORTED;
    const TSUCHI_Result guarded = academy_before_table_change(table);
    if (guarded != TSUCHI_OK) return guarded;
    t::fn::add_table_row(reinterpret_cast<void*>(table), packed, reinterpret_cast<void*>(source.base));
    const auto made = reinterpret_cast<uint64_t>(t::fn::find_table_row(reinterpret_cast<void*>(table), packed));
    return made && made != source.base ? TSUCHI_OK : TSUCHI_NOT_READY;
}

const datatable::Backend service{get, get_text, field_at, set, set_text, restore, add_row, table_resize};

// ---- How long an array in a row is -------------------------------------------------------------------
//
// A mod's say on the length of an array, which is a hold like a change to a field: the say of the mod started
// last is in force, and with none left the row has the array it had at first. That array is set aside whole
// while any say stands, so nothing of it is lost. Meanwhile the row has an array of the framework's making, in
// the engine's memory: copies of the first array's elements up to the length in force, new elements past them,
// and on top the says mods have on single elements.

const Kind kLength{"tables.length"};
struct Length {
    uint64_t id;
    TSUCHI_Mod* mod;
    uint64_t table, row; // as in a change
    Text path;
    uint32_t count;
};
// The array a row had before any mod had a say on its length.
struct Aside {
    uint64_t table, row;
    Text path;
    game::ArrayMemory first;
    game::Place place;
};
List<Length> lengths;
List<Aside> asides;
uint64_t next_length = 1;

Length* find_length(TSUCHI_Mod* mod, uint64_t table, uint64_t row, const char* path) {
    Length* found = nullptr;
    for (uint32_t i = 0; i < lengths.count; ++i) {
        Length& each = lengths[i];
        if (each.table != table || each.row != row || !same_path(each.path.get(), path)) continue;
        if (mod ? each.mod == mod : !found || mod_rank(each.mod) > mod_rank(found->mod)) found = &each;
    }
    return found;
}

Aside* find_aside(uint64_t table, uint64_t row, const char* path) {
    for (uint32_t i = 0; i < asides.count; ++i)
        if (asides[i].table == table && asides[i].row == row && same_path(asides[i].path.get(), path)) return &asides[i];
    return nullptr;
}

// True for the path of something in the array at `array`: one of its elements, or a part of one.
bool inside(const char* array, const char* path) {
    for (; *array; ++array, ++path) {
        const char x = *array >= 'A' && *array <= 'Z' ? char(*array + 32) : *array, y = *path >= 'A' && *path <= 'Z' ? char(*path + 32) : *path;
        if (x != y) return false;
    }
    return *path == '[';
}

// Stage element values through a detached array view. No header or live element is changed here.
TSUCHI_Result prepare_says(game::WritePlan& plan, uint64_t handle, uint64_t row, const char* array,
                          uint64_t type, uint64_t base, const game::Place& place, const game::ArrayMemory& view, bool original) {
    const uint32_t count = original ? originals.count : changes.count;
    for (uint32_t i = 0; i < count; ++i) {
        const char* path;
        ScriptWrite wanted;
        if (original) {
            const Original& first = originals[i];
            if (first.table != handle || first.row != row || !inside(array, first.path.get())) continue;
            path = first.path.get();
            wanted.kind = first.was_text ? ScriptWriteKind::text : ScriptWriteKind::value;
            wanted.value = first.before;
            wanted.text.data = first.before_text.data;
        } else {
            const Change& say = changes[i];
            if (say.table != handle || say.row != row || !inside(array, say.path.get()) || find(nullptr, handle, row, say.path.get()) != &say) continue;
            path = say.path.get();
            wanted.kind = say.is_text ? ScriptWriteKind::text : ScriptWriteKind::value;
            wanted.value = say.wanted;
            wanted.text.data = say.wanted_text.data;
        }
        game::Place member;
        TSUCHI_Result result = game::find_place_view(type, base, path, place.address, &view, member, &plan);
        if (result == TSUCHI_NOT_FOUND) continue; // an override past the active length stays recorded
        if (result != TSUCHI_OK) return result;
        // An object reached through an array reference keeps its own values, independently of array storage.
        if (original && (member.address < view.data || member.address >= view.data + uint64_t(view.count) * uint64_t(game::read_or<int32_t>(game::read_or<uint64_t>(place.property + t::property::inner) + t::property::element_bytes)))) continue;
        result = plan.prepare_field(member, path, wanted);
        if (result != TSUCHI_OK) return result;
    }
    return TSUCHI_OK;
}

// Each retained native row owns its own array. Stashed arrays are never shared
// with the table or another copy. A tainted entry is a weak conflict guard.
struct ArrayCopy {
    uint64_t table = 0, row = 0, owner = 0, type = 0;
    uint32_t provider = 0;
    Text path;
    game::Place place{};
    game::ArrayMemory first{}, shown{};
    bool tainted = false, finished = false;
};
List<ArrayCopy> array_copies;
constexpr uint32_t kMostArrayCopies = 4096;
bool equal_array(const game::ArrayMemory& a, const game::ArrayMemory& b) {
    return a.data == b.data && a.count == b.count && a.max == b.max;
}
int32_t copy_index(uint64_t table, uint64_t row, const char* path, uint32_t provider, uint64_t owner) {
    for (uint32_t i = 0; i < array_copies.count; ++i) {
        const auto& copy = array_copies[i];
        if (copy.table == table && copy.row == row && copy.provider == provider && copy.owner == owner && same_path(copy.path.get(), path)) return int32_t(i);
    }
    return -1;
}
void unpin_copy(const ArrayCopy& copy) { release_game_object(copy.owner); release_game_object(copy.table); }
struct CopyUpdate {
    uint32_t index = UINT32_MAX;
    ArrayCopy made;
    game::Place place{};
    game::ArrayMemory before{}, after{};
    bool fresh = false, copied_first = false, allocated_after = false, abandon = false, native_first = false;
};
struct CopyPlan {
    List<CopyUpdate> updates;
    game::WritePlan normalize, effective;
    bool committed = false;
    ~CopyPlan() {
        for (uint32_t i = 0; i < updates.count; ++i) {
            auto& update = updates[i];
            if (!committed) {
                if (update.allocated_after) game::free_array(update.place, update.after);
                if (update.copied_first) game::free_array(update.place, update.made.first);
                if (update.fresh) unpin_copy(update.made);
            }
            update.made.path.clear();
        }
        updates.clear();
    }
    TSUCHI_Result stage(uint64_t handle, uint64_t row, const char* path, uint64_t type,
                        uint64_t source_address,
                        const game::ArrayMemory& source_first, const game::ArrayMemory& source_now,
                        bool first, const Length* last, bool allow_displaced = false) {
        const uint64_t table = game::from_handle(handle);
        uint32_t fresh = 0;
        for (uint32_t i = 0; i < array_copies.count; ++i) {
            const auto& copy = array_copies[i];
            if (copy.table != handle || copy.row != row || !same_path(copy.path.get(), path)) continue;
            CopyUpdate update{}; update.index = i;
            if (!updates.add(update)) return TSUCHI_NO_MEMORY;
        }
        if (last) for (uint32_t i = 0; i < row_copy_count; ++i) {
            const auto copy = row_copies[i](table, row, 0);
            if (!copy.base) continue;
            if (!copy.owner || !game::from_handle(copy.owner)) return TSUCHI_NOT_READY;
            if (copy_index(handle, row, path, i, copy.owner) >= 0) continue;
            if (array_copies.count + ++fresh > kMostArrayCopies) return TSUCHI_CAPACITY;
            CopyUpdate update{}; update.fresh = true;
            update.made.table = handle; update.made.row = row; update.made.owner = copy.owner; update.made.provider = i;
            update.made.type = type;
            if (!update.made.path.set(path)) return TSUCHI_NO_MEMORY;
            if (!retain_game_object(handle)) { update.made.path.clear(); return TSUCHI_NO_MEMORY; }
            if (!retain_game_object(copy.owner)) { release_game_object(handle); update.made.path.clear(); return TSUCHI_NO_MEMORY; }
            if (!updates.add(update)) { unpin_copy(update.made); update.made.path.clear(); return TSUCHI_NO_MEMORY; }
        }
        if (!array_copies.reserve(array_copies.count + fresh)) return TSUCHI_NO_MEMORY;
        for (uint32_t i = 0; i < updates.count; ++i) {
            auto& update = updates[i];
            const auto& copy = update.fresh ? update.made : array_copies[update.index];
            if (copy.tainted) { if (last && !allow_displaced) return TSUCHI_BUSY; update.abandon = true; continue; }
            const auto current = game::from_handle(copy.owner) ? row_copies[copy.provider](table, row, copy.owner) : TableRowCopy{};
            TSUCHI_Result result = current.base && current.owner == copy.owner ? game::find_place(type, current.base, path, update.place) : TSUCHI_NOT_FOUND;
            if (result == TSUCHI_OK) result = game::array_of(update.place, update.before);
            if (result != TSUCHI_OK || (!update.fresh && !equal_array(update.before, copy.shown))) {
                if (update.fresh) return result;
                if (last && !allow_displaced) return TSUCHI_BUSY;
                update.abandon = true; continue;
            }
            if (!game::writable(update.place.address, t::array::size)) return TSUCHI_NOT_READY;
            if (update.place.address == source_address) return TSUCHI_BUSY;
            // A shallow alias cannot be freed independently. Refuse before any publication.
            if (update.before.data && (update.before.data == source_first.data || update.before.data == source_now.data)) return TSUCHI_BUSY;
            for (uint32_t j = 0; j < i; ++j)
                if (!updates[j].abandon && (update.place.address == updates[j].place.address ||
                    (update.before.data && update.before.data == updates[j].before.data))) return TSUCHI_BUSY;
            game::ArrayMemory baseline = copy.first;
            if (update.fresh) {
                update.native_first = first;
                if (first) baseline = update.before;
                else {
                    result = game::copy_array(update.place, source_first, uint32_t(source_first.count), baseline);
                    if (result != TSUCHI_OK) return result;
                    update.copied_first = true;
                }
                update.made.first = baseline;
                update.made.place = update.place;
                result = prepare_says(normalize, handle, row, path, type, current.base, update.place, baseline, true);
                if (result != TSUCHI_OK) return result;
            }
            update.after = baseline;
            if (last) {
                result = game::copy_array(update.place, baseline, last->count, update.after);
                if (result != TSUCHI_OK) return result;
                update.allocated_after = true;
            }
            result = prepare_says(effective, handle, row, path, type, current.base, update.place, update.after, false);
            if (result != TSUCHI_OK) return result;
        }
        return TSUCHI_OK;
    }
    void commit(bool active) {
        normalize.commit(); effective.commit();
        for (uint32_t i = 0; i < updates.count; ++i) {
            auto& update = updates[i];
            if (update.abandon) {
                auto& copy = array_copies[update.index];
                if (!copy.tainted) {
                    // Another writer may own either old allocation now. Never
                    // free uncertain shown storage or overwrite its header.
                    if (copy.first.data != update.before.data) game::free_array(copy.place, copy.first);
                    unpin_copy(copy); copy.first = {}; copy.shown = {}; copy.tainted = true;
                }
                continue;
            }
            game::put_array(update.place, update.after);
            if (!update.native_first) game::free_array(update.place, update.before);
            if (update.fresh) {
                update.made.place = update.place; update.made.shown = update.after;
                array_copies.add(update.made); update.made = {};
            } else {
                auto& copy = array_copies[update.index];
                copy.place = update.place; copy.shown = update.after;
                if (!active) { unpin_copy(copy); copy.finished = true; }
            }
        }
        for (uint32_t i = array_copies.count; i--;) if (array_copies[i].finished) {
            array_copies[i].path.clear(); array_copies.remove(&array_copies[i]);
        }
        committed = true;
    }
};

// A row removed by the game cannot receive a table header. Restore surviving
// native copies independently, then release their roots. Foreign headers remain.
void end_missing_copies(uint64_t handle, uint64_t row, const char* path) {
    const uint64_t table = game::from_handle(handle);
    for (uint32_t i = array_copies.count; i--;) {
        auto& copy = array_copies[i];
        if (copy.table != handle || copy.row != row || !same_path(copy.path.get(), path) || copy.tainted) continue;
        const auto current = game::from_handle(copy.owner) ? row_copies[copy.provider](table, row, copy.owner) : TableRowCopy{};
        game::Place place{}; game::ArrayMemory now{};
        const bool found = current.base && current.owner == copy.owner && game::live(copy.type) &&
            game::find_place(copy.type, current.base, path, place) == TSUCHI_OK && game::array_of(place, now) == TSUCHI_OK;
        if (found && equal_array(now, copy.shown) && game::put_array(place, copy.first) == TSUCHI_OK) {
            game::free_array(place, now); unpin_copy(copy); copy.path.clear(); array_copies.remove(&copy);
        } else {
            if (copy.first.data != now.data) game::free_array(copy.place, copy.first);
            unpin_copy(copy); copy.first = {}; copy.shown = {}; copy.tainted = true;
        }
    }
}

// The array a row holds now at an aside's path. False when the table, the row or the field is gone.
bool array_in_row(const Aside& aside, uint64_t& type, game::Place& place, game::ArrayMemory& now) {
    const uint64_t table = game::from_handle(aside.table);
    type = table ? game::read_or<uint64_t>(table + t::data_table::row_struct) : 0;
    const auto base = type && t::bound(t::fn::find_table_row) ? reinterpret_cast<uint64_t>(t::fn::find_table_row(reinterpret_cast<void*>(table), aside.row)) : 0;
    return base && game::find_place(type, base, aside.path.get(), place) == TSUCHI_OK && game::array_of(place, now) == TSUCHI_OK;
}

// A stop that could not put in force what is left, for want of memory most likely, leaves its aside for a later
// frame to try again. Nothing else leaves an array at another length than the one in force.
bool lengths_unsettled = false;

TSUCHI_Result put_length_in_force(uint64_t, uint64_t, const char*, const Length*, bool);
void refresh_array_copies() {
    for (uint32_t i = array_copies.count; i--;) {
        const auto& copy = array_copies[i];
        if (copy.tainted && (!game::from_handle(copy.table) || !game::from_handle(copy.owner))) {
            array_copies[i].path.clear(); array_copies.remove(&array_copies[i]);
        }
    }
    if (lengths_unsettled) {
        lengths_unsettled = false;
        for (uint32_t i = asides.count; i--;) {
            const auto& aside = asides[i];
            if (const auto* last = find_length(nullptr, aside.table, aside.row, aside.path.get())) {
                uint64_t type; game::Place place; game::ArrayMemory now;
                if (!array_in_row(aside, type, place, now)) {
                    if (game::from_handle(aside.table)) lengths_unsettled = true; // the row may come back
                    continue;
                }
                if (uint32_t(now.count) == last->count) continue; // this one is as it should be
            }
            const TSUCHI_Result result = put_length_in_force(aside.table, aside.row, aside.path.get(), nullptr, true);
            if (result != TSUCHI_OK && result != TSUCHI_NOT_FOUND) lengths_unsettled = true;
        }
    }
    // A copy the game makes after a length was set has that length in an array of the game's own making, which
    // is replaced here. Only a build with such copies has any to look for, and the row is read only once one shows.
    for (uint32_t i = row_copy_count ? asides.count : 0; i--;) {
        const auto& aside = asides[i];
        const uint64_t table = game::from_handle(aside.table);
        bool needed = false;
        for (uint32_t j = 0; table && j < row_copy_count; ++j) {
            const auto copy = row_copies[j](table, aside.row, 0);
            if (copy.base && copy_index(aside.table, aside.row, aside.path.get(), j, copy.owner) < 0) needed = true;
        }
        if (!needed) continue;
        const auto* last = find_length(nullptr, aside.table, aside.row, aside.path.get());
        uint64_t type; game::Place place; game::ArrayMemory now;
        if (!last || !array_in_row(aside, type, place, now) || uint32_t(now.count) != last->count) continue;
        CopyPlan plan;
        if (plan.stage(aside.table, aside.row, aside.path.get(), type, place.address, aside.first, now, false, last, true) == TSUCHI_OK) plan.commit(true);
    }
}

// Replacement storage, originals and element overrides are all ready before publication.
TSUCHI_Result put_length_in_force(uint64_t handle, uint64_t row, const char* path, const Length* omitted = nullptr, bool allow_displaced = false) {
    const Length* last = nullptr;
    for (uint32_t i = 0; i < lengths.count; ++i) {
        const Length& each = lengths[i];
        if (&each == omitted || each.table != handle || each.row != row || !same_path(each.path.get(), path)) continue;
        if (!last || mod_rank(each.mod) > mod_rank(last->mod)) last = &each;
    }
    Aside* aside = find_aside(handle, row, path);
    const uint64_t table = game::from_handle(handle);
    const uint64_t type = table ? game::read_or<uint64_t>(table + t::data_table::row_struct) : 0;
    const auto base = table && t::bound(t::fn::find_table_row) ? reinterpret_cast<uint64_t>(t::fn::find_table_row(reinterpret_cast<void*>(table), row)) : 0;
    game::Place place;
    if (!type || !base || game::find_place(type, base, path, place) != TSUCHI_OK) {
        if (!last && aside) {
            end_missing_copies(handle, row, path);
            game::free_array(aside->place, aside->first);
            aside->path.clear(); asides.remove(aside);
        }
        return TSUCHI_NOT_FOUND;
    }
    if (!last && !aside) return TSUCHI_OK;
    if (!game::writable(place.address, t::array::size)) return TSUCHI_NOT_READY;
    game::ArrayMemory before;
    TSUCHI_Result result = game::array_of(place, before);
    if (result != TSUCHI_OK) return result;
    Aside made{handle, row, {}, before, place};
    const bool first = last && !aside;
    if (first && (!made.path.set(path) || !asides.reserve(asides.count + 1))) {
        made.path.clear(); return TSUCHI_NO_MEMORY;
    }
    game::ArrayMemory after = aside ? aside->first : before;
    const bool copied = last != nullptr;
    if (copied && (result = game::copy_array(place, after, last->count, after)) != TSUCHI_OK) {
        made.path.clear(); return result;
    }
    game::WritePlan normalize, effective;
    if (first) result = prepare_says(normalize, handle, row, path, type, base, place, before, true);
    if (result == TSUCHI_OK) result = prepare_says(effective, handle, row, path, type, base, place, after, false);
    CopyPlan copies;
    if (result == TSUCHI_OK) result = copies.stage(handle, row, path, type, place.address, aside ? aside->first : before, before, first, last, allow_displaced);
    if (result == TSUCHI_OK) result = academy_before_table_change(table);
    if (result != TSUCHI_OK) {
        if (copied) game::free_array(place, after);
        made.path.clear(); return result;
    }
    normalize.commit();
    effective.commit();
    game::put_array(place, after);
    copies.commit(last != nullptr);
    if (first) { asides.add(made); made.path = Text{}; }
    else {
        game::free_array(place, before);
        if (!last) { aside->path.clear(); asides.remove(aside); }
    }
    made.path.clear();
    return TSUCHI_OK;
}

// Takes a mod's say out, and puts in force what is in force without it.
void drop_length(Length* length) {
    const uint64_t table = length->table, row = length->row;
    Text path = length->path;
    length->path = Text{};
    lengths.remove(length);
    const TSUCHI_Result result = put_length_in_force(table, row, path.get(), nullptr, true);
    if (result != TSUCHI_OK && result != TSUCHI_NOT_FOUND) lengths_unsettled = true;
    path.clear();
}

// The mod stopped while it had a say on the array's length.
void undo_length(void*, uint64_t id) {
    for (uint32_t i = 0; i < lengths.count; ++i) {
        if (lengths[i].id != id) continue;
        drop_length(&lengths[i]);
        return;
    }
}

// ---- What a map in a row holds -----------------------------------------------------------------------
//
// A mod's say on a map's entries, which is a hold like a length: the say of the mod started last is in force,
// and with none left the row has the map it had at first. That map is set aside whole, header and all, while
// any say stands. The engine's containers can be moved byte for byte, so the map in force is built in a header
// of the framework's own by the engine's own function for adding a pair, and then copied into the row. Keys
// and values are of kinds that own nothing, so a map of the framework's making is freed with its three blocks.

const Kind kMap{"tables.map"};
constexpr uint32_t kMapHeaderRoom = 0x80;
constexpr uint32_t kCellRoom = 8;
struct Cell {
    uint8_t key[kCellRoom], value[kCellRoom];
};
struct MapSay {
    uint64_t id;
    TSUCHI_Mod* mod;
    uint64_t table, row; // as in a change
    Text path;
    List<Cell> cells;
};
struct MapAside {
    uint64_t table, row;
    Text path;
    alignas(8) uint8_t first[kMapHeaderRoom];
};
List<MapSay> map_says;
List<MapAside> map_asides;
uint64_t next_map = 1;

void forget(MapSay& say) { say.path.clear(), say.cells.clear(); }

// True for a kind of field that owns nothing and fits a cell: a name, a number, an enum, or true or false.
bool plain_cell(uint64_t property) {
    const uint64_t kind = game::read_or<uint64_t>(property + t::property::kind);
    const int32_t bytes = game::read_or<int32_t>(property + t::property::element_bytes);
    if (!kind || bytes <= 0 || bytes > int32_t(kCellRoom)) return false;
    const game::Name name = game::read_or<game::Name>(kind);
    const char* const plain[] = {"NameProperty", "IntProperty", "Int8Property", "Int16Property", "Int64Property", "ByteProperty",
                                 "UInt16Property", "UInt32Property", "UInt64Property", "EnumProperty", "FloatProperty",
                                 "DoubleProperty", "BoolProperty"};
    for (const char* each : plain)
        if (game::name_is(name, each)) return true;
    return false;
}
bool kind_is(uint64_t property, const char* wanted) {
    return game::name_is(game::read_or<game::Name>(game::read_or<uint64_t>(property + t::property::kind)), wanted);
}

// The map at a path, with its key's and its value's descriptions.
struct MapPlace {
    game::Place place;
    uint64_t key = 0, value = 0;
};
TSUCHI_Result map_place(uint64_t type, uint64_t base, const char* path, MapPlace& out) {
    TSUCHI_Result result = game::find_place(type, base, path, out.place);
    if (result != TSUCHI_OK) return result;
    if (!kind_is(out.place.property, "MapProperty")) return TSUCHI_INVALID;
    out.key = game::read_or<uint64_t>(out.place.property + t::map_property::key);
    out.value = game::read_or<uint64_t>(out.place.property + t::map_property::value);
    if (!out.key || !out.value) return TSUCHI_INVALID;
    return plain_cell(out.key) && plain_cell(out.value) && t::native_map::size <= kMapHeaderRoom ? TSUCHI_OK : TSUCHI_UNSUPPORTED;
}

// Text into a cell: a name as itself, an enum's member by its name, and a whole number in decimal.
TSUCHI_Result text_cell(uint64_t property, const char* text, uint8_t* cell) {
    const game::Place place{reinterpret_cast<uint64_t>(cell), property, false};
    if (kind_is(property, "NameProperty")) return game::write_text(place, text);
    game::Value number;
    number.kind = game::ValueKind::integer;
    if (game::enum_number(place, text, number.integer) == TSUCHI_OK) return game::write_value(place, number);
    const char* at = text;
    const bool negative = *at == '-';
    if (negative) ++at;
    if (!*at) return TSUCHI_INVALID;
    uint64_t whole = 0;
    for (; *at; ++at) {
        if (*at < '0' || *at > '9' || whole > (UINT64_MAX - 9) / 10) return TSUCHI_INVALID;
        whole = whole * 10 + uint64_t(*at - '0');
    }
    if (whole > uint64_t(INT64_MAX)) return TSUCHI_INVALID;
    number.integer = negative ? -int64_t(whole) : int64_t(whole);
    return game::write_value(place, number);
}
TSUCHI_Result value_cell(uint64_t property, const TableMapEntry& entry, uint8_t* cell) {
    if (entry.text) return text_cell(property, entry.text, cell);
    const game::Place place{reinterpret_cast<uint64_t>(cell), property, false};
    game::Value value;
    switch (entry.value.kind) {
    case TSUCHI_VALUE_BOOLEAN: value.kind = game::ValueKind::boolean, value.boolean = entry.value.as.boolean; break;
    case TSUCHI_VALUE_INTEGER:
        if (kind_is(property, "FloatProperty") || kind_is(property, "DoubleProperty")) value.kind = game::ValueKind::number, value.number = double(entry.value.as.integer);
        else value.kind = game::ValueKind::integer, value.integer = entry.value.as.integer;
        break;
    case TSUCHI_VALUE_NUMBER: value.kind = game::ValueKind::number, value.number = entry.value.as.number; break;
    default: return TSUCHI_INVALID;
    }
    return game::write_value(place, value);
}

MapSay* find_map(TSUCHI_Mod* mod, uint64_t table, uint64_t row, const char* path, const MapSay* omitted = nullptr) {
    MapSay* found = nullptr;
    for (uint32_t i = 0; i < map_says.count; ++i) {
        MapSay& each = map_says[i];
        if (&each == omitted || each.table != table || each.row != row || !same_path(each.path.get(), path)) continue;
        if (mod ? each.mod == mod : !found || mod_rank(each.mod) > mod_rank(found->mod)) found = &each;
    }
    return found;
}
MapAside* find_map_aside(uint64_t table, uint64_t row, const char* path) {
    for (uint32_t i = 0; i < map_asides.count; ++i)
        if (map_asides[i].table == table && map_asides[i].row == row && same_path(map_asides[i].path.get(), path)) return &map_asides[i];
    return nullptr;
}

// Gives the engine back the blocks of a map the framework made.
void free_map(uint64_t header) {
    const uint64_t blocks[] = {game::read_or<uint64_t>(header + t::row_list::slots), game::read_or<uint64_t>(header + t::row_list::used_bits_far),
                               game::read_or<uint64_t>(header + t::native_map::hash_far)};
    for (uint64_t block : blocks)
        if (block) game::release_engine_memory(reinterpret_cast<void*>(block));
}

// Builds the map a say wants in `header`, which is empty to begin with.
void build_map(const MapPlace& at, const MapSay& say, uint8_t* header) {
    memset(header, 0, kMapHeaderRoom);
    const int32_t none = -1;
    memcpy(header + t::native_map::first_free, &none, sizeof none);
    for (uint32_t i = 0; i < say.cells.count; ++i)
        t::fn::add_map_pair(header, reinterpret_cast<void*>(at.place.property), say.cells[i].key, say.cells[i].value);
}

// Puts in force what is in force for a map: the say of the mod started last, or with none left, the map the row
// had at first, which is then forgotten. `omitted` is a say on its way out.
TSUCHI_Result put_map_in_force(uint64_t handle, uint64_t row, const char* path, const MapSay* omitted = nullptr) {
    const MapSay* last = find_map(nullptr, handle, row, path, omitted);
    MapAside* aside = find_map_aside(handle, row, path);
    const uint64_t table = game::from_handle(handle);
    const uint64_t type = table ? game::read_or<uint64_t>(table + t::data_table::row_struct) : 0;
    const auto base = table && t::bound(t::fn::find_table_row) ? reinterpret_cast<uint64_t>(t::fn::find_table_row(reinterpret_cast<void*>(table), row)) : 0;
    MapPlace at;
    if (!type || !base || map_place(type, base, path, at) != TSUCHI_OK) {
        if (!last && aside) { aside->path.clear(); map_asides.remove(aside); }
        return TSUCHI_NOT_FOUND;
    }
    if (!last && !aside) return TSUCHI_OK;
    const uint64_t bytes = t::native_map::size; // no more than kMapHeaderRoom, as map_place found
    if (!game::writable(at.place.address, bytes)) return TSUCHI_NOT_READY;
    if (last && !t::bound(t::fn::add_map_pair)) return TSUCHI_NOT_READY;
    if (last && !aside) {
        MapAside made{handle, row, {}, {}};
        if (!made.path.set(path) || !map_asides.reserve(map_asides.count + 1)) { made.path.clear(); return TSUCHI_NO_MEMORY; }
        memcpy(made.first, reinterpret_cast<const void*>(at.place.address), bytes);
        map_asides.add(made);
        made.path = Text{};
    } else {
        free_map(at.place.address); // the map in the row is the framework's: an earlier say's
    }
    alignas(8) uint8_t header[kMapHeaderRoom];
    if (last) build_map(at, *last, header);
    else {
        memcpy(header, aside->first, bytes);
        aside->path.clear();
        map_asides.remove(aside);
    }
    memcpy(reinterpret_cast<void*>(at.place.address), header, bytes);
    return TSUCHI_OK;
}

void drop_map(MapSay* say) {
    const uint64_t table = say->table, row = say->row;
    Text path = say->path;
    say->path = Text{};
    say->cells.clear();
    map_says.remove(say);
    put_map_in_force(table, row, path.get());
    path.clear();
}

void undo_map(void*, uint64_t id) {
    for (uint32_t i = 0; i < map_says.count; ++i) {
        if (map_says[i].id != id) continue;
        drop_map(&map_says[i]);
        return;
    }
}

} // namespace

TSUCHI_Result table_set_map(TSUCHI_Mod* mod, TSUCHI_Object table, const char* row, const char* path, const TableMapEntry* entries, uint32_t count) {
    if (!mod_usable(mod) || !row || !path || (count && !entries)) return TSUCHI_INVALID;
    if (!count) return TSUCHI_INVALID;
    Row at;
    TSUCHI_Result result = find_row(table, row, at);
    if (result != TSUCHI_OK) return result;
    MapPlace map;
    if ((result = map_place(at.type, at.base, path, map)) != TSUCHI_OK) return result;
    if (!t::bound(t::fn::add_map_pair)) return TSUCHI_NOT_READY;
    MapSay made{0, mod, table.id, at.name, {}, {}};
    if (!made.path.set(path) || !made.cells.reserve(count)) { forget(made); return TSUCHI_NO_MEMORY; }
    // Cells are written where the engine's own memory is, as the reflection's writes expect, then kept.
    auto* scratch = static_cast<uint8_t*>(game::engine_memory(sizeof(Cell)));
    if (!scratch) { forget(made); return TSUCHI_NO_MEMORY; }
    for (uint32_t i = 0; i < count; ++i) {
        memset(scratch, 0, sizeof(Cell));
        Cell cell{};
        if (!entries[i].key || (result = text_cell(map.key, entries[i].key, scratch)) != TSUCHI_OK ||
            (result = value_cell(map.value, entries[i], scratch + kCellRoom)) != TSUCHI_OK) {
            game::release_engine_memory(scratch);
            forget(made);
            return result == TSUCHI_OK || result == TSUCHI_NOT_FOUND ? TSUCHI_INVALID : result;
        }
        memcpy(cell.key, scratch, kCellRoom), memcpy(cell.value, scratch + kCellRoom, kCellRoom);
        made.cells.add(cell);
    }
    game::release_engine_memory(scratch);
    MapSay* mine = find_map(mod, table.id, at.name, path);
    if (mine && !ownership_update_allowed(mod, kMap, mine->id)) { forget(made); return TSUCHI_BUSY; }
    if (mine) { // the mod says again: its new entries replace its old ones
        List<Cell> before = mine->cells;
        mine->cells = made.cells;
        made.cells = before;
        result = put_map_in_force(table.id, at.name, path);
        if (result != TSUCHI_OK) { before = mine->cells; mine->cells = made.cells; made.cells = before; }
        forget(made);
        return result;
    }
    if (!map_says.reserve(map_says.count + 1)) { forget(made); return TSUCHI_NO_MEMORY; }
    made.id = next_map;
    if ((result = own(mod, kMap, made.id, undo_map, nullptr)) != TSUCHI_OK) { forget(made); return result; }
    mine = map_says.add(made);
    ++next_map;
    result = put_map_in_force(table.id, at.name, path);
    if (result != TSUCHI_OK) { // a say that cannot be made leaves the map as it was
        disown(mod, kMap, mine->id);
        forget(*mine);
        map_says.remove(mine);
    }
    return result;
}

TSUCHI_Result table_restore_map(TSUCHI_Mod* mod, TSUCHI_Object table, const char* row, const char* path) {
    game::Name name{};
    uint64_t packed = 0;
    if (!row || !path || game::name_from_utf8(row, name) != TSUCHI_OK) return TSUCHI_NOT_FOUND;
    memcpy(&packed, &name, sizeof name);
    MapSay* mine = find_map(mod, table.id, packed, path);
    if (!mine) return TSUCHI_NOT_FOUND;
    const TSUCHI_Result result = put_map_in_force(table.id, packed, path, mine);
    if (result != TSUCHI_OK && result != TSUCHI_NOT_FOUND) return result;
    disown(mod, kMap, mine->id);
    forget(*mine);
    map_says.remove(mine);
    return TSUCHI_OK;
}

unsigned table_maps() { return map_says.count; }

TSUCHI_Result table_resize(TSUCHI_Mod* mod, TSUCHI_Object table, const char* row, const char* path, uint32_t count) {
    if (!mod_usable(mod) || !row || !path) return TSUCHI_INVALID;
    Row at;
    TSUCHI_Result result = find_row(table, row, at);
    if (result != TSUCHI_OK) return result;
    game::Place place;
    game::ArrayMemory now;
    if ((result = game::find_place(at.type, at.base, path, place)) != TSUCHI_OK || (result = game::array_of(place, now)) != TSUCHI_OK) return result;
    if (count > t::constant::max_array_count) return TSUCHI_CAPACITY;
    Length* mine = find_length(mod, table.id, at.name, path);
    if (mine && !ownership_update_allowed(mod, kLength, mine->id)) return TSUCHI_BUSY;
    const bool fresh = !mine;
    if (fresh) {
        Length made{next_length, mod, table.id, at.name, {}, count};
        if (made.path.set(path)) mine = lengths.add(made);
        result = mine ? own(mod, kLength, made.id, undo_length, nullptr) : TSUCHI_NO_MEMORY;
        if (result != TSUCHI_OK) {
            made.path.clear();
            if (mine) lengths.remove(mine);
            return result;
        }
        ++next_length;
    }
    const uint32_t before = mine->count;
    mine->count = count;
    result = put_length_in_force(table.id, at.name, path);
    if (result != TSUCHI_OK) { // a say that cannot be made leaves the array as it was in force
        if (fresh) {
            disown(mod, kLength, mine->id);
            mine->path.clear();
            lengths.remove(mine);
        } else {
            mine->count = before;
        }
        // Preparation has not touched the active array, so no fallible reapplication is needed.
    }
    return result;
}

TSUCHI_Result table_restore_length(TSUCHI_Mod* mod, TSUCHI_Object table, const char* row, const char* path) {
    game::Name name{};
    uint64_t packed = 0;
    if (!row || !path || game::name_from_utf8(row, name) != TSUCHI_OK) return TSUCHI_NOT_FOUND;
    memcpy(&packed, &name, sizeof name);
    Length* mine = find_length(mod, table.id, packed, path);
    if (!mine) return TSUCHI_NOT_FOUND;
    // As when the mod stops: a copy another writer has taken over is left to that writer, and does not keep the
    // mod from giving up its say.
    const TSUCHI_Result result = put_length_in_force(table.id, packed, path, mine, true);
    if (result != TSUCHI_OK && result != TSUCHI_NOT_FOUND) return result;
    disown(mod, kLength, mine->id);
    mine->path.clear();
    lengths.remove(mine);
    return TSUCHI_OK;
}

void tables_start() {
    datatable::set_backend(&service);
    table_script_writer = script_override;
    each_engine_frame(refresh_array_copies);
}
unsigned table_changes() { return changes.count; }
unsigned table_lengths() { return lengths.count; }
void add_row_copies(TableRowCopy (*copy_of)(uint64_t table, uint64_t row, uint64_t owner)) {
    if (row_copy_count < kMostRowCopies) row_copies[row_copy_count++] = copy_of;
}

} // namespace tsuchi
