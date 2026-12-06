// Runs the hub stages against reflected host objects: the story's record of an added stage, the lists that show it
// once the game clears it, and the start that answers the journey's list. The patched game entry points, the
// game's own collectors and the native journey are outside this stand-in.
#include "hub_dandori_stages.cpp"
#include "fake_engine.h"

namespace {
namespace t = tsuchi::game::table;
using namespace tsuchi;

int failures = 0;
#define EXPECT(expression) do { if (!(expression)) { std::printf("%d: %s\n", __LINE__, #expression); ++failures; } } while (0)

constexpr uint32_t kAreaBytes = 0x60, kCavesAt = 0x10;
constexpr uint32_t kCaveValueAt = 8, kCavePair = 8 + 0x118 + 8;
game::Name stock_key{}, stage_key{}, world_key{}, area_key{};
uint64_t story = 0, area = 0, context = 0, stock_ui = 0;

// ---- The game's own pieces, as far as these checks need them ----

uint64_t caves_header() { return area + kCavesAt; }

void* find_area(void*, void* name) {
    return fake::packed(*static_cast<game::Name*>(name)) == fake::packed(area_key) ? reinterpret_cast<void*>(area) : nullptr;
}

void add_pair(void* map, void* property, const void* key, const void* value) {
    const uint64_t header = reinterpret_cast<uint64_t>(map);
    const uint32_t stride = fake::get<uint32_t>(reinterpret_cast<uint64_t>(property) + t::map_property::stride);
    const uint32_t at = fake::get<uint32_t>(reinterpret_cast<uint64_t>(property) + t::map_property::value_offset);
    const uint64_t value_property = fake::get<uint64_t>(reinterpret_cast<uint64_t>(property) + t::map_property::value);
    const int32_t bytes = fake::get<int32_t>(value_property + t::property::element_bytes);
    const int32_t count = fake::get<int32_t>(header + t::row_list::slot_count);
    if (count >= 8) return;
    const uint64_t pair = fake::get<uint64_t>(header + t::row_list::slots) + uint64_t(count) * stride;
    std::memcpy(reinterpret_cast<void*>(pair), key, sizeof(game::Name));
    std::memcpy(reinterpret_cast<void*>(pair + at), value, size_t(bytes));
    fake::put<int32_t>(header + t::row_list::slot_count, count + 1);
    fake::put<int32_t>(header + t::row_list::bit_count, count + 1);
    fake::put<uint32_t>(header + t::row_list::used_bits, (uint32_t(1) << (count + 1)) - 1);
}

uint64_t record_of(game::Name key) {
    const int32_t count = fake::get<int32_t>(caves_header() + t::row_list::slot_count);
    const uint64_t slots = fake::get<uint64_t>(caves_header() + t::row_list::slots);
    for (int32_t i = 0; i < count; ++i)
        if (fake::packed(fake::get<game::Name>(slots + uint64_t(i) * kCavePair)) == fake::packed(key))
            return slots + uint64_t(i) * kCavePair + kCaveValueAt;
    return 0;
}

// The game's battle collector: the stock stage, then every record in the area that the game has cleared.
constexpr uint32_t kCleared = 0xDE;
void stock_names(void* widget) {
    const uint64_t header = reinterpret_cast<uint64_t>(widget) + t::local_battle_stage_menu::names;
    uint64_t data = fake::get<uint64_t>(header + t::array::data);
    if (!data) {
        data = fake::memory(8 * sizeof(game::Name));
        fake::put(header + t::array::data, data);
        fake::put<int32_t>(header + t::array::max, 8);
    }
    int32_t count = 0;
    fake::put(data + sizeof(game::Name) * count++, stock_key);
    const int32_t records = fake::get<int32_t>(caves_header() + t::row_list::slot_count);
    const uint64_t slots = fake::get<uint64_t>(caves_header() + t::row_list::slots);
    for (int32_t i = 0; i < records; ++i)
        if (fake::get<uint8_t>(slots + uint64_t(i) * kCavePair + kCaveValueAt + kCleared))
            fake::put(data + sizeof(game::Name) * count++, fake::get<game::Name>(slots + uint64_t(i) * kCavePair));
    fake::put<int32_t>(header + t::array::count, count);
}

uint64_t stock_row(uint64_t, const void*) { return 0; }

int listed(uint64_t widget, game::Name key) {
    const uint64_t header = widget + t::local_battle_stage_menu::names;
    const uint64_t data = fake::get<uint64_t>(header + t::array::data);
    int found = 0;
    for (int32_t i = 0; i < fake::get<int32_t>(header + t::array::count); ++i)
        found += fake::packed(fake::get<game::Name>(data + sizeof(game::Name) * i)) == fake::packed(key);
    return found;
}

struct Answer { uint64_t journey, level; int32_t base; int calls; } answer{};
void answer_list(void* journey, uint64_t level, int32_t base) {
    answer = {reinterpret_cast<uint64_t>(journey), level, base, answer.calls + 1};
}
int pushed = 0, destroyed = 0;
void queue_push(void*, void*) { ++pushed; }
void destroy_message(void*) { ++destroyed; }
uint64_t hooked_entry = 0;
} // namespace

