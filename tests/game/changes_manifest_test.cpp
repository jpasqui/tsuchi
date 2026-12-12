// Focused host stand-in checks for unified manifest parsing, legacy key rejection,
// per-build family gating, and early/late domain routing in changes_manifest.cpp.
#include "changes.h"
#include "change_values.h"
#include "files.h"
#include "file_service.h"
#include "host.h"
#include "json.h"
#include "manifest_backends.h"
#include "mod_choices.h"
#include "mod_service.h"
#include "mods.h"
#include "registry.h"
#include "text.h"
#include "texts.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <set>
#include <string>
#include <vector>

using namespace tsuchi;

namespace {

int failures = 0;
#define CHECK(cond) do { if (!(cond)) { std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); ++failures; } } while (0)

std::map<std::string, std::string> files;
std::vector<std::string> log_events;
std::string last_maps_json;

void install(const char* id, const char* body) {
    const std::string p = std::string(kModsFolder) + "/" + id + "/mod.json";
    files[p] = std::string("{\"id\":\"") + id + "\",\"name\":\"Test\",\"version\":\"1.0.0\"" + body + "}";
}

bool ok_form(const Json&, Text&) { return true; }

bool grouped_fields = false;
TSUCHI_Result rec_maps(TSUCHI_Mod*, const Json& tree, Text&) {
    log_events.push_back("early:maps");
    // Count how many map entries were synthesized and whether both levels and changes are merged.
    if (tree.kind == Json::Kind::list && tree.count == 1 && tree.first) {
        const Json& e = *tree.first;
        const Json* fields = &e;
        for (const char* key : {"changes", "levels", "PersistentLevel", "set", "Lamp"})
            fields = fields ? fields->find(key) : nullptr;
        grouped_fields = fields && fields->count == 2 && fields->find("Bulb.Intensity") &&
            fields->find("Bulb.Intensity")->number == 3 && fields->find("Base.Scale") &&
            fields->find("Base.Scale")->number == 2;
        last_maps_json = std::string("count=1") +
            (e.find("levels") ? "+levels" : "") +
            (e.find("changes") ? "+changes" : "") +
            (e.find("navigation") ? "+nav" : "") +
            (e.find("placement_changes") ? "+pchanges" : "");
    } else {
        last_maps_json = "count=" + std::to_string(tree.count);
    }
    return TSUCHI_OK;
}
TSUCHI_Result rec_new_maps(TSUCHI_Mod*, const Json&, Text&) { log_events.push_back("late:new_maps"); return TSUCHI_OK; }
TSUCHI_Result rec_new_stages(TSUCHI_Mod*, const Json& tree, Text&) {
    log_events.push_back("late:new_stages");
    const Json* stg = tree.find("stg");
    const Json* sk = stg ? stg->find("kind") : nullptr;
    CHECK(sk && sk->kind == Json::Kind::text && !strcmp(sk->text, "local_battle"));
    return TSUCHI_OK;
}
TSUCHI_Result rec_new_caves(TSUCHI_Mod*, const Json&, Text&) { log_events.push_back("late:new_caves"); return TSUCHI_OK; }
TSUCHI_Result rec_content(TSUCHI_Mod*, const Json&, Text&) { log_events.push_back("late:content"); return TSUCHI_OK; }
TSUCHI_Result rec_shaders(TSUCHI_Mod*, const Json&, Text&) { log_events.push_back("late:shaders"); return TSUCHI_OK; }
const Json* captured_row = nullptr;
TSUCHI_Result rec_tables(TSUCHI_Mod*, const Json& tree, Text&) {
    if (const Json* table = tree.find("/G/Precision")) captured_row = table->find("Row");
    log_events.push_back("late:tables");
    return TSUCHI_OK;
}
TSUCHI_Result rec_text(TSUCHI_Mod*, const Json&, Text&) { log_events.push_back("late:text"); return TSUCHI_OK; }
TSUCHI_Result rec_academy(TSUCHI_Mod*, const Json&, Text&) { log_events.push_back("late:academy"); return TSUCHI_OK; }

const char* problem_of(const char* id) {
    const ModRecord* r = find_mod(id);
    return r ? r->problem.get() : "<missing>";
}

} // namespace

