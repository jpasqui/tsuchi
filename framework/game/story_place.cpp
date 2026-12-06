// Where a story loaded from the title starts, when a mod names a place for game.load_story.
//
// The story save keeps the trip it was saved on: where it went (PortalMoveInfo), under which rules
// (GameRule), and what the game does on arrival (GameFlowReserveInfo). The game writes these as the player
// travels, and its title loader opens the level they name and starts the flow they ask for. So the place is
// written there, by the engine's own field and enum names, in the story the title has just read and before
// the loader reads it, as the game writes them for the same trip made in play: an area by travel, the way the
// game's travel writes it in the day (travel kind Default) or with the night's own arrival, and a cave floor or
// stage through a portal. The game does the rest in one load: its loading screen, its arrival, and a Dandori
// stage's own flow and rules.
//
// The loader turns a trip from the hub (Area500_P) to a CaveSP or CaveVS level into a Retry at the hub, which
// is how a save made in a stage resumes. Such a trip here is from nowhere, so it opens the stage.
#include "story_place.h"

#include <string.h>

#include "flow.h"
#include "game.h"
#include "hub_dandori_stages.h"
#include "ids.h"
#include "map_tools.h"
#include "names.h"
#include "new_maps.h"
#include "objects.h"
#include "reflect.h"

