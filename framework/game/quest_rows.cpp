// Quest rows that manifests add, given to the game's quest manager. The game reads its quest tables once, at boot:
// DT_QuestList names them, and the manager keeps each enabled row by its name. Every arrival in a level then
// clears the triggers and subscribes each row the manager keeps, so a row given to the manager here is subscribed
// at the next arrival. When the mod stops the row leaves the manager; its triggers go at the arrival after.
//
// The player's save takes a quest on before it runs. An OnFirstGame row is taken on when a new game begins, so a
// save begun before the mod never took the mod's row on. When a world of the story loads, such a row goes on the
// save's ReservedCreateNames, as the game's SeqEventCreateQuest puts one there, unless the save has it already
// (DESIGN.md, "A quest starts listening in saves made before the mod").
#include <string.h>

#include "flow.h"
#include "frame.h"
#include "game.h"
#include "list.h"
#include "names.h"
#include "objects.h"
#include "pikmin_native.h"
#include "reflect.h"
#include "registry.h"
#include "services.h"

namespace tsuchi {
namespace {

namespace t = game::table;

const Kind kQuestRow{"tables.quest_row"};
struct Given {
    uint64_t id;
    uint64_t name; // the row's name, as the game keeps it
    uint64_t row;  // where the row is
    uint64_t type; // the struct the row is
};
List<Given> given;
uint64_t next_given = 1;
uint64_t world_seen = 0; // the world the rows were last taken on in
unsigned taken_on = 0;

bool supported() {
    return t::present(t::game_instance::quest_manager) && t::present(t::quest_manager::rows) && t::present(t::quest_row_entry::size) &&
           t::present(t::quest_row::enabled) && t::bound(t::fn::quest_rows_put) && t::bound(t::fn::quest_rows_remove);
}

uint64_t quest_rows_set() {
    const uint64_t instance = game::global<uint64_t>(t::data::game_instance);
    const uint64_t manager = instance ? game::read_or<uint64_t>(instance + t::game_instance::quest_manager) : 0;
    return manager ? manager + t::quest_manager::rows : 0;
}

// True for a type made from the struct every quest table's rows are made from.
bool quest_type(uint64_t type) {
    for (int depth = 0; type && depth < 64; ++depth, type = game::read_or<uint64_t>(type + t::struct_type::super))
        if (game::name_is(game::read_or<game::Name>(type + t::object::name), t::name::quest_row_struct)) return true;
    return false;
}

// The slot of the set that holds the row of that name, or -1.
int32_t slot_of(uint64_t set, uint64_t name) {
    const uint64_t data = game::read_or<uint64_t>(set + t::row_list::slots);
    const int32_t count = game::read_or<int32_t>(set + t::row_list::slot_count, -1);
    const uint64_t far = game::read_or<uint64_t>(set + t::row_list::used_bits_far);
    const uint64_t used = far ? far : set + t::row_list::used_bits;
    if (!data || count < 0 || count > int32_t(t::constant::max_array_count)) return -1;
    for (int32_t i = 0; i < count; ++i) {
        uint32_t word = 0;
        if (!game::read(used + uint32_t(i / 32) * sizeof word, word)) return -1;
        if (word & (uint32_t(1) << (i % 32)) &&
            game::read_or<uint64_t>(data + uint64_t(i) * t::quest_row_entry::size + t::quest_row_entry::name) == name)
            return i;
    }
    return -1;
}

// ---- Taking a row on in the player's save ------------------------------------------------------------

// True when the row is taken on as a new game begins: one of its TriggerTypes is OnFirstGame.
bool first_game_row(const Given& row) {
    game::Place triggers{}, first{};
    game::ArrayMemory list{};
    int64_t wanted = 0;
    if (game::find_place(row.type, row.row, "TriggerTypes", triggers) != TSUCHI_OK || game::array_of(triggers, list) != TSUCHI_OK ||
        list.count <= 0 || game::find_place(row.type, row.row, "TriggerTypes[0]", first) != TSUCHI_OK ||
        game::enum_number(first, "OnFirstGame", wanted) != TSUCHI_OK)
        return false;
    const uint32_t bytes = game::read_or<uint32_t>(first.property + t::property::element_bytes);
    if (bytes != 1 || list.count > 16) return false;
    for (int32_t i = 0; i < list.count; ++i)
        if (game::read_or<uint8_t>(list.data + uint64_t(i)) == uint8_t(wanted)) return true;
    return false;
}

// True when the save's map at `path`, keyed by quests' names, has this one.
bool kept_by_name(uint64_t save, const char* path, uint64_t name) {
    game::Place map{};
    if (game::find_place(game::type_of(save), save, path, map) != TSUCHI_OK) return true; // unknown: leave the save as it is
    const uint64_t key = game::read_or<uint64_t>(map.property + t::map_property::key);
    const uint64_t value = game::read_or<uint64_t>(map.property + t::map_property::value);
    if (!key || !value || game::read_or<uint32_t>(key + t::property::element_bytes) != sizeof name) return true;
    uint64_t found = 0;
    const TSUCHI_Result result = native_map_value(map, &name, sizeof name, game::read_or<uint32_t>(value + t::property::element_bytes), found);
    return result != TSUCHI_NOT_FOUND;
}

// Puts the row's name on the save's list of quests to take on, as SeqEventCreateQuest does. False when the save
// has it there already or the list is not one of names.
bool reserve(uint64_t save, uint64_t name) {
    game::Place list{};
    game::ArrayMemory names{};
    if (game::find_place(game::type_of(save), save, "ReservedCreateNames", list) != TSUCHI_OK || game::array_of(list, names) != TSUCHI_OK)
        return false;
    const uint64_t inner = game::read_or<uint64_t>(list.property + t::property::inner);
    if (!inner || game::read_or<uint32_t>(inner + t::property::element_bytes) != sizeof name || names.count < 0 || names.count > 4096) return false;
    for (int32_t i = 0; i < names.count; ++i)
        if (game::read_or<uint64_t>(names.data + uint64_t(i) * sizeof name) == name) return false;
    if (game::resize(list, uint32_t(names.count + 1)) != TSUCHI_OK || game::array_of(list, names) != TSUCHI_OK) return false;
    return game::write(names.data + uint64_t(names.count - 1) * sizeof name, name);
}

// The quests' save of the story being played, or 0 outside the story and in Olimar's tale.
uint64_t story_quests() {
    const uint64_t context = game::game_context();
    if (!context || game::read_or<uint8_t>(context + t::game_context::rule) != uint8_t(t::constant::rule_story)) return 0;
    if (!t::bound(t::fn::story_flags) || (t::fn::story_flags(reinterpret_cast<void*>(context)) & t::constant::story_of_olimar)) return 0;
    const uint64_t instance = game::global<uint64_t>(t::data::game_instance);
    const uint64_t save = instance ? game::read_or<uint64_t>(instance + t::game_instance::saves + 2 * sizeof(uint64_t)) : 0; // config, story, quests
    return save && game::live(save) ? save : 0;
}

void take_on_rows() {
    const uint64_t save = story_quests();
    if (!save) return;
    for (uint32_t i = 0; i < given.count; ++i) {
        const Given& row = given[i];
        if (!first_game_row(row) || kept_by_name(save, "ActiveQuests", row.name) || kept_by_name(save, "EndList", row.name)) continue;
        if (reserve(save, row.name)) ++taken_on;
    }
}

// Each world that loads: the rows of running mods the save has not taken on.
void step() {
    const uint64_t world = game::loaded_world();
    const uint64_t handle = world ? game::to_handle(world) : 0;
    if (handle == world_seen) return;
    world_seen = handle;
    if (handle && given.count) take_on_rows();
}

// The mod stopped: the row leaves the manager, if the manager still has that row under its name.
void take_back(void*, uint64_t id) {
    for (uint32_t i = 0; i < given.count; ++i) {
        if (given[i].id != id) continue;
        const uint64_t set = quest_rows_set();
        const int32_t slot = set ? slot_of(set, given[i].name) : -1;
        if (slot >= 0 && game::read_or<uint64_t>(game::read_or<uint64_t>(set + t::row_list::slots) + uint64_t(slot) * t::quest_row_entry::size +
                                                 t::quest_row_entry::row) == given[i].row)
            t::fn::quest_rows_remove(reinterpret_cast<void*>(set), slot);
        given.remove(&given[i]);
        return;
    }
}

} // namespace

TSUCHI_Result quest_row_added(TSUCHI_Mod* mod, TSUCHI_Object table, const char* row) {
    const uint64_t object = game::from_handle(table.id);
    const uint64_t type = object ? game::read_or<uint64_t>(object + t::data_table::row_struct) : 0;
    if (!type || !quest_type(type)) return TSUCHI_OK; // not a table of quests
    if (!supported()) return TSUCHI_UNSUPPORTED;
    game::Name name{};
    uint64_t packed = 0;
    if (game::name_from_utf8(row, name) != TSUCHI_OK || !t::bound(t::fn::find_table_row)) return TSUCHI_NOT_READY;
    memcpy(&packed, &name, sizeof name);
    const auto base = reinterpret_cast<uint64_t>(t::fn::find_table_row(reinterpret_cast<void*>(object), packed));
    if (!base) return TSUCHI_NOT_FOUND;
    if (!game::read_or<uint8_t>(base + t::quest_row::enabled)) return TSUCHI_OK; // as at boot
    const uint64_t set = quest_rows_set();
    if (!set) return TSUCHI_NOT_READY;
    for (uint32_t i = 0; i < given.count; ++i)
        if (given[i].name == packed && given[i].row == base) return TSUCHI_OK; // given at an earlier start, and kept
    const int32_t slot = slot_of(set, packed);
    if (slot >= 0) return TSUCHI_BUSY; // the manager has a quest of that name: the game's own, or another's
    if (!given.reserve(given.count + 1)) return TSUCHI_NO_MEMORY;
    static bool stepping = false;
    if (!stepping && !(stepping = each_frame(step))) return TSUCHI_NO_MEMORY;
    const Given made{next_given, packed, base, type};
    TSUCHI_Result result = own(mod, kQuestRow, made.id, take_back, nullptr);
    if (result != TSUCHI_OK) return result;
    ++next_given;
    given.add(made);
    // As boot gives it: a pair of where the name is and where the row's address is.
    uint64_t row_at = base;
    const void* pair[] = {&packed, &row_at};
    t::fn::quest_rows_put(reinterpret_cast<void*>(set), pair);
    return TSUCHI_OK;
}

unsigned quest_rows() { return given.count; }

unsigned quest_rows_taken_on() { return taken_on; }

void quest_rows_take_on() { take_on_rows(); }

} // namespace tsuchi
