# L01 — RAII: the pairing problem

![RAII pairing — trap vs handle](assets/L01-raii-pairing.svg)

Every `allocate` is a promise to `deallocate`. Real control flow breaks that
promise.

## The trap

Raw pointer + placement new separates construction from ownership:

```cpp
void* raw = pool.allocate(sizeof(T), alignof(T));
T* p = new (raw) T(args...);   // construction succeeded
// ... early return, throw, or a friend "borrows" p ...
pool.deallocate(raw);          // maybe never runs
```

## The point of RAII

Object lifetime should *be* the resource lifetime. When a smart pointer (or
unique handle) dies, finalization and reclaim happen together — even if you
`return` early, throw, or refactor the call graph.

Factories like `make_pool_unique` exist so application code rarely touches
`std::byte*`. The pool still owns the bytes; the handle owns the *pairing*.

## Takeaways

- If the happy path is a raw pointer, you’ve outsourced the pairing problem to
  every caller.
- Placement new constructs; it does not own.
- Custom pools need the same RAII discipline as the global heap.

## See also

- [CONCEPTS.md — RAII on a custom pool](../CONCEPTS.md#raii-on-a-custom-pool)
- [API.md — Smart pointers](../API.md)
- Next: [L02 — Unique ownership](L02-unique-ownership.md)
