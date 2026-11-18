#include "local_battle_stages.h"

#include <string.h>

#include "game.h"
#include "hooks.h"
#include "list.h"
#include "reflect.h"
#include "registry.h"

namespace tsuchi {
namespace {

namespace t = game::table;

constexpr int32_t kMaxStages = 128;
const Kind kStage{"local_battle.stage"};

struct Stage {
    TSUCHI_Mod* mod;
    game::Name scene;
};
struct Array {
    uint64_t data;
    int32_t count, capacity;
};

List<Stage> stages;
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

bool includes(const game::Name* names, int32_t count, game::Name scene) {
    for (int32_t i = 0; i < count; ++i)
        if (scene_key(names[i]) == scene_key(scene)) return true;
    return false;
}

void fill(void* widget) {
    fill_before(widget);
    if (!on_game_thread() || !stages.count) return;

    const uint64_t menu = reinterpret_cast<uint64_t>(widget);
    if (game::read_or<uint8_t>(menu + t::local_battle_stage_menu::mode, UINT8_MAX) != 0) return;
    const uint64_t header = menu + t::local_battle_stage_menu::names;
    const Array stock{game::read_or<uint64_t>(header + t::array::data),
                      game::read_or<int32_t>(header + t::array::count, -1),
                      game::read_or<int32_t>(header + t::array::max, -1)};
    if (stock.count < 0 || stock.count > kMaxStages ||
        stock.count > stock.capacity || (stock.capacity != 0 && !stock.data)) return;

    game::Name names[kMaxStages];
    if (stock.count && !game::read_bytes(stock.data, names, sizeof(game::Name) * stock.count)) return;
    int32_t count = stock.count;
    for (uint32_t i = 0; i < stages.count && count < kMaxStages; ++i) {
        const Stage& stage = stages[i];
        if (mod_usable(stage.mod) && !includes(names, count, stage.scene)) names[count++] = stage.scene;
    }
    if (count == stock.count || !game::writable(header, t::array::size)) return;
    if (count <= stock.capacity) {
        if (game::write_bytes(stock.data + sizeof(game::Name) * stock.count, names + stock.count,
                              sizeof(game::Name) * (count - stock.count)))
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

} // namespace

TSUCHI_Result ensure_local_battle_stage_menu(TSUCHI_Mod* framework) {
    const auto& slot = t::slot::local_battle_stage_fill;
    if (!t::present(slot.table) || !t::present(t::local_battle_stage_menu::names) ||
        !t::present(t::local_battle_stage_menu::mode)) return TSUCHI_UNSUPPORTED;
    const uint64_t entry = game::main_base() + slot.table + slot.offset;
    if (fill_before) return hook_entry_owned(entry) ? TSUCHI_OK : TSUCHI_BUSY;
    uint64_t hook = 0;
    return hook_slot(framework, slot, fill, &fill_before, kHookNeedsStock, &hook);
}

TSUCHI_Result register_local_battle_stage(TSUCHI_Mod* mod, game::Name scene) {
    if (!mod_usable(mod) || !scene.index) return TSUCHI_INVALID;
    if (!fill_before) return TSUCHI_NOT_READY;
    const uint64_t key = scene_key(scene);
    if (TSUCHI_Mod* existing = owner(kStage, key)) return existing == mod ? TSUCHI_OK : TSUCHI_BUSY;
    if (stages.count >= kMaxStages) return TSUCHI_CAPACITY;
    if (!stages.reserve(stages.count + 1)) return TSUCHI_NO_MEMORY;
    const TSUCHI_Result result = own(mod, kStage, key, end_stage, nullptr, true);
    if (result == TSUCHI_OK) stages.add({mod, scene});
    return result;
}

} // namespace tsuchi
