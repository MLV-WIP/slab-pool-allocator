# Learning path — ownership foundations + composition

Stand-alone **learning articles** that walk core C++ ownership and allocator
layout ideas using **spallocator** as a concrete running example. These
complement [CONCEPTS.md](../CONCEPTS.md); they do not replace API or
implementation contracts.

**Framing:** production design first. Teaching is a byproduct of the same
choices — not a reason to weaken them. Each note is a longer-form article
(catchy title with a little context, hero diagram, teaching depth) — not a
social-media post draft.

## Path

### Foundations (ownership)

| # | Note | Principle |
|---|------|-----------|
| 00 | [Teach C++ from a library you actually ship](L00-spallocator-prologue.md) | What this library is · how these notes use it |
| 01 | [Every allocate is a promise to deallocate](L01-raii-pairing.md) | Object lifetime *is* resource lifetime |
| 02 | [One owner at a time — start with unique_ptr](L02-unique-ownership.md) | At most one owner; move transfers |
| 03 | [Sharing isn’t free — shared_ptr has a tax](L03-shared-ownership.md) | Shared responsibility + control block |
| 04 | [delete is just the default last rite for memory](L04-custom-deleters.md) | Pool: finalize then reclaim; owners die first |
| 04a | [The Arena may die while handles remain](L04a-arena-tracked-deleters.md) | Tracked deleters; dispose with outstanding owners |
| 04b | [Almost no arena lets the handle outlive dispose](L04b-post-destroy-arena-owners.md) | Arena handle-after-dispose is uncommon; using the object is still invalid |
| 05 | [What must already be gone when construction throws?](L05-exception-safety.md) | Strong guarantee for array factories |
| — | [Steps off the raw-pointer happy path](R1-foundations-path.md) | How L01→L05 fit together |

### Composition & layout

| # | Note | Principle |
|---|------|-----------|
| 06 | [A pool is not a slab — name both jobs](L06-pool-vs-slab.md) | Separation of concerns / composition |
| 07 | [Fragmentation is a budget you choose on purpose](L07-size-classes.md) | Internal vs external fragmentation |
| 08 | [Free shouldn’t have to ask the caller for size](L08-headers-beside-payload.md) | Metadata co-location vs side tables |
| 09 | [Alignment belongs in the allocation key](L09-alignment.md) | Alignment as a first-class constraint |
| 10 | [Bitmaps can beat freelist folklore](L10-freemap-slots.md) | Bitmaps / freemaps for fixed cells |
| — | [Name every layer — or you mix the design](R2-composition-layout-path.md) | How L06→L10 fit together |

Hero diagrams live under [assets/](assets/) (Cool Plate SVG; matching JPG
rasters beside each SVG for convenience). These notes are **self-contained
library lessons** — not LinkedIn article/post kits.

## How to read

1. Start with [L00](L00-spallocator-prologue.md) for context, then L01–L05
   (including L04a and L04b; + R1), then L06–L10 (+ R2).
2. Skim the hero SVG, then the article body.
3. Follow links into [CONCEPTS.md](../CONCEPTS.md) / [API.md](../API.md) for
   mechanics.
4. Prefer unique ownership until sharing is a real domain requirement.
