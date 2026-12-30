# Implementation Guide

Architecture, invariants, design trade-offs, and production readiness for
engineers integrating or extending the allocator.

| Doc | Role |
|-----|------|
| [API.md](API.md) | Contracts, parameters, snippets |
| [CONCEPTS.md](CONCEPTS.md) | Learning / conceptual narrative (pool ≠ slab) |
| [terminology-glossary.md](terminology-glossary.md) | Locked Pool / Arena → Slab → Block → Slot vocabulary |
| [allocator-comparison-matrix.md](allocator-comparison-matrix.md) | Research note: landscape features / techniques / fit (not a backlog) |
| This file | How the pieces are built and why |
| [README](../README.md) | Build, test, demos |
| [SpinLock Analysis](../mlvlib/docs/deepdive/SpinLock_Analysis.md) | Lock correctness deep dive (mlvlib) |

**Audience:** production correctness first. Explanations stay precise so the same
code remains readable for teaching — without soft-pedaling limits.

**Pool / Arena ≠ Slab:** **Pool** and **Arena** are the allocation domains
(lifetime, routing, isolation). A **Slab** is the size-class engine (fixed-size
**Slot** storage in zero or more **Blocks**) those domains route into. Pool
keeps `SlabProxy` for oversized requests; Arena is size-class only. Keep those
responsibilities distinct while reading below. See
[terminology-glossary.md](terminology-glossary.md).

---

## Table of contents

