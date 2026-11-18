#include "new_stages.h"

#include <string.h>

#include "content_path.h"
#include "game.h"
#include "host.h"
#include "hub_dandori_stages.h"
#include "ids.h"
#include "json.h"
#include "local_battle_stages.h"
#include "map_tools.h"
#include "mods.h"
#include "new_maps.h"
#include "night_presets.h"
#include "objects.h"
#include "reflect.h"
#include "registry.h"
#include "text.h"

namespace tsuchi {
namespace {

TSUCHI_Mod* framework = nullptr;
constexpr size_t kStageKeyBytes = 64;
constexpr char kTitleNameTable[] = "/Game/Carrot4/Core/UI/DT_UIConvertAreaNameData.DT_UIConvertAreaNameData";
constexpr char kTitleAliasField[] = "ConvertLabelID";
game::ClassRef data_table_class{"DataTable"};
game::ClassRef script_struct_class{"ScriptStruct"};
const Kind stage_preset_kind{"new_stages.preset"};
uint64_t next_preset_key = uint64_t(1) << 63;

struct StageKind {
    const char* manifest;
    const char* prefix;
    const char* parent;
};
constexpr StageKind local_battle{"local_battle", "CaveLVS_", "SD_CaveLVS"};
constexpr StageKind hub_battle{"battle", "CaveVS_", "SD_Cave"};
constexpr StageKind challenge{"challenge", "CaveSP_", "SD_Cave"};

bool text_value(const Json* value) {
    return value && value->kind == Json::Kind::text && value->bytes && strlen(value->text) == value->bytes;
}

const StageKind* stage_kind(const Json& entry) {
    const Json* kind = entry.find("kind");
    if (!text_value(kind)) return nullptr;
    const StageKind* const kinds[] = {&local_battle, &hub_battle, &challenge};
    for (const StageKind* each : kinds)
        if (!strcmp(kind->text, each->manifest)) return each;
    return nullptr;
}

bool stage_problem(Text& problem, const Json& entry, const char* why) {
    maps::join(problem, "\"new_stages\": ", entry.name ? entry.name : "", ": ", why);
    return false;
}

bool valid_path(const Json* value, content_path::Names names) {
    return text_value(value) && !content_path::wrong(value->text, value->bytes, names);
}

bool row_reference(const Json* record) {
    return record && record->kind == Json::Kind::object && record->count == 2 &&
           valid_path(record->find("table"), content_path::Names::object) && text_value(record->find("row"));
}

const char* object_name(const char* path) {
    content_path::Parts parts;
    return content_path::split(path, parts) ? parts.object : nullptr;
}

const char* world_name(const char* path) {
    const char* leaf = path;
    for (const char* at = path; *at; ++at)
        if (*at == '/') leaf = at + 1;
    return leaf;
}

bool stage_key(const Json& entry, const char* prefix, char (&key)[kStageKeyBytes]) {
    const Json* scene = entry.find("scene"), *floor = entry.find("floor");
    if (!valid_path(scene, content_path::Names::object) || !valid_path(floor, content_path::Names::object)) return false;
    const char* scene_name = object_name(scene->text);
    const char* floor_name = object_name(floor->text);
    const size_t prefix_size = strlen(prefix), size = strlen(scene_name);
    if (size <= prefix_size + 3 || size - 3 >= sizeof key || memcmp(scene_name, "SD_", 3) ||
        memcmp(scene_name + 3, prefix, prefix_size) || strlen(floor_name) != size + 4 ||
        memcmp(floor_name, scene_name, size) || strcmp(floor_name + size, "_F00")) return false;
    const char* const end = scene_name + size;
    static constexpr const char* reserved[] = {"Transition", "CaveSP", "CaveVS", "CaveLVS"};
    for (const char* c = scene_name + 3 + prefix_size; c < end; ++c) {
        for (const char* word : reserved) {
            const size_t length = strlen(word);
            if (size_t(end - c) >= length && content_path::same(c, length, word, length)) return false;
        }
        if ((*c >= 'A' && *c <= 'Z') || (*c >= 'a' && *c <= 'z') || (*c >= '0' && *c <= '9') || *c == '_') continue;
        return false;
    }
    memcpy(key, scene_name + 3, size - 2);
    return true;
}

bool well_formed(const Json& section, Text& problem) {
    if (section.kind != Json::Kind::object || !section.count) {
        problem.set("\"new_stages\" is an object with at least one stage");
        return false;
    }
    for (const Json* entry = section.first; entry; entry = entry->next) {
        if (!valid_mod_id(entry->name) || entry->kind != Json::Kind::object)
            return stage_problem(problem, *entry, "give the stage a short ID and an object of its settings");
        const StageKind* kind = stage_kind(*entry);
        const Json* name = entry->find("name");
        if (!kind) return stage_problem(problem, *entry, "\"kind\" is \"local_battle\", \"battle\", or \"challenge\"");
        size_t units = 0;
        if (!text_value(name) || !game::utf8_to_units(name->text, nullptr, 0, units) || units > 160)
            return stage_problem(problem, *entry, "\"name\" is the stage's display name, up to 160 characters");
        char key[kStageKeyBytes];
        if (!stage_key(*entry, kind->prefix, key))
            return stage_problem(problem, *entry, "the scene must use the stage kind's prefix and the floor must add _F00");
        if (!valid_path(entry->find("world"), content_path::Names::package) || entry->count != (kind == &local_battle ? 6u : 7u))
            return stage_problem(problem, *entry, "give the stage kind, name, scene and floor object paths, and a world package path");
        if (!row_reference(entry->find("preset")))
            return stage_problem(problem, *entry, "give the starting Pikmin table's object path and row under \"preset\"");
        if (kind == &local_battle) continue;
        if (!row_reference(entry->find("ui")))
            return stage_problem(problem, *entry, "give a cooked UI table's object path and row under \"ui\"");
    }
    return true;
}

TSUCHI_Result stage_ui_row(TSUCHI_Mod* mod, const Json& ui, uint64_t& row) {
    namespace t = game::table;
    if (!t::bound(t::fn::find_table_row)) return TSUCHI_UNSUPPORTED;
    const char* path = ui.find("table")->text;
    TSUCHI_Object asset{};
    const TSUCHI_Result loaded = host.asset->load(mod, path, &asset);
    if (loaded != TSUCHI_OK) return loaded;
    const uint64_t table = game::from_handle(asset.id);
    if (!table || !game::is_a(table, data_table_class)) return TSUCHI_INVALID;
    const uint64_t type = game::read_or<uint64_t>(table + t::data_table::row_struct);
    if (!type || !game::is_a(type, script_struct_class) || !game::name_is(game::name_of(type), "UICaveInfoTable")) return TSUCHI_INVALID;
    const uint64_t package = game::read_or<uint64_t>(type + t::object::outer);
    if (!package || !game::name_is(game::name_of(package), "/Script/Carrot4")) return TSUCHI_INVALID;
    game::Name name{};
    const TSUCHI_Result named = game::name_from_utf8(ui.find("row")->text, name);
    if (named != TSUCHI_OK) return named;
    uint64_t packed = 0;
    memcpy(&packed, &name, sizeof name);
    if (!packed) return TSUCHI_INVALID;
    row = reinterpret_cast<uint64_t>(t::fn::find_table_row(reinterpret_cast<void*>(table), packed));
    if (!row) return TSUCHI_NOT_FOUND;
    TSUCHI_Object retained{};
    const TSUCHI_Result held = host.asset->load(framework, path, &retained);
    return held == TSUCHI_OK && retained.id == asset.id ? TSUCHI_OK : TSUCHI_NOT_READY;
}

const void* preset_owner(uint64_t key) { return reinterpret_cast<const void*>(uintptr_t(key)); }

void end_preset(void*, uint64_t key) { remove_night_presets(preset_owner(key)); }

TSUCHI_Result stage_preset(TSUCHI_Mod* mod, game::Name floor, const Json& preset) {
    TSUCHI_Object table{};
    TSUCHI_Result result = host.asset->load(mod, preset.find("table")->text, &table);
    if (result != TSUCHI_OK) return result;
    const uint64_t key = next_preset_key++;
    result = own(mod, stage_preset_kind, key, end_preset, nullptr);
    if (result != TSUCHI_OK) return result;
    return publish_dandori_preset(preset_owner(key), floor, table, preset.find("row")->text);
}

TSUCHI_Result title_name(TSUCHI_Mod* mod, const char* key, const char* name) {
    TSUCHI_Object table{};
    TSUCHI_Result result = host.asset->load(framework, kTitleNameTable, &table);
    if (result != TSUCHI_OK) return result;
    char alias[kStageKeyBytes]{};
    uint64_t needed = 0;
    result = host.datatable->get_text(framework, table, key, kTitleAliasField, alias, sizeof alias, &needed);
    if (result == TSUCHI_NOT_FOUND) {
        result = host.datatable->add_row(framework, table, key, "CaveLVS000");
        if (result == TSUCHI_OK) result = host.datatable->override_text(framework, table, key, kTitleAliasField, "");
    }
    if (result != TSUCHI_OK) return result;
    if (alias[0] && strcmp(alias, key)) return TSUCHI_BUSY;
    result = host.datatable->override_text(mod, table, key, kTitleAliasField, key);
    if (result != TSUCHI_OK) return result;
    return host.text->override(mod, "MapName", key, name);
}

TSUCHI_Result begin(TSUCHI_Mod* mod, const Json& section, Text& problem) {
    if (!night_presets_supported()) {
        problem.set("\"new_stages\": this game build cannot add stage presets");
        return TSUCHI_UNSUPPORTED;
    }
    for (const Json* entry = section.first; entry; entry = entry->next) {
        const TSUCHI_Result hook = stage_kind(*entry) == &local_battle ? ensure_local_battle_stage_menu(framework)
                                                                    : ensure_hub_dandori_stage_menu(framework);
        if (hook != TSUCHI_OK) {
            stage_problem(problem, *entry, "this game build cannot add stages to that menu");
            return hook;
        }
    }
    for (const Json* entry = section.first; entry; entry = entry->next) {
        const StageKind& kind = *stage_kind(*entry);
        char key[kStageKeyBytes];
        if (!stage_key(*entry, kind.prefix, key)) return TSUCHI_INVALID;
        const char* world = entry->find("world")->text;
        const char* world_leaf = world_name(world);
        const char* floor_path = entry->find("floor")->text;
        game::Name name{}, floor_key{}, world_key{};
        TSUCHI_Result result = game::name_from_utf8(key, name);
        uint64_t scene = 0, floor = 0, ui_row = 0;
        if (result == TSUCHI_OK) result = game::name_from_utf8(object_name(floor_path) + sizeof "SD_" - 1, floor_key);
        if (result == TSUCHI_OK && &kind != &local_battle) result = stage_ui_row(mod, *entry->find("ui"), ui_row);
        if (result == TSUCHI_OK)
            result = give_stage_scenes(mod, key, kind.parent, entry->find("scene")->text, floor_path, world, scene, floor);
        if (result == TSUCHI_OK) result = stage_preset(mod, floor_key, *entry->find("preset"));
        if (result == TSUCHI_OK) {
            if (&kind == &local_battle) {
                result = title_name(mod, key, entry->find("name")->text);
                if (result == TSUCHI_OK) result = register_local_battle_stage(mod, name);
            } else {
                result = game::name_from_utf8(world_leaf, world_key);
                if (result == TSUCHI_OK) result = host.text->override(mod, "MapName", world_leaf, entry->find("name")->text);
                if (result == TSUCHI_OK) result = register_hub_dandori_stage(mod, &kind == &hub_battle, name, floor_key, world_key, scene, floor, ui_row);
            }
        }
        if (result != TSUCHI_OK) {
            stage_problem(problem, *entry, "the game could not admit the stage's scenes, display name, or menu entry");
            return result;
        }
    }
    return TSUCHI_OK;
}

} // namespace

void new_stages_start(TSUCHI_Mod* owner) {
    framework = owner;
    add_manifest_section({"new_stages", well_formed, begin});
}

} // namespace tsuchi
