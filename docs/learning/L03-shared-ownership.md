# L03 — Shared ownership

![Shared ownership — control block vs object storage](assets/L03-shared-ownership.svg)

Sharing isn’t free: someone has to count, and someone has to destroy exactly
once.

## Responsibility, not forever

`shared_ptr` means shared *responsibility*, not “everyone owns forever.” The
control block tracks liveness; the object storage is separate. When the last
owner drops, destruction runs once.

In spallocator, `make_pool_shared` puts the pool object in pool storage and
keeps a heap control block with `PoolDeleter`. That split matters for arenas:
you can pin domain liveness without pretending the control block lives in a
slab slot.

Prefer unique until you need shared. Shared is the right tool for fan-out
ownership and some callback graphs — not for “I didn’t want to think about who
frees this.”

## Takeaways

- Control block ≠ object bytes.
- Shared is a protocol: name who the last owner is supposed to be.
- Opt in deliberately; unique stays the default.

## See also

- [API.md — `make_pool_shared`](../API.md)
- Demo: `demos/demo_spalloc_shared_ptr.cpp`
- Next: [L04 — Custom deleters](L04-custom-deleters.md)
