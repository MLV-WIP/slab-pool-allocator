# L04 — Custom deleters

![Custom deleters — finalize then reclaim](assets/L04-custom-deleters.svg)

`delete` is just the default deleter. Custom memory needs a custom last rite.

## Two jobs at ownership end

A deleter usually does:

1. **Finalize** — run `~T`
2. **Reclaim** — return storage to the pool (or no-op if the domain already died)

A custom deleter can hold a lifetime token so it observes whether the pool is
still alive. On an arena path, when the domain is already gone (`!alive`),
reclaim (and sometimes finalize) becomes a deliberate no-op — a sharp edge, not
a bug. Orderly teardown still does both steps per object.

Stateful deleters cost size. Sometimes that’s intentional: the token *is* the
pin. Empty-base optimization is nice when you can afford it; observing domain
liveness often means you can’t.

## Takeaways

- Allocator-aware smart pointers are “RAII + policy.” The policy is the deleter.
- Finalize and reclaim are different clocks — arena collapses reclaim on purpose.
- If you only customize `allocate`, you’ve built half an API.

## See also

- [CONCEPTS.md — Finalization vs reclamation](../CONCEPTS.md)
- [IMPLEMENTATION.md — PoolDeleter](../IMPLEMENTATION.md)
- Next: [L05 — Exception safety](L05-exception-safety.md)
