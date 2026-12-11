// Exercise the actual loan table with a shared master and an out-of-order return.
#include <cassert>
#include <thread>
#include "../../framework/game/presenter_scene.cpp"

void check_pose_loans() {
    using namespace tsuchi;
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
