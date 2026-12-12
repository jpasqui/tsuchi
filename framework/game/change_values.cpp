// Generalized stacked property applier and restorer for the unified change format.
#include "change_values.h"

#include <string.h>

#include "engine_call.h"
#include "game.h"
#include "host.h"
#include "json.h"
#include "list.h"
#include "map_tools.h"
#include "mods.h"
#include "objects.h"
#include "object_retention.h"
#include "parts.h"
#include "presenter_scene.h"
#include "reflect.h"
#include "reflection.h"
#include "registry.h"
#include "text.h"

namespace tsuchi {
namespace {

namespace t = game::table;
using maps::join;

constexpr uint32_t kMaxDepth = 8;
constexpr uint32_t kMaxArrayElements = 4096;
constexpr uint32_t kMostAttached = 64;

enum class StoredKind : uint8_t {
    none,
    boolean,
    integer,
    number,
    object,
    text,
    array,
    struct_fields,
};

struct StoredField;

struct StoredValue {
    StoredKind kind = StoredKind::none;
    bool boolean = false;
    bool retained = false;
    int64_t integer = 0;
    double number = 0;
    uint64_t object = 0; // handle
    Text text{};
    StoredValue* items = nullptr;
    uint32_t item_count = 0;
    StoredField* fields = nullptr;
    uint32_t field_count = 0;
};

struct StoredField {
    Text name{};
    StoredValue value{};
};

void clear_stored(StoredValue& v) {
    if (v.retained && v.object) release_game_object(v.object);
    v.text.clear();
    if (v.items) {
        for (uint32_t i = 0; i < v.item_count; ++i) clear_stored(v.items[i]);
        release(v.items);
    }
    if (v.fields) {
        for (uint32_t i = 0; i < v.field_count; ++i) {
            v.fields[i].name.clear();
            clear_stored(v.fields[i].value);
        }
        release(v.fields);
    }
    v = StoredValue{};
}

// Move-transfers ownership without reallocating or touching retain counts.
StoredValue take_stored(StoredValue& from) {
    StoredValue out = from;
    from = StoredValue{};
    return out;
}

bool retain_into(StoredValue& v, uint64_t handle) {
    v.kind = StoredKind::object;
    v.object = handle;
    v.retained = false;
    if (!handle) return true;
    v.retained = retain_game_object(handle);
    return v.retained;
}

// ---- String & path helpers -------------------------------------------------------------------------

char lower_char(char c) { return c >= 'A' && c <= 'Z' ? char(c + 32) : c; }

bool same_ci(const char* a, const char* b) {
    for (;; ++a, ++b) {
        const char x = lower_char(*a), y = lower_char(*b);
        if (x != y) return false;
        if (!x) return true;
    }
}

bool starts_ci(const char* text, const char* prefix) {
    for (; *prefix; ++text, ++prefix)
        if (lower_char(*text) != lower_char(*prefix)) return false;
    return true;
}

void format_indexed(char* out, size_t capacity, const char* base, uint32_t index) {
    char digits[12];
    uint32_t count = 0;
    do digits[count++] = char('0' + index % 10);
    while (index /= 10);
    const size_t length = strlen(base);
    if (length + count + 3 > capacity) {
        out[0] = 0;
        return;
    }
    memcpy(out, base, length);
    char* at = out + length;
    *at++ = '[';
    while (count) *at++ = digits[--count];
    *at++ = ']';
    *at = 0;
}

// Parses "OverrideMaterials[N]" (case-insensitive). Returns true if matched.
bool parse_material_slot_path(const char* path, uint32_t& slot) {
    const char* prefix = "OverrideMaterials[";
    const size_t plen = strlen(prefix);
    if (!starts_ci(path, prefix)) return false;
    const char* p = path + plen;
    if (*p < '0' || *p > '9') return false;
    uint64_t n = 0;
    for (; *p >= '0' && *p <= '9'; ++p) {
        n = n * 10 + uint64_t(*p - '0');
        if (n > 1024) return false;
    }
    if (*p != ']' || p[1] != 0) return false;
    slot = uint32_t(n);
    return true;
}

enum class MidParamKind : uint8_t { none, scalar, vector, texture };

// Parses "MaterialParameters[N].Scalar.<Name>" / ".Vector.<Name>" / ".Texture.<Name>".
bool parse_mid_param_path(const char* path, uint32_t& slot, MidParamKind& kind, const char*& param_name) {
    const char* prefix = "MaterialParameters[";
    const size_t plen = strlen(prefix);
    if (!starts_ci(path, prefix)) return false;
    const char* p = path + plen;
    if (*p < '0' || *p > '9') return false;
    uint64_t n = 0;
    for (; *p >= '0' && *p <= '9'; ++p) {
        n = n * 10 + uint64_t(*p - '0');
        if (n > 1024) return false;
    }
    if (*p != ']' || p[1] != '.') return false;
    p += 2;
    if (starts_ci(p, "Scalar.")) {
        kind = MidParamKind::scalar;
        p += 7;
    } else if (starts_ci(p, "Vector.")) {
        kind = MidParamKind::vector;
        p += 7;
    } else if (starts_ci(p, "Texture.")) {
        kind = MidParamKind::texture;
        p += 8;
    } else {
        return false;
    }
    if (!*p) return false;
    slot = uint32_t(n);
    param_name = p;
    return true;
}

enum class RefreshTier : uint8_t { none, transform, render_state, reregister, material };

bool is_transform_field(const char* path) {
    return same_ci(path, "RelativeLocation") || starts_ci(path, "RelativeLocation.") ||
           same_ci(path, "RelativeRotation") || starts_ci(path, "RelativeRotation.") ||
           same_ci(path, "RelativeScale3D") || starts_ci(path, "RelativeScale3D.");
}

bool is_structural_field(const char* path) {
    return same_ci(path, "StaticMesh") || same_ci(path, "SkeletalMesh") ||
           same_ci(path, "BoxExtent") || starts_ci(path, "BoxExtent.") ||
           same_ci(path, "SphereRadius") || same_ci(path, "CapsuleHalfHeight") ||
           same_ci(path, "CapsuleRadius") || starts_ci(path, "BodyInstance.") ||
           same_ci(path, "CollisionEnabled") || same_ci(path, "Mobility");
}

RefreshTier refresh_tier_for(uint64_t object_addr, const char* path, bool is_material_slot) {
    if (is_material_slot) return RefreshTier::material;
    if (!object_addr) return RefreshTier::none;
    if (game::is_scene_part(object_addr) && is_transform_field(path)) return RefreshTier::transform;
    if (game::is_part(object_addr) && is_structural_field(path)) return RefreshTier::reregister;
    if (game::is_part(object_addr)) return RefreshTier::render_state;
    return RefreshTier::none;
}

// ---- Stacked Say / Original tables -----------------------------------------------------------------

struct Say {
    uint64_t owner;
    uint64_t order;
    TSUCHI_Mod* mod;
    uint64_t source;
    uint64_t object;
    Text path;
    bool is_material_slot;
    uint32_t slot;
    bool early;
    StoredValue wanted;
};

struct Original {
    uint64_t object;
    Text path;
    bool is_material_slot;
    uint32_t slot;
    bool changed;
    StoredValue before;
};

struct MidSlot {
    uint64_t object;
    uint32_t slot;
    uint64_t mid;               // retained handle
    uint64_t original_override; // retained handle (0 if none)
};

List<Say> says;
List<Original> originals;
List<MidSlot> mid_slots;
uint64_t next_order = 1;
ChangeValueStats stats{};

// Pending transform refreshes accumulated during one apply/withdraw pass.
struct PendingTransform {
    uint64_t component;
    bool early;
};

bool add_pending_transform(List<PendingTransform>& list, uint64_t component, bool early) {
    for (uint32_t i = 0; i < list.count; ++i)
        if (list[i].component == component) {
            list[i].early = list[i].early && early;
            return true;
        }
    return list.add(PendingTransform{component, early}) != nullptr;
}

// ---- Low-level reflection reads & writes -----------------------------------------------------------

TSUCHI_Result read_raw(uint64_t object, const char* path, TSUCHI_Value& out) {
    const uint64_t address = game::from_handle(object);
    return address ? read_at(game::type_of(address), address, path, &out) : TSUCHI_NOT_FOUND;
}

// Follow object-reference hops (or component object names on an actor) along a dotted path
// so each say is keyed on its final owning UObject.
bool land_path(uint64_t target, const char* path, uint64_t& object, const char*& rest) {
    object = target;
    rest = path;
    if (starts_ci(rest, "MaterialParameters[")) return true;
    char before[game::kNameBytes];
    for (size_t i = 0; rest[i];) {
        if (rest[i] != '.') { ++i; continue; }
        if (i == 0 || i >= sizeof before) return false;
        memcpy(before, rest, i);
        before[i] = 0;
        TSUCHI_Value at{};
        if (read_raw(object, before, at) == TSUCHI_OK) {
            if (at.kind != TSUCHI_VALUE_OBJECT) { ++i; continue; }
            if (!at.as.object.id) return false;
            object = at.as.object.id;
        } else {
            // Component object name hop (e.g. "StaticMeshComponent0.RelativeLocation") on an actor.
            const uint64_t addr = game::from_handle(object);
            if (!addr || !game::is_engine_actor(addr)) return false;
            struct Search { const char* want; uint64_t found; } s{before, 0};
            game::each_part(addr, [](void* ctx, uint64_t part) {
                auto& q = *static_cast<Search*>(ctx);
                if (q.found) return;
                char name[game::kNameBytes];
                if (game::name_text(game::name_of(part), name, sizeof name) && same_ci(name, q.want)) q.found = part;
            }, &s);
            if (!s.found) return false;
            object = game::to_handle(s.found);
        }
        rest += i + 1;
        i = 0;
        if (!rest[0]) return false;
        if (starts_ci(rest, "MaterialParameters[")) return true;
    }
    return true;
}

// ---- Snapshot & write StoredValue ------------------------------------------------------------------

TSUCHI_Result snapshot_value(uint64_t type, uint64_t base, const char* path, StoredValue& out, uint32_t depth);

TSUCHI_Result snapshot_struct(uint64_t struct_type, uint64_t struct_base, StoredValue& out, uint32_t depth) {
    if (depth >= kMaxDepth) return TSUCHI_UNSUPPORTED;
    uint32_t count = 0;
    for (; game::field_at(struct_type, count, true) && count < 256; ++count) {}
    out.kind = StoredKind::struct_fields;
    if (!count) return TSUCHI_OK;
    auto* list = static_cast<StoredField*>(allocate(sizeof(StoredField) * count));
    if (!list) return TSUCHI_NO_MEMORY;
    memset(list, 0, sizeof(StoredField) * count);
    uint32_t kept = 0;
    for (uint32_t i = 0; i < count; ++i) {
        const uint64_t prop = game::field_at(struct_type, i, true);
        char name[game::kNameBytes];
        if (!prop || !game::name_text(game::field_name(prop), name, sizeof name) || !name[0]) continue;
        StoredValue field_val{};
        if (snapshot_value(struct_type, struct_base, name, field_val, depth + 1) != TSUCHI_OK) {
            clear_stored(field_val);
            continue;
        }
        if (!list[kept].name.set(name)) {
            clear_stored(field_val);
            out.fields = list;
            out.field_count = kept;
            clear_stored(out);
            return TSUCHI_NO_MEMORY;
        }
        list[kept].value = take_stored(field_val);
        ++kept;
    }
    out.fields = list;
    out.field_count = kept;
    return TSUCHI_OK;
}

TSUCHI_Result snapshot_value(uint64_t type, uint64_t base, const char* path, StoredValue& out, uint32_t depth) {
    if (depth >= kMaxDepth) return TSUCHI_UNSUPPORTED;
    TSUCHI_Value v{};
    TSUCHI_Result r = read_at(type, base, path, &v);
    if (r != TSUCHI_OK) return r;
    switch (v.kind) {
    case TSUCHI_VALUE_NONE:
        out.kind = StoredKind::none;
        return TSUCHI_OK;
    case TSUCHI_VALUE_BOOLEAN:
        out.kind = StoredKind::boolean;
        out.boolean = v.as.boolean;
        return TSUCHI_OK;
    case TSUCHI_VALUE_INTEGER:
        out.kind = StoredKind::integer;
        out.integer = v.as.integer;
        return TSUCHI_OK;
    case TSUCHI_VALUE_NUMBER:
        out.kind = StoredKind::number;
        out.number = v.as.number;
        return TSUCHI_OK;
    case TSUCHI_VALUE_OBJECT:
        return retain_into(out, v.as.object.id) ? TSUCHI_OK : TSUCHI_NO_MEMORY;
    case TSUCHI_VALUE_TEXT: {
        out.kind = StoredKind::text;
        uint64_t needed = 0;
        if (!out.text.reserve(v.count ? v.count : 1)) return TSUCHI_NO_MEMORY;
        r = text_at(type, base, path, out.text.data, out.text.capacity, &needed);
        if (r == TSUCHI_CAPACITY && needed > 0) {
            if (!out.text.reserve(size_t(needed))) return TSUCHI_NO_MEMORY;
            r = text_at(type, base, path, out.text.data, out.text.capacity, &needed);
        }
        return r;
    }
    case TSUCHI_VALUE_STRUCT: {
        game::Place place{};
        uint64_t stype = 0, sbase = 0;
        r = game::find_place(type, base, path, place);
        if (r == TSUCHI_OK) r = game::struct_at(place, stype, sbase);
        return r == TSUCHI_OK ? snapshot_struct(stype, sbase, out, depth) : r;
    }
    case TSUCHI_VALUE_ARRAY: {
        if (v.count > kMaxArrayElements) return TSUCHI_CAPACITY;
        out.kind = StoredKind::array;
        if (!v.count) return TSUCHI_OK;
        auto* arr = static_cast<StoredValue*>(allocate(sizeof(StoredValue) * v.count));
        if (!arr) return TSUCHI_NO_MEMORY;
        memset(arr, 0, sizeof(StoredValue) * v.count);
        out.items = arr;
        out.item_count = v.count;
        char elem_path[game::kNameBytes + 24];
        for (uint32_t i = 0; i < v.count; ++i) {
            format_indexed(elem_path, sizeof elem_path, path, i);
            if (!elem_path[0]) { clear_stored(out); return TSUCHI_CAPACITY; }
            r = snapshot_value(type, base, elem_path, out.items[i], depth + 1);
            if (r != TSUCHI_OK) { clear_stored(out); return r; }
        }
        return TSUCHI_OK;
    }
    default:
        return TSUCHI_UNSUPPORTED;
    }
}

TSUCHI_Result write_stored(uint64_t type, uint64_t base, const char* path, const StoredValue& v, uint32_t depth);

TSUCHI_Result write_stored_struct(uint64_t type, uint64_t base, const char* prefix, const StoredValue& v, uint32_t depth) {
    if (depth >= kMaxDepth) return TSUCHI_UNSUPPORTED;
    for (uint32_t i = 0; i < v.field_count; ++i) {
        Text child;
        if (!join(child, prefix, ".", v.fields[i].name.get())) return TSUCHI_NO_MEMORY;
        const TSUCHI_Result r = write_stored(type, base, child.get(), v.fields[i].value, depth + 1);
        child.clear();
        if (r != TSUCHI_OK) return r;
    }
    return TSUCHI_OK;
}

TSUCHI_Result write_stored(uint64_t type, uint64_t base, const char* path, const StoredValue& v, uint32_t depth) {
    if (depth >= kMaxDepth) return TSUCHI_UNSUPPORTED;
    switch (v.kind) {
    case StoredKind::none: {
        TSUCHI_Value none{};
        none.kind = TSUCHI_VALUE_NONE;
        return write_at(type, base, path, &none);
    }
    case StoredKind::boolean: {
        TSUCHI_Value val{};
        val.kind = TSUCHI_VALUE_BOOLEAN;
        val.as.boolean = v.boolean;
        return write_at(type, base, path, &val);
    }
    case StoredKind::integer: {
        TSUCHI_Value val{};
        val.kind = TSUCHI_VALUE_INTEGER;
        val.as.integer = v.integer;
        return write_at(type, base, path, &val);
    }
    case StoredKind::number: {
        TSUCHI_Value val{};
        val.kind = TSUCHI_VALUE_NUMBER;
        val.as.number = v.number;
        return write_at(type, base, path, &val);
    }
    case StoredKind::object: {
        TSUCHI_Value val{};
        if (v.object) {
            val.kind = TSUCHI_VALUE_OBJECT;
            val.as.object.id = v.object;
        } else {
            val.kind = TSUCHI_VALUE_NONE;
        }
        return write_at(type, base, path, &val);
    }
    case StoredKind::text:
        return write_text_at(type, base, path, v.text.get());
    case StoredKind::struct_fields:
        return write_stored_struct(type, base, path, v, depth);
    case StoredKind::array: {
        TSUCHI_Result r = resize_at(type, base, path, v.item_count);
        if (r != TSUCHI_OK) return r;
        char elem_path[game::kNameBytes + 24];
        for (uint32_t i = 0; i < v.item_count; ++i) {
            format_indexed(elem_path, sizeof elem_path, path, i);
            if (!elem_path[0]) return TSUCHI_CAPACITY;
            r = write_stored(type, base, elem_path, v.items[i], depth + 1);
            if (r != TSUCHI_OK) return r;
        }
        return TSUCHI_OK;
    }
    }
    return TSUCHI_UNSUPPORTED;
}

// ---- Tiered refresh helpers ------------------------------------------------------------------------

struct MobilitySaved {
    uint64_t component;
    int64_t was;
};

bool gather_attached_mobility(uint64_t component, MobilitySaved (&found)[kMostAttached], uint32_t& count, int depth) {
    TSUCHI_Value how{}, children{};
    if (count >= kMostAttached || depth > 16) return false;
    for (uint32_t i = 0; i < count; ++i)
        if (found[i].component == component) return false;
    if (read_raw(component, "Mobility", how) != TSUCHI_OK || how.kind != TSUCHI_VALUE_INTEGER) return false;
    found[count++] = {component, how.as.integer};
    if (read_raw(component, "AttachChildren", children) != TSUCHI_OK || children.kind != TSUCHI_VALUE_ARRAY) return true;
    for (uint32_t i = 0; i < children.count; ++i) {
        char path[40];
        TSUCHI_Value child{};
        format_indexed(path, sizeof path, "AttachChildren", i);
        if (read_raw(component, path, child) == TSUCHI_OK && child.kind == TSUCHI_VALUE_OBJECT && child.as.object.id)
            gather_attached_mobility(child.as.object.id, found, count, depth + 1);
    }
    return true;
}

void set_component_mobility(uint64_t comp_handle, int64_t value, bool early) {
    const uint64_t addr = game::from_handle(comp_handle);
    if (!addr) return;
    game::EngineCall call(addr, "SetMobility");
    if (call.ready() == TSUCHI_OK && call.set("NewMobility", game::integer_value(value)) == TSUCHI_OK) {
        if (early) {
            if (call.invoke_before_play() == TSUCHI_UNSUPPORTED) call.invoke();
        } else {
            call.invoke();
        }
    }
}

void refresh_component_transform(uint64_t comp_handle, bool early) {
    const uint64_t comp = game::from_handle(comp_handle);
    if (!comp || !game::is_scene_part(comp)) return;
    double loc[3]{}, rot[3]{}, scale[3]{1, 1, 1};
    const char* const kLoc[3] = {"RelativeLocation.X", "RelativeLocation.Y", "RelativeLocation.Z"};
    const char* const kRot[3] = {"RelativeRotation.Pitch", "RelativeRotation.Yaw", "RelativeRotation.Roll"};
    const char* const kScale[3] = {"RelativeScale3D.X", "RelativeScale3D.Y", "RelativeScale3D.Z"};
    auto read_vec = [&](const char* const names[3], double out[3]) {
        for (int i = 0; i < 3; ++i) {
            TSUCHI_Value v{};
            if (read_raw(comp_handle, names[i], v) != TSUCHI_OK) return false;
            if (v.kind == TSUCHI_VALUE_NUMBER) out[i] = v.as.number;
            else if (v.kind == TSUCHI_VALUE_INTEGER) out[i] = double(v.as.integer);
            else return false;
        }
        return true;
    };
    const bool has_loc = read_vec(kLoc, loc);
    const bool has_rot = read_vec(kRot, rot);
    const bool has_scale = read_vec(kScale, scale);

    const int64_t kMovable = int64_t(t::constant::mobility_movable);
    MobilitySaved saved[kMostAttached];
    uint32_t saved_count = 0;
    bool toggled = false;
    if (!early && gather_attached_mobility(comp_handle, saved, saved_count, 0) && saved_count && saved[0].was != kMovable) {
        set_component_mobility(saved[0].component, kMovable, false);
        toggled = true;
    }

    auto invoke_call = [&](game::EngineCall& call) {
        if (early) {
            if (call.invoke_before_play() == TSUCHI_UNSUPPORTED) call.invoke();
        } else {
            call.invoke();
        }
    };

    if (has_loc && has_rot) {
        game::EngineCall call(comp, "K2_SetRelativeLocationAndRotation");
        if (call.ready() == TSUCHI_OK) {
            call.set("NewLocation.X", game::number_value(loc[0]));
            call.set("NewLocation.Y", game::number_value(loc[1]));
            call.set("NewLocation.Z", game::number_value(loc[2]));
            call.set("NewRotation.Pitch", game::number_value(rot[0]));
            call.set("NewRotation.Yaw", game::number_value(rot[1]));
            call.set("NewRotation.Roll", game::number_value(rot[2]));
            call.set("bTeleport", game::boolean_value(true));
            invoke_call(call);
        }
    }
    if (has_scale) {
        game::EngineCall call(comp, "SetRelativeScale3D");
        if (call.ready() == TSUCHI_OK) {
            call.set("NewScale3D.X", game::number_value(scale[0]));
            call.set("NewScale3D.Y", game::number_value(scale[1]));
            call.set("NewScale3D.Z", game::number_value(scale[2]));
            invoke_call(call);
        }
    }

    if (toggled) {
        for (uint32_t i = 0; i < saved_count; ++i)
            if (saved[i].was != kMovable) set_component_mobility(saved[i].component, saved[i].was, false);
    }
    if (t::bound(t::fn::mark_render_state)) t::fn::mark_render_state(reinterpret_cast<void*>(comp));
    if (const uint64_t owner = game::part_owner(comp); owner && game::live(owner)) presenter_cut(owner);
    ++stats.refresh_transform;
}

bool try_structural_setter(uint64_t object_addr, const char* path, const StoredValue& value, bool early) {
    auto invoke_call = [&](game::EngineCall& call) {
        if (early) {
            TSUCHI_Result r = call.invoke_before_play();
            return r == TSUCHI_UNSUPPORTED ? call.invoke() : r;
        }
        return call.invoke();
    };
    const bool is_static = same_ci(path, "StaticMesh");
    const bool is_skel = !is_static && same_ci(path, "SkeletalMesh");
    if ((is_static || is_skel) && (value.kind == StoredKind::object || value.kind == StoredKind::none)) {
        game::EngineCall call(object_addr, is_static ? "SetStaticMesh" : "SetSkeletalMesh");
        if (call.ready() == TSUCHI_OK) {
            const uint64_t mesh = value.kind == StoredKind::object ? value.object : 0;
            const uint64_t comp_handle = game::to_handle(object_addr);
            const int64_t kMovable = int64_t(t::constant::mobility_movable);
            int64_t saved_mob = kMovable;
            bool toggled = false;
            TSUCHI_Value mob{};
            if (!early && comp_handle && read_raw(comp_handle, "Mobility", mob) == TSUCHI_OK &&
                mob.kind == TSUCHI_VALUE_INTEGER && mob.as.integer != kMovable) {
                saved_mob = mob.as.integer;
                set_component_mobility(comp_handle, kMovable, false);
                toggled = true;
            }
            const bool invoked = (!mesh || call.set("NewMesh", game::object_value(mesh)) == TSUCHI_OK) &&
                                 invoke_call(call) == TSUCHI_OK;
            bool accepted = invoked;
            if (invoked && is_static) {
                game::Value ret{};
                if (call.get("ReturnValue", ret) == TSUCHI_OK && ret.kind == game::ValueKind::boolean && !ret.boolean)
                    accepted = false;
            }
            if (toggled) set_component_mobility(comp_handle, saved_mob, false);
            if (accepted) {
                if (t::bound(t::fn::mark_render_state)) t::fn::mark_render_state(reinterpret_cast<void*>(object_addr));
                ++stats.refresh_reregister;
                return true;
            }
        }
    }
    return false;
}

void apply_post_write_refresh(uint64_t object_handle, RefreshTier tier, bool early,
                              List<PendingTransform>& pending_transforms) {
    const uint64_t addr = game::from_handle(object_handle);
    if (!addr) return;
    switch (tier) {
    case RefreshTier::none:
    case RefreshTier::material:
        return;
    case RefreshTier::transform:
        add_pending_transform(pending_transforms, object_handle, early);
        return;
    case RefreshTier::reregister:
        if (t::bound(t::fn::mark_render_state)) t::fn::mark_render_state(reinterpret_cast<void*>(addr));
        ++stats.refresh_reregister;
        return;
    case RefreshTier::render_state:
        if (t::bound(t::fn::mark_render_state)) t::fn::mark_render_state(reinterpret_cast<void*>(addr));
        ++stats.refresh_render_state;
        return;
    }
}

// ---- Say / Original operations ---------------------------------------------------------------------

bool same_target(uint64_t obj_a, bool mat_a, uint32_t slot_a, const char* path_a,
                 uint64_t obj_b, bool mat_b, uint32_t slot_b, const char* path_b) {
    if (obj_a != obj_b || mat_a != mat_b) return false;
    return mat_a ? slot_a == slot_b : same_ci(path_a, path_b);
}

Say* in_force(uint64_t object, bool is_material_slot, uint32_t slot, const char* path) {
    Say* winner = nullptr;
    for (uint32_t i = 0; i < says.count; ++i) {
        Say& s = says[i];
        if (!same_target(s.object, s.is_material_slot, s.slot, s.path.get(), object, is_material_slot, slot, path)) continue;
        if (!winner) { winner = &s; continue; }
        const uint32_t r_s = mod_rank(s.mod), r_w = mod_rank(winner->mod);
        if (r_s > r_w || (r_s == r_w && s.order > winner->order)) winner = &s;
    }
    return winner;
}

Original* find_original(uint64_t object, bool is_material_slot, uint32_t slot, const char* path) {
    for (uint32_t i = 0; i < originals.count; ++i) {
        Original& o = originals[i];
        if (same_target(o.object, o.is_material_slot, o.slot, o.path.get(), object, is_material_slot, slot, path))
            return &o;
    }
    return nullptr;
}

void forget_say(Say* s) {
    s->path.clear();
    clear_stored(s->wanted);
    says.remove(s);
}

MidSlot* find_mid_slot(uint64_t object, uint32_t slot) {
    for (uint32_t i = 0; i < mid_slots.count; ++i)
        if (mid_slots[i].object == object && mid_slots[i].slot == slot) return &mid_slots[i];
    return nullptr;
}

uint64_t ensure_mid_for_slot(uint64_t object, uint32_t slot) {
    if (MidSlot* existing = find_mid_slot(object, slot)) {
        if (const uint64_t addr = game::from_handle(existing->mid)) return addr;
    }
    const uint64_t comp = game::from_handle(object);
    if (!comp || !game::is_shader_target(comp)) return 0;
    const uint64_t prev_override = game::slot_override(comp, slot);
    const uint64_t prev_handle = prev_override ? game::to_handle(prev_override) : 0;
    static game::ClassRef mid_class{"MaterialInstanceDynamic"};
    uint64_t mid_addr = 0;
    if (prev_override && game::is_a(prev_override, mid_class)) {
        mid_addr = prev_override;
    } else {
        game::EngineCall call(comp, "CreateDynamicMaterialInstance");
        game::Value ret{};
        if (call.ready() == TSUCHI_OK &&
            call.set("ElementIndex", game::integer_value(int64_t(slot))) == TSUCHI_OK &&
            call.invoke() == TSUCHI_OK &&
            call.get("ReturnValue", ret) == TSUCHI_OK &&
            ret.kind == game::ValueKind::object && ret.object) {
            mid_addr = game::from_handle(ret.object);
        }
    }
    if (!mid_addr) return 0;
    const uint64_t mid_handle = game::to_handle(mid_addr);
    if (!mid_handle) return 0;
    if (MidSlot* existing = find_mid_slot(object, slot)) {
        if (existing->mid) release_game_object(existing->mid);
        if (!retain_game_object(mid_handle)) { existing->mid = 0; return 0; }
        existing->mid = mid_handle;
        return mid_addr;
    }
    if (!retain_game_object(mid_handle)) return 0;
    if (prev_handle && !retain_game_object(prev_handle)) {
        release_game_object(mid_handle);
        return 0;
    }
    MidSlot entry{object, slot, mid_handle, prev_handle};
    if (!mid_slots.add(entry)) {
        release_game_object(mid_handle);
        if (prev_handle) release_game_object(prev_handle);
        return 0;
    }
    return mid_addr;
}

void maybe_release_mid_slot(uint64_t object, uint32_t slot) {
    for (uint32_t i = 0; i < says.count; ++i) {
        if (says[i].object != object || says[i].is_material_slot) continue;
        uint32_t s = 0;
        MidParamKind k = MidParamKind::none;
        const char* p = nullptr;
        if (parse_mid_param_path(says[i].path.get(), s, k, p) && s == slot) return;
    }
    MidSlot* entry = find_mid_slot(object, slot);
    if (!entry) return;
    const MidSlot saved = *entry;
    mid_slots.remove(entry);
    if (const uint64_t comp = game::from_handle(object)) {
        const uint64_t orig = saved.original_override ? game::from_handle(saved.original_override) : 0;
        game::set_slot_material(comp, slot, orig);
    }
    if (saved.mid) release_game_object(saved.mid);
    if (saved.original_override) release_game_object(saved.original_override);
}

TSUCHI_Result read_mid_param(uint64_t mid_addr, MidParamKind kind, const char* param_name, StoredValue& out) {
    if (kind == MidParamKind::scalar) {
        game::EngineCall call(mid_addr, "K2_GetScalarParameterValue");
        game::Value ret{};
        out.kind = StoredKind::number;
        out.number = 0;
        if (call.ready() == TSUCHI_OK && call.set_text("ParameterName", param_name) == TSUCHI_OK &&
            call.invoke() == TSUCHI_OK && call.get("ReturnValue", ret) == TSUCHI_OK) {
            if (ret.kind == game::ValueKind::number) out.number = ret.number;
            else if (ret.kind == game::ValueKind::integer) out.number = double(ret.integer);
        }
        return TSUCHI_OK;
    }
    if (kind == MidParamKind::vector) {
        out.kind = StoredKind::array;
        auto* items = static_cast<StoredValue*>(allocate(sizeof(StoredValue) * 4));
        if (!items) return TSUCHI_NO_MEMORY;
        memset(items, 0, sizeof(StoredValue) * 4);
        out.items = items;
        out.item_count = 4;
        for (uint32_t i = 0; i < 4; ++i) { items[i].kind = StoredKind::number; items[i].number = i == 3 ? 1.0 : 0.0; }
        game::EngineCall call(mid_addr, "K2_GetVectorParameterValue");
        if (call.ready() == TSUCHI_OK && call.set_text("ParameterName", param_name) == TSUCHI_OK &&
            call.invoke() == TSUCHI_OK) {
            const char* const kFields[4] = {"ReturnValue.R", "ReturnValue.G", "ReturnValue.B", "ReturnValue.A"};
            for (uint32_t i = 0; i < 4; ++i) {
                game::Value v{};
                if (call.get(kFields[i], v) == TSUCHI_OK && v.kind == game::ValueKind::number)
                    items[i].number = v.number;
            }
        }
        return TSUCHI_OK;
    }
    if (kind == MidParamKind::texture) {
        game::EngineCall call(mid_addr, "K2_GetTextureParameterValue");
        game::Value ret{};
        uint64_t tex_handle = 0;
        if (call.ready() == TSUCHI_OK && call.set_text("ParameterName", param_name) == TSUCHI_OK &&
            call.invoke() == TSUCHI_OK && call.get("ReturnValue", ret) == TSUCHI_OK &&
            ret.kind == game::ValueKind::object)
            tex_handle = ret.object;
        return retain_into(out, tex_handle) ? TSUCHI_OK : TSUCHI_NO_MEMORY;
    }
    return TSUCHI_UNSUPPORTED;
}

TSUCHI_Result write_mid_param(uint64_t mid_addr, MidParamKind kind, const char* param_name, const StoredValue& value) {
    if (kind == MidParamKind::scalar) {
        double num = value.kind == StoredKind::number ? value.number :
                     value.kind == StoredKind::integer ? double(value.integer) : 0.0;
        game::EngineCall call(mid_addr, "SetScalarParameterValue");
        if (call.ready() != TSUCHI_OK) return TSUCHI_UNSUPPORTED;
        if (call.set_text("ParameterName", param_name) != TSUCHI_OK ||
            call.set("Value", game::number_value(num)) != TSUCHI_OK) return TSUCHI_INVALID;
        return call.invoke();
    }
    if (kind == MidParamKind::vector) {
        if (value.kind != StoredKind::array || value.item_count != 4) return TSUCHI_INVALID;
        game::EngineCall call(mid_addr, "SetVectorParameterValue");
        if (call.ready() != TSUCHI_OK) return TSUCHI_UNSUPPORTED;
        if (call.set_text("ParameterName", param_name) != TSUCHI_OK) return TSUCHI_INVALID;
        const char* const kFields[4] = {"Value.R", "Value.G", "Value.B", "Value.A"};
        for (uint32_t i = 0; i < 4; ++i) {
            const double v = value.items[i].kind == StoredKind::number ? value.items[i].number :
                             value.items[i].kind == StoredKind::integer ? double(value.items[i].integer) : 0.0;
            if (call.set(kFields[i], game::number_value(v)) != TSUCHI_OK) return TSUCHI_INVALID;
        }
        return call.invoke();
    }
    if (kind == MidParamKind::texture) {
        game::EngineCall call(mid_addr, "SetTextureParameterValue");
        if (call.ready() != TSUCHI_OK) return TSUCHI_UNSUPPORTED;
        if (call.set_text("ParameterName", param_name) != TSUCHI_OK) return TSUCHI_INVALID;
        if (value.kind == StoredKind::object && value.object) {
            if (call.set("Value", game::object_value(value.object)) != TSUCHI_OK) return TSUCHI_INVALID;
        }
        return call.invoke();
    }
    return TSUCHI_UNSUPPORTED;
}

TSUCHI_Result remember_original(uint64_t object, bool is_material_slot, uint32_t slot, const char* path) {
    const uint64_t addr = game::from_handle(object);
    if (!addr) return TSUCHI_NOT_FOUND;
    Original orig{};
    orig.object = object;
    orig.is_material_slot = is_material_slot;
    orig.slot = slot;
    TSUCHI_Result r = TSUCHI_OK;
    uint32_t mid_slot = 0;
    MidParamKind mid_kind = MidParamKind::none;
    const char* mid_param = nullptr;
    if (is_material_slot) {
        const uint64_t prev = game::slot_override(addr, slot);
        const uint64_t prev_handle = prev ? game::to_handle(prev) : 0;
        if (!retain_into(orig.before, prev_handle)) r = TSUCHI_NO_MEMORY;
    } else if (parse_mid_param_path(path, mid_slot, mid_kind, mid_param)) {
        const uint64_t mid_addr = ensure_mid_for_slot(object, mid_slot);
        r = mid_addr ? read_mid_param(mid_addr, mid_kind, mid_param, orig.before) : TSUCHI_NOT_READY;
    } else {
        r = snapshot_value(game::type_of(addr), addr, path, orig.before, 0);
    }
    if (r == TSUCHI_OK && !orig.path.set(path)) r = TSUCHI_NO_MEMORY;
    if (r == TSUCHI_OK && !originals.add(orig)) r = TSUCHI_NO_MEMORY;
    if (r != TSUCHI_OK) {
        orig.path.clear();
        clear_stored(orig.before);
    }
    return r;
}

TSUCHI_Result apply_value_to_object(uint64_t object, bool is_material_slot, uint32_t slot, const char* path,
                                    const StoredValue& value, bool early, List<PendingTransform>& pending_transforms) {
    const uint64_t addr = game::from_handle(object);
    if (!addr) return TSUCHI_NOT_FOUND;
    if (is_material_slot) {
        const uint64_t mat = value.kind == StoredKind::object ? game::from_handle(value.object) : 0;
        if (value.kind == StoredKind::object && value.object && !mat) return TSUCHI_NOT_FOUND;
        if (!game::set_slot_material(addr, slot, mat)) return TSUCHI_NOT_READY;
        ++stats.refresh_material;
        return TSUCHI_OK;
    }
    uint32_t mid_slot = 0;
    MidParamKind mid_kind = MidParamKind::none;
    const char* mid_param = nullptr;
    if (parse_mid_param_path(path, mid_slot, mid_kind, mid_param)) {
        const uint64_t mid_addr = ensure_mid_for_slot(object, mid_slot);
        if (!mid_addr) return TSUCHI_NOT_READY;
        const TSUCHI_Result r = write_mid_param(mid_addr, mid_kind, mid_param, value);
        if (r == TSUCHI_OK) ++stats.refresh_material;
        return r;
    }
    const RefreshTier tier = refresh_tier_for(addr, path, false);
    if (tier == RefreshTier::reregister && try_structural_setter(addr, path, value, early)) return TSUCHI_OK;
    const TSUCHI_Result r = write_stored(game::type_of(addr), addr, path, value, 0);
    if (r == TSUCHI_OK) apply_post_write_refresh(object, tier, early, pending_transforms);
    return r;
}

// A setter can synchronously start or withdraw batches. Take ownership of the saved
// value before calling it so a list growth or swap cannot invalidate the restoration.
void restore_original(Original* entry, List<PendingTransform>& pending) {
    Original saved = *entry;
    originals.remove(entry);
    if (saved.changed && game::from_handle(saved.object) &&
        apply_value_to_object(saved.object, saved.is_material_slot, saved.slot, saved.path.get(),
                              saved.before, false, pending) == TSUCHI_OK)
        ++stats.put_back;
    saved.path.clear();
    clear_stored(saved.before);
}

TSUCHI_Result settle_one(uint64_t object, bool is_material_slot, uint32_t slot, const char* path,
                         List<PendingTransform>& pending_transforms) {
    for (;;) {
        Say* winner = in_force(object, is_material_slot, slot, path);
        Original* orig = find_original(object, is_material_slot, slot, path);
        if (!winner) {
            if (orig) {
                uint32_t mid_slot = 0;
                MidParamKind mid_kind = MidParamKind::none;
                const char* mid_param = nullptr;
                const bool is_mid = !orig->is_material_slot && parse_mid_param_path(orig->path.get(), mid_slot, mid_kind, mid_param);
                restore_original(orig, pending_transforms);
                if (is_mid) maybe_release_mid_slot(object, mid_slot);
            }
            return TSUCHI_OK;
        }
        uint64_t order = winner->order;
        TSUCHI_Result r = orig ? TSUCHI_OK : remember_original(object, is_material_slot, slot, path);
        if (r == TSUCHI_OK) {
            // Re-find in case `originals` grew.
            winner = in_force(object, is_material_slot, slot, path);
            if (!winner) continue;
            order = winner->order;
            r = apply_value_to_object(winner->object, winner->is_material_slot, winner->slot, winner->path.get(),
                                      winner->wanted, winner->early, pending_transforms);
        }
        if (r == TSUCHI_OK) {
            if (Original* o = find_original(object, is_material_slot, slot, path)) o->changed = true;
            ++stats.set;
            return TSUCHI_OK;
        }
        for (uint32_t i = 0; i < says.count; ++i)
            if (says[i].order == order) { forget_say(&says[i]); break; }
        if (!in_force(object, is_material_slot, slot, path)) return r;
    }
}

void flush_transforms(List<PendingTransform>& pending) {
    for (uint32_t i = 0; i < pending.count; ++i)
        refresh_component_transform(pending[i].component, pending[i].early);
    pending.clear();
}

// ---- JSON -> StoredValue conversion ----------------------------------------------------------------

TSUCHI_Result load_object_value(TSUCHI_Mod* mod, const char* path, uint64_t& handle_out) {
    handle_out = 0;
    if (!path || !path[0]) return TSUCHI_INVALID;
    if (starts_ci(path, "/Script/")) {
        const uint64_t cls = change_resolve_class(mod, path);
        if (!cls) return TSUCHI_NOT_FOUND;
        handle_out = game::to_handle(cls);
        return handle_out ? TSUCHI_OK : TSUCHI_NOT_FOUND;
    }
    if (path[0] != '/') return TSUCHI_INVALID;
    TSUCHI_Object loaded{};
    const TSUCHI_Result r = host.asset ? host.asset->load(mod, path, &loaded) : TSUCHI_NOT_READY;
    if (r == TSUCHI_OK) handle_out = loaded.id;
    return r;
}

bool prop_kind_is(uint64_t property, const char* wanted) {
    const uint64_t kind = game::read_or<uint64_t>(property + t::property::kind);
    return kind && game::name_is(game::read_or<game::Name>(kind), wanted);
}

bool prop_is_enum_or_int(uint64_t property) {
    return prop_kind_is(property, "EnumProperty") || prop_kind_is(property, "ByteProperty") ||
           prop_kind_is(property, "IntProperty") || prop_kind_is(property, "Int8Property") ||
           prop_kind_is(property, "Int16Property") || prop_kind_is(property, "Int64Property") ||
           prop_kind_is(property, "UInt16Property") || prop_kind_is(property, "UInt32Property") ||
           prop_kind_is(property, "UInt64Property");
}

bool prop_is_text_like(uint64_t property) {
    return prop_kind_is(property, "StrProperty") || prop_kind_is(property, "NameProperty") ||
           prop_kind_is(property, "SoftObjectProperty") || prop_kind_is(property, "SoftClassProperty");
}

bool prop_is_nullable_ref(uint64_t property) {
    const game::Place meta{0, property, true};
    return game::object_property(meta) || prop_kind_is(property, "SoftObjectProperty") ||
           prop_kind_is(property, "SoftClassProperty");
}

uint64_t find_struct_property(uint64_t struct_type, const char* name) {
    for (uint32_t i = 0; i < 1024; ++i) {
        const uint64_t prop = game::field_at(struct_type, i, true);
        if (!prop) return 0;
        char field_name[game::kNameBytes];
        if (game::name_text(game::field_name(prop), field_name, sizeof field_name) && same_ci(field_name, name))
            return prop;
    }
    return 0;
}

TSUCHI_Result convert_json_for_property(TSUCHI_Mod* mod, uint64_t property, const Json& json,
                                        StoredValue& out, uint32_t depth, Text* last_error) {
    if (depth >= kMaxDepth) return TSUCHI_UNSUPPORTED;
    if (!property) return TSUCHI_NOT_FOUND;
    const game::Place meta{0, property, true};

    if (json.kind == Json::Kind::null) {
        if (!prop_is_nullable_ref(property)) {
            if (last_error) last_error->set("null is only valid for object or asset references");
            return TSUCHI_INVALID;
        }
        out.kind = StoredKind::none;
        return TSUCHI_OK;
    }

    const Json* asset_obj = (json.kind == Json::Kind::object && json.count == 1) ? json.find("asset") : nullptr;
    if (asset_obj || (json.kind == Json::Kind::text && game::object_property(meta))) {
        const Json& ref = asset_obj ? *asset_obj : json;
        if (ref.kind != Json::Kind::text) {
            if (last_error) last_error->set("asset reference must be text");
            return TSUCHI_INVALID;
        }
        uint64_t handle = 0;
        const TSUCHI_Result r = load_object_value(mod, ref.text, handle);
        if (r != TSUCHI_OK) {
            if (last_error) join(*last_error, "could not load asset: ", ref.text);
            return r;
        }
        return retain_into(out, handle) ? TSUCHI_OK : TSUCHI_NO_MEMORY;
    }

    if (json.kind == Json::Kind::boolean) {
        out.kind = StoredKind::boolean;
        out.boolean = json.boolean;
        return TSUCHI_OK;
    }
    if (json.kind == Json::Kind::number) {
        if (json.whole) {
            out.kind = StoredKind::integer;
            out.integer = json.integer;
        } else {
            out.kind = StoredKind::number;
            out.number = json.number;
        }
        return TSUCHI_OK;
    }
    if (json.kind == Json::Kind::text) {
        if (prop_is_enum_or_int(property)) {
            int64_t num = 0;
            const TSUCHI_Result r = game::enum_number(meta, json.text, num);
            if (r != TSUCHI_OK) {
                if (last_error) join(*last_error, "unknown enum member: ", json.text);
                return r;
            }
            out.kind = StoredKind::integer;
            out.integer = num;
            return TSUCHI_OK;
        }
        if (prop_is_text_like(property)) {
            out.kind = StoredKind::text;
            return out.text.set(json.text) ? TSUCHI_OK : TSUCHI_NO_MEMORY;
        }
        if (last_error) last_error->set("text value is not valid for this property");
        return TSUCHI_INVALID;
    }
    if (json.kind == Json::Kind::object && prop_kind_is(property, "StructProperty")) {
        const uint64_t stype = game::read_or<uint64_t>(property + t::property::inner);
        if (!stype) return TSUCHI_NOT_FOUND;
        out.kind = StoredKind::struct_fields;
        if (!json.count) return TSUCHI_OK;
        auto* fields = static_cast<StoredField*>(allocate(sizeof(StoredField) * json.count));
        if (!fields) return TSUCHI_NO_MEMORY;
        memset(fields, 0, sizeof(StoredField) * json.count);
        out.fields = fields;
        uint32_t idx = 0;
        for (const Json* f = json.first; f; f = f->next) {
            const uint64_t fprop = find_struct_property(stype, f->name);
            if (!fprop) { out.field_count = idx; clear_stored(out); return TSUCHI_NOT_FOUND; }
            if (!out.fields[idx].name.set(f->name)) { out.field_count = idx; clear_stored(out); return TSUCHI_NO_MEMORY; }
            const TSUCHI_Result r = convert_json_for_property(mod, fprop, *f, out.fields[idx].value, depth + 1, last_error);
            if (r != TSUCHI_OK) { out.field_count = idx + 1; clear_stored(out); return r; }
            ++idx;
        }
        out.field_count = idx;
        return TSUCHI_OK;
    }
    if (json.kind == Json::Kind::list && prop_kind_is(property, "ArrayProperty")) {
        if (json.count > kMaxArrayElements) return TSUCHI_CAPACITY;
        const uint64_t inner = game::read_or<uint64_t>(property + t::property::inner);
        if (!inner) return TSUCHI_UNSUPPORTED;
        out.kind = StoredKind::array;
        if (!json.count) return TSUCHI_OK;
        auto* items = static_cast<StoredValue*>(allocate(sizeof(StoredValue) * json.count));
        if (!items) return TSUCHI_NO_MEMORY;
        memset(items, 0, sizeof(StoredValue) * json.count);
        out.items = items;
        out.item_count = json.count;
        uint32_t i = 0;
        for (const Json* el = json.first; el; el = el->next, ++i) {
            const TSUCHI_Result r = convert_json_for_property(mod, inner, *el, out.items[i], depth + 1, last_error);
            if (r != TSUCHI_OK) { clear_stored(out); return r; }
        }
        return TSUCHI_OK;
    }

    if (last_error) last_error->set("value type does not match property");
    return TSUCHI_UNSUPPORTED;
}

TSUCHI_Result convert_json_at(TSUCHI_Mod* mod, uint64_t type, uint64_t base, const char* path,
                              const Json& json, StoredValue& out, uint32_t depth, Text* last_error) {
    game::Place place{};
    const TSUCHI_Result r = game::find_place(type, base, path, place);
    if (r != TSUCHI_OK) return r;
    return convert_json_for_property(mod, place.property, json, out, depth, last_error);
}

void record_say_and_settle(uint64_t owner, TSUCHI_Mod* mod, uint64_t source, uint64_t object,
                           bool is_material_slot, uint32_t slot, const char* path,
                           StoredValue& wanted, bool early, ChangeSetCounts& counts,
                           List<PendingTransform>& pending_transforms, Text* last_error) {
    // Replace any prior say from the exact same owner on the same target/path.
    for (uint32_t i = says.count; i-- > 0;) {
        if (says[i].owner == owner &&
            same_target(says[i].object, says[i].is_material_slot, says[i].slot, says[i].path.get(),
                        object, is_material_slot, slot, path))
            forget_say(&says[i]);
    }
    Say say{};
    say.owner = owner;
    say.order = next_order++;
    say.mod = mod;
    say.source = source;
    say.object = object;
    say.is_material_slot = is_material_slot;
    say.slot = slot;
    say.early = early;
    if (!say.path.set(path)) {
        clear_stored(wanted);
        ++counts.failed;
        ++stats.failed;
        if (last_error) last_error->set("out of memory");
        return;
    }
    say.wanted = take_stored(wanted);
    if (!says.add(say)) {
        say.path.clear();
        clear_stored(say.wanted);
        ++counts.failed;
        ++stats.failed;
        if (last_error) last_error->set("out of memory");
        return;
    }
    const TSUCHI_Result r = settle_one(object, is_material_slot, slot, path, pending_transforms);
    if (r == TSUCHI_OK) {
        ++counts.set;
    } else {
        ++counts.failed;
        ++stats.failed;
        if (last_error && !last_error->get()[0]) last_error->set("property write refused");
    }
}

void apply_material_slot_json(uint64_t owner, TSUCHI_Mod* mod, uint64_t source, uint64_t object,
                              uint32_t slot, const Json& value, bool early, ChangeSetCounts& counts,
                              List<PendingTransform>& pending_transforms, Text* last_error) {
    StoredValue wanted{};
    if (value.kind == Json::Kind::null) {
        wanted.kind = StoredKind::none;
    } else {
        const Json* ref = (value.kind == Json::Kind::object && value.count == 1) ? value.find("asset") : &value;
        if (!ref || ref->kind != Json::Kind::text) {
            ++counts.failed;
            ++stats.failed;
            if (last_error) last_error->set("material slot value must be an asset path or null");
            return;
        }
        uint64_t handle = 0;
        const TSUCHI_Result lr = load_object_value(mod, ref->text, handle);
        const uint64_t mat_addr = lr == TSUCHI_OK ? game::from_handle(handle) : 0;
        if (lr != TSUCHI_OK || !mat_addr || !game::is_material(mat_addr)) {
            ++counts.failed;
            ++stats.failed;
            if (last_error) join(*last_error, "material asset could not be loaded or is not a material: ", ref->text);
            return;
        }
        if (!retain_into(wanted, handle)) {
            ++counts.failed;
            ++stats.failed;
            return;
        }
    }
    char slot_path[32];
    format_indexed(slot_path, sizeof slot_path, "OverrideMaterials", slot);
    record_say_and_settle(owner, mod, source, object, true, slot, slot_path, wanted, early, counts, pending_transforms, last_error);
}

void apply_property(uint64_t owner, TSUCHI_Mod* mod, uint64_t source, uint64_t target,
                    const char* full_path, const Json& value, bool early, ChangeSetCounts& counts,
                    List<PendingTransform>& pending_transforms, Text* last_error, uint32_t depth) {
    if (depth >= kMaxDepth) {
        ++counts.failed;
        ++stats.failed;
        return;
    }
    uint64_t object = 0;
    const char* rest = nullptr;
    if (!land_path(target, full_path, object, rest)) {
        ++counts.skipped;
        ++stats.skipped;
        return;
    }
    const uint64_t addr = game::from_handle(object);
    if (!addr) {
        ++counts.failed;
        ++stats.failed;
        return;
    }

    // Route material slot overrides and MID parameters through SetMaterial / MID setters.
    if (game::is_shader_target(addr)) {
        uint32_t slot = 0;
        MidParamKind mid_kind = MidParamKind::none;
        const char* mid_param = nullptr;
        if (parse_mid_param_path(rest, slot, mid_kind, mid_param)) {
            StoredValue wanted{};
            if (mid_kind == MidParamKind::scalar) {
                if (value.kind != Json::Kind::number) {
                    ++counts.failed; ++stats.failed;
                    if (last_error) last_error->set("scalar material parameter must be a number");
                    return;
                }
                wanted.kind = StoredKind::number;
                wanted.number = value.whole ? double(value.integer) : value.number;
            } else if (mid_kind == MidParamKind::vector) {
                if (value.kind != Json::Kind::object) {
                    ++counts.failed; ++stats.failed;
                    if (last_error) last_error->set("vector material parameter must be an object with R/G/B/A");
                    return;
                }
                auto* items = static_cast<StoredValue*>(allocate(sizeof(StoredValue) * 4));
                if (!items) { ++counts.failed; ++stats.failed; return; }
                memset(items, 0, sizeof(StoredValue) * 4);
                wanted.kind = StoredKind::array;
                wanted.items = items;
                wanted.item_count = 4;
                const char* const kKeys[4] = {"R", "G", "B", "A"};
                const double kDef[4] = {0.0, 0.0, 0.0, 1.0};
                for (uint32_t i = 0; i < 4; ++i) {
                    items[i].kind = StoredKind::number;
                    const Json* c = value.find(kKeys[i]);
                    if (c && c->kind == Json::Kind::number)
                        items[i].number = c->whole ? double(c->integer) : c->number;
                    else
                        items[i].number = kDef[i];
                }
            } else if (mid_kind == MidParamKind::texture) {
                if (value.kind == Json::Kind::null) {
                    wanted.kind = StoredKind::none;
                } else {
                    const Json* ref = (value.kind == Json::Kind::object && value.count == 1) ? value.find("asset") : &value;
                    if (!ref || ref->kind != Json::Kind::text) {
                        ++counts.failed; ++stats.failed;
                        if (last_error) last_error->set("texture material parameter must be an asset path or null");
                        return;
                    }
                    uint64_t handle = 0;
                    const TSUCHI_Result lr = load_object_value(mod, ref->text, handle);
                    if (lr != TSUCHI_OK || !retain_into(wanted, handle)) {
                        ++counts.failed; ++stats.failed;
                        if (last_error) join(*last_error, "texture parameter asset could not be loaded: ", ref->text);
                        return;
                    }
                }
            }
            record_say_and_settle(owner, mod, source, object, false, 0, rest, wanted, early, counts, pending_transforms, last_error);
            return;
        }
        if (parse_material_slot_path(rest, slot)) {
            apply_material_slot_json(owner, mod, source, object, slot, value, early, counts, pending_transforms, last_error);
            return;
        }
        if (same_ci(rest, "OverrideMaterials") && value.kind == Json::Kind::list) {
            uint32_t slot_count = 0;
            const bool known_slots = game::material_slots(addr, slot_count);
            uint32_t i = 0;
            for (const Json* item = value.first; item; item = item->next, ++i) {
                if (known_slots && i >= slot_count) break;
                apply_material_slot_json(owner, mod, source, object, i, *item, early, counts, pending_transforms, last_error);
            }
            // Whole-array replacement clears any trailing existing overrides.
            uint64_t data = 0;
            uint32_t existing = 0;
            if (game::material_overrides(addr, data, existing)) {
                for (uint32_t j = i; j < existing && (!known_slots || j < slot_count); ++j) {
                    StoredValue none{};
                    none.kind = StoredKind::none;
                    char slot_path[32];
                    format_indexed(slot_path, sizeof slot_path, "OverrideMaterials", j);
                    record_say_and_settle(owner, mod, source, object, true, j, slot_path, none, early, counts, pending_transforms, last_error);
                }
            }
            return;
        }
    }

    // Check if the property exists on the target object (missing => editor-only / skipped).
    TSUCHI_Value cur{};
    const TSUCHI_Result rr = read_raw(object, rest, cur);
    if (rr == TSUCHI_NOT_FOUND) {
        ++counts.skipped;
        ++stats.skipped;
        return;
    }
    if (rr != TSUCHI_OK) {
        ++counts.failed;
        ++stats.failed;
        if (last_error) join(*last_error, "unreadable property: ", full_path);
        return;
    }

    // Recurse into struct JSON objects field-by-field so partial struct updates stack cleanly
    // (e.g. setting RelativeLocation: {"Z": 120} leaves X and Y untouched and stackable).
    if (value.kind == Json::Kind::object && cur.kind == TSUCHI_VALUE_STRUCT) {
        for (const Json* field = value.first; field; field = field->next) {
            Text child;
            if (!join(child, full_path, ".", field->name)) {
                ++counts.failed;
                ++stats.failed;
                return;
            }
            apply_property(owner, mod, source, target, child.get(), *field, early, counts, pending_transforms, last_error, depth + 1);
            child.clear();
        }
        return;
    }

    StoredValue wanted{};
    const TSUCHI_Result cr = convert_json_at(mod, game::type_of(addr), addr, rest, value, wanted, 0, last_error);
    if (cr != TSUCHI_OK) {
        clear_stored(wanted);
        if (cr == TSUCHI_NOT_FOUND) {
            ++counts.skipped;
            ++stats.skipped;
        } else {
            ++counts.failed;
            ++stats.failed;
        }
        return;
    }
    record_say_and_settle(owner, mod, source, object, false, 0, rest, wanted, early, counts, pending_transforms, last_error);
}

} // namespace

bool change_value_well_formed(const Json& value, uint32_t depth) {
    if (depth >= kMaxDepth) return false;
    if (value.kind == Json::Kind::null || value.kind == Json::Kind::boolean || value.kind == Json::Kind::number) return true;
    if (value.kind == Json::Kind::text) return strlen(value.text) == value.bytes;
    if (value.kind == Json::Kind::list) {
        if (value.count > kMaxArrayElements) return false;
        for (const Json* el = value.first; el; el = el->next)
            if (!change_value_well_formed(*el, depth + 1)) return false;
        return true;
    }
    if (value.kind == Json::Kind::object) {
        if (!value.count) return false;
        for (const Json* f = value.first; f; f = f->next)
            if (!f->name || !f->name[0] || !change_value_well_formed(*f, depth + 1)) return false;
        return true;
    }
    return false;
}

uint64_t change_resolve_class(TSUCHI_Mod* mod, const char* path) {
    if (!path || !path[0]) return 0;
    if (starts_ci(path, "/Script/")) {
        const char* dot = nullptr;
        for (const char* p = path; *p; ++p)
            if (*p == '.') dot = p;
        if (!dot || !dot[1]) return 0;
        game::ClassRef ref{dot + 1};
        return game::find_class(ref);
    }
    if (path[0] == '/') {
        TSUCHI_Object loaded{};
        if (!host.asset || host.asset->load(mod, path, &loaded) != TSUCHI_OK) return 0;
        const uint64_t obj = game::from_handle(loaded.id);
        return obj && game::is_class(obj) ? obj : 0;
    }
    game::ClassRef ref{path};
    return game::find_class(ref);
}

void change_values_apply(uint64_t owner, TSUCHI_Mod* mod, uint64_t source, uint64_t target,
                         const Json& values, bool early, ChangeSetCounts& counts, Text* last_error) {
    List<PendingTransform> pending_transforms;
    for (const Json* field = values.first; field; field = field->next)
        apply_property(owner, mod, source, target, field->name, *field, early, counts, pending_transforms, last_error, 0);
    flush_transforms(pending_transforms);
}

void change_values_end_owner(uint64_t owner) {
    List<PendingTransform> pending_transforms;
    for (uint32_t i = says.count; i-- > 0;) {
        if (i >= says.count || says[i].owner != owner) continue;
        const uint64_t object = says[i].object;
        const bool is_mat = says[i].is_material_slot;
        const uint32_t slot = says[i].slot;
        Text path = says[i].path;
        says[i].path = Text{};
        clear_stored(says[i].wanted);
        says.remove(&says[i]);
        settle_one(object, is_mat, slot, path.get(), pending_transforms);
        path.clear();
        i = says.count;
    }
    flush_transforms(pending_transforms);
}

void change_values_end_source(uint64_t handle) {
    List<PendingTransform> pending_transforms;
    for (uint32_t i = says.count; i-- > 0;) {
        if (i >= says.count || says[i].source != handle) continue;
        const uint64_t object = says[i].object;
        const bool is_mat = says[i].is_material_slot;
        const uint32_t slot = says[i].slot;
        Text path = says[i].path;
        says[i].path = Text{};
        clear_stored(says[i].wanted);
        says.remove(&says[i]);
        settle_one(object, is_mat, slot, path.get(), pending_transforms);
        path.clear();
        i = says.count;
    }
    flush_transforms(pending_transforms);
}

void change_values_reset_world() {
    List<PendingTransform> pending_transforms;
    while (says.count) forget_say(&says[says.count - 1]);
    says.clear();
    while (originals.count) restore_original(&originals[originals.count - 1], pending_transforms);
    originals.clear();
    while (mid_slots.count) {
        const MidSlot m = mid_slots[--mid_slots.count];
        if (const uint64_t comp = game::from_handle(m.object)) {
            const uint64_t orig = m.original_override ? game::from_handle(m.original_override) : 0;
            game::set_slot_material(comp, m.slot, orig);
        }
        if (m.mid) release_game_object(m.mid);
        if (m.original_override) release_game_object(m.original_override);
    }
    mid_slots.clear();
    flush_transforms(pending_transforms);
}

ChangeValueStats change_value_stats() { return stats; }
void change_value_stats_reset() { stats = ChangeValueStats{}; }

} // namespace tsuchi
