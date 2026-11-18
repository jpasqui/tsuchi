// Runs the hub callbacks against reflected host objects. The patched game
// entry points and the native stage flow are outside this stand-in.
#include "hub_dandori_stages.cpp"
#include "fake_engine.h"

namespace {
namespace t = tsuchi::game::table;
using namespace tsuchi;

int failures = 0;
game::Name stock_key{}, stage_key{}, world_key{};
uint64_t stock_record = 0, stock_ui = 0, context = 0;
bool cave_collision = false, ui_collision = false;

#define EXPECT(expression) do { if (!(expression)) { std::printf("%d: %s\n", __LINE__, #expression); ++failures; } } while (0)

uint64_t stock_cave(uint64_t, const void* key) {
    const uint64_t wanted = fake::packed(*static_cast<const game::Name*>(key));
    return wanted == fake::packed(stock_key) || (cave_collision && wanted == fake::packed(stage_key))
        ? stock_record : 0;
}

uint64_t stock_row(uint64_t, const void* key) {
    return ui_collision && fake::packed(*static_cast<const game::Name*>(key)) == fake::packed(world_key)
        ? stock_ui : 0;
}

uint64_t menu_names(uint64_t menu) { return menu + t::local_battle_stage_menu::names; }

game::ArrayMemory array_at(uint64_t header) {
    return {game::read_or<uint64_t>(header + t::array::data),
            game::read_or<int32_t>(header + t::array::count, -1),
            game::read_or<int32_t>(header + t::array::max, -1)};
}

void stock_names(void* widget) {
    const uint64_t header = menu_names(reinterpret_cast<uint64_t>(widget));
    uint64_t data = fake::get<uint64_t>(header + t::array::data);
    if (!data) {
        data = reinterpret_cast<uint64_t>(game::engine_memory(sizeof(game::Name)));
        fake::put(header + t::array::data, data);
        fake::put<int32_t>(header + t::array::max, 1);
    }
    fake::put(data, stock_key);
    fake::put<int32_t>(header + t::array::count, 1);
}

void expect_names(uint64_t widget, bool extra, const char* phase) {
    const auto names = array_at(menu_names(widget));
    if (names.count != (extra ? 2 : 1)) {
        std::printf("%s: found %d names, expected %d\n", phase, names.count, extra ? 2 : 1);
        ++failures;
    }
    EXPECT(fake::packed(fake::get<game::Name>(names.data)) == fake::packed(stock_key));
    if (extra) {
        EXPECT(names.max >= 2);
        EXPECT(fake::packed(fake::get<game::Name>(names.data + sizeof(game::Name))) == fake::packed(stage_key));
    }
}
}

namespace tsuchi {
bool code_site_patched(uint32_t) { return false; }
TSUCHI_Result hook_code_site(TSUCHI_Mod*, uint32_t, void*, uint64_t*, void**) { std::abort(); }
TSUCHI_Result hook_remove(TSUCHI_Mod*, uint64_t) { std::abort(); }
TSUCHI_Result hook_wrap(TSUCHI_Mod*, uint64_t, uint64_t, void*, uint32_t, uint64_t*, void**) { std::abort(); }
}

namespace tsuchi::game {
uint64_t game_context() { return context; }
}

