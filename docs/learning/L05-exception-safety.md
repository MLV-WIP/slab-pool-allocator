# L05 — Strong exception guarantee

![Exception safety — reverse-destroy on throw](assets/L05-exception-safety.svg)

If element *k* throws while constructing an array, what must already be gone?

## The contract

Strong exception guarantee for pool arrays: either you get a fully built
result, or **no leftover constructed objects and no leaked slots**.

Protocol (encoded once in the factories):

1. Allocate storage for N
2. Construct `0 … k-1`; if `k` throws, destroy the prefix in **reverse** order
3. Reclaim storage; rethrow

## How spallocator applies

Array overloads of `make_pool_unique` / `make_pool_shared` encode that protocol
once so callers don’t reinvent the dance. If construction of element *k*
throws, the factory reverse-destroys `k-1 … 0`, reclaims the slots, and
rethrows. Tests lock the rollback path.

## Takeaways

- Exception safety isn’t “we don’t throw.” It’s a contract about *what remains*.
- Reverse-destroy the constructed prefix, then reclaim.
- Custom allocators that skip rollback become silent leak factories.

## See also

- [CONCEPTS.md — Exception safety](../CONCEPTS.md)
- Tests: throw-safety coverage in `test/tester.cpp`
- Path overview: [R1 — Foundations path](R1-foundations-path.md)