namespace tsuchi {
namespace {
namespace t = game::table;
using maps::tell;

enum class PlaceKind : uint8_t { none, area, cave, challenge, battle, extra };

struct Chosen {
    PlaceKind kind = PlaceKind::none;
    char place[kIdBytes]{};  // as the mod named it
    char key[kIdBytes]{};    // the scene's key, for the game's own places and maps
    bool added_map = false, added_stage = false;
    int32_t base = -1;
    bool night = false;
    bool armed = false;      // the title took the load
    uint64_t old_story = 0;  // the story the game had then, which the loaded one replaces
} chosen;

uint64_t story_now() {
    const uint64_t instance = game::global<uint64_t>(t::data::game_instance);
    return instance ? game::read_or<uint64_t>(instance + t::game_instance::story_save) : 0;
}

bool starts_with(const char* text, const char* prefix) { const size_t length = strlen(prefix); return strlen(text) >= length && !memcmp(text, prefix, length); }

// A cave floor's key ends in _F and two digits, as the game names floors.
bool floor_key(const char* key) {
    const size_t length = strlen(key);
    return length > 4 && key[length - 4] == '_' && key[length - 3] == 'F' && key[length - 2] >= '0' && key[length - 2] <= '9' &&
           key[length - 1] >= '0' && key[length - 1] <= '9';
}

// Whether the game's list of scenes has SD_<key>.
TSUCHI_Result scene_known(const char* key) {
    const uint64_t instance = game::global<uint64_t>(t::data::game_instance);
    const uint64_t keeper = instance ? game::read_or<uint64_t>(instance + t::game_instance::scene_manager) : 0;
    if (!keeper) return TSUCHI_NOT_READY;
    const uint64_t at = keeper + t::scene_manager::scenes;
    const uint64_t data = game::read_or<uint64_t>(at + t::array::data);
    const int32_t count = game::read_or<int32_t>(at + t::array::count, -1);
    if (count < 0 || count > int32_t(t::constant::max_scenes) || (count && !game::readable(data, 8ull * uint64_t(count)))) return TSUCHI_NOT_READY;
    char wanted[kIdBytes + 3] = "SD_";
    memcpy(wanted + 3, key, strlen(key) + 1);
    for (int32_t i = 0; i < count; ++i) {
        const uint64_t scene = game::read_or<uint64_t>(data + 8ull * uint64_t(i));
        if (scene && game::live(scene) && game::name_is(game::name_of(scene), wanted)) return TSUCHI_OK;
    }
    return TSUCHI_NOT_FOUND;
}

// One field of the story to write: found first for every field, then all written, so a story is changed
// whole or not at all.
struct Field {
    const char* path;
    enum { member, number, flag, name } how;
    const char* text;
    int64_t value;
    game::Place place;
};

TSUCHI_Result write_fields(uint64_t story, Field* fields, size_t count) {
    const uint64_t type = game::type_of(story);
    for (size_t i = 0; i < count; ++i) {
        Field& field = fields[i];
        TSUCHI_Result result = game::find_place(type, story, field.path, field.place);
        if (result == TSUCHI_OK && field.how == Field::member) result = game::enum_number(field.place, field.text, field.value);
        if (result != TSUCHI_OK) return result;
    }
    for (size_t i = 0; i < count; ++i) {
        Field& field = fields[i];
        TSUCHI_Result result = TSUCHI_OK;
        if (field.how == Field::name) result = game::write_text(field.place, field.text);
        else {
            game::Value value;
            value.kind = field.how == Field::flag ? game::ValueKind::boolean : game::ValueKind::integer;
            if (field.how == Field::flag) value.boolean = field.value != 0;
            else value.integer = field.value;
            result = game::write_value(field.place, value);
        }
        if (result != TSUCHI_OK) return result;
    }
    return TSUCHI_OK;
}

TSUCHI_Result give(uint64_t story, TSUCHI_Mod* framework) {
    char key[kIdBytes];
    memcpy(key, chosen.key, sizeof key);
    PlaceKind kind = chosen.kind;
    if (chosen.added_map) {
        const TSUCHI_Result prepared = prepare_new_map(chosen.place, story);
        if (prepared != TSUCHI_OK) return prepared;
    } else if (chosen.added_stage) {
        game::Name level{};
        uint8_t mode = 0;
        const TSUCHI_Result prepared = prepare_hub_stage(chosen.place, story, level, mode);
        if (prepared != TSUCHI_OK) return prepared;
        if (!game::name_text(level, key, sizeof key)) return TSUCHI_NOT_FOUND;
        kind = mode == uint8_t(t::constant::travel_mode_battle) ? PlaceKind::battle : PlaceKind::challenge;
    }
    const bool area = kind == PlaceKind::area, stage = kind == PlaceKind::challenge || kind == PlaceKind::battle || kind == PlaceKind::extra;
    const char* rule = kind == PlaceKind::challenge ? "StoryCaveOtakaraCollection" : kind == PlaceKind::battle ? "VSGensei_StarGather"
                     : kind == PlaceKind::extra ? "StoryCaveExtra" : "StoryOnTheGround";
    const bool night = area && chosen.night;
    Field fields[] = {
        {"GameRule", Field::member, rule, 0, {}},
        {"PortalMoveInfo.MoveTargetType", Field::member, area ? "FastTravel" : "Portal", 0, {}},
        // The loading screen shows a cave floor or a stage by its name only for a trip into one.
        {"PortalMoveInfo.PortalType", Field::member, area ? "Undef" : stage ? "InitialPortalMove" : "DownPortal", 0, {}},
        {"PortalMoveInfo.bPortalMove", Field::flag, nullptr, 1, {}},
        {"PortalMoveInfo.bInitialGameLevel", Field::flag, nullptr, 0, {}},
        {"PortalMoveInfo.bReturn", Field::flag, nullptr, 0, {}},
        {"PortalMoveInfo.bReqDemo", Field::flag, nullptr, 0, {}},
        {"PortalMoveInfo.FromLevelName", Field::name, "None", 0, {}},
        {"PortalMoveInfo.FromSubLevelName", Field::name, "None", 0, {}},
        {"PortalMoveInfo.ToLevelName", Field::name, key, 0, {}},
        {"PortalMoveInfo.ToSubLevelName", Field::name, area || stage ? "None" : key, 0, {}},
        {"PortalMoveInfo.ToPortalNumber", Field::number, nullptr, -1, {}},
        // Without a base, the area's current one, as the map's travel asks for it.
        {"PortalMoveInfo.ToBaseCampId", Field::number, nullptr, area ? chosen.base : 0, {}},
        {"PortalMoveInfo.ToCurrentBaseCamp", Field::flag, nullptr, area && chosen.base < 0, {}},
        {"PortalMoveInfo.CheckPointLevelName", Field::name, "None", 0, {}},
        {"StorySummary.bNightTime", Field::flag, nullptr, night, {}},
        {"GameFlowReserveInfo.GameFlowReserveType", Field::member, area ? "FastTravel" : "None", 0, {}},
        {"GameFlowReserveInfo.FastTravelGameFlowType", Field::member, night ? "NightAreaStart" : "Default", 0, {}},
        {"GameFlowReserveInfo.bDayStart", Field::flag, nullptr, 0, {}},
        {"GameFlowReserveInfo.bNightStart", Field::flag, nullptr, night, {}},
        {"GameFlowReserveInfo.bNightEnd", Field::flag, nullptr, 0, {}},
        {"GameFlowReserveInfo.NightStartNum", Field::number, nullptr, night && chosen.base > 0 ? chosen.base : 0, {}},
        // Last, for an area only. The landing lights the area as the day begins, as the game's own trips there are
        // made, so the clock starts there too: with a later one, the light would jump as the landing ends.
        {"StorySummary.TimeRatio", Field::number, nullptr, 0, {}},
    };
    const size_t count = sizeof fields / sizeof *fields - (area ? 0 : 1);
    const TSUCHI_Result written = write_fields(story, fields, count);
    if (written == TSUCHI_OK) tell(framework, "game.load_story: the story starts at ", key);
    return written;
}

} // namespace

TSUCHI_Result story_place_choose(const char* place, int32_t base, bool night) {
    chosen = Chosen{};
    if (!place || !*place) return TSUCHI_OK;
    const IdForm form = id_form(place);
    if (form == IdForm::malformed || form == IdForm::placeholder || base < -1) return TSUCHI_INVALID;
    Chosen next;
    memcpy(next.place, place, strlen(place) + 1);
    next.base = base, next.night = night;
    if (form == IdForm::added) {
        char level[10];
        bool battle = false;
        if (new_map_level(place, level) == TSUCHI_OK) {
            const size_t length = strlen(level);
            if (length < 3 || strcmp(level + length - 2, "_P")) return TSUCHI_NOT_FOUND;
            memcpy(next.key, level, length - 2);
            next.key[length - 2] = 0;
            next.kind = PlaceKind::area, next.added_map = true;
        } else {
            const TSUCHI_Result found = find_hub_stage(place, battle);
            if (found != TSUCHI_OK) return found;
            next.kind = battle ? PlaceKind::battle : PlaceKind::challenge, next.added_stage = true;
        }
    } else {
        memcpy(next.key, place, strlen(place) + 1);
        const TSUCHI_Result known = scene_known(next.key);
        if (known != TSUCHI_OK) return known;
        // The game's own names say what a place is: it tells them apart the same way.
        if (starts_with(next.key, "Hero")) return TSUCHI_UNSUPPORTED;   // Olimar's Shipwreck Tale keeps a story of its own
        if (starts_with(next.key, "CaveLVS")) return TSUCHI_UNSUPPORTED; // a local battle is set up by the title's own menu
        char added_id[kIdBytes];
        char level[kIdBytes + 2];
        const size_t key_length = strlen(next.key);
        memcpy(level, next.key, key_length);
        memcpy(level + key_length, "_P", 3);
        bool battle = false;
        // A mod's map or stage named by its scene key still needs its record prepared (and its area number saved).
        if (new_map_id(level, added_id)) {
            memcpy(next.place, added_id, sizeof next.place);
            next.kind = PlaceKind::area, next.added_map = true;
        } else if (hub_stage_id(next.key, added_id, battle)) {
            memcpy(next.place, added_id, sizeof next.place);
            next.kind = battle ? PlaceKind::battle : PlaceKind::challenge, next.added_stage = true;
        } else {
            next.kind = starts_with(next.key, "CaveSP") ? PlaceKind::challenge : starts_with(next.key, "CaveVS") ? PlaceKind::battle
                      : starts_with(next.key, "CaveESP") ? PlaceKind::extra : floor_key(next.key) ? PlaceKind::cave : PlaceKind::area;
        }
    }
    if (next.kind != PlaceKind::area && (base != -1 || night)) return TSUCHI_INVALID;
    // A mod's map gets its story record as the loaded story is given the place, and by then the title's loader holds
    // the save. The map's number has to be in the save as used before that record is made, so it's saved now.
    if (next.added_map) {
        const TSUCHI_Result kept = keep_new_map_number(next.place);
        if (kept != TSUCHI_OK) return kept;
    }
    chosen = next;
    return TSUCHI_OK;
}

void story_place_arm() {
    if (chosen.kind == PlaceKind::none) return;
    chosen.armed = true;
    chosen.old_story = story_now();
}

void story_place_forget() { chosen = Chosen{}; }

void story_place_step(TSUCHI_Mod* framework) {
    if (!chosen.armed) return;
    const uint64_t story = story_now();
    if (!story || story == chosen.old_story || !game::live(story)) {
        // The title went back to its menu, or a world other than the title began, without a new story.
        if (game::world_begun() && !game::at_title()) {
            tell(framework, "game.load_story: the game loaded a world before its story, so the place was not given");
            chosen = Chosen{};
        }
        return;
    }
    const TSUCHI_Result given = give(story, framework);
    if (given != TSUCHI_OK) tell(framework, "game.load_story: the place ", chosen.place, " could not be given, so the story starts where it was saved");
    chosen = Chosen{};
}

} // namespace tsuchi
