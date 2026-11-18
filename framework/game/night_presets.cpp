#include "night_presets.h"

#include "flow.h"
#include "game.h"
#include "list.h"
#include "objects.h"
#include "reflect.h"

namespace tsuchi {
namespace {
namespace t = game::table;

constexpr int32_t kNoSlot = -1;
constexpr uint32_t kColors = 10;
game::ClassRef table_class{"DataTable"};
game::ClassRef script_struct_class{"ScriptStruct"};

uint64_t packed(game::Name name) {
    return uint64_t(name.number) << 32 | name.index;
}

uint32_t name_hash(game::Name name) {
    const uint32_t block = name.index >> 16;
    const uint32_t entry = name.index & 0xffff;
    return ((name.index >> 4) & 0xfff) + name.number + block * 0x80001u + (entry | entry << 16);
}

bool preset_key(game::Name level, uint32_t index, game::Name& key) {
    char text[sizeof "Area000_P"];
    if (index >= kNightPresetLimit || !game::name_text(level, text, sizeof text) ||
        strlen(text) != sizeof text - 1 || text[7] != '_' || (text[8] != 'P' && text[8] != 'p'))
        return false;
    text[7] = '\0';
    if (game::name_from_utf8(text, key) != TSUCHI_OK || !key.index || key.number) return false;
    key.number = index + 1;
    return true;
}

uint64_t instance() { return game::global<uint64_t>(t::data::game_instance); }
uint64_t manager() {
    const uint64_t game_instance = instance();
    return game_instance ? game::read_or<uint64_t>(game_instance + t::night_preset_cache::manager_in_instance) : 0;
}

bool may_grow_cache() {
    game::Name world{};
    return game::at_title() && game::world_name(world) && game::name_is(world, "Title_P") &&
           !game::busy_with_saves_or_scenes();
}

struct SparseMap {
    uint64_t data = 0, bits = 0, buckets = 0;
    int32_t slots = 0, max_slots = 0, bit_capacity = 0, free = 0, bucket_count = 0;
    uint64_t stride = 0;

    bool read(uint64_t map, uint64_t bytes) {
        if (!map || !bytes || !game::readable(map, t::native_map::size)) return false;
        data = game::read_or<uint64_t>(map + t::row_list::slots);
        slots = game::read_or<int32_t>(map + t::row_list::slot_count);
        free = game::read_or<int32_t>(map + t::row_list::free_count);
        max_slots = game::read_or<int32_t>(map + t::native_sparse_hash::max_slots);
        const int32_t bit_count = game::read_or<int32_t>(map + t::row_list::bit_count);
        bit_capacity = game::read_or<int32_t>(map + t::native_sparse_hash::max_bits);
        bits = game::read_or<uint64_t>(map + t::row_list::used_bits_far);
        if (!bits) bits = map + t::row_list::used_bits;
        bucket_count = game::read_or<int32_t>(map + t::native_sparse_hash::bucket_count);
        buckets = game::read_or<uint64_t>(map + t::native_sparse_hash::heap_buckets);
        if (!buckets) buckets = map + t::native_sparse_hash::inline_bucket;
        stride = bytes;
        return slots > 0 && slots <= int32_t(t::constant::max_array_count) && slots <= max_slots &&
               free >= 0 && free <= slots && slots == bit_count && bit_count <= bit_capacity &&
               bucket_count > 0 && bucket_count <= int32_t(t::constant::max_array_count) &&
               !(bucket_count & (bucket_count - 1)) &&
               (bucket_count == 1 || buckets != map + t::native_sparse_hash::inline_bucket) &&
               game::readable(data, uint64_t(slots) * stride) &&
               game::readable(bits, uint64_t((slots + 31) / 32) * sizeof(uint32_t)) &&
               game::readable(buckets, uint64_t(bucket_count) * sizeof(int32_t));
    }

