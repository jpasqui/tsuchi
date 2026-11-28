#include "local_battle_stages.h"

#include <string.h>

#include "game.h"
#include "hooks.h"
#include "host.h"
#include "list.h"
#include "objects.h"
#include "pikmin_native.h"
#include "reflect.h"
#include "registry.h"

namespace tsuchi {
namespace {

namespace t = game::table;

constexpr uint32_t kMaxStages = 128;
constexpr char kLevels[] = "/Game/Carrot4/Core/Cave/DT_DDBLocalLevelTable.DT_DDBLocalLevelTable";
constexpr char kAreaInfos[] = "LocalmatchGameInfo.LocalmatchAreaInfos";
constexpr char kLevelName[] = "LevelName";
const Kind kStage{"local_battle.stage"};

struct Stage {
    TSUCHI_Mod* mod;
    game::Name scene;
    bool unlocked; // a config record made for it starts unlocked
};

List<Stage> stages;
TSUCHI_Mod* owner_context = nullptr;
decltype(t::slot::local_battle_stage_fill)::Function fill_before = nullptr;

uint64_t scene_key(game::Name value) {
    return uint64_t(value.index) | (uint64_t(value.number) << 32);
}

void end_stage(void*, uint64_t key) {
    for (uint32_t i = 0; i < stages.count; ++i) {
        if (scene_key(stages[i].scene) != key) continue;
        --stages.count;
        memmove(stages.items + i, stages.items + i + 1, sizeof(Stage) * (stages.count - i));
        return;
    }
}

// Enroll only missing keys, locked unless the stage starts unlocked (DESIGN.md, "Unlocked from the start"). The
// game's match result sets and saves the unlock flag.
void enroll(void* widget) {
    if (!on_game_thread() || !stages.count || !widget ||
        game::read_or<uint8_t>(reinterpret_cast<uint64_t>(widget) + t::local_battle_stage_menu::mode, UINT8_MAX) != 0)
        return;
    const uint64_t instance = game::global<uint64_t>(t::data::game_instance);
    const uint64_t config = instance ? game::read_or<uint64_t>(instance + t::game_instance::config_save) : 0;
    if (!config || !game::live(config)) return;
    game::Place infos{};
    if (game::find_place(game::type_of(config), config, kAreaInfos, infos) != TSUCHI_OK) return;
    const uint64_t kind = game::read_or<uint64_t>(infos.property + t::property::kind);
    if (!game::name_is(game::read_or<game::Name>(kind), "MapProperty")) return;
    const uint64_t property = game::read_or<uint64_t>(infos.property + t::map_property::value);
    const uint32_t size = game::read_or<uint32_t>(property + t::property::element_bytes);
    uint32_t locked = 0;
    uint64_t type = 0, base = 0;
    if (!size || size > sizeof locked ||
        game::struct_at({reinterpret_cast<uint64_t>(&locked), property, false}, type, base) != TSUCHI_OK ||
        !game::name_is(game::name_of(type), "LocalmatchAreaInfo")) return;
    const auto initialize = game::method(type, t::struct_vtable::initialize);
    if (!initialize) return;
    initialize(reinterpret_cast<void*>(type), &locked, 1);
    if (locked & 0xff) return; // The first byte of a native entry is bUnlock.
    const uint32_t open = locked | 1;
    for (uint32_t i = 0; i < stages.count; ++i) {
        const Stage stage = stages[i];
        if (!mod_usable(stage.mod)) continue;
        uint32_t current = 0;
        const TSUCHI_Result found = native_map_get(config, kAreaInfos, &stage.scene, sizeof stage.scene, &current, size);
        if (found == TSUCHI_NOT_FOUND &&
            native_map_put(config, kAreaInfos, &stage.scene, sizeof stage.scene, stage.unlocked ? &open : &locked, size) != TSUCHI_OK)
            return;
        if (found != TSUCHI_OK && found != TSUCHI_NOT_FOUND) return;
    }
}

void fill(void* widget) {
    enroll(widget);
    fill_before(widget);
}

TSUCHI_Result give_level(TSUCHI_Mod* mod, game::Name scene) {
    char key[game::kNameBytes];
    if (!game::name_text(scene, key, sizeof key)) return TSUCHI_INVALID;
    TSUCHI_Object table{};
    TSUCHI_Result result = host.asset->load(owner_context, kLevels, &table);
    if (result != TSUCHI_OK) return result;
    const uint64_t object = game::from_handle(table.id);
    if (!object || !t::bound(t::fn::find_table_row)) return TSUCHI_NOT_READY;
    const uint64_t row = reinterpret_cast<uint64_t>(
        t::fn::find_table_row(reinterpret_cast<void*>(object), scene_key(scene)));
    if (row) {
        const uint64_t type = game::read_or<uint64_t>(object + t::data_table::row_struct);
        game::Place name{};
        if (game::find_place(type, row, kLevelName, name) != TSUCHI_OK) return TSUCHI_INVALID;
        const uint64_t kind = game::read_or<uint64_t>(name.property + t::property::kind);
        game::Name destination{};
        if (!game::name_is(game::read_or<game::Name>(kind), "NameProperty") ||
            !game::read(name.address, destination)) return TSUCHI_INVALID;
        if (scene_key(destination)) return TSUCHI_BUSY;
    } else {
        result = host.datatable->add_row(owner_context, table, key, "stage1");
        if (result != TSUCHI_OK) return result;
        // An inactive row names no level. Its config entry can stay in the save.
        result = host.datatable->override_text(owner_context, table, key, kLevelName, "");
        if (result != TSUCHI_OK) {
            if (t::bound(t::fn::remove_table_row))
                t::fn::remove_table_row(reinterpret_cast<void*>(object), scene_key(scene));
            return result;
        }
    }
    return host.datatable->override_text(mod, table, key, kLevelName, key);
}

} // namespace

TSUCHI_Result ensure_local_battle_stage_menu(TSUCHI_Mod* framework) {
    const auto& slot = t::slot::local_battle_stage_fill;
    if (!t::present(slot.table) || !t::present(t::local_battle_stage_menu::mode) ||
        !t::bound(t::fn::add_map_pair)) return TSUCHI_UNSUPPORTED;
    const uint64_t entry = game::main_base() + slot.table + slot.offset;
    if (fill_before) return hook_entry_owned(entry) ? TSUCHI_OK : TSUCHI_BUSY;
    uint64_t hook = 0;
    const TSUCHI_Result result = hook_slot(framework, slot, fill, &fill_before, kHookNeedsStock, &hook);
    if (result == TSUCHI_OK) owner_context = framework;
    return result;
}

TSUCHI_Result register_local_battle_stage(TSUCHI_Mod* mod, game::Name scene, bool unlocked) {
    if (!mod_usable(mod) || !scene.index) return TSUCHI_INVALID;
    if (!fill_before) return TSUCHI_NOT_READY;
    const uint64_t key = scene_key(scene);
    if (TSUCHI_Mod* existing = owner(kStage, key)) return existing == mod ? TSUCHI_OK : TSUCHI_BUSY;
    if (stages.count >= kMaxStages) return TSUCHI_CAPACITY;
    if (!stages.reserve(stages.count + 1)) return TSUCHI_NO_MEMORY;
    TSUCHI_Result result = own(mod, kStage, key, end_stage, nullptr, true);
    if (result != TSUCHI_OK) return result;
    result = give_level(mod, scene);
    if (result == TSUCHI_OK) stages.add({mod, scene, unlocked});
    else disown(mod, kStage, key);
    return result;
}

} // namespace tsuchi
