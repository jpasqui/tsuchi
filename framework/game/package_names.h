// A map's files, renamed as they load. A map is built for one area number, its built number, and the
// framework gives it another, its given number. Every name of a package of the map's mod's container that has
// `Area` and the built number's three digits in it gets the given number's digits instead, as the engine's loader
// reads the package's names, and a load by the renamed path reads the mod's file. See
// docs/internals/added-maps.md.
#pragma once
#include <stddef.h>
#include <stdint.h>

#include "tsuchi/core.h"

namespace tsuchi {

// From now until the game is closed, the packages of the container of the mod of this ID are renamed from the
// built number to the given one. UNSUPPORTED on a build of the game without the loader's entries, CAPACITY when
// too many maps are renamed, NOT_READY when the loader's call cannot be wrapped yet. OK for two numbers that are
// the same, with nothing renamed.
TSUCHI_Result rename_map_files(TSUCHI_Mod* self, const char* mod_id, uint32_t built, uint32_t given);

// Whether this build of the game lets the framework rename a map's files.
bool map_files_renamable();

// The text with each `Area<from>` that has no digit after it made `Area<to>`, as the renaming does to a name.
// "Area" matches without regard to case. False, with nothing written, when the result does not fit. `changed`
// tells whether any was found.
bool renumber_area(const char* text, uint32_t from, uint32_t to, char* out, size_t capacity, bool* changed = nullptr);

// Writes the given path of a package that the named mod owns and whose area number changed.
bool renamed_map_package(const char* mod, const char* package, char* out, size_t capacity);

struct PackageNameCounts {
    uint32_t maps;         // maps whose files are renamed
    uint32_t loads;        // loads whose name or file the framework changed
    uint32_t exists;       // questions of whether a renamed package exists, answered for its file
    uint32_t packages;     // packages whose names were renamed
    uint32_t names;        // names renamed in them
    uint32_t names_kept;   // names that would have become a name with a number of its own, and stayed
    uint32_t step_hooked;  // 1 once the loader's step that reads a package's names is wrapped
};
PackageNameCounts package_name_counts();

} // namespace tsuchi
