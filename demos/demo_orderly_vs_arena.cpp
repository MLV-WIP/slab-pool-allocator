// Production sketch: long-lived Pool (orderly RAII) vs Arena dispose/reset.
//
// Pick Pool when the domain outlives its clients (caches, services).
// Pick Arena when the job is quick teardown-and-dispose (request / solve /
// frame scratch). Both are first-class peers — not a teaching-only path.
#include "spallocator/impl/helper.hpp"
#include "spallocator/spallocator.hpp"

using namespace spallocator;

struct Node {
    explicit Node(int t) : tag(t) { println("Node({}) ctor", tag); }
    ~Node() { println("Node({}) dtor", tag); }
    int tag = 0; // POD; alignof >= 4
};

int main() {
    // --- Pool: long-lived namespace; owners die first -------------------
    println("=== Pool (orderly): destroy owners, then ~Pool ===");
    {
        Pool cache; // e.g. service-scoped size-class domain
        auto a = make_pool_unique<Node>(cache, 1);
        auto b = make_pool_shared<Node>(cache, 2);
        println("live={}", cache.live_allocation_count());
        a.reset(); // ~Node(1); slot returned
        b.reset(); // ~Node(2); slot returned
        println("after owners: live={}", cache.live_allocation_count());
    } // ~Pool — empty domain; no outstanding owners

    // --- Arena: phase/scratch; dispose while owners may still exist ----
    println("=== Arena (dispose): ~Arena / dispose with unique still held ===");
    {
        unique_arena_ptr<Node> leftover;
        {
            Arena scratch; // e.g. one request / solve / frame
            leftover = make_arena_unique<Node>(scratch, 3);
            auto mid = make_arena_unique<Node>(scratch, 4);
            mid.reset(); // orderly free while alive → ~Node(4)
            println("before dispose: live={} alive={}",
                    scratch.live_allocation_count(), scratch.is_alive());
            scratch.dispose(); // reclaim; leftover token sees !alive
            println("after dispose: alive={}", scratch.is_alive());
        }
        // Storage already reclaimed — do not dereference leftover.
        println("token.alive()={} (expected false)",
                leftover.get_deleter().token.alive());
        leftover.reset(); // ArenaDeleter no-op: skip ~Node(3) and free
        println("after reset: unique empty");
    }

    // --- Arena reset: multi-phase reuse with epoch ---------------------
    println("=== Arena (reset): bump epoch; prior tokens no-op ===");
    {
        Arena job;
        auto phase0 = make_arena_unique<Node>(job, 5);
        const auto epoch0 = phase0.get_deleter().token.epoch();
        phase0.reset(); // ~Node(5) while alive
        job.reset();    // retain warm Blocks; bump epoch
        auto phase1 = make_arena_unique<Node>(job, 6);
        println("epoch0={} epoch1={} (expect different)",
                epoch0, phase1.get_deleter().token.epoch());
        phase1.reset(); // ~Node(6)
        println("job live={}", job.live_allocation_count());
    }

    return 0;
}
