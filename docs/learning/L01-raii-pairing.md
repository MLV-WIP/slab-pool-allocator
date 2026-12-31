# Every allocate is a promise to deallocate

![RAII pairing — trap vs handle](assets/L01-raii-pairing.svg)

Every `allocate` is a promise to `deallocate`. Real control flow breaks that
promise.

Matching every acquisition with a release — and every construction with a
destruction — is easy to get wrong once early returns, exceptions, and borrowed
pointers appear. The language does not care whether the “heap” is global
`new`/`delete` or something you built yourself.

## The raw-pointer trap

Raw pointer + construction separates **construction** from **ownership**:

```cpp
T* p = new T(args...);   // construction succeeded
// ... early return, throw, or a friend "borrows" p ...
delete p;                // maybe never runs
```

Three failure modes hide in that ellipsis:

1. **Early return** — the happy path deletes; the rare path doesn’t.
2. **Throw after construct** — the object is live; nobody runs `~T` / `delete`.
3. **Borrow without transfer** — a second site holds `T*` with no ownership story.

Placement `new` on pre-allocated storage is the same trap with an extra step:
construction still does **not** own.

## What RAII means

**Resource Acquisition Is Initialization** means the *object lifetime* should
*be* the *resource lifetime*.

When a smart pointer (or unique handle) dies:

1. **Finalize** — run `~T` (release non-memory resources).
2. **Reclaim** — return storage to the allocator (heap, pool, file handle, …).

Those steps run together even if you `return` early, throw, or refactor the
call graph. The handle owns the *pairing*. Prefer factories
(`std::make_unique`, `std::make_shared`, …) so application code rarely touches
raw acquisition sites for types that need `~T()`.

## Same discipline everywhere

`new`/`delete` already teach RAII. Any custom acquisition site needs the same
pairing requirement. If the happy path hands out `T*`, every caller reinvents
the ownership path by hand.

## How this shows up in spallocator

A custom pool makes the trap look harmless because the “heap” is your own
object — same pairing problem, different API:

```cpp
std::byte* raw = pool.allocate(sizeof(T), std::max(alignof(T), kMinAlignment));
T* p = new (raw) T(args...);
// ... early return / throw / borrow ...
p->~T();
pool.deallocate(raw);   // maybe never runs
```

Factories complete the pairing so app code rarely touches `std::byte*`:

| Helper | Role |
|--------|------|
| `make_pool_unique` / `make_arena_unique` | Exclusive ownership; deleter pairs finalize + reclaim while the domain is live |
| `make_pool_shared` / `make_arena_shared` | Shared ownership; same pairing at last-owner drop |
| Raw `allocate` + placement new | Escape hatch — not the application happy path |

The handle owns the *pairing*; the domain still owns the *bytes*. On **Pool**,
the last rite always finalizes and reclaims, and the Pool object outlives its
allocation handles. On **Arena**, callers quiesce every Arena call that
touches `engine_`: allocate, free (`deallocate` / `try_deallocate`),
factories, live-handle destruction, `trim()`, `stats()`,
`live_allocation_count()`, `isThreadSafe()`, and `lockPolicyName()`; then
dispose may run first and leftover handles no-op — see
[L04](L04-custom-deleters.md) and
[L04a](L04a-arena-tracked-deleters.md). Concurrent leftover drop during
phase end is undefined. `make_arena_shared` payloads derived from
`std::enable_shared_from_this` must be destroyed while the Arena is still
live. Custom domains do not get a free pass:
same RAII discipline as the global heap.

## Takeaways

- If the happy path is a raw pointer, you’ve outsourced the pairing problem to
  every caller.
- Construction (including placement new) does not own.
- RAII is the same rule on the global heap and on a custom pool.

## Classic references

Ordered most topic-specific → looser (focused items before denser chapters):

- **Scott Meyers**, *Effective C++* Item 13 — use objects to manage resources
  (RAII); Item 17 — store newed objects in smart pointers in standalone
  statements; Item 14 — copying behavior in resource-managing classes.
- **Scott Meyers**, *More Effective C++* Item 9 — use destructors to prevent
  resource leaks; Item 10 — prevent resource leaks in constructors.
- **Herb Sutter & Andrei Alexandrescu**, *C++ Coding Standards* Item 13 —
  resources owned by objects; automatic resource management.
- **Bjarne Stroustrup**, *A Tour of C++* — Resource Management (typically Ch. 5):
  object lifetime *is* resource lifetime.
- **Patrice Roy**, *C++ Memory Management* — RAII / ownership-pairing material
  (early chapters): custom pools still need the same acquire/release discipline
  as `new`/`delete`.

## See also

- [CONCEPTS.md — RAII on a custom pool](../CONCEPTS.md#raii-on-a-custom-pool)
- [API.md — Smart pointers](../API.md#smart-pointers)
- Next: [L02 — One owner at a time](L02-unique-ownership.md)
