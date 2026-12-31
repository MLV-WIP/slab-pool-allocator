// PoolLifetimeToken (observer / factory argument) vs PoolHandle::create() (heap domain).
#include "spallocator/impl/helper.hpp"
#include "spallocator/spallocator.hpp"

using namespace spallocator;

int main() {
    println("=== stack Pool + lifetime_token (block_refs) ===");
    {
        PoolLifetimeToken token;
        {
            Pool pool;
            token = pool.lifetime_token();
            auto p = make_pool_unique<int>(token, 7);
            println("stack domain value={} token.alive={} live_allocs={}",
                    *p, token.alive(), pool.live_allocation_count());
        }  // ~unique then ~pool
        println("after ~pool: token.alive()={}", token.alive());
    }

    println("=== PoolHandle::create() heap domain ===");
    {
        PoolLifetimeToken observe;
        {
            PoolHandle h = PoolHandle::create();
            observe = h.lifetime_token();
            auto p = make_pool_unique<int>(h, 99);
            println("heap domain value={} handle_live={} token.alive={} live_allocs={}",
                    *p, static_cast<bool>(h), observe.alive(),
                    h.get()->live_allocation_count());
            p.reset();  // last live alloc gone; empty heap pool stays while handle held
            println("after reset: handle_live={} token.alive={} live_allocs={}",
                    static_cast<bool>(h), observe.alive(),
                    h.get() ? h.get()->live_allocation_count() : 0);
        }  // last handle drop → heap Pool retires when idle
        println("after handle drop: observe.alive()={}", observe.alive());
    }
    println("done");
    return 0;
}
