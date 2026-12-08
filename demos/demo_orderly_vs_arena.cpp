// Orderly (pointers first) vs arena (~Pool first; unique_pool_ptr no-ops).
#include "spallocator/impl/helper.hpp"
#include "spallocator/spallocator.hpp"

using namespace spallocator;

struct Tip {
    explicit Tip(int t) : tag(t) { println("Tip({}) ctor", tag); }
    ~Tip() { println("Tip({}) dtor", tag); }
    int tag = 0;  // POD default; alignof >= 4 (Pool rejects weaker alignments)
};

int main() {
    println("=== orderly: destroy smart pointer, then pool ===");
    {
        Pool pool;
        auto a = make_pool_unique<Tip>(pool, 1);
        a.reset();  // ~Tip runs; slot returned
    }  // ~pool

    println("=== arena: destroy pool while unique_pool_ptr still live ===");
    {
        unique_pool_ptr<Tip> leak;
        {
            Pool pool;
            leak = make_pool_unique<Tip>(pool, 2);
        }  // ~pool first — Tip dtor skipped; deleter will no-op
        // Deleter still holds a PoolLifetimeToken; alive() is false after ~pool.
        // Do not dereference leak here — the Tip storage was reclaimed with ~pool.
        println("after ~pool: unique still held; token.alive()={}",
                leak.get_deleter().token.alive());
        leak.reset();  // no ~Tip; pool already dead
        println("after reset: unique empty");
    }
    return 0;
}
