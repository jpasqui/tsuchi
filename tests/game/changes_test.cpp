// Focused host stand-in tests for the unified change applier (`changes` service + `change_values`).
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <string>
#include <vector>

#include "actor_events.h"
#include "actors.h"
#include "angles.h"
#include "change_values.h"
#include "changes.h"
#include "changes_service.h"
#include "engine_call.h"
#include "fake_engine.h"
#include "flow.h"
#include "frame.h"
#include "game.h"
#include "host.h"
#include "json.h"
#include "manifest_backends.h"
#include "mods.h"
#include "objects.h"
#include "object_retention.h"
#include "parts.h"
#include "placement_mode.h"
#include "presenter_scene.h"
#include "reflect.h"
#include "reflection.h"
#include "registry.h"

#define CHECK(x)                                                               \
    do {                                                                       \
        if (!(x)) {                                                            \
            fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #x);               \
            exit(1);                                                           \
        }                                                                      \
    } while (0)

namespace t = tsuchi::game::table;
namespace g = t::generator;
namespace x = t::engine_transform;

namespace {

// ---- Stand-in hooks & globals ----------------------------------------------------------------------

const tsuchi::changes::Backend* svc = nullptr;
std::vector<void (*)()> frame_callbacks;
std::vector<void (*)(uint64_t, uint64_t)> entered_cbs;
std::vector<void (*)(uint64_t, uint64_t, tsuchi::ActorLeft)> left_cbs;

uint64_t current_world = 0;
void (*on_material_set)() = nullptr;
const char* loaded_package = "/Game/Carrot4/Maps/AP_Cave000";
uint64_t fake_framework = 0;
uint32_t render_dirty_calls = 0;
uint32_t presenter_cuts = 0;
uint32_t generator_spawns = 0;
uint32_t start_made_calls = 0;
uint32_t set_static_mesh_calls = 0;
uint32_t set_rel_loc_rot_calls = 0;
uint32_t set_rel_scale_calls = 0;
uint32_t mobility_calls = 0;
uint32_t finish_add_calls = 0;
float intensity_at_finish_add = -1.0f;
uint32_t attach_calls = 0;
std::string last_attach_socket;
uint64_t last_attach_parent = 0;
uint32_t destroy_part_calls = 0;
uint32_t destroy_actor_calls = 0;
uint32_t set_material_calls = 0;

struct AssetEntry { std::string path; uint64_t handle; };
std::vector<AssetEntry> loaded_assets;

struct TextEntry { std::string space, key, value; };
std::vector<TextEntry> text_store;

struct TableOverrideEntry { uint64_t table; std::string row, path, text; double num; bool is_text; };
std::vector<TableOverrideEntry> table_store;

TSUCHI_Mod* mod_a = nullptr;
TSUCHI_Mod* mod_b = nullptr;

// Material slots per component
struct SlotMat { uint64_t part; uint32_t slot; uint64_t mat; };
std::vector<SlotMat> slot_mats;

uint64_t get_slot_mat(uint64_t part, uint32_t slot) {
    for (const auto& s : slot_mats)
        if (s.part == part && s.slot == slot) return s.mat;
    return 0;
}
void put_slot_mat(uint64_t part, uint32_t slot, uint64_t mat) {
    for (auto& s : slot_mats)
        if (s.part == part && s.slot == slot) { s.mat = mat; return; }
    slot_mats.push_back({part, slot, mat});
}

// Actor -> components mapping for each_part
struct ActorPart { uint64_t actor; uint64_t part; };
std::vector<ActorPart> actor_parts;

// Hidden / collision / tick tracking per actor
struct ActorFlags { uint64_t actor; bool hidden = false; bool collision = true; bool tick = true; };
std::vector<ActorFlags> actor_flags;
ActorFlags& flags_of(uint64_t actor) {
    for (auto& f : actor_flags) if (f.actor == actor) return f;
    actor_flags.push_back({actor, false, true, true});
    return actor_flags.back();
}

void fake_mark_render_state(void*) { ++render_dirty_calls; }

// ---- Host service stubs (asset, text, datatable) ---------------------------------------------------

TSUCHI_Result stub_asset_load(TSUCHI_Mod*, const char* path, TSUCHI_Object* out) {
    for (const auto& a : loaded_assets) {
        if (a.path == path) { out->id = a.handle; return TSUCHI_OK; }
    }
    return TSUCHI_NOT_FOUND;
}
TSUCHI_Result stub_asset_release(TSUCHI_Mod*, TSUCHI_Object) { return TSUCHI_OK; }

TSUCHI_Result stub_text_override(TSUCHI_Mod*, const char* space, const char* key, const char* value) {
    for (auto& e : text_store)
        if (e.space == space && e.key == key) { e.value = value; return TSUCHI_OK; }
    text_store.push_back({space, key, value});
    return TSUCHI_OK;
}
TSUCHI_Result stub_text_restore(TSUCHI_Mod*, const char* space, const char* key) {
    for (size_t i = 0; i < text_store.size(); ++i)
        if (text_store[i].space == space && text_store[i].key == key) {
            text_store.erase(text_store.begin() + i);
            return TSUCHI_OK;
        }
    return TSUCHI_NOT_FOUND;
}

TSUCHI_Result stub_dt_override(TSUCHI_Mod*, TSUCHI_Object table, const char* row, const char* path, const TSUCHI_Value* val) {
    double n = val->kind == TSUCHI_VALUE_INTEGER ? double(val->as.integer) : val->as.number;
    for (auto& field : table_store)
        if (field.table == table.id && field.row == row && field.path == path) {
            field.num = n;
            return TSUCHI_OK;
        }
    table_store.push_back({table.id, row, path, "", n, false});
    return TSUCHI_OK;
}
TSUCHI_Result stub_dt_override_text(TSUCHI_Mod*, TSUCHI_Object table, const char* row, const char* path, const char* text) {
    table_store.push_back({table.id, row, path, text, 0, true});
    return TSUCHI_OK;
}
TSUCHI_Result stub_dt_restore(TSUCHI_Mod*, TSUCHI_Object table, const char* row, const char* path) {
    for (size_t i = table_store.size(); i-- > 0;)
        if (table_store[i].table == table.id && table_store[i].row == row && table_store[i].path == path) {
            table_store.erase(table_store.begin() + i);
            return TSUCHI_OK;
        }
    return TSUCHI_NOT_FOUND;
}
TSUCHI_Result stub_dt_add_row(TSUCHI_Mod*, TSUCHI_Object, const char*, const char*) { return TSUCHI_OK; }

TSUCHI_AssetService fake_asset_svc{sizeof(TSUCHI_AssetService), 0, stub_asset_load, stub_asset_release, nullptr, nullptr, nullptr, nullptr, nullptr};
TSUCHI_TextService fake_text_svc{sizeof(TSUCHI_TextService), 0, nullptr, stub_text_override, stub_text_restore};
TSUCHI_DatatableService fake_dt_svc{sizeof(TSUCHI_DatatableService), 0, nullptr, nullptr, nullptr, stub_dt_override, stub_dt_override_text, stub_dt_restore, stub_dt_add_row, nullptr};

} // namespace

// ---- Required framework hooks ----------------------------------------------------------------------

namespace tsuchi::changes {
void set_backend(const Backend* b) { svc = b; }
}
namespace tsuchi::reflection {
struct Backend;
void set_backend(const Backend*) {}
}

