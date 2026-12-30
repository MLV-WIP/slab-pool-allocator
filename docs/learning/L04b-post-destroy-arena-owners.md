# Almost no arena lets the handle outlive dispose

![Post-destroy Arena owners — handle may remain; object use is invalid](assets/L04b-post-destroy-arena-owners.svg)

[L04a](L04a-arena-tracked-deleters.md) already covers how Arena does this:
leftover `make_arena_unique<Type>` / `make_arena_shared<Type>` results may
still exist after `dispose` / `reset` / `~Arena`, and `ArenaDeleter` then
skips `~T()` and free. `make_arena_shared` payloads derived from
`std::enable_shared_from_this` must be destroyed while the Arena is still
live. This note is about a different claim: **that contract is uncommon**,
and “outlive” has a narrow meaning.

## Two claims that sound alike

Keep these apart:

| Claim | What it means | True on Arena after dispose? |
|-------|----------------|------------------------------|
| **Handle destruction** | The smart pointer may still exist after a quiescent phase end, then drop later. Its deleter must not touch reclaimed storage. | Yes, after callers quiesce every Arena call that touches `engine_`: allocate, free (`deallocate` / `try_deallocate`), factories, live-handle destruction, `trim()`, `stats()`, `live_allocation_count()`, `isThreadSafe()`, and `lockPolicyName()`, except `enable_shared_from_this` payloads, which must die while the Arena is live. Concurrent leftover drop during phase end is undefined. |
| **Object use** | You may still read or write `*p`, call methods, or rely on `~T()`. | No. After dispose the object storage is gone. Using the object is still invalid. |

“The handle may outlive dispose” means the first row. It does not mean the
second.

## The yes-test

A domain “yes” on this question is stricter than “deallocate is a no-op while
the domain is still alive,” and stricter than “do not `delete`, because the
arena owns the object.”

The test is:

1. Typed owners may still exist **after** the domain is gone (`dispose`,
   `reset`, or destructor).
2. Running those deleters later must not run `~T()` on reclaimed storage and
   must not free into that storage (no use-after-free, no double-free).
3. Prefer a **live check** at deleter time over a construction-time flag alone.

Folly `allocate_unique` fails this test even though arena deallocate is a
no-op: `~T()` still runs. A hand-rolled no-op deleter that only skips
`delete` fails it too if the bytes are already gone.

## Arena meets the test; Pool does not

**Arena** is the spallocator type that meets the yes-test. `ArenaDeleter` holds an
`ArenaLifetimeToken` and asks it at destruction time. Dead or epoch-stale
means skip both `~T()` and free. That is a live check, not a flag frozen
when the pointer was built. Mechanics live in
[L04a](L04a-arena-tracked-deleters.md).

`make_arena_shared` keeps its `shared_ptr` control block on the ordinary
heap. The ledger that lets leftover shared owners drop after slab reclaim
therefore outlives the Arena’s slabs. Putting that control block inside the
Arena would break post-dispose `shared_ptr` cleanup. Payloads derived from
`std::enable_shared_from_this` must still be destroyed while the Arena is
live: skip-`~T` leaves the internal `weak_ptr` alive, so leftover handles of
those types can leak that heap control block.

**Pool** is **N**. Destroy `make_pool_unique<Type>` / `make_pool_shared<Type>`
results (and any `weak_ptr` that still holds a shared block) before `~Pool`.
Leftover Pool owners after the Pool object is gone are misuse and undefined
behavior, not a rescue path ([L04](L04-custom-deleters.md)).

## Landscape

