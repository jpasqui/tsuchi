// Instances and particles between steps.
//
// The game's drawer of instances (the Pikmin's tops, sprouts, carried pieces) clears every one of its instanced
// meshes before the actors update and adds every instance again after, at its owner's place. Nothing of that goes
// through the scene's parts, so its instances would move once a step. After the drawer's update the instances of
// each mesh are kept, and before the drawing each is put at its place between the last two steps; the renderer's
// copy of the mesh is made again from them. The next step's clear throws the values away; the game never reads them.
//
// A material instance's values reach its renderer copy through two calls, one for a vector and one for a scalar,
// which the game makes after it sets a value and only when the value changed. The throw line is drawn from its
// materials' values, its points among them, set once a step. What a step gives the renderer is kept, the last two
// steps of each value; before each picture between steps the renderer is given the value between them, and once a
// value stops changing, its own value again. The game's own copy is never changed.
//
// The carry counters are one component's quads in the world, made on the game's thread from each counter's point
// when the component sends its dynamic data, which its update asks for once a step; each step the counter's point is
// put where its carried thing is. The renderer draws the quads through each picture's view, so only the points stay
// behind: before each picture between steps every counter's point is put between its last two steps and the
// component is asked to send its data again. The next step puts every point back from its thing; one the game left
// as this put it keeps the step's own.
//
// Cascade particles keep the location they had before their last update next to the one after it, and the
// renderer draws from a copy of both. While a scene is drawn on the render thread, the particles' routes move each
// particle that far between the two that its view family is between the last two steps. The game's thread tells
// that fraction for each view family's world time, and the render thread finds it again by its view's.
#include "presenter_effects.h"

#include <string.h>

#include "game.h"
#include "hooks.h"
#include "native_routes.h"
#include "objects.h"
#include "presenter.h"
#include "presenter_logic.h"
#include "registry.h"
#include "thread_slots.h"

