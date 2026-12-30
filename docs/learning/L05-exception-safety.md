# What must already be gone when construction throws?

![Exception safety — reverse-destroy on throw](assets/L05-exception-safety.svg)

If element *k* throws while constructing an array, what must already be gone?

Exception safety is not “we don’t throw.” It is a contract about *what remains*
when something does. For pool arrays, the bar we care about is the **strong
guarantee**: either you get a fully built result, or **no leftover constructed
objects and no leaked slots**.

## The protocol factories encode once

Ad-hoc placement new across `N` elements reinvents a dance that is easy to get
half-right:

1. **Allocate** storage for `N`
2. **Construct** `0 … k-1`; if `k` throws, destroy the prefix in **reverse**
   order (`k-1 … 0`)
3. **Reclaim** storage; rethrow

Reverse destroy matches stack arrays and `delete[]`: dependents tear down
safely. Skip it and you leave live objects in slots the pool thinks are free —
or leak slots the pool thinks are live.

## How spallocator applies

Array overloads of `make_pool_unique` / `make_pool_shared` (and the Arena
twins) encode that protocol once so callers don’t reinvent it. If construction
of element *k* throws, the factory destroys the elements already built,
reclaims the slots, and rethrows. `make_pool_unique` and the Arena factories
destroy in reverse order (`k-1 … 0`). `make_pool_shared` delegates to
`std::allocate_shared`, so the standard library chooses the order.

The caller observes either a fully built smart pointer or no allocation left
behind. Tests lock the rollback path — the three steps are the teaching payload,
not a footnote.

A custom allocator is only as safe as its matching deallocation path. Factories
and deleters exist so application code rarely touches raw `std::byte*`.

## Why factories, not call-site loops

Call-site loops “mostly” clean up under review and then rot: a new early return,
a changed type with a throwing constructor, a forgotten reverse order. Encoding
the protocol in one place is how production pools stay boring under throw.

## Takeaways

- Exception safety isn’t “we don’t throw.” It’s a contract about *what remains*.
- Reverse-destroy the constructed prefix, then reclaim.
- Custom allocators that skip rollback become silent leak factories.

## Classic references

Ordered most topic-specific → looser (focused items before denser chapters):

- **Scott Meyers**, *Effective C++* Item 29 — strive for exception-safe code
  (basic / strong / nothrow guarantees).
- **Herb Sutter**, *Exceptional C++* Items 8–11 — exception-safety guarantees
  and writing exception-safe code (what remains after a throw).
- **Scott Meyers**, *More Effective C++* Item 10 — prevent resource leaks in
  constructors (partially constructed arrays / objects).
- **Herb Sutter**, *More Exceptional C++* — strong guarantee for multi-step
  construction / rollback themes; *Exceptional C++ Style* — keep cleanup
  centralized (factories encode the protocol once).
- **Herb Sutter & Andrei Alexandrescu**, *C++ Coding Standards* Item 72 —
  prefer exceptions to report errors; design what remains after failure.
- **Bjarne Stroustrup**, *A Tour of C++* / *PPP* — exceptions and resource
  management: reverse-destroy constructed elements, then reclaim.
- **Patrice Roy**, *C++ Memory Management* — construction-failure / cleanup
  discipline when ownership crosses custom allocators (overlap with factory
  rollback).

## See also

- [CONCEPTS.md — Exception safety](../CONCEPTS.md#exception-safety-the-strong-guarantee)
- [API.md — Smart pointers](../API.md#smart-pointers)
- [IMPLEMENTATION.md — Exception safety](../IMPLEMENTATION.md#exception-safety)
- Tests: throw-safety coverage in `test/tester.cpp`
- Previous: [L04b — Almost no arena lets the handle outlive dispose](L04b-post-destroy-arena-owners.md)
- Path overview: [R1 — Foundations path](R1-foundations-path.md)
