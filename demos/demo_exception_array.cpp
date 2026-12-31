// Strong guarantee on array factory (L05 companion) — throw mid-construct rolls back.
#include <stdexcept>

#include "spallocator/impl/helper.hpp"
#include "spallocator/spallocator.hpp"

using namespace spallocator;

// alignas(8) is optional here: factories raise alignof < 4 to kMinAlignment.
struct alignas(8) ThrowOnNth {
    inline static int throw_at = -1;
    inline static int constructed = 0;

    ThrowOnNth() {
        if (constructed == throw_at) {
            throw std::runtime_error("ThrowOnNth");
        }
        ++constructed;
        println("ThrowOnNth ctor #{}", constructed);
    }

    ~ThrowOnNth() { println("ThrowOnNth dtor"); }
};

int main() {
    Pool pool;
    ThrowOnNth::throw_at = 2;  // fail while constructing the 3rd element (0-based)
    ThrowOnNth::constructed = 0;
    try {
        (void)make_pool_unique<ThrowOnNth[]>(pool, 4);
        println("unexpected success");
    } catch (std::runtime_error const& ex) {
        println("caught: {}", ex.what());
    }
    println("after failed array: live_allocs={} (expect 0)", pool.live_allocation_count());

    ThrowOnNth::throw_at = -1;
    ThrowOnNth::constructed = 0;
    auto ok = make_pool_unique<ThrowOnNth[]>(pool, 2);
    println("ok array live_allocs={}", pool.live_allocation_count());
    ok.reset();
    println("after reset live_allocs={}", pool.live_allocation_count());
    return 0;
}
