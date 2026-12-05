#include "hub_dandori_stages.h"

#include <string.h>

#include "engine_call.h"
#include "flow.h"
#include "frame.h"
#include "game.h"
#include "hooks.h"
#include "ids.h"
#include "new_maps.h"
#include "objects.h"
#include "pikmin_native.h"
#include "reflect.h"
#include "registry.h"

namespace tsuchi {
namespace {

namespace t = game::table;

constexpr uint32_t kMaxStages = 64;
constexpr int32_t kMaxMenuNames = 128;
constexpr uint8_t kChallengeRule = 4, kBattleRule = 6;
constexpr int32_t kStockChallenges = 12, kStockBattles = 6;
constexpr uint8_t kBattleMenu = 1, kChallengeMenu = 3;   // the list's mode byte: Corgwin's and Jin's
constexpr char kAddedBattle[] = "CaveVS_", kAddedChallenge[] = "CaveSP_";
// How long a journey has to ask for its list before an expected answer lapses: a few seconds at any frame rate.
constexpr uint32_t kAnswerFrames = 600;
// The game is never in this many stages one within another.
constexpr uint32_t kDeepestStage = 64;

const Kind kStage{"new_stages.hub"};
game::ClassRef scene_class{"GameSceneData"};
game::ClassRef counts_class{"ActorPlacedNumAsset"};

struct Stage {
    TSUCHI_Mod* mod = nullptr;
    char author[kModIdBytes]{};
    char id[kIdBytes]{};      // in the author's manifest
    char area[kIdBytes]{};    // whose story record holds the stage's cave record
    game::Name key{}, floor_key{}, world_key{};
    uint64_t cave_scene = 0, floor_scene = 0, ui_row = 0;
    int32_t fixed_number = -1;
    bool battle = false;
    bool unlocked = false; // a record made for it starts cleared, so the hub lists it at once
};

// The game caches scene and floor pointers through a match and its return flow.
// Retire a stage by hiding it from subsequent menus and keep its storage alive.
Stage stages[kMaxStages]{};
uint32_t stage_count = 0;
TSUCHI_Mod* hooks_owner = nullptr; // the framework: the queue hook is its own

decltype(t::slot::hub_dandori_battle_list)::Function battle_list_before = nullptr;
decltype(t::slot::hub_dandori_challenge_list)::Function challenge_list_before = nullptr;
decltype(t::code_site::hub_dandori_ui_lookup)::Function ui_before = nullptr;
decltype(t::request_queue_table::push)::Function push_before = nullptr;
uint64_t push_hook = 0;

// The answer the next journey to a Dandori stage gets in place of its list.
struct Expected {
    game::Name level{};
    uint8_t mode = 0;
    uint32_t frames = 0; // left before it lapses; 0 when nothing is expected
} expected;

uint64_t packed(game::Name name) {
    return uint64_t(name.index) | (uint64_t(name.number) << 32);
}

uint64_t story_save() {
    const uint64_t instance = game::global<uint64_t>(t::data::game_instance);
    const uint64_t story = instance ? game::read_or<uint64_t>(instance + t::game_instance::story_save) : 0;
    return story && game::live(story) ? story : 0;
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

// The stage's scenes and UI row are there for the game: while its mod runs, and through the match it is in.
bool usable(const Stage& stage) {
    return (active(stage) || current_cave(stage)) &&
           game::from_handle(stage.cave_scene) && game::from_handle(stage.floor_scene) &&
           game::readable(stage.ui_row, t::hub_dandori_ui_row::size);
}

void retire(void* context, uint64_t) { static_cast<Stage*>(context)->mod = nullptr; }

// The struct a map keeps as its values, from the map's description.
uint64_t value_type(const game::Place& map) {
    const uint64_t property = game::read_or<uint64_t>(map.property + t::map_property::value);
    uint8_t probe = 0;
    uint64_t type = 0, base = 0;
    return property && game::struct_at({reinterpret_cast<uint64_t>(&probe), property, false}, type, base) == TSUCHI_OK
        ? type : 0;
}

// The cave map of the area that holds the stage's record. TSUCHI_NOT_READY while the story has no record of it.
TSUCHI_Result caves_of(uint64_t story, const Stage& stage, game::Place& caves) {
    if (!t::bound(t::fn::story_find_area)) return TSUCHI_UNSUPPORTED;
    char level[10];
    TSUCHI_Result result = story_area_level(stage.area, level);
    if (result != TSUCHI_OK) return TSUCHI_NOT_READY; // a map of a mod's own that is not running or not given yet
    game::Name name{};
    result = game::name_from_utf8(level, name);
    if (result != TSUCHI_OK) return result;
    const uint64_t area = reinterpret_cast<uint64_t>(t::fn::story_find_area(reinterpret_cast<void*>(story), &name));
    if (!area) return TSUCHI_NOT_READY;
    game::Place areas{};
    result = game::find_place(game::type_of(story), story, "AreaInfos", areas);
    if (result != TSUCHI_OK) return result;
    const uint64_t type = value_type(areas);
    return type ? game::find_place(type, area, "AreaCaveInfos", caves) : TSUCHI_INVALID;
}

// Gives the record what the game's own setup gives a cave's: its scene, its rule and its one floor. The record's
// progress is the game's: whether it is cleared, its scores and its counts are left as they are.
bool fill_record(const Stage& stage, uint64_t type, uint64_t record) {
    const uint64_t cave_scene = game::from_handle(stage.cave_scene);
    const uint64_t floor_scene = game::from_handle(stage.floor_scene);
    const uint64_t count_asset = floor_scene ? game::read_or<uint64_t>(floor_scene + t::scene_data::counts) : 0;
    if (!cave_scene || !count_asset || !game::live(count_asset) || !game::is_a(count_asset, counts_class)) return false;
    game::Place floors{};
    game::ArrayMemory array{};
    if (game::find_place(type, record, "AreaCaveFloorInfos", floors) != TSUCHI_OK ||
        floors.address != record + t::hub_dandori_cave::floors) return false;
    const uint64_t inner = game::read_or<uint64_t>(floors.property + t::property::inner);
    if (!inner || game::read_or<uint32_t>(inner + t::property::element_bytes) != t::hub_dandori_floor::size ||
        game::array_of(floors, array) != TSUCHI_OK) return false;
    if (array.count != 1 && (game::resize(floors, 1) != TSUCHI_OK || game::array_of(floors, array) != TSUCHI_OK))
        return false;
    return array.count == 1 && game::writable(array.data, t::hub_dandori_floor::size) &&
           game::write(record + t::hub_dandori_cave::scene, cave_scene) &&
           game::write<int32_t>(record + t::hub_dandori_cave::number, -1) &&
           game::write<uint8_t>(record + t::hub_dandori_cave::rule, stage.battle ? kBattleRule : kChallengeRule) &&
           game::write<int32_t>(record + t::hub_dandori_cave::total_floors, 1) &&
           game::write<int32_t>(record + t::hub_dandori_cave::floor_number, 1) &&
           game::write(array.data + t::hub_dandori_floor::cave, record) &&
           game::write(array.data + t::hub_dandori_floor::name, stage.floor_key) &&
           game::write(array.data + t::hub_dandori_floor::scene, floor_scene) &&
           game::write<uint64_t>(array.data + t::hub_dandori_floor::totals, count_asset + t::hub_dandori_scene::counts_value);
}

// The stage's cave record in the story and the struct it is, made first when `make` asks and the story has none.
TSUCHI_Result find_record(const Stage& stage, uint64_t story, bool make, uint64_t& type, uint64_t& record) {
    if (!story) return TSUCHI_NOT_READY;
    game::Place caves{};
    TSUCHI_Result result = caves_of(story, stage, caves);
    if (result != TSUCHI_OK) return result;
    type = value_type(caves);
    const uint32_t bytes = uint32_t(t::hub_dandori_cave::size);
    if (!type || game::read_or<uint32_t>(type + t::struct_type::bytes) != bytes) return TSUCHI_INVALID;
    result = native_map_value(caves, &stage.key, sizeof stage.key, bytes, record);
    if (result != TSUCHI_NOT_FOUND || !make) return result;
    const auto initialize = game::method(type, t::struct_vtable::initialize);
    const auto destroy = game::method(type, t::struct_vtable::destroy);
    if (!initialize || !destroy) return TSUCHI_INVALID;
    void* cell = game::engine_memory(bytes);
    if (!cell) return TSUCHI_NO_MEMORY;
    memset(cell, 0, bytes);
    initialize(reinterpret_cast<void*>(type), cell, 1); // uncleared, as the game makes any cave's
    result = TSUCHI_OK;
    // A stage that starts unlocked is listed as one the player has won, with no score yet.
    // A record that cannot be marked so is not made, and the next list tries again.
    if (stage.unlocked) {
        game::Place cleared{};
        result = game::find_place(type, reinterpret_cast<uint64_t>(cell), "bCleared", cleared);
        // A native bool's mask is the whole byte: the game's result writes 1 there, and so does this.
        const uint8_t mask = game::read_or<uint8_t>(cleared.property + t::property::bool_field_mask);
        if (result == TSUCHI_OK)
            result = mask == 0xFF ? game::write<uint8_t>(cleared.address + game::read_or<uint8_t>(cleared.property + t::property::bool_byte), 1)
                                        ? TSUCHI_OK : TSUCHI_NOT_READY
                                  : game::write_value(cleared, game::boolean_value(true));
    }
    if (result == TSUCHI_OK) result = native_map_put_at(caves, &stage.key, sizeof stage.key, cell, bytes);
    destroy(reinterpret_cast<void*>(type), cell, 1);
    game::release_engine_memory(cell);
    return result == TSUCHI_OK ? native_map_value(caves, &stage.key, sizeof stage.key, bytes, record) : result;
}

// Every running stage's record, made where missing, then given its stage's scenes: a save can be loaded before a
// mod's scenes are. The records are filled after all are made, as making one can move the others.
void ready_records() {
    const uint64_t story = story_save();
    uint64_t type = 0, record = 0;
    for (uint32_t i = 0; i < stage_count; ++i)
        if (active(stages[i]) && usable(stages[i])) find_record(stages[i], story, true, type, record);
    for (uint32_t i = 0; i < stage_count; ++i)
        if (active(stages[i]) && usable(stages[i]) && find_record(stages[i], story, false, type, record) == TSUCHI_OK)
            fill_record(stages[i], type, record);
}

// Added caves' rows of the cave table, which the game looks up by the cave's key as it does a hub stage's.
struct CaveRow {
    TSUCHI_Mod* mod = nullptr;
    game::Name key{};
    uint64_t ui_row = 0;
};
constexpr uint32_t kMaxCaveRows = 64;
CaveRow cave_rows[kMaxCaveRows]{};
uint32_t cave_row_count = 0;
const Kind kCaveRow{"new_caves.ui_row"};
void retire_cave_row(void* context, uint64_t) { static_cast<CaveRow*>(context)->mod = nullptr; }

uint64_t ui_lookup(uint64_t manager, const void* key) {
    const uint64_t stock = ui_before(manager, key);
    if (stock || (!stage_count && !cave_row_count) || !key || !on_game_thread() || manager != ui_manager()) return stock;
    const uint64_t wanted = packed(*static_cast<const game::Name*>(key));
    for (uint32_t i = 0; i < stage_count; ++i) {
        const Stage& stage = stages[i];
        if ((wanted == packed(stage.world_key) || wanted == packed(stage.key)) && usable(stage))
            return stage.ui_row;
    }
    for (uint32_t i = 0; i < cave_row_count; ++i)
        if (packed(cave_rows[i].key) == wanted && cave_rows[i].mod && mod_usable(cave_rows[i].mod) &&
            game::readable(cave_rows[i].ui_row, t::hub_dandori_ui_row::size))
            return cave_rows[i].ui_row;
    return 0;
}

// True for a name a mod's stage of this kind would have, which no running stage supplies: a record a stopped or
// removed mod left in the save. The game cannot show it without the mod's scene and UI row.
bool absent_stage(game::Name name, bool battle) {
    char text[game::kNameBytes];
    const char* prefix = battle ? kAddedBattle : kAddedChallenge;
    const size_t length = strlen(prefix);
    if (!game::name_text(name, text, sizeof text) || strlen(text) < length || memcmp(text, prefix, length)) return false;
    for (uint32_t i = 0; i < stage_count; ++i)
        if (packed(stages[i].key) == packed(name) && stages[i].battle == battle && usable(stages[i])) return false;
    return true;
}

bool list_mode(void* widget, bool battle) {
    return widget && game::read_or<uint8_t>(reinterpret_cast<uint64_t>(widget) + t::local_battle_stage_menu::mode) ==
                         (battle ? kBattleMenu : kChallengeMenu);
}

// After: the names of stages no running mod supplies leave the list.
void drop_absent(void* widget, bool battle) {
    const uint64_t header = reinterpret_cast<uint64_t>(widget) + t::local_battle_stage_menu::names;
    const uint64_t data = game::read_or<uint64_t>(header + t::array::data);
    const int32_t count = game::read_or<int32_t>(header + t::array::count, -1);
    if (!data || count <= 0 || count > kMaxMenuNames) return;
    game::Name names[kMaxMenuNames];
    if (!game::read_bytes(data, names, sizeof(game::Name) * count)) return;
    int32_t kept = 0;
    for (int32_t i = 0; i < count; ++i)
        if (!absent_stage(names[i], battle)) names[kept++] = names[i];
    if (kept != count && game::write_bytes(data, names, sizeof(game::Name) * kept))
        game::write(header + t::array::count, kept);
}

void hub_list(void* widget, bool battle, decltype(battle_list_before) before) {
    const bool ours = on_game_thread() && list_mode(widget, battle);
    if (ours && stage_count) ready_records(); // before the game collects the cleared stages
    before(widget);
    if (ours) drop_absent(widget, battle);
}

void battle_list(void* widget) { hub_list(widget, true, battle_list_before); }
void challenge_list(void* widget) { hub_list(widget, false, challenge_list_before); }

// The innermost journey the game is on: the stage whose step asked for the list.
uint64_t journey_stage() {
    const uint64_t context = game::game_context();
    const uint64_t root = context ? game::read_or<uint64_t>(context + t::game_context::flow) : 0;
    uint64_t stage = root ? game::read_or<uint64_t>(root + t::flow_stage::child) : 0, journey = 0;
    for (uint32_t depth = 0; stage && depth < kDeepestStage; ++depth) {
        game::Name name{};
        char text[game::kNameBytes];
        if (!game::readable(stage, t::flow_stage::size) || !game::read(stage + t::flow_stage::name, name)) return 0;
        if (game::name_text(name, text, sizeof text) && !strcmp(text, t::name::stage_travel)) journey = stage;
        stage = game::read_or<uint64_t>(stage + t::flow_stage::child);
    }
    return journey;
}

// The game's queue for requests to show something. The journey to a Dandori stage asks for Jin's or Corgwin's
// list here. An expected journey gets its answer the way Start in the list gives it, and the list never opens.
void push(void* queue, void* message) {
    const uint64_t asked = reinterpret_cast<uint64_t>(message);
    if (expected.frames && on_game_thread() && asked &&
        game::read_or<uint64_t>(asked) == game::main_base() + t::data::stage_menu_message_table &&
        game::read_or<uint8_t>(asked + t::stage_menu_message::mode) == expected.mode) {
        const uint64_t journey = journey_stage();
        const auto destroy = game::method(asked, t::stage_menu_message_table::destroy);
        if (journey && destroy) {
            const uint64_t level = packed(expected.level);
            expected = Expected{};
            t::fn::stage_menu_answer(reinterpret_cast<void*>(journey), level, -1);
            destroy(message);
            return;
        }
    }
    push_before(queue, message);
}

void lapse() {
    if (expected.frames && !--expected.frames) expected = Expected{};
}

bool start_supported() {
    return t::present(t::data::stage_menu_message_table) && t::present(t::stage_menu_message::mode) &&
           t::present(t::stage_menu_message_table::destroy.offset) && t::present(t::travel_request::mode) &&
           t::bound(t::fn::stage_menu_answer);
}

// The hook on the queue's function, put on the first time a stage is expected, as the queue is made with the game.
// It stays for the process and lets everything else through.
TSUCHI_Result hook_queue() {
    if (push_before) return TSUCHI_OK;
    const uint64_t context = game::game_context();
    const uint64_t queue = context ? game::read_or<uint64_t>(context + t::game_context::dialogs) : 0;
    const uint64_t functions = queue ? game::read_or<uint64_t>(queue) : 0;
    if (!functions || !hooks_owner) return TSUCHI_NOT_READY;
    void* original = nullptr;
    const TSUCHI_Result result = hook_wrap(hooks_owner, functions + uint64_t(t::request_queue_table::push), 0,
                                           reinterpret_cast<void*>(&push), 0, &push_hook, &original);
    if (result == TSUCHI_OK) push_before = reinterpret_cast<decltype(push_before)>(original);
    return result;
}

} // namespace

TSUCHI_Result ensure_hub_dandori_stage_menu(TSUCHI_Mod* framework) {
    if (challenge_list_before) return TSUCHI_OK;
    if (!t::present(t::hub_dandori_cave::size) || !t::present(t::hub_dandori_floor::size) ||
        !t::present(t::hub_dandori_ui_row::size) ||
        !t::present(t::slot::hub_dandori_battle_list.table) ||
        !t::present(t::slot::hub_dandori_challenge_list.table) ||
        !t::present(t::local_battle_stage_menu::mode) || !t::present(t::local_battle_stage_menu::names) ||
        !t::bound(t::fn::story_find_area) || !t::bound(t::fn::add_map_pair) ||
        !code_site_patched(t::code_site::hub_dandori_ui_lookup.number)) return TSUCHI_UNSUPPORTED;

    uint64_t ui = 0, battle = 0, challenge = 0;
    TSUCHI_Result result = hook_site(framework, t::code_site::hub_dandori_ui_lookup, ui_lookup, &ui_before, &ui);
    if (result == TSUCHI_OK)
        result = hook_slot(framework, t::slot::hub_dandori_battle_list, battle_list,
                           &battle_list_before, kHookNeedsStock, &battle);
    if (result == TSUCHI_OK)
        result = hook_slot(framework, t::slot::hub_dandori_challenge_list, challenge_list,
                           &challenge_list_before, kHookNeedsStock, &challenge);
    if (result == TSUCHI_OK && !each_engine_frame(lapse)) result = TSUCHI_NO_MEMORY;
    if (result != TSUCHI_OK) {
        if (challenge) hook_remove(framework, challenge);
        if (battle) hook_remove(framework, battle);
        if (ui) hook_remove(framework, ui);
        challenge_list_before = nullptr;
        battle_list_before = nullptr;
        ui_before = nullptr;
        return result;
    }
    hooks_owner = framework;
    return TSUCHI_OK;
}

TSUCHI_Result register_cave_ui_row(TSUCHI_Mod* mod, game::Name key, uint64_t ui_row) {
    if (!mod_usable(mod) || !key.index || !ui_row || !game::readable(ui_row, t::hub_dandori_ui_row::size)) return TSUCHI_INVALID;
    if (!challenge_list_before) return TSUCHI_NOT_READY;
    CaveRow* reuse = nullptr;
    for (uint32_t i = 0; i < cave_row_count; ++i)
        if (packed(cave_rows[i].key) == packed(key)) {
            if (cave_rows[i].mod && cave_rows[i].mod != mod && mod_usable(cave_rows[i].mod)) return TSUCHI_BUSY;
            reuse = &cave_rows[i];
        }
    if (!reuse && cave_row_count == kMaxCaveRows) return TSUCHI_CAPACITY;
    CaveRow& row = reuse ? *reuse : cave_rows[cave_row_count];
    const TSUCHI_Result result = own(mod, kCaveRow, packed(key), retire_cave_row, &row, true);
    if (result != TSUCHI_OK) return result;
    if (!reuse) ++cave_row_count;
    row.key = key, row.ui_row = ui_row, row.mod = mod;
    return TSUCHI_OK;
}

TSUCHI_Result register_hub_dandori_stage(TSUCHI_Mod* mod, const char* id, const char* area, bool battle,
                                        game::Name key, game::Name floor_key, game::Name world_key,
                                        uint64_t cave_scene, uint64_t floor_scene, uint64_t ui_row, bool unlocked) {
    if (!mod_usable(mod) || !id || !area || strlen(id) >= kIdBytes || strlen(area) >= kIdBytes ||
        !key.index || !floor_key.index || !world_key.index || !ui_row)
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
                (active(stage) && stage.battle == battle && stage.fixed_number == number) ||
                (active(stage) && !strcmp(stage.author, mod_id(mod)) && !strcmp(stage.id, id))) return TSUCHI_BUSY;
            continue;
        }
        if (strcmp(stage.author, mod_id(mod)) || strcmp(stage.id, id) || strcmp(stage.area, area) ||
            stage.battle != battle || stage.cave_scene != cave_handle || stage.floor_scene != floor_handle ||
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
        memcpy(stage.id, id, strlen(id) + 1);
        memcpy(stage.area, area, strlen(area) + 1);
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
    stage.unlocked = unlocked; // a restarted mod may say otherwise: it only decides records made from now on
    stage.mod = mod;
    return TSUCHI_OK;
}

TSUCHI_Result prepare_hub_stage(const char* id, uint64_t story, game::Name& level, uint8_t& mode) {
    char author[kModIdBytes];
    const char* name = nullptr;
    if (!id || !id_split(id, author, &name)) return TSUCHI_INVALID;
    for (uint32_t i = 0; i < stage_count; ++i) {
        const Stage& stage = stages[i];
        if (strcmp(stage.author, author) || strcmp(stage.id, name) || !active(stage)) continue;
        if (!start_supported()) return TSUCHI_UNSUPPORTED;
        if (!usable(stage)) return TSUCHI_NOT_FOUND;
        uint64_t type = 0, record = 0;
        TSUCHI_Result result = find_record(stage, story, true, type, record);
        if (result != TSUCHI_OK) return result;
        ready_records();
        result = find_record(stage, story, false, type, record);
        if (result != TSUCHI_OK) return result;
        if (!fill_record(stage, type, record)) return TSUCHI_INVALID;
        level = stage.floor_key; // the floor scene's key, which the game opens as Start does
        mode = uint8_t(stage.battle ? t::constant::travel_mode_battle : t::constant::travel_mode_challenge);
        return TSUCHI_OK;
    }
    return TSUCHI_NOT_FOUND;
}

TSUCHI_Result find_hub_stage(const char* id, bool& battle) {
    char author[kModIdBytes];
    const char* name = nullptr;
    if (!id || !id_split(id, author, &name)) return TSUCHI_INVALID;
    for (uint32_t i = 0; i < stage_count; ++i) {
        const Stage& stage = stages[i];
        if (strcmp(stage.author, author) || strcmp(stage.id, name) || !active(stage)) continue;
        if (!usable(stage)) return TSUCHI_NOT_FOUND;
        battle = stage.battle;
        return TSUCHI_OK;
    }
    return TSUCHI_NOT_FOUND;
}

bool hub_stage_id(const char* key, char id[kIdBytes], bool& battle) {
    if (!key || !*key) return false;
    for (uint32_t i = 0; i < stage_count; ++i) {
        const Stage& stage = stages[i];
        if (!active(stage) || !usable(stage)) continue;
        if (!game::name_is(stage.floor_key, key) && !game::name_is(stage.key, key)) continue;
        const size_t author = strlen(stage.author), name = strlen(stage.id);
        if (author + 1 + name >= kIdBytes) return false;
        memcpy(id, stage.author, author);
        id[author] = ':';
        memcpy(id + author + 1, stage.id, name + 1);
        battle = stage.battle;
        return true;
    }
    return false;
}

void forget_hub_stage() { expected = Expected{}; }

TSUCHI_Result expect_hub_stage(game::Name level, uint8_t mode) {
    if (!start_supported()) return TSUCHI_UNSUPPORTED;
    const TSUCHI_Result hooked = hook_queue();
    if (hooked != TSUCHI_OK) return hooked;
    expected = Expected{level, mode, kAnswerFrames};
    return TSUCHI_OK;
}

} // namespace tsuchi
