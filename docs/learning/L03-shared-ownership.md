# Sharing isn’t free — shared_ptr has a tax

![Shared ownership — control block vs object storage](assets/L03-shared-ownership.svg)

Sharing isn’t free: someone has to count, and someone has to destroy exactly
once.

## Shared responsibility, not forever

`std::shared_ptr` means shared *responsibility*, not “everyone owns forever.”
The last owner to drop runs destruction once. Until then, every copy is a vote
that the object must stay alive.

If you can’t name who the last owner is *supposed* to be, you don’t have a
design yet — you have a hope.

## Control block ≠ object bytes

| Piece | Job |
|-------|-----|
| **Control block** | Refcounts, deleter, weak observers — tracks *liveness* |
| **Object storage** | The `T` itself — where the bytes live |

Those can live in different places. That split is not academic — it explains
`make_shared` layout choices, custom deleters, and why “destroy exactly once”
is a control-block job, not a “whoever holds the `T*`” job.

When the last `shared_ptr` drops, destruction runs once through the deleter —
finalize then reclaim, with sharing in front of it.

## When shared is the right tool

Shared ownership earns its keep for fan-out ownership, some callback / cache
graphs, and APIs that already speak `shared_ptr`. It is the wrong default for
“I didn’t want to think about who frees this.”

Prefer unique until you need shared. Opt in deliberately.

## How this shows up in spallocator

`make_pool_shared` puts the **object and the control block in one Pool
allocation** (`allocate_shared` + `PoolAllocator`). Why one block on Pool?

- Pool is owners-first: the Pool object outlives the last `shared_ptr`.
- Last `shared_ptr` runs `~T()`. A leftover `weak_ptr` still holds the
  combined block, so the Pool allocation stays live until that weak pointer
  drops.
- `get_deleter<PoolDeleter>` is not present on these results. Unique Pool
  handles still use `PoolDeleter`.

`make_arena_shared` keeps a **split**: object in Arena storage, heap control
block with `ArenaDeleter` and `ArenaLifetimeToken`. After callers quiesce
every Arena call that touches `engine_`: allocate, free (`deallocate` /
`try_deallocate`), factories, live-handle destruction, `trim()`, `stats()`,
`live_allocation_count()`, `isThreadSafe()`, and `lockPolicyName()`, Arena
dispose may retire the domain while leftover `shared_ptr`s remain; those
deleters no-op.
Concurrent leftover drop during phase end is undefined. That rescue needs
the heap control block. It is Arena, not Pool. If the payload derives from
`std::enable_shared_from_this`, destroy it while the Arena is still live.
Skip-`~T` leaves the internal `weak_ptr` alive, so a leftover handle of
that type can leak the heap control block.

Same `shared_ptr` protocol; the library chooses where the ledger and the bytes
live so Pool orderly teardown and Arena dispose stay honest. Prefer unique
handles until fan-out ownership is real in that domain too.

## Takeaways

- Control block ≠ object bytes on Arena shared; Pool shared co-locates them.
- Shared is a protocol: name who the last owner is supposed to be.
- Opt in deliberately; unique stays the default.

## Classic references

Ordered most topic-specific → looser (focused items before denser chapters):

- **Scott Meyers**, *Effective Modern C++* Item 19 — use `std::shared_ptr` for
  shared-ownership resource management (control block vs object); Item 21 —
  prefer `make_shared` / factory helpers over naked `new`; Item 20 —
  `std::weak_ptr` for non-owning observation (later lifetime notes).
- **Herb Sutter & Andrei Alexandrescu**, *C++ Coding Standards* Item 13 — prefer
  the narrowest ownership; shared is an opt-in, not a safer default.
- **Bjarne Stroustrup**, *A Tour of C++* — Resource Management: `shared_ptr`
  shared responsibility and destruction exactly once.
- **Patrice Roy**, *C++ Memory Management* — shared ownership / control-block
  intuition; object storage can live apart from the control block.

## See also

- [API.md — `make_pool_shared`](../API.md#make_pool_shared)
- [IMPLEMENTATION.md — Smart pointers (design)](../IMPLEMENTATION.md#smart-pointers-design)
- Demo: `demos/demo_spalloc_shared_ptr.cpp`
- Next: [L04 — delete is just the default last rite](L04-custom-deleters.md)
