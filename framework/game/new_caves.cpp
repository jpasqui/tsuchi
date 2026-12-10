// Story caves that mods add: the "new_caves" section of a manifest (docs/internals/added-maps.md). A cave is a scene,
// SD_<key>, under SD_Cave, and a floor scene for each floor, SD_<key>_F00 and on. Tsuchi puts them in the game's
// list of scenes, gives the cave its name and its row of the cave table, and adds the cave's record to the story
// when a world of the story loads. Entrances and holes are the mod's levels' own actors.
#include "new_caves.h"

#include <string.h>

#include "content_path.h"
#include "engine_call.h"
#include "flow.h"
#include "frame.h"
#include "game.h"
#include "host.h"
#include "hub_dandori_stages.h"
#include "ids.h"
#include "json.h"
#include "map_tools.h"
#include "manifest_backends.h"
#include "mods.h"
#include "new_maps.h"
#include "objects.h"
#include "pikmin_native.h"
#include "reflect.h"
#include "registry.h"
#include "text.h"

namespace tsuchi {
namespace {

namespace t = game::table;

constexpr char kHubArea[] = "Area500_P";      // where a cave's record is unless the mod names a map of its own
constexpr char kKeyPrefix[] = "Cave_";
constexpr uint32_t kMostFloors = 16, kMaxCaves = 64, kCavesPerMap = 7, kKeyBytes = 48, kPictures = 3;
// The pictures of a story cave's screen: a row of this table under the cave's key, three textures.
constexpr char kPicturesTable[] = "/Game/Carrot4/Core/UI/DT_UICaveInfoItem_2048_512_Table.DT_UICaveInfoItem_2048_512_Table";
constexpr char kPicturesFrom[] = "Cave011";
const Kind kCave{"new_caves.cave"};
game::ClassRef data_table_class{"DataTable"};
game::ClassRef script_struct_class{"ScriptStruct"};
game::ClassRef counts_class{"ActorPlacedNumAsset"};

TSUCHI_Mod* framework = nullptr;

struct Cave {
    TSUCHI_Mod* mod = nullptr;
    char area[kIdBytes]{};   // whose story record holds the cave's record, as story.travel takes an area
    game::Name key{};
    uint64_t scenes[kMostFloors + 1]{}; // handles: the cave's scene, then each floor's
    game::Name floor_keys[kMostFloors]{};
    uint32_t floors = 0;
    uint64_t ui_row = 0; // its row of a cooked UICaveInfoTable, or 0
};
// The game keeps a cave's scenes through its levels and the trip back, so a stopped mod's cave keeps its storage.
Cave caves[kMaxCaves]{};
uint32_t cave_count = 0;
uint64_t world_seen = 0;
unsigned records_made = 0;

uint64_t packed(game::Name name) { return uint64_t(name.index) | (uint64_t(name.number) << 32); }

bool text_value(const Json* value) { return value && value->kind == Json::Kind::text && value->bytes && strlen(value->text) == value->bytes; }

bool problem_of(Text& problem, const Json& entry, const char* why) {
    maps::join(problem, "\"new_caves\": ", entry.name ? entry.name : "", ": ", why);
    return false;
}

const char* object_name(const char* path) {
    content_path::Parts parts;
    return content_path::split(path, parts) ? parts.object : nullptr;
}

bool has_colon(const char* text) {
    for (; *text; ++text)
        if (*text == ':') return true;
    return false;
}

bool only_keys(const Json& object, const char* const* known, uint32_t count) {
    for (const Json* member = object.first; member; member = member->next) {
        bool found = false;
        for (uint32_t i = 0; i < count && !found; ++i) found = !strcmp(member->name, known[i]);
        if (!found) return false;
    }
    return true;
}

bool object_path(const Json* value) { return text_value(value) && !content_path::wrong(value->text, value->bytes, content_path::Names::object); }
bool package_path(const Json* value) { return text_value(value) && !content_path::wrong(value->text, value->bytes, content_path::Names::package); }

// The cave's key from its scene's object name: SD_Cave_<letters, digits and _>.
bool cave_key(const Json& entry, char (&key)[kKeyBytes]) {
    const Json* scene = entry.find("scene");
    if (!object_path(scene)) return false;
    const char* name = object_name(scene->text);
    const size_t size = name ? strlen(name) : 0, prefix = sizeof kKeyPrefix - 1;
    if (size <= 3 + prefix || size - 3 >= sizeof key || memcmp(name, "SD_", 3) || memcmp(name + 3, kKeyPrefix, prefix)) return false;
    for (const char* c = name + 3 + prefix; *c; ++c)
        if (!((*c >= 'A' && *c <= 'Z') || (*c >= 'a' && *c <= 'z') || (*c >= '0' && *c <= '9') || *c == '_')) return false;
    memcpy(key, name + 3, size - 2);
    return true;
}

bool well_formed(const Json& section, Text& problem) {
    if (section.kind != Json::Kind::object || !section.count) {
        problem.set("\"new_caves\" is an object with at least one cave");
        return false;
    }
    for (const Json* entry = section.first; entry; entry = entry->next) {
        if (!valid_mod_id(entry->name) || entry->kind != Json::Kind::object)
            return problem_of(problem, *entry, "give the cave a short ID and an object of its settings");
        static const char* const keys[] = {"name", "scene", "floors", "ui", "area", "pictures"};
        if (!only_keys(*entry, keys, sizeof keys / sizeof keys[0]))
            return problem_of(problem, *entry, "has a key the framework does not know");
        const Json* name = entry->find("name");
        size_t units = 0;
        if (!text_value(name) || !game::utf8_to_units(name->text, nullptr, 0, units) || units > 160)
            return problem_of(problem, *entry, "\"name\" is the cave's name, up to 160 characters");
        char key[kKeyBytes];
        if (!cave_key(*entry, key))
            return problem_of(problem, *entry, "\"scene\" is the cave's scene, an object named SD_Cave_ and letters, digits or _");
        const Json* floors = entry->find("floors");
        if (!floors || floors->kind != Json::Kind::list || !floors->count || floors->count > kMostFloors)
            return problem_of(problem, *entry, "\"floors\" lists one to sixteen floors, each with its \"scene\" and \"world\"");
        for (const Json* floor = floors->first; floor; floor = floor->next)
            if (floor->kind != Json::Kind::object || floor->count != 2 || !object_path(floor->find("scene")) || !package_path(floor->find("world")))
                return problem_of(problem, *entry, "each floor has its \"scene\", an object path, and its \"world\", a package path");
        if (const Json* ui = entry->find("ui"))
            if (ui->kind != Json::Kind::object || ui->count != 2 || !object_path(ui->find("table")) || !text_value(ui->find("row")))
                return problem_of(problem, *entry, "\"ui\" gives a cooked UI table's object path and row");
        if (const Json* pictures = entry->find("pictures")) {
            bool right = pictures->kind == Json::Kind::list && pictures->count >= 1 && pictures->count <= kPictures;
            for (const Json* picture = right ? pictures->first : nullptr; picture && right; picture = picture->next) right = object_path(picture);
            if (!right) return problem_of(problem, *entry, "\"pictures\" lists one to three textures by their object paths");
        }
        if (const Json* area = entry->find("area"))
            if (!text_value(area) || (strcmp(area->text, kHubArea) && !has_colon(area->text)))
                return problem_of(problem, *entry,
                                  "\"area\" is a map of the mod's own or of one it depends on, or \"Area500_P\", the hub: "
                                  "the list of areas has no room for more caves in the game's own areas");
    }
    return true;
}

TSUCHI_Result cave_ui_row(TSUCHI_Mod* mod, const Json& ui, uint64_t& row) {
    if (!t::bound(t::fn::find_table_row)) return TSUCHI_UNSUPPORTED;
    const char* path = ui.find("table")->text;
    TSUCHI_Object asset{};
    TSUCHI_Result result = host.asset->load(mod, path, &asset);
    if (result != TSUCHI_OK) return result;
    const uint64_t table = game::from_handle(asset.id);
    if (!table || !game::is_a(table, data_table_class)) return TSUCHI_INVALID;
    const uint64_t type = game::read_or<uint64_t>(table + t::data_table::row_struct);
    if (!type || !game::is_a(type, script_struct_class) || !game::name_is(game::name_of(type), "UICaveInfoTable")) return TSUCHI_INVALID;
    game::Name name{};
    if ((result = game::name_from_utf8(ui.find("row")->text, name)) != TSUCHI_OK) return result;
    row = reinterpret_cast<uint64_t>(t::fn::find_table_row(reinterpret_cast<void*>(table), packed(name)));
    if (!row) return TSUCHI_NOT_FOUND;
    TSUCHI_Object kept{};
    return host.asset->load(framework, path, &kept) == TSUCHI_OK && kept.id == asset.id ? TSUCHI_OK : TSUCHI_NOT_READY;
}

void retire(void* context, uint64_t) { static_cast<Cave*>(context)->mod = nullptr; }

// The cave screen's pictures: a row of the framework's under the cave's key, made once as a copy of a stock cave's,
// whose three pictures are the mod's. One or two fill the three in turn.
TSUCHI_Result cave_pictures(TSUCHI_Mod* mod, const char* key, const Json& pictures) {
    TSUCHI_Object table{};
    TSUCHI_Result result = host.asset->load(framework, kPicturesTable, &table);
    if (result != TSUCHI_OK) return result;
    char there[8];
    uint64_t needed = 0;
    result = host.datatable->get_text(framework, table, key, "ImageTexture1", there, sizeof there, &needed);
    if (result == TSUCHI_NOT_FOUND) result = host.datatable->add_row(framework, table, key, kPicturesFrom);
    else if (result == TSUCHI_CAPACITY) result = TSUCHI_OK;
    const Json* picture = pictures.first;
    for (uint32_t i = 0; i < kPictures && result == TSUCHI_OK; ++i) {
        char field[] = "ImageTexture1";
        field[sizeof field - 2] = char('1' + i);
        result = host.datatable->override_text(mod, table, key, field, picture->text);
        picture = picture->next ? picture->next : pictures.first;
    }
    return result;
}

TSUCHI_Result begin(TSUCHI_Mod* mod, const Json& section, Text& problem) {
    TSUCHI_Result result = ensure_hub_dandori_stage_menu(framework); // the hook that answers the cave table's lookups
    if (result != TSUCHI_OK) {
        problem.set("\"new_caves\": this game build cannot add caves");
        return result;
    }
    for (const Json* entry = section.first; entry; entry = entry->next) {
        char key[kKeyBytes];
        if (!cave_key(*entry, key)) return TSUCHI_INVALID;
        const Json* area_value = entry->find("area");
        const char* area = area_value ? area_value->text : kHubArea;
        if (strlen(area) >= kIdBytes) return TSUCHI_INVALID;
        // A map has room for seven caves in the list of areas' panel.
        uint32_t in_area = 0;
        for (uint32_t i = 0; i < cave_count; ++i) in_area += caves[i].mod && !strcmp(caves[i].area, area);
        if (strcmp(area, kHubArea) && in_area >= kCavesPerMap) {
            problem_of(problem, *entry, "its map has seven caves already, all the list of areas has room for");
            return TSUCHI_CAPACITY;
        }
        const Json* floors = entry->find("floors");
        const char* floor_paths[kMostFloors];
        const char* worlds[kMostFloors];
        uint32_t count = 0;
        for (const Json* floor = floors->first; floor && count < kMostFloors; floor = floor->next, ++count)
            floor_paths[count] = floor->find("scene")->text, worlds[count] = floor->find("world")->text;
        uint64_t objects[kMostFloors + 1]{};
        game::Name name{};
        result = game::name_from_utf8(key, name);
        if (result == TSUCHI_OK) result = give_cave_scenes(mod, key, entry->find("scene")->text, floor_paths, worlds, count, objects);
        if (result != TSUCHI_OK) {
            problem_of(problem, *entry, "the game would not take its scenes: each floor is SD_<key>_F00 and on, under the cave's scene, "
                                        "which is under SD_Cave, and opens its world with fixed level selection");
            return result;
        }
        if ((result = host.text->override(mod, "MapName", key, entry->find("name")->text)) != TSUCHI_OK) {
            problem_of(problem, *entry, "the game would not take its name");
            return result;
        }
        if (const Json* pictures = entry->find("pictures"))
            if ((result = cave_pictures(mod, key, *pictures)) != TSUCHI_OK) {
                problem_of(problem, *entry, "the game would not take its pictures");
                return result;
            }
        uint64_t row = 0;
        if (const Json* ui = entry->find("ui")) {
            result = cave_ui_row(mod, *ui, row);
            if (result == TSUCHI_OK) result = register_cave_ui_row(mod, name, row);
            if (result != TSUCHI_OK) {
                problem_of(problem, *entry, "the game would not take its row of the cave table");
                return result;
            }
        }
        Cave* reuse = nullptr;
        for (uint32_t i = 0; i < cave_count; ++i)
            if (packed(caves[i].key) == packed(name)) {
                if (caves[i].mod && caves[i].mod != mod && mod_usable(caves[i].mod)) {
                    problem_of(problem, *entry, "another running mod adds a cave of that key");
                    return TSUCHI_BUSY;
                }
                reuse = &caves[i];
            }
        if (!reuse && cave_count == kMaxCaves) return TSUCHI_CAPACITY;
        Cave& cave = reuse ? *reuse : caves[cave_count];
        if ((result = own(mod, kCave, packed(name), retire, &cave, true)) != TSUCHI_OK) return result;
        if (!reuse) ++cave_count;
        memcpy(cave.area, area, strlen(area) + 1);
        cave.key = name, cave.floors = count, cave.ui_row = row;
        for (uint32_t i = 0; i <= count; ++i) cave.scenes[i] = game::to_handle(objects[i]);
        for (uint32_t i = 0; i < count; ++i) {
            const char* floor_name = object_name(floor_paths[i]);
            if (!floor_name || game::name_from_utf8(floor_name + 3, cave.floor_keys[i]) != TSUCHI_OK) return TSUCHI_INVALID;
        }
        cave.mod = mod;
        world_seen = 0; // the next frame looks at the story again
    }
    return TSUCHI_OK;
}

// ---- The cave's record in the story ------------------------------------------------------------------

uint64_t value_type(const game::Place& map) {
    const uint64_t property = game::read_or<uint64_t>(map.property + t::map_property::value);
    uint8_t probe = 0;
    uint64_t type = 0, base = 0;
    return property && game::struct_at({reinterpret_cast<uint64_t>(&probe), property, false}, type, base) == TSUCHI_OK ? type : 0;
}

// The cave map of the area that holds the cave's record. TSUCHI_NOT_READY while the story has no record of it.
TSUCHI_Result caves_of(uint64_t story, const Cave& cave, game::Place& out) {
    if (!t::bound(t::fn::story_find_area)) return TSUCHI_UNSUPPORTED;
    char level[10];
    if (story_area_level(cave.area, level) != TSUCHI_OK) return TSUCHI_NOT_READY;
    game::Name name{};
    TSUCHI_Result result = game::name_from_utf8(level, name);
    if (result != TSUCHI_OK) return result;
    const uint64_t area = reinterpret_cast<uint64_t>(t::fn::story_find_area(reinterpret_cast<void*>(story), &name));
    if (!area) return TSUCHI_NOT_READY;
    game::Place areas{};
    if ((result = game::find_place(game::type_of(story), story, "AreaInfos", areas)) != TSUCHI_OK) return result;
    const uint64_t type = value_type(areas);
    return type ? game::find_place(type, area, "AreaCaveInfos", out) : TSUCHI_INVALID;
}

// What a new record starts as, as the game's own: a story cave's rule, unlocked, its first floor reached.
TSUCHI_Result start_record(uint64_t type, void* cell) {
    game::Place rule{}, unlocked{};
    int64_t story_rule = 0;
    TSUCHI_Result result = game::find_place(type, reinterpret_cast<uint64_t>(cell), "GameRule", rule);
    if (result == TSUCHI_OK) result = game::enum_number(rule, "StoryOnTheGround", story_rule);
    if (result == TSUCHI_OK && !game::write<uint8_t>(rule.address, uint8_t(story_rule))) result = TSUCHI_NOT_READY;
    if (result == TSUCHI_OK) result = game::find_place(type, reinterpret_cast<uint64_t>(cell), "bUnlock", unlocked);
    if (result == TSUCHI_OK && !game::write<uint8_t>(unlocked.address + game::read_or<uint8_t>(unlocked.property + t::property::bool_byte), 1))
        result = TSUCHI_NOT_READY;
    if (result == TSUCHI_OK && !game::write<int32_t>(reinterpret_cast<uint64_t>(cell) + t::hub_dandori_cave::floor_number, 1)) result = TSUCHI_NOT_READY;
    return result;
}

// The cave's record in the story, made first where the story has none.
TSUCHI_Result find_record(const Cave& cave, uint64_t story, bool make, uint64_t& type, uint64_t& record) {
    game::Place map{};
    TSUCHI_Result result = caves_of(story, cave, map);
    if (result != TSUCHI_OK) return result;
    type = value_type(map);
    const uint32_t bytes = uint32_t(t::hub_dandori_cave::size);
    if (!type || game::read_or<uint32_t>(type + t::struct_type::bytes) != bytes) return TSUCHI_INVALID;
    result = native_map_value(map, &cave.key, sizeof cave.key, bytes, record);
    if (result != TSUCHI_NOT_FOUND || !make) return result;
    const auto initialize = game::method(type, t::struct_vtable::initialize);
    const auto destroy = game::method(type, t::struct_vtable::destroy);
    if (!initialize || !destroy) return TSUCHI_INVALID;
    void* cell = game::engine_memory(bytes);
    if (!cell) return TSUCHI_NO_MEMORY;
    memset(cell, 0, bytes);
    initialize(reinterpret_cast<void*>(type), cell, 1);
    result = start_record(type, cell);
    if (result == TSUCHI_OK) result = native_map_put_at(map, &cave.key, sizeof cave.key, cell, bytes);
    destroy(reinterpret_cast<void*>(type), cell, 1);
    game::release_engine_memory(cell);
    if (result == TSUCHI_OK) ++records_made;
    return result == TSUCHI_OK ? native_map_value(map, &cave.key, sizeof cave.key, bytes, record) : result;
}

// Gives the record what the game gives its own after a load: the cave's scene, its floor count and an entry for each
// floor with its key, scene and counts. Progress stays as the record has it.
bool fill_record(const Cave& cave, uint64_t type, uint64_t record) {
    const uint64_t cave_scene = game::from_handle(cave.scenes[0]);
    if (!cave_scene) return false;
    game::Place floors{};
    game::ArrayMemory array{};
    if (game::find_place(type, record, "AreaCaveFloorInfos", floors) != TSUCHI_OK || floors.address != record + t::hub_dandori_cave::floors) return false;
    const uint64_t inner = game::read_or<uint64_t>(floors.property + t::property::inner);
    if (!inner || game::read_or<uint32_t>(inner + t::property::element_bytes) != t::hub_dandori_floor::size || game::array_of(floors, array) != TSUCHI_OK)
        return false;
    if (uint32_t(array.count) != cave.floors && (game::resize(floors, cave.floors) != TSUCHI_OK || game::array_of(floors, array) != TSUCHI_OK)) return false;
    if (uint32_t(array.count) != cave.floors || !game::writable(array.data, uint64_t(cave.floors) * t::hub_dandori_floor::size)) return false;
    if (!game::write(record + t::hub_dandori_cave::scene, cave_scene) || !game::write<int32_t>(record + t::hub_dandori_cave::number, -1) ||
        !game::write<int32_t>(record + t::hub_dandori_cave::total_floors, int32_t(cave.floors)))
        return false;
    for (uint32_t i = 0; i < cave.floors; ++i) {
        const uint64_t floor_scene = game::from_handle(cave.scenes[i + 1]);
        const uint64_t counts = floor_scene ? game::read_or<uint64_t>(floor_scene + t::scene_data::counts) : 0;
        if (!floor_scene || !counts || !game::live(counts) || !game::is_a(counts, counts_class)) return false;
        const uint64_t at = array.data + uint64_t(i) * t::hub_dandori_floor::size;
        if (!game::write(at + t::hub_dandori_floor::cave, record) || !game::write(at + t::hub_dandori_floor::name, cave.floor_keys[i]) ||
            !game::write(at + t::hub_dandori_floor::scene, floor_scene) ||
            !game::write<uint64_t>(at + t::hub_dandori_floor::totals, counts + t::hub_dandori_scene::counts_value))
            return false;
    }
    return true;
}

uint64_t story_being_played() {
    const uint64_t context = game::game_context();
    if (!context || game::read_or<uint8_t>(context + t::game_context::rule) != uint8_t(t::constant::rule_story)) return 0;
    if (!t::bound(t::fn::story_flags) || (t::fn::story_flags(reinterpret_cast<void*>(context)) & t::constant::story_of_olimar)) return 0;
    const uint64_t instance = game::global<uint64_t>(t::data::game_instance);
    const uint64_t story = instance ? game::read_or<uint64_t>(instance + t::game_instance::story_save) : 0;
    return story && game::live(story) ? story : 0;
}

// The screen before a cave's entrance finds the cave's row in the UI manager's own copy of DT_UICaveInfo by the
// cave's key, with the lookup written out in place, so the hook on the lookup function does not reach it. Each
// running cave's row goes in that copy, through the add-or-replace the quest manager's map of the same shape uses.
void give_rows() {
    if (!t::present(t::ui_manager::cave_infos) || !t::bound(t::fn::quest_rows_put)) return;
    const uint64_t framework_object = game::global<uint64_t>(t::data::game_framework);
    const uint64_t ui = framework_object ? game::read_or<uint64_t>(framework_object + t::game_framework::ui) : 0;
    if (!ui || !game::readable(ui + t::ui_manager::cave_infos, t::native_map::size)) return;
    for (uint32_t i = 0; i < cave_count; ++i) {
        Cave& cave = caves[i];
        if (!cave.mod || !mod_usable(cave.mod) || !cave.ui_row) continue;
        uint64_t key = packed(cave.key), row = cave.ui_row;
        const void* pair[] = {&key, &row};
        t::fn::quest_rows_put(reinterpret_cast<void*>(ui + t::ui_manager::cave_infos), pair);
    }
}

void ready_records() {
    give_rows();
    const uint64_t story = story_being_played();
    if (!story) return;
    uint64_t type = 0, record = 0;
    // All are made first, as making one can move the others; then each is filled.
    for (uint32_t i = 0; i < cave_count; ++i)
        if (caves[i].mod && mod_usable(caves[i].mod)) find_record(caves[i], story, true, type, record);
    for (uint32_t i = 0; i < cave_count; ++i)
        if (caves[i].mod && mod_usable(caves[i].mod) && find_record(caves[i], story, false, type, record) == TSUCHI_OK)
            fill_record(caves[i], type, record);
}

void step() {
    const uint64_t world = game::loaded_world();
    const uint64_t handle = world ? game::to_handle(world) : 0;
    if (handle == world_seen) return;
    world_seen = handle;
    if (handle && cave_count) ready_records();
}

} // namespace

void new_caves_start(TSUCHI_Mod* owner) {
    framework = owner;
    register_manifest_backend(ManifestDomain::new_caves, {well_formed, begin});
    each_frame(step);
}

unsigned new_cave_records_made() { return records_made; }

void new_caves_ready_records() { ready_records(); }

} // namespace tsuchi
