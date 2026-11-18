#include "hub_dandori_stages.h"

#include <string.h>

#include "flow.h"
#include "game.h"
#include "hooks.h"
#include "objects.h"
#include "reflect.h"
#include "registry.h"

namespace tsuchi {
namespace {

namespace t = game::table;

constexpr uint32_t kMaxStages = 64;
constexpr int32_t kMaxMenuNames = 128;
constexpr uint8_t kChallengeRule = 4, kBattleRule = 6;
constexpr int32_t kStockChallenges = 12, kStockBattles = 6;

const Kind kStage{"new_stages.hub"};
game::ClassRef scene_class{"GameSceneData"};
game::ClassRef counts_class{"ActorPlacedNumAsset"};
game::ClassRef script_struct_class{"ScriptStruct"};
uint64_t cave_type_handle = 0;

struct Stage {
    TSUCHI_Mod* mod = nullptr;
    char author[kModIdBytes]{};
    game::Name key{}, floor_key{}, world_key{};
    uint64_t cave_scene = 0, floor_scene = 0, ui_row = 0;
    uint64_t records[t::most::save_slots]{};
    int32_t fixed_number = -1;
    bool battle = false;
};

// The game caches cave and floor pointers through a match and its return flow.
// Retire a stage by hiding it from subsequent menus and keep its storage alive.
Stage stages[kMaxStages]{};
uint32_t stage_count = 0;

decltype(t::slot::hub_dandori_battle_list)::Function battle_list_before = nullptr;
decltype(t::slot::hub_dandori_challenge_list)::Function challenge_list_before = nullptr;
decltype(t::code_site::hub_dandori_cave_lookup)::Function cave_before = nullptr;
decltype(t::code_site::hub_dandori_ui_lookup)::Function ui_before = nullptr;

uint64_t packed(game::Name name) {
    return uint64_t(name.index) | (uint64_t(name.number) << 32);
}

uint64_t instance() { return game::global<uint64_t>(t::data::game_instance); }

int32_t active_slot(uint64_t story) {
    const uint64_t gi = instance();
    if (!gi || !story || game::read_or<uint64_t>(gi + t::game_instance::story_save) != story) return -1;
    const uint64_t config = game::read_or<uint64_t>(gi + t::game_instance::config_save);
    const int32_t slot = config ? game::read_or<int32_t>(config + t::config_save::slot, -1) : -1;
    return slot >= 0 && slot < int32_t(t::constant::save_slots) ? slot : -1;
}

uint64_t ui_manager() {
    const uint64_t framework = game::global<uint64_t>(t::data::game_framework);
    return framework ? game::read_or<uint64_t>(framework + t::game_framework::ui) : 0;
}

bool current_cave(const Stage& stage) {
    const uint64_t context = game::game_context();
    return context && packed(game::read_or<game::Name>(context + t::hub_dandori_scene::context_cave))
        == packed(stage.key);
}

bool active(const Stage& stage) { return stage.mod && mod_usable(stage.mod); }

bool usable(const Stage& stage) {
    return (active(stage) || current_cave(stage)) &&
           game::from_handle(stage.cave_scene) && game::from_handle(stage.floor_scene) &&
           game::readable(stage.ui_row, t::hub_dandori_ui_row::size);
}

void retire(void* context, uint64_t) { static_cast<Stage*>(context)->mod = nullptr; }

bool find_cave_type(void* out, uint64_t object) {
    if (!game::name_is(game::name_of(object), "AreaCaveInfo") ||
        !game::is_a(object, script_struct_class)) return true;
    char path[64];
    uint64_t needed = 0;
    if (game::object_path(object, path, sizeof path, &needed) != TSUCHI_OK ||
        strcmp(path, "/Script/Carrot4.AreaCaveInfo")) return true;
    *static_cast<uint64_t*>(out) = game::to_handle(object);
    return false;
}

uint64_t cave_type() {
    if (const uint64_t existing = game::from_handle(cave_type_handle)) return existing;
    game::each_object(find_cave_type, &cave_type_handle);
    return game::from_handle(cave_type_handle);
}

uint64_t prepare_record(Stage& stage, int32_t slot) {
    if (stage.records[slot]) return stage.records[slot];
    const uint64_t type = cave_type();
    const uint64_t cave_scene = game::from_handle(stage.cave_scene);
    const uint64_t floor_scene = game::from_handle(stage.floor_scene);
    if (!type || !cave_scene || !floor_scene ||
        game::read_or<uint32_t>(type + t::struct_type::bytes) != t::hub_dandori_cave::size) return 0;
    const uint64_t count_asset = game::read_or<uint64_t>(floor_scene + t::scene_data::counts);
    if (!count_asset || !game::live(count_asset) || !game::is_a(count_asset, counts_class)) return 0;

    const auto initialize = game::method(type, t::struct_vtable::initialize);
    const auto destroy = game::method(type, t::struct_vtable::destroy);
    if (!initialize || !destroy) return 0;
    void* cell = game::engine_memory(uint64_t(t::hub_dandori_cave::size));
    if (!cell) return 0;
    memset(cell, 0, uint64_t(t::hub_dandori_cave::size));
    initialize(reinterpret_cast<void*>(type), cell, 1);

    const uint64_t cave = reinterpret_cast<uint64_t>(cell);
    game::Place floors{};
    game::ArrayMemory array{};
    bool ready = game::find_place(type, cave, "AreaCaveFloorInfos", floors) == TSUCHI_OK &&
                 floors.address == cave + t::hub_dandori_cave::floors;
    const uint64_t inner = ready ? game::read_or<uint64_t>(floors.property + t::property::inner) : 0;
    ready = inner && game::read_or<uint32_t>(inner + t::property::element_bytes) == t::hub_dandori_floor::size &&
            game::resize(floors, 1) == TSUCHI_OK && game::array_of(floors, array) == TSUCHI_OK &&
            array.count == 1 && game::writable(array.data, t::hub_dandori_floor::size);
    if (ready) {
        ready = game::write(cave + t::hub_dandori_cave::scene, cave_scene) &&
                game::write<int32_t>(cave + t::hub_dandori_cave::number, -1) &&
                game::write<uint8_t>(cave + t::hub_dandori_cave::rule, stage.battle ? kBattleRule : kChallengeRule) &&
                game::write<uint8_t>(cave + t::hub_dandori_cave::unlocked, 1) &&
                game::write<int32_t>(cave + t::hub_dandori_cave::total_floors, 1) &&
                game::write<int32_t>(cave + t::hub_dandori_cave::floor_number, 1) &&
                game::write(array.data + t::hub_dandori_floor::cave, cave) &&
                game::write(array.data + t::hub_dandori_floor::name, stage.floor_key) &&
                game::write(array.data + t::hub_dandori_floor::scene, floor_scene) &&
                game::write<uint64_t>(array.data + t::hub_dandori_floor::totals,
                                      count_asset + t::hub_dandori_scene::counts_value);
    }
    if (!ready) {
        destroy(reinterpret_cast<void*>(type), cell, 1);
        game::release_engine_memory(cell);
        return 0;
    }
    stage.records[slot] = cave;
    return cave;
}

uint64_t cave_lookup(uint64_t story, const void* key) {
    const uint64_t stock = cave_before(story, key);
    if (stock || !stage_count || !key || !on_game_thread()) return stock;
    const int32_t slot = active_slot(story);
    if (slot < 0) return 0;
    const uint64_t wanted = packed(*static_cast<const game::Name*>(key));
    for (uint32_t i = 0; i < stage_count; ++i) {
        const Stage& stage = stages[i];
        if (wanted == packed(stage.key) && stage.records[slot] && usable(stage)) return stage.records[slot];
    }
    return 0;
}

uint64_t ui_lookup(uint64_t manager, const void* key) {
    const uint64_t stock = ui_before(manager, key);
    if (stock || !stage_count || !key || !on_game_thread() || manager != ui_manager()) return stock;
    const uint64_t wanted = packed(*static_cast<const game::Name*>(key));
    for (uint32_t i = 0; i < stage_count; ++i) {
        const Stage& stage = stages[i];
        if ((wanted == packed(stage.world_key) || wanted == packed(stage.key)) && usable(stage))
            return stage.ui_row;
    }
    return 0;
}

bool includes(const game::Name* names, int32_t count, game::Name key) {
    for (int32_t i = 0; i < count; ++i)
        if (packed(names[i]) == packed(key)) return true;
    return false;
}

void append_hub_names(void* widget, bool battle) {
    if (!stage_count || !on_game_thread() || !widget) return;
    const uint64_t menu = reinterpret_cast<uint64_t>(widget);
    if (game::read_or<uint8_t>(menu + t::local_battle_stage_menu::mode) != (battle ? 1 : 3)) return;
    const uint64_t gi = instance();
    const uint64_t story = gi ? game::read_or<uint64_t>(gi + t::game_instance::story_save) : 0;
    const int32_t slot = active_slot(story);
    const uint64_t manager = ui_manager(), header = menu + t::local_battle_stage_menu::names;
    const game::ArrayMemory stock{game::read_or<uint64_t>(header + t::array::data),
                                  game::read_or<int32_t>(header + t::array::count, -1),
                                  game::read_or<int32_t>(header + t::array::max, -1)};
    if (slot < 0 || !manager || stock.count < 0 ||
        stock.count > kMaxMenuNames || stock.count > stock.max || (stock.max && !stock.data) ||
        !game::writable(header, t::array::size)) return;
    game::Name names[kMaxMenuNames];
    if (stock.count && !game::read_bytes(stock.data, names, sizeof(game::Name) * stock.count))
        return;

    Stage* added[kMaxStages];
    int32_t additions = 0;
    for (uint32_t i = 0; i < stage_count && stock.count + additions < kMaxMenuNames; ++i) {
        Stage& stage = stages[i];
        if (stage.battle != battle || !active(stage) || !usable(stage) ||
            includes(names, stock.count, stage.key) || cave_before(story, &stage.key) ||
            ui_before(manager, &stage.key) || ui_before(manager, &stage.world_key)) continue;
        if (!prepare_record(stage, slot) || !active(stage)) continue;
        int32_t at = additions++;
        while (at && added[at - 1]->fixed_number > stage.fixed_number) {
            added[at] = added[at - 1];
            --at;
        }
        added[at] = &stage;
    }
    if (!additions) return;
    const int32_t count = stock.count + additions;
    for (int32_t i = 0; i < additions; ++i) names[stock.count + i] = added[i]->key;
    if (count <= stock.max) {
        if (game::write_bytes(stock.data + sizeof(game::Name) * stock.count, names + stock.count,
                              sizeof(game::Name) * additions))
            game::write(header + t::array::count, count);
        return;
    }
    const size_t bytes = sizeof(game::Name) * count;
    void* grown = game::engine_memory(bytes);
    if (!grown) return;
    memcpy(grown, names, bytes);
    game::write(header + t::array::data, reinterpret_cast<uint64_t>(grown));
    game::write(header + t::array::max, count);
    game::write(header + t::array::count, count);
    game::release_engine_memory(reinterpret_cast<void*>(stock.data));
}

void battle_list(void* widget) {
    battle_list_before(widget);
    append_hub_names(widget, true);
}

void challenge_list(void* widget) {
    challenge_list_before(widget);
    append_hub_names(widget, false);
}

} // namespace

TSUCHI_Result ensure_hub_dandori_stage_menu(TSUCHI_Mod* framework) {
    if (challenge_list_before) return TSUCHI_OK;
    if (!t::present(t::hub_dandori_cave::size) || !t::present(t::hub_dandori_floor::size) ||
        !t::present(t::hub_dandori_ui_row::size) ||
        !t::present(t::slot::hub_dandori_battle_list.table) ||
        !t::present(t::slot::hub_dandori_challenge_list.table) ||
        !t::present(t::local_battle_stage_menu::mode) || !t::present(t::local_battle_stage_menu::names) ||
        !code_site_patched(t::code_site::hub_dandori_cave_lookup.number) ||
        !code_site_patched(t::code_site::hub_dandori_ui_lookup.number)) return TSUCHI_UNSUPPORTED;

    uint64_t cave = 0, ui = 0, battle = 0, challenge = 0;
    TSUCHI_Result result = hook_site(framework, t::code_site::hub_dandori_cave_lookup, cave_lookup, &cave_before, &cave);
    if (result == TSUCHI_OK)
        result = hook_site(framework, t::code_site::hub_dandori_ui_lookup, ui_lookup, &ui_before, &ui);
    if (result == TSUCHI_OK)
        result = hook_slot(framework, t::slot::hub_dandori_battle_list, battle_list,
                           &battle_list_before, kHookNeedsStock, &battle);
    if (result == TSUCHI_OK)
        result = hook_slot(framework, t::slot::hub_dandori_challenge_list, challenge_list,
                           &challenge_list_before, kHookNeedsStock, &challenge);
    if (result != TSUCHI_OK) {
        if (battle) hook_remove(framework, battle);
        if (ui) hook_remove(framework, ui);
        if (cave) hook_remove(framework, cave);
        battle_list_before = nullptr;
        ui_before = nullptr;
        cave_before = nullptr;
    }
    return result;
}

TSUCHI_Result register_hub_dandori_stage(TSUCHI_Mod* mod, bool battle, game::Name key,
                                        game::Name floor_key, game::Name world_key,
                                        uint64_t cave_scene, uint64_t floor_scene, uint64_t ui_row) {
    if (!mod_usable(mod) || !key.index || !floor_key.index || !world_key.index || !ui_row)
        return TSUCHI_INVALID;
    if (!challenge_list_before) return TSUCHI_NOT_READY;
    if (!game::live(cave_scene) || !game::is_a(cave_scene, scene_class) ||
        !game::live(floor_scene) || !game::is_a(floor_scene, scene_class) ||
        game::read_or<uint64_t>(floor_scene + t::scene_data::parent) != cave_scene ||
        game::read_or<uint8_t>(floor_scene + t::hub_dandori_scene::variable_level, 1) ||
        !game::readable(ui_row, t::hub_dandori_ui_row::size)) return TSUCHI_INVALID;
    const uint64_t tally = game::read_or<uint64_t>(floor_scene + t::scene_data::counts);
    if (!tally || !game::live(tally) || !game::is_a(tally, counts_class)) return TSUCHI_INVALID;
    const uint64_t cave_handle = game::to_handle(cave_scene), floor_handle = game::to_handle(floor_scene);
    const int32_t number = game::read_or<int32_t>(ui_row + t::hub_dandori_ui_row::fixed_number, -1);
    if (!cave_handle || !floor_handle || number < (battle ? kStockBattles : kStockChallenges))
        return TSUCHI_INVALID;

    Stage* reuse = nullptr;
    for (uint32_t i = 0; i < stage_count; ++i) {
        Stage& stage = stages[i];
        if (packed(stage.key) != packed(key)) {
            if (packed(stage.world_key) == packed(world_key) || packed(stage.key) == packed(world_key) ||
                packed(stage.world_key) == packed(key) ||
                (active(stage) && stage.battle == battle && stage.fixed_number == number)) return TSUCHI_BUSY;
            continue;
        }
        if (strcmp(stage.author, mod_id(mod)) || stage.battle != battle ||
            stage.cave_scene != cave_handle || stage.floor_scene != floor_handle ||
            packed(stage.floor_key) != packed(floor_key) || packed(stage.world_key) != packed(world_key) ||
            stage.ui_row != ui_row || stage.fixed_number != number) return TSUCHI_BUSY;
        reuse = &stage;
    }
    if (!reuse && stage_count == kMaxStages) return TSUCHI_CAPACITY;
    Stage& stage = reuse ? *reuse : stages[stage_count];
    const TSUCHI_Result result = own(mod, kStage, packed(key), retire, &stage, true);
    if (result != TSUCHI_OK) return result;
    if (!reuse) {
        const char* author = mod_id(mod);
        memcpy(stage.author, author, strlen(author) + 1);
        stage.key = key;
        stage.floor_key = floor_key;
        stage.world_key = world_key;
        stage.cave_scene = cave_handle;
        stage.floor_scene = floor_handle;
        stage.ui_row = ui_row;
        stage.fixed_number = number;
        stage.battle = battle;
        ++stage_count;
    }
    stage.mod = mod;
    return TSUCHI_OK;
}

} // namespace tsuchi
