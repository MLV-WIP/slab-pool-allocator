# Slab-pool-allocator terminology glossary

**Status:** canonical vocabulary for code and docs.

**Scope:** this repository’s Pool / Slab / Shard / Block / Slot language.  
**mlvlib:** submodule (SpinLock, LifetimeObserver, helpers) — allocator-adjacent only; no storage vocabulary to rename.

---

## 1. Motivation

Historically **“slab”** was overloaded to mean two different things:

| Sense | Meaning in this codebase | Examples |
|-------|--------------------------|----------|
| **(A) Object / engine** | The growable size-class container — one fixed slot size + alignment, sharded Blocks, freemaps, growth, reclaim. Either compile-time `Slab<ElemSize, Alignment, Lock>` or runtime-`elem_size` `SlabEngine<Alignment, Lock>`. | types `Slab` / `SlabEngine`; registries `slabs16[]` / `slabs32[]` / `slabs64[]` |
| **(B) Chunk of memory** | One mapped buffer holding a fixed count of those slots | **Block** (`Block<ElemSize, Alignment>` or `RuntimeBlock<Alignment>`, `getBlockCount()`, `reclaimEmptyBlocks()`) |

Secondary collisions: **“block”** also appears in lifetime metadata (`PoolControlBlock`), and **“slot”** / **“item”** / **“buffer”** / **“engine”** can overlap in prose if not kept distinct.

---

## 2. Canonical vocabulary

Canonical stack (top → bottom):

```text
Pool
  └── size-class engine   (Slab<ElemSize, Alignment, Lock>  or  SlabEngine<Alignment, Lock>)
        └── Shard         (per-lock partition; 1 inline shard for NullLock, K lazy shards when thread-safe)
              └── Block / RuntimeBlock   (one mapped chunk: fixed count of slots)
                    └── Slot             (one allocatable cell of the engine’s elem size)
```

Plus: **SlabProxy** for oversized / beyond-ladder allocations (no slot recycling).

### Glossary

| Term | Canonical definition | Rationale |
|------|----------------------|-----------|
| **Pool** | Named allocation **domain**: lifetime / ownership / isolation boundary; routes by footprint + alignment; owns the header protocol; owns size-class engines (+ SlabProxy). | Matches public API and CONCEPTS framing. Not a layout strategy. |
| **Slab** | Size-class **engine** with **compile-time** `ElemSize`: growable container of fixed-size, fixed-alignment **Slots**, partitioned across one or more **Shards** owning **Blocks**. Type: `Slab<ElemSize, Alignment, Lock>`. Used today for alignment-class 32/64 ladders. | Matches Bonwick/kernel “slab cache” sense (the cache, not one page of objects). Do **not** use “slab” for a single mapped chunk. |
| **SlabEngine** | Size-class **engine** with **runtime** `elem_size` (constructor argument), still implementing `ISlab`. Type: `SlabEngine<Alignment, Lock>`. Used today for the alignment-class 16 ladder so all rungs share one concrete type / vtable. Uses `RuntimeBlock<Alignment>`. | Same engine role as `Slab`; geometry is runtime so a ladder is not 16 distinct template specializations. |
| **Shard** | Independent cache-line-aligned lock/Block partition inside a thread-safe size-class engine (`primary_shard_` inline + lazily allocated secondary shards). | Reduces contention within a hot size class; compiles to 1 shard for `NullLock`. |
| **Block** | One contiguous mapped allocation owned by a Shard, divided into a fixed number of Slots. Compile-time geometry: `Block<ElemSize, Alignment>`. Runtime geometry: `RuntimeBlock<Alignment>`. Growth adds Blocks; `trim` / reclaim detaches empty Blocks. | Short, clear in APIs (`getBlockCount`, `reclaimEmptyBlocks`), and pairs cleanly as Pool → engine → Shard → Block → Slot. |
| **Slot** | One allocatable cell inside a Block (exact base required on free). Size is `ElemSize` (`Slab`) or the engine’s runtime `elem_size` (`SlabEngine`). Pool places a hidden header at the slot base and returns `base + header_size` to the user. | Single unambiguous name for the cell unit. |
| **Item** | Backend allocation returned by `ISlab::allocateItem` / freed by `deallocateItem`. For size-class engines, the Item **is** the **slot base**; for `SlabProxy`, a standalone `new[]` base. Not the Pool **user pointer**. | Keeps the `ISlab` Item API clear; use Slot/slot base in slab-layer prose and user pointer at Pool. |
| **SlabProxy** | Backend for large / overflow footprints: each allocate is a standalone system `new[]` (no Block/Slot freemap). Implements `ISlab`. | Clear overflow backend name. |
| **Footprint** | `user_size + header_size` used for class selection — not bare user size. | Avoids off-by-header misestimates. |
| **Alignment class / ladder / size class** | Alignment class (16/32/64) and its discrete `ElemSize` rungs. | Prefer “alignment class” over retired “axis”. |
| **Header** | Pool-owned metadata bytes at the slot base (magic, tag/header width, footprint or compact-8/standard routing hints). | Slab backends never interpret it. |

