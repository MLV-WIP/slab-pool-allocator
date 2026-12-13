# L02 — Exclusive ownership

![Exclusive ownership — move transfers](assets/L02-unique-ownership.svg)

If only one owner should exist, the type system can enforce it — if you let it.

## Unique means one owner

`std::unique_ptr` (and spallocator’s `unique_pool_ptr` from `make_pool_unique`)
is exclusive ownership + deterministic destruction. Copy is deleted on purpose.
Move is how ownership crosses a function boundary.

**Myth:** “unique means it never moves.” Wrong. Unique means **at most one owner
at a time**. You move into a callee, into a container, into a return. What you
don’t do is silently share.

Custom deleters don’t break uniqueness — they specialize the *last rite*
(finalize + reclaim). The ownership model stays the same.

Prefer unique until sharing is a real requirement. Shared ownership is a tax you
should opt into, not a default “safer” choice.

## Takeaways

- Unique encodes a design statement: this domain is single-owner.
- Move transfers; copy is deleted for a reason.
- Prefer unique until fan-out ownership is real.

## See also

- [API.md — `make_pool_unique`](../API.md)
- [CONCEPTS.md](../CONCEPTS.md)
- Next: [L03 — Shared ownership](L03-shared-ownership.md)