    uint64_t at(int32_t slot) const {
        if (slot < 0 || slot >= slots) return 0;
        const uint32_t word = game::read_or<uint32_t>(bits + uint64_t(slot / 32) * sizeof(uint32_t));
        return word & (1u << uint32_t(slot % 32)) ? data + uint64_t(slot) * stride : 0;
    }
};

struct Link {
    int32_t slot = kNoSlot;
    int32_t bucket = kNoSlot;
    uint64_t pair = 0, from = 0;
};

template<class Key>
bool find_link(const SparseMap& map, Key key, uint32_t hash, uint64_t next_offset, uint64_t bucket_offset, Link& out) {
    out.bucket = int32_t(hash & uint32_t(map.bucket_count - 1));
    out.from = map.buckets + uint64_t(out.bucket) * sizeof(int32_t);
    for (int32_t visited = 0; visited <= map.slots; ++visited) {
        if (!game::read(out.from, out.slot)) return false;
        if (out.slot == kNoSlot) return true;
        const uint64_t pair = map.at(out.slot);
        if (!pair || game::read_or<int32_t>(pair + bucket_offset, kNoSlot) != out.bucket) return false;
        if (game::read_or<Key>(pair) == key) {
            out.pair = pair;
            return true;
        }
        out.from = pair + next_offset;
    }
    return false;
}

bool cache_link(const SparseMap& map, game::Name key, Link& out) {
    return find_link(map, packed(key), name_hash(key), t::night_preset_pair::next, t::night_preset_pair::bucket, out);
}

bool read_colors(uint64_t address, int32_t (&leaves)[kColors][3]) {
    SparseMap colors;
    if (!colors.read(address, t::night_preset_color::size) || colors.slots - colors.free != int32_t(kColors)) return false;
    uint64_t total = 0;
    for (uint32_t color = 0; color < kColors; ++color) {
        Link found;
        if (!find_link(colors, uint8_t(color), color, t::night_preset_color::next, t::night_preset_color::bucket, found) ||
            !found.pair) return false;
        if (!game::read_bytes(found.pair + t::night_preset_color::leaves, leaves[color], sizeof leaves[color])) return false;
        for (int32_t count : leaves[color]) {
            if (count < 0) return false;
            total += uint32_t(count);
        }
    }
    return total <= INT32_MAX;
}

struct PresetValues {
    int32_t points = -1;
    int32_t first_player[kColors][3]{}, second_player[kColors][3]{};
};

bool read_preset(uint64_t row, int32_t camp, PresetValues& values) {
    return game::readable(row, t::night_preset_row::size) &&
           game::read_or<int32_t>(row + t::night_preset_row::camp, INT32_MIN) == camp &&
           game::read(row + t::night_preset_row::points, values.points) &&
           (camp < 0 ? values.points == 0 : values.points > 0) &&
           read_colors(row + t::night_preset_row::first_player, values.first_player) &&
           read_colors(row + t::night_preset_row::second_player, values.second_player);
}

bool same_values(const PresetValues& first, const PresetValues& second) {
    return first.points == second.points &&
           !memcmp(first.first_player, second.first_player, sizeof first.first_player) &&
           !memcmp(first.second_player, second.second_player, sizeof first.second_player);
}

// The quest judge sums points across all unlocked nights in a signed 32-bit counter.
bool fits_night_total(const SparseMap& cache, int32_t points) {
    if (!points) return true;
    int64_t total = points;
    for (int32_t slot = 0; slot < cache.slots; ++slot) {
        const uint64_t pair = cache.at(slot);
        if (!pair) continue;
        int32_t existing = 0;
        if (!game::read(pair + t::night_preset_pair::row + t::night_preset_row::points, existing)) return false;
        if (existing > 0) total += existing;
        if (total > INT32_MAX) return false;
    }
    return true;
}

uint64_t table_row(TSUCHI_Object handle, uint64_t name) {
    const uint64_t object = game::from_handle(handle.id);
    if (!object || !game::is_a(object, table_class)) return 0;
    const uint64_t type = game::read_or<uint64_t>(object + t::data_table::row_struct);
    if (!game::is_a(type, script_struct_class) ||
        !game::name_is(game::read_or<game::Name>(type + t::object::name), "PresetPikminDataTable") ||
        game::read_or<int32_t>(type + t::struct_type::bytes) != int32_t(t::night_preset_row::size)) return 0;
    const uint64_t package = game::read_or<uint64_t>(type + t::object::outer);
    if (!package || !game::name_is(game::read_or<game::Name>(package + t::object::name), "/Script/Carrot4")) return 0;
    return reinterpret_cast<uint64_t>(t::fn::find_table_row(reinterpret_cast<void*>(object), name));
}

struct Publication {
    const void* owner = nullptr;
    uint64_t map = 0, source = 0, source_name = 0;
    game::Name key{};
    int32_t slot = kNoSlot;
    uint64_t first_colors = 0, second_colors = 0;
};
List<Publication> publications;

uint64_t colors_data(uint64_t row, uint64_t offset) {
    return game::read_or<uint64_t>(row + offset + t::row_list::slots);
}

bool same_publication(const Publication& entry, const Link& link) {
    if (!link.pair || link.slot != entry.slot) return false;
    const uint64_t row = link.pair + t::night_preset_pair::row;
    return colors_data(row, t::night_preset_row::first_player) == entry.first_colors &&
           colors_data(row, t::night_preset_row::second_player) == entry.second_colors;
}

void clear_slot(uint64_t map, int32_t slot, uint64_t row) {
    t::fn::night_preset_destroy(reinterpret_cast<void*>(row));
    t::fn::night_preset_free_slot(reinterpret_cast<void*>(map), slot);
}

uint64_t story_area(void* story, game::Name level) {
    const uint64_t game_instance = instance();
    if (!story || !game_instance ||
        game::read_or<uint64_t>(game_instance + t::game_instance::story_save) != reinterpret_cast<uint64_t>(story))
        return 0;
    return reinterpret_cast<uint64_t>(t::fn::story_find_area(story, &level));
}

bool stage_records(uint64_t area, uint32_t count, bool unlocked) {
    SparseMap stages;
    if (!area || !count || count > kNightPresetLimit ||
        !stages.read(area + t::night_area_info::stages, t::night_stage_pair::size)) return false;
    for (uint32_t index = 0; index < count; ++index) {
        Link found;
        if (!find_link(stages, index, index, t::night_stage_pair::next, t::night_stage_pair::bucket, found) ||
            !found.pair || (unlocked && !game::read_or<uint8_t>(found.pair + t::night_stage_pair::unlocked)))
            return false;
    }
    return true;
}
}

bool night_presets_supported() {
    return t::bound(t::fn::night_preset_find) && t::bound(t::fn::night_preset_alloc_slot) &&
           t::bound(t::fn::night_preset_free_slot) && t::bound(t::fn::night_preset_construct) &&
           t::bound(t::fn::night_preset_copy) && t::bound(t::fn::night_preset_destroy) &&
           t::bound(t::fn::find_table_row) && t::bound(t::fn::story_find_area) &&
           t::bound(t::fn::story_set_night_area_unlocked);
}

namespace {
TSUCHI_Result publish(const void* owner, game::Name key, game::Name level, int32_t index,
                      TSUCHI_Object table, const char* source, int32_t camp) {
    if (!night_presets_supported()) return TSUCHI_UNSUPPORTED;
    game::Name source_name{};
    if (!owner || !source || !key.index ||
        game::name_from_utf8(source, source_name) != TSUCHI_OK) return TSUCHI_INVALID;
    const uint64_t preset_manager = manager();
    if (!preset_manager) return TSUCHI_NOT_READY;
    const uint64_t map = preset_manager + t::night_preset_cache::rows_in_manager;
    SparseMap cache;
    Link link;
    if (!cache.read(map, t::night_preset_pair::size) || !cache_link(cache, key, link)) return TSUCHI_NOT_READY;
    Publication* empty = nullptr;
    for (uint32_t i = 0; i < publications.count; ++i) {
        Publication& entry = publications[i];
        if (!entry.map || entry.map != map) {
            if (!empty) empty = &entry;
            continue;
        }
        if (packed(entry.key) != packed(key)) continue;
        PresetValues published_values;
        if ((entry.owner && entry.owner != owner) || entry.source != table.id ||
            entry.source_name != packed(source_name) || !same_publication(entry, link) ||
            !read_preset(link.pair + t::night_preset_pair::row, camp, published_values)) return TSUCHI_BUSY;
        if (entry.owner) return TSUCHI_OK;
        PresetValues source_values;
        if (!read_preset(table_row(table, packed(source_name)), camp, source_values) ||
            !same_values(published_values, source_values)) return TSUCHI_BUSY;
        entry.owner = owner;
        return TSUCHI_OK;
    }
    if (link.pair || (index >= 0 && t::fn::night_preset_find(reinterpret_cast<void*>(preset_manager), packed(level), index)))
        return TSUCHI_BUSY;
    // Native gameplay readers take addresses into the sparse array. Only the idle title can move it.
    if (!cache.free && (cache.slots >= cache.max_slots || cache.slots >= cache.bit_capacity) && !may_grow_cache())
        return TSUCHI_CAPACITY;

    const uint64_t authored = table_row(table, packed(source_name));
    if (!authored) return TSUCHI_NOT_FOUND;
    PresetValues source_values;
    if (!read_preset(authored, camp, source_values)) return TSUCHI_INVALID;
    if (!fits_night_total(cache, source_values.points)) return TSUCHI_CAPACITY;
    if (!game::writable(map, t::native_map::size)) return TSUCHI_NOT_READY;
    // Insert at the bucket head. Its storage is independent of sparse slot growth.
    const uint64_t bucket = cache.buckets + uint64_t(link.bucket) * sizeof(int32_t);
    int32_t head = kNoSlot;
    if (!game::writable(bucket, sizeof head) || !game::read(bucket, head)) return TSUCHI_NOT_READY;
    if (!empty && !(empty = publications.add(Publication{}))) return TSUCHI_NO_MEMORY;

    const int32_t slot = t::fn::night_preset_alloc_slot(reinterpret_cast<void*>(map));
    const uint64_t data = game::read_or<uint64_t>(map + t::row_list::slots);
    if (slot < 0 || slot >= game::read_or<int32_t>(map + t::row_list::slot_count) || !data) return TSUCHI_NOT_READY;
    const uint64_t pair = data + uint64_t(slot) * t::night_preset_pair::size;
    const uint64_t row = pair + t::night_preset_pair::row;
    if (!game::writable(pair, t::night_preset_pair::size)) {
        t::fn::night_preset_free_slot(reinterpret_cast<void*>(map), slot);
        return TSUCHI_NOT_READY;
    }
    t::fn::night_preset_construct(nullptr, reinterpret_cast<void*>(row));
    PresetValues copied_values;
    if (!t::fn::night_preset_copy(nullptr, reinterpret_cast<void*>(row), reinterpret_cast<const void*>(authored), 1) ||
        !read_preset(row, camp, copied_values) || !same_values(source_values, copied_values) ||
        !game::write(pair, packed(key)) ||
        !game::write(pair + t::night_preset_pair::next, head) ||
        !game::write(pair + t::night_preset_pair::bucket, link.bucket) || !game::write(bucket, slot)) {
        clear_slot(map, slot, row);
        return TSUCHI_NOT_READY;
    }
    Link published;
    if (!cache.read(map, t::night_preset_pair::size) || !cache_link(cache, key, published) || published.pair != pair ||
        (index >= 0 && t::fn::night_preset_find(reinterpret_cast<void*>(preset_manager), packed(level), index) != reinterpret_cast<void*>(row))) {
        game::write(bucket, head);
        clear_slot(map, slot, row);
        return TSUCHI_NOT_READY;
    }
    *empty = {owner, map, table.id, packed(source_name), key, slot,
              colors_data(row, t::night_preset_row::first_player), colors_data(row, t::night_preset_row::second_player)};
    return TSUCHI_OK;
}
}

TSUCHI_Result publish_night_preset(const void* owner, game::Name level, uint32_t index,
                                  TSUCHI_Object table, const char* source, uint32_t camp) {
    if (!night_presets_supported()) return TSUCHI_UNSUPPORTED;
    game::Name key{};
    if (camp >= 20 || !preset_key(level, index, key)) return TSUCHI_INVALID;
    return publish(owner, key, level, int32_t(index), table, source, int32_t(camp));
}

TSUCHI_Result publish_dandori_preset(const void* owner, game::Name floor, TSUCHI_Object table, const char* source) {
    return publish(owner, floor, floor, -1, table, source, -1);
}

bool night_area_ready(void* story, game::Name level, uint32_t stage_count) {
    if (!night_presets_supported()) return false;
    const uint64_t area = story_area(story, level);
    return area && game::read_or<uint8_t>(area + t::night_area_info::unlocked) &&
           stage_records(area, stage_count, true);
}

bool night_area_unlock(void* story, game::Name level, uint32_t stage_count) {
    if (!night_presets_supported()) return false;
    const uint64_t preset_manager = manager();
    if (!preset_manager || !stage_records(story_area(story, level), stage_count, false)) return false;
    for (uint32_t index = 0; index < kNightPresetLimit; ++index) {
        const bool present = t::fn::night_preset_find(reinterpret_cast<void*>(preset_manager), packed(level), int32_t(index)) != nullptr;
        if (present != (index < stage_count)) return false;
    }
    if (night_area_ready(story, level, stage_count)) return true;
    t::fn::story_set_night_area_unlocked(story, &level, true, true);
    return night_area_ready(story, level, stage_count);
}

void remove_night_presets(const void* owner) {
    if (!owner) return;
    for (uint32_t i = 0; i < publications.count; ++i)
        if (publications[i].owner == owner) publications[i].owner = nullptr;
}

void reap_night_presets() {
    if (!night_presets_supported()) return;
    const uint64_t preset_manager = manager();
    if (!preset_manager) return;
    const uint64_t map = preset_manager + t::night_preset_cache::rows_in_manager;
    for (uint32_t i = publications.count; i-- > 0;) {
        Publication& entry = publications[i];
        if (!entry.map || entry.owner) continue;
        if (entry.map == map) {
            SparseMap cache;
            Link link;
            if (!cache.read(map, t::night_preset_pair::size) || !cache_link(cache, entry.key, link)) continue;
            if (same_publication(entry, link)) {
                int32_t next = kNoSlot;
                if (!game::writable(map, t::native_map::size) ||
                    !game::writable(link.pair, t::night_preset_pair::size) ||
                    !game::read(link.pair + t::night_preset_pair::next, next) ||
                    (next != kNoSlot && !cache.at(next)) || !game::write(link.from, next)) continue;
                clear_slot(map, link.slot, link.pair + t::night_preset_pair::row);
            }
        }
        publications.remove(&entry);
    }
}

} // namespace tsuchi
