// Exercise the actual loan table with a shared master and an out-of-order return.
#include <cassert>
#include <atomic>
#include <thread>
#include "../../framework/game/presenter_scene.cpp"
#include "../../framework/game/rhi_optimizations.cpp"

// An unrelated layout can be the size of the reflection buffer and use every byte.
static void check_uniform_update() {
    using namespace tsuchi;
    namespace ub = game::table::nvn_uniform_buffer;
    namespace ly = game::table::rhi_uniform_buffer_layout;
    namespace nb = game::table::nvn_buffer;
    alignas(8) uint8_t buffer[256]{}, layout[256]{}, pending[256]{};
    static uint8_t old_bytes[0xAA90]{}, new_bytes[sizeof old_bytes]{};
    const auto put = [](uint8_t* dest, auto value) { memcpy(dest, &value, sizeof value); };
    put(buffer + ub::usage, uint32_t(2));
    put(buffer + ub::layout, reinterpret_cast<uint64_t>(layout));
    put(buffer + ub::pending_buffer, reinterpret_cast<uint64_t>(pending));
    put(layout + ly::constant_buffer_size, uint32_t(sizeof old_bytes));
    put(pending + nb::mapped_memory, reinterpret_cast<uint64_t>(old_bytes));
    unsigned updates = 0;
    next_update_ub = [](void* count, void*, const void*) { ++*static_cast<unsigned*>(count); };
    rhi_optimizations_enable(false);
    rhi_update_uniform_buffer(&updates, buffer, new_bytes);
    assert(updates == 1);
    updates = 0;
    rhi_optimizations_enable(true);
    rhi_update_uniform_buffer(&updates, buffer, new_bytes);
    assert(updates == 0);
    new_bytes[0x3FF0] = 1;
    rhi_update_uniform_buffer(&updates, buffer, new_bytes);
    assert(updates == 1);
    next_update_ub = nullptr;
    rhi_optimizations_enable(false);
}

void check_pose_loans() {
    check_uniform_update();
    using namespace tsuchi;
    MomentSlot slot{};
    std::atomic<unsigned> ready{0};
    auto read = [&] {
        ++ready;
        for (;;) {
            const PresentedMoment m = slot.load();
            assert(m.steps == m.frame * 3);
            if (m.frame == 20000) break;
        }
    };
    std::thread one(read), two(read);
    while (ready.load() < 2) std::this_thread::yield();
    for (uint64_t n = 1; n <= 20000; ++n) slot.store({true, n * 3, 0.5f, n, kAllParts});
    one.join();
    two.join();

    presenter::BonePose bone{};
    const auto native = reinterpret_cast<uint64_t>(&bone);
    PoseArray master{native, 1, 1}, other{native, 1, 1};
    const auto a = reinterpret_cast<uint64_t>(&master), b = reinterpret_cast<uint64_t>(&other);
    const ShownArray shown{native, 1, 1};
    advance_loans(20);
    assert(lend(a, shown));
    std::thread reader([&] {
        assert(own_data(a) == native && master.data != native);
        assert(lend(a, shown));
        give_back(a);
    });
    reader.join();
    advance_loans(21);
    assert(lend(b, shown));
    give_back(b);
    give_back(a);
    assert(master.data == native && other.data == native && retired_count == 2);
    for (unsigned i = 2; i < kRetired; ++i) {
        assert(lend(a, shown));
        give_back(a);
    }
    assert(!lend(a, shown) && master.data == native);
    advance_loans(0);
    advance_loans(1);
    assert(retired_count == kRetired);
    advance_loans(2);
    assert(!retired_count);
}
