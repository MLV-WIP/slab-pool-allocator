// Minimal Pool + make_pool_unique (Wave 1 / README hello).
#include "spallocator/impl/helper.hpp"
#include "spallocator/spallocator.hpp"

using namespace spallocator;

struct Widget {
    explicit Widget(int v) : value(v) { println("Widget({}) constructed", value); }
    ~Widget() { println("Widget({}) destroyed", value); }
    int value;
};

int main() {
    Pool pool;
    {
        auto w = make_pool_unique<Widget>(pool, 42);
        println("value={}", w->value);
    }  // ~Widget → slot returned
    println("pool still alive; exiting");
    return 0;
}
