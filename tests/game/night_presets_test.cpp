// Exercises the framework's code against a stand-in for the native sparse cache and story.
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <string>

#include "game.h"
#include "night_presets.h"
#include "objects.h"
#include "reflect.h"

namespace {
namespace t = tsuchi::game::table;
using tsuchi::game::Name;

alignas(16) uint8_t memory[16384]{};
uint64_t base = reinterpret_cast<uint64_t>(memory);
size_t used = 0x400;
uint64_t asset_table = 0, type = 0, authored = 0, area = 0;
int destroyed = 0, freed = 0, released = 0, failures = 0;
bool refuse_copy = false;
bool show_title = false, transitioning = false;
std::map<std::string, uint32_t> names;

#define EXPECT(expression) do { if (!(expression)) { std::printf("%d: %s\n", __LINE__, #expression); ++failures; } } while (0)

uint64_t make(size_t bytes) {
    const uint64_t address = base + used;
    used += (bytes + 15) & ~size_t(15);
    if (used > sizeof memory) std::abort();
    return address;
}

template<class T> T get(uint64_t address) { return tsuchi::game::read_or<T>(address); }
template<class T> void put(uint64_t address, T value) { EXPECT(tsuchi::game::write(address, value)); }

Name intern(const char* text) {
    return {names.emplace(text, uint32_t(names.size() + 100)).first->second, 0};
}

uint64_t pack(Name name) { return uint64_t(name.number) << 32 | name.index; }

uint64_t slots(uint64_t map) { return get<uint64_t>(map + t::row_list::slots); }
uint64_t bucket(uint64_t map) { return map + t::native_sparse_hash::inline_bucket; }

uint64_t make_map(uint64_t address, int32_t count, int32_t capacity, uint32_t stride) {
    const uint64_t data = make(uint64_t(capacity) * stride);
    put(address + t::row_list::slots, data);
    put(address + t::row_list::slot_count, count);
    put(address + t::native_sparse_hash::max_slots, capacity);
    put(address + t::row_list::bit_count, count);
    put(address + t::native_sparse_hash::max_bits, capacity);
    put(address + t::row_list::used_bits, (1u << count) - 1);
    put(address + t::row_list::free_count, int32_t(0));
    put(address + t::native_sparse_hash::bucket_count, int32_t(1));
    put(bucket(address), count - 1);
    return data;
}

void author_colors(uint64_t map, int32_t count) {
    const uint64_t data = make_map(map, count, count, t::night_preset_color::size);
    for (int32_t i = 0; i < count; ++i) {
        const uint64_t row = data + uint64_t(i) * t::night_preset_color::size;
        put(row, uint8_t(i));
        put(row + t::night_preset_color::leaves, i);
        put(row + t::night_preset_color::bucket, int32_t(0));
        put(row + t::night_preset_color::next, i - 1);
    }
}

void* find_authored(void* object, uint64_t name) {
    return reinterpret_cast<uint64_t>(object) == asset_table && name == pack(intern("Donor"))
           ? reinterpret_cast<void*>(authored) : nullptr;
}

void* find_stage_preset(void* manager, uint64_t level, int32_t stage) {
    const Name stock = intern("Area001_P"), custom = intern("Area005_P");
    if (stage >= 0 && level != pack(stock) && level != pack(custom)) return nullptr;
    Name key{uint32_t(level), uint32_t(level >> 32)};
    if (stage >= 0) {
        key = intern(level == pack(stock) ? "Area001" : "Area005");
        key.number = uint32_t(stage + 1);
    }
    const uint64_t map = reinterpret_cast<uint64_t>(manager) + t::night_preset_cache::rows_in_manager;
    int32_t slot = get<int32_t>(bucket(map));
    const int32_t count = get<int32_t>(map + t::row_list::slot_count);
    for (int32_t hops = 0; slot >= 0 && slot < count && hops < count; ++hops) {
        const uint64_t pair = slots(map) + uint64_t(slot) * t::night_preset_pair::size;
        if (get<uint64_t>(pair) == pack(key)) return reinterpret_cast<void*>(pair + t::night_preset_pair::row);
        slot = get<int32_t>(pair + t::night_preset_pair::next);
    }
    return nullptr;
}

int32_t reserve_slot(void* pointer) {
    const uint64_t map = reinterpret_cast<uint64_t>(pointer);
    int32_t count = get<int32_t>(map + t::row_list::slot_count);
    uint32_t bits = get<uint32_t>(map + t::row_list::used_bits);
    for (int32_t i = 0; i < count; ++i) {
        if (bits & 1u << i) continue;
        put(map + t::row_list::used_bits, bits | 1u << i);
        put(map + t::row_list::free_count, get<int32_t>(map + t::row_list::free_count) - 1);
        return i;
    }
    if (count == get<int32_t>(map + t::native_sparse_hash::max_slots)) {
        EXPECT(show_title && !transitioning);
        const uint64_t stride = t::night_preset_pair::size;
        const uint64_t grown = make(uint64_t(count + 2) * stride);
        memcpy(reinterpret_cast<void*>(grown), reinterpret_cast<const void*>(slots(map)), uint64_t(count) * stride);
        put(map + t::row_list::slots, grown);
        put(map + t::native_sparse_hash::max_slots, count + 2);
        put(map + t::native_sparse_hash::max_bits, count + 2);
    }
    put(map + t::row_list::used_bits, bits | 1u << count);
    put(map + t::row_list::slot_count, count + 1);
    put(map + t::row_list::bit_count, count + 1);
    return count;
}

void free_slot(void* pointer, int32_t slot) {
    const uint64_t map = reinterpret_cast<uint64_t>(pointer);
    put(map + t::row_list::used_bits, get<uint32_t>(map + t::row_list::used_bits) & ~(1u << slot));
    put(map + t::row_list::free_count, get<int32_t>(map + t::row_list::free_count) + 1);
    ++freed;
}

void construct(void*, void* row) { memset(row, 0, t::night_preset_row::size); }
void destroy(void*) { ++destroyed; }

bool copy_row(void*, void* dest, const void* source, int32_t count) {
    if (refuse_copy) return false;
    EXPECT(count == 1);
    const uint64_t dst = reinterpret_cast<uint64_t>(dest);
    memcpy(dest, source, t::night_preset_row::size);
    for (const uint32_t offset : {uint32_t(t::night_preset_row::first_player), uint32_t(t::night_preset_row::second_player)}) {
        const uint64_t from = slots(dst + offset);
        const uint64_t bytes = uint64_t(get<int32_t>(dst + offset + t::row_list::slot_count)) * t::night_preset_color::size;
        const uint64_t to = make(bytes);
        memcpy(reinterpret_cast<void*>(to), reinterpret_cast<const void*>(from), bytes);
        put(dst + offset + t::row_list::slots, to);
    }
    return true;
}

int unlocks = 0;
void set_night_area_unlocked(void*, const void* key, bool, bool) {
    ++unlocks;
    if (pack(*static_cast<const Name*>(key)) != pack(intern("Area005_P"))) return;
    put(area + t::night_area_info::unlocked, uint8_t(1));
    put(slots(area + t::night_area_info::stages) + t::night_stage_pair::unlocked, uint8_t(1));
}

void* find_story_area(void*, void* key) {
    return pack(*static_cast<Name*>(key)) == pack(intern("Area005_P")) ? reinterpret_cast<void*>(area) : nullptr;
}

}