Almost no mainstream arena, region, or pool documents the yes-test as a
first-class product feature. Side-by-side detail is in
[allocator-comparison-matrix.md §2.3](../allocator-comparison-matrix.md#smart-pointers-outlive-domain-dispose).

| System | Outlive dispose safely? | Why |
|--------|:-----------------------:|-----|
| C++ PMR monotonic / pool resources | **N** | The resource must outlive every container and deallocate |
| Folly `Arena` + `allocate_unique` | **N** | Free may no-op; `~T()` still runs |
| LLVM bump / Zig `ArenaAllocator` / Rust bumpalo | **N** | Domain or lifetime rules keep owners from outliving reset/destroy |
| jemalloc / mimalloc heap destroy | **N** | Bulk discard; outstanding pointers are invalid afterward |
| protobuf `Arena::UniquePtr` | **P** cousin | Construction-time arena flag; the arena owns messages. Objects must not be *used* after arena death. Not a live token |
| spallocator **Arena** | **Y** (after a quiescent phase end) | Live token + epoch; skip `~T()` and free when the domain is already gone |
| spallocator **Pool** | **N** | Owners first, then `~Pool` |

## Sharp edge

A rescued handle is not a rescued object. After Arena dispose, `~T()` will
not run for abandoned payloads, so prefer orderly teardown while the Arena
is still alive when destructors matter. Do not dereference leftover handles,
and do not park file descriptors, locks, or owning pointers to non-Arena
memory only inside objects you might abandon. Byte buffers and trivially
destructible payloads are the usual dispose case.

To track whether an object is still alive without taking ownership, use
`mlvlib::LifetimeObserver`: derive from it, hand out `getObserver()`, and
check `isAlive()` before touching the object. That helper lives in mlvlib,
not in Pool or Arena. Its liveness bit flips in `~LifetimeObserver`, so it
needs a destructor that actually runs. Arena dispose skips `~T()`, so
`LifetimeObserver` is not a substitute for orderly teardown of Arena
payloads. Teaching section:
[CONCEPTS.md — Observing lifetime without owning](../CONCEPTS.md#observing-lifetime-without-owning).

## Takeaways

- Handle destruction after a quiescent dispose is rescued. Concurrent
  leftover drop during phase end is undefined. Using the object after dispose is invalid.
- `enable_shared_from_this` payloads must die while the Arena is live.
  Leftover handles of those types can leak the heap control block.
- The yes-test is leftover typed owners after the domain is gone, plus a
  deleter that must not touch reclaimed storage.
- That **Y** belongs to **Arena**. Pool remains owners-first.
- protobuf `Arena::UniquePtr` is a partial cousin, not the same live-checked
  contract.
- Landscape table: [matrix §2.3](../allocator-comparison-matrix.md#smart-pointers-outlive-domain-dispose). How Arena does it: [L04a](L04a-arena-tracked-deleters.md).

## Classic references

Ordered most topic-specific → looser (focused items before denser chapters):

- **Patrice Roy**, *C++ Memory Management* — Ch. 10 arenas / chunked pools;
  Ch. 11 deferred reclamation (bulk reclaim versus per-object last rite).
- **Scott Meyers**, *Effective Modern C++* Item 18 — `unique_ptr` custom
  deleters; Item 19 — `shared_ptr` deleters.
- **Herb Sutter & Andrei Alexandrescu**, *C++ Coding Standards* Item 13 —
  resources owned by objects through to ownership end.
- **Bjarne Stroustrup**, *A Tour of C++* — Resource Management: destruction as
  the moment resources return.
- Google Protocol Buffers, *C++ Arena Allocation Guide* — arena-owned messages
  and `Arena::UniquePtr` as the partial cousin in the table above.

## See also

- [L04a — The Arena may die while handles remain](L04a-arena-tracked-deleters.md)
- [allocator-comparison-matrix.md — Smart pointers outlive domain dispose](../allocator-comparison-matrix.md#smart-pointers-outlive-domain-dispose)
- [CONCEPTS.md — Finalization vs reclamation](../CONCEPTS.md#finalization-vs-reclamation)
- [API.md — Lifetime models](../API.md#lifetime-models)
- [CONCEPTS.md — Observing lifetime without owning](../CONCEPTS.md#observing-lifetime-without-owning)
- Previous: [L04a — The Arena may die while handles remain](L04a-arena-tracked-deleters.md)
- Next: [L05 — What must already be gone?](L05-exception-safety.md)
