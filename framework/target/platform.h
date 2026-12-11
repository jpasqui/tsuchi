// The game build's own pieces: finding the game in memory and asking the
// system what is mapped. It also defines the three functions game.h leaves open.
#pragma once
#include <stdint.h>

namespace tsuchi::target {

// Looks through memory for a build of the game the table describes, and selects it. False
// when there is none.
bool find_game(uint64_t own_base);
// Tells the player, when find_game found none, that the framework cannot run on this build.
void unknown_build_notice(uint64_t own_base);
// What the system says of the region of memory an address is in: where it starts, its size, and
// its permissions (1 read, 2 write, 4 execute). False when the system will not say.
bool query_region(uint64_t address, uint64_t& base, uint64_t& size, uint32_t& permission);
// Forgets what was learned about mapped memory, and takes the calling thread as the one whose answers are
// kept from here on. Called at start-up and at the start of every frame.
void new_frame();
// A number for the thread this is called on: where the system keeps what is that thread's own. Never 0, and
// no two threads have the same.
uint64_t current_thread();
// True when the address is in mapped code.
bool executable(uint64_t address);
// Writes text to the system's debug output. Nothing happens where nothing listens to it.
void debug_output(const char* text, uint64_t length);
// Installs lazy writable aliases for owned native hooks and code patches.
void code_memory_start();
// What came of the framework writing its own patch into the game's code.
struct OwnPatch {
    enum What : uint32_t {
        applied,   // every word is in place
        no_access, // this build of the framework cannot write the game's code
        no_patch,  // the table has no patch for this build of the game
        clash,     // a word is not what the game ships: `at` is where, `found` what is there. Nothing was written
        failed,    // the system refused: `at` is the word it stopped at, `found` the system's result
    } what;
    uint32_t words, mappings; // written, and the pages mapped to write them
    uint32_t at, found;
};
// Writes the patch a patch file would have applied, for the selected build. Only for a game with no patch in it,
// and only before the framework publishes its status: until then no site comes into the framework.
OwnPatch apply_own_patch();
// Where this process's heap region, alias region and ASLR region start, as the system says. False when it won't.
bool process_regions(uint64_t heap_alias_aslr[3]);

} // namespace tsuchi::target
