# Steps off the raw-pointer happy path

![Foundations path overview](assets/R1-foundations-path.svg)

These notes, one path: stop shipping the pairing problem to every caller.
(Context for the library: [L00 — Teach from a library you ship](L00-spallocator-prologue.md).)

This path is a sequence. Each step removes one way to leak ownership discipline
on a custom domain.

| Step | Note | One-line |
|------|------|----------|
| 1 | [L01 — Every allocate is a promise](L01-raii-pairing.md) | Object lifetime *is* resource lifetime |
| 2 | [L02 — One owner at a time](L02-unique-ownership.md) | At most one owner; move transfers |
| 3 | [L03 — Sharing isn’t free](L03-shared-ownership.md) | Shared responsibility + control block |
| 4 | [L04 — delete is just the default last rite](L04-custom-deleters.md) | Pool: finalize then reclaim; owners die first |
| 4a | [L04a — The Arena may die while handles remain](L04a-arena-tracked-deleters.md) | Tracked deleters; dispose with outstanding owners |
| 4b | [L04b — Almost no arena lets the handle outlive dispose](L04b-post-destroy-arena-owners.md) | Arena handle-after-dispose is uncommon; using the object is still invalid |
| 5 | [L05 — What must already be gone?](L05-exception-safety.md) | Array factories encode the strong guarantee |

## How the path compounds

1. **Pairing** — without RAII, every later idea sits on sand.
2. **Unique** — the default ownership statement; type system as documentation.
3. **Shared** — opt-in tax when fan-out is real. The control block has its own
   lifetime, even though Pool stores it in the same allocation as the object.
4. **Deleter** — the last rite that makes custom memory complete. On **Pool**,
   finalize and reclaim always run, and the Pool object outlives allocation
   handles. Domain object scope is the Pool; allocation scope is what lives
   in it.
4a. **Arena dispose** — tracked deleters belong to **Arena**. Quiesce
   every Arena call that touches `engine_`: allocate, free (`deallocate` /
   `try_deallocate`), factories, live-handle destruction, `trim()`,
   `stats()`, `live_allocation_count()`, `isThreadSafe()`, and
   `lockPolicyName()`, then the Arena object may die while leftover
   handles remain; those deleters no-op.
   `make_arena_shared` payloads derived from
   `std::enable_shared_from_this` must be destroyed while the Arena is
   still live.
   Domain object scope is the Arena; allocation scope is what lives in it.
4b. **Uncommon contract** — leftover Arena handles may be destroyed after
   a quiescent dispose, except `enable_shared_from_this` payloads.
   Concurrent leftover drop during phase end is undefined. Using the object
   is still invalid. Pool does not offer this.
5. **Throw-safe factories** — the strong guarantee encoded once, not reinvented
   at every call site.

Prefer unique → share only when the domain needs fan-out. Deleter + exception
protocol are what make custom domains production-safe.

If the happy path is a raw pointer, every caller reinvents the path. Factories
(`make_pool_unique` / `make_pool_shared`, `make_arena_unique` /
`make_arena_shared`) exist so application code rarely touches `std::byte*`.

## Classic references (path sketch)

| Step | Anchor citations (most specific first) |
|------|------------------|
| L01 RAII | Meyers *Effective C++* Item 13 (then 17, 14) · *More Effective C++* 9–10 · CCS Item 13 |
| L02 Unique | Meyers *Effective Modern C++* Items 18, 21 · CCS Item 13 · *Effective C++* Item 13 |
| L03 Shared | Meyers *Effective Modern C++* Item 19 (then 21, 20) · CCS Item 13 |
| L04 Deleters | Meyers *EMC++* Items 18–19 · Roy Ch. 11 (deferred reclaim) · *Effective C++* Item 14 |
| L04a Arena | Roy Ch. 11 (deferred reclaim) · Meyers *EMC++* Items 18–19 · *Effective C++* Item 14 |
| L04b Landscape | Roy Ch. 10–11 · Meyers *EMC++* Items 18–19 · protobuf Arena Allocation Guide |
| L05 Throw-safe | Meyers *Effective C++* Item 29 · Sutter *Exceptional C++* Items 8–11 · *More Effective C++* Item 10 |

Details live on each note’s Classic references section.

## See also

- [Learning index](README.md)
- [CONCEPTS.md](../CONCEPTS.md)