namespace tsuchi {
const TSUCHI_Host host{};
bool change_value_well_formed(const Json&, uint32_t) { return true; }
TSUCHI_Result manifest_runtime_changes(TSUCHI_Mod*, const Json&, Text&) { return TSUCHI_OK; }
const char* result_name(TSUCHI_Result) { return "err"; }
namespace mod { void set_backend(const Backend*) {} void emit_restarted(const TSUCHI_ModRestarted&) {} }
namespace file { void set_backend(const Backend*) {} }
namespace game {
bool files_known() { return true; }
bool path_stays_within(const char*) { return true; }
TSUCHI_Result list_folder(const char* path, Texts&, Texts& folders) {
    if (strcmp(path, kModsFolder)) return TSUCHI_NOT_FOUND;
    std::set<std::string> ids;
    const std::string prefix = std::string(kModsFolder) + "/";
    for (const auto& kv : files) {
        if (kv.first.rfind(prefix, 0) != 0) continue;
        const size_t slash = kv.first.find('/', prefix.size());
        if (slash != std::string::npos) ids.insert(kv.first.substr(prefix.size(), slash - prefix.size()));
    }
    for (const auto& id : ids) if (!folders.add(id.c_str())) return TSUCHI_NO_MEMORY;
    return TSUCHI_OK;
}
TSUCHI_Result list_folder(const char*, Texts&, Texts&, List<uint64_t>&) { return TSUCHI_NOT_FOUND; }
TSUCHI_Result file_size(const char* path, uint64_t& bytes) {
    auto it = files.find(path);
    if (it == files.end()) return TSUCHI_NOT_FOUND;
    bytes = it->second.size();
    return TSUCHI_OK;
}
TSUCHI_Result read_whole_file(const char* path, char*& out, uint64_t& bytes) {
    auto it = files.find(path);
    if (it == files.end()) return TSUCHI_NOT_FOUND;
    out = static_cast<char*>(allocate(it->second.size() + 1));
    if (!out) return TSUCHI_NO_MEMORY;
    memcpy(out, it->second.data(), it->second.size());
    out[it->second.size()] = 0;
    bytes = it->second.size();
    return TSUCHI_OK;
}
TSUCHI_Result read_file_part(const char*, uint64_t, void*, uint64_t, uint64_t&) { return TSUCHI_NOT_FOUND; }
} // namespace game
} // namespace tsuchi

