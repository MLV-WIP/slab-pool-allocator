# Free shouldn’t have to ask the caller for size

![Headers beside the payload — O(1) free decode](assets/L08-headers-beside-payload.svg)

Free has to know size and layout without asking the caller. Where do you put
that truth?

`delete p` does not take a size. Allocators that require `deallocate(p, size)`
invite size-mismatch bugs. Storing metadata *with* the allocation — in bytes the
user never sees — matches the `new`/`delete` mental model: the pointer you hold
is enough to free.

## How spallocator does it today

The shipped design puts a **header beside the payload**: the user pointer is not
the slot base. A small header sits in front of the bytes the caller uses.

```text
[ slot base | hidden header | #### user payload #### ]
              ▲               ▲
              │               └── pointer returned to you
              └── magic, width, footprint, routing hints
```

Routing hints (`block_index` / `slot_index` / `generation`) make free an
**O(1) indexed decode** — read the hints, verify generation, index the Block
and Slot. For alignment 16 and up they ride in alignment padding. For
alignment 4 and 8, a compact 8-byte header bit-packs them in place of the
stored footprint, so free can recover the size from the class. No side-table walk on the common path. The backend
Slab never interprets the pool header: Pool owns the user-facing contract; Slab
owns slot recycling.

Do not write into the bytes before the returned pointer. Do not free interior
pointers (`p + 1`).

## Why this shape

- Free recovers size and layout without a size argument from the caller.
- Alignment padding would otherwise sit unused; packing routing hints there adds
  no extra footprint. The compact 8-byte form keeps hints without widening the
  smallest header.
- Pool and Slab stay cleanly divided: header protocol vs cell recycling.

## History / path chosen

We also tried **density-first** layouts: metadata after the payload (trailer /
slot-end tags), denser packed encodings, and side tables that map user pointers
to size and owner. The hope was less wasted space or relocated bookkeeping.

Decision criteria were not “looks clever.” We compared candidates with **A/B
and micro-perf** on the free path (indexed front-header vs map/side-table vs
trailer decode), checked **validation on bad or stale pointers**, and weighed
**perceived code complexity** on the hot path once headers already paid for
routing. Density did not win those axes. The indexed front-header path stayed.

Those alternatives are closed experiments — knowledge archive only — not live
options to keep teaching as “you could also…”

## Takeaways

- Metadata co-location is a product decision with free-path consequences.
- Side tables and trailer metadata are a design family; the shipped path isn’t
  one of them.
- Packing routing hints into alignment padding buys O(1) free with no extra
  footprint.

## Classic references

Ordered most topic-specific → looser (focused items before denser chapters):

- **Patrice Roy**, *C++ Memory Management* — allocator metadata / header
  placement and what free must recover without a size argument.
- **Scott Meyers**, *Effective C++* Item 50 — understanding `new`/`delete`
  (custom allocators and the metadata they hide).
- **Herb Sutter & Andrei Alexandrescu**, *C++ Coding Standards* Item 13 —
  resources owned by objects; free must recover enough state to reclaim.
- **Bjarne Stroustrup**, *A Tour of C++* — Resource Management: the pointer
  you hold is the handle to both object and storage policy.

## See also

- [CONCEPTS.md — Headers beside the payload](../CONCEPTS.md#headers-beside-the-payload)
- [IMPLEMENTATION.md — Memory layout](../IMPLEMENTATION.md#memory-layout)
- Next: [L09 — Alignment is part of the key](L09-alignment.md)
