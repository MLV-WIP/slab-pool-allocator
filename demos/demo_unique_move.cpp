// Exclusive ownership moves (L02 companion) — unique means one owner, not “immobile.”
#include "spallocator/impl/helper.hpp"
#include "spallocator/spallocator.hpp"

using namespace spallocator;

struct Widget {
    explicit Widget(int v) : value(v) { println("Widget({}) ctor", value); }
    ~Widget() { println("Widget({}) dtor", value); }
    int value = 0;
};

static void take_ownership(unique_pool_ptr<Widget> w) {
    println("callee owns value={} (moved in)", w->value);
}  // ~Widget here

int main() {
    Pool pool;
    auto w = make_pool_unique<Widget>(pool, 7);
    println("before move: live_allocs={}", pool.live_allocation_count());
    take_ownership(std::move(w));  // ownership transfers; w empty
    println("after move: w empty={} live_allocs={}", !w, pool.live_allocation_count());
    return 0;
}
