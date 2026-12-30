# Fragmentation is a budget you choose on purpose

![Size classes — deliberate waste budget](assets/L07-size-classes.svg)

Rounding up wastes space. Not rounding up fragments the heap. Allocators pick a
deliberate waste budget.

Size classes trade a little **internal** fragmentation for simple recycling:
round the request up to a rung, free returns to that rung’s freemap, next alloc
of that class is O(1)-ish work instead of a general heap search.

| Term | Meaning |
|------|---------|
| **Internal fragmentation** | Unused bytes *inside* an allocated slot (you over-buy a cell) |
| **External fragmentation** | Free memory exists but cannot satisfy the next request |

Within a size class, every free Slot is the right shape — external fragmentation
inside the class is largely avoided. Cross-class unused Blocks are a different
RSS concern (`trim`).

## Footprint, not bare user size

Always reason in **footprint** — user payload + header — not bare `sizeof(T)`.
Free has to recover the real layout; the class key is that footprint story.

**Example (default alignment → typically 16-byte header):**

| User asks for | Footprint | Lands in |
|---------------|-----------|----------|
| 100 bytes | 116 | **128B** class (116 > 96) |
| 128 bytes | 144 | **192B** class |
| 16 bytes | 32 | **32B** class |

If you compare “100 vs 128” without the header, you mis-predict the class and
mis-estimate waste.

## How spallocator applies

Ladders are a *policy*, not a law of nature. Alignment classes **16 / 32 / 64**
each ship **16 rungs**; class **128** ships **15** (stops at 24576). On Pool,
over-max goes through `SlabProxy` (`new[]` / `delete[]`). Arena has no
`SlabProxy`: `allocate` above `maxSizeClassUserBytes` throws
`std::out_of_range`, and its adapters throw `std::bad_alloc`. Intermediate
classes (48, 96, 192, …) cut pure power-of-two waste while keeping the table manageable.

## History / path chosen

Densifying the ladder without a client size histogram buys RSS and engine count
for little gain. The shipped geometric shape stays unless measured demand says
otherwise — non-fixed shaping remains backlog, not the default teaching story.

## Takeaways

- Fragmentation isn’t a vibe. It’s a budget. Size classes make the budget explicit.
- Quote footprint (user + header), never bare user size alone.
- Ladders are policy: explain the waste you chose, measure residency, revisit with data.

## Classic references

Ordered most topic-specific → looser (focused items before denser chapters):

- **Patrice Roy**, *C++ Memory Management* — size-class / fragmentation
  discussion: internal vs external waste as an explicit trade.
- **Scott Meyers**, *Effective C++* Item 50 — understanding `new`/`delete` and
  the size-class / freelist machinery underneath custom allocators.
- **Herb Sutter**, *Exceptional C++* — resource and performance tradeoffs where
  “clever” layout without measured residency is premature.
- **Bjarne Stroustrup**, *Programming: Principles and Practice Using C++* —
  free-store chapters: why the free store manages variable sizes, and what
  fixed cells buy you.

## See also

- [CONCEPTS.md — Size classes & fragmentation](../CONCEPTS.md#size-classes--fragmentation)
- [IMPLEMENTATION.md — Ladder and prealloc sizing](../IMPLEMENTATION.md#ladder-and-prealloc-sizing-empirical-context)
- Next: [L08 — Free shouldn’t ask the caller](L08-headers-beside-payload.md)
