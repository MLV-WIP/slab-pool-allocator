# Alignment belongs in the allocation key

![Alignment classes — eager 16/32/64, cold-start 128](assets/L09-alignment.svg)

On Linux, `new`/`malloc` typically give you 16-byte alignment. Your type may ask
for more — and free still has to recover the story. (macOS has its own defaults;
treat the platform floor as a floor, not a design.)

Alignment is part of the allocation key, not a post-hoc tweak. Over-alignment
changes footprint (header width grows with alignment) and can change which
size-class ladder you land on.

## Alignment classes in spallocator

Each alignment class is its own size-class **ladder**: a discrete set of slot
sizes (rungs) served by a `Slab<Alignment, Lock>` engine with runtime
`elem_size` per rung. The compound key is roughly *(footprint, alignment class)*.

**Eager ladders (16 / 32 / 64).** These are the alignments most call sites use.
They install with the Pool and commonly **preallocate** a first Block on the
small end of the ladder so the common path is warm. Call them *eager* (or “hot”
in the sense of ready for ordinary traffic) — not marketing.

**Cold-start ladder (128).** Align-128 is a peer alignment class with the same
kind of engine and rung table. It stays **cold-start** by default: no first-Block
prealloc, so RSS stays quiet until something actually asks for 128-byte
alignment.

| Request align | What happens |
|---------------|--------------|
| **4 or 8** | Over-align into class **16** (slots ≥16-aligned) — deliberate policy |
| **16 / 32 / 64** | Own eager ladder |
| **128** | Peer ladder; cold-start (no default first-Block prealloc) |

Request align **4/8 → class 16** keeps the header + user-pointer contract simple.
It is intentional policy, not a missing 8-byte ladder.

## History / path chosen

On the align-128 ladder we tried a denser packed tag encoding. **A/B and
micro-perf** on free, plus **hot-path complexity**, favored the unlocked scheme
already used for the other classes (unpacked widths + one sentinel) over the
packed variant. The packed encoding was dropped; class 128 kept the same header
family as its peers, still without default first-Block prealloc.

## Takeaways

- Treat alignment as a first-class axis of the size-class key.
- Platform defaults explain the floor; your policy explains everything above it.
- Eager vs cold-start is about prealloc / RSS, not about whether 128 “counts” as
  a real alignment class.

## Classic references

Ordered most topic-specific → looser (focused items before denser chapters):

- **Patrice Roy**, *C++ Memory Management* — alignment requirements as part of
  allocation contracts and footprint.
- **Scott Meyers**, *Effective C++* Item 50 — understanding `new`/`delete`
  (alignment and bookkeeping the allocator must recover on free).
- **Herb Sutter & Andrei Alexandrescu**, *C++ Coding Standards* Item 70 —
  distinguish performance vs correctness constraints (alignment is both ABI and
  layout).
- **Bjarne Stroustrup**, *A Tour of C++* — objects and memory: alignment as a
  fundamental property of types and storage.

## See also

- [CONCEPTS.md — Alignment classes](../CONCEPTS.md#alignment-classes)
- [IMPLEMENTATION.md](../IMPLEMENTATION.md)
- Next: [L10 — Bitmaps beat freelist folklore](L10-freemap-slots.md)