namespace tsuchi {
bool placement_row_matches(uint64_t world, const char* package, uint64_t number) {
    return world == current_world && number == 17179869268ull && !strcmp(package, loaded_package);
}

TSUCHI_Host make_host() {
    TSUCHI_Host h{};
    h.asset = &fake_asset_svc;
    h.text = &fake_text_svc;
    h.datatable = &fake_dt_svc;
    return h;
}
const TSUCHI_Host host = make_host();

bool each_frame(void (*fn)()) { frame_callbacks.push_back(fn); return true; }
bool on_actor_entered(void (*fn)(uint64_t, uint64_t)) { entered_cbs.push_back(fn); return true; }
bool on_actor_left(void (*fn)(uint64_t, uint64_t, ActorLeft)) { left_cbs.push_back(fn); return true; }
bool retain_game_object(uint64_t) { return true; }
void release_game_object(uint64_t) {}
void presenter_cut(uint64_t) { ++presenter_cuts; }
std::vector<ManifestSection> sections;
bool add_manifest_section(const ManifestSection& section) { sections.push_back(section); return true; }
const Json* active_declaration_tree() { return nullptr; }
bool declaring_from_manifest() { return false; }
ModRecord* find_mod(const char*) { return nullptr; }

namespace game {
uint64_t loaded_world() { return current_world; }
uint64_t game_framework() { return fake_framework; }
uint64_t game_context() { return 0; }
bool game_rule(int32_t& out) { out = 1; return true; }
bool is_game_actor(uint64_t) { return true; }
bool start_made(uint64_t, uint64_t) { ++start_made_calls; return true; }

bool is_engine_actor(uint64_t object) {
    ClassRef ref{t::name::engine_actor_class};
    return is_a(object, ref);
}
bool is_part(uint64_t object) {
    ClassRef ref{t::name::actor_component_class};
    return is_a(object, ref);
}
bool is_scene_part(uint64_t object) {
    ClassRef ref{t::name::scene_component_class};
    return is_a(object, ref);
}
uint64_t part_owner(uint64_t part) { return read_or<uint64_t>(part + t::scene_component::owner); }
bool each_part(uint64_t actor, void (*visit)(void*, uint64_t), void* ctx) {
    for (const auto& ap : actor_parts)
        if (ap.actor == actor && live(ap.part)) visit(ctx, ap.part);
    return true;
}
bool destroy_part(uint64_t part) {
    ++destroy_part_calls;
    for (size_t i = actor_parts.size(); i-- > 0;)
        if (actor_parts[i].part == part) actor_parts.erase(actor_parts.begin() + i);
    fake::destroy(part);
    return true;
}
bool is_mesh_part(uint64_t object) {
    ClassRef ref{t::name::mesh_class};
    return is_a(object, ref);
}
bool is_shader_target(uint64_t object) { return is_mesh_part(object); }
bool is_material(uint64_t object) {
    ClassRef ref{t::name::material_class};
    return is_a(object, ref);
}
bool material_slots(uint64_t, uint32_t& count) { count = 4; return true; }
uint64_t slot_override(uint64_t part, uint32_t slot) { return get_slot_mat(part, slot); }
bool set_slot_material(uint64_t part, uint32_t slot, uint64_t mat) {
    ++set_material_calls;
    put_slot_mat(part, slot, mat);
    if (on_material_set) on_material_set();
    return true;
}
bool material_overrides(uint64_t part, uint64_t& data, uint32_t& count) {
    data = 0;
    uint32_t max_slot = 0;
    for (const auto& s : slot_mats)
        if (s.part == part && s.mat && s.slot + 1 > max_slot) max_slot = s.slot + 1;
    count = max_slot;
    return true;
}
} // namespace game

} // namespace tsuchi

// ---- Test World Builder ----------------------------------------------------------------------------

struct WorldSetup {
    uint64_t cls_class = 0;
    uint64_t cls_function = 0;
    uint64_t cls_actor = 0;
    uint64_t cls_creature = 0;
    uint64_t cls_comp = 0;
    uint64_t cls_scene = 0;
    uint64_t cls_mesh = 0;
    uint64_t cls_light = 0;
    uint64_t cls_mat = 0;
    uint64_t cls_mid = 0;
    uint64_t cls_static_mesh_asset = 0;
    uint64_t cls_statics = 0;
    uint64_t cls_table = 0;
    uint64_t cls_level = 0;
    uint64_t cls_world = 0;
    uint64_t cls_pkg = 0;
    uint64_t st_vec = 0;
    uint64_t st_rot = 0;
    uint64_t st_transform = 0;
    uint64_t st_quat = 0;
    uint64_t st_color = 0;
    uint64_t enum_mobility = 0;

    uint64_t mat_a = 0, mat_b = 0, mid_obj = 0, mesh_a = 0, mesh_b = 0, dt_obj = 0;
    float mid_roughness = 0.5f;
    float mid_tint[4] = {1.0f, 1.0f, 1.0f, 1.0f};
    uint64_t pkg_map = 0, world = 0, persistent_level = 0, sub_pkg = 0, sub_level = 0;
    uint64_t actor1 = 0, root1 = 0, creature1 = 0, creature_root1 = 0;
    uint64_t keeper = 0, gen_slot = 0, gen_actor = 0;

    void init_types() {
        fake::start();
        fake::start_engine();
        t::fn::mark_render_state = fake_mark_render_state;

        cls_class = fake::engine_object(u"Class", 0, 0x100);
        cls_function = fake::engine_object(u"Function", cls_class, 0x100);
        cls_pkg = fake::engine_object(u"Package", cls_class, 0x100);
        cls_world = fake::engine_object(u"World", cls_class, 0x100);
        cls_level = fake::engine_object(u"Level", cls_class, 0x100);
        cls_actor = fake::engine_object(u"Actor", cls_class, 0x100);
        cls_creature = fake::engine_object(u"Chappy_C", cls_class, 0x100);
        fake::set_super(cls_creature, cls_actor);
        cls_comp = fake::engine_object(u"ActorComponent", cls_class, 0x100);
        cls_scene = fake::engine_object(u"SceneComponent", cls_class, 0x100);
        fake::set_super(cls_scene, cls_comp);
        cls_mesh = fake::engine_object(u"MeshComponent", cls_class, 0x100);
        fake::set_super(cls_mesh, cls_scene);
        cls_light = fake::engine_object(u"PointLightComponent", cls_class, 0x100);
        fake::set_super(cls_light, cls_scene);
        cls_mat = fake::engine_object(u"MaterialInterface", cls_class, 0x100);
        cls_mid = fake::engine_object(u"MaterialInstanceDynamic", cls_class, 0x100);
        fake::set_super(cls_mid, cls_mat);
        cls_static_mesh_asset = fake::engine_object(u"StaticMesh", cls_class, 0x100);
        cls_statics = fake::engine_object(u"GameplayStatics", cls_class, 0x100);
        const uint64_t statics_cdo = fake::engine_object(u"Default__GameplayStatics", cls_statics, 0x100);
        fake::put<uint64_t>(cls_statics + t::class_type::default_object, statics_cdo);
        cls_table = fake::engine_object(u"DataTable", cls_class, 0x100);

        // Structs: Vector (X,Y,Z floats), Rotator (Pitch,Yaw,Roll floats), Quat (X,Y,Z,W), Transform
        st_vec = fake::engine_object(u"Vector", cls_class, 0x100);
        fake::field(st_vec, u"X", u"FloatProperty", 0, 4);
        fake::field(st_vec, u"Y", u"FloatProperty", 4, 4);
        fake::field(st_vec, u"Z", u"FloatProperty", 8, 4);

        st_rot = fake::engine_object(u"Rotator", cls_class, 0x100);
        fake::field(st_rot, u"Pitch", u"FloatProperty", 0, 4);
        fake::field(st_rot, u"Yaw", u"FloatProperty", 4, 4);
        fake::field(st_rot, u"Roll", u"FloatProperty", 8, 4);

        st_quat = fake::engine_object(u"Quat", cls_class, 0x100);
        fake::field(st_quat, u"X", u"FloatProperty", 0, 4);
        fake::field(st_quat, u"Y", u"FloatProperty", 4, 4);
        fake::field(st_quat, u"Z", u"FloatProperty", 8, 4);
        fake::field(st_quat, u"W", u"FloatProperty", 12, 4);

        st_transform = fake::engine_object(u"Transform", cls_class, 0x100);
        fake::field(st_transform, u"Rotation", u"StructProperty", 0, 16, st_quat);
        fake::field(st_transform, u"Translation", u"StructProperty", 16, 12, st_vec);
        fake::field(st_transform, u"Scale3D", u"StructProperty", 32, 12, st_vec);

        st_color = fake::engine_object(u"LinearColor", cls_class, 0x100);
        fake::field(st_color, u"R", u"FloatProperty", 0, 4);
        fake::field(st_color, u"G", u"FloatProperty", 4, 4);
        fake::field(st_color, u"B", u"FloatProperty", 8, 4);
        fake::field(st_color, u"A", u"FloatProperty", 12, 4);

        // Enum: EComponentMobility (Static=0, Stationary=1, Movable=2)
        enum_mobility = fake::engine_object(u"EComponentMobility", cls_class, 0x100);
        const uint64_t enum_entries = fake::memory(3 * t::enum_entry::size);
        fake::put(enum_entries + 0 * t::enum_entry::size, fake::name(u"EComponentMobility::Static"));
        fake::put<int64_t>(enum_entries + 0 * t::enum_entry::size + t::enum_entry::value, 0);
        fake::put(enum_entries + 1 * t::enum_entry::size, fake::name(u"EComponentMobility::Stationary"));
        fake::put<int64_t>(enum_entries + 1 * t::enum_entry::size + t::enum_entry::value, 1);
        fake::put(enum_entries + 2 * t::enum_entry::size, fake::name(u"EComponentMobility::Movable"));
        fake::put<int64_t>(enum_entries + 2 * t::enum_entry::size + t::enum_entry::value, 2);
        fake::put<uint64_t>(enum_mobility + t::enum_type::names + t::array::data, enum_entries);
        fake::put<int32_t>(enum_mobility + t::enum_type::names + t::array::count, 3);

        // Actor fields (starting at 0x200 so they don't overlap object/engine_actor header offsets)
        fake::field(cls_actor, u"RootComponent", u"ObjectProperty", 0x200, 8, cls_scene);
        fake::bit_field(cls_actor, u"bHidden", 0x208, 0, 1);
        fake::field(cls_actor, u"CustomTimeDilation", u"FloatProperty", 0x20C, 4);
        const uint64_t str_elem = fake::loose_field(u"StrProperty", t::array::size);
        fake::field(cls_actor, u"Tags", u"ArrayProperty", 0x210, t::array::size, str_elem);

        // SceneComponent fields (starting at 0x220 so they don't overlap scene_component header offsets)
        fake::field(cls_scene, u"RelativeLocation", u"StructProperty", 0x220, 12, st_vec);
        fake::field(cls_scene, u"RelativeRotation", u"StructProperty", 0x22C, 12, st_rot);
        fake::field(cls_scene, u"RelativeScale3D", u"StructProperty", 0x238, 12, st_vec);
        const uint64_t mob_prop = fake::field(cls_scene, u"Mobility", u"ByteProperty", 0x244, 1, enum_mobility);
        fake::put<uint64_t>(mob_prop + t::property::inner, enum_mobility);
        fake::field(cls_scene, u"AttachParent", u"ObjectProperty", 0x248, 8, cls_scene);
        fake::field(cls_scene, u"AttachSocketName", u"NameProperty", 0x250, 8);
        const uint64_t child_elem = fake::loose_field(u"ObjectProperty", 8, cls_scene);
        fake::field(cls_scene, u"AttachChildren", u"ArrayProperty", 0x258, t::array::size, child_elem);

        // MeshComponent fields
        fake::field(cls_mesh, u"StaticMesh", u"ObjectProperty", 0x270, 8, cls_static_mesh_asset);

        // PointLightComponent fields
        fake::field(cls_light, u"Intensity", u"FloatProperty", 0x270, 4);
        fake::field(cls_light, u"LightRadius", u"FloatProperty", 0x274, 4);

        // Register reflected functions!
        register_functions();

        // Create assets
        mat_a = fake::engine_object(u"M_Red", cls_mat, 0x80);
        mat_b = fake::engine_object(u"M_Blue", cls_mat, 0x80);
        mesh_a = fake::engine_object(u"SM_Rock", cls_static_mesh_asset, 0x80);
        mesh_b = fake::engine_object(u"SM_Pillar", cls_static_mesh_asset, 0x80);
        dt_obj = fake::engine_object(u"DT_Test", cls_table, 0x80);

        loaded_assets.clear();
        loaded_assets.push_back({"/Game/Mods/test/M_Red.M_Red", tsuchi::game::to_handle(mat_a)});
        loaded_assets.push_back({"/Game/Mods/test/M_Blue.M_Blue", tsuchi::game::to_handle(mat_b)});
        loaded_assets.push_back({"/Game/Mods/test/SM_Rock.SM_Rock", tsuchi::game::to_handle(mesh_a)});
        loaded_assets.push_back({"/Game/Mods/test/SM_Pillar.SM_Pillar", tsuchi::game::to_handle(mesh_b)});
        loaded_assets.push_back({"/Game/Mods/test/DT_Test.DT_Test", tsuchi::game::to_handle(dt_obj)});
        loaded_assets.push_back({"/Game/Mods/test/BP_Chappy.Chappy_C", tsuchi::game::to_handle(cls_creature)});
    }

