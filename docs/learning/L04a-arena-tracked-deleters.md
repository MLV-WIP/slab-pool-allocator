# The Arena may die while handles remain

![Arena tracked deleters — dispose then no-op](assets/L04a-arena-tracked-deleters.svg)

On **Arena**, the domain object may die first. Tracked deleters notice, and
they skip the last rite on purpose.

Pool’s rule is the opposite: allocation handles die first, then the Pool
([L04](L04-custom-deleters.md)). Arena is the phase type. `dispose` / `reset` /
`~Arena` may run while leftover `make_arena_unique<Type>` /
`make_arena_shared<Type>` results still exist. Callers must first quiesce
every Arena call that touches `engine_`: allocate, free (`deallocate` /
`try_deallocate`), factories, live-handle destruction, `trim()`, `stats()`,
`live_allocation_count()`, `isThreadSafe()`, and `lockPolicyName()`.
Concurrent leftover handle drop during phase end is undefined.
`make_arena_shared` payloads derived from `std::enable_shared_from_this`
must be destroyed while the Arena is still live.

## Two scopes

Keep these lifetimes separate:

- **Domain object scope** — the Arena itself: `Arena arena;`,
  `std::unique_ptr<Arena>`, `new Arena`.
- **Allocation scope** — things stored *in* that Arena:
  `make_arena_unique<Type>`, `make_arena_shared<Type>`, and Arena containers.

Stack/scope versus heap is about the **Arena object**. Death order is about
**allocations** versus that Arena object. Leftover allocation handles after
dispose are part of the Arena contract.

## Tracked deleters watch alive and epoch

`ArenaDeleter` is **stateful**: it holds an `ArenaLifetimeToken` (alive bit
and epoch). That pin cost sits on Arena — the product place where dispose
while allocation handles still exist is supported.

While the Arena is alive and the epoch matches, the deleter does the ordinary
last rite: `~T()`, then freemap free. After `dispose` / `~Arena`, the token
sees `!alive`. After `reset`, the epoch is stale. Either way the deleter
returns before **both** `~T()` and per-object reclaim. Storage was already
dropped in bulk (dispose) or retained for the next phase (reset).
`make_arena_shared` payloads derived from `std::enable_shared_from_this`
must be destroyed while the Arena is still live. Skip-`~T` leaves the
internal `weak_ptr` alive, so leftover handles of those types can leak the
heap control block.

```text
dispose / reset / ~Arena → slabs dropped or phase ended
later handle dies → ArenaDeleter
                  → alive and epoch match? → finalize ~T → reclaim slot
                                           → else no-op (skip both)
```

`reset` keeps the Arena object alive for a new phase. `dispose` is one-shot
dead. Do not confuse either with Pool: leftover Pool handles after `~Pool`
are misuse and undefined behavior.

## Skipped `~T()` is a sharp edge

Arena dispose is deferred reclamation for a whole domain. It is safe for byte
buffers and trivially destructible payloads. For types with meaningful
destructors, prefer orderly teardown while the Arena is still alive (destroy
smart pointers first) or accept that `~T()` will not run.

Do not rely on one disposed object observing another during skipped
finalization — there is no destruction order. Do not park durable resources
(file descriptors, locks, owning pointers to non-Arena memory) only inside
objects you might abandon on dispose.

Allocate after dispose throws (`std::logic_error` from `Arena::allocate`;
`bad_alloc` on ArenaAllocator / Arena PMR). Deallocate after dispose no-ops.
That is Arena’s contract. Pool’s dead-domain path throws on allocate. A
deallocate against a null `Pool*` aborts. Leftover deallocate after `~Pool`
uses a dangling `Pool*` and is undefined behavior, not a guaranteed abort.

## Takeaways

- Tracked deleters and dispose-with-outstanding-owners belong to **Arena**.
- `ArenaDeleter` holds `ArenaLifetimeToken`. Dead or epoch-stale → skip `~T`
  and free.
- Domain object scope is the Arena. Allocation scope is what lives in it.
- Prefer orderly teardown on Arena while it is alive when destructors matter.
- Quiesce every Arena call that touches `engine_` before phase end:
  allocate, free (`deallocate` / `try_deallocate`), factories, live-handle
  destruction, `trim()`, `stats()`, `live_allocation_count()`,
  `isThreadSafe()`, and `lockPolicyName()`. Drop leftover handles only
  after that quiescent phase end.
- Destroy `make_arena_shared` payloads derived from
  `std::enable_shared_from_this` while the Arena is still live.

## Classic references

Ordered most topic-specific → looser (focused items before denser chapters):

- **Patrice Roy**, *C++ Memory Management* — Ch. 11 deferred reclamation
  (finalize vs reclaim clocks; arena-style bulk reclaim); Ch. 10 arenas /
  chunked pools.
- **Scott Meyers**, *Effective Modern C++* Item 18 — `unique_ptr` custom
  deleters; Item 19 — deleters with `shared_ptr`.
- **Scott Meyers**, *Effective C++* Item 14 — resource-managing classes and
  copying / state (stateful deleters cost size on purpose).
- **Herb Sutter & Andrei Alexandrescu**, *C++ Coding Standards* Item 13 —
  resources owned by objects through to ownership end.
- **Bjarne Stroustrup**, *A Tour of C++* — Resource Management: destruction as
  the moment resources return.

## See also

- [CONCEPTS.md — Pool vs Arena use cases](../CONCEPTS.md#pool-vs-arena-use-cases)
- [CONCEPTS.md — Finalization vs reclamation](../CONCEPTS.md#finalization-vs-reclamation)
- [API.md — Arena dispose](../API.md#lifetime-models)
- Previous: [L04 — delete is just the default last rite](L04-custom-deleters.md)
- Next: [L04b — Almost no arena lets the handle outlive dispose](L04b-post-destroy-arena-owners.md)
