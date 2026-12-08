// Shared ownership (L03 companion) — use_count, not a second exclusive owner.
#include "spallocator/impl/helper.hpp"
#include "spallocator/spallocator.hpp"

using namespace spallocator;

struct Widget {
    explicit Widget(int v) : value(v) { println("Widget({}) ctor", value); }
    ~Widget() { println("Widget({}) dtor", value); }
    int value = 0;
};

int main() {
    Pool pool;
    {
        auto a = make_pool_shared<Widget>(pool, 3);
        println("after create: use_count={} live_allocs={}", a.use_count(),
                pool.live_allocation_count());
        {
            auto b = a;  // share, do not move-steal exclusively
            println("after copy: use_count={}", a.use_count());
        }
        println("after inner drop: use_count={}", a.use_count());
    }  // last shared_ptr → ~Widget → slot returned
    println("after all shared gone: live_allocs={}", pool.live_allocation_count());
    return 0;
}