    uint64_t add_func(uint64_t cls, const std::u16string& fname, uint32_t bytes,
                      std::function<void(uint64_t, uint64_t)> body, uint32_t flags = 0) {
        return fake::function(cls, cls_function, fname, int32_t(bytes), 8, std::move(body), flags);
    }

    void register_functions() {
        // SceneComponent::SetMobility
        {
            const uint64_t fn = add_func(cls_scene, u"SetMobility", 8, [](uint64_t obj, uint64_t args) {
                ++mobility_calls;
                fake::put<uint8_t>(obj + 0x244, fake::get<uint8_t>(args));
            });
            fake::flag(fake::field(fn, u"NewMobility", u"ByteProperty", 0, 1), t::constant::property_param);
        }
        // SceneComponent::K2_SetRelativeLocationAndRotation
        {
            const uint64_t fn = add_func(cls_scene, u"K2_SetRelativeLocationAndRotation", 32, [](uint64_t obj, uint64_t args) {
                ++set_rel_loc_rot_calls;
                for (int i = 0; i < 3; ++i) {
                    fake::put<float>(obj + 0x220 + 4 * i, fake::get<float>(args + 4 * i));
                    fake::put<float>(obj + 0x22C + 4 * i, fake::get<float>(args + 12 + 4 * i));
                }
            });
            fake::flag(fake::field(fn, u"NewLocation", u"StructProperty", 0, 12, st_vec), t::constant::property_param);
            fake::flag(fake::field(fn, u"NewRotation", u"StructProperty", 12, 12, st_rot), t::constant::property_param);
            fake::flag(fake::bit_field(fn, u"bTeleport", 24, 0, 1), t::constant::property_param);
        }
        // SceneComponent::SetRelativeScale3D
        {
            const uint64_t fn = add_func(cls_scene, u"SetRelativeScale3D", 16, [](uint64_t obj, uint64_t args) {
                ++set_rel_scale_calls;
                for (int i = 0; i < 3; ++i) fake::put<float>(obj + 0x238 + 4 * i, fake::get<float>(args + 4 * i));
            });
            fake::flag(fake::field(fn, u"NewScale3D", u"StructProperty", 0, 12, st_vec), t::constant::property_param);
        }
        // SceneComponent::K2_AttachToComponent
        {
            const uint64_t fn = add_func(cls_scene, u"K2_AttachToComponent", 32, [](uint64_t obj, uint64_t args) {
                ++attach_calls;
                const uint64_t parent = fake::get<uint64_t>(args + 0);
                const tsuchi::game::Name sock = fake::get<tsuchi::game::Name>(args + 8);
                last_attach_parent = parent;
                char buf[128]{};
                if (tsuchi::game::name_text(sock, buf, sizeof buf)) last_attach_socket = buf;
                else last_attach_socket.clear();
                fake::put<uint64_t>(obj + 0x248, parent);
                fake::put(obj + 0x250, sock);
                fake::put<uint8_t>(args + 16, 1);
            });
            fake::flag(fake::field(fn, u"Parent", u"ObjectProperty", 0, 8, cls_scene), t::constant::property_param);
            fake::flag(fake::field(fn, u"SocketName", u"NameProperty", 8, 8), t::constant::property_param);
            fake::flag(fake::bit_field(fn, u"ReturnValue", 16, 0, 1), t::constant::property_param | t::constant::property_return);
        }
        // SceneComponent::K2_DetachFromComponent
        add_func(cls_scene, u"K2_DetachFromComponent", 8, [](uint64_t obj, uint64_t) {
            fake::put<uint64_t>(obj + 0x248, 0);
        });
        // MeshComponent::SetStaticMesh
        {
            const uint64_t fn = add_func(cls_mesh, u"SetStaticMesh", 16, [](uint64_t obj, uint64_t args) {
                ++set_static_mesh_calls;
                fake::put<uint64_t>(obj + 0x270, fake::get<uint64_t>(args + 0));
            });
            fake::flag(fake::field(fn, u"NewMesh", u"ObjectProperty", 0, 8, cls_static_mesh_asset), t::constant::property_param);
        }
        // Actor::AddComponentByClass
        {
            const uint64_t fn = add_func(cls_actor, u"AddComponentByClass", 80, [](uint64_t actor, uint64_t args) {
                const uint64_t cls = fake::get<uint64_t>(args + 0);
                const uint64_t part = fake::engine_object(u"AddedComp", cls, 0x300);
                fake::put<uint64_t>(part + t::scene_component::owner, actor);
                fake::put<float>(part + 0x238, 1.0f);
                fake::put<float>(part + 0x23C, 1.0f);
                fake::put<float>(part + 0x240, 1.0f);
                actor_parts.push_back({actor, part});
                fake::put<uint64_t>(args + 64, part);
            });
            fake::flag(fake::field(fn, u"Class", u"ClassProperty", 0, 8, cls_comp), t::constant::property_param);
            fake::flag(fake::bit_field(fn, u"bManualAttachment", 8, 0, 1), t::constant::property_param);
            fake::flag(fake::field(fn, u"RelativeTransform", u"StructProperty", 16, 48, st_transform), t::constant::property_param);
            fake::flag(fake::bit_field(fn, u"bDeferredFinish", 60, 0, 1), t::constant::property_param);
            fake::flag(fake::field(fn, u"ReturnValue", u"ObjectProperty", 64, 8, cls_comp), t::constant::property_param | t::constant::property_return);
        }
        // Actor::FinishAddComponent
        {
            const uint64_t fn = add_func(cls_actor, u"FinishAddComponent", 72, [](uint64_t, uint64_t args) {
                ++finish_add_calls;
                const uint64_t comp = fake::get<uint64_t>(args + 0);
                if (comp) intensity_at_finish_add = fake::get<float>(comp + 0x270);
            });
            fake::flag(fake::field(fn, u"Component", u"ObjectProperty", 0, 8, cls_comp), t::constant::property_param);
            fake::flag(fake::bit_field(fn, u"bManualAttachment", 8, 0, 1), t::constant::property_param);
            fake::flag(fake::field(fn, u"RelativeTransform", u"StructProperty", 16, 48, st_transform), t::constant::property_param);
        }
        // Actor::K2_DestroyActor
        add_func(cls_actor, u"K2_DestroyActor", 8, [](uint64_t actor, uint64_t) {
            ++destroy_actor_calls;
            fake::destroy(actor);
        });
        // Actor::SetActorHiddenInGame / GetActorEnableCollision / SetActorEnableCollision / IsActorTickEnabled / SetActorTickEnabled
        {
            const uint64_t fn = add_func(cls_actor, u"SetActorHiddenInGame", 8, [](uint64_t a, uint64_t args) {
                const bool h = (fake::get<uint8_t>(args) & 1) != 0;
                flags_of(a).hidden = h;
                fake::put<uint8_t>(a + 0x208, h ? 1 : 0);
            });
            fake::flag(fake::bit_field(fn, u"bNewHidden", 0, 0, 1), t::constant::property_param);
        }
        {
            const uint64_t fn = add_func(cls_actor, u"GetActorEnableCollision", 8, [](uint64_t a, uint64_t args) {
                fake::put<uint8_t>(args, flags_of(a).collision ? 1 : 0);
            });
            fake::flag(fake::bit_field(fn, u"ReturnValue", 0, 0, 1), t::constant::property_param | t::constant::property_return);
        }
        {
            const uint64_t fn = add_func(cls_actor, u"SetActorEnableCollision", 8, [](uint64_t a, uint64_t args) {
                flags_of(a).collision = (fake::get<uint8_t>(args) & 1) != 0;
            });
            fake::flag(fake::bit_field(fn, u"bNewActorEnableCollision", 0, 0, 1), t::constant::property_param);
        }
        {
            const uint64_t fn = add_func(cls_actor, u"IsActorTickEnabled", 8, [](uint64_t a, uint64_t args) {
                fake::put<uint8_t>(args, flags_of(a).tick ? 1 : 0);
            });
            fake::flag(fake::bit_field(fn, u"ReturnValue", 0, 0, 1), t::constant::property_param | t::constant::property_return);
        }
        {
            const uint64_t fn = add_func(cls_actor, u"SetActorTickEnabled", 8, [](uint64_t a, uint64_t args) {
                flags_of(a).tick = (fake::get<uint8_t>(args) & 1) != 0;
            });
            fake::flag(fake::bit_field(fn, u"bEnabled", 0, 0, 1), t::constant::property_param);
        }
        // GameplayStatics::BeginDeferredActorSpawnFromClass & FinishSpawningActor
        {
            const uint64_t fn = add_func(cls_statics, u"BeginDeferredActorSpawnFromClass", 80, [this](uint64_t, uint64_t args) {
                const uint64_t cls = fake::get<uint64_t>(args + 8);
                const uint64_t a = fake::engine_object(u"SpawnedActor", cls, 0x300);
                const uint64_t r = fake::engine_object(u"StaticMeshComponent0", cls_mesh, 0x300);
                fake::put<uint64_t>(r + t::scene_component::owner, a);
                fake::put<uint64_t>(a + 0x200, r);
                actor_parts.push_back({a, r});
                fake::put<uint64_t>(args + 64, a);
            });
            fake::put<uint32_t>(fn + t::function::flags, t::constant::function_static);
            fake::flag(fake::field(fn, u"WorldContextObject", u"ObjectProperty", 0, 8, cls_world), t::constant::property_param);
            fake::flag(fake::field(fn, u"ActorClass", u"ClassProperty", 8, 8, cls_actor), t::constant::property_param);
            fake::flag(fake::field(fn, u"SpawnTransform", u"StructProperty", 16, 48, st_transform), t::constant::property_param);
            fake::flag(fake::field(fn, u"ReturnValue", u"ObjectProperty", 64, 8, cls_actor), t::constant::property_param | t::constant::property_return);
        }
        {
            const uint64_t fn = add_func(cls_statics, u"FinishSpawningActor", 64, [](uint64_t, uint64_t) {});
            fake::put<uint32_t>(fn + t::function::flags, t::constant::function_static);
            fake::flag(fake::field(fn, u"Actor", u"ObjectProperty", 0, 8, cls_actor), t::constant::property_param);
            fake::flag(fake::field(fn, u"SpawnTransform", u"StructProperty", 16, 48, st_transform), t::constant::property_param);
        }
        // PrimitiveComponent::CreateDynamicMaterialInstance & MaterialInstanceDynamic parameter getters/setters
        {
            const uint64_t fn = add_func(cls_mesh, u"CreateDynamicMaterialInstance", 24, [this](uint64_t comp, uint64_t args) {
                const uint32_t slot = uint32_t(fake::get<int32_t>(args + 0));
                if (!mid_obj) mid_obj = fake::engine_object(u"MID_0", cls_mid, 0x80);
                tsuchi::game::set_slot_material(comp, slot, mid_obj);
                fake::put<uint64_t>(args + 8, mid_obj);
            });
            fake::flag(fake::field(fn, u"ElementIndex", u"IntProperty", 0, 4), t::constant::property_param);
            fake::flag(fake::field(fn, u"ReturnValue", u"ObjectProperty", 8, 8, cls_mid), t::constant::property_param | t::constant::property_return);
        }
        {
            const uint64_t fn = add_func(cls_mid, u"K2_GetScalarParameterValue", 16, [this](uint64_t, uint64_t args) {
                fake::put<float>(args + 8, mid_roughness);
            });
            fake::flag(fake::field(fn, u"ParameterName", u"NameProperty", 0, 8), t::constant::property_param);
            fake::flag(fake::field(fn, u"ReturnValue", u"FloatProperty", 8, 4), t::constant::property_param | t::constant::property_return);
        }
        {
            const uint64_t fn = add_func(cls_mid, u"SetScalarParameterValue", 16, [this](uint64_t, uint64_t args) {
                mid_roughness = fake::get<float>(args + 8);
            });
            fake::flag(fake::field(fn, u"ParameterName", u"NameProperty", 0, 8), t::constant::property_param);
            fake::flag(fake::field(fn, u"Value", u"FloatProperty", 8, 4), t::constant::property_param);
        }
        {
            const uint64_t fn = add_func(cls_mid, u"K2_GetVectorParameterValue", 32, [this](uint64_t, uint64_t args) {
                for (int i = 0; i < 4; ++i) fake::put<float>(args + 8 + i * 4, mid_tint[i]);
            });
            fake::flag(fake::field(fn, u"ParameterName", u"NameProperty", 0, 8), t::constant::property_param);
            fake::flag(fake::field(fn, u"ReturnValue", u"StructProperty", 8, 16, st_color), t::constant::property_param | t::constant::property_return);
        }
        {
            const uint64_t fn = add_func(cls_mid, u"SetVectorParameterValue", 32, [this](uint64_t, uint64_t args) {
                for (int i = 0; i < 4; ++i) mid_tint[i] = fake::get<float>(args + 8 + i * 4);
            });
            fake::flag(fake::field(fn, u"ParameterName", u"NameProperty", 0, 8), t::constant::property_param);
            fake::flag(fake::field(fn, u"Value", u"StructProperty", 8, 16, st_color), t::constant::property_param);
        }
    }

