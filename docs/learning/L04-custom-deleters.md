# delete is just the default last rite for memory

![Custom deleters — finalize then reclaim](assets/L04-custom-deleters.svg)

`delete` is just the default deleter. Custom memory needs a custom last rite.

If you only customize `allocate`, you’ve built half an API. Smart pointers on a
pool are **RAII + policy**. The policy is the deleter.

On a **Pool**, that last rite always runs: finalize, then reclaim. The Pool
object outlives the handles that own its allocations. Unique handles use
`PoolDeleter`. `make_pool_shared` is `allocate_shared`: last `shared_ptr`
finalizes; a leftover `weak_ptr` still holds the combined Pool block until
that weak pointer drops. Shared ownership is [L03](L03-shared-ownership.md).

## Two jobs at ownership end

A deleter usually does two distinct jobs that `delete` bundles together:

| Step | Meaning | Pool last rite |
|------|---------|----------------|
| **Finalize** | Run `~T` — release non-memory resources | Always |
| **Reclaim** | Return storage | Return the slot to a slab freemap |

Those two clocks stay together on Pool. Orderly teardown is per object, under
smart-pointer or container lifetime. Prefer that path whenever `~T()` must run.

## Two scopes

Keep these lifetimes separate:

- **Domain object scope** — the Pool itself: `Pool pool;`,
  `std::unique_ptr<Pool>`, `PoolHandle::create()`.
- **Allocation scope** — things stored *in* that Pool:
  `make_pool_unique<Type>`, `make_pool_shared<Type>`, and containers.

Stack/scope versus heap is about the **Pool object**. Death order is about
**allocations** versus that Pool object: destroy the allocation handles
**first**, then the Pool.

## PoolDeleter holds a Pool pointer

`PoolDeleter` holds a non-owning `Pool*`. When the handle dies it always runs
`~T()` and then returns the slot. It does not ask whether the Pool is still
alive, and it does not keep a control-block pin.

`PoolLifetimeToken` is an observer and a factory pin (`block_refs` only). It
does not keep an empty heap Pool alive, and it is not the deleter. Heap Pool
retire stays on `PoolHandle`. Factories may snapshot `token.get()` into the
deleter’s `Pool*` while the Pool is live.

```text
handle dies → PoolDeleter
            → finalize ~T → reclaim slot
Pool object still live
```

Leftover `make_pool_unique<Type>` results after `~Pool` are misuse and
undefined behavior. A later deleter still runs `~T` and free against a
dangling `Pool*`. That free is not a guaranteed abort.

## Dead token: factories throw; leftover use is undefined

The Pool object must outlive allocator and container use.

- **A dead or empty token or handle** has no live Pool behind it. A factory
  given one **throws** `std::logic_error`. A `PoolAllocator` or Pool PMR
  resource *constructed from* one stores a null `Pool*`, and its `allocate`
  throws `std::bad_alloc`.
- **Deallocate** **aborts** on a `noexcept` path when the stored `Pool*` is
  null or a live Pool rejects the pointer. The diagnostic is
  `spallocator Pool misuse: …` on stderr, then `std::abort()`.
- **Leftover use** after `~Pool` is undefined behavior. A `PoolDeleter`,
  `PoolAllocator`, or Pool PMR resource built while the Pool was live keeps a
  dangling `Pool*`, so any later use, including `allocate` and `deallocate`,
  is undefined. A release build may still reach that diagnostic and abort; a
  sanitizer may terminate first.

Dispose while allocation handles still exist is **Arena**, not Pool. That
lesson is next.

## Takeaways

- Allocator-aware unique Pool handles are “RAII + policy.” The policy is
  `PoolDeleter`.
- On Pool unique handles, finalize and reclaim always run together. The Pool
  object outlives its allocation handles. `make_pool_shared` finalizes at last
  `shared_ptr`; reclaim waits for the last `weak_ptr`.
- Domain object scope is the Pool. Allocation scope is what lives in it.
- If you only customize `allocate`, you’ve built half an API.

## Classic references

Ordered most topic-specific → looser (focused items before denser chapters):

- **Scott Meyers**, *Effective Modern C++* Item 18 — `unique_ptr` custom
  deleters (last rite is policy); Item 19 — deleters with `shared_ptr`.
- **Patrice Roy**, *C++ Memory Management* — Ch. 11 deferred reclamation
  (finalize vs reclaim clocks); Ch. 7 destroying delete as a *type-local*
  contrast to a generic `PoolDeleter` (see CONCEPTS).
- **Scott Meyers**, *Effective C++* Item 14 — resource-managing classes and
  copying / state.
- **Herb Sutter & Andrei Alexandrescu**, *C++ Coding Standards* Item 13 —
  resources owned by objects through to ownership end (finalize + reclaim policy).
- **Bjarne Stroustrup**, *A Tour of C++* — Resource Management: destruction as
  the moment resources return.

## See also

- [CONCEPTS.md — Finalization vs reclamation](../CONCEPTS.md#finalization-vs-reclamation)
- [API.md — `unique_pool_ptr` / `PoolDeleter`](../API.md#unique_pool_ptr--pooldeleter)
- [API.md — Pool vs Arena use cases](../API.md#pool-vs-arena-use-cases)
- [IMPLEMENTATION.md — Smart pointers (design)](../IMPLEMENTATION.md#smart-pointers-design)
- Next: [L04a — The Arena may die while handles remain](L04a-arena-tracked-deleters.md)