namespace tsuchi {
namespace {

namespace t = game::table;
using namespace presenter;

MomentSlot moment_slot{};
EffectCounts counts{};
uint64_t (*microseconds)() = nullptr;
void count(uint32_t& counter, uint32_t by = 1) { __atomic_fetch_add(&counter, by, __ATOMIC_RELAXED); }

double at_of(const PresentedMoment& m) { return double(m.steps) - 1 + m.fraction; }

struct Lock {
    int held = 0;
    void take() {
        uint32_t tries = 0;
        while (__atomic_exchange_n(&held, 1, __ATOMIC_ACQUIRE))
            while (__atomic_load_n(&held, __ATOMIC_RELAXED)) lock_wait(tries);
    }
    void give() { __atomic_store_n(&held, 0, __ATOMIC_RELEASE); }
};
struct Held {
    Lock& lock;
    explicit Held(Lock& which) : lock(which) { lock.take(); }
    ~Held() { lock.give(); }
};

// ---- Carry counters ------------------------------------------------------------------------------------

constexpr unsigned kCounters = 192;
constexpr uint64_t kCounterEntry = 0x18; // one counter in the component's list

struct Counter {
    uint64_t item, step;
    float before[3], now[3], shown[3];
    bool used, pair, wrote, seen;
};
Counter counters[kCounters] = {};
uint64_t counters_step = 0; // the step the counters were last read at

Counter* counter_of(uint64_t item) {
    Counter* free = nullptr;
    for (Counter& c : counters) {
        if (c.used && c.item == item) return &c;
        if (!c.used && !free) free = &c;
    }
    if (free) *free = Counter{}, free->item = item;
    return free;
}

void counters_present(const PresentedMoment& m) {
    namespace n = t::carry_numbers;
    if (!(m.parts & kPartMarkers) || !t::bound(t::fn::mark_end_of_frame) || !t::present(t::game_framework::carry_numbers) ||
        !t::present(n::entries) || !t::present(n::count) || !t::present(t::carry_number::place))
        return;
    const uint64_t framework = game::global<uint64_t>(t::data::game_framework);
    const uint64_t numbers = framework ? game::read_or<uint64_t>(framework + t::game_framework::carry_numbers) : 0;
    if (!numbers || !game::readable(numbers + t::carry_numbers::entries, 16)) return;
    // Registered with a render state (its update asks only then).
    const uint32_t flags = game::read_or<uint32_t>(numbers + t::actor_component::lifecycle_flags);
    if ((~flags & 3) != 0) return;
    const int32_t listed = game::read_or<int32_t>(numbers + n::count);
    const uint64_t entries = game::read_or<uint64_t>(numbers + n::entries);
    if (listed <= 0 || listed > int32_t(kCounters) || !entries || !game::readable(entries, uint64_t(listed) * kCounterEntry)) return;
    const bool fresh = counters_step != m.steps; // the first picture since a step
    if (fresh)
        for (Counter& c : counters) c.seen = false;
    const double place = at_of(m);
    bool moved = false;
    for (int32_t i = 0; i < listed; ++i) {
        const uint64_t item = game::read_or<uint64_t>(entries + uint64_t(i) * kCounterEntry);
        float p[3];
        if (!item || !game::readable(item + t::carry_number::place, sizeof p)) continue;
        memcpy(p, reinterpret_cast<const void*>(item + t::carry_number::place), sizeof p);
        if (!(p[0] - p[0] == 0 && p[1] - p[1] == 0 && p[2] - p[2] == 0)) continue;
        Counter* c = counter_of(item);
        if (!c) continue;
        if (c->step != m.steps) {
            float real[3];
            memcpy(real, c->wrote && !memcmp(p, c->shown, sizeof p) ? c->now : p, sizeof real);
            c->pair = c->used && c->step + 1 == m.steps;
            if (c->pair) memcpy(c->before, c->now, sizeof c->before);
            memcpy(c->now, real, sizeof c->now);
            c->step = m.steps, c->used = true, c->wrote = false;
        }
        c->seen = true;
        // One that didn't move between its last two steps is where its step put it: nothing to send for it.
        if (!c->pair || (!c->wrote && !memcmp(c->before, c->now, sizeof c->now))) continue;
        const float f = place_between(c->step - 1, c->step, place);
        float move = 0, shown[3];
        if (f >= 1 || jumped(c->before, c->now, 0, move)) {
            memcpy(shown, c->now, sizeof shown);
            if (!c->wrote) continue;
        } else {
            for (int k = 0; k < 3; ++k) shown[k] = c->before[k] + (c->now[k] - c->before[k]) * f;
        }
        memcpy(reinterpret_cast<void*>(item + t::carry_number::place), shown, sizeof shown);
        memcpy(c->shown, shown, sizeof shown);
        c->wrote = true, moved = true;
        count(counts.counters_moved);
    }
    if (fresh) {
        for (Counter& c : counters)
            if (c.used && !c.seen) c.used = false;
        counters_step = m.steps;
    }
    if (!moved) return;
    // Its dynamic data is sent again, as its own update asks for it.
    game::write<uint32_t>(numbers + t::actor_component::lifecycle_flags, game::read_or<uint32_t>(numbers + t::actor_component::lifecycle_flags) | 0x80);
    t::fn::mark_end_of_frame(reinterpret_cast<void*>(numbers));
    count(counts.counter_sends);
}

// ---- Instances -----------------------------------------------------------------------------------------

constexpr unsigned kCrowdParts = 128;
constexpr uint32_t kMostInstances = 4096;
constexpr float kFarthest = 150; // farther than this between steps is another instance in the same place of the list

// The instances of one of the drawer's meshes at the last two steps, matched by their place in its list.
struct CrowdPart {
    uint64_t part, weak, step, trs_step;
    uint32_t count, room, trs_room;
    bool used, pair, any_blended;
    float *before, *now; // count matrices each, two halves of one block
    Trs *from_trs, *to_trs_buf; // cached TRS transforms for the current step's intermediate frames
    uint8_t* kind; // 0: unchanged, 1: held/jumped, 2: blend
};
CrowdPart crowds[kCrowdParts] = {};
uint32_t crowds_active = 0;

unsigned first_bit(uint64_t mask) {
#if defined(__GNUC__) || defined(__clang__)
    return unsigned(__builtin_ctzll(mask));
#else
    unsigned bit = 0;
    while (!(mask & 1)) mask >>= 1, ++bit;
    return bit;
#endif
}

uint64_t drawer() {
    const uint64_t framework = game::global<uint64_t>(t::data::game_framework);
    const uint64_t holder = framework ? game::read_or<uint64_t>(framework + t::game_framework::instance_holder) : 0;
    const uint64_t found = holder ? game::read_or<uint64_t>(holder + t::instance_holder::drawer) : 0;
    return found && game::read_or<uint64_t>(found) == game::main_base() + t::constant::instance_drawer_table ? found : 0;
}

CrowdPart* crowd_of(uint64_t part, bool add) {
    CrowdPart* empty = nullptr;
    for (CrowdPart& entry : crowds) {
        if (entry.used && entry.part == part) return &entry;
        if (!entry.used && !empty) empty = &entry;
    }
    if (!add) return nullptr;
    if (!empty) return count(counts.overflows), nullptr;
    empty->used = true, empty->part = part, empty->weak = game::to_weak_value(part), empty->step = empty->trs_step = 0;
    empty->count = 0, empty->pair = empty->any_blended = false;
    ++crowds_active;
    return empty;
}

bool make_room(CrowdPart& entry, uint32_t count) {
    if (count <= entry.room) return true;
    float* low = entry.before < entry.now ? entry.before : entry.now;
    auto* grown = static_cast<float*>(allocate(sizeof(float) * 16 * 2 * count));
    if (!grown) return false;
    release(low);
    entry.before = grown, entry.now = grown + 16 * count, entry.room = count, entry.pair = false, entry.trs_step = 0;
    return true;
}

bool make_trs_room(CrowdPart& entry, uint32_t count) {
    if (count <= entry.trs_room) return true;
    auto* trs = static_cast<Trs*>(allocate(sizeof(Trs) * 2 * count));
    auto* kind = static_cast<uint8_t*>(allocate(count));
    if (!trs || !kind) return release(trs), release(kind), false;
    release(entry.from_trs);
    release(entry.kind);
    entry.from_trs = trs, entry.to_trs_buf = trs + count, entry.kind = kind, entry.trs_room = count;
    return true;
}

using DrawerUpdate = decltype(t::code_site::instance_drawer_update)::Function;
DrawerUpdate next_drawer = nullptr;

void drawer_update(void* at) {
    next_drawer(at);
    const uint64_t found = reinterpret_cast<uint64_t>(at);
    const PresentedMoment m = moment_slot.load();
    if (!m.active || !(m.parts & kPartCrowds) || found != drawer() || !on_game_thread()) return;
    const uint64_t list = game::read_or<uint64_t>(found + t::instance_drawer::components);
    const int32_t parts = game::read_or<int32_t>(found + t::instance_drawer::count);
    for (int32_t i = 0; list && i < parts && i < 256; ++i) {
        const uint64_t part = game::read_or<uint64_t>(list + 8 * uint64_t(i));
        if (!part) continue;
        const uint64_t data = game::read_or<uint64_t>(part + t::instanced_mesh::instances);
        const int32_t many = game::read_or<int32_t>(part + t::instanced_mesh::count);
        CrowdPart* entry = crowd_of(part, many > 0);
        if (!entry) continue;
        if (many <= 0 || uint32_t(many) > kMostInstances || !data || !make_room(*entry, uint32_t(many)) ||
            !game::readable(data, uint64_t(many) * 64)) {
            if (entry->used) entry->used = false, --crowds_active; // no instances, or ones it cannot keep: shown as the game leaves them
            continue;
        }
        // A second update in one step keeps the newest; a count that changed is another list.
        const bool next = entry->step && m.steps == entry->step + 1 && uint32_t(many) == entry->count;
        if (next) {
            float* swap = entry->before;
            entry->before = entry->now, entry->now = swap;
        }
        entry->pair = next || (entry->pair && m.steps == entry->step && uint32_t(many) == entry->count);
        memcpy(entry->now, reinterpret_cast<const void*>(data), 64 * uint64_t(many));
        entry->count = uint32_t(many), entry->step = m.steps, entry->trs_step = 0;
    }
}

// ---- Material values -----------------------------------------------------------------------------------

constexpr unsigned kMaterialValues = 1024;
constexpr unsigned kMaterialBuckets = 2048;
constexpr uint64_t kMaterialGap = 4;     // steps apart that two values are still shown between
constexpr float kMaterialJump = 1500;    // a value that changed this much in a step jumped (15 m, for a point)
constexpr uint64_t kMaterialForget = 300; // steps a value stays kept without changing

struct MaterialValue {
    uint64_t material, weak, from, to;
    uint8_t info[16];
    float a[4], b[4], sent;
    float rate[4]; // the change a step across the last two steps
    uint16_t bucket;
    bool used, pair, scalar;
};
MaterialValue materials[kMaterialValues] = {};
uint64_t material_used[kMaterialValues / 64] = {};
uint16_t material_head[kMaterialBuckets] = {};
uint16_t material_next[kMaterialValues] = {};
bool giving = false; // the presenter's own calls are not kept

using MaterialPush = decltype(t::code_site::material_vector_push)::Function;
MaterialPush next_vector = nullptr, next_scalar = nullptr;

uint16_t material_bucket(uint64_t material, const uint8_t info[16], bool scalar) {
    uint64_t a, b;
    memcpy(&a, info, 8);
    memcpy(&b, info + 8, 8);
    uint64_t h = ((material >> 4) * 0x9E3779B97F4A7C15ull) ^ (a * 0xBF58476D1CE4E5B9ull) ^ (b * 0x94D049BB133111EBull) ^ uint64_t(scalar);
    h ^= h >> 30;
    return uint16_t(h & (kMaterialBuckets - 1));
}

void material_unlink(unsigned slot) {
    MaterialValue& entry = materials[slot];
    if (!entry.used) return;
    const uint16_t target = uint16_t(slot + 1);
    uint16_t* link = &material_head[entry.bucket];
    while (*link && *link != target) link = &material_next[*link - 1];
    if (*link == target) *link = material_next[slot];
    material_next[slot] = 0;
    material_used[slot / 64] &= ~(uint64_t(1) << (slot & 63));
    entry.used = false;
}

MaterialValue* material_of(uint64_t material, const uint8_t info[16], bool scalar, bool add) {
    const uint16_t b = material_bucket(material, info, scalar);
    for (uint16_t cur = material_head[b]; cur; cur = material_next[cur - 1]) {
        MaterialValue& entry = materials[cur - 1];
        if (entry.material == material && entry.scalar == scalar && !memcmp(entry.info, info, 16)) return &entry;
    }
    if (!add) return nullptr;
    unsigned slot = kMaterialValues;
    for (unsigned w = 0; w < kMaterialValues / 64; ++w) {
        const uint64_t free_bits = ~material_used[w];
        if (free_bits) {
            slot = w * 64 + first_bit(free_bits);
            break;
        }
    }
    if (slot >= kMaterialValues) {
        // Full: the value unchanged the longest gives up its place.
        unsigned oldest = kMaterialValues;
        for (unsigned i = 0; i < kMaterialValues; ++i)
            if (materials[i].used && (oldest >= kMaterialValues || materials[i].to < materials[oldest].to)) oldest = i;
        if (oldest >= kMaterialValues || materials[oldest].sent < 1) return count(counts.overflows), nullptr; // its renderer copy would keep a value between
        material_unlink(oldest);
        slot = oldest;
    }
    MaterialValue& at = materials[slot];
    at = {};
    at.used = true, at.material = material, at.weak = game::to_weak_value(material), at.scalar = scalar, at.sent = 1, at.bucket = b;
    memcpy(at.info, info, 16);
    material_used[slot / 64] |= uint64_t(1) << (slot & 63);
    material_next[slot] = material_head[b];
    material_head[b] = uint16_t(slot + 1);
    return &at;
}

void keep_material(void* material, const void* parameter, bool scalar) {
    const PresentedMoment m = moment_slot.load();
    if (giving || !m.active || !(m.parts & kPartMaterials) || !material || !parameter || !on_game_thread()) return;
    uint8_t info[16];
    float value[4] = {};
    const uint64_t at = reinterpret_cast<uint64_t>(parameter);
    if (!game::read(at + t::material_parameter::info, info) ||
        !game::readable(at + t::material_parameter::value, scalar ? 4 : 16))
        return;
    memcpy(value, reinterpret_cast<const void*>(at + t::material_parameter::value), scalar ? 4 : 16);
    for (float v : value) if (!finite(v)) return;
    // A value pushed between steps is the game's own business. What was kept is not shown over it.
    if (!presenter_in_step()) {
        MaterialValue* kept = material_of(reinterpret_cast<uint64_t>(material), info, scalar, false);
        if (!kept) return;
        memcpy(kept->b, value, sizeof value);
        kept->pair = false, kept->sent = 1;
        return;
    }
    MaterialValue* entry = material_of(reinterpret_cast<uint64_t>(material), info, scalar, true);
    if (!entry) return;
    const uint64_t step = m.steps;
    if (!entry->to) {
        memcpy(entry->b, value, sizeof value), entry->to = step;
    } else if (step == entry->to) {
        memcpy(entry->b, value, sizeof value); // set again in the same step: the newest is the step's
    } else {
        // A tiny reversal near a smooth peak (e.g. plant wind sway sine crest) is not a wraparound.
        constexpr float kMaterialSnapFloor = 0.25f;
        float most = 0, rate[4];
        bool snap = false;
        for (unsigned i = 0; i < 4; ++i) {
            const float d = value[i] > entry->b[i] ? value[i] - entry->b[i] : entry->b[i] - value[i];
            if (d > most) most = d;
            // A value that went back across this step much faster than it went on across the step before wrapped,
            // as a looping clip's time or a turning angle does, or was set again: shown at once, not swept back.
            rate[i] = (value[i] - entry->b[i]) / float(step - entry->to);
            const float before = entry->rate[i] < 0 ? -entry->rate[i] : entry->rate[i], now = rate[i] < 0 ? -rate[i] : rate[i];
            if (rate[i] * entry->rate[i] < 0 && now > kMaterialSnapFloor && now > kSnapTimes * before) snap = true;
        }
        if (snap) count(counts.material_snaps);
        entry->pair = most > 0 && step - entry->to <= kMaterialGap && most < kMaterialJump && !snap;
        memcpy(entry->rate, rate, sizeof rate);
        memcpy(entry->a, entry->b, sizeof value), memcpy(entry->b, value, sizeof value);
        entry->from = entry->to, entry->to = step;
    }
    entry->sent = 1; // the renderer has the game's own value now
}

// A build that makes the push inline in the material instance's own setters: what a setter leaves in the instance's
// values is kept as its push would have been. A value set by name is the one of that name with no index.
uint64_t value_named(uint64_t material, uint64_t name, bool scalar) {
    const uint64_t values = material + (scalar ? t::material_instance_values::scalars : t::material_instance_values::vectors);
    const uint64_t size = scalar ? t::material_scalar_value::size : t::material_vector_value::size;
    uint64_t data = 0;
    int32_t count = 0;
    if (!game::read(values + t::array::data, data) || !game::read(values + t::array::count, count) || !data || count <= 0 ||
        uint32_t(count) > t::constant::max_objects)
        return 0;
    if (!game::readable(data, uint64_t(count) * size)) return 0;
    for (int32_t i = 0; i < count; ++i) {
        const uint64_t at = data + uint64_t(i) * size;
        uint64_t entry_name = 0;
        memcpy(&entry_name, reinterpret_cast<const void*>(at + t::material_parameter::info), sizeof entry_name);
        if (entry_name != name) continue;
        int32_t entry_index = 0;
        memcpy(&entry_index, reinterpret_cast<const void*>(at + t::material_parameter::index), sizeof entry_index);
        if (entry_index == -1) return at;
    }
    return 0;
}
using ScalarSet = decltype(t::code_site::material_scalar_set)::Function;
using ScalarSetIndex = decltype(t::code_site::material_scalar_set_index)::Function;
using VectorSet = decltype(t::code_site::material_vector_set)::Function;
ScalarSet next_scalar_set = nullptr;
ScalarSetIndex next_scalar_set_index = nullptr;
VectorSet next_vector_set = nullptr;
void scalar_set(void* material, uint64_t name, float value) {
    next_scalar_set(material, name, value);
    const PresentedMoment m = moment_slot.load();
    if (giving || !m.active || !(m.parts & kPartMaterials) || !material || !on_game_thread()) return;
    if (const uint64_t kept = value_named(reinterpret_cast<uint64_t>(material), name, true))
        keep_material(material, reinterpret_cast<const void*>(kept), true);
}
bool scalar_set_index(void* material, int32_t index, float value) {
    const bool set = next_scalar_set_index(material, index, value);
    const PresentedMoment m = moment_slot.load();
    if (!set || giving || !m.active || !(m.parts & kPartMaterials) || !material || index < 0 || !on_game_thread()) return set;
    const uint64_t values = reinterpret_cast<uint64_t>(material) + t::material_instance_values::scalars;
    int32_t count = 0;
    uint64_t data = 0;
    if (game::read(values + t::array::count, count) && index < count && game::read(values + t::array::data, data) && data)
        keep_material(material, reinterpret_cast<const void*>(data + uint64_t(index) * t::material_scalar_value::size), true);
    return set;
}
void vector_set(void* material, uint64_t name, float r, float g, float b, float a) {
    next_vector_set(material, name, r, g, b, a);
    const PresentedMoment m = moment_slot.load();
    if (giving || !m.active || !(m.parts & kPartMaterials) || !material || !on_game_thread()) return;
    if (const uint64_t kept = value_named(reinterpret_cast<uint64_t>(material), name, false))
        keep_material(material, reinterpret_cast<const void*>(kept), false);
}

void vector_push(void* material, const void* parameter) {
    next_vector(material, parameter);
    keep_material(material, parameter, false);
}
void scalar_push(void* material, const void* parameter) {
    next_scalar(material, parameter);
    keep_material(material, parameter, true);
}

void give(MaterialValue& entry, const float value[4]) {
    alignas(16) uint8_t parameter[32] = {};
    memcpy(parameter + t::material_parameter::info, entry.info, 16);
    memcpy(parameter + t::material_parameter::value, value, entry.scalar ? 4 : 16);
    giving = true;
    (entry.scalar ? next_scalar : next_vector)(reinterpret_cast<void*>(entry.material), parameter);
    giving = false;
}

void materials_present(const PresentedMoment& m) {
    if (!next_vector || !next_scalar) return;
    const double place = at_of(m);
    for (unsigned w = 0; w < kMaterialValues / 64; ++w) {
        uint64_t bits = material_used[w];
        while (bits) {
            const unsigned idx = w * 64 + first_bit(bits);
            bits &= bits - 1;
            MaterialValue& entry = materials[idx];
            if (!entry.weak || game::from_weak_value(entry.weak) != entry.material) {
                material_unlink(idx);
                continue;
            }
            const bool between = (m.parts & kPartMaterials) && entry.pair && entry.to == m.steps;
            const float f = between ? place_between(entry.from, entry.to, place) : 1;
            if (f < 1) {
                float value[4];
                for (unsigned i = 0; i < 4; ++i) value[i] = entry.a[i] + (entry.b[i] - entry.a[i]) * f;
                give(entry, value);
                entry.sent = f;
                count(counts.material_blends);
            } else if (entry.sent < 1) {
                give(entry, entry.b); // it stopped changing: its renderer copy gets the game's value back
                entry.sent = 1;
                count(counts.material_restores);
            } else if (entry.to + kMaterialForget < m.steps) {
                material_unlink(idx);
            }
        }
    }
}

// ---- Material parameter collections (MPC_Camera PlayerWind/DistanceRate, MPC_Env) ----------------------
//
// UWorld::ParameterCollectionInstances holds the world's active UMaterialParameterCollectionInstance objects
// (typically 2-4: MPC_Camera, MPC_Env, etc.). Once per step we snapshot each collection's authoritative
// FVector4 parameter array via GetParameterData into a pre-sized stack buffer (matching ArrayMax == needed
// so GetParameterData never reallocates), then push the per-channel blended FVector4 array to the render
// thread via GameThread_UpdateContents before each picture. Gameplay maps are never mutated.

constexpr unsigned kMpcs = 32;
constexpr uint32_t kMpcMaxVecs = 128;
constexpr uint64_t kMpcGap = 4;
constexpr float kMpcSnapFloor = 0.25f;

struct MpcVecArray {
    uint64_t data;
    int32_t count, max;
};

struct MpcEntry {
    uint64_t instance, weak, resource, from, to;
    uint8_t guid[16], owner_name[8];
    uint32_t count, room; // FVector4 count (4 floats each)
    float sent;
    bool used, seen, any_pair, has_prev_rate;
    float *a, *b, *prev_rate, *cur_rate, *shown; // 4 * room floats each in one allocation
    uint8_t* blend_mask; // 4 * room bytes
};
MpcEntry mpcs[kMpcs] = {};
uint32_t mpcs_active = 0;
uint64_t mpcs_step = 0;

MpcEntry* mpc_of(uint64_t instance, bool add) {
    MpcEntry* empty = nullptr;
    for (MpcEntry& entry : mpcs) {
        if (entry.used && entry.instance == instance) return &entry;
        if (!entry.used && !empty) empty = &entry;
    }
    if (!add) return nullptr;
    if (!empty) return count(counts.overflows), nullptr;
    empty->used = true, empty->seen = false, empty->instance = instance, empty->weak = 0, empty->resource = 0;
    empty->from = empty->to = 0, empty->count = 0, empty->sent = 1, empty->any_pair = empty->has_prev_rate = false;
    ++mpcs_active;
    return empty;
}

bool make_mpc_room(MpcEntry& entry, uint32_t vecs) {
    if (vecs <= entry.room) return true;
    const uint32_t floats = vecs * 4;
    auto* buf = static_cast<float*>(allocate(sizeof(float) * 5 * floats));
    auto* mask = static_cast<uint8_t*>(allocate(floats));
    if (!buf || !mask) return release(buf), release(mask), false;
    release(entry.a);
    release(entry.blend_mask);
    entry.a = buf;
    entry.b = buf + floats;
    entry.prev_rate = buf + 2 * floats;
    entry.cur_rate = buf + 3 * floats;
    entry.shown = buf + 4 * floats;
    entry.blend_mask = mask;
    entry.room = vecs;
    entry.to = entry.from = 0;
    entry.any_pair = entry.has_prev_rate = false;
    return true;
}

void mpcs_present(const PresentedMoment& m) {
    if (!(m.parts & kPartMaterials) || !t::bound(t::fn::mpc_get_data) || !t::bound(t::fn::mpc_update_contents) ||
        !t::present(t::world::parameter_collections) || !t::present(t::mpc_instance::collection) ||
        !t::present(t::mpc_instance::resource) || !t::present(t::mpc_asset::state_id) ||
        !t::present(t::mpc_asset::scalar_count) || !t::present(t::mpc_asset::vector_count))
        return;
    const uint64_t world = game::global<uint64_t>(t::data::world);
    if (!world) return;
    const uint64_t list_at = world + t::world::parameter_collections;
    uint64_t list_data = 0;
    int32_t listed = 0;
    if (!game::read(list_at + t::array::data, list_data) || !game::read(list_at + t::array::count, listed) ||
        listed <= 0 || listed > int32_t(kMpcs) || !list_data || !game::readable(list_data, uint64_t(listed) * 8))
        return;
    const bool fresh = mpcs_step != m.steps;
    if (fresh)
        for (MpcEntry& e : mpcs) e.seen = false;
    const double place = at_of(m);
    for (int32_t idx = 0; idx < listed; ++idx) {
        const uint64_t inst = game::read_or<uint64_t>(list_data + uint64_t(idx) * 8);
        if (!inst) continue;
        const uint64_t collection = game::read_or<uint64_t>(inst + t::mpc_instance::collection);
        const uint64_t resource = game::read_or<uint64_t>(inst + t::mpc_instance::resource);
        if (!collection || !resource) continue;
        int32_t scalars = 0, vectors = 0;
        if (!game::read(collection + t::mpc_asset::scalar_count, scalars) ||
            !game::read(collection + t::mpc_asset::vector_count, vectors) || scalars < 0 || vectors < 0)
            continue;
        const int32_t needed = (scalars ? (scalars + 3) / 4 : 0) + vectors;
        if (needed <= 0 || uint32_t(needed) > kMpcMaxVecs) continue;
        uint8_t guid[16], owner_name[8];
        if (!game::read(collection + t::mpc_asset::state_id, guid) ||
            !game::read(inst + t::object::name, owner_name))
            continue;
        MpcEntry* entry = mpc_of(inst, true);
        if (!entry || !make_mpc_room(*entry, uint32_t(needed))) continue;
        const uint32_t vecs = uint32_t(needed), floats = vecs * 4;
        if (entry->resource != resource || entry->count != vecs) {
            entry->resource = resource, entry->count = vecs;
            entry->from = entry->to = 0, entry->sent = 1, entry->any_pair = entry->has_prev_rate = false;
        }
        entry->weak = game::to_weak_value(inst);
        memcpy(entry->guid, guid, sizeof guid);
        memcpy(entry->owner_name, owner_name, sizeof owner_name);
        entry->seen = true;
        if (entry->to != m.steps) {
            alignas(16) float buf[kMpcMaxVecs * 4];
            MpcVecArray out{reinterpret_cast<uint64_t>(buf), 0, needed};
            t::fn::mpc_get_data(reinterpret_cast<void*>(inst), &out);
            if (out.count != needed || out.data != reinterpret_cast<uint64_t>(buf)) continue;
            if (!entry->to) {
                memcpy(entry->b, buf, size_t(floats) * sizeof(float));
                memset(entry->prev_rate, 0, size_t(floats) * sizeof(float));
                memset(entry->cur_rate, 0, size_t(floats) * sizeof(float));
                memset(entry->blend_mask, 0, floats);
                entry->to = m.steps, entry->from = 0, entry->any_pair = entry->has_prev_rate = false;
            } else {
                const bool changed = memcmp(entry->b, buf, size_t(floats) * sizeof(float)) != 0;
                if (entry->from) {
                    memcpy(entry->prev_rate, entry->cur_rate, size_t(floats) * sizeof(float));
                    entry->has_prev_rate = true;
                }
                memcpy(entry->a, entry->b, size_t(floats) * sizeof(float));
                memcpy(entry->b, buf, size_t(floats) * sizeof(float));
                entry->from = entry->to, entry->to = m.steps;
                if (changed && entry->to - entry->from <= kMpcGap) {
                    const float span = float(entry->to - entry->from);
                    bool any = false;
                    for (uint32_t k = 0; k < floats; ++k) {
                        const float a = entry->a[k], b = entry->b[k];
                        if (!finite(a) || !finite(b) || a == b) {
                            entry->cur_rate[k] = 0, entry->blend_mask[k] = 0;
                            continue;
                        }
                        const float d = b > a ? b - a : a - b;
                        const float r = (b - a) / span;
                        entry->cur_rate[k] = r;
                        const float before = entry->prev_rate[k] < 0 ? -entry->prev_rate[k] : entry->prev_rate[k];
                        const float cur = r < 0 ? -r : r;
                        const bool snap = entry->has_prev_rate && r * entry->prev_rate[k] < 0 && cur > kMpcSnapFloor &&
                                          cur > kSnapTimes * before;
                        if (d < kMaterialJump && !snap) entry->blend_mask[k] = 1, any = true;
                        else entry->blend_mask[k] = 0;
                    }
                    entry->any_pair = any;
                } else {
                    memset(entry->cur_rate, 0, size_t(floats) * sizeof(float));
                    memset(entry->blend_mask, 0, floats);
                    entry->any_pair = false;
                }
            }
        }
        const float f = entry->any_pair ? place_between(entry->from, entry->to, place) : 1;
        if (f < 1) {
            for (uint32_t k = 0; k < floats; ++k)
                entry->shown[k] = entry->blend_mask[k] ? entry->a[k] + (entry->b[k] - entry->a[k]) * f : entry->b[k];
            const MpcVecArray temp{reinterpret_cast<uint64_t>(entry->shown), needed, needed};
            t::fn::mpc_update_contents(reinterpret_cast<void*>(resource), entry->guid, &temp, entry->owner_name, false);
            entry->sent = f;
            count(counts.mpc_blends);
            count(counts.mpc_sends);
        } else if (entry->sent < 1) {
            const MpcVecArray native{reinterpret_cast<uint64_t>(entry->b), needed, needed};
            t::fn::mpc_update_contents(reinterpret_cast<void*>(resource), entry->guid, &native, entry->owner_name, false);
            entry->sent = 1;
            count(counts.mpc_sends);
        }
    }
    if (fresh) {
        for (MpcEntry& e : mpcs)
            if (e.used && !e.seen) e.used = false, --mpcs_active;
        mpcs_step = m.steps;
    }
}

// ---- Particle system BaseScale (whistle circle and scaled Cascade emitters) -----------------------------
//
// When a UParticleSystemComponent scales its particles through BaseScale (for example the expanding whistle
// circle), FillReplayData reads BaseScale during UpdateDynamicData before handing replay data to the render
// proxy. Keeping the last two steps of BaseScale and temporarily presenting the blended scale during
// UpdateDynamicData smooths scale growth without leaving gameplay state modified.

constexpr unsigned kParticleScales = 128;
constexpr unsigned kParticleScaleBuckets = 256;
constexpr uint64_t kScaleGap = 4;
constexpr uint64_t kScaleForget = 300;
constexpr float kScaleJump = 50.0f;
constexpr float kScaleSnapFloor = 0.25f;

struct ParticleScale {
    uint64_t part, weak, from, to, sent_frame;
    float a[3], b[3], rate[3], sent;
    uint16_t bucket;
    bool used, pair, measured;
};
Lock scales_lock;
ParticleScale scales[kParticleScales] = {};
uint64_t scale_used[kParticleScales / 64] = {};
uint16_t scale_head[kParticleScaleBuckets] = {};
uint16_t scale_next[kParticleScales] = {};
uint16_t scale_bucket_counts[kParticleScaleBuckets] = {};

using ParticleDynamicData = decltype(t::slot::particle_dynamic_data)::Function;
ParticleDynamicData next_particle_dynamic = nullptr;

uint16_t scale_bucket(uint64_t part) {
    return uint16_t((((part >> 4) * 0x9E3779B97F4A7C15ull) >> 32) & (kParticleScaleBuckets - 1));
}

bool scale_maybe_present(uint64_t part) {
    return __atomic_load_n(&scale_bucket_counts[scale_bucket(part)], __ATOMIC_ACQUIRE) != 0;
}

void scale_unlink(unsigned slot) {
    ParticleScale& entry = scales[slot];
    if (!entry.used) return;
    const uint16_t target = uint16_t(slot + 1);
    uint16_t* link = &scale_head[entry.bucket];
    while (*link && *link != target) link = &scale_next[*link - 1];
    if (*link == target) *link = scale_next[slot];
    scale_next[slot] = 0;
    scale_used[slot / 64] &= ~(uint64_t(1) << (slot & 63));
    __atomic_fetch_sub(&scale_bucket_counts[entry.bucket], uint16_t(1), __ATOMIC_RELEASE);
    entry.used = false;
}

ParticleScale* scale_of(uint64_t part, bool add) {
    const uint16_t b = scale_bucket(part);
    for (uint16_t cur = scale_head[b]; cur; cur = scale_next[cur - 1]) {
        ParticleScale& entry = scales[cur - 1];
        if (entry.part == part) return &entry;
    }
    if (!add) return nullptr;
    unsigned slot = kParticleScales;
    for (unsigned w = 0; w < kParticleScales / 64; ++w) {
        const uint64_t free_bits = ~scale_used[w];
        if (free_bits) {
            slot = w * 64 + first_bit(free_bits);
            break;
        }
    }
    if (slot >= kParticleScales) {
        unsigned oldest = kParticleScales;
        for (unsigned i = 0; i < kParticleScales; ++i)
            if (scales[i].used && (oldest >= kParticleScales || scales[i].to < scales[oldest].to)) oldest = i;
        if (oldest >= kParticleScales || scales[oldest].sent < 1) return count(counts.overflows), nullptr;
        scale_unlink(oldest);
        slot = oldest;
    }
    ParticleScale& at = scales[slot];
    at = {};
    at.used = true, at.part = part, at.weak = game::to_weak_value(part), at.sent = 1, at.bucket = b;
    scale_used[slot / 64] |= uint64_t(1) << (slot & 63);
    scale_next[slot] = scale_head[b];
    scale_head[b] = uint16_t(slot + 1);
    __atomic_fetch_add(&scale_bucket_counts[b], uint16_t(1), __ATOMIC_RELEASE);
    return &at;
}

bool particle_scale_live(uint64_t part, uint64_t weak) {
    if (!part || !weak || game::from_weak_value(weak) != part) return false;
    const uint32_t flags = game::read_or<uint32_t>(part + t::actor_component::lifecycle_flags);
    if ((~flags & 3) != 0) return false;
    return game::read_or<uint64_t>(part + t::primitive::proxy) != 0;
}

void particle_dynamic_data(void* part) {
    const PresentedMoment m = moment_slot.load();
    if (!part || !m.active || !(m.parts & kPartParticles) || !t::present(t::particle_component::base_scale))
        return next_particle_dynamic(part);
    const uint64_t at_part = reinterpret_cast<uint64_t>(part);
    float now[3];
    if (!game::read(at_part + t::particle_component::base_scale, now) || !finite(now[0]) || !finite(now[1]) || !finite(now[2]))
        return next_particle_dynamic(part);
    // Most particle systems stay at unit BaseScale {1, 1, 1}: skip lock and table lookup unless already tracked.
    const bool unit = now[0] == 1.0f && now[1] == 1.0f && now[2] == 1.0f;
    if (unit && !scale_maybe_present(at_part))
        return next_particle_dynamic(part);
    float from_s[3] = {}, to_s[3] = {};
    float f = 1;
    const auto track = [&]() {
        Held held(scales_lock);
        // A nonempty bucket can belong to another component. Only a real change needs a new slot.
        ParticleScale* entry = scale_of(at_part, !unit);
        if (!entry) return;
        const uint64_t step = m.steps;
        if (!entry->to) {
            memcpy(entry->b, now, sizeof now), entry->to = step, entry->pair = false, entry->measured = false;
        } else if (step == entry->to) {
            memcpy(entry->b, now, sizeof now);
        } else if (!memcmp(entry->b, now, sizeof now)) {
            entry->pair = false, entry->to = step, entry->measured = false;
            entry->rate[0] = entry->rate[1] = entry->rate[2] = 0;
        } else {
            float most = 0, rate[3];
            bool snap = false, flipped = false;
            const float span = float(step - entry->to);
            for (unsigned i = 0; i < 3; ++i) {
                const float d = now[i] > entry->b[i] ? now[i] - entry->b[i] : entry->b[i] - now[i];
                if (d > most) most = d;
                if ((entry->b[i] < 0) != (now[i] < 0)) flipped = true;
                rate[i] = (now[i] - entry->b[i]) / span;
                const float before = entry->rate[i] < 0 ? -entry->rate[i] : entry->rate[i];
                const float cur = rate[i] < 0 ? -rate[i] : rate[i];
                if (entry->measured && rate[i] * entry->rate[i] < 0 && cur > kScaleSnapFloor && cur > kSnapTimes * before)
                    snap = true;
            }
            entry->pair = most > 0 && step - entry->to <= kScaleGap && most < kScaleJump && !flipped && !snap;
            memcpy(entry->rate, rate, sizeof rate);
            entry->measured = true;
            memcpy(entry->a, entry->b, sizeof now), memcpy(entry->b, now, sizeof now);
            entry->from = entry->to, entry->to = step;
        }
        f = entry->pair ? place_between(entry->from, entry->to, at_of(m)) : 1;
        if (f < 1) memcpy(from_s, entry->a, sizeof from_s), memcpy(to_s, entry->b, sizeof to_s);
        entry->sent = f, entry->sent_frame = m.frame;
    };
    track();
    if (f < 1) {
        float shown[3];
        for (unsigned i = 0; i < 3; ++i) shown[i] = from_s[i] + (to_s[i] - from_s[i]) * f;
        if (game::write(at_part + t::particle_component::base_scale, shown)) {
            next_particle_dynamic(part);
            game::write(at_part + t::particle_component::base_scale, now);
            count(counts.particle_scale_blends);
            return;
        }
    }
    next_particle_dynamic(part);
}

void particle_scales_present(const PresentedMoment& m) {
    if (!next_particle_dynamic || !t::present(t::particle_component::base_scale))
        return;
    struct DueScale {
        uint64_t part;
        float real[3], shown[3];
        bool blend;
    };
    DueScale due[kParticleScales];
    unsigned many = 0;
    const double place = at_of(m);
    {
        Held held(scales_lock);
        bool any = false;
        for (unsigned w = 0; w < kParticleScales / 64; ++w)
            if (scale_used[w]) any = true;
        if (!any) return;
        for (unsigned w = 0; w < kParticleScales / 64; ++w) {
            uint64_t bits = scale_used[w];
            while (bits) {
                const unsigned idx = w * 64 + first_bit(bits);
                bits &= bits - 1;
                ParticleScale& entry = scales[idx];
                if (!particle_scale_live(entry.part, entry.weak)) {
                    scale_unlink(idx);
                    continue;
                }
                if (entry.sent_frame == m.frame) continue;
                const bool between = (m.parts & kPartParticles) && entry.pair && entry.to == m.steps;
                const float f = between ? place_between(entry.from, entry.to, place) : 1;
                if (f < 1) {
                    float real[3];
                    if (!game::read(entry.part + t::particle_component::base_scale, real)) continue;
                    DueScale& out = due[many++];
                    out.part = entry.part, out.blend = true;
                    memcpy(out.real, real, sizeof real);
                    for (unsigned i = 0; i < 3; ++i) out.shown[i] = entry.a[i] + (entry.b[i] - entry.a[i]) * f;
                    entry.sent = f, entry.sent_frame = m.frame;
                } else if (entry.sent < 1) {
                    DueScale& out = due[many++];
                    out.part = entry.part, out.blend = false;
                    entry.sent = 1, entry.sent_frame = m.frame;
                } else if (entry.to + kScaleForget < m.steps) {
                    scale_unlink(idx);
                }
            }
        }
    }
    for (unsigned i = 0; i < many; ++i) {
        const DueScale& item = due[i];
        if (item.blend) {
            if (game::write(item.part + t::particle_component::base_scale, item.shown)) {
                next_particle_dynamic(reinterpret_cast<void*>(item.part));
                game::write(item.part + t::particle_component::base_scale, item.real);
                count(counts.particle_scale_blends);
                count(counts.particle_scale_sends);
            }
        } else {
            next_particle_dynamic(reinterpret_cast<void*>(item.part));
            count(counts.particle_scale_sends);
        }
    }
}

// ---- Particles -----------------------------------------------------------------------------------------

// The fraction of each recent view family's picture, by its world time; written on the game's thread, read on the
// render thread. A packed entry is the time's bits and the fraction's.
constexpr unsigned kFamilies = 8;
uint64_t families[kFamilies] = {};
unsigned next_family = 0;
// The fraction of the scene being drawn on the render thread, or negative while none is known, as its bits.
uint32_t drawing_bits = 0xBF800000u;
void set_drawing(float f) {
    uint32_t bits;
    memcpy(&bits, &f, sizeof bits);
    __atomic_store_n(&drawing_bits, bits, __ATOMIC_RELEASE);
}
float drawing() {
    const uint32_t bits = __atomic_load_n(&drawing_bits, __ATOMIC_RELAXED);
    float f;
    memcpy(&f, &bits, sizeof f);
    return f;
}

using SceneRender = decltype(t::code_site::scene_render)::Function;
SceneRender next_render = nullptr;

void scene_render(void* command, void* commands) {
    const uint64_t renderer = game::read_or<uint64_t>(reinterpret_cast<uint64_t>(command));
    const uint32_t time = renderer ? game::read_or<uint32_t>(renderer + t::scene_renderer::world_seconds) : 0;
    float fraction = -1;
    for (const uint64_t& packed : families) {
        const uint64_t entry = __atomic_load_n(&packed, __ATOMIC_ACQUIRE);
        if (entry && uint32_t(entry) == time) {
            const uint32_t bits = uint32_t(entry >> 32);
            memcpy(&fraction, &bits, sizeof fraction);
        }
    }
    count(counts.renders);
    const PresentedMoment m = moment_slot.load();
    if (!(m.parts & kPartParticles)) fraction = -1; // drawn as the game left them, and still timed
    if (fraction >= 0 && fraction < 1) count(counts.renders_known);
    set_drawing(fraction >= 0 && fraction < 1 ? fraction : -1.0f);
    const uint64_t began = microseconds ? microseconds() : 0;
    static uint64_t last_began = 0; // the render thread's only
    if (last_began && began > last_began) {
        const uint32_t at = __atomic_fetch_add(&counts.render_gaps, 1, __ATOMIC_RELAXED);
        if (at < 240) counts.render_gap_ms[at] = float(began - last_began) / 1000;
    }
    last_began = began;
    next_render(command, commands);
    if (microseconds) {
        const uint64_t took = microseconds() - began;
        __atomic_fetch_add(&counts.rendering_us, took, __ATOMIC_RELAXED);
        const uint32_t at = __atomic_fetch_add(&counts.scenes_timed, 1, __ATOMIC_RELAXED);
        if (at < 240) counts.scene_ms[at] = float(took) / 1000;
    }
    set_drawing(-1.0f);
}

bool finite3(const float v[3]) { return finite(v[0]) && finite(v[1]) && finite(v[2]); }

// A particle's place that far between its location before its last update and after.
bool particle_shown(uint64_t particle, float f, float shown[3]) {
    float old[3], location[3];
    memcpy(old, reinterpret_cast<const void*>(particle + t::particle::old_location), sizeof old);
    memcpy(location, reinterpret_cast<const void*>(particle + t::particle::location), sizeof location);
    for (unsigned i = 0; i < 3; ++i) shown[i] = old[i] + (location[i] - old[i]) * f;
    return finite3(shown);
}

float lane(const NativeFrame& frame, uint64_t q, unsigned i) {
    float value;
    memcpy(&value, frame.q[q] + 4 * i, sizeof value);
    return value;
}
void set_lane(NativeFrame& frame, uint64_t q, unsigned i, float value) { memcpy(frame.q[q] + 4 * i, &value, sizeof value); }

// A route frame's register that may be either kind: 0 to 30 a general register holding a float's bits, 32 to 63 the
// vector register 32 below, its lowest lane.
float either(const NativeFrame& frame, uint64_t at) {
    if (at >= 32) return lane(frame, at - 32, 0);
    const uint32_t bits = uint32_t(frame.x[at]);
    float value;
    memcpy(&value, &bits, sizeof value);
    return value;
}
void set_either(NativeFrame& frame, uint64_t at, float value) {
    if (at >= 32) return set_lane(frame, at - 32, 0, value);
    uint32_t bits;
    memcpy(&bits, &value, sizeof bits);
    frame.x[at] = bits;
}

// A sprite's vertices: its location's x and y in a 64-bit vector register and its z in another register, its old
// location in one 64-bit and one 32-bit vector register. Both move by the same amount, so the sprite keeps its
// velocity's direction and length.
void on_sprite(NativeFrame& frame) {
    const float f = drawing();
    if (!(f >= 0 && f < 1)) return;
    namespace r = t::route_frame::particle_sprite;
    float location[3] = {lane(frame, r::location, 0), lane(frame, r::location, 1), either(frame, r::z)};
    float old[3] = {lane(frame, r::old, 0), lane(frame, r::old, 1), lane(frame, r::old_z, 0)};
    const float dx = location[0] - old[0], dy = location[1] - old[1], dz = location[2] - old[2];
    if (dx == 0 && dy == 0 && dz == 0) return;
    const float shown[3] = {old[0] + dx * f, old[1] + dy * f, old[2] + dz * f};
    const float before[3] = {shown[0] - dx, shown[1] - dy, shown[2] - dz};
    if (!finite3(shown) || !finite3(before)) return;
    set_lane(frame, r::location, 0, shown[0]), set_lane(frame, r::location, 1, shown[1]);
    set_either(frame, r::z, shown[2]);
    set_lane(frame, r::old, 0, before[0]), set_lane(frame, r::old, 1, before[1]), set_lane(frame, r::old_z, 0, before[2]);
    count(counts.sprites);
}

// Where each thread keeps the place it gives a mesh particle's transform.
struct ThreadPlace {
    alignas(16) float place[4];
};
ThreadSlots<ThreadPlace, 128> places{};
float* place_of_thread() {
    ThreadPlace* slot = places.get(current_thread_token());
    return slot ? slot->place : nullptr;
}

// A mesh particle's transform is made from the location a register points at: it is given the shown place instead.
void mesh_place(NativeFrame& frame, uint64_t particle, uint64_t location_pointer) {
    const float f = drawing();
    if (!(f >= 0 && f < 1)) return;
    float* place = place_of_thread();
    float shown[3];
    if (!place || !particle_shown(frame.x[particle], f, shown)) return;
    memcpy(place, shown, sizeof shown), place[3] = 0;
    frame.x[location_pointer] = reinterpret_cast<uint64_t>(place);
    count(counts.meshes);
}
// With the camera's offset the location is loaded again: x and y in one 64-bit vector register, then z in a 32-bit one.
void mesh_xy(NativeFrame& frame, uint64_t particle, uint64_t xy) {
    const float f = drawing();
    float shown[3];
    if (!(f >= 0 && f < 1) || !particle_shown(frame.x[particle], f, shown)) return;
    set_lane(frame, xy, 0, shown[0]), set_lane(frame, xy, 1, shown[1]);
}
void mesh_z(NativeFrame& frame, uint64_t particle, uint64_t z) {
    const float f = drawing();
    float shown[3];
    if (!(f >= 0 && f < 1) || !particle_shown(frame.x[particle], f, shown)) return;
    set_lane(frame, z, 0, shown[2]);
}
namespace mesh = t::route_frame::particle_mesh_place;
namespace mesh_x = t::route_frame::particle_mesh_xy;
namespace mesh_h = t::route_frame::particle_mesh_z;
void on_mesh_place(NativeFrame& frame) { mesh_place(frame, mesh::particle, mesh::location_pointer); }
void on_mesh_xy(NativeFrame& frame) { mesh_xy(frame, mesh_x::particle, mesh_x::xy); }
void on_mesh_z(NativeFrame& frame) { mesh_z(frame, mesh_h::particle, mesh_h::z); }
// The same in the transform's own copy, where a build has inlined it in the instance loop as well.
namespace lone = t::route_frame::particle_lone_place;
namespace lone_x = t::route_frame::particle_lone_xy;
namespace lone_h = t::route_frame::particle_lone_z;
void on_lone_place(NativeFrame& frame) { mesh_place(frame, lone::particle, lone::location_pointer); }
void on_lone_xy(NativeFrame& frame) { mesh_xy(frame, lone_x::particle, lone_x::xy); }
void on_lone_z(NativeFrame& frame) { mesh_z(frame, lone_h::particle, lone_h::z); }

} // namespace

bool effects_start(TSUCHI_Mod* self, uint64_t (*clock_microseconds)()) {
    microseconds = clock_microseconds;
    uint64_t id = 0;
    bool all = hook_site(self, t::code_site::instance_drawer_update, &drawer_update, &next_drawer, &id, kHookFast) == TSUCHI_OK;
    all = hook_site(self, t::code_site::scene_render, &scene_render, &next_render, &id, kHookFast) == TSUCHI_OK && all;
    all = hook_site(self, t::code_site::material_vector_push, &vector_push, &next_vector, &id, kHookFast) == TSUCHI_OK && all;
    all = hook_site(self, t::code_site::material_scalar_push, &scalar_push, &next_scalar, &id, kHookFast) == TSUCHI_OK && all;
    // A build whose setters make the push inline names them (same_as on a build where they call the pushes).
    if (t::present(t::code_sites[t::code_site::material_scalar_set.number].address)) {
        all = hook_site(self, t::code_site::material_scalar_set, &scalar_set, &next_scalar_set, &id, kHookFast) == TSUCHI_OK && all;
        all = hook_site(self, t::code_site::material_scalar_set_index, &scalar_set_index, &next_scalar_set_index, &id, kHookFast) == TSUCHI_OK && all;
        all = hook_site(self, t::code_site::material_vector_set, &vector_set, &next_vector_set, &id, kHookFast) == TSUCHI_OK && all;
    }
    if (t::present(t::slot::particle_dynamic_data.table) && t::present(t::slot::particle_dynamic_data.stock))
        all = hook_slot(self, t::slot::particle_dynamic_data, &particle_dynamic_data, &next_particle_dynamic, kHookNeedsStock | kHookFast, &id) == TSUCHI_OK && all;
    // Without the drawing's fraction the particles' routes would have none to go by.
    if (next_render) {
        all = native_route(t::native_route::particle_sprite, &on_sprite) && all;
        all = native_route(t::native_route::particle_mesh_place, &on_mesh_place) && all;
        all = native_route(t::native_route::particle_mesh_xy, &on_mesh_xy) && all;
        all = native_route(t::native_route::particle_mesh_z, &on_mesh_z) && all;
        // A build with the transform once (same_as) has these routes absent: the ones above serve both.
        if (t::present(t::native_routes[t::native_route::particle_lone_place].address)) {
            all = native_route(t::native_route::particle_lone_place, &on_lone_place) && all;
            all = native_route(t::native_route::particle_lone_xy, &on_lone_xy) && all;
            all = native_route(t::native_route::particle_lone_z, &on_lone_z) && all;
        }
    }
    return all;
}

void effects_moment(const PresentedMoment& now) { moment_slot.store(now); }

void effects_family(float world_seconds, float fraction) {
    uint32_t time, bits;
    memcpy(&time, &world_seconds, sizeof time);
    memcpy(&bits, &fraction, sizeof bits);
    __atomic_store_n(&families[next_family], uint64_t(bits) << 32 | time, __ATOMIC_RELEASE);
    next_family = (next_family + 1) % kFamilies;
}

void effects_present() {
    const PresentedMoment m = moment_slot.load();
    if (!m.active) return;
    materials_present(m);
    mpcs_present(m);
    particle_scales_present(m);
    counters_present(m);
    if (!crowds_active || !(m.parts & kPartCrowds) || !t::bound(t::fn::mark_render_state)) return;
    const double place = at_of(m);
    for (CrowdPart& entry : crowds) {
        if (!entry.used || !entry.pair || entry.step != m.steps) continue;
        const float f = place_between(entry.step - 1, entry.step, place);
        if (f >= 1) continue;
        if (!entry.weak || game::from_weak_value(entry.weak) != entry.part) {
            entry.used = false;
            --crowds_active;
            continue;
        }
        const uint64_t data = game::read_or<uint64_t>(entry.part + t::instanced_mesh::instances);
        if (!data || game::read_or<int32_t>(entry.part + t::instanced_mesh::count) != int32_t(entry.count) ||
            !game::readable(data, uint64_t(entry.count) * 64))
            continue;
        if (entry.trs_step != entry.step) {
            if (!make_trs_room(entry, entry.count)) continue;
            bool any = false;
            for (uint32_t i = 0; i < entry.count; ++i) {
                const float* a = entry.before + 16 * i;
                const float* b = entry.now + 16 * i;
                bool same = !memcmp(a, b, 64);
                if (!same) {
                    same = true;
                    for (unsigned k = 0; k < 16; ++k) {
                        const float d = a[k] > b[k] ? a[k] - b[k] : b[k] - a[k];
                        const float tol = k >= 12 ? 1e-3f : 1e-5f;
                        if (!(d <= tol)) {
                            same = false;
                            break;
                        }
                    }
                }
                if (same) {
                    entry.kind[i] = 0;
                    continue;
                }
                float move = 0;
                if (!to_trs(a, entry.from_trs[i]) || !to_trs(b, entry.to_trs_buf[i]) ||
                    (entry.from_trs[i].s[0] < 0) != (entry.to_trs_buf[i].s[0] < 0) ||
                    jumped(entry.from_trs[i].t, entry.to_trs_buf[i].t, kFarthest / 4, move)) {
                    entry.kind[i] = 1;
                } else {
                    entry.kind[i] = 2;
                    any = true;
                }
            }
            entry.any_blended = any;
            entry.trs_step = entry.step;
        }
        if (!entry.any_blended) continue;
        for (uint32_t i = 0; i < entry.count; ++i) {
            const uint8_t kind = entry.kind[i];
            if (kind == 0) continue;
            if (kind == 1) {
                memcpy(reinterpret_cast<void*>(data + 64 * uint64_t(i)), entry.now + 16 * i, 64);
                count(counts.crowd_held);
                continue;
            }
            Trs shown;
            float matrix[16];
            blend(entry.from_trs[i], entry.to_trs_buf[i], f, shown);
            to_matrix(shown, matrix);
            memcpy(reinterpret_cast<void*>(data + 64 * uint64_t(i)), matrix, sizeof matrix);
        }
        game::write<int32_t>(entry.part + t::instanced_mesh::edits, game::read_or<int32_t>(entry.part + t::instanced_mesh::edits) + 1);
        t::fn::mark_render_state(reinterpret_cast<void*>(entry.part));
        count(counts.crowd_parts);
        count(counts.crowd_instances, entry.count);
    }
}

void effects_forget() {
    for (CrowdPart& entry : crowds) entry.used = false, entry.trs_step = 0; // its block is kept for the next
    crowds_active = 0;
    for (Counter& c : counters) c.used = false;
    counters_step = 0;
    for (unsigned w = 0; w < kMaterialValues / 64; ++w) {
        uint64_t m = material_used[w];
        while (m) {
            const unsigned idx = w * 64 + first_bit(m);
            m &= m - 1;
            MaterialValue& entry = materials[idx];
            if (entry.sent < 1 && next_vector && next_scalar && game::from_weak_value(entry.weak) == entry.material)
                give(entry, entry.b);
            material_unlink(idx);
        }
    }
    uint64_t restore_scales[kParticleScales];
    unsigned restoring = 0;
    {
        Held held(scales_lock);
        for (unsigned w = 0; w < kParticleScales / 64; ++w) {
            uint64_t bits = scale_used[w];
            while (bits) {
                const unsigned idx = w * 64 + first_bit(bits);
                bits &= bits - 1;
                ParticleScale& entry = scales[idx];
                if (entry.sent < 1 && next_particle_dynamic && particle_scale_live(entry.part, entry.weak))
                    restore_scales[restoring++] = entry.part;
                scale_unlink(idx);
            }
        }
    }
    for (unsigned i = 0; i < restoring; ++i)
        next_particle_dynamic(reinterpret_cast<void*>(restore_scales[i]));
    for (MpcEntry& entry : mpcs) {
        if (!entry.used) continue;
        if (entry.sent < 1 && t::bound(t::fn::mpc_update_contents) && entry.count && entry.weak &&
            game::from_weak_value(entry.weak) == entry.instance &&
            game::read_or<uint64_t>(entry.instance + t::mpc_instance::resource) == entry.resource) {
            const MpcVecArray native{reinterpret_cast<uint64_t>(entry.b), int32_t(entry.count), int32_t(entry.count)};
            t::fn::mpc_update_contents(reinterpret_cast<void*>(entry.resource), entry.guid, &native, entry.owner_name, false);
        }
        entry.used = false, entry.seen = false, entry.sent = 1, entry.any_pair = false;
    }
    mpcs_active = 0;
    mpcs_step = 0;
    for (uint64_t& packed : families) __atomic_store_n(&packed, uint64_t(0), __ATOMIC_RELEASE);
}

EffectCounts effect_counts(bool clear) {
    EffectCounts out = counts;
    out.material_values = 0;
    for (unsigned w = 0; w < kMaterialValues / 64; ++w) {
        uint64_t m = material_used[w];
        while (m) m &= m - 1, ++out.material_values;
    }
    out.mpcs = mpcs_active;
    out.particle_scales = 0;
    {
        Held held(scales_lock);
        for (unsigned w = 0; w < kParticleScales / 64; ++w) {
            uint64_t bits = scale_used[w];
            while (bits) bits &= bits - 1, ++out.particle_scales;
        }
    }
    if (clear) counts = {};
    return out;
}

} // namespace tsuchi