    void build_world() {
        actor_parts.clear();
        actor_flags.clear();
        slot_mats.clear();

        pkg_map = fake::engine_object(u"/Game/Carrot4/Maps/Cave000_F00_P", cls_pkg, 0x80);
        world = fake::engine_object(u"Cave000_F00_P", cls_world, 0x200);
        fake::put<uint64_t>(world + t::object::outer, pkg_map);

        persistent_level = fake::engine_object(u"PersistentLevel", cls_level, 0x200);
        fake::put<uint64_t>(persistent_level + t::object::outer, world);
        fake::put<uint64_t>(persistent_level + t::engine_level::owning_world, world);
        fake::put<uint64_t>(world + t::world::persistent_level, persistent_level);

        sub_pkg = fake::engine_object(u"Cave000_F00_GameArea", cls_pkg, 0x80);
        sub_level = fake::engine_object(u"PersistentLevel", cls_level, 0x200);
        fake::put<uint64_t>(sub_level + t::object::outer, sub_pkg);
        fake::put<uint64_t>(sub_level + t::engine_level::owning_world, world);

        // World->Levels = [persistent_level, sub_level]
        const uint64_t levels_arr = fake::memory(16);
        fake::put<uint64_t>(levels_arr + 0, persistent_level);
        fake::put<uint64_t>(levels_arr + 8, sub_level);
        fake::put<uint64_t>(world + t::world::levels + t::array::data, levels_arr);
        fake::put<int32_t>(world + t::world::levels + t::array::count, 2);
        fake::put<int32_t>(world + t::world::levels + t::array::max, 2);

        // Actor1 in sub_level: CMA_T02_CP_1x1_3 with StaticMeshComponent0 (Static mobility)
        actor1 = fake::engine_object(u"CMA_T02_CP_1x1_3", cls_actor, 0x300);
        fake::put<uint64_t>(actor1 + t::object::outer, sub_level);
        fake::put<float>(actor1 + 0x20C, 1.0f);
        root1 = fake::engine_object(u"StaticMeshComponent0", cls_mesh, 0x300);
        fake::put<uint64_t>(root1 + t::scene_component::owner, actor1);
        fake::put<uint64_t>(actor1 + 0x200, root1);
        fake::put<float>(root1 + 0x220, 10.0f);
        fake::put<float>(root1 + 0x224, 20.0f);
        fake::put<float>(root1 + 0x228, 30.0f);
        fake::put<float>(root1 + 0x238, 1.0f);
        fake::put<float>(root1 + 0x23C, 1.0f);
        fake::put<float>(root1 + 0x240, 1.0f);
        fake::put<uint8_t>(root1 + 0x244, 0); // Static!
        fake::put<uint64_t>(root1 + 0x270, mesh_a);
        actor_parts.push_back({actor1, root1});
        flags_of(actor1) = {actor1, false, true, true};

        // Creature1 in persistent_level (for class rule + pooling tests)
        creature1 = fake::engine_object(u"Chappy_1", cls_creature, 0x300);
        fake::put<uint64_t>(creature1 + t::object::outer, persistent_level);
        creature_root1 = fake::engine_object(u"Mesh", cls_mesh, 0x300);
        fake::put<uint64_t>(creature_root1 + t::scene_component::owner, creature1);
        fake::put<uint64_t>(creature1 + 0x200, creature_root1);
        actor_parts.push_back({creature1, creature_root1});

        // Sublevel actors = [actor1]; PersistentLevel actors = [creature1]
        const uint64_t sub_actors = fake::memory(8);
        fake::put<uint64_t>(sub_actors, actor1);
        fake::put<uint64_t>(sub_level + t::engine_level::actors + t::array::data, sub_actors);
        fake::put<int32_t>(sub_level + t::engine_level::actors + t::array::count, 1);
        fake::put<int32_t>(sub_level + t::engine_level::actors + t::array::max, 1);

        const uint64_t per_actors = fake::memory(8);
        fake::put<uint64_t>(per_actors, creature1);
        fake::put<uint64_t>(persistent_level + t::engine_level::actors + t::array::data, per_actors);
        fake::put<int32_t>(persistent_level + t::engine_level::actors + t::array::count, 1);
        fake::put<int32_t>(persistent_level + t::engine_level::actors + t::array::max, 1);

        // Generator keeper with one placement row (17179869268)
        fake_framework = fake::memory(0x1000);
        keeper = fake::memory(0x100);
        fake::put<uint64_t>(fake_framework + t::game_framework::generators, keeper);
        gen_slot = fake::memory(g::size);
        fake::put<uint64_t>(keeper + t::generator_keeper::generators + t::array::data, gen_slot);
        fake::put<int32_t>(keeper + t::generator_keeper::generators + t::array::count, 1);
        fake::put<int32_t>(keeper + t::generator_keeper::generators + t::array::max, 1);
        fake::put<uint64_t>(gen_slot + g::placement, 17179869268ull);
        fake::put<uint64_t>(gen_slot + g::class_, cls_creature);
        fake::put<uint32_t>(gen_slot + g::count, 1);
        fake::put<uint32_t>(gen_slot + g::left, 0);
        float init_loc[3] = {100.0f, 200.0f, 0.0f};
        float init_scale[3] = {1.0f, 1.0f, 1.0f};
        float init_quat[4] = {0.0f, 0.0f, 0.0f, 1.0f};
        memcpy(reinterpret_cast<void*>(gen_slot + g::transform + x::translation), init_loc, sizeof init_loc);
        memcpy(reinterpret_cast<void*>(gen_slot + g::transform + x::scale), init_scale, sizeof init_scale);
        memcpy(reinterpret_cast<void*>(gen_slot + g::transform + x::rotation), init_quat, sizeof init_quat);

        gen_actor = fake::engine_object(u"GenActor_0", cls_creature, 0x300);
        const uint64_t ga_arr = fake::memory(16);
        fake::put<uint64_t>(ga_arr, gen_actor);
        fake::put<uint64_t>(gen_slot + g::actors + t::array::data, ga_arr);
        fake::put<int32_t>(gen_slot + g::actors + t::array::count, 1);
        fake::put<int32_t>(gen_slot + g::actors + t::array::max, 2);

        t::fn::generator_spawn = [](void* slot_ptr, void*, uint32_t) {
            ++generator_spawns;
            const uint64_t s = reinterpret_cast<uint64_t>(slot_ptr);
            const uint32_t left = fake::get<uint32_t>(s + g::left);
            if (left > 0) {
                const uint64_t cls = fake::get<uint64_t>(s + g::class_);
                const uint64_t spawned = fake::engine_object(u"GenActor_Respawned", cls, 0x300);
                const uint64_t arr = fake::get<uint64_t>(s + g::actors + t::array::data);
                fake::put<uint64_t>(arr, spawned);
                fake::put<int32_t>(s + g::actors + t::array::count, 1);
                fake::put<uint32_t>(s + g::left, 0);
            }
        };

        current_world = world;
    }
};

