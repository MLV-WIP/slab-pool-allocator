# Foundations path — ownership (L01–L05)

![Foundations path overview](assets/R1-foundations-path.svg)

Five notes, one path: stop shipping the pairing problem to every caller.
(Context for the library: [L00 — Prologue](L00-spallocator-prologue.md).)

| Step | Note | One-line |
|------|------|----------|
| 1 | [L01 RAII pairing](L01-raii-pairing.md) | Object lifetime *is* resource lifetime |
| 2 | [L02 Unique ownership](L02-unique-ownership.md) | At most one owner; move transfers |
| 3 | [L03 Shared ownership](L03-shared-ownership.md) | Shared responsibility + control block |
| 4 | [L04 Custom deleters](L04-custom-deleters.md) | Finalize then reclaim (or deliberate no-op) |
| 5 | [L05 Exception safety](L05-exception-safety.md) | Array factories encode the strong guarantee |

If the happy path is a raw pointer, every caller reinvents all five. Factories
(`make_pool_unique` / `make_pool_shared`) exist so application code rarely
touches `std::byte*`.

## See also

- [Learning index](README.md)
- [CONCEPTS.md](../CONCEPTS.md)
