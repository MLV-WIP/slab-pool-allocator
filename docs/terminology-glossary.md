# Slab-pool-allocator terminology glossary

**Status:** canonical vocabulary for code and docs.

**Scope:** this repository’s Pool / Arena / Slab / Shard / Block / Slot language
(plus secondary Domain / DomainEngine wording).  
**mlvlib:** submodule (SpinLock, LifetimeObserver, helpers) — allocator-adjacent only; no storage vocabulary to rename.

---

## 1. Motivation

Historically **“slab”** was overloaded to mean two different things:

| Sense | Meaning in this codebase | Examples |
|-------|--------------------------|----------|
| **(A) Object / engine** | The growable size-class container — one fixed slot size + alignment, sharded Blocks, freemaps, growth, reclaim. Type: `Slab<Alignment, Lock>` with runtime `elem_size`. | type `Slab`; registries `slabs16[]` / `slabs32[]` / `slabs64[]` / `slabs128[]` |
| **(B) Chunk of memory** | One mapped buffer holding a fixed count of those slots | **Block** (`Block<Alignment>`, `getBlockCount()`, `reclaimEmptyBlocks()`) |

Secondary collisions: **“block”** also appears in lifetime metadata (`PoolControlBlock`), and **“slot”** / **“item”** / **“buffer”** / **“engine”** can overlap in prose if not kept distinct.

---

## 2. Canonical vocabulary

Canonical stack (top → bottom). Lead with the **public** types:

```text
Pool / Arena   (first-class public APIs — production peers)
  └── DomainEngine (impl/, shared) — ladders, routing, headers glue, ISlab registries
        └── Slab<Alignment, Lock>   (size-class engine; runtime elem_size)
              └── Shard             (per-lock partition; 1 inline shard for NullLock, K lazy shards when thread-safe)
                    └── Block       (one mapped chunk: fixed count of slots)
                          └── Slot  (one allocatable cell of the slab’s elem_size)
```

Plus, on **Pool** only: **SlabProxy** for oversized / beyond-ladder allocations (no slot recycling). **Arena** throws `std::out_of_range` above `maxSizeClassUserBytes` (`std::bad_alloc` from its adapters).  
**Domain** is optional prose for “a Pool or an Arena” — not a public type and not above Pool/Arena.

### Glossary

