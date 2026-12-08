// PoolLifetimeToken (deleter pin) vs PoolHandle::create() (heap domain).
#include "spallocator/impl/helper.hpp"
#include "spallocator/spallocator.hpp"

using namespace spallocator;

int main() {
    println("=== stack Pool + lifetime_token (block_refs) ===");
    {
        Pool pool;
        PoolLifetimeToken token = pool.lifetime_token();
        auto p = make_pool_unique<int>(token, 7);
        println("stack domain value={} alive={}", *p, token.alive());
    }  // ~unique then ~pool

    println("=== PoolHandle::create() heap domain ===");
    {
        PoolHandle h = PoolHandle::create();
        auto p = make_pool_unique<int>(h, 99);
        println("heap domain value={} pool={}", *p, static_cast<void*>(h.get()));
        p.reset();  // last live alloc gone
    }  // last handle drop → heap Pool retires when idle
    println("done");
    return 0;
}