int main(int argc, char** argv) {
    set_allocator({std::malloc, std::free});
    mods_start();
    changes_manifest_start();

    register_manifest_backend(ManifestDomain::maps, {ok_form, rec_maps});
    register_manifest_backend(ManifestDomain::new_maps, {ok_form, rec_new_maps});
    register_manifest_backend(ManifestDomain::new_stages, {ok_form, rec_new_stages});
    register_manifest_backend(ManifestDomain::new_caves, {ok_form, rec_new_caves});
    register_manifest_backend(ManifestDomain::content, {ok_form, rec_content});
    register_manifest_backend(ManifestDomain::shaders, {ok_form, rec_shaders});
    register_manifest_backend(ManifestDomain::tables, {ok_form, rec_tables});
    register_manifest_backend(ManifestDomain::text, {ok_form, rec_text});
    register_manifest_backend(ManifestDomain::academy, {ok_form, rec_academy});

    for (int i = 1; i < argc; ++i) {
        files.clear();
        install("guide.mod", argv[i]);
        CHECK(find_mods() == TSUCHI_OK);
        const ModRecord* rec = find_mod("guide.mod");
        if (!rec || rec->state != ModState::ready) {
            std::printf("Rejected example %s\n", argv[i]);
            ++failures;
        }
        forget_mods();
    }

    // 1. ALL NINE legacy top-level keys must be strictly rejected (no compatibility layer).
    const char* const legacy[] = {
        "maps", "new_maps", "new_stages", "new_caves",
        "content", "tables", "text", "shaders", "academy_schedule"
    };
    for (const char* key : legacy) {
        files.clear();
        std::string body = std::string(",\"") + key + "\":{}";
        install("leg.mod", body.c_str());
        CHECK(find_mods() == TSUCHI_OK);
        const ModRecord* rec = find_mod("leg.mod");
        CHECK(rec && rec->state == ModState::blocked);
        const std::string expected = std::string("mod.json has a key the framework does not know: ") + key;
        CHECK(std::string(problem_of("leg.mod")) == expected);
        forget_mods();
    }

    {
        files.clear();
        log_events.clear();
        install("remove.mod", R"(,"change":[{"target":{"map":"/G/Area001_P","actor":"Lamp","component":"Bulb"},"remove":true}])");
        CHECK(find_mods() == TSUCHI_OK);
        CHECK(find_mod("remove.mod")->state == ModState::blocked);
        prepare_mods();
        CHECK(log_events.empty());
        forget_mods();
        files.clear();
        install("fields.mod", R"(,"change":[)"
            R"({"target":{"map":"/G/Area001_P","actor":"Lamp","component":"Bulb"},"set":{"Intensity":1}},)"
            R"({"target":{"map":"/G/Area001_P","actor":"Lamp","component":"Base"},"set":{"Scale":2}},)"
            R"({"target":{"map":"/G/Area001_P","actor":"Lamp"},"set":{"Bulb.Intensity":3}}])");
        CHECK(find_mods() == TSUCHI_OK);
        CHECK(find_mod("fields.mod")->state == ModState::ready);
        prepare_mods();
        CHECK(grouped_fields);
        forget_mods();
    }

    // 2. settings and settings_overrides remain accepted as their own top-level sections.
    {
        files.clear();
        install("base.mod", R"(,"settings":{"speed":{"type":"number","name":"Speed","default":1,"min":0,"max":10,"overridable":true}})");
        install("child.mod", R"(,"requires":{"base.mod":"*"},"settings_overrides":{"base.mod":{"speed":2}})");
        CHECK(find_mods() == TSUCHI_OK);
        CHECK(find_mod("base.mod")->state == ModState::ready);
        CHECK(find_mod("child.mod")->state == ModState::ready);
        forget_mods();
    }

    // 3. Unified "add" + "change" merge early map entries into ONE part and preserve late domain order.
    {
        files.clear();
        log_events.clear();
        last_maps_json.clear();
        install("uni.all",
            R"(,"add":{)"
            R"("lvl":{"kind":"level","to":{"map":"/G/Area001_P"},"package":"/G/Mods/L1"},)"
            R"("nav":{"kind":"navigation","to":{"map":"/G/Area001_P"},"file":"maps/a.nav"},)"
            R"("area":{"kind":"map","name":"My Area","world":"/G/Mods/Area005_P","scene":"/G/Mods/SD_Area005"},)"
            R"("stg":{"kind":"stage","stage_kind":"local_battle","name":"My Stage"},)"
            R"("cv":{"kind":"cave","name":"My Cave"},)"
            R"("gem":{"kind":"treasure","class":"/G/Mods/G.G_C","from":"OTAECLAIR","text":{"name":"Gem"}},)"
            R"("sh":{"kind":"shaders","file":"shaders.bin"},)"
            R"("row":{"kind":"table_row","to":{"table":"/G/T.T"},"from":"Base"})"
            R"(},"change":[)"
            R"({"target":{"map":"/G/Area001_P","level":"Sub","actor":"Rock"},"remove":true},)"
            R"({"target":{"map":"/G/Area001_P","placements":"/G/P","row":"123"},"remove":true},)"
            R"({"target":{"table":"/G/T.T","row":"Base"},"set":{"Val":1}},)"
            R"({"target":{"text":"MapName","key":"K"},"set":"Hello"},)"
            R"({"target":{"schedule":"academy"},"file":"sched.json"})"
            R"(])");
        CHECK(find_mods() == TSUCHI_OK);
        CHECK(find_mod("uni.all")->state == ModState::ready);
        prepare_mods();
        CHECK(log_events.size() == 1 && log_events[0] == "early:maps");
        CHECK(last_maps_json == "count=1+levels+changes+nav+pchanges");
        start_mods();
        CHECK(find_mod("uni.all")->state == ModState::running);
        const std::vector<std::string> expected_order = {
            "early:maps",
            "late:new_maps", "late:new_stages", "late:new_caves",
            "late:content", "late:shaders", "late:tables",
            "late:tables", "late:text", "late:academy"
        };
        CHECK(log_events == expected_order);
        forget_mods();
    }

    // The backend can keep this row after startup. Its nested data is the original
    // parsed value, including numbers too small to survive fixed decimal formatting.
    {
        files.clear();
        install("precision.mod", R"(,"change":[{"target":{"table":"/G/Precision","row":"Row"},"set":{"Tiny":1e-25,"Whole":9223372036854775807}}])");
        CHECK(find_mods() == TSUCHI_OK);
        prepare_mods();
        start_mods();
        const ModRecord* record = find_mod("precision.mod");
        CHECK(record && record->state == ModState::running);
        const Json* source = record->manifest->find("change")->first->find("set");
        CHECK(captured_row && captured_row->first == source->first);
        CHECK(captured_row && captured_row->find("Tiny")->number > 0 && captured_row->find("Tiny")->number < 1e-24);
        CHECK(captured_row && captured_row->find("Whole")->integer == INT64_MAX);
        forget_mods();
        captured_row = nullptr;

        files.clear();
        install("dup.mod", R"(,"change":[{"target":{"text":"N","key":"K"},"set":"A"},{"target":{"text":"N","key":"K"},"set":"B"}])");
        install("bad.mod", R"(,"change":[{"target":{"map":"/G/M","actor":42},"remove":true}])");
        CHECK(find_mods() == TSUCHI_OK);
        CHECK(find_mod("dup.mod")->state == ModState::blocked);
        CHECK(find_mod("bad.mod")->state == ModState::blocked);
        forget_mods();
    }

    // 4. Per-build family gating blocks mods by target/kind cleanly.
    {
        disable_manifest_domain(ManifestDomain::new_maps, "new_maps");
        disable_manifest_domain(ManifestDomain::academy, "academy");
        disable_manifest_domain(ManifestDomain::shaders, "shaders");

        files.clear();
        install("gate.map", R"(,"add":{"m":{"kind":"map","name":"A","world":"/G/Area005_P","scene":"/G/SD_Area005"}})");
        install("gate.stage", R"(,"add":{"s":{"kind":"stage","name":"S"}})");
        install("gate.cave", R"(,"add":{"c":{"kind":"cave","name":"C"}})");
        install("gate.academy", R"(,"change":[{"target":{"schedule":"academy"},"file":"sched.json"}])");
        install("gate.shaders", R"(,"add":{"sh":{"kind":"shaders","file":"shaders.bin"}})");
        install("gate.ok", R"(,"change":[{"target":{"text":"MapName","key":"K"},"set":"Still works"}])");
        CHECK(find_mods() == TSUCHI_OK);
        CHECK(find_mod("gate.map")->state == ModState::blocked && std::string(problem_of("gate.map")).find("disabled: new_maps") != std::string::npos);
        CHECK(find_mod("gate.stage")->state == ModState::blocked && std::string(problem_of("gate.stage")).find("disabled: new_maps") != std::string::npos);
        CHECK(find_mod("gate.cave")->state == ModState::blocked && std::string(problem_of("gate.cave")).find("disabled: new_maps") != std::string::npos);
        CHECK(find_mod("gate.academy")->state == ModState::blocked && std::string(problem_of("gate.academy")).find("disabled: academy") != std::string::npos);
        CHECK(find_mod("gate.shaders")->state == ModState::blocked && std::string(problem_of("gate.shaders")).find("disabled: shaders") != std::string::npos);
        CHECK(find_mod("gate.ok")->state == ModState::ready);
        forget_mods();
    }

    if (failures) {
        std::printf("%d failures\n", failures);
        return 1;
    }
    std::puts("Unified manifest checks passed");
    return 0;
}