int main() {
    fake::start();
    fake::start_engine();
    const uint64_t root = fake::engine_object(u"Class", 0);
    const uint64_t script_struct = fake::engine_object(u"ScriptStruct", root);
    const uint64_t package = fake::engine_object(u"/Script/Carrot4", root);
    const uint64_t cave_type = fake::engine_object(u"AreaCaveInfo", script_struct);
    const uint64_t floor_type = fake::engine_object(u"AreaCaveFloorInfo", script_struct);
    fake::put(cave_type + t::object::outer, package);
    fake::put<uint32_t>(cave_type + t::struct_type::bytes, t::hub_dandori_cave::size);
    fake::field(cave_type, u"AreaCaveFloorInfos", u"ArrayProperty", t::hub_dandori_cave::floors,
                sizeof(game::ArrayMemory), fake::loose_field(u"StructProperty", t::hub_dandori_floor::size, floor_type));

    const uint64_t scene_class = fake::engine_object(u"GameSceneData", root);
    const uint64_t counts_class = fake::engine_object(u"ActorPlacedNumAsset", root);
    const uint64_t cave = fake::engine_object(u"SD_CaveVS_Quarry", scene_class);
    const uint64_t floor = fake::engine_object(u"SD_CaveVS_Quarry_F00", scene_class);
    const uint64_t counts = fake::engine_object(u"APN_Quarry", counts_class);
    fake::put(floor + t::scene_data::parent, cave);
    fake::put(floor + t::scene_data::counts, counts);
    const uint64_t row = fake::memory(t::hub_dandori_ui_row::size);
    fake::put<int32_t>(row + t::hub_dandori_ui_row::fixed_number, 6);

    const uint64_t story = fake::memory(8), config = fake::memory(0x100), instance = fake::memory(0x100);
    const uint64_t framework = fake::memory(0x200), manager = fake::memory(8), widget = fake::memory(0x100);
    context = fake::memory(0x100);
    fake::put(fake::main_image() + t::data::game_instance, instance);
    fake::put(fake::main_image() + t::data::game_framework, framework);
    fake::put(instance + t::game_instance::story_save, story);
    fake::put(instance + t::game_instance::config_save, config);
    fake::put(framework + t::game_framework::ui, manager);

    stage_key = fake::name(u"CaveVS_Quarry");
    const game::Name floor_key = fake::name(u"CaveVS_Quarry_F00");
    world_key = fake::name(u"Quarry_P");
    stock_key = fake::name(u"CaveVS000");
    stock_record = fake::memory(8);
    stock_ui = fake::memory(8);
    cave_before = stock_cave;
    ui_before = stock_row;
    battle_list_before = stock_names;
    challenge_list_before = stock_names;
    TSUCHI_Mod* mod = mod_create("quarry");
    EXPECT(register_hub_dandori_stage(mod, true, stage_key, floor_key, world_key, cave, floor, row) == TSUCHI_OK);

    const auto open_battle = [widget] { battle_list(reinterpret_cast<void*>(widget)); };
    fake::put<uint8_t>(widget + t::local_battle_stage_menu::mode, 0);
    open_battle();
    expect_names(widget, false, "title battle mode");
    EXPECT(cave_lookup(story, &stage_key) == 0);

    fake::put<uint8_t>(widget + t::local_battle_stage_menu::mode, 1);
    cave_collision = true;
    open_battle();
    expect_names(widget, false, "stock cave collision");
    EXPECT(cave_lookup(story, &stage_key) == stock_record);
    cave_collision = false;
    ui_collision = true;
    open_battle();
    expect_names(widget, false, "stock UI collision");
    EXPECT(ui_lookup(manager, &world_key) == stock_ui);
    ui_collision = false;

    open_battle();
    expect_names(widget, true, "first slot");
    EXPECT(ui_lookup(manager, &world_key) == row);
    const uint64_t first = cave_lookup(story, &stage_key);
    EXPECT(first && cave_lookup(story, &stock_key) == stock_record);
    EXPECT(game::read_or<int32_t>(first + t::hub_dandori_cave::number) == -1);
    const auto floors = array_at(first + t::hub_dandori_cave::floors);
    EXPECT(floors.count == 1 && game::read_or<uint64_t>(floors.data + t::hub_dandori_floor::cave) == first);
    EXPECT(game::read_or<uint64_t>(floors.data + t::hub_dandori_floor::scene) == floor);
    EXPECT(game::read_or<uint64_t>(floors.data + t::hub_dandori_floor::totals) == counts + t::hub_dandori_scene::counts_value);

    fake::put<int32_t>(config + t::config_save::slot, 1);
    EXPECT(cave_lookup(story, &stage_key) == 0);
    open_battle();
    expect_names(widget, true, "second slot");
    const uint64_t second = cave_lookup(story, &stage_key);
    EXPECT(second && second != first);
    fake::put<int32_t>(config + t::config_save::slot, 0);
    EXPECT(cave_lookup(story, &stage_key) == first);

    fake::put(context + t::hub_dandori_scene::context_cave, stage_key);
    mod_stop(mod);
    open_battle();
    expect_names(widget, false, "retired stage");
    EXPECT(cave_lookup(story, &stage_key) == first && ui_lookup(manager, &world_key) == row);
    fake::put(context + t::hub_dandori_scene::context_cave, game::Name{});
    EXPECT(cave_lookup(story, &stage_key) == 0 && ui_lookup(manager, &world_key) == 0);
    return failures != 0;
}
