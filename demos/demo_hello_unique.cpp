// Minimal Pool + make_pool_unique (Wave 1 / README hello).
#include "spallocator/impl/helper.hpp"
#include "spallocator/spallocator.hpp"

using namespace spallocator;

struct Widget {
    explicit Widget(int v) : value(v) { println("Widget({}) constructed", value); }
    ~Widget() { println("Widget({}) destroyed", value); }
    int value = 0;
};

int main() {
    PoolLifetimeToken observe;  // outlives the Pool so we can report dead after ~pool
    {
        Pool pool;
        observe = pool.lifetime_token();
        {
            auto w = make_pool_unique<Widget>(pool, 42);
            println("value={}", w->value);
        }  // ~Widget → slot returned
        println("inner scope exited; pool still alive={}", observe.alive());
    }  // ~pool
    println("pool destructed; token.alive()={}", observe.alive());
    return 0;
}