| Term | Canonical definition | Rationale |
|------|----------------------|-----------|
| **Pool** | First-class, production-ready long-lived allocator: many independent namespaces; size-class recycle; **orderly free** (`make_pool_unique<Type>` / `make_pool_shared<Type>` results, leftover `weak_ptr`s, and containers die before the Pool object). The Pool object lives on the stack/scope (`Pool pool;`), or on the heap via `PoolHandle::create()` / `unique_ptr<Pool>`. Allocations live in the Pool’s slabs. | Primary public API. Use-case map: [CONCEPTS — Pool vs Arena use cases](CONCEPTS.md#pool-vs-arena-use-cases). Not a bump allocator; do **not** call Pool an “arena.” |
| **Arena** | First-class, production-ready dispose/reset peer: same `DomainEngine` substrate **without `SlabProxy`** (size-class ladder only; oversized throws); **`dispose` / `reset` / `~Arena`** with tracked `ArenaDeleter`s from `make_arena_unique<Type>` / `make_arena_shared<Type>` that may still exist after dispose (`!alive` / stale epoch → skip `~T` and free). Callers must quiesce every Arena call that touches `engine_`: allocate, free (`deallocate` / `try_deallocate`), factories, live-handle destruction, `trim()`, `stats()`, `live_allocation_count()`, `isThreadSafe()`, and `lockPolicyName()` before phase end. Destroying leftover handles after that quiescent phase end is rescued; concurrent leftover drop during phase end is undefined. `make_arena_shared` payloads derived from `std::enable_shared_from_this` must be destroyed while the Arena is still live; leftover handles of those types can leak the heap control block. Using the objects after dispose is invalid. The Arena object lives on the stack/scope (`Arena arena;`), or on the heap as `unique_ptr<Arena>` / `new Arena`. Allocations live in the Arena’s slabs. | Peer to Pool; not BumpArena (deferred). Configurable ladder caps = follow-on. |
| **Domain** | Optional docs shorthand for “a Pool or an Arena.” Not a public C++ type. | Umbrella wording only — do not elevate above Pool/Arena. |
| **DomainEngine** | Shared `impl/` engine under Pool and Arena: ladders, class selection, header protocol, `ISlab` registries. Pool enables `SlabProxy`; Arena disables it. | Callers construct **Pool** or **Arena**, not `DomainEngine`. |
| **Slab** | Size-class **engine**: growable container of fixed-size, fixed-alignment **Slots**, partitioned across one or more **Shards** owning **Blocks**. Type: `Slab<Alignment, Lock>` with **runtime** `elem_size` (constructor argument) so each alignment ladder shares one concrete type / vtable. Implements `ISlab`. | Matches Bonwick/kernel “slab cache” sense (the cache, not one page of objects). Do **not** use “slab” for a single mapped chunk. |
| **Shard** | Independent cache-line-aligned lock/Block partition inside a thread-safe `Slab` (`primary_shard_` inline + lazily allocated secondary shards). | Reduces contention within a hot size class; compiles to 1 shard for `NullLock`. |
| **Block** | One contiguous mapped allocation owned by a Shard, divided into a fixed number of Slots. Type: `Block<Alignment>` (runtime `elem_size` / slot count; freemap capacity sized for worst-case slots at that alignment). Growth adds Blocks; `trim` / reclaim detaches empty Blocks. | Short, clear in APIs (`getBlockCount`, `reclaimEmptyBlocks`); stack reads Pool\|Arena → Slab → Shard → Block → Slot. |
| **Slot** | One allocatable cell inside a Block (exact base required on free). Size is the owning Slab’s runtime `elem_size`. Pool places a hidden header at the slot base and returns `base + header_size` to the user. | Single unambiguous name for the cell unit. |
| **Item** | Backend allocation returned by `ISlab::allocateItem` / freed by `deallocateItem`. For `Slab`, the Item **is** the **slot base**; for `SlabProxy`, a standalone `new[]` base. Not the Pool **user pointer**. | Keeps the `ISlab` Item API clear; use Slot/slot base in slab-layer prose and user pointer at Pool. |
| **SlabProxy** | Pool-only backend for large / overflow footprints (Arena throws `std::out_of_range` instead): each allocate is a standalone system `new[]` (no Block/Slot freemap). Implements `ISlab`. | Clear overflow backend name. |
| **Footprint** | `user_size + header_size` used for class selection — not bare user size. | Avoids off-by-header misestimates. |
| **Alignment class / ladder / size class** | Alignment class (16/32/64/128) and its discrete `ElemSize` rungs (128 has 15 rungs). | Prefer “alignment class” over retired “axis”. |
| **Header** | Pool-owned metadata bytes at the slot base (magic, tag/header width, footprint or compact-8/standard routing hints). | Slab backends never interpret it. |

### Retired informal aliases

| Avoid | Prefer |
|-------|--------|
| “slab” meaning a mapped chunk | **Block** |
| “buffer” / “data block” / “slab buffer” for that chunk | **Block** (prose may say “mapped backing buffer” when referring specifically to the raw `std::byte*`) |
| “engine” alone | Prefer **Slab** (or “size-class Slab”) |
| “item” for a user pointer | **slot base** (at `ISlab` / `Slab`) vs **user pointer** (at `Pool`) |

---

## 3. Block vs lifetime “control block”

Disambiguation rule when both appear in one paragraph:

- **Block** (capital B when first introduced) = storage chunk inside a Slab (`Block<Alignment>`).  
- **control block** / `PoolControlBlock` / `ArenaControlBlock` = lifetime metadata for a Pool or Arena (standard `shared_ptr`-style jargon).  
- **`PoolLifetimeToken`** / **`ArenaLifetimeToken`** = pin on that control block (`block_refs`; Arena also captures **epoch**) — *not* a storage Block.

---

## 4. Reference conventions

| Term | Location | Convention |
|------|----------|------------|
| **registry index / class index** | `impl::DomainEngine` (`slabs16[i]`, `selectClassIndex`) | Never say “registry slot” (collides with allocatable **Slot**). |
| **arena teardown / dispose** | `Arena` (not Pool) | Quiesce every Arena call that touches `engine_`: allocate, free (`deallocate` / `try_deallocate`), factories, live-handle destruction, `trim()`, `stats()`, `live_allocation_count()`, `isThreadSafe()`, and `lockPolicyName()`, then bulk reclaim via `dispose` / `~Arena` / `reset`+epoch. Outstanding `make_arena_unique<Type>` / `make_arena_shared<Type>` results no-op after that quiescent phase end. Concurrent leftover drop during phase end is undefined. `make_arena_shared` payloads derived from `std::enable_shared_from_this` must be destroyed while the Arena is still live. Pool death order is `make_pool_unique<Type>` / `make_pool_shared<Type>` results (and leftover `weak_ptr`s) first, then the Pool object. Never call `Pool` itself an “arena.” |
| **BumpArena** | Deferred peer | Monotonic cursor / region (solver need B); **not** this slab-backed `Arena`. |
| **`ISlab`** | `spallocator/impl/islab.hpp` | Narrow virtual backend interface (`Slab` / `SlabProxy`). |
| **`Slab`** | `spallocator/impl/slab.hpp` | Runtime-`elem_size` size-class engine (`Slab<Alignment, Lock>`); all four ladders (16 / 32 / 64 / 128) on Pool and Arena. |
| **`retained_mapped_bytes`** | `PoolStats` | Mapped **Block** bytes across size-class Slabs (not live client use; not `SlabProxy`). |
| **`Block` APIs & members** | `spallocator/impl/block.hpp`, `spallocator/impl/slab.hpp` | `Block<Alignment>`, `publishBlockBufferLocked`, `getBlockCount`, `getBlockCapacity`, `reclaimEmptyBlocks`, `findBlockForSlot`, `blocks_`, `block_available_map_`, `trimmed_blocks_`, `address_index_`, `total_live_blocks_`. |
| **Block sizing knobs** | `spallocator/impl/block.hpp` / `configure` | `SPALLOCATOR_SLAB_TARGET_BYTES` / `kSlabTargetBytes`, `SPALLOCATOR_SLAB_TARGET_MULTIPLIER` / `kSlabTargetMultiplier` size individual **Blocks**. |
| **`mlvlib` control block** | `mlvlib/lifetimeobserver.hpp` | Say `LifetimeObserver` control block when contrasting with `PoolControlBlock`. |
