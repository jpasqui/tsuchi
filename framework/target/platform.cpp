#include "platform.h"

#include "select_build.h"
#include "game.h"

namespace tsuchi::target {
namespace {

// What the system reports about the region an address is in.
struct MemoryInfo {
    uint64_t base, size;
    uint32_t state, attribute, permission, ipc_count, device_count, padding;
};
static_assert(sizeof(MemoryInfo) == 40, "the system's memory query result");
enum : uint32_t { kRead = 1, kWrite = 2, kExecute = 4 };

uint64_t query(MemoryInfo* info, uint64_t address) {
    register uint64_t result asm("x0") = reinterpret_cast<uint64_t>(info);
    register uint64_t at asm("x2") = address;
    asm volatile("svc #6" : "+r"(result), "+r"(at) : : "x1", "x3", "x4", "x5", "x6", "x7", "x8", "x9", "x10", "x11", "x12", "x13", "x14", "x15", "x16", "x17", "cc", "memory");
    return result;
}

uint64_t game_base = 0;

// Readable and plain-writable regions the system has reported this frame,
// cached per thread so worker hooks (such as the presenter's scene and pose
// updates) avoid repeating svcQueryMemory on every field access. Every
// thread's slot is invalidated automatically when new_frame() advances the
// frame epoch.
struct Region {
    uint64_t start, end;
    uint32_t permission;
};
constexpr unsigned kCacheRegions = 32;
struct ThreadCache {
    uint64_t thread;
    uint64_t epoch;
    unsigned count;
    unsigned last;
    unsigned next;
    Region known[kCacheRegions];
};
constexpr unsigned kCacheThreads = 128; // power of two; Switch 2 runs 64+ threads
ThreadCache caches[kCacheThreads] = {};
uint64_t frame_epoch = 1;

ThreadCache* cache_of_thread() {
    const uint64_t me = current_thread();
    const unsigned start = unsigned((me >> 9) ^ (me >> 16)) & (kCacheThreads - 1);
    ThreadCache& first = caches[start];
    // Slots are write-once per thread, so a relaxed match on our own token is race-free.
    if (__atomic_load_n(&first.thread, __ATOMIC_RELAXED) == me) return &first;
    for (unsigned step = 0; step < kCacheThreads; ++step) {
        ThreadCache& slot = caches[(start + step) & (kCacheThreads - 1)];
        uint64_t owner = __atomic_load_n(&slot.thread, __ATOMIC_ACQUIRE);
        if (owner == me) return &slot;
        if (!owner) {
            if (__atomic_compare_exchange_n(&slot.thread, &owner, me, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
                return &slot;
            if (owner == me) return &slot;
        }
    }
    return nullptr;
}

bool region_matches(const Region& region, uint64_t address, uint64_t end, uint32_t need) {
    if (address < region.start || end > region.end) return false;
    if ((region.permission & need) != need) return false;
    // Cached write permission applies only to plain data/heap pages (RW without X),
    // never to executable segments whose permissions change during code patching.
    return !(need & kWrite) || region.permission == (kRead | kWrite);
}

bool mapped(uint64_t address, uint64_t bytes, uint32_t need, bool reuse) {
    if (!address || bytes > ~uint64_t(0) - address) return false;
    const uint64_t end = address + bytes;
    ThreadCache* cache = reuse ? cache_of_thread() : nullptr;
    if (cache) {
        const uint64_t now = __atomic_load_n(&frame_epoch, __ATOMIC_RELAXED);
        if (cache->epoch != now) {
            cache->count = 0;
            cache->last = 0;
            cache->next = 0;
            cache->epoch = now;
        }
        const unsigned count = cache->count;
        if (count) {
            if (region_matches(cache->known[cache->last], address, end, need)) return true;
            for (unsigned i = 0; i < count; ++i) {
                if (region_matches(cache->known[i], address, end, need)) {
                    cache->last = i;
                    return true;
                }
            }
        }
    }
    while (address < end) {
        MemoryInfo info{};
        if (query(&info, address) || (info.permission & need) != need) return false;
        if (info.base > address || info.size > ~uint64_t(0) - info.base) return false;
        const uint64_t next = info.base + info.size;
        if (next <= address) return false;
        if (cache) {
            const unsigned slot = cache->next++ & (kCacheRegions - 1);
            cache->known[slot] = {info.base, next, info.permission};
            if (cache->count < kCacheRegions) ++cache->count;
            cache->last = slot;
        }
        address = next;
    }
    return true;
}

uint64_t hash_16_bytes(uint64_t address) {
    uint64_t hash = 0xCBF29CE484222325ull;
    for (unsigned i = 0; i < 16; ++i) hash = (hash ^ *reinterpret_cast<const unsigned char*>(address + i)) * 0x100000001B3ull;
    return hash;
}

} // namespace

bool find_game(uint64_t own_base) {
    namespace t = game::table;
    uint64_t address = 0;
    for (unsigned region = 0; region < 4096; ++region) {
        MemoryInfo info{};
        if (query(&info, address) || !info.size) break;
        const uint64_t end = info.base + info.size;
        if (end <= address) break;
        if (info.permission == (kRead | kExecute) && info.base != own_base) {
            const int build = t::find_build(info.size, [&](uint64_t offset) { return hash_16_bytes(info.base + offset); });
            if (build >= 0) {
                select_build(unsigned(build));
                game_base = info.base;
                return true;
            }
        }
        address = end;
    }
    return false;
}

bool query_region(uint64_t address, uint64_t& base, uint64_t& size, uint32_t& permission) {
    MemoryInfo info{};
    if (query(&info, address)) return false;
    base = info.base, size = info.size, permission = info.permission;
    return true;
}

uint64_t current_thread() {
    uint64_t own;
    asm volatile("mrs %0, tpidrro_el0" : "=r"(own));
    return own;
}

void new_frame() {
    __atomic_fetch_add(&frame_epoch, 1, __ATOMIC_RELEASE);
}

bool executable(uint64_t address) { return mapped(address, 4, kRead | kExecute, false); }

void debug_output(const char* text, uint64_t length) {
    register uint64_t at asm("x0") = reinterpret_cast<uint64_t>(text);
    register uint64_t size asm("x1") = length;
    asm volatile("svc #0x27" : "+r"(at), "+r"(size) : : "x2", "x3", "x4", "x5", "x6", "x7", "x8", "x9", "x10", "x11", "x12", "x13", "x14", "x15", "x16", "x17", "cc", "memory");
}

bool process_regions(uint64_t heap_alias_aslr[3]) {
    // GetInfo of this process: 4 is where the heap region starts, 2 the alias region, 12 the ASLR region.
    const uint32_t kinds[3] = {4, 2, 12};
    for (unsigned i = 0; i < 3; ++i) {
        register uint64_t result asm("x0") = 0;
        register uint64_t value asm("x1") = kinds[i];
        register uint64_t handle asm("x2") = 0xffff8001u; // this process
        register uint64_t sub asm("x3") = 0;
        asm volatile("svc #0x29" : "+r"(result), "+r"(value), "+r"(handle), "+r"(sub) : : "x4", "x5", "x6", "x7", "x8", "x9", "x10", "x11", "x12", "x13", "x14", "x15", "x16", "x17", "cc", "memory");
        if (result) return false;
        heap_alias_aslr[i] = value;
    }
    return true;
}

} // namespace tsuchi::target

namespace tsuchi::game {

uint64_t main_base() { return target::game_base; }
bool executable(uint64_t address) { return target::executable(address); }
bool readable(uint64_t address, uint64_t bytes) { return target::mapped(address, bytes, target::kRead, true); }
// Plain RW data/heap pages are cached per frame; executable pages always ask the system.
bool writable(uint64_t address, uint64_t bytes) { return target::mapped(address, bytes, target::kRead | target::kWrite, true); }

} // namespace tsuchi::game
