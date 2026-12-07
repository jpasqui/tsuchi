// Lock-free O(1) hash-indexed per-thread slot table.
// Each slot is claimed once per live thread token (write-once), so a relaxed load
// matching the caller's own token is race-free on the hot path.
#pragma once
#include <stdint.h>

namespace tsuchi {

template <class T, unsigned N = 128>
struct ThreadSlots {
    static_assert((N & (N - 1)) == 0, "ThreadSlots capacity must be a power of two");

    struct Entry {
        uint64_t thread;
        T value;
    };

    Entry slots[N] = {};

    T* get(uint64_t token) {
        if (!token) return nullptr;
        const unsigned start = unsigned((token >> 9) ^ (token >> 16)) & (N - 1);
        Entry& first = slots[start];
        if (__atomic_load_n(&first.thread, __ATOMIC_RELAXED) == token) return &first.value;
        for (unsigned step = 0; step < N; ++step) {
            Entry& slot = slots[(start + step) & (N - 1)];
            uint64_t owner = __atomic_load_n(&slot.thread, __ATOMIC_ACQUIRE);
            if (owner == token) return &slot.value;
            if (!owner) {
                if (__atomic_compare_exchange_n(&slot.thread, &owner, token, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
                    return &slot.value;
                if (owner == token) return &slot.value;
            }
        }
        return nullptr;
    }
};

} // namespace tsuchi
