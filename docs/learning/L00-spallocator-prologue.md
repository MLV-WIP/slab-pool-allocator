# Teach C++ from a library you actually ship

![Series prologue — pool and slab as teaching vehicle](assets/L00-spallocator-prologue.svg)

These notes teach C++ ownership, lifetime, and allocator habits from a library
aimed at production services — not from toy slides.

Toy examples hide the hard parts: early returns, throws mid-construction,
Arena dispose that skips destructors on purpose, locks you measured before you kept.
A production design forces those questions into the open.

## What spallocator is

**spallocator** (`slab-pool-allocator`) ships two first-class domain types,
**Pool** and **Arena**, both backed by **slab** size-class storage: fast,
thread-aware allocation with a deliberate separation of concerns.

| Idea | What it names | What it is *not* |
|------|---------------|------------------|
| **Pool** | A long-lived *lifetime / ownership / isolation* namespace | A layout engine; not an arena |
| **Arena** | A phase domain: allocate, then `dispose` / `reset` | BumpArena (deferred) |
| **Slab** | A *layout and recycling* strategy for fixed-size slots | A lifetime domain |

The library’s Pool and Arena use many `Slab`s. None of those ideas subsumes
the others. Confusing them is the most common mental-model bug in this space —
and it shows up again in composition and freemaps. See [CONCEPTS.md](../CONCEPTS.md)
and the [terminology glossary](../terminology-glossary.md).

Pools show up in servers for reasons that are operational as much as
micro-architectural:

- **Disposable lifetime** — create a domain for a request, job, or component;
  tear it down as a unit on **Arena**, or orderly via smart pointers on **Pool**.
- **Isolation** — confine blast radius, accounting, and ownership to a named
  object you can pass around.
- **Policy in one place** — alignment defaults, trim, lock policy attach to the
  pool, not to every call site.

Slabs answer a different question: if the hot path recycles a handful of sizes
millions of times, stop paying general-heap search/coalesce tax for a
special-case workload. That is layout — independent of whether those slabs live
in one pool or many.

## How this learning path uses it

Concrete APIs (`make_pool_unique`, `make_arena_unique`, deleters, and, in
planned later lessons, lock policy and CI / measure habits) are the lab bench
for questions every serious C++ codebase asks:

- Who owns this?
- What remains if construction throws?
- What did we measure before we shipped?

Teaching is a **byproduct** of production design — not a reason to weaken it.

Suggested path after this prologue:

1. [L01 — Every allocate is a promise](L01-raii-pairing.md)
2. [L02 — One owner at a time](L02-unique-ownership.md)
3. [L03 — Sharing isn’t free](L03-shared-ownership.md)
4. [L04 — delete is just the default last rite](L04-custom-deleters.md)
5. [L04a — The Arena may die while handles remain](L04a-arena-tracked-deleters.md)
6. [L04b — Almost no arena lets the handle outlive dispose](L04b-post-destroy-arena-owners.md)
7. [L05 — What must already be gone?](L05-exception-safety.md)
8. [Path overview](R1-foundations-path.md)

## Takeaways

- Real library, real tradeoffs — principles first; the library is the lab bench.
- Pool ≠ slab. Keep that split; later notes depend on it.
- Pool and Arena are peer domain types with different death order.
- Next: the allocate/deallocate promise (RAII pairing).

## Classic references

Ordered most topic-specific → looser (focused items before denser chapters):

- **Patrice Roy**, *C++ Memory Management* — Ch. 10 (arenas / chunked pools) and
  Ch. 11 (deferred reclamation): pool vs layout vs reclaim-at-once; how this
  library maps is in [CONCEPTS — Choosing a memory strategy](../CONCEPTS.md#choosing-a-memory-strategy).
- **Scott Meyers**, *Effective C++* Item 18 — make interfaces easy to use
  correctly and hard to use incorrectly (production APIs as the teaching surface).
- **Herb Sutter & Andrei Alexandrescu**, *C++ Coding Standards* Item 13 —
  ensure resources are owned by objects; prefer RAII / smart pointers.
- **Bjarne Stroustrup**, *A Tour of C++* — Resource Management (typically Ch. 5):
  RAII, `unique_ptr` / `shared_ptr` as the default vocabulary for ownership.
- **Bjarne Stroustrup**, *Programming: Principles and Practice Using C++* — free
  store / class design chapters: pair acquisition with lifetime in real programs.

## See also

- [CONCEPTS.md](../CONCEPTS.md)
- [Root README](../../README.md)
- [Learning index](README.md)