- [How to read](#how-to-read)
- [Component map](#component-map)
- [Memory layout](#memory-layout)
- [Alignment design](#alignment-design)
- [Request lifecycle (hot & cold paths)](#request-lifecycle-hot--cold-paths)
- [Pool routing & registries](#pool-routing--registries)
- [Slab strategy](#slab-strategy)
- [Bitset tracking](#bitset-tracking)
- [Address lookup](#address-lookup)
- [Trim and RSS](#trim-and-rss)
- [Smart pointers (design)](#smart-pointers-design)
- [Pool lifetime (ControlBlock & PoolHandle)](#pool-lifetime-controlblock--poolhandle)
- [LifetimeObserver (design)](#lifetimeobserver-design)
- [Thread safety & lock ordering](#thread-safety--lock-ordering)
- [SpinLock (design summary)](#spinlock-design-summary)
- [Performance](#performance)
- [Debugging & sanitizers](#debugging--sanitizers)
- [Known limits & readiness](#known-limits--readiness)
- [Future work](#future-work)
- [Demos & tests](#demos--tests)

---

## How to read

1. **Component map** — who owns what (Pool / Arena vs slab)  
2. **Memory layout** + **Alignment design** — header protocol and alignment classes  
3. **Request lifecycle** — one numeric alloc/free walkthrough  
4. **Pool routing** / **Slab strategy** / **bitsets** / **address lookup** — internals  
5. **Trim**, **smart pointers**, **LifetimeObserver**, **locks** as needed  
6. **Performance**, **debugging**, **future work** when optimizing or hardening  

Skip to [API.md](API.md) for call signatures; use [CONCEPTS.md](CONCEPTS.md) when
you need the “why Pool / Arena / slabs” story without code structure.

---

## Component map

```
          ┌──────────────────────────────┐     ┌──────────────────────────────┐
          │  Pool — orderly domain       │     │  Arena — dispose / reset     │
          │  (header protocol, routing)  │     │  (size-class only; no Proxy) │
          └──────────────┬───────────────┘     └──────────────┬───────────────┘
                         │  DomainEngine                      │
                         └────────────────┬───────────────────┘
                 ┌────────────────────────┼────────────────────────┐
                 ▼                        ▼                        ▼
           Slab<16,Lock>            Slab<32|64|128,Lock>     SlabProxy (Pool only)
           (slabs16)                (slabs32/64/128)         (>class max → ::new[])
                 │                        │
                 ├── primary_shard_ (Shard 0 inline, cache-line-aligned when thread-safe)
                 └── shard_dir_     (Shards 1..K-1, created on first use by a thread whose hint is nonzero; omitted for NullLock)
                       └── Shard:
                             ├── Lock (default mlvlib::SpinLock; or std::mutex / NullLock)
                             ├── blocks_  (Block<Alignment>; durable indices; trimmed shells)
                             ├── alloc_cursor_{block,slot}_, live_allocs_, next_block_generation_
                             ├── DynBitset block_available_map_ (word/CTZ scan across Blocks)
                             ├── trimmed_blocks_  (O(1) refill list for trimmed shells)
                             └── address_index_   (lazy-sorted flat unhinted lookup)

  Pool helpers ──► PoolLifetimeToken / PoolHandle / Pool*
  Arena helpers ──► ArenaLifetimeToken / ArenaDeleter (alive + epoch)
  LifetimeObserver (stand-alone in mlvlib; not part of Pool or Arena)
```

| Layer | Responsibility |
|-------|----------------|
| **`Pool`** | Orderly allocation *domain*: construct/destroy as a unit, isolate tenants, lock-free LUT routing by footprint + alignment, write/validate the allocation header (compact-8 or 16B+ routing hints), `trim` / accounting |
| **`Arena`** | Phase allocation *domain*: same `DomainEngine` without `SlabProxy`; `dispose` / `reset`+epoch; tracked `ArenaDeleter`s may outlive the Arena object |
| **`DomainEngine`** | Shared `impl/` under both façades (ladders, class selection, header protocol). Pool enables Proxy; Arena disables it |
| **`Slab`** | Size-class *engine* (`Slab<Alignment, Lock>`): **runtime** `elem_size` so each ladder shares one concrete type / vtable. Partitions **Blocks** across `K` cache-line-aligned **Shards** (`K = 1` for `NullLock`). |
| **`Block`** | Single backing chunk (`spallocator/impl/block.hpp`): RAII aligned buffer (`nullptr` when trimmed), 16-bit `generation_`, `live_count_`, and freemap sized for worst-case slots at `Alignment` |
| **`SlabProxy`** | Same `ISlab` interface; system `new[]` / `delete[]` for oversized Pool requests (no Block/Slot freemap or retention; tracks `live_allocs_` under a dedicated `live_lock_`). Not installed on Arena |
| **Smart pointers** | Pool: `PoolDeleter` / `allocate_shared`. Arena: `ArenaDeleter` + `ArenaLifetimeToken` (typed RAII) |
| **`LifetimeObserver`** | Independent of Pool / Arena / slab (`mlvlib`) |

Destroying a `Pool` or disposing an `Arena` drops that domain’s backends (each
Slab’s Shards free live backing buffers via `~Block`). Speeding up 64-byte churn
is primarily a slab/block concern; naming “memory for this domain” is a Pool or
Arena concern.
Background: [CONCEPTS.md](CONCEPTS.md#what-is-a-pool-and-why-use-one).

`ISlab` is the narrow virtual interface (`allocateItem` / `deallocateItem` /
reclaim / accounting) that lets `Pool` treat `Slab` and `SlabProxy` uniformly
after routing, while keeping `Pool` non-templated even when backends are
parameterized by `Lock`. Each alignment ladder uses one `Slab<Alignment, Lock>`
type so mixed-size traffic within that ladder is monomorphic at the vtable.

---

## Memory layout

Every `Pool::allocate(N, alignment)` reserves a **header** in front of the user
payload. The pointer returned to the caller is past that header; free reads
metadata behind it. The **slab** (or `SlabProxy`) only ever sees the **slot
base**; the pool is responsible for the header protocol (`spallocator/impl/alloc_header.hpp`).

```
Case 1a — Compact-8 header (header_size = 8, request align 4 or 8 in slabs16; O(1) routed):

  slot base                                                    user pointer
  │                                                            │
  ▼                                                            ▼
┌──────────────┬─────────┬────────────────────────┬───────────────────────────┬──────────────────┐
│ block_gen    │ magic   │ 0x80 | class_index     │ (block_idx<<12)|slot_idx  │ payload (N B)    │
│ (uint16/2B)  │ (1 B)   │ (1 B, 0x80..0x8F)      │ (uint32 / 4 B)            │                  │
└──────────────┴─────────┴────────────────────────┴───────────────────────────┴──────────────────┘
  −8…−7          −6        −5                       −4…−1

Case 1b — Fallback unhinted 8-byte header (header_size = 8, SlabProxy large align 4/8
          or custom builds exceeding 20-bit block_index / 12-bit slot_index):

  slot base                                                    user pointer
  │                                                            │
  ▼                                                            ▼
┌──────────┬─────────┬──────────────┬─────────────────┬──────────────────┐
│ pad (2B) │ magic   │ header_size  │ alloc_size      │ payload (N B)    │
│ (0)      │ (1 B)   │ (1 B, = 8)   │ (uint32 / 4 B)  │                  │
└──────────┴─────────┴──────────────┴─────────────────┴──────────────────┘
  −8…−7      −6        −5             −4…−1

Case 2 — Standard header_size ≥ 16 (default align 16, or 32/64/128; naturally-aligned routing hints):

  slot base                                                                          user pointer
  │                                                                                  │
  ▼                                                                                  ▼
┌───────┬─────────────┬────────────┬────────────┬───────────┬───────┬─────────┬────────────┬──────────────┐
│ pad*  │ block_index │ slot_index │ class_idx  │ block_gen │ magic │ tag     │ alloc_size │ payload (NB) │
│       │ (uint32/4B) │ (uint16/2B)│ (u16/2B)   │ (u16/2B)  │ (1 B) │ (1 B)   │ (u32/4 B)  │              │
└───────┴─────────────┴────────────┴────────────┴───────────┴───────┴─────────┴────────────┴──────────────┘
          −16…−13       −12…−11      −10…−9       −8…−7       −6      −5        −4…−1
  (*pad is 0 B for align 16, 16 B for align 32, 48 B for align 64, 112 B for align 128)
```

#### Header tag byte (`user_ptr − 5`)

**Locked choice:** keep the long-standing **unpacked** physical-width tag
(`8` / `16` / `32` / `64` as the literal byte) and extend it for align-128 with
sentinel **`0x90`** (`kStandardHeader128Tag`). Write via `encodeHeaderSizeTag`;
free via `decodeHeaderSizeTag` / `isValidStandardHeaderSizeTag`
(`spallocator/impl/alloc_header.hpp`).

**Why not store literal `128`?** Physical width for align-128 is 128 bytes, but
byte value `128 == 0x80`, which is already `kCompactHeader8Flag` (the compact-8
band is `0x80..0x8F`). A literal width tag would be indistinguishable from
compact-8. The sentinel sits just above that band and maps back to width 128 on
decode; `hdr.header_size` and Proxy free still see physical **128**.

**Why not a denser packed tag?** A packed layout/alignment-id encoding was
tried on the align-128 spike and abandoned: it complicated the free hot path
for little gain once measured against this L1-shaped scheme. Unpacked + one
sentinel stays closest to the existing 8/16/32/64 decode and is the locked
product encoding.

| Kind | Tag byte | Physical width | Alignment class |
|------|----------|----------------:|----------------:|
| Compact-8 | `0x80..0x8F` (`0x80 \| class_index`) | 8 | 16 |
| Standard | literal `8` / `16` / `32` / `64` | = tag | `max(16, tag)` for 8/16; else = tag |
| Standard align-128 | `0x90` (`kStandardHeader128Tag`) | **128** | 128 |

Invalid tags fail closed. Compact-8 is detected as `(tag & 0xF0) == 0x80` before
standard-width membership.

| Offset from user ptr | Type | Present when | Meaning |
|----------------------|------|--------------|---------|
| `−4 … −1` | `uint32_t` | Compact-8 (`0x80..0x8F`) | Bit-packed `(block_index << 12) | slot_index` (20-bit `block_index`, 12-bit `slot_index`); O(1) routed free without widening the 8-byte header |
| `−4 … −1` | `uint32_t` | Fallback 8B or `header_size ≥ 16` | Footprint `alloc_size = N + header_size` (validated on free; selects backend on fallback 8B) |
| `−5` | `uint8_t` | All | Header tag (compact band, literal width, or `0x90`→128; see table above) |
| `−6` | `uint8_t` | All | `kAllocMagic`; validated then cleared on free |
| `−8 … −7` | `uint16_t` | Compact-8 or `header_size ≥ 16` | `block_generation` (non-zero for live `Slab` Blocks; `0` for `SlabProxy`) |
| `−10 … −9` | `uint16_t` | `header_size ≥ 16` | `class_index` (`0 … 15` for size-class ladder, or `kHeaderLargeClassIndex = 0xFFFF` for `SlabProxy`; direct O(1) slab dispatch on free without re-running `selectClassIndex`) |
| `−12 … −11` | `uint16_t` | `header_size ≥ 16` | `slot_index` within the owning `Block` (`0 … slots_per_block − 1`) |
| `−16 … −13` | `uint32_t` | `header_size ≥ 16` | Encoded `block_index` (`(local_idx << shard_bits) | shard_id`; `kInvalidBlockIndex = UINT32_MAX` for `SlabProxy`) |
| `−header_size … −17` | padding | `header_size ≥ 32` | Leading alignment padding so the user pointer meets `alignment` |

Every multi-byte field is naturally aligned relative to the aligned user
pointer (`uint32_t` at −4 and −16; `uint16_t` at −8, −10, −12). On `align ≤ 8`
size-class allocations (`slabs16`), the compact-8 encoding preserves the 8-byte
header while still delivering O(1) direct slab and slot routing; only `SlabProxy`
overflows (or extreme custom builds where `block_index >= 2^20` or
`slot_index >= 2^12`) fall back to the unhinted 8-byte layout.

### Division of labor

| Step | Actor |
|------|--------|
| Choose class / allocate raw slot of `alloc_size` bytes; return `{slot_base, block_index, slot_index, block_generation}` | `Slab` (or `SlabProxy` with sentinel hints) |
| Write magic, tag/header width, `alloc_size` / routing hints via `detail::writeAllocHeader`; return `slot_base + header_size` | `DomainEngine` |
| On free: validate & invalidate header via `detail::decodeAndInvalidateAllocHeader`, recover `slot_base` and hints (restore via `detail::restoreAllocHeaderOnFailure` on slab throw) | `DomainEngine` |
| Validate hints (or fall back to unhinted shard/address lookup), verify exact slot + occupied bit, clear bit / `delete[]` | `Slab` or `SlabProxy` |

The slab never interprets the header. That keeps storage backends simple and
puts all “pointer looks like a pool allocation” policy in one place.

### Free validation (pool)

Before trusting the header (fail closed; read only the fixed bytes immediately
behind the user pointer — do not scan neighboring memory to invent ownership):

1. Tag byte (`−5`) is compact-8 (`0x80..0x8F`) or a valid standard width tag
   (`8` / `16` / `32` / `64`, or `0x90` → physical 128); anything else fails closed  
2. Magic equals `kAllocMagic`  
3. For standard headers: footprint in a plausible range
   (`header_size ≤ alloc_size ≤ kMaxAllocationBytes + max align`) and
   `class_index` valid (`<` ladder count for that alignment class, or
   `kHeaderLargeClassIndex` when `header_size ≥ 16`)  
4. Recovered slot base (`user_ptr − header_size`) is aligned to the alignment
   class (`16` for width 8/16; else the physical width, including 128)  
5. For compact-8 and standard `header_size ≥ 16` headers, `DomainEngine` reads
   `(block_index, slot_index, block_generation, class_index)`, dispatches
   directly via `resolve_slab_by_index(class_index, alignment_class)` into
   `slabs16` / `slabs32` / `slabs64` / `slabs128` (or `large_slab`), and passes
   the hints to `ISlab::deallocateItem(...)` for an **O(1) indexed** freemap
   path (decoding `(shard_id, local_idx)` from `block_index`, checking
   generation and O(1) geometry `item == blk.slotAddress(slot_index)`). Partial
   hints, hints from an earlier Block generation, and hints that fail these
   checks are rejected (`std::invalid_argument`) without falling back. This is
   best-effort misuse detection: a stale free after the Slot is reused
   releases the new owner's Slot, a foreign pointer can fault on the header
   read, and `SlabProxy` ignores hints.

Then clear magic (and hints), ASan-poison the header, resolve the backend
(lock-free), and call `slab->deallocateItem(...)`. If the slab throws (for
example, a forged header pointing into an occupied slot of another Block),
`DomainEngine::deallocate_live` restores the saved header (`detail::SavedAllocHeader` +
`detail::AsanHeaderState`, zero bytes of extra state in non-ASan builds) via
`detail::restoreAllocHeaderOnFailure` before failing so a live allocation is
not silently corrupted. Fallback unhinted 8-byte headers pass sentinel hints
(`kInvalidBlockIndex, 0, 0`) and take the unhinted address-search path.

Failures:

| API | Behavior |
|-----|----------|
| `Pool::deallocate` | Throws `std::invalid_argument` |
| `Pool::try_deallocate` | Returns `false` (including after failed slab free) |
| `PoolDeleter` / `PoolAllocator::deallocate` | `noexcept` → **`std::abort()`** on failure while the Pool is live; leftover free after `~Pool` is undefined behavior |

Clearing magic on a successful free turns a second free of the same user
pointer into a magic mismatch (double-free detection at the pool layer). Slab
interior-pointer checks remain a second line of defense.

Under AddressSanitizer (`SPALLOCATOR_HAS_ASAN`), `detail::writeAllocHeader`
unpoisons `[slot_base, slot_base + alloc_size)` (handling mixed 16-byte /
compact-8 reuse of the same `slabs16` slot), and free poisons the header region
after invalidating it. Free briefly unpoisons a fixed peek window via
`detail::AsanHeaderState` so double-free / corrupt-header checks can run
without ASan aborting first, then restores the exact prior poison state if the
peek or slab free fails.

### Overhead intuition

| User N | Align | Header | Footprint | Typical class | Header / N |
|--------|-------|--------|-----------|---------------|------------|
| 128 | 16 (default) | 16 | 144 | 192B | 12.5% |
| 100 | 16 (default) | 16 | 116 | 128B | 16% |
| 16 | 16 (default) | 16 | 32 | 32B | 100% |
| 128 | 8 | 8 | 136 | 192B | ~6% |
| 64 | 64 | 64 | 128 | 128B (alignment class 64) | 100% |
| 64 | 128 | 128 | 192 | 192B (alignment class 128) | 200% |

Tiny objects pay a higher relative header tax; that is expected. Bitset and
class waste are additional — always reason in footprints when estimating.

### Design rationale

Storing size and header width with the pointer matches `delete`, avoids
size-mismatch bugs, and supports variable alignment without pointer tagging.

| Alternative | Why not (here) |
|-------------|----------------|
| Size argument on free | Easy to pass wrong size; diverges from `delete` |
| Pointer tagging | Steals bits; fights high alignment and sanitizers |
| Side size table | Extra indirection and lifetime coupling |

---

## Alignment design

Alignment is both a **user contract** (`allocate`’s second argument /
`alignof(T)` from factories) and a **routing key** into an alignment-class size ladder.

| Rule | Detail |
|------|--------|
| Default | `alignment = kDefaultAlignment` (`__STDCPP_DEFAULT_NEW_ALIGNMENT__`, typically **16**) |
| Allowed | Raw `allocate`: power of two in `[4, 128]`; else `invalid_argument` in **all** builds (including release). Typed factories / `PoolAllocator` / `ArenaAllocator` raise `alignof(T)` of 1 or 2 to `kMinAlignment`. |
| Header width | `header_size = max(8, alignment)` |
| Native alignment class | `nativeAlignmentClass`: 4/8/16 → **16**; 32 → 32; 64 → 64; 128 → 128 |
| Storage | `Slab<Alignment, Lock>` per alignment ladder (runtime elem_size per rung) |
| High-align ladders | 32/64/128 engines installed eagerly; Blocks may map on first use (128 stays cold — no first-block prealloc) |
| Over alignment-class max | Pool: `SlabProxy` with `align_val_t{max(cache_line, request)}` (`mlvlib::hardware_destructive_interference_size`). Arena: `std::out_of_range` above `maxSizeClassUserBytes` (`std::bad_alloc` from its adapters) |
| Factories | `static_assert(alignof(T) ≤ kMaxAlignment)` (`128`); align 1/2 raised to 4 |

Non-power-of-two values in range (for example 12) are rejected even in release:
header/alignment-class math assumes power-of-two alignment.

### Why compound keys?

High-align requests must not share a native-16 slot layout with a narrower
header story. If a 64-align object lived in an alignment-class-16 128B slot with only an
8-byte header, free could not recover a consistent alignment class from `header_size`, and
slot bases would not guarantee the user’s alignment. Separate
`Slab<Alignment, Lock>` instances keep:

- slot stride = `ElemSize` (multiple of `Alignment`)  
- freemap bit ↔ exact slot base  
- `header_size` recoverable as 8/16/32/64/128 and mapped back to an alignment class  

### Alignment ladders

```
Alignment class 16 (eager): 16 … 4096
Alignment class 32:  32 … 8192
Alignment class 64:  64 … 16384
Alignment class 128: 128 … 24576 (15 rungs; footprints above → SlabProxy on Pool, throw on Arena)
```

Request align 4/8 **over-aligns** into alignment class 16 (slots are at least 16-aligned).
That is intentional: one hot ladder for the common case; pay for 32/64/128 only on
first use.

**Examples:**

| Call | Header | Footprint | Path |
|------|--------|-----------|------|
| `allocate(64)` | 16 | 80 | 96B class, alignment class 16 |
| `allocate(64, 8)` | 8 | 72 | 96B class, alignment class 16 |
| `allocate(64, 64)` | 64 | 128 | 128B class, alignment class 64 |
| `allocate(64, 128)` | 128 | 192 | 192B class, alignment class 128 |

### Ladder and prealloc sizing (empirical context)

Empirical allocator studies (classic Zorn/Grunwald through Costa/Matias and
Zhou et al. ASPLOS 2024 on TCMalloc fleets) repeat a few stable patterns:

1. **Allocation count** is dominated by small objects (often medians well under
   100 B; warehouse fleets: objects <1 KiB can be ~98% of *count*).
2. **Memory volume** is dominated by fewer larger objects (multi-KiB and above).
3. Most objects **die young**; real programs mix ramps, peaks, and plateaus
   rather than Poisson arrivals.
4. A small set of distinct sizes often accounts for most of the call rate
   (classic result: top ~10 sizes ~90% of allocs in some C workloads).

General-purpose mallocs (jemalloc, TCMalloc, ...) respond with many fine size
classes in the small regime and a separate large/page path. That density is
tuned for a *process-global* heap with fleet-wide histograms. This library is a
**named domain** allocator: a jemalloc-shaped geometric ladder on the hot alignment class,
then `SlabProxy` for overflow, is intentional - not a goal to match TCMalloc's
~60-90 classes.

**How the shipped ladders fit those patterns**

| Choice | Rationale |
|--------|-----------|
| Alignment-class-16 rungs through **4096** | Covers small/medium count-dominated traffic for default / native-class traffic |
| Proxy beyond alignment-class max | Large *volume* should not force every multi-KiB size through slot freemaps |
| Default prealloc: alignment class <=16 and `ElemSize` <= **256** | Warm cold RSS where call rate concentrates; leave 384-1024 first-touch unless raised |
| High-align alignment classes not pre-warmed by default | High-align traffic is rare vs the mass of the size distribution |

Always reason in **footprint** (user + header), not bare user size. Default
`allocate(16)` lands in the **32** class (footprint 32 with a 16-byte header),
so the **16** rung is often cold for typical payloads — that is header math,
not a missing research size. Explicit `allocate(N, 8)` can still hit the 16B
rung for small `N`.

**Fine-tuning guidance (measure first)**

- Do **not** densify toward TCMalloc's class count without a histogram of *this*
  pool's clients: more rungs cut internal waste but raise empty-class RSS and
  engine count.
- If adjusting spacing, bias the **bottom** of alignment class 16 (systematic round-up
  cliffs in the <=128 B user / <=~136 B footprint band), not the rare large end.
- Raising `kPreallocateMaxElemSize` toward 512 or 1024 (still alignment class 16) trades
  construct RSS for fewer first-mmap stalls on cold <1 KiB classes; lowering
  toward 128 only if those mid rungs stay unused.
- Raising `kPreallocateMaxAlignment` to 32/64 is usually unjustified by size-
  distribution research alone.
- Block packing (`kSlabTargetBytes` / multiplier — sizes **Blocks**) is a
  separate RSS/growth knob from ladder spacing; tune it from multi-Block
  peak/live-set behavior, not from malloc size-class papers.

Without a client size histogram (or future per-class `PoolStats`), treat ladder
edits as speculative. Configure knobs above are the low-risk experiments.

---

## Request lifecycle (hot & cold paths)

This section traces every layer (`Pool` → `DomainEngine` → `ISlab` → `Slab` → `Block` /
`SlotFreemap`, plus `SlabProxy`) through **allocate** and **deallocate**,
calling out lock boundaries and asymptotic cost at each step. `Pool` forwards
to `impl::DomainEngine`, and `Arena` shares the same size-class paths.

### At-a-glance path matrix

| Operation & Path | Trigger | Lock held? | Lookup / scan cost | OS heap call? |
|---|---|---|---|---|
| **Alloc — Hot** (cursor hit) | Warm `Shard`, cursor `Block` & `Slot` free | `shard.lock` (brief; `try_lock` + hop if MT sharded) | **O(1)** bit test + set | No |
| **Alloc — Warm** (same Block scan) | Cursor `Slot` occupied, same `Block` has free slot | `shard.lock` | **O(slots / 64)** (`SlotFreemap` CTZ) | No |
| **Alloc — Warm** (other Block scan) | Cursor `Block` full, another `Block` available in Shard | `shard.lock` | **O(blocks / 64)** (`DynBitset` CTZ) + **O(slots / 64)** | No |
| **Alloc — Cold A** (refill / grow) | All live `Block`s in target Shard full (or first touch) | **Released** during `new[]`; re-acquired to publish | **O(1)** amortized shell pop / vector append + **O(1)** `address_index_` append | Yes (`allocateRawBuffer` **outside** lock) |
| **Alloc — Cold B** (oversized, Pool only; Arena throws) | `alloc_size` > alignment-class max | `SlabProxy::live_lock_` (brief accounting) | **O(1)** routing (`selectClassIndex`) | Yes (`operator new[]` **outside** lock) |
| **Dealloc — Hot** (`align ≥ 16` or compact-8 `slabs16`) | Routed header (`header_size ≥ 16` or compact-8 `0x80..0x8F`) with valid hints | `shard.lock` (brief) | **O(1)** direct shard + array index + geometry verify; **0 address-index lookups, 0 division** | No |
| **Dealloc — Cold A1** (unhinted, 1 Block) | Direct unhinted `Slab` call or fallback 8B header; `m == 1` in Shard | `shard.lock` | **O(1)** single-Block range check + `offset / ElemSize` | No |
| **Dealloc — Cold A2** (unhinted, `m > 1`) | Direct unhinted `Slab` call or fallback 8B header; `m > 1` in Shard | `shard.lock` | **O(log m)** contiguous binary search over `address_index_` (lazy `std::sort` once if grown out-of-order) + `offset / ElemSize` | No |
| **Dealloc — Cold B** (oversized) | Footprint > alignment-class max | `SlabProxy::live_lock_` (brief accounting) | **O(1)** routing | Yes (`operator delete[]` **outside** lock) |

*(Here `m` = number of live `Block`s in that `Shard`, `blocks` = durable
`shard.blocks_.size()` capacity including trimmed shells, `slots` =
`slots_per_block`, and `64` = bits per `uint64_t` freemap word.)*

---

### Allocate — Hot path (`Pool::allocate(100)`, default align 16)

1. **`DomainEngine::allocate` — validate & classify (unlocked, O(1)):**
   - Reject `item_size > kMaxAllocationBytes` (`std::out_of_range`) and
     non-power-of-two or out-of-range alignment (`std::invalid_argument`) in all
     builds.
   - Compute `header_size = max(8, alignment)` (`16`),
     `alloc_size = item_size + header_size` (`116`), and
     `alignment_class = nativeAlignmentClass(alignment)` (`16`).
2. **`DomainEngine::resolve_slab_by_index` — lock-free routing (unlocked, O(1)):**
   - `selectClassIndex(116, 16)` indexes the 256-byte `constexpr` lookup table
     `detail::kClassIndexLut` (`(alloc_size - 1) >> 4`) in a single load to
     return the `128B` rung index (all four ladders resolve via
     `kClassIndexLut` with a single shift).
   - Reads `slabs16[index].get()`. Every `std::unique_ptr<ISlab>` entry is
     installed once in `DomainEngine::init_slabs` and never replaced or nulled, so **no Pool lock
     exists or is acquired**. Each ladder’s rungs are `Slab<Alignment, Lock>`
     instances (runtime `elem_size`; one type per ladder).
   - Calls virtual `ISlab::allocateItem(alloc_size, alignment)` (one vtable dispatch;
     monomorphic across rungs of the same alignment class).
3. **Size-class `allocateItem` — size check & shard acquire (O(1)):**
   - Checks `size <=` the engine’s elem size unlocked (throws
     `std::invalid_argument` on misuse in all builds).
   - Each thread gets a preferred shard hint (`detail::currentThreadShardHint()`)
     from a round-robin counter, so the main thread starts on shard 0. The hint
     adapts when contention moves the thread to another shard.
   - **Single-threaded / unsharded fast path:** if `!kCanShard` (`NullLock`), or
     the hint is 0 and no secondary shards exist yet
     (`shard_dir_.secondary_shards == nullptr`), acquires `primary_shard_.lock`
     directly (compiles away for `NullLock`).
   - **Multi-threaded sharded path (`kCanShard`):** maps the hint to
     `shard_id ∈ [0, K)`, creating the secondary shards on the first nonzero
     hint, and calls `try_lock()`. If contended, hops via `allocateContended()`
     across up to `kMaxHopProbes` (8) shards.
4. **`Slab::tryAllocateInShardLocked` — Block selection (under `shard.lock`):**
   - Reads `nblocks = shard.blocks_.size()`. If `0`, returns empty → Cold Path A.
   - Resumes at next-fit cursor `(shard.alloc_cursor_block_, shard.alloc_cursor_slot_)`.
   - **Hot check (O(1)):** tests `blk.hasFree()` on the cursor Block. If it is
     live and has at least one free Slot, skips straight to
     `allocateSlotFromBlockLocked`.
   - **Warm fallback (`findAvailableBlockLocked`, O(blocks / 64)):** if the
     cursor Block is full (or trimmed), scans `shard.block_available_map_`
     forward from `local_idx + 1` and wraps `[0, local_idx)` using word-level
     `DynBitset::find_next_set()` (`std::countr_zero` skips 64 full/trimmed
     Blocks per word). Resets `slot_start = 0`. If no bit is set, returns empty
     → Cold Path A.
5. **`Slab::allocateSlotFromBlockLocked` / `Block::allocateSlot(slot_start)` — Slot acquisition (under `shard.lock`):**
   - **Hot fast path (O(1), inlined into `Slab`):** checks
     `hasFree() && slot_start < slots_per_block && !freemap_.test(slot_start)`.
     If clear, sets the bit (`freemap_.set(slot_start)`), increments
     `live_count_`, and returns `slot_start`.
   - **Warm fallback (`Block::allocateSlotSlow`, O(slots / 64)):** if `slot_start`
     is already occupied, calls `SlotFreemap::find_next_clear(slot_start)`
     (64-bit word scan + `std::countr_zero`) and wraps once within `[0, slot_start)`
     before setting the bit and incrementing `live_count_`.
6. **`Slab` — cursor, availability, live count & unlock (under `shard.lock`, O(1)):**
   - Only on the non-full → full edge (`blk.isFull()`, O(1) via
     `live_count_ == slots_per_block`), clears `shard.block_available_map_.reset(local_idx)`.
   - Advances `shard.alloc_cursor_slot_` to the next Slot (wrapping to 0 at
     `slots_per_block`). `shard.alloc_cursor_block_` moves only when the warm
     fallback picks another Block.
   - Increments `++shard.live_allocs_`; on the one-time first-ever allocation in
     this Slab (`!slab_published_`), calls `publishSlabActive()` to latch this
     Slab's sticky bit in `DomainEngine::non_empty_slabs_` (**zero**
     Pool-global atomics in steady state).
   - Encodes `block_index = encodeBlockIndex(shard_id, local_idx)`
     (`(local_idx << shard_bits) | shard_id`), populates
     `AllocateItemResult{blk.slotAddress(item_index), block_index, item_index, blk.generation()}`,
     and releases `shard.lock`.
7. **`DomainEngine::allocate` — publish header & optional stats (unlocked, O(1)):**
   - Calls `detail::writeAllocHeader(...)`: under ASan unpoisons
     `[slot_base, slot_base + alloc_size)`, then writes either the compact-8
     routed header (`align 4/8` in `slabs16`), the fallback 8B header, or the
     standard `header_size ≥ 16` header (`alloc_size`, `header_size`,
     `kAllocMagic`, `block_generation`, `class_index`, `slot_index`,
     `block_index`).
   - When `SPALLOCATOR_POOL_COUNTERS` is enabled, updates optional per-pool
     counters/HWMs. (No Pool-global `live_allocs_` atomic in default builds.)
   - Returns `slot_base + header_size` (**user pointer**). Exclusive caller
     ownership begins here.

---

### Allocate — Cold paths

#### Cold Path A: Slab growth / trimmed-Block refill (`Slab::allocateSlow`)

Entered when `tryAllocateInShardLocked` returns an empty result (`ptr == nullptr`, either first touch
on a cold Shard or all live Blocks in that Shard are full):

1. **Reserve global block budget & release `shard.lock`:**
   - Releases `shard.lock` and calls `tryReserveBlockBudget()`, which atomically
     claims one slot against `max_blocks` in `total_live_blocks_`. If
     `total_live_blocks_ == max_blocks`, it tries to take a free Slot from this
     or any other Shard before throwing `std::out_of_range`. The reservation is guarded by
     `BlockBudgetGuard` so any early return or exception releases it cleanly.
2. **Allocate raw buffer outside all locks:**
   - Declares `Slab::RawBufferPtr staged_buf` *before* re-acquiring
     `shard.lock` so any unused buffer is automatically freed *after*
     `shard.lock` releases (both on normal return and on exception).
   - Calls `Block::allocateRawBuffer(block_bytes_)` (`::operator new[](block_bytes, align_val_t{Alignment})`)
     **with no lock held**. Other threads freeing into this Shard or working on
     other Shards are not stalled behind `malloc` / `mmap` / page faults.
3. **Re-acquire `shard.lock` and double-check:**
   - Calls `tryAllocateInShardLocked(shard, shard_id)` again. If another thread
     freed a Slot or published a Block in this Shard while we were unlocked, we
     consume that Slot immediately and return; `staged_buf` and the budget
     reservation are released **after** `shard.lock` unlocks.
4. **Publish buffer (`publishBlockBufferLocked`, under `shard.lock`):**
   - First reserves `shard.address_index_` geometrically (`capacity * 2`,
     amortized **O(1)**) before mutating any Shard container so appending
     `{raw_buf, local_idx}` cannot throw.
   - **Sub-path A1 — Refill a trimmed `Block` shell (`!shard.trimmed_blocks_.empty()`, O(1) amortized):**
     - Pops `local_idx = shard.trimmed_blocks_.back()`.
     - Appends `{raw_buf, local_idx}` to `shard.address_index_` (**O(1)**; clears
       `shard.address_index_sorted_` only if `raw_buf < shard.address_index_.back().base`,
       avoiding O(m²) shifts when OS addresses arrive in descending/LIFO order).
     - Calls `shard.blocks_[local_idx].attachBuffer(raw_buf.release(), gen)`
       (using and advancing `shard.next_block_generation_` to defeat ABA against
       any stale pointer from the previous buffer at index `local_idx`), sets
       `shard.block_available_map_.set(local_idx)`, and increments
       `shard.live_block_count_`.
   - **Sub-path A2 — Append a new `Block` (`shard.trimmed_blocks_.empty()`, O(1) amortized):**
     - If `shard.blocks_.size() == shard.blocks_.capacity()`, grows
       `shard.blocks_` geometrically (`capacity * 2`, amortized **O(1)**) and
       reserves `shard.block_available_map_` *before* mutating any container
       size so the final commit is non-throwing.
     - Appends `{raw_buf, local_idx}` to `shard.address_index_` (**O(1)**),
       calls `shard.blocks_.emplace_back(base, gen, elem_size_, slots_per_block_)`,
       `shard.block_available_map_.push_clear()` (amortized **O(1)**), advances
       `shard.next_block_generation_`, `++shard.live_block_count_`.
5. **Take Slot 0 (under `shard.lock`, O(1)):** `publishBlockBufferLocked` claims
   Slot 0 directly with `blk.allocateSlot(0)`, points the cursor at the next
   Slot, and sets the availability bit if the Block still has room. Then
   `BlockBudgetGuard` is disarmed (budget is now owned by the live Block),
   `shard.lock` is released, and control returns to `DomainEngine::allocate`
   step 7.

#### Cold Path B: Oversized allocation (`SlabProxy`)

This path exists only on Pool. On Arena, `allocate` above
`maxSizeClassUserBytes` throws `std::out_of_range` (`std::bad_alloc` from
`ArenaAllocator` / `ArenaMemoryResource`). On Pool, when `alloc_size` exceeds
the alignment class's maximum rung (e.g., `> 4096` for alignment class 16):

- `resolve_slab_by_index` returns `large_slab.get()` (lock-free, **O(1)**).
- `SlabProxy::allocateItem(alloc_size, alignment)` allocates directly via
  aligned `operator new[]`
  (`align_val_t{max(cache_line, request)}`) **outside** any lock, then briefly
  takes `live_lock_` to increment `live_allocs_` (and latch its sticky bit in
  `non_empty_slabs_` on first touch), returning
  `{ptr, kInvalidBlockIndex, 0, 0}`.
- `DomainEngine::allocate` writes the front header (with `kHeaderLargeClassIndex` and
  unused routing hints on `header_size ≥ 16`, or fallback 8B header on
  `align 4/8`) and returns `ptr + header_size`. Free recovers Proxy align from
  physical header width via the same `max(cache_line, width)` pairing.

---

### Deallocate — Hot path (`align ≥ 16` or compact-8 `slabs16`, O(1) indexed free)

1. **`DomainEngine::deallocate_live` — peek, validate & invalidate header (unlocked, O(1)):**
   - Null pointer returns `true` immediately (`Pool::deallocate(nullptr)` is a
     no-op).
   - Calls `detail::decodeAndInvalidateAllocHeader(item, kLadder16Count, kSlabNativeAlignment, kMaxAlignment)`,
     which returns a `detail::DecodedAllocHeader`:
     - Under ASan, briefly unpoisons the fixed peek window via
       `detail::AsanHeaderState` so double-free/corrupt-header checks fail
       cleanly instead of ASan-aborting first.
     - Decodes either a **compact-8** header (`tag ∈ [0x80, 0x8F]` → `header_size = 8`,
       `class_index = tag & 0x0F`, `block_index = packed >> 12`,
       `slot_index = packed & 0xFFF`, `block_generation`) or a **standard**
       header (tag literal `8`/`16`/`32`/`64` or `0x90`→128 → physical
       `header_size`; `alloc_size`; and for `≥ 16` `class_index`, `block_index`,
       `slot_index`, `block_generation`).
     - Validates `magic == kAllocMagic` and range/alignment invariants, and
       invalidates the header
       in place (`magic = 0`, hints cleared, ASan-poisoned) to catch concurrent
       double-frees early. Any mismatch fails closed (`false` from
       `try_deallocate`, `std::invalid_argument` from `deallocate`, `std::abort`
       from `PoolDeleter`).
   - `DomainEngine` later builds a `detail::SavedAllocHeader` from the decoded
     header for rollback.
2. **`DomainEngine::resolve_slabByIndex` — lock-free O(1) dispatch (unlocked, O(1)):**
   - For compact-8 and standard `header_size ≥ 16` headers, indexes directly
     into `slabs16` / `slabs32` / `slabs64` / `slabs128` (or `large_slab` when
     `class_index == kHeaderLargeClassIndex`) without re-running
     `selectClassIndex`. (Only fallback 8B headers route by `(alloc_size, 16)`.)
   - Calls virtual `slab->deallocateItem(original_ptr, hdr.block_index, hdr.slot_index, hdr.block_generation, hdr.header_size)`.
3. **`Slab::deallocateItem` — O(1) indexed fast path (under `shard.lock`):**
   - Sees `has_index && has_gen` (`block_index != kInvalidBlockIndex && block_generation != 0`).
   - Decodes `(shard_id, local_idx) = decodeBlockIndex(block_index)` (trivial bitmask + shift;
     bounds-checks `shard_id` against active shards) and acquires `shard.lock`.
   - **Zero `address_index_` lookup, zero integer division:**
     1. Bounds check `local_idx < shard.blocks_.size()`.
     2. Direct index `auto& blk = shard.blocks_[local_idx]` (**O(1)**).
     3. Verify `blk.isLive() && blk.generation() == block_generation` (rejects
        trimmed shells, refilled-shell ABA, and cross-Slab/forged hints).
     4. Verify `slot_index < slots_per_block && item == blk.slotAddress(slot_index)`
        (**O(1)** exact slot geometry check — catches interior pointers and
        corrupted `slot_index` without division or tree search).
     5. Verify `blk.testSlot(slot_index)` (rejects already-free double-frees).
     6. `blk.deallocateSlot(slot_index)` — clears the bit in `SlotFreemap` and
        decrements `live_count_` (**O(1)**).
     7. Full → non-full transition check: if `blk.liveCount() == slots_per_block - 1`,
        sets `shard.block_available_map_.set(local_idx)` and re-primes
        `shard.alloc_cursor_slot_ = slot_index` when
        `shard.alloc_cursor_block_ == local_idx` (**O(1)**).
     8. Decrements `--shard.live_allocs_`. Only on the rare
        `shard.live_allocs_ == 0 && lifetime_.isHeapOwned()` edge does it call
        `lifetime_.tryPinIfOrphanedHeapPool()` (preventing UAF if the last
        `PoolHandle` already dropped on a `PoolHandle::create()` pool).
   - Releases `shard.lock`. If `tryPinIfOrphanedHeapPool()` pinned an orphaned
     heap-owned pool, `Pool::deallocate_live` completes retirement after
     returning from the engine. Empty Blocks stay mapped until
     [`Pool::trim`](#trim-and-rss).
4. **`DomainEngine::deallocate_live` — rollback on error or finalize (unlocked, O(1)):**
   - If `deallocateItem` threw (e.g., forged hint), calls
     `detail::restoreAllocHeaderOnFailure(item, saved_header)` so the untouched live
     Slot (and its prior ASan shadow state) stays valid, records fail stats, and
     rethrows. `try_deallocate` turns that into `false` and `deallocate` into
     `std::invalid_argument`.
   - Otherwise, if `deallocateItem` returned `true` (pinned orphaned heap pool),
     `Pool::deallocate_live` calls `release_handle_ref()` on the control block it
     cached before the free, which safely `delete`s the idle
     `Pool` *after* `Pool` is done touching members.

---

### Deallocate — Cold paths

#### Cold Path A: Unhinted free (direct `Slab::deallocateItem(ptr)` or fallback 8B header)

When a caller invokes `Slab::deallocateItem(ptr)` directly with default sentinel
hints (`kInvalidBlockIndex, 0, 0`) or frees a fallback unhinted 8-byte header
(e.g., `SlabProxy` large `align 4/8` or custom builds exceeding compact-8 bit
widths):

- Note: partial hints (`has_index != has_gen`) are rejected immediately with
  `std::invalid_argument` (fail closed).
- Tail-calls `deallocateUnhinted(item)` (split out with `SPALLOCATOR_NOINLINE`
  so the hinted `deallocateItem()` fast path stays compact with minimal prologue
  spills while unhinted free still receives full `-O3` optimization).
- `deallocateUnhinted(item)` scans the Shards starting at the calling thread's
  Shard and wrapping around, skipping Shards with no live Blocks and calling `tryDeallocateUnhintedInShardLocked(shard, item)` under each
  `shard.lock`:
  - **Sub-path A1 — Single live Block (`shard.blocks_.size() == 1 && shard.blocks_[0].isLive()`, O(1)):**
    range-checks `shard.blocks_[0].containsAddress(item)` directly without
    touching `shard.address_index_`.
  - **Sub-path A2 — Multi-Block (`findBlockForSlotInShardLocked(shard, item)`, O(log m)):**
    lazily runs `std::sort` on `shard.address_index_` once if any newly published
    Blocks arrived out of ascending address order, then runs a contiguous binary
    search over the flat `BlockAddrEntry` array (16 B/entry, cache-line dense)
    and verifies `item ∈ [block_start, block_start + block_bytes)`.
- Once the owning Block is located, computes `byte_offset = item - blk.buffer()`
  and `item_index = byte_offset / ElemSize`, verifies exact slot alignment
  (`item_index < slots_per_block && item == blk.slotAddress(item_index)`) to
  reject interior pointers, verifies `blk.testSlot(item_index)`, calls
  `blk.deallocateSlot(item_index)`, updates `shard.block_available_map_` on the
  full → non-full edge, and decrements `shard.live_allocs_`.

#### Cold Path B: Oversized free (`SlabProxy`)

When `class_index == kHeaderLargeClassIndex` (or `alloc_size` exceeds the
alignment class's max rung on fallback 8B), dispatch returns `large_slab.get()` on Pool. On Arena the engine restores the header and rejects the free.
`SlabProxy::deallocateItem` ignores routing hints, calls aligned
`operator delete[]` **outside** any lock, and briefly takes `live_lock_` to
decrement `live_allocs_` (and check `lifetime_.tryPinIfOrphanedHeapPool()` if
`live_allocs_` reaches `0` on a heap-owned pool).

### Footprint → class (default align → typically +16 header)

| User N | Footprint | Size class | Free routing path |
|--------|-----------|------------|-------------------|
| 16 | 32 | 32 | O(1) indexed (`header_size = 16`) |
| 100 | 116 | 128 | O(1) indexed (`header_size = 16`) |
| 128 | 144 | 192 | O(1) indexed (`header_size = 16`) |
| 8 (explicit align 8) | 16 | 16 | O(1) indexed compact-8 (`header_size = 8`, `slabs16`) |

Always classify by **footprint**, not bare user size. Mis-estimating waste in
tests or docs almost always means forgetting the header.

---

## Pool routing & registries

`impl::DomainEngine` (`spallocator/impl/domain_engine.hpp`), embedded in `Pool`
and owned by `Arena`, is the directory of backends for one allocation domain.

| Registry | When built | Contents |
|----------|------------|----------|
| `slabs16[kLadder16Count]` (16 rungs) | With the pool (eager) | One size-class **Slab** per ladder rung (`16 … 4096`); **never replaced/nulled** |
| `slabs32[kLadder32Count]` (16 rungs) | With the pool (eager) | High-align 32 ladder (`32 … 8192`); immutable after `Pool()` |
| `slabs64[kLadder64Count]` (16 rungs) | With the pool (eager) | High-align 64 ladder (`64 … 16384`); immutable after `Pool()` |
| `slabs128[kLadder128Count]` (15 rungs) | With the pool (eager) | High-align 128 ladder (`128 … 24576`); immutable after construction |
| `large_slab` | With the pool | Single `SlabProxy` instance (Pool only; null on Arena) |

**Terminology (Slab vs Block vs Slot):** a **Slab** is the size-class engine for
one runtime `elem_size` and compile-time `Alignment`. Each of its Shards owns a
durable index table of **Blocks** (`std::vector<Block<Alignment>>`), each owning one mapped chunk of
equal **Slots** (or `nullptr` when trimmed). Full glossary:
[terminology-glossary.md](terminology-glossary.md).

**Block accounting distinction:**
- `Slab::getBlockCount()` returns `total_live_blocks_` — the number of **live
  backing buffers** currently mapped (matches `getAllocatedMemory() / block_bytes`).
- `Slab::getBlockCapacity()` returns `blocks_.size()` — the durable index table
  length (live Blocks + trimmed shells awaiting O(1) refill).

**Routing:** `resolve_slab(alloc_size, alignment_class)` runs `selectClassIndex`. A normal
index picks a size-class engine; `kSlabIndexNpos` means footprint exceeds that
alignment class’s max → `large_slab` on Pool, `std::out_of_range` on Arena. Lookups are **lock-free**.

**Cold-start Blocks:** every Slab exists after `Pool()`, but only some map a
first Block at construction. Policy (override via `-D` / `./configure`):

| Knob | Default | Meaning |
|------|---------|---------|
| `kPreallocateMaxElemSize` | 256 | Preallocate when `ElemSize <=` this |
| `kPreallocateMaxAlignment` | 16 | …and `Alignment <=` this (raise to 32/64 to warm high-align alignment classes) |

Defaults bias warm Blocks toward the small-object call-rate band; see
[Ladder and prealloc sizing](#ladder-and-prealloc-sizing-empirical-context).

Other Slabs stay at zero live Blocks until the first `allocateItem` (via
`allocateSlow()`). `trim` only detaches empty **Block** backing buffers inside
Slabs — never registry indices.

`selectClassIndex` is a pure classification helper: usable from
tests and constexpr-friendly call sites, and shared by allocate and free so both
paths agree on the ladder.

---

## Slab strategy

Each `Slab<Alignment, Lock = DefaultSlabLock>` is a **fixed-size recycler** for one rung of
one alignment class.

### `Block<Alignment>` (`spallocator/impl/block.hpp`)

Each Block is a non-copyable, `noexcept`-movable RAII value stored inside
`Shard::blocks_`:

- `std::byte* buffer_` — aligned backing chunk of `block_bytes` bytes (`nullptr`
  when trimmed into an empty shell)
- `std::uint16_t generation_` — non-zero monotonic tag assigned on attach/refill
  (`0` when trimmed); defeats ABA when a trimmed index is reused
- `std::uint16_t live_count_` — exact count of occupied Slots (`O(1)` `isEmpty()`
  and `isFull()`, avoiding multi-word freemap scans on edge checks)
- `std::uint16_t slots_per_block_` and `std::uint32_t elem_size_` — runtime
  geometry fixed at construction
- `SlotFreemap<kMaxSlots> freemap_` — fixed `uint64_t` word array sized for the
  most Slots this `Alignment` allows (`1 = occupied`, `0 = free`)

`block_bytes` comes from `selectBlockSizeRuntime(elem_size)`: exact pack of
`max(kSlabTargetMultiplier, kSlabTargetBytes / elem_size)` Slots with zero tail
padding (defaults: **8 KiB** target, **16** minimum Slots; overridable via
`./configure --with-slab-target-*`). `kMaxSlots` is `static_assert`ed to
fit in `uint16_t` so `slot_index` fits cleanly in the 16-byte Pool header.

### `Slab` state

For thread-safe lock policies (`kCanShard == true`), `Slab` partitions storage
across `K` cache-line-aligned **Shards** (`primary_shard_` inline as Shard 0
plus a lazily allocated `DynamicShardDir` holding Shards `1..K-1`, where `K`
defaults to `clamp(bit_ceil(2 * hardware_concurrency()), 8, 64)` or
`SPALLOCATOR_SLAB_SHARDS`). For `mlvlib::NullLock` (`kCanShard == false`),
`EmptyShardDir` compiles out the directory (`K = 1`).

Inside each **`Shard`**, members are ordered **hot-first** so the
allocate/deallocate hot fields stay in the leading cache line (64 B aligned
when `kCanShard`) while growth/trim/unhinted-lookup metadata sits behind them:

- `MLVLIB_NO_UNIQUE_ADDRESS Lock lock` — per-shard lock (defaults to
  `DefaultSlabLock` = `mlvlib::SpinLock`, zero bytes for `NullLock` in `NDEBUG`)
- `std::vector<Block<Alignment>> blocks_` — durable local index table
  (`local_idx` never shifts on trim; geometric capacity growth on append)
- Next-fit cursor `(alloc_cursor_block_, alloc_cursor_slot_)`
- `std::uint64_t live_allocs_` — live allocation count in this Shard (summed by
  `Pool::live_allocation_count()` / retirement checks; no Pool-global atomic)
- `next_block_generation_` (`uint16_t` wrapping `1..65535`, skipping `0`) and
  `address_index_sorted_`
- `DynBitset block_available_map_` — 1 bit per `blocks_` entry (`1` iff live AND
  has at least one free Slot; trimmed and full Blocks both have `0`)
- `live_block_count_` (across all Shards, `total_live_blocks_` is capped at
  `max_blocks = kMaxClassBytes / block_bytes`, default **4 GiB** class cap)
- `std::vector<BlockAddrEntry> address_index_` — compact 16 B/entry flat array
  mapping live `buffer_` base → durable `uint32_t local_idx` (O(1) append on
  publish, lazily sorted on first unhinted lookup if out of order; used only by
  unhinted frees and `findBlockForSlot()`)
- `std::vector<std::uint32_t> trimmed_blocks_` — LIFO list of trimmed `Block`
  indices ready for **O(1) refill** on the next growth

At the `Slab` level: `primary_shard_`, `shard_dir_` (`DynamicShardDir` or empty
`EmptyShardDir`), runtime geometry (`elem_size_`, `block_bytes_`,
`slots_per_block_`, `max_blocks_`), `total_live_blocks_` (atomic budget across
shards), `slab_published_`, and
`lifetime_` (`SlabLifetimeHook` binding this Slab's sticky bit in
`DomainEngine::non_empty_slabs_`).

Cold slow paths (`Block::allocateSlotSlow`, `Slab::findAvailableBlockLocked`,
`Slab::allocateSlow`, `Slab::initSecondaryShards`, `Slab::publishSlabActive`,
and out-of-line `detail::throw*` helpers) are annotated with
`SPALLOCATOR_COLD_NOINLINE` so exception construction / `std::format` IR and
landing pads stay out of `allocateItem()` and `deallocateItem()` — see
[Hot/cold codegen & `SPALLOCATOR_*INLINE` macros](#hotcold-codegen--spallocator_inline-macros)
for details.

**Invariants**

- `elem_size` is a multiple of `Alignment`; `Alignment ∈ {16, 32, 64, 128}`  
- `shard.block_available_map_.size() == shard.blocks_.size()` at all quiescent
  points under `shard.lock`  
- `shard.block_available_map_.test(i)` is `1` iff
  `shard.blocks_[i].isLive() && !shard.blocks_[i].isFull()`  
- `shard.live_block_count_ == shard.address_index_.size()`  
- Every live `Block`'s encoded index `(local_idx << shard_bits) | shard_id`
  remains constant while live (no swap-with-last); trimming detaches `buffer_`
  and bumps `generation_` on refill  
- Every set freemap bit corresponds to a live user allocation whose slot base
  the pool wrapped with a header  

**Growth:** when no live Block in the target Shard has a free Slot,
`allocateSlow()` reserves block budget and allocates a raw backing buffer
**outside** all shard locks, re-acquires `shard.lock` and double-checks, then
publishes it either by refilling a trimmed shell from `trimmed_blocks_` or
appending a new `Block` to `blocks_`. **Monotonic by default:** a fully empty
Block is *not* returned to the OS on the last free — see [Trim and RSS](#trim-and-rss).

### `SlabProxy`

Large / overflow path behind the same `ISlab` interface:

- `allocateItem` → aligned `new[]` outside any lock, then increments
  `live_allocs_` under `live_lock_`; returns sentinel hints
  (`kInvalidBlockIndex, 0, 0`)  
- `deallocateItem` → aligned `delete[]` outside any lock, then decrements
  `live_allocs_` under `live_lock_` (no freemap, no retention)  
- No address map: each allocation is standalone  

The pool still attaches the usual header on the returned user pointer so free
looks the same. Choosing proxy vs size-class is purely a routing decision from
footprint + alignment-class max.

---

## Bitset tracking

Two levels of bits, owned per **Shard** (`DynBitset`) and per **Block**
(`SlotFreemap`):

| Structure | Owner | Word scan | Role |
|-----------|-------|-----------|------|
| `SlotFreemap<N>` | Per `Block` | `find_next_clear(start)` via `std::countr_zero` (**O(slots / 64)**) | Bit per Slot: `1` = occupied, `0` = free |
| `DynBitset` (`block_available_map_`) | Per `Shard` | `find_next_set(start)` (`std::countr_zero`) & `find_prev_set(before)` (`std::countl_zero`) (**O(blocks / 64)**) | Bit per `blocks_` entry: `1` iff live AND has free capacity (`0` if full or trimmed) |

`DynBitset` grows geometrically with `blocks_.size()` — empty size classes do
not embed a fixed ~128 KiB phantom map (an earlier fixed-bitset design paid that
tax even when idle).

### Why next-fit + word/CTZ (not intrusive freelist)?

Bitsets stay the single source of truth for occupancy and double-free detection,
while `Block::live_count_` makes `isEmpty()` / `isFull()` **O(1)** without
scanning words. Next-fit keeps the common LIFO / sequential alloc path strictly
**O(1)** (`!freemap_.test(slot_start)`), and 64-bit word/CTZ search makes cold
scans **O(slots / 64)** inside a `Block` and **O(blocks / 64)** across `Block`s.
An intrusive freelist duplicates free-set state and touches cold payload memory
on every alloc/free; keep it as a profile-driven candidate only if profiles
show bitset scans dominating.

---

## Address lookup

On free, the Slab must locate the owning **Shard**, **Block**, and **Slot** for
`slot_base`:

- **Primary path (`Pool` with `align ≥ 16` or compact-8 `slabs16` `align 4/8`):**
  **O(1) direct indexed lookup** — decodes `(shard_id, local_idx)` from
  `block_index`, indexes `shard.blocks_[local_idx]`, and verifies in O(1)
  against `blk.isLive()`, `blk.generation() == block_generation`, and
  `slot_index < slots_per_block && item == blk.slotAddress(slot_index)`.
  `address_index_` is **never touched** on this path.
- **Fallback path (direct unhinted `Slab` calls, fallback 8B headers, and
  `findBlockForSlot()`):** Blocks occupy half-open intervals
  `[base, base + block_bytes)`. Each Shard's `address_index_`
  (`std::vector<BlockAddrEntry>`, 16 B per live Block) maps each live Block's
  base address to its durable `uint32_t local_idx` without per-node heap
  allocations or red-black-tree pointer chasing:
  - **O(1)** direct `shard.blocks_[0]` check in
    `tryDeallocateUnhintedInShardLocked` when
    `shard.blocks_.size() == 1 && shard.blocks_[0].isLive()`.
  - **O(log m)** contiguous binary search (`upper_bound` style, checking
    `slot_base ∈ [block_start, block_end)`) when `m > 1`. New Blocks are
    appended in **O(1)** during growth and lazily sorted once on the first
    locked unhinted lookup if any OS backing addresses arrived out of order.

| Lookup path | Cost | When used |
|-------------|------|-----------|
| Header hint (`block_index`, `slot_index`, `gen`) | **O(1)** | Default `Pool` (`align ≥ 16`) and compact-8 `slabs16` (`align 4/8`) |
| Single-Block fast path (`m == 1`) | **O(1)** | Direct unhinted `Slab` / fallback 8B, 1 live Block in Shard |
| Flat `address_index_` binary search (`m > 1`) | **O(log m)** | Direct unhinted `Slab` / fallback 8B, multiple live Blocks in Shard |

### Interior pointers

The freemap bit corresponds to an **exact** slot base. Freeing
`user_ptr + 1`, a mid-slot address, or a pointer into padding must not clear a
neighbor’s bit:

- On the hinted path, `item == blk.slotAddress(slot_index)` rejects any offset
  mismatch in **O(1)** without integer division.
- On the unhinted path, `item_index = (item - block_start) / ElemSize` followed
  by `item == blk.slotAddress(item_index)` rejects any misaligned/interior
  address.

Combined with pool header validation, accidental interior frees fail loudly
(`std::invalid_argument` / `false` / `std::abort` per API) instead of corrupting
the freemap.

---

## Trim and RSS

Ordinary free returns a **Slot** to a `Block`'s `SlotFreemap`. It does not
shrink the process image. Peak RSS after a burst therefore tends to stick until
the caller explicitly invokes `Pool::trim()`.

| Mechanism | Layer | Behavior |
|-----------|-------|----------|
| Ordinary free | `Slab` / `Block` | Clears Slot bit; empty `Block` stays mapped |
| `Slab::reclaimEmptyBlocks(keep_min)` | `Slab` | Synchronously scans active Shards **high-to-low** (draining secondary shards to 0 while Shard 0 keeps `keep_min` total live Blocks), scans each Shard's `block_available_map_` high-to-low via `find_prev_set`, detaches empty `Block` buffers, pops trailing trimmed `Block` shells (with 4× hysteresis shrink), and **frees the raw buffers outside all shard locks** |
| `Pool::trim(keep_min)` | `Pool` | Walks all size-class engines synchronously and calls `reclaimEmptyBlocks(keep_min)`; domain policy knob |
| `SlabProxy` free | `SlabProxy` | Memory returned immediately every time |

**Durable indices vs swap-with-last (no background thread):**
- Earlier revisions used swap-with-last during `reclaimEmptyBlocks`, which
  renumbered surviving Blocks and prevented storing a stable `block_index` in
  allocation headers.
- With durable indices, trimming an empty `Block` detaches its ≥8 KiB backing
  buffer (`blk.detachBuffer()` → `buffer_ = nullptr`, `generation_ = 0`),
  clears its bit in `shard.block_available_map_`, pushes `local_idx` onto
  `shard.trimmed_blocks_`, and batch-removes detached entries from
  `shard.address_index_` in one linear `std::erase_if` pass. Surviving live
  Blocks keep their exact encoded `block_index` unchanged.
- **Trailing-shell compaction in `trim()` only (never on `deallocateItem`):**
  `reclaimEmptyBlocks` drains secondary shards high-to-low first (so idle
  secondary shards return to 0 Blocks while Shard 0 retains `keep_min`), scans
  empty Blocks high-to-low (`find_prev_set`) inside each Shard, then
  synchronously pops all trailing `!isLive()` `Block` shells from
  `shard.blocks_` (and `shard.block_available_map_`), prunes those indices from
  `shard.trimmed_blocks_`, and applies best-effort `shrink_to_fit()` with 4×
  hysteresis once `blocks_.capacity() > 64`. If a Shard is completely idle with
  its sole empty Block stranded above trimmed shells (e.g., after a high-index
  straggler was later freed), `trim()` relocates that empty buffer to index `0`
  with a freshly bumped `generation_` (zero OS heap calls) and pops all
  remaining shells. Interior trimmed shells below a still-live higher-index
  Block stay at ~32–88 B for O(1) refill until the tail becomes empty and
  `trim()` runs again. Because `next_block_generation_` is monotonic per Shard,
  re-appending or relocating an index still rejects stale routing hints.
- **No cleanup thread is spawned.** Both backing-buffer reclamation (outside
  all shard locks) and trailing-shell compaction run synchronously inside
  `Pool::trim()` — never during ordinary `deallocateItem()`.

**Why monotonic default?** Alloc/free churn should not mmap/munmap thrash; the
next burst stays warm. **Why expose trim on the pool?** “This shard is quiet —
give memory back” is a **domain** decision. The Pool knows the registry; each
Slab knows which Blocks are empty.

`keep_min` is per size class and clamped to at least 1 so a class does not
oscillate between “zero live Blocks” and “allocate a Block on every hit.”

### Accounting

`getAllocatedMemory()` sums **live size-class `Block` buffer bytes**
(`live_block_count_ * block_bytes`) across the pool’s Slabs (trimmed shells
contribute `0` bytes). It is not:

- a live “bytes currently checked out to clients” gauge  
- inclusive of in-flight `SlabProxy` blocks (those are not retained in the
  registry the same way)  

Use it to understand high-water retention and the effect of `trim`, not as a
full heap profiler.

---

## Smart pointers (design)

Pool factories and deleters are **clients of the Pool domain** via a non-owning
`Pool*` (factories may snapshot `Pool&` / `PoolHandle` / `PoolLifetimeToken`).
Arena factories use `ArenaDeleter` + `ArenaLifetimeToken`. They do not change
slab internals; they enforce RAII and exception safety on top.

### Roles

| Piece | Design point |
|-------|----------------|
| `PoolLifetimeToken` | `block_refs` pin on `PoolControlBlock`; observes `alive`; not a handle pin |
| `PoolDeleter` | Placement-new counterpart: **finalize** (`~T()`) then **reclaim** (`try_deallocate`); arrays destroy **reverse** order; abort on bad free or null Pool while the Pool is live. Holds a non-owning `Pool*` — Pool must outlive the deleter. Leftover free after `~Pool` is undefined behavior |
| `make_pool_unique` | Placement `new`; on ctor throw, return slot (**strong guarantee**); overloads for `Pool*` / `Pool&` / `PoolHandle` / token |
| `make_pool_shared` | `allocate_shared` + `PoolAllocator`; object and CB share one Pool block |
| `PoolAllocator` | Snapshots `Pool*`; no POCCA/POCMA/POCS; equal iff **same Pool***; allocate throws `bad_alloc` if Pool is null; deallocate aborts if Pool is null or free fails while the Pool is live; leftover deallocate after `~Pool` is undefined behavior |
| `PoolMemoryResource` | Additive `pool_pmr.hpp`; same `Pool*` / outlive model; virtual `memory_resource` for `std::pmr` composition |
| `ArenaLifetimeToken` | Alive bit + epoch on `ArenaControlBlock`; `ArenaDeleter` no-ops when dead or stale |
| `ArenaDeleter` | Live token → `~T` and free; after quiescent `dispose` / `reset` / `~Arena` → skip `~T` and free. Concurrent leftover drop during phase end is undefined |
| `make_arena_unique` / `make_arena_shared` | Placement `new` into the Arena; shared stays split-block (heap CB + `ArenaDeleter`). `enable_shared_from_this` payloads must be destroyed while the Arena is live |
| `ArenaAllocator` / `ArenaMemoryResource` | Token-backed STL / PMR adapters; deallocate no-ops when disposed or epoch-stale. Containers must be destroyed before `dispose` / `reset` / `~Arena`, because their destructors can still touch reclaimed storage; the leftover rescue covers only `make_arena_unique` / `make_arena_shared` results |

### `PoolAllocator` design decisions

1. Holds a non-owning **`Pool*`**. Pool must outlive allocate/deallocate.
   Dispose-with-owners is Arena.  
2. Stateful — different Pools compare unequal.  
3. Uses the pool’s alignment-aware `allocate` for proper object placement
   (`alignof(T)` ≤ `kMaxAlignment`).  
4. Does **not** propagate on container copy/move/swap (POCCA/POCMA/POCS false)
   — the Pool is not “owned” by the container in a transferable sense; rebound
   allocators share the same `Pool*`.  
5. Equality is by `Pool*` identity.

### Exception safety

Single-object `make_pool_unique`: allocate bytes → placement `new` → on
constructor throw, `deallocate` the raw block, rethrow. The object was never
constructed; the caller never sees a smart pointer to a half-built object, and
the pool does not leak the slot.

Array `make_pool_unique<U[]>`: `Pool::allocate` returns the **user pointer**
(header already written). Default-construct elements in order; if element *k*
throws, destroy `k-1 … 0` in reverse, free the block, rethrow — same strong
guarantee as `std::make_unique`-style helpers. Bounded arrays are deleted
(use `std::array`).

`PoolDeleter` / `PoolAllocator::deallocate` are `noexcept` and must not throw
through `unique_ptr` / allocator requirements — hence `try_deallocate` +
**`std::abort()`** on programming errors while the Pool is live (bad pointer
or null `Pool*`). Free after `~Pool` uses a dangling `Pool*` and is undefined
behavior: a release build may still print and abort, and a sanitizer may
terminate first. Dispose-with-owners no-op is Arena, not Pool.

### `make_pool_shared` uses `allocate_shared`

Pool is owners-first, so `make_pool_shared` uses `std::allocate_shared` with
`PoolAllocator`. Object and control block share one Pool allocation. Last
`shared_ptr` runs `~T()`; the block returns to the Pool when the last
`weak_ptr` drops. `get_deleter<PoolDeleter>` is null on this path.
`~Pool` while a `shared_ptr` or such a `weak_ptr` remains is misuse / UAF.

`make_arena_shared` stays split-block: placement `new` into the Arena, then
`std::shared_ptr(p, ArenaDeleter{token})` with a heap control block. That
heap CB is what lets leftover Arena `shared_ptr`s survive `dispose` /
`reset` / `~Arena`. Do not switch Arena shared to `allocate_shared`.
Construct the `shared_ptr` after the placement-new try/catch: if control-block
allocation throws, `ArenaDeleter` already frees the slot.
If `T` derives from `std::enable_shared_from_this`, the `shared_ptr`
constructor stores a `weak_ptr` in the Arena object. That weak reference
keeps the heap control block alive until `~T()` destroys it. After phase
end, skip-`~T` leaves the internal `weak_ptr` alive, so leftover handles of
those types can leak the heap control block and the Arena token. Destroy
those payloads while the Arena is still live, before `dispose`, `reset`, or
`~Arena`.

Unbounded array `make_pool_shared<T[]>` stores length in the `shared_ptr`
control block. Bounded array overloads are deleted (use `std::array`).

### Lifetime coupling

`PoolDeleter` / `PoolAllocator` / `PoolMemoryResource` hold a non-owning
**`Pool*`**. Factories may take a `PoolLifetimeToken` and snapshot `token.get()`.
The Pool **must outlive** those owners. Tokens still pin `block_refs` so
observers can see `!alive` after `~Pool`; leftover deleters are misuse and
undefined behavior.

| Path | Teardown order | `~T()` / free |
|------|----------------|---------------|
| **Orderly Pool (primary)** | Smart pointers / containers first, then Pool | Normal: `~T()` then return slot. `make_pool_shared` `weak_ptr` keeps the combined block until the last weak drops |
| **Pool first while owners remain** | **Misuse / undefined behavior** | Unique: `PoolDeleter` still `~T` + free against a dangling `Pool*`. Release may still abort; a sanitizer may terminate first. Shared: pool-resident CB — UAF |
| **Arena + `unique_arena_ptr` / `make_arena_shared`** | Quiesce every Arena call that touches `engine_`: allocate, free (`deallocate` / `try_deallocate`), factories, live-handle destruction, `trim()`, `stats()`, `live_allocation_count()`, `isThreadSafe()`, and `lockPolicyName()`; then `dispose` / `~Arena` while leftover owners may still exist. `enable_shared_from_this` payloads must already be destroyed | After that quiescent phase end, `ArenaDeleter` sees `!alive` / stale epoch → skip `~T` and free. Concurrent leftover drop during phase end is undefined. Leftover `enable_shared_from_this` handles can leak the heap control block |
| **`PoolAllocator` / `make_pool_shared`** | Pool must outlive containers / shared+weak | Standard `~T` / pool-resident CB; Pool-first is UAF |

Arena bulk reclaim is the right tool for byte buffers / **trivially
destructible** payloads (or when you accept skipped finalization via
`ArenaDeleter`). Do not park durable resources only in pooled objects if you
might destroy the domain first. Conceptual vocabulary (finalization vs
reclamation) and when-to-use guidance:
[CONCEPTS.md - Choosing a memory strategy](CONCEPTS.md#choosing-a-memory-strategy).

**Destroying delete (non-goal for the generic pool).** A typed destroying
`operator delete` can combine `~T()` and reclaim with full type context (useful
for type-local arenas). The shipped unique Pool path stays `PoolDeleter` +
`Pool*`: generic over `T`, and independent of per-type `operator new`/`delete`.
`make_pool_shared` uses `allocate_shared`. Arena keeps tracked `ArenaDeleter`.
Do not replace `make_pool_unique` / `make_pool_shared` with destroying delete
as the library default; document any future typed facade separately.

**Why a stateful deleter?** Empty / EBO-friendly `unique_ptr` deleters keep
`sizeof(unique_ptr)` at a raw pointer. `PoolDeleter` stores a `Pool*` so free
knows which Pool owns the slot. The Pool must outlive that pointer.

Factories accept `Pool*`, `Pool&`, `PoolHandle`, or `PoolLifetimeToken`. Prefer
`PoolHandle::create()` for heap domains that should auto-retire when idle —
see [Pool lifetime](#pool-lifetime-controlblock--poolhandle).

### `Arena::reset` (retain capacity)

`Arena::reset` ends a phase without returning memory to the system:

1. `ArenaControlBlock::bump_epoch()` invalidates every outstanding
   `ArenaLifetimeToken` before any Slot can be reused, so stale deleters no-op.
2. `DomainEngine::reset_retain_capacity()` calls `resetRetainCapacity()` on
   every size-class Slab.
3. In each Shard, every live Block keeps its buffer mapped, clears its
   freemap and live count, and takes a new generation from
   `nextBlockGenerationLocked`. A raw free of a hinted pointer from the old
   phase then fails the generation check. The Shard restores the availability
   bits and zeroes its live count and cursors.

The sticky `non_empty_slabs_` bits and the high-water marks survive a reset.
With counters enabled, abandoned allocations are recorded in
`reset_abandoned_` so later `live_hwm` peaks count only the new phase. Call
`Arena::trim()` to give retained Blocks back.

API: [API.md — Smart pointers](API.md#smart-pointers).  
Concepts: [CONCEPTS.md — RAII](CONCEPTS.md#raii-on-a-custom-pool).

---

## Pool lifetime (ControlBlock & PoolHandle)

Types live in `pool_lifetime.hpp` (pulled in by `pool.hpp`). Methods that
`delete` a heap `Pool` (`PoolHandle::create`, `release_handle_ref`) are defined
in `pool.hpp` after `class Pool` is complete.

Every `Pool` is paired with a heap-allocated **`PoolControlBlock`**: alive flag,
`retire_epoch_`, `handle_refs`,
`block_refs`, and atomic back-pointers to the `Pool` and `DomainEngine`
(packed into a single 64-byte cache line). The sticky 64-bit
`non_empty_slabs_` mask (bits 0..47 = class 16/32/64, 48..62 = class 128,
63 = large) lives on `impl::DomainEngine` and dies with it. Live-allocation counts are
**dispersed** per `Slab::Shard` (`live_allocs_`) and `SlabProxy`
(`live_allocs_` under `live_lock_`) so normal allocates/frees perform
**zero** Pool-global atomic RMWs. The control block can outlive the `Pool`
(e.g. a `PoolHandle` still held after `~Pool`) so observers can see `!alive`
safely. `Pool*` / `Arena*` loads in `get()` are atomic; the returned pointer
is still unsafe to use without synchronizing with destruction.
`non_empty_slabs()` and `live_allocation_count()` still chase `DomainEngine`
after an atomic `engine_` load; those queries must not race death.

### Heap-owned vs not

The control block carries a **`heap_owned_`** flag (not an atomic). It answers
one question only: *may this runtime automatically `delete` the `Pool` object?*

| How the `Pool` was born | `heap_owned_` | Who destroys the `Pool`? |
|-------------------------|---------------|---------------------------|
| Stack / `unique_ptr<Pool>` / `new Pool` without `create` | **false** (default) | Caller: `~Pool` on scope exit, `delete`, etc. |
| `PoolHandle::create()` | **true** | Runtime: when `handle_refs == 0` **and** `live_allocation_count() == 0` |

`Pool`’s constructor always builds a control block with `heap_owned_ == false`.
Only `PoolHandle::create()` flips the flag:

1. `new Pool()` — ordinary ctor (control block exists, not heap-owned).  
2. `control()->set_heap_owned()` — mark this domain eligible for auto-retire.  
3. Return a `PoolHandle` sharing that control block (`handle_refs` / `block_refs` bumped).

`Pool::handle()` on a stack (or otherwise non-`create`) pool also returns a
`PoolHandle` and bumps `handle_refs`, but it **does not** set `heap_owned_`.
Dropping those handles never `delete`s the stack object.

### Retirement gate (`release_handle_ref` + orphaned-free pin)

1. Each `Slab` / `SlabProxy` latches its disjoint bit in
   `DomainEngine::non_empty_slabs_` once on its first allocation via
   `SlabLifetimeHook::publishActive()`.
2. When the last `PoolHandle` drops (`release_handle_ref()`), if `heap_owned_`
   is true it scans only the Slabs whose bit is set in `non_empty_slabs_` to
   check `Pool::live_allocation_count() == 0`; if idle (and `handle_refs` and
   `retire_epoch_` did not advance), it marks the pool dead and `delete`s it.
3. On free, only on the rare edge where a `Shard` (or `SlabProxy`) transitions
   `live_allocs_` to `0` on a `heap_owned_` pool, `SlabLifetimeHook::tryPinIfOrphanedHeapPool()`
   temporarily pins `handle_refs` if `handle_refs == 0`, so `Pool::try_deallocate`
   can safely drop that pin via `release_handle_ref()` *after* unwinding out of
   `Slab::deallocateItem` and trigger the idle retirement check.

So the distinction is **not** “was the `Pool` allocated with `new`?” (a raw
`new Pool` is still not heap-owned for auto-retire). It is **explicitly
opt-in** via `PoolHandle::create()`, which both heap-allocates and sets the
flag. That keeps caller-driven stack `~Pool` (handles / tokens may still
observe the control block) separate from handle-tied heap domains that
self-delete when idle.

```text
Pool pool;                 // heap_owned_ = false
auto h = pool.handle();    // pins handle_refs; drop never delete's pool
~pool / leave scope        // mark_dead; caller-driven destruction

auto h = PoolHandle::create();  // new Pool + set_heap_owned()
// … allocate / free / copy handles …
// when last handle gone AND live_allocs == 0 → delete Pool
```

---

## LifetimeObserver (design)

`LifetimeObserver` is **independent of the allocator**. It solves a different
problem: deferred callbacks that must know whether an object still exists,
without forcing full `shared_ptr` ownership. Pool/slab never call into it.

### Control block

Each live observer family shares a heap-allocated `ControlBlock`:

| Field | Role |
|-------|------|
| `owner_count` | Atomic owner refs (the object that owns this block) |
| `observer_count` | Atomic weak refs (`getObserver()` views) |
| `retired` | Ensures only one releaser `delete`s the block when both counts hit zero |

`addRef` / `releaseRef` adjust the appropriate counter. When a release drives a
counter to zero *and* the other counter is already zero, the caller tries
`retired.compare_exchange` — the winner deletes the control block.

### Liveness check

```text
isAlive()  →  acquire-load owner_count  →  true iff count > 0
```

A **false** result synchronizes with the release that dropped the last owner
(`acq_rel` on that `fetch_sub`), so the observer can treat “not alive” as
happening-after teardown of owner-side control-block state. A **true** result
means “an owner ref still existed at the load” — it does **not** pin the object
or extend its lifetime.

### Owner vs observer

| Kind | How you get it | Effect on lifetime |
|------|----------------|--------------------|
| Owner | Derived object’s default ctor; an owner copy gets a new control block | Keeps its own block’s `owner_count` > 0 while held |
| Observer | `getObserver()`, or the public copy constructor | Does **not** keep the object alive |

Callbacks should capture `getObserver()`. An owner copy tracks only the new
object’s lifetime, and the public copy constructor makes an observer; neither
keeps the original alive.

### Move semantics

Move transfers the control-block pointer and ownership kind. The moved-from
object receives a **fresh** owner control block so its destructor remains
well-defined (it must still release something). That avoids double-free of the
shared block and keeps “every `LifetimeObserver` instance has a block” as an
invariant.

### Thread-safety model

| Situation | Safe? |
|-----------|--------|
| Concurrent `isAlive()` / `getCount` / ref adjust | **Yes** — atomics; no data race on counts |
| Concurrent `isAlive()` while another thread destroys the owner | **Yes** for the liveness bit |
| Same-thread / single-strand: `isAlive()` then use when destroy cannot overlap | **Yes** — complete pattern; no extra mutex required |
| Cross-thread: `isAlive()` then use object members while destroy can race | **No** — classic TOCTOU on the object; hold the same mutex/strand that covers destroy, or use `shared_ptr` / `weak_ptr` for upgrade-to-own |

Atomics close the **counter** race. They do not replace a protocol for
**member access** when use and destroy can race across threads. That is the same
rule as any shared mutable object — not a deficiency in `isAlive()`.

### Comparison (implementation stance)

| | `weak_ptr::lock()` | `LifetimeObserver::isAlive()` |
|--|--------------------|------------------------------|
| Result | Optional strong ownership | Boolean liveness |
| Pins object | Yes, if lock succeeds | No |
| Best when | You need to use the object without an external mutex | Strand/mutex already orders use vs destroy, or you only need a skip/go check |

API contracts: [mlvlib API — LifetimeObserver](../mlvlib/docs/API.md#lifetimeobserver).  
Teaching narrative: [CONCEPTS.md](CONCEPTS.md#observing-lifetime-without-owning).

---

## Thread safety & lock ordering

Concurrency follows the pool-vs-slab split: **`Pool` routing is lock-free**
because all alignment-class Slab registries (`slabs16`, `slabs32`, `slabs64`, `slabs128`)
are installed eagerly in `Pool()` and remain immutable for the pool’s lifetime.
Inside each thread-safe **`Slab`**, storage is partitioned across `K`
cache-line-aligned **`Shard`s** (`primary_shard_` inline + lazily allocated
secondary shards with `try_lock()` shard hopping under contention), each with
its own `Lock` protecting its `blocks_`, `block_available_map_`,
`trimmed_blocks_`, `address_index_`, `live_allocs_`, and cursor. Different size
classes—and threads hitting different shards within the same size class—run in
parallel with zero shared lock contention, and separate `Pool` instances share
no locks at all.

| Lock | Protects | Hold time intent |
|------|----------|------------------|
| Per-`Shard` `Lock` (`DefaultSlabLock` or `Pool(std::in_place_type<Lock>)`) | `blocks_`, `SlotFreemap`s, `block_available_map_`, `trimmed_blocks_`, `address_index_`, `live_allocs_`, cursor | Brief — bit ops, O(1) array index / O(log m) flat binary search; **never** holds OS `new[]` / `delete[]` |
| `SlabProxy::live_lock_` | `SlabProxy::live_allocs_` | Brief integer increment/decrement around unlocked OS `new[]` / `delete[]` |

**No OS heap calls under any shard lock:**
- **Growth (`Slab::allocateSlow`):** `shard.lock` is released before reserving
  global block budget (`tryReserveBlockBudget()` / `BlockBudgetGuard`) and
  calling `Block::allocateRawBuffer(block_bytes_)` (`::operator new[]`). The buffer is
  staged in a `Slab::RawBufferPtr` declared *before* re-acquiring
  `shard.lock`; after re-locking, `Slab` double-checks
  `tryAllocateInShardLocked` before publishing via `publishBlockBufferLocked`.
  Any redundant or exception-aborted buffer is freed by `~RawBufferPtr()`
  **after** `shard.lock` releases.
- **Trim (`Slab::reclaimEmptyBlocks`):** empty backing buffers are detached and
  collected into a local `to_free` vector under each `shard.lock` (one shard
  locked at a time, high-to-low); the actual `Block::freeRawBuffer()`
  (`::operator delete[]`) calls run **after** all shard locks are released.

### Compile-time lock policy selection

`Slab<Alignment, Lock = DefaultSlabLock>` is parameterized over any
`mlvlib::BasicLockable` (`mlvlib/lock_traits.hpp`). Because `Pool` stores slabs
behind `std::unique_ptr<ISlab>`, `Pool` itself stays non-templated while still
supporting both build-wide and per-pool lock selection:

| Mechanism | Scope | Options |
|-----------|-------|---------|
| `SPALLOCATOR_LOCK_*` (`slab_mutex.hpp`) / `./configure --with-lock-policy=` / `make LOCK_POLICY=` | Build-wide `DefaultSlabLock` | `spinlock` (`mlvlib::SpinLock`, default), `mutex` (`std::mutex`), `null` (`mlvlib::NullLock`) |
| `Pool(std::in_place_type<Lock>)` | Single `Pool` instance | Any `mlvlib::BasicLockable` (`SpinLock`, `std::mutex`, `NullLock`, custom) |

Key design points:

- **Zero overhead for `NullLock`:** `Shard::lock` uses `MLVLIB_NO_UNIQUE_ADDRESS`
  and `kCanShard` is `false` for `NullLock`, so `EmptyShardDir` compiles out all
  sharding (`K = 1`), `NullLock` adds zero bytes in `NDEBUG` builds, and
  `std::scoped_lock<NullLock>` compiles away completely.
- **Debug precondition checks:** internal helpers that require the shard lock
  (`publishBlockBufferLocked`, `reclaimShardLocked`,
  `resetRetainCapacityShardLocked`, `tryDeallocateUnhintedInShardLocked`,
  `findBlockForSlotInShardLocked`, `findBlockForSlotInShardConstLocked`) call
  `mlvlib::assert_lock_held(shard.lock)`, which verifies current-thread
  ownership in `!NDEBUG` builds for introspectable locks (`SpinLock`,
  `NullLock`) and compiles to a no-op for `std::mutex` and in `NDEBUG`.
- **Metadata without leaking the template:** `ISlab` and `Pool` expose
  `isThreadSafe()` and `lockPolicyName()` (driven by `mlvlib::lock_traits<Lock>`),
  allowing tests, benchmarks, and callers to guard concurrent paths explicitly.
- **Single-threaded safety:** `NullLock` provides no mutual exclusion and emits
  no TSan annotations. Concurrent access to a `NullLock` pool is a caller bug
  (caught by `NullLock` debug owner assertions in `!NDEBUG` and by TSan if
  accidentally raced).

### Ordering intent

- **Common allocate / free (any alignment class):** lock-free `DomainEngine::resolve_slab`
  / `resolve_slab_by_index` → single `Shard::lock` (never nested across shards or
  classes).
- **Cold growth (`allocateSlow`):** `shard.lock` → unlock → budget reserve &
  `new[]` → re-lock `shard.lock` → publish & take Slot → unlock → optional
  redundant `delete[]`.
- **Trim (`Pool::trim`):** acquires one `Shard::lock` at a time (high-to-low
  across shards), never two concurrently, and calls `delete[]` after releasing
  all shard locks.
- **`SlabProxy` (oversized):** OS `new[]` / `delete[]` run unlocked; brief
  `live_lock_` only for `live_allocs_` accounting.

Exact sequences live in `pool.hpp` / `pool_lifetime.hpp` / `impl/domain_engine.hpp` / `impl/block.hpp` /
`impl/slab.hpp` — treat those as source of truth if this summary drifts.

### Client-facing notes

| Client | Thread notes |
|--------|----------------|
| Concurrent `Pool::allocate` / free | Supported on one pool when `pool.isThreadSafe()` is `true` (`SpinLock` / `std::mutex`); single-thread / externally serialized for `NullLock` |
| Concurrent `Arena::allocate` / free | Same during the phase when `arena.isThreadSafe()` is `true`. Callers must quiesce every Arena call that touches `engine_`: allocate, free (`deallocate` / `try_deallocate`), factories, live-handle destruction, `trim()`, `stats()`, `live_allocation_count()`, `isThreadSafe()`, and `lockPolicyName()` before `dispose`, `reset`, or `~Arena`. Destroy `make_arena_shared` payloads derived from `std::enable_shared_from_this` while the Arena is live |
| `unique_pool_ptr` | Unique ownership — cross-thread handoff needs external sync on the pointer |
| `shared_ptr` from `make_pool_shared` | Standard atomic control-block refcounts |
| Multiple `Pool` instances | Separate domains; no shared locks between pools |
| `LifetimeObserver` | Allocator-independent; see its own thread model |

Prefer `std::scoped_lock` or `std::unique_lock` around slab locks so exceptions
cannot leave a lock held (`unique_lock` when early unlock / deferred lock is
needed).

---

## SpinLock (design summary)

`SpinLock` is provided by **mlvlib** (`mlvlib::SpinLock` in
`mlvlib/spinlock.hpp`) and used for **short** critical sections under each
`Slab` Shard's lock (and the `SlabProxy` live-set lock). It is intentionally not nested under `spallocator::` so it can be
reused outside the allocator. It models `BasicLockable` (`lock` / `unlock` /
`try_lock`) so `std::scoped_lock` / `std::unique_lock` work. Non-copyable,
non-movable. Full line-by-line analysis:
[SpinLock_Analysis.md](../mlvlib/docs/deepdive/SpinLock_Analysis.md).

### Why not always `std::mutex`?

Per-Shard critical sections are tiny (index a Block; flip freemap bits). A
spinlock that busy-waits briefly often beats sleeping a thread on uncontended or
lightly contended paths. Under prolonged contention the implementation **stops**
burning CPU and blocks via `std::atomic<std::uint32_t>::wait`. Embeds that prefer OS blocking
or zero-overhead single-threaded domains can select `std::mutex` or
`mlvlib::NullLock` at compile time (`--with-lock-policy=` / `LOCK_POLICY=` /
`Pool(std::in_place_type<Lock>)`).

### State

One `std::atomic<std::uint32_t>` holds three states: `kUnlocked` (0),
`kLocked` (1, held with no parked waiters), and `kContended` (2, held and
waiters may be parked). Acquisition is an acquire CAS from 0 to 1. Release is
a release exchange to 0 and calls `notify_one` only if the old state was
`kContended`. The protocol follows Drepper’s “Futexes Are Tricky”; see
[mlvlib IMPLEMENTATION](../mlvlib/docs/IMPLEMENTATION.md#spinlock-drepper-3-state-futex-protocol).

### `lock()` algorithm

```text
1. Fast path: CAS 0 → 1 (acquire); if won → TSan happens-after; return
2. Spin: for pauses in 1, 2, 4, 8, 16, 32
   a. CPU-pause that many times, then relaxed load
   b. If kContended → stop spinning
   c. If kUnlocked → CAS 0 → 1; if won → return
3. If not kContended: yield once, then try CAS 0 → 1 again
4. Park: loop while exchange(kContended, acquire) != kUnlocked
   → wait(kContended)
```

After `wait()` returns, the thread retries the exchange and does not assume
it owns the lock. A thread that acquires through the park loop leaves the
state at `kContended`, so its `unlock()` wakes any waiter still parked.

| Phase | Purpose |
|-------|---------|
| Single CAS | One atomic operation on the uncontended path |
| TTAS spin with doubling pauses | Short waits stay in user space and contenders spread out |
| One yield | Lets a preempted holder finish before anyone parks |
| `wait` / `notify` | CPU-efficient block under sustained contention |

`try_lock()` makes a single CAS from 0 to 1 and never waits.

### Memory ordering (intuition)

```text
Thread A                          Thread B
lock() [acquire]
  // writes protected data
unlock() [release]  ──happens-before──►  lock() [acquire]
                                           // sees A's writes
```

Relaxed loads in the spin/wait paths only decide *whether to try*; they are not
the synchronization edge. The acquire CAS / exchange and the release exchange are.

### ThreadSanitizer annotations

Custom locks are invisible to TSan unless happens-before is published:

| When | Annotation |
|------|------------|
| After successful acquire | `TSAN_ANNOTATE_HAPPENS_AFTER` → `__tsan_acquire` |
| Before the release exchange in unlock | `TSAN_ANNOTATE_HAPPENS_BEFORE` → `__tsan_release` |

Enabled when GCC defines `__SANITIZE_THREAD__` or Clang
`__has_feature(thread_sanitizer)`. Without them, TSan may false-positive on data
guarded only by `SpinLock`.

### Debug owner tracking

In non-`NDEBUG` builds, `SpinLock` stores the owning `std::thread::id` after a
successful acquire and asserts on `unlock` that the caller is that owner (then
clears the id before the release exchange). That catches double-unlock and
unlock-by-non-owner during development. Release builds omit the member and the
checks — do not mix debug and release TUs against the same `SpinLock` layout.

### Usage guidance

- Hold only for brief registry / bitmap work; do not call into user code under
  the lock  
- Prefer RAII (`std::scoped_lock` / `std::unique_lock`) over bare `lock`/`unlock`  
- API surface: [mlvlib API — SpinLock](../mlvlib/docs/API.md#spinlock)  

---

## Performance

### Complexity

| Operation | Hot / Amortized | Cold / Worst-case | Notes |
|-----------|-----------------|-------------------|-------|
| `DomainEngine::resolve_slab` (`selectClassIndex`) | **O(1)** | **O(1)** | Lock-free 256-byte `constexpr` LUT (`detail::kClassIndexLut`) + immutable array index |
| Alloc (size class, warm) | **O(1)** | **O(blocks/64 + slots/64)** | Per-Shard next-fit cursor fast path; CTZ word scans in `DynBitset` & `SlotFreemap` |
| Alloc (size class, grow / refill) | **O(1)** amortized + OS `new[]` | **O(1)** amortized + OS `new[]` | `new[]` runs **outside** all shard locks; `trimmed_blocks_` refill or geometric `blocks_` append + O(1) `address_index_` append |
| Free (`Pool`, `align ≥ 16` or compact-8 `slabs16`) | **O(1)** | **O(1)** | Direct `resolve_slab_by_index` + `(shard_id, local_idx)` + generation + exact slot address check; **zero address-index lookup, zero division** |
| Free (direct unhinted `Slab` / fallback 8B) | **O(1)** (`m = 1`) | **O(shards × log m)** (`m > 1`) | Single-Block range check when `m = 1`; lazy-sorted flat `address_index_` binary search + `offset / ElemSize` otherwise |
| `SpinLock` uncontended / `NullLock` | **O(1)** / **0** | Spin → backoff → `wait` | `NullLock` compiles away completely (and elides sharding) in `NDEBUG` |
| `SlabProxy` alloc/free | OS dependent | OS dependent | Unlocked `new[]`/`delete[]` + brief `live_lock_` accounting; no slot freemap or retention |
| `trim` (`reclaimEmptyBlocks`) | **O(classes × shards × blocks/64)** | **O(classes × shards × (blocks/64 + m))** | Word-level `find_prev_set` scans high-to-low across shards, batch `std::erase_if` on `address_index_`, pops trailing shells (with 4× hysteresis shrink), and frees `k` detached buffers **outside** all shard locks |

“Hot O(1)” alloc assumes `block_available_map_` keeps you on a non-full `Block`
and that the next-fit cursor lands on a free Slot (typical sequential / LIFO
churn). A pathological pattern (one free bit far from the cursor every time)
still walks words via `std::countr_zero` — O(slots / 64) inside a Block and
O(blocks / 64) across Blocks.

### Fragmentation

Always reason about **footprint vs class size**, not bare user size vs class.
Waste has three buckets:

1. Header bytes (`max(8, alignment)`)  
2. Internal slack inside the chosen class Slot  
3. Retained empty `Block` backing buffers until `trim` (RSS), plus ~32–88 B per
   trimmed `Block` shell in `blocks_` (reused O(1) on next growth)  

### Hot/cold codegen & `SPALLOCATOR_*INLINE` macros

`spallocator/impl/helper.hpp` defines three portable `#ifndef`-guarded
compiler-hint macros used across `Block`, `Slab`, `Pool`, and `alloc_header.hpp`
to control code layout, inlining budgets, and register pressure on the
allocation and deallocation fast paths:

| Macro | GCC / Clang | MSVC | Effect on **caller** | Effect on **callee** | Current call sites |
|-------|-------------|------|----------------------|----------------------|--------------------|
| **`SPALLOCATOR_COLD_NOINLINE`** | `[[gnu::cold, gnu::noinline]]` | `__declspec(noinline)` | Never inlined; branches leading to the call are treated as unlikely (`[[unlikely]]` inferred), keeping the hot path straight-line with minimal stack frame and zero EH landing-pad pollution | Optimized for size (`-Os`) and placed in `.text.unlikely` away from hot I-cache lines | `detail::throw*`, `Slab::allocateSlow`, `Slab::findAvailableBlockLocked`, `Slab::initSecondaryShards`, `Slab::publishSlabActive`, `Block::allocateSlotSlow`, `detail::restoreAllocHeaderOnFailure`, `SlabLifetimeHook::tryPinIfOrphanedHeapPool` |
| **`SPALLOCATOR_NOINLINE`** | `[[gnu::noinline]]` | `__declspec(noinline)` | Never inlined; keeps the primary hot path compact, avoids callee-saved register spills, and allows tail-call dispatch | Compiled at **full `-O3`** in normal `.text` and free to inline its own callees | `Slab::deallocateUnhinted`, `Slab::allocateContended` |
| **`SPALLOCATOR_ALWAYS_INLINE`** | `[[gnu::always_inline]] inline` | `__forceinline` | Forced inline into caller even when compiler cost heuristics hesitate around lock guards or template wrappers; keeps register-returned structs (`AllocateItemResult`) in registers | Inline linkage preserved for header-defined templates | `Slab::tryAllocateInShardLocked`, `Slab::allocateSlotFromBlockLocked` |

**Why throws are outlined into non-template `detail::throw*` helpers:**
In C++, writing `throw std::invalid_argument(std::format(...))` directly inside
`Slab::allocateItem()` or `Slab::deallocateItem()` forces the compiler to keep
`std::format` buffers, `std::string` destructors, and exception-handling unwind
landing pads inside the hot function's frame — even though those branches are
never taken in normal execution. That has three compounding costs:
1. **Stack frame & spill tax:** extra callee-saved registers are pushed/popped in
   the prologue/epilogue on *every* hot call, even when the fast path returns
   without throwing.
2. **Inlining-budget collapse:** the bloated IR pushes `allocateItem()` /
   `deallocateItem()` over the compiler's inline threshold so tiny helpers like
   `tryAllocateInShardLocked()` stop inlining.
3. **Template code bloat:** `Slab<Alignment, Lock>` is still instantiated per
   alignment × lock policy (far fewer times than the old per-`ElemSize` model).
   Calling non-template `[[noreturn]] SPALLOCATOR_COLD_NOINLINE` helpers shares
   one cold throw implementation across every `Slab` instantiation and reduces
   each error check in the hot function to a single conditional branch to a cold
   tail call.

**Why `SPALLOCATOR_NOINLINE` is distinct from `SPALLOCATOR_COLD_NOINLINE`:**
Unhinted frees (direct `Slab::deallocateItem(ptr)` / fallback 8B headers) and
contended multi-thread shard hopping (`Slab::allocateContended`) are *not* error
paths — under workloads that hit them, they run on every operation. Marking them
`[[gnu::cold]]` would compile them at `-Os` in `.text.unlikely` and discourage
inlining inside them. Using plain `SPALLOCATOR_NOINLINE` gets the best of both
worlds:
- The hinted path in `Slab::deallocateItem()` and the uncontended fast path in
  `Slab::allocateItem()` stay compact with minimal callee-saved spills and
  tail-call `deallocateUnhinted()` / `allocateContended()` when needed.
- Those secondary paths themselves still compile at full `-O3` in `.text` and
  inline their inner helpers (`findBlockForSlotInShardLocked()`, `tryAllocateInShardLocked()`).

**Data-cache counterpart (hot-first, cache-line-aligned `Shard` layout):**
Just as the macros separate hot and cold *instructions* into different cache
lines, each `Slab::Shard` is aligned to `mlvlib::hardware_destructive_interference_size`
(when `kCanShard`; 128 B on Apple Silicon, typically 64 B elsewhere) to
prevent false sharing between threads, placing hot per-op fields (`lock`,
`blocks_`, next-fit cursor, `live_allocs_`) in the leading cache line and
moving growth/trim/unhinted-lookup metadata (`block_available_map_`,
`live_block_count_`, `address_index_`, `trimmed_blocks_`) behind them.

### Scalability levers

| Lever | Effect |
|-------|--------|
| Lock-free `DomainEngine::resolve_slab` (256B LUT) + per-`Shard` locks with lazy sharding & `try_lock` hopping | Different size classes and concurrent threads within the same hot size class proceed in parallel with zero pool-wide lock |
| Dispersed per-`Shard` `live_allocs_` + sticky `non_empty_slabs_` | Eliminates Pool-global atomic RMW contention on every alloc/free |
| Out-of-lock `allocateSlow` / `reclaimEmptyBlocks` | OS heap / `mmap` / page-fault latency never holds any shard lock |
| O(1) header-hinted free (`align ≥ 16` and compact-8 `slabs16`) + encoded `class_index` | Shorter shard-lock hold time and direct `resolve_slab_by_index` dispatch on free |
| Lazy-sorted flat `address_index_` (unhinted fallback) | Contiguous 16 B/entry binary search replaces per-Block `std::map` nodes; faster unhinted bulk frees and cleaner glibc coalescing on `~Pool()` |
| Hot/cold codegen split (`SPALLOCATOR_*INLINE`) & hot-first `Shard` layout | Keeps `allocateItem` / `deallocateItem` compact in I-cache with minimal register spills and hot metadata in the leading cache line without false sharing |
| Multiple pools | Isolate tenants; reduce cross-talk and lock sharing |
| Compile-time `Lock` policy (`NullLock` / `std::mutex` / `SpinLock`) | Eliminates atomic TAS cost and sharding overhead completely for single-thread domains |
| Eager Slabs + selective first-Block | Lock-free resolve on all alignment classes; cold RSS only for configured warm classes |
| `trim` | Synchronously reclaims empty `Block` buffers across shards after spikes without a background thread |
| `SlabProxy` | Avoids forcing huge objects through size-class bookkeeping |

Measure before moving to an intrusive freelist — `SlotFreemap` + next-fit CTZ
remains deliberate simplicity until profiles disagree.

### P4 re-baseline (measure-gated hot path)

**Historical.** These numbers were measured in November 2026 on the
`PR-CMM-alignment` tip after SpinLock N1a, `SlotFreemap` (N2b), and P2
(`22f7439` era). They predate later hot-path work, including `DomainEngine`,
and do not describe the current build. For current numbers run
`make bench BUILD_TYPE=release` and `make profile` with the on-demand harness;
absolute ns are host-specific.

**Historical release ratios (single run, default align, iters 300k):**

| Scenario | `::new` | `Pool` | `Slab<16>` |
|----------|---------|--------|---------------|
| LIFO churn (16B pair) | 1.0× (24.5 ns) | ~3.0× | ~1.8× |
| Multi-size mix | 1.0× | ~2.4× | n/a |
| Bulk alloc / free | 1.0× / 1.0× | ~0.84× / ~4.8× | ~0.45× / ~4.0× |

**Historical `perf` (LIFO `pool`):** top symbols are `Slab::allocateItem` /
`deallocateItem` and `Pool::allocate` / `try_deallocate`. No standalone
freemap/CTZ, `std::map`, virtual thunk, or `SpinLock::lock_contended` hotspot.
Annotate shows **uncontended** `SpinLock` TAS (`xchg`) as a large share of
samples *inside* the slab methods — lock cost without contention.

**Go / no-go (classic P4 candidates):**

| Candidate | Decision |
|-----------|----------|
| Collapse polymorphic `ISlab` targets on mixed-size traffic | **Done for size-class ladders** — each alignment class uses one `Slab<Alignment, Lock>` type (runtime `elem_size`). Dropping hot-path `ISlab` (non-virtual / trampoline calls) was tried and **abandoned** (monomorphic same-class lifo regress on Apple clang). |
| Intrusive freelist | **Deferred** — scan/freemap not dominating post-`SlotFreemap` |
| Denser free address map | **Done** after P4 — O(1) header-hinted free, with a flat `address_index_` for the unhinted fallback |
| Pluggable `SpinLock` vs `std::mutex` | **Done** after P4 — compile-time `SpinLock`, `std::mutex`, or `NullLock` |

No hot-path code shipped in P4. Optional future probe (separate from this list):
reduce per-op lock acquisitions if the TAS tax remains the primary gap vs
`::new` after further workload-shaped profiles.

### Comparative baselines (`make bench`)

On-demand harness: `bench/bench_allocators.cpp` via `make bench` (not part of
`make test` / default `all`). Prefer `BUILD_TYPE=release`. The `bench` and
`profile` make goals force `ENABLE_COVERAGE=no` so gcov arcs do not inflate
ns/op.

```bash
make bench BUILD_TYPE=release
make bench BUILD_TYPE=release BENCH_ARGS='--threads=4'
make bench BUILD_TYPE=release BENCH_ARGS='--backend=new,locks'  # SpinLock vs std::mutex vs NullLock
make bench BUILD_TYPE=release BENCH_ARGS='--align=32'   # Pool vs ::new alignment-class-32 spot
make bench BUILD_TYPE=release BENCH_ARGS='--align=64'   # Pool vs ::new alignment-class-64 spot
make bench BUILD_TYPE=release BENCH_ARGS='--scenario=lifo --backend=pool'
make bench BUILD_TYPE=release \
  BENCH_ARGS='--scenario=chase --backend=new,pool --align=64'   # WS pointer-chase cliffs
```

Compares `::operator new`, `spallocator::Pool`, `spallocator::PoolMemoryResource`
(`--backend=pool_pmr`; virtual dispatch over Pool),
`std::pmr::unsynchronized_pool_resource`,
`std::pmr::synchronized_pool_resource` (multi-thread), and bare `Slab<16>`
(16B churn). Prints **ns/op** and **ratio vs `::new`** for warmed LIFO churn,
randomized multi-size mix (by default `--size-mix=class`: equal weight per
reachable size class in 32–1024 at the exact-fit user size; `--size-mix=uniform`
gives uniform user sizes in `[16, 1024]`), alloc-then-free-all,
and optional multi-thread multi-size churn (`--threads=N`). Size picks use
per-thread `std::minstd_rand` seeded from a fixed key plus worker index
(repeatable). Pass `--pool-stats` to dump `PoolStats` / slab retained bytes
after scenarios (off by default). Absolute ns are host/toolchain-specific;
re-run after compiler or stdlib upgrades and compare ratios on the same machine.

**Pointer-chase locality sweep (`--scenario=chase`)** — bench-only, not part of
`--scenario=all`. Dependent loads (`p = p->next`) over rings while sweeping
working-set sizes. Default WS list comes from sysfs cache sizes when readable,
else fixed presets; override with `--ws-bytes=`. Modes: **calibrate** (one
contiguous `new[]` buffer), **pool** spatial/random, **`::new`** spatial/random.
Useful flags: `--stride=64`, `--link=spatial|random|all`, `--chase-loads=N`,
`--align=16|64`. Read ns/load plateaus as L1/L2/L3/DRAM cliffs; knees mark
capacity.

Filters (for focused timing or profiling):

| Flag | Values | Notes |
|------|--------|-------|
| `--scenario=` | `lifo`, `multi`, `bulk`, `threaded`, `chase`, `all` (comma-ok) | Default `all` (**excludes** `chase`). `chase` = WS pointer-chase locality sweep |
| `--ws-bytes=` | e.g. `4K,32K,256K,2M,32M` | Chase WS list (default: sysfs / presets) |
| `--stride=` | bytes (default **64**) | Chase node stride; multiple of pointer size |
| `--link=` | `spatial`, `random`, `all` | Chase ring link mode (default `all`) |
| `--chase-loads=` | N | Dependent loads per cell (default scales with `--iters`) |
| `--backend=` | `new`, `pool`, `pmr_unsync`, `pmr_sync`, `slab16`, `pool_pmr`, `all`, `pool_spin`, `pool_mutex`, `pool_null`, `slab16_spin`, `slab16_mutex`, `slab16_null`, `locks` | Inapplicable combos are skipped with a note (including `pool`/`pool_pmr` when built with `LOCK_POLICY=null` and `pool_null` in `threaded`); without `new`, ratios show `n/a`. `locks` expands to all six per-lock backends for side-by-side comparison. `slab16*` participates in `lifo` and `bulk`. `pool_pmr` shows PMR virtual tax vs raw `pool` |
| `--pool-stats` | (flag) | Opt-in `[PoolStats]` / slab retained dumps after scenarios |
| `--batch=` | Per-thread live batch for `threaded` (default **1024**) | Peak live ≈ `threads×batch`; sized for multi-buffer growth under `--size-mix=class` |
| `--size-mix=` | `uniform` or `class` (default **class**) | `class` = equal weight per reachable alignment-class-16 size class (exact-fit user size); better multi-slab coverage than uniform bytes |

Default alignment is `kDefaultAlignment` (typically 16; full comparative suite).
`--align=8` remains available for an 8-byte-header comparison; `--align=32`
and `--align=64` are Pool vs `::new` LIFO spot-checks for high-align
alignment-class/header tax (not a full alignment matrix).

`SlabTest.AllocFreeChurnMicrobench` remains a light GTest smoke/`RecordProperty`
check for the slab engine; use `make bench` for comparative baselines.

### Profiling (`make profile`)

`BUILD_TYPE=profile` is release-equivalent (`-O3 -DNDEBUG`) plus `-g` and
`-fno-omit-frame-pointer` so Linux `perf` / Hotspot can unwind stacks. The
`profile` goal builds that binary, runs `perf record` into
`obj/profile/perf.data`, and prints a short `perf report` summary.

```bash
make profile BENCH_ARGS='--scenario=lifo --backend=slab16 --iters=2000000'
make profile BENCH_ARGS='--scenario=lifo --backend=pool --iters=2000000'
make profile BENCH_ARGS='--scenario=lifo --backend=pool --align=32 --iters=2000000'
# Full interactive report / GUI:
#   perf report -i obj/profile/perf.data
#   hotspot obj/profile/perf.data
```

Pin one scenario and one backend so samples concentrate on the path under study.
Compare Slab-only vs Pool to separate engine cost from Pool routing/header work.
Do not treat sanitizer or coverage builds as profile baselines.

### Header-path perf habits

Practices for measuring and evolving the current front-header alloc/free path:

| Habit | Practice |
|-------|----------|
| Fair ratios | `make bench` / `make profile` only — both force `ENABLE_COVERAGE=no`. Prefer `BUILD_TYPE=release` for ns/op. |
| Split alloc vs free | Profile `lifo` (paired) and `bulk` (alloc-then-free-all) separately; compare `--backend=slab16` vs `pool` to compare header write/validate with freemap work. Caveat: `slab16` calls `deallocateItem` without hints, so its free takes the unhinted lookup while `pool` uses the O(1) hinted path. Use `make profile` with one scenario + one backend. |
| Locality | `--scenario=chase` (opt-in) for payload working-set cliffs; not a substitute for LIFO latency. |
| Lock scope | Free holds **no** pool-wide lock across slab work — only the per-Shard lock (`SpinLock` by default) inside `deallocateItem`. Keep it that way unless a profile forces a different design. |
| Fail closed | Validate header geometry (size / magic / footprint / base alignment) **before** freemap flips; peek only the fixed bytes behind the user pointer. |
| Integrity tax | Headers today use magic + sizes (no CRC). Add optional CRC / `-march=native` only if a build gate and profiles show the cost is worth it. |

If `perf record` fails with “Access to performance monitoring…”, the profile
binary was still built under `obj/profile/`. Relax
`kernel.perf_event_paranoid` for your session (often `1` or `2`), or grant
`CAP_PERFMON`, then re-run `make profile`. You can also time the binary
directly: `./obj/profile/bench_allocators --scenario=lifo --backend=slab16`.

---

## Debugging & sanitizers

| Build | Role |
|-------|------|
| `BUILD_TYPE=addrsan` (default without `config.mk`) | ASan + LSan + UBSan; header poison on free |
| `BUILD_TYPE=threadsan` | TSan only by default (UBSan opt-in via `ENABLE_UBSAN=yes`; pairing causes false `pipe`/`IsAccessibleMemoryRange` races under GCC); exercises locks / annotations |
| `BUILD_TYPE=release` | `-O3 -DNDEBUG`; coverage off by default |
| `BUILD_TYPE=coverage` | debug flags (`-DDEBUG -O0 -g`) + gcov into **`obj/coverage`** (isolated from `obj/debug` / `obj/release`) |
| `BUILD_TYPE=memsan` | Valid locally when host provides instrumented C++ runtime/gtest; **omitted from CI** |
| `-DVDEBUG` | Verbose `debug_println` macros (args evaluated only when verbose; slab create/alloc/free, …) |

Sanitizer instrumentors are mutually exclusive at configure time (ASan/LSan vs
MSan vs TSan); UBSan may combine. `memsan` and `threadsan` always apply the
matching `-fsanitize=` flags, so a bare `make BUILD_TYPE=threadsan` cannot
silently omit TSan. `addrsan` follows `ENABLE_ASAN`, `ENABLE_LSAN`, and
`ENABLE_UBSAN`. A default `./configure` (`release`) sets those to `no`, so
with that `config.mk` use `./configure --build-type=addrsan` or pass
`ENABLE_ASAN=yes ENABLE_LSAN=yes ENABLE_UBSAN=yes` to `make`.

### Static analysis (clang-tidy)

`make tidy` is a **code-variant** gate (not a sanitizer substitute and not part
of Validation’s ASan/TSan matrix). It regenerates a gitignored
`compile_commands.json` for **`demos/demo_tidy_surface.cpp`** (gtest-free
feature surface; omit tester / other demos / bench) under `BUILD_TYPE=debug`
with coverage off, then runs `clang-tidy` against the checked-in `.clang-tidy`
policy. Header diagnostics are limited to `spallocator/` (`HeaderFilterRegex` +
`ExcludeHeaderFilterRegex` for mlvlib/gtest/system; `SystemHeaders: false`).
CI runs a dedicated **clang-builder** workflow (`.github/workflows/clang-tidy.yml`)
on every push/PR with `--with-cxxstd=auto`.

`make coverage` (or `./configure --build-type=coverage`) forces
**`BUILD_TYPE=coverage`** → **`obj/coverage`** (debug codegen + gcov; does not
contaminate `obj/release` or `obj/debug`), runs **tester** and
**demo_tidy_surface**, then merges their per-binary `.gcda` into one
`spallocator/` line summary via `ci/merge-gcov.py` (sums hits by source:line so
header-only instantiations from both TUs combine). The merge also writes
`obj/coverage/coverage-summary.txt` and `coverage-summary.md`. CI
(`.github/workflows/coverage.yml`, clang-builder) appends the markdown to
`$GITHUB_STEP_SUMMARY` and uploads both files as the **`coverage-summary`**
artifact. Optional local alternative:
`gcovr -r . --filter 'spallocator/' --object-directory=obj/coverage`.

`runtime_assert` is debug-only (`if constexpr`); release compiles it out. Use
real throws / error returns for caller mistakes that can happen in production
(bad alignment, huge size, bad free via throwing `deallocate`).

When chasing freemap corruption, prefer addrsan builds: poisoned headers catch
use-after-free into metadata; interior frees should throw before flipping bits.

---

## Known limits & readiness

Solid for concurrent service use of Pool, Arena, slabs, smart-pointer helpers,
`PoolAllocator`, and `ArenaAllocator`, with the following explicit limits:

| Topic | Status |
|-------|--------|
| Pool destroy while clients hold pointers | **Addressed** — orderly death (owners first); leftover owners are misuse and undefined behavior. Dispose-with-owners is Arena. Heap auto-retire via `PoolHandle::create()` |
| Alloc bit scan | Next-fit + CTZ (`SlotFreemap` + `DynBitset::find_next_set`, production); freelist deferred |
| Free routing / address index | **O(1)** indexed routing via header hints (`align ≥ 16` and compact-8 `slabs16` `align 4/8`); **O(1)** single-Block / **O(log m)** lazy-sorted flat `address_index_` binary search for direct unhinted `Slab` frees and fallback 8B headers |
| Trimmed Block shells | `trim()` frees ≥8 KiB backing buffers outside all shard locks and synchronously pops trailing trimmed `Block` shells (with 4× hysteresis `shrink_to_fit`, never during `deallocateItem`); interior trimmed shells below a live higher-index Block stay at ~32–88 B for O(1) refill until the tail empties |
| Fixed size-class ladders | Deliberate; exact-pack buffers within classes; non-ladder shaping is backlog R2 |
| Lock type | **Done** — compile-time selectable (`mlvlib::SpinLock` default, `std::mutex`, or zero-overhead `mlvlib::NullLock` for single-thread domains) via `--with-lock-policy=` / `LOCK_POLICY=` or `Pool(std::in_place_type<Lock>)` |
| `ISlab` virtuals | Kept as the registry façade; each ladder is one `Slab<Alignment, Lock>` type (shared vtable). Non-virtual hot-path calls abandoned. |
| MSan in CI | Deferred pending host instrumented runtime |
| Metrics API | `PoolStats` / `Pool::stats()` (HWMs always; alloc/free tallies opt-in via `SPALLOCATOR_POOL_COUNTERS`); richer per-class breakdown later |
| C API | C++ only today; C99 wrapper is backlog R4 |

These are engineering follow-ons, not soft-pedaled “educational” gaps. Pool
lifetime vs clients is covered under [Pool lifetime](#pool-lifetime-controlblock--poolhandle)
and [API.md](API.md); remaining rows are scale/API surface, not silent UB.

---

## Future work

### CMM alignment status

Roy / C++ Memory Management alignment pass on `PR-CMM-alignment`:

| Phase | Status |
|-------|--------|
| P0 docs (when-to-use / Roy mapping) | **Done** |
| P1 baselines (`make bench` / `make profile`) | **Done** |
| P2 `PoolMemoryResource` | **Done** |
| P3 size-based / bump arena peer | **Deferred** (see backlog) |
| P4 measure-gated hot path | **Done** (measure-only in P4; some candidates shipped later) |
| P5 modern safety hygiene | **Done** (docs); language contracts toolchain-deferred |

### Near-term / opportunistic

- Per-class breakdown on top of `PoolStats` (counters/HWMs already shipped)  
- Intrusive freelist — **deferred** (P4 re-baseline; revive if scan dominates)  
- Denser free address lookup — **done** (O(1) header-hinted free; flat `address_index_` fallback)  
- Further `ISlab` hot-path removal (non-virtual trampolines) — **declined**  
- Thread-local caches; NUMA-aware buffers  
- Lock-free fast paths / fewer per-op lock acquisitions if TAS tax remains primary  
- Configurable SpinLock backoff parameters  
- **C++26 language contracts** (`pre` / `post` / `contract_assert` on allocate/deallocate) — **deferred**: `-std=c++26` may already be selected while contract syntax is still unsupported on current clang; keep prose + runtime checks until a clean probe compiles under default `./configure`  
- Destroying delete — **documented non-goal** for the generic pool; possible future type-local facade only  

### Research / design backlog

| Item | Notes |
|------|--------|
| Non–fixed-class buffer shaping | Drop ladders entirely; buffers already exact-pack within classes (`kSlabTargetBytes` / multiplier) |
| Pool lifetime vs smart pointers | **Done** — ControlBlock / Handle / token observers; Pool orderly + heap retire; Arena dispose |
| Bump / size-based arena facility | **Deferred** — true bump (cursor, empty individual free) does not map onto slab recycling; do not ship as a Pool façade or dual-mode `Slab`. Closest shipped path: **Arena** `dispose` / `~Arena` bulk reclaim. If revived: peer domain to `Pool`/`Arena`, private chunk list or extracted buffer-ownership substrate (not freemap/headers). Unlock when allocate-forward / free-never needs exceed what Arena dispose covers. See [CONCEPTS - Choosing a memory strategy](CONCEPTS.md#choosing-a-memory-strategy). |
| PMR `memory_resource` adapter | **Done** — `PoolMemoryResource` in `pool_pmr.hpp` (additive; virtual cost); keep `PoolAllocator` as the primary / non-virtual STL path |
| Baseline ratio benches | **Shipped** — `make bench` (`bench/bench_allocators.cpp`); re-check after toolchain upgrades |
| C99 wrapper | Opaque pool handle API for C callers |
| Pluggable lock primitive | **Done** — `Slab<Alignment, Lock = DefaultSlabLock>` + `mlvlib::lock_traits` / `NullLock` + `Pool(std::in_place_type<Lock>)` + `--with-lock-policy=spinlock\|mutex\|null` |
| Fail-closed allocate policy | Optional opt-in for `Pool`: refuse `SlabProxy` spill for oversized requests (timing-critical / bounded domains), throwing instead of falling back. `Arena` already refuses oversized requests with `std::out_of_range`, and both domains throw at the per-class Block cap |
| C++26 language contracts | **Deferred** — wait for toolchain contract syntax under default `-std=c++26` |
| Destroying delete (typed) | **Non-goal** for generic `Pool` / `PoolDeleter`; future type-local path only |

---

## Demos & tests

| Artifact | Proves |
|----------|--------|
| `test/tester.cpp` | Slab growth/trim/`DynBitset` scaling, Pool / Arena routing/alignment/header validation, multi-thread domain use, smart-pointer exception safety, PoolHandle / Arena token lifetime, lock-policy parity, Pool death-order and Arena dispose-with-owners. SpinLock and LifetimeObserver tests live in mlvlib |
| `test/mt_torture_helpers.hpp` + `*Torture*` / TrimStorm gtests | Block / Slab (size-class only) / Pool MT stress under release/addrsan/threadsan; suite MT workers via `configuredTestThreads()` (`--threads=N` or `SPALLOCATOR_TEST_THREADS`, default `hardware_concurrency() * 8 / 10`); `SPALLOCATOR_TORTURE_ROUNDS` / `SPALLOCATOR_TORTURE_STAGGER_US` for local soak; TrimStorm stays the focused concurrent-trim canary |
| `PoolApiBoundaryTest.*` | Black-box public Pool / `selectClassIndex` / `PoolAllocator` contracts (alignment, reject paths, cross-pool free, trim vs live, large path, MT churn) — no header/freemap inspection |
| `ArenaTest.*` | Dispose / reset leftover unique and shared handles, retain-capacity, lock-policy parity, oversize reject |
| `ArenaApiBoundaryTest.*` | Public-API Arena MT stress: churn, concurrent trim, multi-Arena isolation, per-thread `NullLock` Arenas, concurrent reset epochs with tracked deleters |
| `demos/demo_spalloc_shared_ptr.cpp` | Pool as domain + `make_pool_shared` + `shared_ptr`s held in an STL container |
| `demos/demo_pool_pmr.cpp` | `PoolMemoryResource` + `pmr::vector`, vs `PoolAllocator`, in-demo tracing decorator |
| `demos/demo_orderly_vs_arena.cpp` | Orderly Pool vs Arena dispose/reset (production peer sketch) |
| mlvlib `demos/demo_lifetime_observer.cpp` | Single-strand vs mutex-guarded cross-thread observer patterns |

Prefer `make test` under `addrsan` for day-to-day; add `threadsan` when touching
locks or observer atomics. Commands:
[README — Quick Start](../README.md#quick-start).
