# Bitmaps can beat freelist folklore

![Slots, Blocks, freemaps — O(1) free path](assets/L10-freemap-slots.svg)

A free list is not the only way to remember which fixed-size slots are free
inside a size class.

Vocabulary **spallocator** uses today:

| Term | Meaning |
|------|---------|
| **Slot** | One fixed-size cell inside a Block — the unit a size class recycles |
| **Block** | One mapped memory chunk that holds many equal Slots for a size class; **live** Blocks keep a durable index (trim may pop trailing empty shells, never shuffle survivors) |
| **Slab** | The size-class engine that owns Blocks (across shards) and their freemaps |

## How free slots are tracked

Each Block carries a **`SlotFreemap`**: one bit per Slot (free or in use). The
common path checks the current Block directly. Only when that Block is full
does a per-shard **`DynBitset`** answer the coarse question “which Block still
has a free Slot?” before a fine search inside a candidate.

Finding a free Slot resumes near the last allocation (**next-fit**) and scans
freemap words with **count trailing zeros (CTZ)** — a cheap hardware/bit
operation that locates the next clear bit in a word. Bits are tiny: the default 8 KiB
Block of 16-byte Slots needs ~64 bytes of freemap, not a pointer per free Slot.

## Free already knows where it came from

On the common path, free is **O(1) header-index decode**: read
`block_index` / `slot_index` / `generation` from the pool header, verify, and
touch that Block’s freemap. Occupancy lives in the freemap; ownership of *which*
Block does not require walking an address map.

Growth adds Blocks. Trim detaches empty backing buffers but keeps durable
indices (empty shells) so live headers stay valid; a generation tag defeats ABA
when a shell is refilled. The domain retains mapped bytes until `trim` /
destroy — a deliberate residency lever.

## Why bitmaps here

- Metadata cost stays tiny vs an intrusive freelist of pointers.
- Headers already name the Block and Slot, so free does not need a freelist pop
  to find the owner.
- Coarse filter then fine freemap is a familiar systems pattern (page tables,
  OS allocators).

## History / path chosen

Earlier free/owner lookup leaned on address-map / parallel-vector walks. Stable
Block indices plus header hints removed that walk from the primary routed path.

**Why `DynBitset` replaced the fixed maps.** The first coarse availability story
looked like a fixed ceiling: a `std::vector` of per-Block
`std::bitset<num_slots>` freemaps plus a shard-level `std::bitset<max_slabs>`
(or equivalent fixed max-Blocks map) that reserved bits for the worst-case Block
count up front. Empty or tiny size classes still embedded that phantom map —
idle RSS on the order of tens to ~100+ KiB per idle class in the fixed design we
measured against. **`DynBitset`** grows geometrically with live
`blocks_.size()` instead: append/refill pays as Blocks appear; an empty class
does not carry a max-slabs-sized bit array. Same coarse question (“any free Slot
in this Block?”), without the idle tax.

An **intrusive freelist** stayed a candidate until profiled (`make profile` on
LIFO `pool`): top symbols were slab/pool methods and **uncontended** SpinLock
test-and-set — not freemap scan or CTZ — so freelist remains deferred until a
profile shows scan cost dominating. That measure-gated judgment is the history
lesson; the present design is freemap + next-fit + CTZ.

## Takeaways

- Bitmaps + durable Block identity fit when free already knows where it came
  from.
- Coarse filter then fine freemap beats “always freelist” folklore for this
  layout.
- Defer freelist until profiles show scan cost; don’t ship the folklore first.

## Classic references

Ordered most topic-specific → looser (focused items before denser chapters):

- **Patrice Roy**, *C++ Memory Management* — freelists vs bitmaps / occupancy
  maps for fixed-size cells.
- **Herb Sutter**, *Exceptional C++* — measure before replacing a working
  structure (freelist deferral as judgment).
- **Scott Meyers**, *Effective C++* Item 50 — custom `new`/`delete` and the
  bookkeeping structures underneath.
- **Bjarne Stroustrup**, *A Tour of C++* — Resource Management: containers of
  resources and how ownership maps to storage.

## See also

- [CONCEPTS.md — Slots, bitsets, and growth](../CONCEPTS.md#slots-bitsets-and-growth)
- [CONCEPTS.md — Finding a pointer’s owning Block](../CONCEPTS.md#finding-a-pointers-owning-block)
- Previous: [L09 — Alignment is part of the key](L09-alignment.md)