namespace tsuchi {
bool code_site_patched(uint32_t) { return false; }
TSUCHI_Result hook_code_site(TSUCHI_Mod*, uint32_t, void*, uint64_t*, void**) { std::abort(); }
TSUCHI_Result hook_remove(TSUCHI_Mod*, uint64_t) { std::abort(); }
TSUCHI_Result hook_wrap(TSUCHI_Mod*, uint64_t entry, uint64_t, void*, uint32_t, uint64_t* id, void** original) {
    hooked_entry = entry;
    *id = 1;
    *original = reinterpret_cast<void*>(&queue_push);
    return TSUCHI_OK;
}
bool each_engine_frame(void (*)()) { std::abort(); } // installed with the hooks, which these checks skip
TSUCHI_Result story_area_level(const char* id, char level[10]) {
    if (std::strcmp(id, "Area001_P") && std::strcmp(id, "Area009_P")) return TSUCHI_NOT_FOUND;
    std::memcpy(level, id, 10);
    return TSUCHI_OK;
}
}

namespace tsuchi::game {
uint64_t game_context() { return context; }
}

namespace {
// A map field on a type that has no other fields, with the map's own description.
uint64_t map_field(uint64_t type, const std::u16string& name, int32_t offset, uint64_t value, uint32_t stride, uint32_t at) {
    const uint64_t field = fake::field(type, name, u"MapProperty", offset, t::native_map::size);
    const uint64_t property = fake::memory(0xb0);
    std::memcpy(reinterpret_cast<void*>(property), reinterpret_cast<void*>(field), t::property::size);
    fake::put(type + t::struct_type::properties, property);
    fake::put(property + t::map_property::key, fake::loose_field(u"NameProperty", 8));
    fake::put(property + t::map_property::value, value);
    fake::put<uint32_t>(property + t::map_property::stride, stride);
    fake::put<uint32_t>(property + t::map_property::value_offset, at);
    return property;
}
}