void step_all_frames() {
    for (auto fn : frame_callbacks) fn();
}

int main() {
    WorldSetup w;
    w.init_types();
    w.build_world();

    mod_a = tsuchi::mod_create("example.mod_a", 1);
    mod_b = tsuchi::mod_create("example.mod_b", 2);
    CHECK(mod_a && mod_b);

    tsuchi::changes_start();
    CHECK(svc != nullptr);

    // ---- 1. Validation & Cycle Rejection -----------------------------------------------------------
    {
        TSUCHI_ChangeSet cs{};
        CHECK(svc->apply(mod_a, "", true, &cs) == TSUCHI_INVALID);
        CHECK(svc->apply(mod_a, "{bad json", true, &cs) == TSUCHI_INVALID);
        CHECK(svc->apply(mod_a, "{\"unknown\": 1}", true, &cs) == TSUCHI_INVALID);
        CHECK(svc->apply(mod_a, "{\"add\": {\"a\": {\"kind\": \"component\", \"class\": \"PointLightComponent\", \"to\": {\"added\": \"b\"}}, \"b\": {\"kind\": \"component\", \"class\": \"PointLightComponent\", \"to\": {\"added\": \"a\"}}}}", true, &cs) == TSUCHI_INVALID);
        CHECK(svc->apply(mod_a, "{\"change\": [{\"target\": {\"added\": \"missing\"}, \"set\": {\"bHidden\": true}}]}", true, &cs) == TSUCHI_INVALID);
        CHECK(svc->apply(mod_a, "{\"add\": {\"x\": {\"kind\": \"map\"}}}", true, &cs) == TSUCHI_UNSUPPORTED);
    }

    // Exercise the real manifest and service together. The declaration owns the
    // source document, and retracting its changes must leave that document intact.
    {
        using namespace tsuchi;
        const char* document = R"({"add":{"glow":{"kind":"component","class":"/Script/Engine.PointLightComponent",
            "to":{"class":"/Game/Mods/test/BP_Chappy.Chappy_C"},"attach":{"parent":"Mesh"},"set":{"Intensity":1200.0}}}})";
        const Json* root = read_json(document, strlen(document));
        CHECK(root && root->find("add"));
        Text problem;
        const auto first = ownership_mark(mod_a);
        for (const auto& section : sections) {
            if (strcmp(section.key, "add")) continue;
            CHECK(section.well_formed(*root->find("add"), problem));
            CHECK(section.begin(mod_a, *root->find("add"), problem) == TSUCHI_OK);
        }
        CHECK(changes_stats().active_batches == 1 && changes_stats().created_components == 1);
        release_owned_between(mod_a, first, ownership_mark(mod_a));
        CHECK(!changes_stats().active_batches && !changes_stats().created_components);
        CHECK(root->find("add")->find("glow")->find("set")->find("Intensity")->number == 1200.0);
        release_json(root);

        const char* bad[] = {
            R"({"change":[{"target":{"map":"/G/M","actor":"A","class":"C"},"set":{"X":1}}]})",
            R"({"change":[{"target":{"text":"Names","key":"X"},"set":"A","value":"B"}]})",
            R"({"add":{"broken":{"kind":"component","class":"C"}}})"
        };
        for (const char* definition : bad) {
            TSUCHI_ChangeSet batch{};
            CHECK(svc->apply(mod_a, definition, true, &batch) == TSUCHI_INVALID);
            const Json* parsed = read_json(definition, strlen(definition));
            CHECK(parsed && parsed->first);
            bool rejected = false;
            for (const auto& section : sections)
                if (!strcmp(section.key, parsed->first->name) && !section.well_formed(*parsed->first, problem)) rejected = true;
            CHECK(rejected && !changes_stats().active_batches);
            release_json(parsed);
            problem.clear();
        }
    }

    // The manifest spelling of a row and the existing editor spelling select the same row.
    {
        const char* definitions[] = {
            R"({"add":{"tip":{"kind":"table_row","to":{"table":"/Game/Mods/test/DT_Test.DT_Test"},"row":"example.mod_a:tip","from":"Base","set":{"Power":42}}}})",
            R"({"add":{"tip":{"kind":"table_row","to":{"table":"/Game/Mods/test/DT_Test.DT_Test","row":"example.mod_a:tip"},"from":"Base","set":{"Power":42}}}})"
        };
        for (const char* definition : definitions) {
            TSUCHI_ChangeSet batch{};
            CHECK(svc->apply(mod_a, definition, true, &batch) == TSUCHI_OK);
            CHECK(table_store.size() == 1 && table_store[0].row == "example.mod_a:tip");
            CHECK(svc->withdraw(mod_a, batch) == TSUCHI_OK && table_store.empty());
        }
    }

    // A backend that stops the owner releases the view in the middle of dispatch.
    {
        using namespace tsuchi;
        static unsigned calls = 0;
        register_manifest_backend(ManifestDomain::shaders, {
            [](const Json&, Text&) { return true; },
            [](TSUCHI_Mod* owner, const Json&, Text&) {
                ++calls;
                mod_stop(owner);
                return TSUCHI_OK;
            }
        });
        TSUCHI_Mod* owner = mod_create("example.stop", 3);
        const char* input = R"({"a":{"kind":"shaders","file":"a.bin"},"b":{"kind":"shaders","file":"b.bin"}})";
        const Json* add = read_json(input, strlen(input));
        CHECK(add && owner);
        Text problem;
        for (const auto& section : sections) {
            if (strcmp(section.key, "add")) continue;
            const auto status = section.begin(owner, *add, problem);
            CHECK(status == (calls ? TSUCHI_NOT_READY : TSUCHI_OK));
        }
        CHECK(calls == 1);
        problem.clear();
        release_json(add);
    }

    // ---- 2. Set values: scalars, structs, arrays, null, enum, editor-only skip, stacking, refresh --
    {
        tsuchi::change_value_stats_reset();
        render_dirty_calls = presenter_cuts = set_rel_loc_rot_calls = set_rel_scale_calls = mobility_calls = set_static_mesh_calls = set_material_calls = 0;

        const char* def_a =
            "{"
            "  \"change\": ["
            "    {\"target\": {\"map\": \"/Game/Carrot4/Maps/Cave000_F00_P\", \"level\": \"Cave000_F00_GameArea\", \"actor\": \"CMA_T02_CP_1x1_3\"},"
            "     \"set\": {\"CustomTimeDilation\": 2.5, \"Tags\": [\"alpha\", \"beta\"], \"EditorOnlyProp\": 99,"
            "               \"RootComponent.RelativeScale3D\": {\"X\": 2.0}}},"
            "    {\"target\": {\"map\": \"/Game/Carrot4/Maps/Cave000_F00_P\", \"level\": \"Cave000_F00_GameArea\", \"actor\": \"CMA_T02_CP_1x1_3\", \"component\": \"StaticMeshComponent0\"},"
            "     \"set\": {\"StaticMesh\": \"/Game/Mods/test/SM_Pillar.SM_Pillar\", \"OverrideMaterials\": [\"/Game/Mods/test/M_Red.M_Red\", null]}}"
            "  ]"
            "}";
        TSUCHI_ChangeSet batch_a{};
        CHECK(svc->apply(mod_a, def_a, true, &batch_a) == TSUCHI_OK);

        TSUCHI_ChangeSummary sum_a{};
        CHECK(svc->summary(mod_a, batch_a, &sum_a) == TSUCHI_OK);
        CHECK(sum_a.applied == 2 && sum_a.skipped == 1 && sum_a.failed == 0);
        // Scalar actor prop written
        CHECK(fake::get<float>(w.actor1 + 0x20C) == 2.5f);
        // Array Tags written (length 2)
        CHECK(fake::get<int32_t>(w.actor1 + 0x210 + t::array::count) == 2);
        // Transform and StaticMesh swap both refreshed with mobility toggle (Static -> Movable -> Static) + presenter_cut
        CHECK(fake::get<float>(w.root1 + 0x238) == 2.0f);
        CHECK(set_rel_scale_calls >= 1 && mobility_calls == 4 && fake::get<uint8_t>(w.root1 + 0x244) == 0);
        CHECK(presenter_cuts >= 1);
        // Structural StaticMesh routed through SetStaticMesh
        CHECK(set_static_mesh_calls == 1 && fake::get<uint64_t>(w.root1 + 0x270) == w.mesh_b);
        // OverrideMaterials routed through SetMaterial
        CHECK(set_material_calls >= 2 && get_slot_mat(w.root1, 0) == w.mat_a && get_slot_mat(w.root1, 1) == 0);

        // Mod B overrides CustomTimeDilation and slot 1 ONLY (indexed OverrideMaterials[1] shouldn't touch Mod A's slot 0!)
        const char* def_b =
            "{"
            "  \"change\": ["
            "    {\"target\": {\"map\": \"/Game/Carrot4/Maps/Cave000_F00_P\", \"level\": \"Cave000_F00_GameArea\", \"actor\": \"CMA_T02_CP_1x1_3\"},"
            "     \"set\": {\"CustomTimeDilation\": 4.0}},"
            "    {\"target\": {\"map\": \"/Game/Carrot4/Maps/Cave000_F00_P\", \"level\": \"Cave000_F00_GameArea\", \"actor\": \"CMA_T02_CP_1x1_3\", \"component\": \"StaticMeshComponent0\"},"
            "     \"set\": {\"OverrideMaterials[1]\": \"/Game/Mods/test/M_Blue.M_Blue\", \"StaticMesh\": null}}"
            "  ]"
            "}";
        TSUCHI_ChangeSet batch_b{};
        CHECK(svc->apply(mod_b, def_b, true, &batch_b) == TSUCHI_OK);
        CHECK(fake::get<float>(w.actor1 + 0x20C) == 4.0f);
        CHECK(get_slot_mat(w.root1, 0) == w.mat_a); // preserved!
        CHECK(get_slot_mat(w.root1, 1) == w.mat_b);
        CHECK(fake::get<uint64_t>(w.root1 + 0x270) == 0); // null cleared StaticMesh!

        // Wrong mod cannot withdraw batch_b
        CHECK(svc->withdraw(mod_a, batch_b) == TSUCHI_DENIED);

        // Withdraw Mod B -> Mod A's values return!
        CHECK(svc->withdraw(mod_b, batch_b) == TSUCHI_OK);
        CHECK(fake::get<float>(w.actor1 + 0x20C) == 2.5f);
        CHECK(get_slot_mat(w.root1, 0) == w.mat_a);
        CHECK(get_slot_mat(w.root1, 1) == 0);
        CHECK(fake::get<uint64_t>(w.root1 + 0x270) == w.mesh_b);

        // Withdraw Mod A -> Original values return!
        CHECK(svc->withdraw(mod_a, batch_a) == TSUCHI_OK);
        CHECK(fake::get<float>(w.actor1 + 0x20C) == 1.0f);
        CHECK(fake::get<int32_t>(w.actor1 + 0x210 + t::array::count) == 0);
        CHECK(fake::get<float>(w.root1 + 0x238) == 1.0f);
        CHECK(fake::get<uint64_t>(w.root1 + 0x270) == w.mesh_a);
        CHECK(get_slot_mat(w.root1, 0) == 0);
    }

    // ---- 3. Topological add (component depends on spawned actor) + deferred FinishAddComponent -----
    {
        finish_add_calls = 0;
        intensity_at_finish_add = -1.0f;
        attach_calls = 0;
        destroy_part_calls = 0;
        destroy_actor_calls = 0;

        // Deliberately list `glow` BEFORE `lamp` in JSON to verify topological ordering!
        const char* def =
            "{"
            "  \"add\": {"
            "    \"glow\": {\"kind\": \"component\", \"class\": \"/Script/Engine.PointLightComponent\","
            "               \"to\": {\"added\": \"lamp\"},"
            "               \"attach\": {\"parent\": \"StaticMeshComponent0\", \"socket\": \"BulbSocket\"},"
            "               \"set\": {\"Intensity\": 5000.0}},"
            "    \"lamp\": {\"kind\": \"actor\", \"class\": \"/Script/Engine.Actor\","
            "               \"to\": {\"map\": \"/Game/Carrot4/Maps/Cave000_F00_P\"},"
            "               \"set\": {\"CustomTimeDilation\": 3.0}}"
            "  },"
            "  \"change\": ["
            "    {\"target\": {\"added\": \"glow\"}, \"set\": {\"LightRadius\": 250.0}}"
            "  ]"
            "}";
        TSUCHI_ChangeSet cs{};
        CHECK(svc->apply(mod_a, def, true, &cs) == TSUCHI_OK);
        TSUCHI_ChangeSummary sum{};
        CHECK(svc->summary(mod_a, cs, &sum) == TSUCHI_OK);
        CHECK(sum.applied == 3 && sum.failed == 0);
        // FinishAddComponent ran AFTER Intensity was written!
        CHECK(finish_add_calls == 1 && intensity_at_finish_add == 5000.0f);
        CHECK(attach_calls == 1 && last_attach_socket == "BulbSocket");
        CHECK(tsuchi::changes_stats().created_actors == 1 && tsuchi::changes_stats().created_components == 1);

        CHECK(svc->withdraw(mod_a, cs) == TSUCHI_OK);
        CHECK(destroy_part_calls == 1 && destroy_actor_calls == 1);
        CHECK(tsuchi::changes_stats().created_actors == 0 && tsuchi::changes_stats().created_components == 0);
    }

    // ---- 4. Live remove (hide + disable collision/tick) vs withdraw restore ------------------------
    {
        destroy_actor_calls = 0;
        const char* def =
            "{\"change\": [{\"target\": {\"map\": \"/Game/Carrot4/Maps/Cave000_F00_P\", \"level\": \"Cave000_F00_GameArea\", \"actor\": \"CMA_T02_CP_1x1_3\"}, \"remove\": true}]}";
        TSUCHI_ChangeSet cs{};
        CHECK(svc->apply(mod_a, def, true, &cs) == TSUCHI_OK);
        CHECK(destroy_actor_calls == 0);
        CHECK(flags_of(w.actor1).hidden == true && flags_of(w.actor1).collision == false && flags_of(w.actor1).tick == false);
        CHECK(svc->withdraw(mod_a, cs) == TSUCHI_OK);
        CHECK(flags_of(w.actor1).hidden == false && flags_of(w.actor1).collision == true && flags_of(w.actor1).tick == true);
    }

    // ---- 5. Class rules + actor pool arrival/return (no duplicate components!) ---------------------
    {
        destroy_part_calls = 0;
        const char* def =
            "{"
            "  \"add\": {"
            "    \"sparkles\": {\"kind\": \"component\", \"class\": \"/Script/Engine.PointLightComponent\","
            "                   \"to\": {\"class\": \"/Game/Mods/test/BP_Chappy.Chappy_C\"},"
            "                   \"attach\": {\"parent\": \"Mesh\"},"
            "                   \"set\": {\"Intensity\": 1200.0}}"
            "  }"
            "}";
        TSUCHI_ChangeSet cs{};
        CHECK(svc->apply(mod_a, def, true, &cs) == TSUCHI_OK);
        // Applied to existing creature1
        CHECK(tsuchi::changes_stats().created_components == 1);

        // Simulate creature1 returning to actor pool -> component destroyed, pool_cleanups increments
        const uint64_t ch = tsuchi::game::to_handle(w.creature1);
        for (auto cb : left_cbs) cb(w.creature1, ch, tsuchi::ActorLeft::put_away);
        CHECK(destroy_part_calls == 1 && tsuchi::changes_stats().created_components == 0);
        CHECK(tsuchi::changes_stats().pool_cleanups == 1);

        // Simulate creature1 taken out of actor pool again -> gets exactly 1 fresh component
        for (auto cb : entered_cbs) cb(w.creature1, ch);
        CHECK(tsuchi::changes_stats().created_components == 1);

        CHECK(svc->withdraw(mod_a, cs) == TSUCHI_OK);
        CHECK(tsuchi::changes_stats().created_components == 0);
    }

    // ---- 6. Placement row live edit + respawn via generator_keeper ---------------------------------
    {
        generator_spawns = 0;
        destroy_actor_calls = 0;
        const char* unrelated = R"({"change":[{"target":{"placements":"/Game/Unrelated/OtherMap","row":"17179869268"},"remove":true}]})";
        TSUCHI_ChangeSet other{};
        CHECK(svc->apply(mod_a, unrelated, true, &other) == TSUCHI_OK);
        CHECK(svc->withdraw(mod_a, other) == TSUCHI_OK);
        CHECK(!destroy_actor_calls && !generator_spawns);
        const char* def =
            "{\"change\": [{\"target\": {\"placements\": \"/Game/Carrot4/Maps/AP_Cave000\", \"row\": \"17179869268\"},"
            " \"set\": {\"RelativeLocation\": {\"X\": 555.0, \"Y\": -25.0, \"Z\": 10.0}}}]}";
        TSUCHI_ChangeSet cs{};
        CHECK(svc->apply(mod_a, def, true, &cs) == TSUCHI_OK);
        CHECK(destroy_actor_calls == 1 && generator_spawns == 1);
        float loc[3]{};
        memcpy(loc, reinterpret_cast<void*>(w.gen_slot + g::transform + x::translation), sizeof loc);
        CHECK(loc[0] == 555.0f && loc[1] == -25.0f && loc[2] == 10.0f);

        // Withdraw restores original transform (100, 200, 0) and respawns
        CHECK(svc->withdraw(mod_a, cs) == TSUCHI_OK);
        CHECK(generator_spawns == 2);
        memcpy(loc, reinterpret_cast<void*>(w.gen_slot + g::transform + x::translation), sizeof loc);
        CHECK(loc[0] == 100.0f && loc[1] == 200.0f && loc[2] == 0.0f);

        // A new world reuses the number in a different package. Neither replay nor
        // withdrawal before the frame callback may touch that world's actors.
        for (bool replay : {false, true}) {
            CHECK(svc->apply(mod_a, def, true, &cs) == TSUCHI_OK);
            CHECK(fake::get<float>(w.gen_slot + g::transform + x::translation) == 555.0f);
            const auto spawned = generator_spawns, destroyed = destroy_actor_calls;
            w.build_world();
            loaded_package = "/Game/Unrelated/OtherMap";
            if (replay) step_all_frames();
            CHECK(svc->withdraw(mod_a, cs) == TSUCHI_OK);
            CHECK(generator_spawns == spawned && destroy_actor_calls == destroyed);
            CHECK(fake::get<float>(w.gen_slot + g::transform + x::translation) == 100.0f);
            loaded_package = "/Game/Carrot4/Maps/AP_Cave000";
        }
    }

    const char* hide = R"({"change":[{"target":{"map":"/Game/Carrot4/Maps/Cave000_F00_P","level":"Cave000_F00_GameArea","actor":"CMA_T02_CP_1x1_3"},"remove":true}]})";
    for (bool reverse : {false, true}) {
        TSUCHI_ChangeSet a{}, b{};
        CHECK(svc->apply(mod_a, hide, true, &a) == TSUCHI_OK);
        CHECK(svc->apply(mod_b, hide, true, &b) == TSUCHI_OK);
        CHECK(svc->withdraw(reverse ? mod_b : mod_a, reverse ? b : a) == TSUCHI_OK);
        CHECK(flags_of(w.actor1).hidden && !flags_of(w.actor1).collision && !flags_of(w.actor1).tick);
        CHECK(svc->withdraw(reverse ? mod_a : mod_b, reverse ? a : b) == TSUCHI_OK);
        CHECK(!flags_of(w.actor1).hidden && flags_of(w.actor1).collision && flags_of(w.actor1).tick);
    }

    // A setter starts another batch during restoration and forces the originals list to grow.
    {
        static TSUCHI_ChangeSet nested{};
        TSUCHI_ChangeSet outer{};
        const char* def = R"({"change":[{"target":{"map":"/Game/Carrot4/Maps/Cave000_F00_P","level":"Cave000_F00_GameArea","actor":"CMA_T02_CP_1x1_3","component":"StaticMeshComponent0"},"set":{"OverrideMaterials[0]":"/Game/Mods/test/M_Red.M_Red"}}]})";
        CHECK(svc->apply(mod_a, def, true, &outer) == TSUCHI_OK);
        on_material_set = [] {
            on_material_set = nullptr;
            std::string body = R"({"change":[{"target":{"map":"/Game/Carrot4/Maps/Cave000_F00_P","level":"Cave000_F00_GameArea","actor":"CMA_T02_CP_1x1_3","component":"StaticMeshComponent0"},"set":{)";
            for (unsigned i = 1; i <= 64; ++i) {
                if (i > 1) body += ",";
                body += "\"OverrideMaterials[" + std::to_string(i) + "]\":\"/Game/Mods/test/M_Blue.M_Blue\"";
            }
            body += "}}]}";
            CHECK(svc->apply(mod_b, body.c_str(), true, &nested) == TSUCHI_OK);
        };
        CHECK(svc->withdraw(mod_a, outer) == TSUCHI_OK);
        CHECK(!on_material_set && !get_slot_mat(w.root1, 0) && get_slot_mat(w.root1, 64) == w.mat_b);
        CHECK(svc->withdraw(mod_b, nested) == TSUCHI_OK);
        for (unsigned i = 1; i <= 64; ++i) CHECK(!get_slot_mat(w.root1, i));
    }

    {
        const char* seven = R"({"change":[{"target":{"map":"/Game/Carrot4/Maps/Cave000_F00_P","level":"Cave000_F00_GameArea","actor":"CMA_T02_CP_1x1_3"},"set":{"CustomTimeDilation":7}}]})";
        const char* eight = R"({"change":[{"target":{"map":"/Game/Carrot4/Maps/Cave000_F00_P","level":"Cave000_F00_GameArea","actor":"CMA_T02_CP_1x1_3"},"set":{"CustomTimeDilation":8}}]})";
        TSUCHI_ChangeSet a{}, b{}, c{};
        CHECK(svc->apply(mod_a, seven, true, &b) == TSUCHI_OK);
        w.build_world();
        CHECK(svc->apply(mod_b, hide, true, &a) == TSUCHI_OK);
        CHECK(fake::get<float>(w.actor1 + 0x20C) == 7.0f);
        CHECK(svc->withdraw(mod_b, a) == TSUCHI_OK);
        CHECK(svc->withdraw(mod_a, b) == TSUCHI_OK);

        CHECK(svc->apply(mod_a, hide, true, &a) == TSUCHI_OK);
        CHECK(svc->apply(mod_a, seven, true, &b) == TSUCHI_OK);
        CHECK(svc->apply(mod_a, eight, true, &c) == TSUCHI_OK);
        CHECK(svc->withdraw(mod_a, a) == TSUCHI_OK);
        w.build_world();
        step_all_frames();
        CHECK(fake::get<float>(w.actor1 + 0x20C) == 8.0f);
        CHECK(svc->withdraw(mod_a, c) == TSUCHI_OK);
        CHECK(fake::get<float>(w.actor1 + 0x20C) == 7.0f);
        CHECK(svc->withdraw(mod_a, b) == TSUCHI_OK);
    }

    // ---- 7. DataTable + Text targets + Map reload replay -------------------------------------------
    {
        const char* def =
            "{"
            "  \"change\": ["
            "    {\"target\": {\"map\": \"/Game/Carrot4/Maps/Cave000_F00_P\", \"level\": \"Cave000_F00_GameArea\", \"actor\": \"CMA_T02_CP_1x1_3\"},"
            "     \"set\": {\"CustomTimeDilation\": 7.0}},"
            "    {\"target\": {\"text\": \"UI_Main\", \"key\": \"Title\"}, \"value\": \"Live Edited\"},"
            "    {\"target\": {\"table\": \"/Game/Mods/test/DT_Test.DT_Test\", \"row\": \"RowA\"}, \"set\": {\"Power\": 42}}"
            "  ]"
            "}";
        TSUCHI_ChangeSet cs{};
        CHECK(svc->apply(mod_a, def, true, &cs) == TSUCHI_OK);
        CHECK(fake::get<float>(w.actor1 + 0x20C) == 7.0f);
        CHECK(text_store.size() == 1 && text_store[0].value == "Live Edited");
        CHECK(table_store.size() == 1 && table_store[0].num == 42.0);

        const char* newer = R"({"change":[{"target":{"text":"UI_Main","key":"Title"},"set":"Second"},
            {"target":{"table":"/Game/Mods/test/DT_Test.DT_Test","row":"RowA"},"set":{"Power":72}}]})";
        const char* newest = R"({"change":[{"target":{"text":"UI_Main","key":"Title"},"set":"Third"},
            {"target":{"table":"/Game/Mods/test/DT_Test.DT_Test","row":"RowA"},"set":{"Power":87}}]})";
        TSUCHI_ChangeSet middle{}, top{};
        CHECK(svc->apply(mod_a, newer, true, &middle) == TSUCHI_OK);
        CHECK(svc->apply(mod_a, newest, true, &top) == TSUCHI_OK);
        CHECK(svc->withdraw(mod_a, middle) == TSUCHI_OK);
        CHECK(text_store.size() == 1 && text_store[0].value == "Third");
        CHECK(table_store.size() == 1 && table_store[0].num == 87.0);
        CHECK(svc->withdraw(mod_a, top) == TSUCHI_OK);
        CHECK(text_store.size() == 1 && text_store[0].value == "Live Edited");

        CHECK(table_store.size() == 1 && table_store[0].num == 42.0);
        const auto replays = tsuchi::changes_stats().reload_replays;
        // Simulate map reload: new world instance for same map path
        w.build_world();
        CHECK(fake::get<float>(w.actor1 + 0x20C) == 1.0f);
        step_all_frames();
        // Active batch automatically re-applied to the reloaded world!
        CHECK(fake::get<float>(w.actor1 + 0x20C) == 7.0f);
        CHECK(tsuchi::changes_stats().reload_replays == replays + 1);

        // Explicit withdraw restores actor, text, and table overrides immediately
        CHECK(svc->withdraw(mod_a, cs) == TSUCHI_OK);
        CHECK(fake::get<float>(w.actor1 + 0x20C) == 1.0f);
        CHECK(text_store.empty() && table_store.empty());
        CHECK(tsuchi::changes_stats().active_batches == 0);

        // Re-apply and verify mod_stop automatically withdraws active world batches
        CHECK(svc->apply(mod_a, "{\"change\": [{\"target\": {\"map\": \"/Game/Carrot4/Maps/Cave000_F00_P\", \"level\": \"Cave000_F00_GameArea\", \"actor\": \"CMA_T02_CP_1x1_3\"}, \"set\": {\"CustomTimeDilation\": 9.0}}]}", true, &cs) == TSUCHI_OK);
        CHECK(fake::get<float>(w.actor1 + 0x20C) == 9.0f);
        TSUCHI_ChangeSet first{}, second{};
        CHECK(svc->apply(mod_a, hide, true, &first) == TSUCHI_OK);
        CHECK(svc->apply(mod_b, hide, true, &second) == TSUCHI_OK);
        tsuchi::mod_stop(mod_a);
        CHECK(flags_of(w.actor1).hidden);
        CHECK(svc->withdraw(mod_b, second) == TSUCHI_OK);
        CHECK(!flags_of(w.actor1).hidden && flags_of(w.actor1).collision && flags_of(w.actor1).tick);
        CHECK(fake::get<float>(w.actor1 + 0x20C) == 1.0f);
        CHECK(tsuchi::changes_stats().active_batches == 0);
    }

    // ---- 8. MaterialInstanceDynamic parameters without cooking (create MID, update, restore slot) ---
    {
        tsuchi::game::set_slot_material(w.root1, 0, w.mat_a);
        w.mid_roughness = 0.5f;
        w.mid_tint[0] = 1.0f; w.mid_tint[1] = 1.0f; w.mid_tint[2] = 1.0f; w.mid_tint[3] = 1.0f;
        const char* def =
            "{\"change\": [{\"target\": {\"map\": \"/Game/Carrot4/Maps/Cave000_F00_P\", \"level\": \"Cave000_F00_GameArea\", \"actor\": \"CMA_T02_CP_1x1_3\", \"component\": \"StaticMeshComponent0\"},"
            " \"set\": {\"MaterialParameters[0].Scalar.Roughness\": 0.15, \"MaterialParameters[0].Vector.BaseTint\": {\"R\": 0.2, \"G\": 0.8, \"B\": 0.4, \"A\": 1.0}}}]}";
        TSUCHI_ChangeSet cs{};
        CHECK(svc->apply(mod_b, def, true, &cs) == TSUCHI_OK);
        CHECK(tsuchi::game::slot_override(w.root1, 0) == w.mid_obj);
        CHECK(w.mid_roughness > 0.14f && w.mid_roughness < 0.16f);
        CHECK(w.mid_tint[0] > 0.19f && w.mid_tint[1] > 0.79f && w.mid_tint[2] > 0.39f);

        // Withdrawing restores original parameters AND restores original mat_a in slot 0!
        CHECK(svc->withdraw(mod_b, cs) == TSUCHI_OK);
        CHECK(w.mid_roughness > 0.49f && w.mid_roughness < 0.51f);
        CHECK(tsuchi::game::slot_override(w.root1, 0) == w.mat_a);
    }

    tsuchi::changes_reset_for_test();
    puts("Changes applier checks passed");
    return 0;
}