### Retired informal aliases

| Avoid | Prefer |
|-------|--------|
| “slab” meaning a mapped chunk | **Block** |
| “buffer” / “data block” / “slab buffer” for that chunk | **Block** (prose may say “mapped backing buffer” when referring specifically to the raw `std::byte*`) |
| “engine” alone | Prefer **Slab** / **SlabEngine** (or “size-class engine”) |
| “item” for a user pointer | **slot base** (at `ISlab` / size-class engines) vs **user pointer** (at `Pool`) |

---

## 3. Block vs lifetime “control block”

Disambiguation rule when both appear in one paragraph:

- **Block** (capital B when first introduced) = storage chunk inside a size-class engine (`Block<ElemSize, Alignment>` or `RuntimeBlock<Alignment>`).  
- **control block** / `PoolControlBlock` = lifetime metadata for a Pool (standard `shared_ptr`-style jargon).  
- **`PoolLifetimeToken`** = pin on that control block (`block_refs`) — *not* a storage Block.

---

## 4. Reference conventions

| Term | Location | Convention |
|------|----------|------------|
| **registry index / class index** | `Pool` (`slabs16[i]`, `selectClassIndex`) | Never say “registry slot” (collides with allocatable **Slot**). |
| **arena teardown / arena path** | `Pool` lifetime docs | Means destroying `Pool` before handles/tokens for bulk reclaim; never call `Pool` itself an “arena” (it is not a bump allocator). |
| **`ISlab`** | `spallocator/impl/islab.hpp` | Narrow virtual backend interface (`Slab` / `SlabEngine` / `SlabProxy`). |
| **`SlabEngine`** | `spallocator/impl/slab_engine.hpp` | Runtime-`elem_size` size-class engine; alignment-class 16 ladder in `Pool`. |
| **`retained_mapped_bytes`** | `PoolStats` | Mapped **Block** bytes across size-class engines (not live client use; not `SlabProxy`). |
| **`Block` APIs & members** | `spallocator/impl/block.hpp`, `spallocator/impl/slab.hpp`, `spallocator/impl/slab_engine.hpp` | `Block<ElemSize, Alignment>`, `RuntimeBlock<Alignment>`, `publishBlockBufferLocked`, `getBlockCount`, `getBlockCapacity`, `reclaimEmptyBlocks`, `findBlockForSlot`, `blocks_`, `block_available_map_`, `trimmed_blocks_`, `address_index_`, `total_live_blocks_`. |
| **Block sizing knobs** | `spallocator/impl/block.hpp` / `configure` | `SPALLOCATOR_SLAB_TARGET_BYTES` / `kSlabTargetBytes`, `SPALLOCATOR_SLAB_TARGET_MULTIPLIER` / `kSlabTargetMultiplier` size individual **Blocks**. |
| **`mlvlib` control block** | `mlvlib/lifetime_observer.hpp` | Say `LifetimeObserver` control block when contrasting with `PoolControlBlock`. |
