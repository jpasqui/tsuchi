// The framework looking for a newer release of itself, and installing one to the SD card.
#pragma once
#include "registry.h"
#include "update_manifest.h"

namespace tsuchi {

struct UpdateSetup {
    const char* version;       // the release this copy is, such as 0.5.0
    const char* module;        // this copy's file name, such as subsdk9
    const char* feed;          // the list of releases to read, or empty: this copy looks for none
    const char* asset;         // the name a release's signed file has
    const uint8_t* key;        // the key a release is signed with, x then y, 32 bytes each, or null
    TSUCHI_Mod* framework;     // the framework's own mod, for its row on the Mods page
    bool own_patch;            // this run's patch is one the module wrote itself: no patch file has to match the next module
    int64_t (*unix_seconds)(); // below zero when the time is not known
    update::Verify verify;     // called on a download's thread
};
// Called once, after the Mods page has started. A build that was given no place to look does nothing.
void update_start(const UpdateSetup& setup);

} // namespace tsuchi