namespace tsuchi {
void* allocate(size_t bytes) { return std::malloc(bytes); }
void release(void* address) { std::free(address); }
}

namespace tsuchi::game {
uint64_t main_base() { return base; }
bool readable(uint64_t address, uint64_t bytes) {
    return address >= base && bytes <= sizeof memory && address - base <= sizeof memory - bytes;
}
bool writable(uint64_t address, uint64_t bytes) { return readable(address, bytes); }
bool is_a(uint64_t object, ClassRef&) { return object && (object == asset_table || object == type); }
uint64_t from_handle(uint64_t handle) { return handle == asset_table ? handle : 0; }
TSUCHI_Result name_from_utf8(const char* text, Name& out) { out = intern(text); return TSUCHI_OK; }
bool name_text(Name name, char* out, size_t cap, size_t*) {
    for (const auto& [text, entry] : names) {
        if (entry != name.index || name.number || text.size() >= cap) continue;
        memcpy(out, text.c_str(), text.size() + 1);
        return true;
    }
    return false;
}
bool name_is(Name name, const char* text) { return pack(name) == pack(intern(text)); }
bool at_title() { return show_title; }
bool world_name(Name& out) { out = intern(show_title ? "Title_P" : "Area500_P"); return true; }
bool busy_with_saves_or_scenes() { return transitioning; }
void* engine_memory(uint64_t bytes) { return reinterpret_cast<void*>(make(size_t(bytes))); }
void release_engine_memory(void* block) { if (block) ++released; }
}

