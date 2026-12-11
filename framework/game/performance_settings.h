// Startup switches are sampled once after RomFS is available. Frame pacing is a live presenter setting.
#pragma once
#include "files.h"
#include "json.h"
#include "registry.h"

namespace tsuchi {
inline constexpr const char* kFrameworkSettingsFile = "rom:/tsuchi/settings.json";

inline bool performance_switch(const Json& root, const char* name, bool fallback = true) {
    const Json* value = root.find(name);
    return value && value->kind == Json::Kind::boolean ? value->boolean : fallback;
}

struct StartupPerformance {
    bool fast_boot = true;
    bool fast_loading = true;
    bool gpu_optimizations = true;

    // A transient mount or allocation failure must not latch the defaults over an explicit opt-out.
    bool read() {
        char* data = nullptr;
        uint64_t size = 0;
        const auto status = game::read_whole_file(kFrameworkSettingsFile, data, size);
        if (status == TSUCHI_NOT_FOUND) return true;
        if (status != TSUCHI_OK) return false;
        JsonError error{};
        const Json* root = size <= 16384 ? read_json(data, size, &error) : nullptr;
        if (root && root->kind == Json::Kind::object) {
            fast_boot = performance_switch(*root, "fast_boot");
            fast_loading = performance_switch(*root, "fast_loading");
            gpu_optimizations = performance_switch(*root, "gpu_optimizations");
        }
        if (root) release_json(root);
        release(data);
        return !error.allocation_failure;
    }
};
} // namespace tsuchi