int main() {
    fake::start();
    fake::start_engine();
    const uint64_t root = fake::engine_object(u"Class", 0);
    const uint64_t script_struct = fake::engine_object(u"ScriptStruct", root);
    const uint64_t cave_type = fake::engine_object(u"AreaCaveInfo", script_struct);
    const uint64_t floor_type = fake::engine_object(u"AreaCaveFloorInfo", script_struct);
    const uint64_t area_type = fake::engine_object(u"AreaInfo", script_struct);
    const uint64_t story_type = fake::engine_object(u"StorySave", root);
    fake::put<uint32_t>(cave_type + t::struct_type::bytes, t::hub_dandori_cave::size);
    fake::put<uint32_t>(floor_type + t::struct_type::bytes, t::hub_dandori_floor::size);
    fake::bit_field(cave_type, u"bCleared", kCleared, 0, 0xFF);
    fake::field(cave_type, u"AreaCaveFloorInfos", u"ArrayProperty", t::hub_dandori_cave::floors,
                sizeof(game::ArrayMemory), fake::loose_field(u"StructProperty", t::hub_dandori_floor::size, floor_type));
    map_field(area_type, u"AreaCaveInfos", kCavesAt,
              fake::loose_field(u"StructProperty", t::hub_dandori_cave::size, cave_type), kCavePair, kCaveValueAt);
    map_field(story_type, u"AreaInfos", 0x50, fake::loose_field(u"StructProperty", kAreaBytes, area_type), 8 + kAreaBytes, 8);
    story = fake::engine_object(u"Story", story_type, 0x100);
    area = fake::memory(kAreaBytes);
    fake::put(caves_header() + t::row_list::slots, fake::memory(8 * kCavePair));
    t::fn::story_find_area = find_area;
    t::fn::add_map_pair = add_pair;
    t::fn::stage_menu_answer = answer_list;

    const uint64_t scene_class = fake::engine_object(u"GameSceneData", root);
    const uint64_t counts_class = fake::engine_object(u"ActorPlacedNumAsset", root);
    const uint64_t cave = fake::engine_object(u"SD_CaveVS_Quarry", scene_class);
    const uint64_t floor = fake::engine_object(u"SD_CaveVS_Quarry_F00", scene_class);
    const uint64_t counts = fake::engine_object(u"APN_Quarry", counts_class);
    fake::put(floor + t::scene_data::parent, cave);
    fake::put(floor + t::scene_data::counts, counts);
    const uint64_t row = fake::memory(t::hub_dandori_ui_row::size);
    fake::put<int32_t>(row + t::hub_dandori_ui_row::fixed_number, 6);

    const uint64_t instance = fake::memory(0x100), framework = fake::memory(0x200);
    const uint64_t manager = fake::memory(8), widget = fake::memory(0x100);
    context = fake::memory(0x100);
    fake::put(fake::main_image() + t::data::game_instance, instance);
    fake::put(fake::main_image() + t::data::game_framework, framework);
    fake::put(instance + t::game_instance::story_save, story);
    fake::put(framework + t::game_framework::ui, manager);

    stage_key = fake::name(u"CaveVS_Quarry");
    const game::Name floor_key = fake::name(u"CaveVS_Quarry_F00");
    world_key = fake::name(u"Quarry_P");
    stock_key = fake::name(u"CaveVS000");
    EXPECT(game::name_from_utf8("Area001_P", area_key) == TSUCHI_OK); // as the framework names the area
    stock_ui = fake::memory(8);
    ui_before = stock_row;
    battle_list_before = stock_names;
    challenge_list_before = stock_names;
    hooks_owner = mod_create("tsuchi.self.hub");
    TSUCHI_Mod* mod = mod_create("quarry");
    EXPECT(register_hub_dandori_stage(mod, "quarry", "Area001_P", true, stage_key, floor_key, world_key, cave, floor, row) == TSUCHI_OK);
    EXPECT(register_hub_dandori_stage(mod, "quarry", "Area001_P", true, stage_key, floor_key, world_key, cave, floor, row) == TSUCHI_OK);
    EXPECT(register_hub_dandori_stage(mod, "quarry", "Area002_P", true, stage_key, floor_key, world_key, cave, floor, row) == TSUCHI_BUSY);

    // The title's battle list and Jin's are another kind: nothing is made for them.
    const auto open_battle = [widget] { battle_list(reinterpret_cast<void*>(widget)); };
    fake::put<uint8_t>(widget + t::local_battle_stage_menu::mode, 0);
    open_battle();
    EXPECT(!record_of(stage_key));

    // Corgwin's list: the story gets an uncleared record, and the game does not list it yet.
    fake::put<uint8_t>(widget + t::local_battle_stage_menu::mode, 1);
    open_battle();
    const uint64_t record = record_of(stage_key);
    EXPECT(record && listed(widget, stock_key) == 1 && listed(widget, stage_key) == 0);
    EXPECT(fake::get<uint64_t>(record + t::hub_dandori_cave::scene) == cave);
    EXPECT(fake::get<int32_t>(record + t::hub_dandori_cave::number) == -1);
    EXPECT(fake::get<uint8_t>(record + t::hub_dandori_cave::rule) == kBattleRule);
    EXPECT(fake::get<uint8_t>(record + t::hub_dandori_cave::unlocked) == 0 && fake::get<uint8_t>(record + kCleared) == 0);
    const game::ArrayMemory floors = fake::get<game::ArrayMemory>(record + t::hub_dandori_cave::floors);
    EXPECT(floors.count == 1 && fake::get<uint64_t>(floors.data + t::hub_dandori_floor::cave) == record);
    EXPECT(fake::packed(fake::get<game::Name>(floors.data + t::hub_dandori_floor::name)) == fake::packed(floor_key));
    EXPECT(fake::get<uint64_t>(floors.data + t::hub_dandori_floor::scene) == floor);
    EXPECT(fake::get<uint64_t>(floors.data + t::hub_dandori_floor::totals) == counts + t::hub_dandori_scene::counts_value);
    EXPECT(ui_lookup(manager, &world_key) == row);

    // The game clears it after a win and the record is the only one: the list shows it, and nothing is made twice.
    fake::put<uint8_t>(record + kCleared, 1);
    fake::put<int32_t>(record + t::hub_dandori_cave::number, 7);
    open_battle();
    EXPECT(record_of(stage_key) == record && fake::get<int32_t>(caves_header() + t::row_list::slot_count) == 1);
    EXPECT(listed(widget, stage_key) == 1 && fake::get<uint8_t>(record + kCleared) == 1);
    EXPECT(fake::get<int32_t>(record + t::hub_dandori_cave::number) == -1);

    // The start: the record, the floor's level and the journey's mode.
    game::Name level{};
    uint8_t mode = 0;
    char stage_id[kIdBytes]{};
    bool is_battle = false;
    EXPECT(hub_stage_id("CaveVS_Quarry_F00", stage_id, is_battle) && !strcmp(stage_id, "quarry:quarry") && is_battle);
    EXPECT(hub_stage_id("CaveVS_Quarry", stage_id, is_battle) && !strcmp(stage_id, "quarry:quarry") && is_battle);
    EXPECT(!hub_stage_id("CaveSP001_F00", stage_id, is_battle));
    EXPECT(prepare_hub_stage("quarry:quarry", story, level, mode) == TSUCHI_OK);
    EXPECT(fake::packed(level) == fake::packed(floor_key) && mode == uint8_t(t::constant::travel_mode_battle));
    EXPECT(prepare_hub_stage("quarry:other", story, level, mode) == TSUCHI_NOT_FOUND);
    EXPECT(prepare_hub_stage("quarry", story, level, mode) == TSUCHI_INVALID);

    // The journey's request for the list is answered the way Start answers it, once.
    const uint64_t queue = fake::memory(16), functions = fake::memory(32);
    fake::put(queue, functions);
    fake::put(context + t::game_context::dialogs, queue);
    const uint64_t message_table = fake::main_image() + t::data::stage_menu_message_table;
    fake::code().push_back(reinterpret_cast<uint64_t>(&destroy_message));
    fake::put(message_table + uint64_t(t::stage_menu_message_table::destroy), &destroy_message);
    const uint64_t message = fake::memory(0x100), outer = fake::memory(t::flow_stage::size), journey = fake::memory(t::flow_stage::size);
    fake::put(message, message_table);
    fake::put<uint8_t>(message + t::stage_menu_message::mode, mode);
    const uint64_t flows = fake::memory(t::flow_stage::size);
    fake::put(context + t::game_context::flow, flows);
    fake::put(flows + t::flow_stage::child, outer);
    fake::put(outer + t::flow_stage::name, fake::name(u"Story"));
    fake::put(outer + t::flow_stage::child, journey);
    fake::put(journey + t::flow_stage::name, fake::name(u"FastTravel"));
    EXPECT(expect_hub_stage(level, mode) == TSUCHI_OK);
    EXPECT(hooked_entry == functions + uint64_t(t::request_queue_table::push));
    push(reinterpret_cast<void*>(queue), reinterpret_cast<void*>(message));
    EXPECT(answer.calls == 1 && answer.journey == journey && answer.level == fake::packed(floor_key) && answer.base == -1);
    EXPECT(destroyed == 1 && pushed == 0);
    push(reinterpret_cast<void*>(queue), reinterpret_cast<void*>(message));
    EXPECT(answer.calls == 1 && pushed == 1);

    // Another journey's mode, or an answer that lapsed, leaves the list to the game.
    EXPECT(expect_hub_stage(level, uint8_t(t::constant::travel_mode_challenge)) == TSUCHI_OK);
    push(reinterpret_cast<void*>(queue), reinterpret_cast<void*>(message));
    EXPECT(answer.calls == 1 && pushed == 2);
    EXPECT(expect_hub_stage(level, mode) == TSUCHI_OK);
    for (uint32_t i = 0; i < kAnswerFrames; ++i) lapse(); // each engine frame
    push(reinterpret_cast<void*>(queue), reinterpret_cast<void*>(message));
    EXPECT(answer.calls == 1 && pushed == 3 && destroyed == 1);

    // A stage whose area the story has no record of yet waits for it.
    const game::Name other_key = fake::name(u"CaveVS_Pit");
    const uint64_t other_row = fake::memory(t::hub_dandori_ui_row::size);
    fake::put<int32_t>(other_row + t::hub_dandori_ui_row::fixed_number, 7);
    const uint64_t pit = fake::engine_object(u"SD_CaveVS_Pit", scene_class);
    const uint64_t pit_floor = fake::engine_object(u"SD_CaveVS_Pit_F00", scene_class);
    fake::put(pit_floor + t::scene_data::parent, pit);
    fake::put(pit_floor + t::scene_data::counts, counts);
    EXPECT(register_hub_dandori_stage(mod, "pit", "Area009_P", true, other_key, fake::name(u"CaveVS_Pit_F00"),
                                      fake::name(u"Pit_P"), pit, pit_floor, other_row) == TSUCHI_OK);
    EXPECT(prepare_hub_stage("quarry:pit", story, level, mode) == TSUCHI_NOT_READY);

    // A stage that starts unlocked: the record made for it is cleared, so Corgwin lists it before any win. One made
    // already keeps what the save says, whatever the stage starts as.
    const game::Name open_key = fake::name(u"CaveVS_Open");
    const uint64_t open_row = fake::memory(t::hub_dandori_ui_row::size);
    fake::put<int32_t>(open_row + t::hub_dandori_ui_row::fixed_number, 8);
    const uint64_t open_cave = fake::engine_object(u"SD_CaveVS_Open", scene_class);
    const uint64_t open_floor = fake::engine_object(u"SD_CaveVS_Open_F00", scene_class);
    fake::put(open_floor + t::scene_data::parent, open_cave);
    fake::put(open_floor + t::scene_data::counts, counts);
    EXPECT(register_hub_dandori_stage(mod, "open", "Area001_P", true, open_key, fake::name(u"CaveVS_Open_F00"),
                                      fake::name(u"Open_P"), open_cave, open_floor, open_row, true) == TSUCHI_OK);
    open_battle();
    const uint64_t open_record = record_of(open_key);
    EXPECT(open_record && fake::get<uint8_t>(open_record + kCleared) == 1 && listed(widget, open_key) == 1);
    EXPECT(fake::get<int32_t>(open_record + t::hub_dandori_cave::number) == -1);
    fake::put<uint8_t>(open_record + kCleared, 0); // as a save could have it
    open_battle();
    EXPECT(record_of(open_key) == open_record && fake::get<uint8_t>(open_record + kCleared) == 0 && listed(widget, open_key) == 0);
    EXPECT(listed(widget, stage_key) == 1);

    // After the mod stops its record stays with its progress, and the list leaves it out.
    mod_stop(mod);
    open_battle();
    EXPECT(record_of(stage_key) == record && fake::get<uint8_t>(record + kCleared) == 1);
    EXPECT(listed(widget, stock_key) == 1 && listed(widget, stage_key) == 0);
    EXPECT(ui_lookup(manager, &world_key) == 0);
    EXPECT(prepare_hub_stage("quarry:quarry", story, level, mode) == TSUCHI_NOT_FOUND);
    EXPECT(!hub_stage_id("CaveVS_Quarry_F00", stage_id, is_battle));
    // Through the match the stage was in, the game still finds its UI row.
    fake::put(context + t::hub_dandori_scene::context_cave, stage_key);
    EXPECT(ui_lookup(manager, &world_key) == row);
    return failures != 0;
}
