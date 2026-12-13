# L00 — Prologue: why this library

![Series prologue — pool/slab as teaching vehicle](assets/L00-spallocator-prologue.svg)

These notes teach C++ ownership, lifetime, and allocator habits from a library
that is aimed at production services — not from toy slides.

## What this library is

**spallocator** (`slab-pool-allocator`) is a C++ memory **pool** backed by
**slab** size-class storage: fast, thread-aware allocation with a clear design.

- A **pool** is a *lifetime / ownership / isolation* boundary.
- A **slab** is a *layout and recycling* strategy for fixed-size slots.

The library’s `Pool` uses many `Slab`s — neither idea subsumes the other. See
[CONCEPTS.md](../CONCEPTS.md) and the [terminology glossary](../terminology-glossary.md).

## How this learning path uses it

Concrete APIs (`make_pool_unique`, deleters, arenas, lock policy, and later CI /
measure habits) are the lab bench for the same questions you’d ask in any
serious C++ codebase — who owns this, what remains if construction throws, what
did we measure before we shipped. Teaching is a byproduct of the same design
choices — not a reason to weaken them.

Suggested path after this prologue:

1. [L01 — RAII pairing](L01-raii-pairing.md)
2. [L02 — Unique ownership](L02-unique-ownership.md)
3. [L03 — Shared ownership](L03-shared-ownership.md)
4. [L04 — Custom deleters](L04-custom-deleters.md)
5. [L05 — Exception safety](L05-exception-safety.md)
6. [Path overview](R1-foundations-path.md)

## Takeaways

- Real library, real tradeoffs — principles first.
- Pool ≠ slab; remember that split.
- Next: RAII pairing — the allocate/deallocate promise.

## See also

- [CONCEPTS.md](../CONCEPTS.md)
- [Root README](../../README.md)
- [Learning index](README.md)
