# Alignment belongs in the allocation key

![Alignment classes — installed ladders 16/32/64/128; 4/8 over-align into class 16](assets/L09-alignment.svg)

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

**Engine install vs Block prealloc.** Every alignment-class ladder
(**16 / 32 / 64 / 128**) installs its `Slab` engines with the Pool — immutable
routing, not a “later add-on.” That is separate from whether a first **Block**
is mapped up front.

Default **first-Block prealloc** warms only the common small end: alignment
class **≤16** and `ElemSize` **≤256**. Classes **32 / 64 / 128** stay mapped
cold until first use (no default first-Block), so high-align RSS stays quiet.
Knobs can raise the prealloc ceiling; the teaching default does not.

| Request align | Ladder | Default first-Block |
|---------------|--------|---------------------|
| **4 or 8** | Over-align into class **16** (slots ≥16-aligned) — deliberate policy | Same as class 16 |
| **16** | Own ladder (16 rungs) | Prealloc when rung ≤256 |
| **32 / 64** | Own ladder (16 rungs each) | No default first-Block |
| **128** | Peer ladder (15 rungs) | No default first-Block |

Request align **4/8 → class 16** keeps the header + user-pointer contract simple.
It is intentional policy, not a missing 8-byte ladder.

Raw `Pool::allocate` / `Arena::allocate` still require a power of two in
`[4, 128]`. Typed spallocator factories and the Pool/Arena STL adapters raise
`alignof(T)` of 1 or 2 (for example `char`) to `kMinAlignment` so those
payloads can live in the same size-class engine.

## History / path chosen

On the align-128 ladder we tried a denser packed tag encoding. **A/B and
micro-perf** on free, plus **hot-path complexity**, favored the unlocked scheme
already used for the other classes (unpacked widths + one sentinel) over the
packed variant. The packed encoding was dropped; class 128 kept the same header
family as its peers, still without default first-Block prealloc.

## Takeaways

- Treat alignment as a first-class axis of the size-class key.
- Platform defaults explain the floor; your policy explains everything above it.
- “Engine installed” ≠ “Block preallocated” — default warm-start is class ≤16 and
  small rungs only.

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
