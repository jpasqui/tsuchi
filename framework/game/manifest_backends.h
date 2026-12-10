// Internal registration table for unified manifest backends ("add" and "change").
// Each game subsystem registers its validator/applier here instead of registering
// a top-level legacy manifest section.
#pragma once
#include <stdint.h>
#include "registry.h"

namespace tsuchi {

struct Json;
struct Text;

struct ManifestBackend {
    bool (*well_formed)(const Json&, Text&) = nullptr;
    TSUCHI_Result (*begin)(TSUCHI_Mod*, const Json&, Text&) = nullptr;
};

enum class ManifestDomain : uint8_t {
    maps = 0,
    new_maps,
    new_stages,
    new_caves,
    content,
    tables,
    text,
    shaders,
    academy,
    count
};

void register_manifest_backend(ManifestDomain domain, ManifestBackend backend);
void disable_manifest_domain(ManifestDomain domain, const char* family);
void changes_manifest_start();
void changes_manifest_reset_for_test();

} // namespace tsuchi
