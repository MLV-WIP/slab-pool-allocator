# One owner at a time — start with unique_ptr

![Exclusive ownership — move transfers](assets/L02-unique-ownership.svg)

If only one owner should exist, the type system can enforce it — if you let it.

## Unique means at most one owner

`std::unique_ptr` encodes exclusive ownership + deterministic destruction. Copy
is deleted on purpose. Move is how ownership crosses a function boundary, a
container, or a return. Prefer `std::make_unique` so acquisition and ownership
complete in one expression.

**Myth:** “unique means it never moves.” Wrong. Unique means **at most one owner
at a time**. You move into a callee, into a `vector`, into a factory return.
What you don’t do is silently share. After a move, the source is empty (valid
but unspecified as a non-owner). That emptiness is a feature: it makes “who
frees this?” a compile-time question again.

```cpp
auto p = std::make_unique<Widget>(args...);
auto q = std::move(p);   // q owns; p does not
// copy would not compile — by design
```

## Unique + custom deleter is still unique

A custom deleter does not break uniqueness. It specializes the *last rite*
(finalize then reclaim — [L04](L04-custom-deleters.md)). The ownership model
stays the same: one owner, deterministic end, move transfers. The deleter is
policy, not a second owner.

## Prefer unique until sharing is real

Shared ownership is a **tax** you should opt into: refcount traffic, control-block
lifetime rules, and a harder “who is the last owner?” question. Defaulting to
`shared_ptr` because it “felt safer” often means you deferred the design
question.

Prefer unique until fan-out ownership is a real domain requirement. Unique
encodes a design statement: **this domain is single-owner.**

## How this shows up in spallocator

`make_pool_unique` returns a `unique_pool_ptr` with `PoolDeleter` — exclusive
ownership over a pool allocation, same model as `std::unique_ptr`:

```cpp
auto p = make_pool_unique<Widget>(pool, args...);
auto q = std::move(p);   // q owns; p does not
```

Application code still thinks in “exclusive handle.” The custom deleter
specializes finalize + reclaim without changing uniqueness. On Pool that last
rite always runs, and the Pool object outlives the handle
([L04](L04-custom-deleters.md)). Arena no-ops when the domain is already gone
([L04a](L04a-arena-tracked-deleters.md)). Prefer unique handles until sharing
is a real requirement in that domain too.

`make_arena_unique` is the same exclusive model on Arena
(`unique_arena_ptr`).

## Takeaways

- Unique encodes a design statement: this domain is single-owner.
- Move transfers; copy is deleted for a reason.
- Prefer unique until fan-out ownership is real — on the heap or on a pool.

## Classic references

Ordered most topic-specific → looser (focused items before denser chapters):

- **Scott Meyers**, *Effective Modern C++* Item 18 — use `std::unique_ptr` for
  exclusive-ownership resource management; Item 21 — prefer `std::make_unique`
  (and `make_shared`) to naked `new`.
- **Herb Sutter & Andrei Alexandrescu**, *C++ Coding Standards* Item 13 — RAII /
  smart pointers; prefer the narrowest ownership that fits.
- **Scott Meyers**, *Effective C++* Item 13 — objects manage resources; unique
  handles are the default expression of that rule.
- **Bjarne Stroustrup**, *A Tour of C++* — Resource Management: `unique_ptr` as
  move-only exclusive ownership (at most one owner at a time).
- **Patrice Roy**, *C++ Memory Management* — exclusive-ownership / factory
  helpers: custom deleters specialize the last rite without changing uniqueness.

## See also

- [API.md — `make_pool_unique`](../API.md#make_pool_unique)
- [CONCEPTS.md — RAII on a custom pool](../CONCEPTS.md#raii-on-a-custom-pool)
- Next: [L03 — Sharing isn’t free](L03-shared-ownership.md)
