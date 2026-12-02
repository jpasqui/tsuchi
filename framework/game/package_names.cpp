// A map's files, renamed as they load (see package_names.h and docs/internals/added-maps.md).
//
// Two of the engine's own entries are wrapped. The loader's call that starts a load is an entry of its function
// table: a load of a renamed path, or of the file's own path, is started as a load of the file that names the
// package with the renamed path, which the engine's loader does for any package it is told to load from another
// file. The loader's first step for a package reads the package's summary and its names into an array of name
// indexes; it is an entry of the loader's own table of steps. After it, before any object of the package is made,
// each name with the built number in it is put in the array as the name with the given number. The step runs on
// the loader's thread, so what it reads here is written once on the game's thread and published before it.
#include "package_names.h"

#include <string.h>

#include "containers.h"
#include "game.h"
#include "hooks.h"
#include "names.h"
#include "reflect.h"
#include "registry.h"

namespace tsuchi {
namespace {

namespace t = game::table;

constexpr uint32_t kMostMaps = 32;
constexpr size_t kPathBytes = 512; // a package's path is far shorter

struct Renamed {
    char mod[kModIdBytes];
    uint32_t built, given;
};
Renamed renamed[kMostMaps];
uint32_t renamed_count = 0; // published with release: the entries before it never change again
PackageNameCounts counts{};

// The engine's text, as a load is asked for by it: the characters, with the terminator counted, and the room.
struct EngineText {
    const char16_t* data;
    int32_t count, room;
};

using Load = decltype(t::slot::package_load)::Function;
using Exists = decltype(t::slot::package_exists)::Function;
using Step = int32_t (*)(void*, void*, int32_t);
Load next_load = nullptr;
Exists next_exists = nullptr;
Step next_step = nullptr;
uint64_t load_hook = 0, step_hook = 0, exists_hook = 0;
bool step_tried = false;
TSUCHI_Mod* hook_owner = nullptr;

void count(uint32_t& counter) { __atomic_add_fetch(&counter, 1, __ATOMIC_RELAXED); }

bool digit(char c) { return c >= '0' && c <= '9'; }
char lower(char c) { return c >= 'A' && c <= 'Z' ? char(c + ('a' - 'A')) : c; }

// A package's path from the engine's text. False for one that is not ASCII or too long.
bool narrow(const char16_t* wide, char* out) {
    size_t i = 0;
    for (; wide[i]; ++i) {
        if (i + 1 >= kPathBytes || wide[i] > 0x7F) return false;
        out[i] = char(wide[i]);
    }
    out[i] = 0;
    return i > 0;
}
void widen(const char* text, char16_t* out) {
    size_t i = 0;
    for (; text[i]; ++i) out[i] = char16_t(uint8_t(text[i]));
    out[i] = 0;
}

// The map whose files these are, for a package's identity: the first whose mod's container holds it.
const Renamed* owner_of(uint64_t package) {
    const uint32_t known = __atomic_load_n(&renamed_count, __ATOMIC_ACQUIRE);
    for (uint32_t i = 0; i < known; ++i)
        if (container_holds(renamed[i].mod, package)) return &renamed[i];
    return nullptr;
}

// The map a package is renamed for. A load the framework started under a renamed name says the given number in that
// name, which settles it when several maps' containers hold a package of the same path. Otherwise the first map whose
// container holds it.
const Renamed* map_of(uint64_t at) {
    const uint64_t package = game::read_or<uint64_t>(at + t::async_package::id);
    game::Name loaded{};
    char name[kPathBytes], original[kPathBytes];
    if (t::present(t::async_package::custom_name) && game::read(at + t::async_package::custom_name, loaded) && loaded.index &&
        game::name_text(loaded, name, sizeof name)) {
        const uint32_t known = __atomic_load_n(&renamed_count, __ATOMIC_ACQUIRE);
        for (uint32_t i = 0; i < known; ++i) {
            bool given = false;
            if (renumber_area(name, renamed[i].given, renamed[i].built, original, sizeof original, &given) && given &&
                container_package_id(original) == package && container_holds(renamed[i].mod, package))
                return &renamed[i];
        }
    }
    return owner_of(package);
}

// The loader's first step for a package, wrapped: after it, the package's names have the given number.
int32_t on_step(void* state, void* package, int32_t bundle) {
    const int32_t result = next_step(state, package, bundle);
    const uint64_t at = reinterpret_cast<uint64_t>(package);
    const Renamed* map = map_of(at);
    if (!map) return result;
    const uint64_t names = at + t::async_package::name_map;
    const uint64_t data = game::read_or<uint64_t>(names + t::array::data);
    const int32_t total = game::read_or<int32_t>(names + t::array::count);
    if (!data || total <= 0) return result;
    bool any = false;
    for (int32_t i = 0; i < total; ++i) {
        uint32_t index = 0;
        if (!game::read(data + 4ull * uint64_t(i), index)) break;
        char text[game::kNameBytes], made[game::kNameBytes];
        bool changed = false;
        if (!game::name_text(game::Name{index, 0}, text, sizeof text) ||
            !renumber_area(text, map->built, map->given, made, sizeof made, &changed) || !changed)
            continue;
        game::Name name{};
        if (game::name_from_utf8(made, name) != TSUCHI_OK) continue;
        // The engine reads a number at the end of a name apart from the name. A renamed name that would end in one
        // would be another name, so it stays as it was.
        if (name.number) {
            count(counts.names_kept);
            continue;
        }
        if (game::write(data + 4ull * uint64_t(i), name.index)) count(counts.names), any = true;
    }
    if (any) count(counts.packages);
    return result;
}

// The loader's table of steps is the loader's own, so it is found from the loader the first time a load is asked
// for on the game's thread, before that load is started.
void wrap_step(void* loader) {
    if (step_tried || !on_game_thread()) return;
    step_tried = true;
    const uint64_t engine = reinterpret_cast<uint64_t>(loader) - t::async_loader::interface;
    const uint64_t steps = game::read_or<uint64_t>(engine + t::async_loader::event_specs + t::array::data);
    void* original = nullptr;
    if (!steps || hook_wrap(hook_owner, steps, reinterpret_cast<uint64_t>(t::fn::package_summary_step), reinterpret_cast<void*>(&on_step),
                            kHookNeedsStock, &step_hook, &original) != TSUCHI_OK)
        return;
    next_step = reinterpret_cast<Step>(original);
    counts.step_hooked = 1;
}

// The original path of a renamed package of a map's files, for a path the game asks for: false for any other path.
bool original_of(const char* path, char* original) {
    const uint32_t known = __atomic_load_n(&renamed_count, __ATOMIC_ACQUIRE);
    for (uint32_t i = 0; i < known; ++i) {
        bool given = false;
        if (renumber_area(path, renamed[i].given, renamed[i].built, original, kPathBytes, &given) && given &&
            container_holds(renamed[i].mod, container_package_id(original)))
            return true;
    }
    return false;
}

// The loader's answer to whether a package exists, wrapped: a renamed path exists when its file does. Level
// streaming asks it before it loads a sublevel by the path the world names, which is renamed.
bool on_exists(void* store, uint64_t name) {
    game::Name asked{};
    memcpy(&asked, &name, sizeof asked);
    char path[kPathBytes], original[kPathBytes];
    game::Name file{};
    uint64_t packed = 0;
    if (!asked.number && game::name_text(asked, path, sizeof path) && original_of(path, original) &&
        game::name_from_utf8(original, file) == TSUCHI_OK) {
        memcpy(&packed, &file, sizeof packed);
        count(counts.exists);
        return next_exists(store, packed);
    }
    return next_exists(store, name);
}

// The loader's call that starts a load, wrapped.
int32_t on_load(void* loader, void* name, void* guid, void* from, void* done, uint32_t flags, int32_t instance, int32_t priority) {
    wrap_step(loader);
    const EngineText* asked = static_cast<const EngineText*>(name);
    const char16_t* file = from ? static_cast<const char16_t*>(from) : asked && asked->count > 0 ? asked->data : nullptr;
    char path[kPathBytes];
    if (!file || !narrow(file, path)) return next_load(loader, name, guid, from, done, flags, instance, priority);
    const uint32_t known = __atomic_load_n(&renamed_count, __ATOMIC_ACQUIRE);
    for (uint32_t i = 0; i < known; ++i) {
        const Renamed& map = renamed[i];
        char original[kPathBytes], target[kPathBytes];
        bool built = false, given = false;
        if (!renumber_area(path, map.built, map.given, target, sizeof target, &built)) continue;
        if (built) {
            memcpy(original, path, strlen(path) + 1);
        } else {
            if (!renumber_area(path, map.given, map.built, original, sizeof original, &given) || !given) continue;
            memcpy(target, path, strlen(path) + 1);
        }
        if (!container_holds(map.mod, container_package_id(original))) continue;
        char16_t wide_target[kPathBytes], wide_original[kPathBytes];
        widen(target, wide_target), widen(original, wide_original);
        const int32_t units = int32_t(strlen(target) + 1);
        EngineText text{wide_target, units, units};
        count(counts.loads);
        return next_load(loader, &text, guid, wide_original, done, flags, instance, priority);
    }
    return next_load(loader, name, guid, from, done, flags, instance, priority);
}

} // namespace

bool renumber_area(const char* text, uint32_t from, uint32_t to, char* out, size_t capacity, bool* changed) {
    if (changed) *changed = false;
    if (!text || !out || !capacity || from > 999 || to > 999) return false;
    const char digits[3] = {char('0' + from / 100), char('0' + from / 10 % 10), char('0' + from % 10)};
    const char put[3] = {char('0' + to / 100), char('0' + to / 10 % 10), char('0' + to % 10)};
    size_t length = strlen(text), written = 0;
    if (length >= capacity) return false;
    bool any = false;
    for (size_t i = 0; i < length;) {
        if (i + 7 <= length && lower(text[i]) == 'a' && lower(text[i + 1]) == 'r' && lower(text[i + 2]) == 'e' && lower(text[i + 3]) == 'a' &&
            !memcmp(text + i + 4, digits, 3) && (i + 7 == length || !digit(text[i + 7]))) {
            memcpy(out + written, text + i, 4), memcpy(out + written + 4, put, 3);
            written += 7, i += 7, any = true;
            continue;
        }
        out[written++] = text[i++];
    }
    out[written] = 0;
    if (changed) *changed = any;
    return true;
}

bool renamed_map_package(const char* mod, const char* package, char* out, size_t capacity) {
    const uint32_t known = __atomic_load_n(&renamed_count, __ATOMIC_ACQUIRE);
    for (uint32_t i = 0; i < known; ++i) {
        const Renamed& map = renamed[i];
        if (strcmp(map.mod, mod)) continue;
        bool changed = false;
        if (renumber_area(package, map.built, map.given, out, capacity, &changed) && changed &&
            container_holds(mod, container_package_id(package))) return true;
    }
    return false;
}

bool map_files_renamable() {
    return t::present(t::async_loader::interface) && t::present(t::async_loader::event_specs) && t::present(t::async_package::id) &&
           t::present(t::async_package::name_map) && t::bound(t::fn::package_summary_step) && t::present(t::slot::package_load.table);
}

TSUCHI_Result rename_map_files(TSUCHI_Mod* self, const char* mod_id, uint32_t built, uint32_t given) {
    if (!mod_id || built > 999 || given > 999) return TSUCHI_INVALID;
    if (built == given) return TSUCHI_OK;
    if (!map_files_renamable()) return TSUCHI_UNSUPPORTED;
    const uint32_t known = renamed_count;
    for (uint32_t i = 0; i < known; ++i)
        if (!strcmp(renamed[i].mod, mod_id) && renamed[i].built == built) return renamed[i].given == given ? TSUCHI_OK : TSUCHI_BUSY;
    if (known >= kMostMaps || strlen(mod_id) >= kModIdBytes) return TSUCHI_CAPACITY;
    if (!load_hook) {
        hook_owner = self;
        const TSUCHI_Result hooked = hook_slot(self, t::slot::package_load, &on_load, &next_load, kHookNeedsStock, &load_hook);
        if (hooked != TSUCHI_OK) return load_hook = 0, hooked;
    }
    if (!exists_hook && t::present(t::slot::package_exists.table)) {
        const TSUCHI_Result hooked = hook_slot(self, t::slot::package_exists, &on_exists, &next_exists, kHookNeedsStock, &exists_hook);
        if (hooked != TSUCHI_OK) return exists_hook = 0, hooked;
    }
    Renamed& entry = renamed[known];
    memcpy(entry.mod, mod_id, strlen(mod_id) + 1);
    entry.built = built, entry.given = given;
    __atomic_store_n(&renamed_count, known + 1, __ATOMIC_RELEASE);
    ++counts.maps;
    return TSUCHI_OK;
}

PackageNameCounts package_name_counts() { return counts; }

} // namespace tsuchi