int main() {
    using namespace tsuchi;
    t::fn::night_preset_find = find_stage_preset;
    t::fn::night_preset_alloc_slot = reserve_slot;
    t::fn::night_preset_free_slot = free_slot;
    t::fn::night_preset_construct = construct;
    t::fn::night_preset_copy = copy_row;
    t::fn::night_preset_destroy = destroy;
    t::fn::find_table_row = find_authored;
    t::fn::story_find_area = find_story_area;
    EXPECT(night_presets_supported());

    const uint64_t instance = make(0x100), manager = make(0x100), story = make(0x100);
    put(base + t::data::game_instance, instance);
    put(instance + t::night_preset_cache::manager_in_instance, manager);
    put(instance + t::game_instance::story_save, story);
    void* story_pointer = reinterpret_cast<void*>(story);
    void* manager_pointer = reinterpret_cast<void*>(manager);
    const uint64_t cache = manager + t::night_preset_cache::rows_in_manager;
    const uint64_t stock = make_map(cache, 1, 3, t::night_preset_pair::size);
    Name stock_key = intern("Area001");
    stock_key.number = 1;
    put(stock, pack(stock_key));
    put(stock + t::night_preset_pair::next, int32_t(-1));
    put(stock + t::night_preset_pair::bucket, int32_t(0));
    const auto stock_level = intern("Area001_P"), level = intern("Area005_P");
    area = make(0x100);
    const uint64_t stage = make_map(area + t::night_area_info::stages, 1, 1, t::night_stage_pair::size);
    put(stage + t::night_stage_pair::next, int32_t(-1));
    asset_table = make(0x100);
    type = make(0x100);
    const uint64_t package = make(0x100);
    put(asset_table + t::data_table::row_struct, type);
    put(type + t::struct_type::bytes, int32_t(t::night_preset_row::size));
    put(type + t::object::name, intern("PresetPikminDataTable"));
    put(type + t::object::outer, package);
    put(package + t::object::name, intern("/Script/Carrot4"));
    authored = make(t::night_preset_row::size);
    put(authored + t::night_preset_row::points, int32_t(250));
    author_colors(authored + t::night_preset_row::first_player, 10);
    author_colors(authored + t::night_preset_row::second_player, 9);
    const TSUCHI_Object asset{asset_table};
    const int owner = 1, other = 2, restarted = 3;
    EXPECT(publish_night_preset(&owner, level, 0, asset, "Donor", 0) == TSUCHI_INVALID);
    author_colors(authored + t::night_preset_row::second_player, 10);
    EXPECT(publish_night_preset(&owner, stock_level, 0, asset, "Donor", 0) == TSUCHI_BUSY);
    const uint64_t stock_points = stock + t::night_preset_pair::row + t::night_preset_row::points;
    put(stock_points, int32_t(INT32_MAX));
    EXPECT(publish_night_preset(&owner, level, 0, asset, "Donor", 0) == TSUCHI_CAPACITY);
    put(stock_points, int32_t(250));
    EXPECT(!night_area_ready(story_pointer, level, 1));
    refuse_copy = true;
    EXPECT(publish_night_preset(&owner, level, 0, asset, "Donor", 0) == TSUCHI_NOT_READY);
    EXPECT(destroyed == 1 && freed == 1 && get<int32_t>(bucket(cache)) == 0);
    refuse_copy = false;
    EXPECT(publish_night_preset(&owner, level, 0, asset, "Donor", 0) == TSUCHI_OK);
    EXPECT(publish_night_preset(&owner, level, 0, asset, "Donor", 0) == TSUCHI_OK);
    EXPECT(publish_night_preset(&other, level, 0, asset, "Donor", 0) == TSUCHI_BUSY);
    const uint64_t published = reinterpret_cast<uint64_t>(find_stage_preset(manager_pointer, pack(level), 0));
    EXPECT(published && get<int32_t>(published + t::night_preset_row::points) == 250);
    EXPECT(slots(published + t::night_preset_row::first_player) != slots(authored + t::night_preset_row::first_player));
    EXPECT(slots(published + t::night_preset_row::second_player) != slots(authored + t::night_preset_row::second_player));
    EXPECT(!night_area_ready(story_pointer, level, 1));
    // An area never visited by day is opened with the game's setter, once its presets are all there.
    EXPECT(!night_area_open(story_pointer, level, 1) && unlocks == 0); // the setter is not known
    t::fn::story_set_night_area_unlocked = set_night_area_unlocked;
    EXPECT(!night_area_open(story_pointer, level, 2) && unlocks == 0); // a second preset is declared and not there
    EXPECT(night_area_open(story_pointer, level, 1) && unlocks == 1 && night_area_ready(story_pointer, level, 1));
    EXPECT(night_area_open(story_pointer, level, 1) && unlocks == 1); // open already: not set again
    put(area + t::night_area_info::unlocked, uint8_t(0));
    put(slots(area + t::night_area_info::stages) + t::night_stage_pair::unlocked, uint8_t(0));
    t::fn::story_set_night_area_unlocked = nullptr;
    put(area + t::night_area_info::unlocked, uint8_t(1));
    EXPECT(!night_area_ready(story_pointer, level, 1));
    put(slots(area + t::night_area_info::stages) + t::night_stage_pair::unlocked, uint8_t(1));
    EXPECT(night_area_ready(story_pointer, level, 1));
    remove_night_presets(&owner);
    put(authored + t::night_preset_row::points, int32_t(500));
    EXPECT(publish_night_preset(&restarted, level, 0, asset, "Donor", 0) == TSUCHI_BUSY);
    put(authored + t::night_preset_row::points, int32_t(250));
    EXPECT(publish_night_preset(&restarted, level, 0, asset, "Donor", 0) == TSUCHI_OK);
    EXPECT(reinterpret_cast<uint64_t>(find_stage_preset(manager_pointer, pack(level), 0)) == published);
    const auto floor = intern("CaveSPCustom_F00");
    EXPECT(publish_dandori_preset(&other, floor, asset, "Donor") == TSUCHI_INVALID);
    put(authored + t::night_preset_row::camp, int32_t(-1));
    put(authored + t::night_preset_row::points, int32_t(0));
    EXPECT(publish_dandori_preset(&other, floor, asset, "Donor") == TSUCHI_OK);
    EXPECT(find_stage_preset(manager_pointer, pack(floor), -1));
    const auto battle_floor = intern("CaveVSCustom_F00");
    EXPECT(publish_dandori_preset(&other, battle_floor, asset, "Donor") == TSUCHI_CAPACITY);
    EXPECT(slots(cache) == stock);
    show_title = transitioning = true;
    EXPECT(publish_dandori_preset(&other, battle_floor, asset, "Donor") == TSUCHI_CAPACITY);
    transitioning = false;
    EXPECT(publish_dandori_preset(&other, battle_floor, asset, "Donor") == TSUCHI_OK);
    const uint64_t grown = slots(cache);
    EXPECT(grown != stock);
    remove_night_presets(&restarted);
    EXPECT(find_stage_preset(manager_pointer, pack(level), 0));
    reap_night_presets();
    EXPECT(!find_stage_preset(manager_pointer, pack(level), 0) && destroyed == 2 && freed == 2);
    EXPECT(find_stage_preset(manager_pointer, pack(floor), -1));
    remove_night_presets(&other);
    reap_night_presets();
    EXPECT(!find_stage_preset(manager_pointer, pack(floor), -1) && destroyed == 4 && freed == 4);
    EXPECT(!find_stage_preset(manager_pointer, pack(battle_floor), -1));
    EXPECT(find_stage_preset(manager_pointer, pack(stock_level), 0) == reinterpret_cast<void*>(grown + t::night_preset_pair::row));

    // A build with no AllocateIndex of the cache's element size: the framework takes the slot as the engine's sparse
    // array does, the next one within the array's room, then a free one from the engine's free list.
    t::fn::night_preset_alloc_slot = nullptr;
    EXPECT(night_presets_supported());
    show_title = false;
    const uint64_t second = make(0x100);
    put(instance + t::night_preset_cache::manager_in_instance, second);
    const uint64_t cache_two = second + t::night_preset_cache::rows_in_manager;
    const uint64_t stock_two = make_map(cache_two, 1, 2, t::night_preset_pair::size);
    put(stock_two, pack(stock_key));
    put(stock_two + t::night_preset_pair::next, int32_t(-1));
    put(stock_two + t::night_preset_pair::bucket, int32_t(0));
    put(authored + t::night_preset_row::camp, int32_t(0));
    put(authored + t::night_preset_row::points, int32_t(250));
    EXPECT(publish_night_preset(&owner, level, 0, asset, "Donor", 0) == TSUCHI_OK);
    EXPECT(get<int32_t>(cache_two + t::row_list::slot_count) == 2 && get<int32_t>(cache_two + t::row_list::bit_count) == 2 &&
           (get<uint32_t>(cache_two + t::row_list::used_bits) & 2u) &&
           find_stage_preset(reinterpret_cast<void*>(second), pack(level), 0) == reinterpret_cast<void*>(stock_two + t::night_preset_pair::size + t::night_preset_pair::row));
    remove_night_presets(&owner);
    reap_night_presets();
    // The engine frees a slot onto its free list: the slot's first words are the link, previous then next.
    put(cache_two + t::native_sparse_hash::first_free, int32_t(1));
    put(stock_two + t::night_preset_pair::size, int32_t(-1)), put(stock_two + t::night_preset_pair::size + 4, int32_t(-1));
    put(bucket(cache_two), int32_t(0));
    EXPECT(publish_night_preset(&owner, level, 0, asset, "Donor", 0) == TSUCHI_OK);
    EXPECT(get<int32_t>(cache_two + t::row_list::slot_count) == 2 && get<int32_t>(cache_two + t::row_list::free_count) == 0 &&
           get<int32_t>(cache_two + t::native_sparse_hash::first_free) == -1 && (get<uint32_t>(cache_two + t::row_list::used_bits) & 2u));
    // Full, away from the title: the array is not moved.
    remove_night_presets(&owner);
    reap_night_presets();
    put(cache_two + t::native_sparse_hash::first_free, int32_t(-1)), put(cache_two + t::row_list::free_count, int32_t(0));
    put(cache_two + t::row_list::slot_count, int32_t(1)), put(cache_two + t::row_list::bit_count, int32_t(1));
    put(cache_two + t::row_list::used_bits, 1u), put(cache_two + t::native_sparse_hash::max_slots, int32_t(1));
    put(cache_two + t::native_sparse_hash::max_bits, int32_t(32));
    put(bucket(cache_two), int32_t(0));
    EXPECT(publish_night_preset(&owner, level, 0, asset, "Donor", 0) != TSUCHI_OK);
    EXPECT(slots(cache_two) == stock_two && get<int32_t>(cache_two + t::row_list::slot_count) == 1);
    // At the title, the array is grown, the stock row copied, and the old array given back.
    show_title = true;
    EXPECT(publish_night_preset(&owner, level, 0, asset, "Donor", 0) == TSUCHI_OK);
    const uint64_t moved = slots(cache_two);
    EXPECT(moved != stock_two && released == 1 && get<int32_t>(cache_two + t::native_sparse_hash::max_slots) == 2 &&
           get<uint64_t>(moved) == pack(stock_key) && get<int32_t>(cache_two + t::row_list::slot_count) == 2 &&
           find_stage_preset(reinterpret_cast<void*>(second), pack(level), 0) == reinterpret_cast<void*>(moved + t::night_preset_pair::size + t::night_preset_pair::row));
    remove_night_presets(&owner);
    return failures ? 1 : 0;
}
