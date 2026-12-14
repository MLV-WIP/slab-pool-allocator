# delete is just the default last rite for memory

![Custom deleters — finalize then reclaim](assets/L04-custom-deleters.svg)

`delete` is just the default deleter. Custom memory needs a custom last rite.

If you only customize `allocate`, you’ve built half an API. Smart pointers on a
pool are **RAII + policy**. The policy is the deleter.

## Two jobs at ownership end

A deleter usually does two distinct jobs that `delete` bundles together:

| Step | Meaning | Orderly path | Arena path |
|------|---------|--------------|------------|
| **Finalize** | Run `~T` — release non-memory resources | Always, while the pool is alive | Skipped when the domain is already `!alive` |
| **Reclaim** | Return or drop storage | Return the slot to a slab freemap | Bulk drop via `~Pool`; per-object reclaim no-ops |

Naming those clocks matters. Arena teardown is deferred reclamation for a whole
domain — a sharp edge, not a bug. It is safe for byte buffers and trivially
destructible payloads. For types with meaningful destructors, prefer orderly
teardown (destroy smart pointers first) or accept that `~T()` will not run.

Do not rely on one arena-reclaimed object observing another during skipped
finalization — there is no destruction order.

## Stateful deleters and the lifetime token

`PoolDeleter` is **stateful**: it holds a `PoolLifetimeToken` so it can observe
whether the pool is still alive.

- Empty-base / EBO-friendly deleters are preferable when size matters.
- Observing domain liveness often means you **can’t** be empty — the token is a
  `block_refs` pin on the control block (readable after `~Pool`), not a
  `PoolHandle` that keeps the domain alive. That size cost is intentional.

On arena path, when `!alive`, `PoolDeleter` returns before **both** `~T()` and
per-object reclaim — a deliberate no-op of the whole last rite. Orderly
teardown still does both steps per object under smart-pointer lifetime.

```text
handle dies → PoolDeleter
            → token alive? → finalize ~T → reclaim slot
                           → else no-op (skip both; arena already reclaimed)
```

## Takeaways

- Allocator-aware smart pointers are “RAII + policy.” The policy is the deleter.
- Finalize and reclaim are different clocks — arena collapses reclaim on purpose.
- If you only customize `allocate`, you’ve built half an API.

## Classic references

Ordered most topic-specific → looser (focused items before denser chapters):

- **Scott Meyers**, *Effective Modern C++* Item 18 — `unique_ptr` custom
  deleters (last rite is policy); Item 19 — deleters with `shared_ptr`.
- **Patrice Roy**, *C++ Memory Management* — Ch. 11 deferred reclamation
  (finalize vs reclaim clocks; arena-style bulk reclaim); Ch. 7 destroying
  delete as a *type-local* contrast to a generic `PoolDeleter` (see CONCEPTS).
- **Scott Meyers**, *Effective C++* Item 14 — resource-managing classes and
  copying / state (stateful deleters cost size on purpose).
- **Herb Sutter & Andrei Alexandrescu**, *C++ Coding Standards* Item 13 —
  resources owned by objects through to ownership end (finalize + reclaim policy).
- **Bjarne Stroustrup**, *A Tour of C++* — Resource Management: destruction as
  the moment resources return.

## See also

- [CONCEPTS.md — Finalization vs reclamation](../CONCEPTS.md#finalization-vs-reclamation)
- [API.md — `unique_pool_ptr` / `PoolDeleter`](../API.md#unique_pool_ptr--pooldeleter)
- [IMPLEMENTATION.md — Smart pointers (design)](../IMPLEMENTATION.md#smart-pointers-design)
- Next: [L05 — What must already be gone?](L05-exception-safety.md)
