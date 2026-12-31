# Concepts Guide

Learning-oriented companion to the library. This document explains *what*
problems **pools**, **slabs**, size classes, bitmaps, locks, and intrusive
lifetime tracking are solving — and *why* those ideas show up in production
systems — with room for an educational tone that the more operations-focused
[IMPLEMENTATION.md](IMPLEMENTATION.md) keeps lighter on.

**Pool and slab are different ideas.** A pool is a *lifetime / ownership /
isolation* boundary for a set of allocations. A slab is a *layout and recycling*
strategy for fixed-size slots. This library’s `Pool` type *uses* many `Slab`s
(plus a large-allocation path); neither concept subsumes the other.

**Terminology:** Pool / Arena → **Slab** (size-class engine) → **Block** (mapped
chunk) → **Slot**. See [terminology-glossary.md](terminology-glossary.md).

For signatures, parameters, and contracts, see [API.md](API.md). Build and run
instructions stay in the [root README](../README.md).

**Framing:** The code is aimed at production services first. Clear structure and
solid defaults also make it a strong base for teaching allocator and concurrency
fundamentals. Teaching is a byproduct of the same design choices — not a reason
to weaken them.

---

## Table of contents

- [How to read this guide](#how-to-read-this-guide)
  - [Reading path (short tour)](#reading-path-short-tour)
- [Pool vs Arena use cases](#pool-vs-arena-use-cases)
- [What is a pool, and why use one?](#what-is-a-pool-and-why-use-one)
- [What is a slab, and why use one?](#what-is-a-slab-and-why-use-one)
- [How this library composes them](#how-this-library-composes-them)
- [Size classes & fragmentation](#size-classes--fragmentation)
- [Headers beside the payload](#headers-beside-the-payload)
- [Slots, bitsets, and growth](#slots-bitsets-and-growth)
- [Finding a pointer’s owning Block](#finding-a-pointers-owning-block)
- [Locking & contention](#locking--contention)
- [RAII on a custom pool](#raii-on-a-custom-pool)
- [Observing lifetime without owning](#observing-lifetime-without-owning)
- [Putting the pieces together](#putting-the-pieces-together)
- [Concepts illustrated](#concepts-illustrated)
- [Choosing a memory strategy](#choosing-a-memory-strategy)
- [Terminology](#terminology)
- [Further reading](#further-reading)
- Short ownership path: [learning/](learning/) (L01–L05, including L04a and L04b)

---

## How to read this guide

Suggested path:

1. [Root README](../README.md) — build, test, demos; get something running  
2. **This doc** — build intuition for the moving parts  
3. Optional short tour: [learning/](learning/) — prologue + ownership
   foundations (L00, then RAII → unique → shared → Pool deleters → Arena
   tracked deleters → post-destroy Arena owners → throw-safe factories)
   with diagrams  
4. [API.md](API.md) — call the types correctly  
5. [IMPLEMENTATION.md](IMPLEMENTATION.md) — invariants and trade-offs when you
   change or audit the code  

You can also skim sections out of order. Each section tries to stand alone with
a short “why it matters” and a pointer into API or IMPLEMENTATION when you want
mechanics.

### Reading path (short tour)

A compact tour of the ideas that matter most in production use of this library
(and as a checklist when auditing or teaching from the repo). Links stay inside
slab-pool-allocator / mlvlib docs and demos — not a separate course outline.

1. [Pool vs Arena use cases](#pool-vs-arena-use-cases) — which type, and stack/scope vs heap  
2. [What is a pool, and why use one?](#what-is-a-pool-and-why-use-one) — named
   lifetime / isolation domain  
3. [What is a slab, and why use one?](#what-is-a-slab-and-why-use-one) — fixed-size
   recycling (orthogonal to “pool”)  
4. [How this library composes them](#how-this-library-composes-them) — hierarchy
   Pool / Arena → Slab → Block → Slot; Item vs user pointer  
5. [Size classes & fragmentation](#size-classes--fragmentation) — footprint +
   alignment classes, not bare `sizeof(T)`  
6. [Headers beside the payload](#headers-beside-the-payload) — free recovers
   layout without a caller size  
7. [Slots, bitsets, and growth](#slots-bitsets-and-growth) — freemaps, durable
   Block indices, trim shells  
8. [Finding a pointer’s owning Block](#finding-a-pointers-owning-block) — O(1)
   verified hints vs cold fallback  
9. [Locking & contention](#locking--contention) — lock-free Pool routing;
   per-Shard locks; `SpinLock` lives in **mlvlib**  
10. [RAII on a custom pool](#raii-on-a-custom-pool) — orderly **Pool** vs dispose
   **Arena**; tokens / handles ([API](API.md#lifetime-models))  
11. [Choosing a memory strategy](#choosing-a-memory-strategy) — Pool vs Arena;
    bump peer deferred  
12. [IMPLEMENTATION — Future work](IMPLEMENTATION.md#future-work) — Done /
    Deferred / Abandoned backlog (measure-gated)  

**Runnable companions** (after `make demo`):

| Demo | Illuminates |
|------|-------------|
| [`demo_hello_unique`](../demos/demo_hello_unique.cpp) | Minimal `Pool` + `make_pool_unique` (RAII pairing) |
| [`demo_unique_move`](../demos/demo_unique_move.cpp) | Exclusive ownership moves across a call |
| [`demo_shared_minimal`](../demos/demo_shared_minimal.cpp) | Shared ownership / `use_count` |
| [`demo_token_vs_handle`](../demos/demo_token_vs_handle.cpp) | Token vs handle pins / heap retire |
| [`demo_orderly_vs_arena`](../demos/demo_orderly_vs_arena.cpp) | Orderly **Pool** vs **Arena** dispose/reset (production peer sketch) |
| [`demo_exception_array`](../demos/demo_exception_array.cpp) | Array factory strong guarantee |

Vocabulary lock: [terminology-glossary.md](terminology-glossary.md).

---

## Pool vs Arena use cases

**Pool** and **Arena** are both first-class, production-ready public types. They
share slab storage underneath. They differ in **when the domain object may die
relative to the allocations stored in it**. `Domain` is optional prose for “a
Pool or an Arena”; callers construct **Pool** or **Arena**.

### Two scopes

Keep these lifetimes separate:

- **Domain object scope** — the Pool or Arena itself: `Pool pool;`,
  `std::unique_ptr<Pool>`, `Arena arena;`, `std::unique_ptr<Arena>`,
  `PoolHandle::create()`.
- **Allocation scope** — things stored *in* that domain:
  `make_pool_unique<Type>`, `make_pool_shared<Type>`,
  `make_arena_unique<Type>`, `make_arena_shared<Type>`, and containers.

`Type` from `make_pool_unique<Type>` / `make_pool_shared<Type>` lives in the
Pool’s slabs. The smart pointer that holds it is a separate handle. Same for
`make_arena_unique<Type>` / `make_arena_shared<Type>`. Stack/scope versus heap
below is about the **Pool or Arena object**, not about those allocation smart
pointers.

### Two primary use cases

**Use Pool** when the allocation domain is a long-lived **namespace**:

- Many independent allocate / free cycles over the life of a service, shard, or
  component.
- Allocated objects have real destructors, or you use STL containers
  (`PoolAllocator`, Pool PMR).
- Death order is orderly: destroy `make_pool_unique<Type>`,
  `make_pool_shared<Type>`, and containers **first**, then destroy the Pool
  object. A `weak_ptr` from `make_pool_shared` still holds the combined Pool
  block until that weak pointer drops.

**Use Arena** when the allocation domain is a **phase**:

- A request, job, connection, or other bounded unit of work allocates freely
  while the phase runs.
- You want one bulk reclaim (`dispose` / `reset` / `~Arena`) at the end of the
  phase.
- Quiesce every Arena call that touches `engine_` before
  `dispose` / `reset` / `~Arena`: allocate, free (`deallocate` /
  `try_deallocate`), factories, live-handle destruction, `trim()`,
  `stats()`, `live_allocation_count()`, `isThreadSafe()`, and
  `lockPolicyName()`. Leftover `make_arena_unique<Type>` /
  `make_arena_shared<Type>` results may still exist after that quiescent
  phase end; their deleters no-op and skip `~T()`. Concurrent leftover
  handle drop during phase end is undefined. `make_arena_shared` payloads
  derived from `std::enable_shared_from_this` must be destroyed while the
  Arena is still live. Prefer orderly teardown on Arena while it is still
  alive when destructors must run.

### Two primary sub-use-cases: stack/scope vs heap

After you pick Pool or Arena, pick **where the Pool or Arena object lives**.

| | **Stack / scope** | **Heap** |
|--|-------------------|----------|
| **Pool** | `Pool pool;` in a function, handler, or member. Scope exit (or the enclosing object’s destructor) runs `~Pool` after `make_pool_unique<Type>` / `make_pool_shared<Type>` results and other Pool allocations are gone. | `PoolHandle::create()` when the Pool object must outlive any one stack frame. The heap Pool retires when the last handle drops **and** live allocations are zero. `std::unique_ptr<Pool>` / `new Pool` is also heap storage for the Pool object; the caller still destroys that Pool. |
| **Arena** | `Arena arena;` in a function or phase scope. Quiesce every Arena call that touches `engine_`: allocate, free (`deallocate` / `try_deallocate`), factories, live-handle destruction, `trim()`, `stats()`, `live_allocation_count()`, `isThreadSafe()`, and `lockPolicyName()`, then `~Arena`, `dispose`, or `reset`. Leftover `make_arena_unique<Type>` / `make_arena_shared<Type>` results may still exist after that quiescent phase end; destroying those handles is rescued, using the objects is not. Concurrent leftover drop during phase end is undefined. `enable_shared_from_this` payloads must die while the Arena is live. | `std::unique_ptr<Arena>`, a heap member, or `new Arena` when the Arena object lives outside one stack frame. The caller still quiesces, then disposes or destroys the Arena object. |

Stack/scope is the default whenever a C++ scope already matches the **domain
object** lifetime. Heap is for sharing the Pool or Arena object across calls,
threads, or holders whose lifetime is not a single stack frame.

API: [API.md — Lifetime models](API.md#lifetime-models).  
README: [Pool or Arena?](../README.md#pool-or-arena).

---

## What is a pool, and why use one?

A **memory pool** is a container for allocations that share a common
**lifetime, ownership, or isolation boundary**. You allocate *from* the pool;
tearing down the pool tears down (or otherwise ends) that whole set of
resources as a unit.

That is a different question from “how are the bytes laid out inside?” Layout
strategies (including slabs) are optional machinery *inside* a pool. Historically
many pools were simple arenas (bump pointers); others used freelists or slabs.
The pool idea stands on its own.

### Why pools show up in servers

**Disposable lifetime (dispose / region style).**  
Create an **Arena** for a request, a connection, or a job; allocate freely while
that unit of work runs; dispose and reclaim everything without chasing each
pointer. Apache’s APR pools popularized this model for decades: pools nested by
lifetime, cleared or destroyed when the request or process phase ended. The win
is operational — bulk reclaim and fewer leaked “forgot to free” paths — not
necessarily faster individual `malloc`s. In this library that is **`Arena`**:
after callers quiesce every Arena call that touches `engine_`:
allocate, free (`deallocate` / `try_deallocate`), factories, live-handle
destruction, `trim()`, `stats()`, `live_allocation_count()`,
`isThreadSafe()`, and `lockPolicyName()`, `dispose` / `~Arena` frees slabs
while leftover `ArenaDeleter`s no-op (and skip `~T()`). Concurrent leftover
drop during phase end is undefined.
Prefer **orderly** teardown (destroy smart pointers first) whenever objects need
real destructors — on Arena while alive, or on **Pool** for long-lived
namespaces.

**Isolation.**  
Separate pools keep one subsystem’s memory (and failures) from silently sharing
fate with another: per-tenant caches, per-thread or per-shard heaps, “scratch”
vs “long-lived” data. Isolation can be about *correctness* (who owns what),
*blast radius* (OOM or corruption confined), or *accounting* (how much did this
feature retain?).

**Contention and locality.**  
Many threads hammering one global heap contend on shared structures. Giving each
worker, CPU, or service shard its own pool shrinks that sharing. Even when the
backend is a slab allocator, the *pool* is what you instantiate multiple times
to partition traffic.

**A single place to policy.**  
Limits, alignment defaults, trimming, and “return RSS now” (`trim`) attach
naturally to a pool object your code can name and pass around — not to every
individual allocation site.

### When a pool is the right abstraction

- Work has a clear begin/end (request, session, batch) and you want bulk
  teardown or a named owner for all related buffers  
- You want multiple independent allocators (shards) rather than one process-wide
  heap  
- You need a handle to pass into factories / STL allocators (`Pool&`,
  `PoolHandle`, or `PoolLifetimeToken`)  

### When you may not need a named pool

- A single global heap with careful unique/shared ownership is enough  
- Objects outlive any convenient “phase” and must be freed individually forever  

In this library, `spallocator::Pool` is that named boundary: construct it (or
`PoolHandle::create()` for a heap domain that auto-retires when idle), hand it
to `allocate` / `make_pool_*` / `PoolAllocator`, destroy it when the unit of
work (or the service component) is done. What happens *inside* each size class
is the slab story below.

**Takeaway:** a pool names a *lifetime / isolation domain*; layout strategy is a
separate choice inside that domain.

API: [API.md — Pool](API.md#pool).

---

## What is a slab, and why use one?

A **slab** is a storage strategy: take one or more large **Blocks** (mapped
chunks), carve each into equal **Slots** of one size, and recycle those Slots.
Allocation is “find a free Slot”; free is “mark that Slot free again.”

The classic references are kernel object caches (Bonwick’s SLAB; Linux
SLAB/SLUB) and user-space size-class caches (for example memcached). Games and
servers often reinvent a “pool of widgets” that is, under the hood, one slab (or
a few) for a hot type.

**Mental model:** instead of asking the general heap for every object, ask a
specialist that already owns a tray of identical cells.

### What problem slabs solve

The general-purpose heap (`new` / `delete`, `malloc` / `free`) must accept
almost any size. That flexibility costs:

- Searching freelists or bins for a fit  
- Coalescing on free to fight fragmentation  
- Lock or metadata contention under many threads  
- **External fragmentation** over long runs: free memory exists but not in a
  usable shape  

If the hot path allocates and frees the *same few sizes* millions of times, you
pay general-purpose overhead for a special-case workload. A slab turns that into
bit flips (or freelist pops) inside a pre-sized Block.

### When slabs help

- Many short-lived objects of a handful of discrete sizes  
- Profiles show allocator time on those sizes  
- You want more predictable per-alloc latency than a general heap guarantees  

### When slabs are the wrong tool

- Rare, huge, or wildly variable sizes — bookkeeping can cost more than a direct
  system allocation (this library’s `SlabProxy` path exists for oversized
  requests)  
- One-shot allocations with no reuse  
- Adversarial or unknown size distributions where a general heap’s flexibility
  wins  

**Takeaway:** slabs are a *workload-shaped layout* optimization. The art is
choosing which sizes deserve a class and when to fall back to the system
allocator. That is independent of whether those slabs live inside one pool or
many.

API: [API.md — Slab & SlabProxy](API.md#slab--slabproxy).

---

## How this library composes them

```mermaid
flowchart TB
  Pool["Pool — long-lived / orderly"]
  Arena["Arena — dispose / reset"]
  Engine["DomainEngine — shared impl"]
  Slab["Slab&lt;Alignment, Lock&gt; — size-class engine"]
  Proxy["SlabProxy — Pool overflow only"]
  Block["Block — mapped chunk + freemap"]
  Slot["Slot — fixed cell / slot base"]
  User["user pointer = slot base + header"]

  Pool --> Engine
  Arena --> Engine
  Engine --> Slab
  Pool -.-> Proxy
  Slab --> Block
  Block --> Slot
  Slot --> User
```

```text
  Item (allocateItem) = backend allocation at the slab layer (= slot base for Slab).
  User pointer (Pool::allocate / Arena::allocate) = slot base + header.
  Arena: size-class Slabs only (no SlabProxy). Pool: Slabs + SlabProxy overflow.
```

| Concept | Role here |
|---------|-----------|
| **`Pool`** | First-class public API: long-lived namespaces; lock-free routing, headers, `trim` / accounting; **orderly** teardown (`make_pool_unique<Type>` / `make_pool_shared<Type>` results, leftover `weak_ptr`s, and containers die before the Pool object); **includes `SlabProxy`** for oversized |
| **`Arena`** | First-class public API: size-class ladder only; quiesce every Arena call that touches `engine_`: allocate, free (`deallocate` / `try_deallocate`), factories, live-handle destruction, `trim()`, `stats()`, `live_allocation_count()`, `isThreadSafe()`, and `lockPolicyName()`, then **`dispose` / `reset` / `~Arena`** with `ArenaDeleter` no-op after that phase end; concurrent leftover drop during phase end is undefined; oversized throws |
| **`DomainEngine`** | Shared `impl/` under both (ladders, registries, header glue) — not a public product type; Proxy optional per façade |
| **`Slab`** | Per–alignment-ladder size-class engine (`Slab<Alignment, Lock>`): runtime `elem_size`, sharded Blocks, freemaps, growth, reclaim |
| **`Block`** | Single backing chunk: aligned raw memory (detached to `nullptr` when trimmed), generation tag, live count, freemap |
| **`SlabProxy`** | Pool-only overflow backend (`new[]`/`delete[]`); **not** installed on Arena (delete cannot be guaranteed across dispose/reset) |

Disposing an `Arena` reclaims that whole allocation set. Destroying a `Pool`
releases its retained Blocks once its owners are gone.
Arena never routes oversized footprints to Proxy — those requests throw.
Several `Pool` / `Arena` instances isolate namespaces (for example per shard).
Speeding up alloc/free of 64-byte objects is primarily a **slab** concern;
naming “the memory for this request handler” is primarily a **Pool or Arena**
concern (pick by lifetime contract).

The sections below (size classes, bitsets, address lookup) describe slab
mechanics and how Pool/Arena *route* into them — not a single blended
“slab pool” abstraction.

**Takeaway:** Pool / Arena → Slab → Block → Slot is the locked stack
(`DomainEngine` shared underneath); Item is the slab slot base, not the pointer
callers free.

---

## Size classes & fragmentation

### Rounding up instead of exact fit

Maintaining a separate freelist for every possible byte size is impractical.
Instead, each request is rounded up to a **size class** — a discrete slot size
such as 16, 32, 48, 64, … — and handed to the `Slab` that owns that class. The
`Pool` picks which class (and which slab object); the slab owns the slots.

A pure power-of-two ladder (16, 32, 64, 128, …) is simple but can waste a lot of
space (a 33-byte need may jump to 64). **Intermediate classes** (48, 96, 192,
384, 768) reduce that waste while keeping the number of classes manageable.

```
Alignment class 16 (eager): 16, 32, 48, 64, 96, 128, 192, 256, 384, 512, 768, 1024, 1536, 2048, 3072, 4096
Alignment class 32:  32, 64, 96, 128, 192, 256, 384, 512, 768, 1024, 1536, 2048, 3072, 4096, 6144, 8192
Alignment class 64:  64, 128, 192, 256, 384, 512, 768, 1024, 1536, 2048, 3072, 4096, 6144, 8192, 12288, 16384
Alignment class 128: 128, 256, 384, 512, 768, 1024, 1536, 2048, 3072, 4096, 6144, 8192, 12288, 16384, 24576 (15 rungs; cold)
```

### Internal vs external fragmentation

| Term | Meaning | In this design |
|------|---------|----------------|
| **Internal fragmentation** | Unused bytes *inside* an allocated slot | Slot size − (user bytes + header). You “over-buy” a cell. |
| **External fragmentation** | Free memory exists but cannot satisfy the next request | Largely avoided *within* a size class: every free Slot is the right shape for that class. Cross-class unused Blocks are a different RSS concern (`trim`). |

### Footprint, not bare user size

This library’s `Pool` stores a small **header** in front of your payload (see
next section) so free does not need a size argument. Class selection uses:

```text
footprint = user_size + header_size
```

not `user_size` alone.

**Example (default alignment → typically 16-byte header):**

| User asks for | Footprint | Lands in |
|---------------|-----------|----------|
| 100 bytes | 116 | **128B** class (116 > 96) |
| 128 bytes | 144 | **192B** class |
| 16 bytes | 32 | **32B** class |

If you compare “100 vs 128” without the header, you mis-predict the class and
mis-estimate waste. Always reason in footprints when studying behavior or
writing tests.

### Alignment classes

Alignment is part of the size-class story:

- Request align **4 or 8** shares the native **16-byte** alignment class (slots may be
  over-aligned; that is fine).  
- Align **32**, **64**, or **128** uses a **separate ladder** so the user pointer can meet
  a stricter align while the header still fits in front.  
- Higher alignment-class **engines** are installed with the Pool; **Blocks** on
  those ladders often map on first use (class 128 stays cold — no first-block
  prealloc by default; prealloc knobs control warm start).

**Takeaway:** reason in *footprint* (user size + header) and alignment class —
not bare `sizeof(T)` alone.  

Contracts for `allocate(size, alignment)`: [API.md — Pool](API.md#pool).

### Why this ladder shape (short)

Real allocators see the same skew repeatedly: **most calls** are small objects;
**most bytes** sit in fewer large ones. A process-global malloc (jemalloc /
TCMalloc style) answers with a dense small-size class table. This library is a
**named domain** pool: a coarser jemalloc-shaped geometric ladder on the hot
alignment class, then a large fallback, is intentional — not a goal to match TCMalloc’s
class count.

Practical takeaways:

- Keep the shipped alignment-class-16 shape unless a **client size histogram** says
  otherwise; densifying without data buys RSS and engine count for little gain.
- If you do retune spacing, bias the **bottom** of alignment class 16 (header-inflated
  small footprints), not the rare large end.
- Default cold-start prealloc (alignment class ≤16, ElemSize ≤256) warms where call rate
  concentrates; raising it is an RSS vs first-touch tradeoff, not a research
  mandate.

Full empirical notes and knobs:
[IMPLEMENTATION.md — Ladder and prealloc sizing](IMPLEMENTATION.md#ladder-and-prealloc-sizing-empirical-context).

---

## Headers beside the payload

### The problem headers solve

`delete p` does not take a size. Allocators that require `deallocate(p, size)`
invite size-mismatch bugs. Storing metadata *with* the allocation — in bytes the
user never sees — matches the `new`/`delete` mental model: the pointer you hold
is enough to free.

In this codebase the **pool** owns that header protocol (write on allocate,
validate on free). The **slab** returns a slot base; the pool advances the
pointer past the header before giving it to you.

### What “beside the payload” means

```text
[ slot base | hidden header |.#### user payload #### ]
              ▲               ▲
              │               └── pointer returned to you
              └── magic, header width, total footprint
```

On free, the pool reads fixed offsets *behind* your pointer, validates them,
recovers the slot base, and asks the owning slab backend to free that base (or
`delete[]`s via `SlabProxy`).

### Routing hints in alignment padding

Default allocations (`align = 16`, or `32` / `64` / `128`) already require at
least a 16-byte header so the returned user pointer stays aligned. The core
metadata (`alloc_size`, header tag, `magic`) only needs 6 bytes, leaving 10 bytes
of alignment padding that would otherwise sit unused.

This library packs **routing hints** into those padding bytes: the owning
`Block`'s durable index (`block_index`), the `Slot` index (`slot_index`), and
the `Block`'s `generation`. On free, instead of searching an ordered map of
Block addresses and dividing by `ElemSize`, the `Slab` decodes the Shard and
local index, indexes directly into `shard.blocks_[local_idx]`, and verifies `generation` and
`item == blk.slotAddress(slot_index)` in **O(1)**.

Requests with `align ≤ 8` keep an 8-byte **compact** header that still carries
routing hints (flagged class index + packed block/slot); only oversized or
extreme cases fall back to an unhinted 8-byte layout. Align-128 uses physical
header width 128 with tag sentinel `0x90` (literal `0x80` is reserved for
compact-8) — see IMPLEMENTATION.

### What to remember as a user

- Do not write into the bytes before the returned pointer.  
- Do not free interior pointers (`p + 1`) — free must see a real user pointer
  from `allocate` / a factory.  
- Header width grows with alignment (`max(8, alignment)`), which is why
  high-align requests change footprint and sometimes alignment class.  

Byte-level layout (including the align-128 `0x90` tag): [IMPLEMENTATION.md — Memory layout](IMPLEMENTATION.md#memory-layout).

**Teaching angle:** metadata placement is a recurring systems theme — allocator
headers, network packet headers, and database row headers all trade a few hidden
bytes for a simpler (and faster) public operation, and packing hints into
existing alignment padding gets O(1) lookup with zero extra memory footprint.

**Takeaway:** free recovers size and layout from bytes *beside* the user
pointer — never trust the caller to pass size correctly.

---

## Slots, bitsets, and growth

### One Block, many Slots

A size-class **Slab** owns zero or more **Blocks** (mapped chunks, often on the
order of 4–8 KiB for small classes). Each Block is a row of equal **Slots**.
Tracking which Slots are free is the core data-structure problem.

### Why bitsets?

A **bitset** stores one bit per Slot: free or in use.

Compare metadata cost for a 4 KiB Block of 16-byte Slots (256 cells):

| Scheme | Rough metadata |
|--------|----------------|
| Bitset | 256 bits = **32 bytes** |
| `bool` array | 256 bytes |
| Intrusive freelist of pointers | Often 8 bytes × free Slots, plus poorer locality |

Bits are tiny and scan well on modern CPUs. “Find a free Slot” walks those bits
(with a next-fit cursor and word/CTZ search in this project) instead of popping
an O(1) freelist node.

### Two-level filtering

Naïvely scanning every Slot in every Block would be wasteful. A coarse
**availability map** answers: “does this Block still have *any* free Slot?”
Fully full Blocks are skipped. Only then does the allocator search bits inside
a candidate Block.

That pattern — coarse filter, then fine structure — shows up often (page tables,
OS allocators, databases).

### Growth and reclaim

When every Block in the target Shard of a class is full, that **Slab**
allocates another **Block** in that Shard (subject to the class-wide cap).
When a Block becomes completely empty, the Slab **keeps it mapped by default**
(monotonic growth):

- Pros: alloc/free avoid mmap/munmap thrash; the next burst is warm  
- Cons: RSS stays at the high-water mark until you ask to shrink  

Reclaim is exposed as `Pool::trim()` and `Arena::trim()`, which synchronously
ask each size-class Slab to drop empty `Block` backing buffers — a domain-level
policy knob over slab-level storage, with **no background cleanup thread**.
Large (`SlabProxy`, Pool only) allocations already return memory on each free.

### Durable Block indices, trimmed shells, and ABA generations

If allocation headers store a `block_index` for O(1) free, a `Slab` cannot
renumber surviving Blocks when `trim()` reclaims an empty Block (the classic
"swap-with-last" vector trick would silently invalidate every `block_index`
stored in live headers of the moved Block).

Instead, each `Block` lives at a **durable index** in its Shard's `blocks_` table:

- **Trim detaches the buffer, not live indices:** `reclaimEmptyBlocks` scans
  empty Blocks high-to-low, frees each large aligned backing chunk (≥8 KiB)
  outside the lock, and synchronously pops any **trailing** trimmed shells from
  `blocks_` (plus best-effort `shrink_to_fit` after large spikes) — never during
  ordinary `deallocate`. Any interior trimmed shell below a still-live
  higher-index Block stays as a tiny empty shell (`buffer_ == nullptr`,
  ~32–88 B) for O(1) reuse on the next growth. Surviving live Blocks never move
  indices.
- **Why a generation counter is still needed (ABA):** when a trimmed shell at
  index `k` is later refilled with a brand-new backing buffer, a stale or forged
  pointer from the *previous* lifetime of index `k` still carries `block_index == k`.
  Bumping a non-zero `generation` tag every time a `Block` attaches a buffer
  ensures stale hints fail closed immediately instead of touching a new buffer.

**Teaching angle:** this is the same **generational index** (slot-map / handle
table) pattern used in game engines, ECS registries, and kernel descriptor
tables — stable O(1) indexing combined with a generation tag to defeat ABA.

### Next-fit cursor vs freelist

| Strategy | Idea | Cost |
|----------|------|------|
| **Next-fit + bitset** (this project) | Resume near the last alloc; word/CTZ find clear bits | Compact metadata; amortized O(1) under local churn |
| **Intrusive freelist** | Explicit list of free slots | Strict O(1) pop; more metadata / trim complexity |

Bitsets remain the occupancy source of truth; the cursor only changes where the
search starts. A freelist is the usual next step if profiles still show scan
cost — see IMPLEMENTATION Future Work.

**Takeaway:** durable Block indices + per-Block freemaps keep free O(1) when
headers carry verified routing hints; freelists stay measure-gated.

---

## Finding a pointer’s owning Block

### The question free must answer

Given a user pointer (after the Pool recovers the **slot base**), which **Block**
and **Slot** own it? That is distinct from “which **Slab** (size-class engine)
handles this class?” — Pool routing answers the Slab question in O(1); the Slab
must then locate the specific Block and Slot.

### Two paths: O(1) verified index vs O(log m) interval map

| Approach | Intuition | Typical cost | Used here when |
|----------|-----------|--------------|----------------|
| **Direct index + verify** | Read `(block_index, slot_index, gen)` from the front header (16B+ standard header or 8B compact-8 header in `slabs16`), decode `(shard_id, local_idx)`, index `shard.blocks_[local_idx]`, and verify generation + exact address | **O(1)** | Default `Pool` (`align ≥ 16`) and size-class `align 4/8` (`slabs16` compact-8) |
| **Single-Block range check** | If only one live Block exists in a Shard, check `[base, base + length)` directly | **O(1)** | Unhinted free when `m == 1` |
| **Flat address index** | Contiguous binary search over `{base, block_index}` entries (lazily sorted on first unhinted lookup) to check `[base, base + length)` | **O(log m)** | Direct unhinted `Slab` call or fallback 8B header when `m > 1` |

Notice the security / safety principle on *both* paths: **hints are verified,
never blindly trusted.** On the indexed path, `Slab` checks shard/block bounds,
live state, generation match, and exact address (`item == blk.slotAddress(slot_index)`) in
O(1) — zero tree traversal and zero integer division. On the unhinted fallback,
`findBlockForSlotInShardLocked` checks interval containment and exact slot alignment. In both
cases, interior frees (`p + 1`) and hints from an earlier Block generation
fail loudly instead of flipping a neighboring object’s freemap bit. These are
best-effort misuse checks on size-class Slots. If a freed Slot has already
been reused, a stale free of the old pointer releases the new owner’s Slot.
A pointer from outside the library can fault when its header is read, and
`SlabProxy` verifies no hints.

**Teaching angle:** combining a **fast verified hint** (hot path) with a
**general interval structure** (cold fallback) is a recurring systems design
trade-off: get O(1) speed in the common case without losing full validation or
forcing every caller (such as 8-byte-aligned allocations) to pay a bigger
header.

**Takeaway:** hints accelerate free, and verification catches many misuses
early. Callers must still free only live pointers from the same domain.

---

## Locking & contention

### Eliminating the Pool lock (immutable eager routing)

Multiple threads may allocate and free concurrently. A naïve two-level design
puts one lock on the **Pool** (to protect lazy Slab creation) and another lock
on each **Slab** (to protect freemaps). Even a brief Pool-wide lock becomes a
central bottleneck when many threads allocate different sizes.

This library avoids a Pool lock altogether:

1. **Pool routing — lock-free:** every size-class `Slab` across alignment
   classes 16, 32, 64, and 128 is installed eagerly when the `DomainEngine` is built and never replaced
   (cold classes simply start with zero mapped Blocks). `DomainEngine::resolve_slab_by_index` only
   reads immutable pointers — **zero Pool lock** on allocate or free.
2. **Per-Shard locks — fine-grained:** each `Slab` owns compile-time selectable
   `Lock`s (`mlvlib::SpinLock` by default, `std::mutex`, or zero-overhead
   `mlvlib::NullLock` for single-threaded domains). For thread-safe policies,
   each `Slab` partitions Blocks across cache-line-aligned **Shards** (`Shard 0`
   inline; secondary shards lazily allocated on first multi-threaded touch) with
   `try_lock()` shard hopping under contention. Different size classes—and
   threads hitting different shards within the same size class—run in parallel,
   and separate `Pool` instances share no locks at all.

### Keeping OS allocation and free outside the lock

Holding a spinlock (or mutex) across `operator new[]` or `operator delete[]` is
a classic concurrency hazard: the system allocator may take its own locks, call
`mmap`/`munmap`, or fault pages, stalling every other thread waiting on that
`Shard`’s short critical section.

Both cold paths therefore keep OS heap traffic **strictly outside `shard.lock`**:

- **Cold growth (`allocateSlow`):** release `shard.lock` → allocate the raw
  backing buffer into an RAII guard (`RawBufferPtr`) → re-acquire `shard.lock`
  → **double-check** whether another thread already grew or freed a Slot while
  we were unlocked. If so, take that Slot and free the redundant buffer *after*
  unlocking.
- **Trim (`reclaimEmptyBlocks`):** detach empty buffers into a local list under
  each `shard.lock`, unlock, then call `delete[]` on each buffer afterward.

This **stage-outside, double-check-inside** pattern keeps critical sections
bounded to pure in-memory bitset and metadata operations.

### What a spinlock is optimizing for

A mutex can park the thread immediately. A **spinlock** assumes the critical
section is *short*: it is often cheaper to busy-wait briefly than to sleep and
wake.

This project’s `SpinLock` escalates:

1. **Test-and-test-and-set (TTAS)** — read until the lock *looks* free, then try
   to acquire. Blind test-and-set makes every waiter write the cache line;
   TTAS lets waiters mostly read (shared state) until a chance appears.  
2. **Escalating backoff** — double the number of CPU pauses between attempts,
   then yield once, so threads do not stampede when the lock opens.  
3. **Block** — mark the three-state lock word (`std::atomic<std::uint32_t>`)
   contended and `wait` on it, so prolonged contention does not burn a core.  

**RAII:** prefer `std::scoped_lock` / `std::unique_lock` over bare `lock()` /
`unlock()` so an exception cannot leave the lock held.

`SpinLock` is provided by the **mlvlib** submodule — not under `spallocator::` —
so the same primitive can be reused outside this allocator. Protocol details
(including the 3-state futex redesign) live in mlvlib docs; this guide only
covers *why* a short-section lock fits Pool/Slab critical sections.

API: [mlvlib API — SpinLock](../mlvlib/docs/API.md#spinlock).  
Correctness deep dive: [SpinLock Analysis](../mlvlib/docs/deepdive/SpinLock_Analysis.md).

**Takeaway:** lock-free Pool routing + per-Shard locks (and optional shards /
`try_lock` hopping) beat one big Pool mutex for mixed size-class traffic.

### Happens-before (intuition)

When thread A unlocks and thread B later locks the same mutex, B must *see*
A’s writes inside the critical section. Languages and CPUs need acquire/release
semantics (and, for custom locks under TSan, explicit annotations) to make that
guarantee real. You do not need the full memory model to use `scoped_lock` /
`unique_lock` correctly — but it is why unlock-before-lock is not “just a flag.”
Debug builds also record the owning thread id so a mismatched `unlock` aborts
early instead of corrupting waiters.

---

## RAII on a custom pool

### The raw-pointer trap

```cpp
std::byte* p = pool.allocate(sizeof(Widget));
Widget* w = new (p) Widget(args...);
// if something throws before deallocate, or a path forgets free → leak / UAF
```

Matching every `allocate` with a `deallocate`, and every placement `new` with a
destructor call, is easy to get wrong once real control flow appears.

Prefer [`demos/demo_hello_unique.cpp`](../demos/demo_hello_unique.cpp) over the
raw path above for objects that need `~T()`.

### RAII restores the pairing

**Resource Acquisition Is Initialization:** the object’s lifetime *is* the
resource lifetime.

| Helper | Role |
|--------|------|
| `make_pool_unique` / `make_pool_shared` | Exclusive / shared ownership on a **Pool**. Unique uses `PoolDeleter` (`~T` + freemap free). Shared uses `allocate_shared`: object and control block share one Pool block; a `weak_ptr` keeps that block until the last weak drops |
| `make_arena_unique` / `make_arena_shared` | Exclusive / shared ownership on an **Arena**. Both use `ArenaDeleter`, which holds `ArenaLifetimeToken` (alive + epoch). Shared is split-block: the object lives in the Arena and the control block on the ordinary heap |
| `PoolAllocator<T>` / `ArenaAllocator<T>` | Lets STL containers draw from a Pool or an Arena (preferred type-based path). Destroy containers on an Arena before `dispose` / `reset` / `~Arena`; only `make_arena_unique` / `make_arena_shared` results get the leftover rescue |
| `PoolMemoryResource` / `ArenaMemoryResource` | `std::pmr::memory_resource` adapters (`pool_pmr.hpp` / `arena_pmr.hpp`). Destroy containers on an Arena before `dispose` / `reset` / `~Arena`, as with `ArenaAllocator` |
| `PoolHandle` | Optional heap Pool pin; `create()` auto-retires when handles and live allocs are both zero |

Arrays destroy elements in **reverse** construction order — the same rule as
stack arrays and `delete[]`, so dependents tear down safely.

**Two first-class teardown contracts** (both production-ready):

| Type | Contract |
|------|----------|
| **Pool** (long-lived) | **Orderly:** destroy smart pointers / containers first, then the Pool. A `make_pool_shared` `weak_ptr` still holds the combined block until it drops. |
| **Arena** (dispose) | **`dispose` / `reset` / `~Arena`:** quiesce every Arena call that touches `engine_`: allocate, free (`deallocate` / `try_deallocate`), factories, live-handle destruction, `trim()`, `stats()`, `live_allocation_count()`, `isThreadSafe()`, and `lockPolicyName()`, then bulk reclaim. `reset` bumps the epoch, clears the freemaps, assigns new Block generations, and keeps the Blocks mapped for the next phase. Outstanding `ArenaDeleter`s **no-op** after that phase end (`!alive` or stale epoch → skip `~T` and free). Concurrent leftover drop during phase end is undefined. `enable_shared_from_this` payloads must die while the Arena is live; leftover handles of those types can leak the heap control block. |

Details: [API.md — Lifetime models](API.md#lifetime-models),
[terminology-glossary.md](terminology-glossary.md). `PoolDeleter` always runs
`~T` and free; destroying a Pool object while `make_pool_unique<Type>` /
`make_pool_shared<Type>` results (or leftover `weak_ptr`s) remain is misuse
and undefined behavior. Dispose rescue lives only on Arena.

**Takeaway:** pair every allocation with RAII; use **Pool** when the Pool object
outlives `make_pool_unique<Type>` / `make_pool_shared<Type>` results, **Arena**
when quick teardown-and-dispose (with leftover `make_arena_unique<Type>` /
`make_arena_shared<Type>` results) is the job. Both are valid production APIs
and teaching surfaces.

### Finalization vs reclamation

It helps to name two distinct steps that `delete` usually bundles together:

| Term | Meaning | In this library |
|------|---------|-----------------|
| **Finalization** | Run `~T()` (release non-memory resources, break invariants) | Orderly path: deleter finalizes while the Pool/Arena is alive |
| **Reclamation** | Return or drop the underlying storage | Orderly: return the slot to a freemap. Dispose: `~Arena` / `dispose` drops engine slabs in bulk. Reset: `Arena::reset` frees every Slot in bulk and keeps the Blocks mapped |

**Orderly teardown** does both, in the usual C++ order: finalize then reclaim,
per object, under smart-pointer / container lifetime.

**Arena dispose** (`dispose` / `~Arena` while `make_arena_unique<Type>` /
`make_arena_shared<Type>` results may still exist) **skips finalization and per-object
reclaim** in `ArenaDeleter` when the token is already dead or epoch-stale, then
reclaims storage by destroying the engine. Safe for byte buffers and **trivially
destructible** payloads; for types with meaningful destructors, prefer orderly
free inside the phase (or accept that `~T()` will not run). Do not rely on one
disposed object observing another during skipped finalization — there is no
destruction order.

`ArenaDeleter` is **stateful** (it holds an `ArenaLifetimeToken`). That pin cost sits
only on Arena — the product place where dispose while `make_arena_unique<Type>` /
`make_arena_shared<Type>` results still exist is supported. Callers must
quiesce every Arena call that touches `engine_`: allocate, free (`deallocate` / `try_deallocate`), factories, live-handle destruction, `trim()`, `stats()`, `live_allocation_count()`, `isThreadSafe()`, and `lockPolicyName()` before phase
end. Destroying leftover handles after that quiescent phase end is rescued;
concurrent leftover drop during phase end is undefined. Using the objects
after dispose is invalid. `make_arena_shared` payloads derived from
`std::enable_shared_from_this` must be destroyed while the Arena is still
live: skip-`~T` leaves the internal `weak_ptr` alive, so leftover handles of
those types can leak the heap control block. See also
[allocator-comparison-matrix.md — post-destroy smart pointers](allocator-comparison-matrix.md#smart-pointers-outlive-domain-dispose)
and [L04b](learning/L04b-post-destroy-arena-owners.md).

### Destroying delete (future, type-local)

C++ also has **destroying delete**: a typed `operator delete` that runs with
full knowledge of `T`, so one function can finalize and reclaim together.
That can be attractive for **type-specific** pools (custom `new`/`delete` on a
`final` class, Roy Ch.7 theme).

This library’s default path stays **generic**: `make_pool_*` / `make_arena_*`
work for any `T` under the Pool/Arena alignment cap. Arena dispose observability
uses `ArenaLifetimeToken`. Replacing factories with destroying delete is an
explicit **non-goal** for the generic Pool / Arena APIs.
Details: [IMPLEMENTATION.md — Smart pointers](IMPLEMENTATION.md#smart-pointers-design).

### Exception safety (the strong guarantee)

When constructing an array of `N` elements, if element *k* throws:

1. Destroy the elements already built (`make_pool_unique` and the Arena factories go in reverse, `k-1 … 0`; `make_pool_shared` leaves the order to `std::allocate_shared`)  
2. Return the block to the pool  
3. Propagate the exception  

The caller observes either a fully built smart pointer or no allocation left
behind. That is the **strong exception guarantee**, and it is one of the main
reasons factories exist instead of ad-hoc placement new.

**Lesson:** a custom allocator is only as safe as its matching deallocation path.
Factories and deleters exist so application code rarely touches raw
`std::byte*`.

Details: [API.md — Smart pointers](API.md#smart-pointers).

---

## Observing lifetime without owning

### The async use-after-free problem

```text
Thread / event loop                    Object A
─────────────────                      ────────
register callback capturing &A
…                                      A destroyed
callback runs → uses A                 ✗ use-after-free
```

Deferred work (timers, I/O completions, thread-pool tasks) often outlives the
object that registered it.

### What `LifetimeObserver` provides

An intrusive **liveness** helper (inspired by `shared_ptr` / `weak_ptr`):

| Piece | Role |
|-------|------|
| **Owner** reference | Held by the live object. An owner copy gets its own control block and tracks only the new object |
| **`getObserver()`** | Hands out a **weak** view that does *not* keep the object alive |
| **`isAlive()`** | Asks: “is there still an owner ref?” via atomic counts |

Compare patterns:

| | `shared_ptr` / `weak_ptr` | `enable_shared_from_this` | `LifetimeObserver` |
|--|---------------------------|---------------------------|------------------|
| Model | Shared ownership | Intrusive weak-from-`this` | Intrusive weak **liveness** |
| Upgrade to own | `weak_ptr::lock()` | Via existing `shared_ptr` world | Not a strong pin — by design |
| Typical fit | Share ownership for real | Already using `shared_ptr` | Check liveness without full sharing |

On Arena, `make_arena_shared` of a type derived from
`std::enable_shared_from_this` stores that intrusive `weak_ptr` in Arena
storage. Destroy those payloads while the Arena is still live, before
`dispose`, `reset`, or `~Arena`.

### Same-thread / single-strand vs cross-thread

**Single-strand event loops** (one thread runs callbacks *and* destruction, and
they never overlap): `isAlive()`-then-use is a **complete** pattern. You do not
need an extra mutex for correctness — the strand *is* the synchronization.

**Cross-thread** (callback on thread B while thread A may destroy):

- Atomics make the **liveness bit** race-free: concurrent `isAlive()` while
  another thread destroys does not data-race on the control-block counts.  
- Atomics do **not** make check-then-use of object **members** safe if destroy
  can run between the check and the use (classic TOCTOU).  

When use and destroy can race, hold the **same mutex/strand that covers
destroy** across check and use, or switch to `shared_ptr` / `weak_ptr` when you
need upgrade-to-own.

This is the same rule as any shared mutable object — not a gap in `isAlive()`.

### Teaching pitfalls

1. **Capturing a copy in the callback** — an owner copy tracks only that
   copy’s lifetime, and the public copy constructor makes an observer. Neither
   keeps the original alive. Use `getObserver()` to be explicit.  
2. **Treating `isAlive()` as a pin** — it answers liveness; it does not extend
   lifetime.  
3. **Skipping the check** — any deferred callback can UAF.  
4. **Assuming “atomics ⇒ TOCTOU solved”** — atomics fix the counter race, not
   cross-thread member access without a protocol.  

API contracts and snippets: [mlvlib API — LifetimeObserver](../mlvlib/docs/API.md#lifetimeobserver).

**Takeaway:** `LifetimeObserver` answers liveness without ownership; it lives in
**mlvlib**, not inside `Pool`.

---

## Putting the pieces together

A typical service-shaped use of the library:

```text
Pool                         ← your long-lived, isolatable allocation domain
  ├── routes to Slab<…>      ← fixed-size slot recycling per class
  ├── routes to SlabProxy    ← oversized system allocations
  └── make_pool_* / PoolAllocator  ← typed RAII on top of the pool

LifetimeObserver (optional)   ← mlvlib; independent of Pool/Slab
SpinLock                     ← mlvlib::SpinLock; used by Pool/Slab
```

Remember: destroy or shard **pools** for lifetime and isolation; tune or
profile **slabs** for size-class recycling behavior.

**Suggested learning demos** (after `make`):

| Demo / test | Concepts |
|-------------|----------|
| `demo_spalloc_shared_ptr` | Pool as domain + shared ownership + `shared_ptr`s held in a container |
| `demo_pool_pmr` | `PoolMemoryResource` + `pmr::vector`, vs `PoolAllocator`, tracing decorator |
| mlvlib `demo_lifetime_observer` | Single-strand vs cross-thread liveness |
| `make test` | Slab growth/trim, pool routing/alignment, threads, locks |

---

## Concepts illustrated

Clear production code also surfaces these ideas — useful as a checklist while
reading headers or teaching from the repo.

### Template metaprogramming

- `constexpr` size ladders and `Slab<Alignment>` specializing layout
  at compile time  
- `requires` / concepts on factory overloads for clear errors  
- Zero-cost abstraction: templates that instantiate into straight-line code  

### Modern C++

- Minimum **C++20** with working `<format>`, ranges, and `atomic_flag::wait` /
  `notify_one`; configure may select C++23 or C++26 when available  
- `std::print` when `__cpp_lib_print` is set; otherwise a format-based shim  
- Ranges for reverse-order destruction  
- `std::source_location` in debug asserts  

### Memory management

- Pools as lifetime / isolation boundaries vs slabs as fixed-size recyclers  
- Slab allocation vs general heap  
- Headers / metadata beside the payload (pool protocol over slab slots)  
- Internal vs external fragmentation  
- Finalization vs reclamation (orderly vs arena)  
- RAII and custom deleters / allocators  

### Data structures

- Bitsets and two-level availability maps  
- Interval / base maps for ownership  
- Intrusive control blocks for lifetime  

### Concurrency

- Lock granularity and ordering  
- Acquire/release and happens-before  
- Single-strand protocols vs cross-thread TOCTOU  
- Why custom locks need TSan annotations  

---

## Choosing a memory strategy

Custom allocation pays off only when the default path is a measured bottleneck
or when you need a named lifetime / isolation domain. Prefer the simplest tool
that meets the workload; re-check after compiler or standard-library upgrades.

### When to use what

Start with [Pool vs Arena use cases](#pool-vs-arena-use-cases): pick **Pool** or
**Arena**, then stack/scope or heap.

| Need | Prefer | Why |
|------|--------|-----|
| General-purpose alloc/free; no special lifetime story | `new` / `delete`, `std::allocator`, containers as usual | Highly tuned; zero maintenance in *your* code |
| STL containers with a shared runtime resource; stack buffers; easy composition | `std::pmr` (`monotonic_buffer_resource`, `synchronized_pool_resource` / `unsynchronized_pool_resource`, custom `memory_resource`) | Value-based allocators; virtual dispatch is usually cheap vs allocation itself |
| Long-lived namespace(s); concurrent churn; size-class recycle; RAII / STL; **`make_pool_unique<Type>` / `make_pool_shared<Type>` results die before the Pool object** | **`spallocator::Pool`** — stack/scope `Pool pool;`, or heap `PoolHandle::create()` / `unique_ptr<Pool>` | Size-class slabs + large fallback + `make_pool_*` / `PoolAllocator` |
| Phase / scratch; allocate then **dispose** after quiescing every Arena call that touches `engine_`: allocate, free (`deallocate` / `try_deallocate`), factories, live-handle destruction, `trim()`, `stats()`, `live_allocation_count()`, `isThreadSafe()`, and `lockPolicyName()` (`make_arena_unique<Type>` / `make_arena_shared<Type>` results may still exist after that phase end; handle destruction is rescued); concurrent leftover drop during phase end is undefined; `enable_shared_from_this` payloads must die while the Arena is live; freemap free OK while alive; **size-class only** | **`spallocator::Arena`** — stack/scope `Arena arena;`, or heap `unique_ptr<Arena>` | Same slab engine **without Proxy**; `dispose` / `reset`+epoch + `ArenaDeleter` no-op; oversized → use **Pool** |
| Bounded phase; allocate forward; almost no individual free; visit-order pack | **BumpArena** (**deferred**) | Monotonic cursor — not this slab-backed Arena. Prefer Arena (above) when size-class recycle + dispose rescue matter |

If profiling cannot show a win over the standard library (or over `std::pmr`
pool resources) for your sizes and thread model, stay with the standard tools.

For a side-by-side landscape (libc / jemalloc / mimalloc / snmalloc / bump
regions vs Pool/Arena) — including how rare **post-destroy typed owners** are —
see [allocator-comparison-matrix.md](allocator-comparison-matrix.md).

### How this library maps to common teaching patterns

Patrice Roy's *C++ Memory Management* (Packt, 2025) walks several patterns that
line up with - or deliberately differ from - this codebase:

| Pattern (Roy) | Role | Here |
|---------------|------|------|
| **Chunked pool** (`ChunkSizedAllocator`-style size categories, smallest fit, overflow path) | Academic multi-size pool | Production analogue: size-class `Slab`s + `SlabProxy`, with **reuse**, growth, headers, and `trim` |
| **Size-based bump arena** (sequential allocate, empty individual free, destroy domain to reclaim) | Scene / level / bounded N | Closest shipped: **`Arena`** `dispose` / `~Arena` bulk reclaim (still size-class recycle while alive). Dedicated bump **deferred** (peer type later, not a Pool/Arena mode or dual-mode `Slab`) |
| **Deferred reclamation** | Finalize and/or reclaim a group at a chosen moment | **`Arena`**: skip per-object finalization in `ArenaDeleter` when `!alive` / epoch-stale; reclaim with dispose. Prefer orderly teardown when `~T()` must run |
| **Traditional (type-based) allocator** | Compile-time allocator in the container type | `PoolAllocator<T>` / `ArenaAllocator<T>` (POCCA/POCMA/POCS false) |
| **PMR (`memory_resource`)** | Runtime resource pointer; easy to compose | `PoolMemoryResource` in `pool_pmr.hpp` and `ArenaMemoryResource` in `arena_pmr.hpp` (additive includes). Prefer the typed allocator when the type can bake it in (no virtual dispatch) |

**Alignment note:** Roy's academic chunked example often rounds categories to
powers of two so contiguous slots stay aligned. This library instead uses
explicit `Slab<Alignment>` alignment classes and a pool header of
`max(8, alignment)`, so high-align traffic does not share a layout that cannot
recover alignment class and slot base on free.

**Synchronization note:** allocation APIs must be thread-safe when shared across
threads. Roy's samples often use `std::mutex` and warn that lock cost on free
can erase gains. This project keeps Pool routing lock-free, keeps OS heap calls
outside the per-Slab lock, and makes the per-Slab lock **compile-time
selectable** (`mlvlib::SpinLock` default, `std::mutex`, or zero-overhead
`mlvlib::NullLock` for single-threaded domains).

More design detail:
[IMPLEMENTATION.md - Future work](IMPLEMENTATION.md#future-work) and
[Smart pointers](IMPLEMENTATION.md#smart-pointers-design).

---

## Terminology

Locked stack: **Pool / Arena** → **Slab** (size-class engine) → **Block** (mapped chunk)
→ **Slot**. **Item** = external/backend allocation name (`allocateItem`); for a
`Slab` that Item is a **slot base**. Lifetime: `PoolLifetimeToken` /
`ArenaLifetimeToken`; `PoolControlBlock` / `ArenaControlBlock` kept. Full glossary:
[terminology-glossary.md](terminology-glossary.md).

---

## Further reading

- [learning/](learning/) — short ownership path (L01–L05, including L04a and L04b) with diagrams  
- [terminology-glossary.md](terminology-glossary.md) — locked Pool / Slab / Block / Slot vocabulary  
- [allocator-comparison-matrix.md](allocator-comparison-matrix.md) — GP heaps / bump arenas vs Pool/Slab domain (research note)  
- Patrice Roy - *C++ Memory Management* (Packt, 2025), especially Ch. 10
  (arenas / chunked pools), Ch. 11 (deferred reclamation), and Ch. 14
  (traditional allocators and PMR). Sample code:
  [PacktPublishing/C-Plus-Plus-Memory-Management](https://github.com/PacktPublishing/C-Plus-Plus-Memory-Management)  
- [Arena-based memory management (excerpt)](https://deepengineering.net/p/arena-based-memory-management) - public Ch. 10 material  
- [Bonwick (1994) — The Slab Allocator](https://www.usenix.org/legacy/publications/library/proceedings/bos94/full_papers/bonwick.ps)  
- [Linux SLAB/SLUB overview](https://www.kernel.org/doc/gorman/html/understand/understand011.html)  
- [memcached](https://memcached.org/) — popular user-space slab usage  
- [API.md](API.md) — call the types  
- [IMPLEMENTATION.md](IMPLEMENTATION.md) — layout, trim, complexity, readiness  
- [SpinLock Analysis](../mlvlib/docs/deepdive/SpinLock_Analysis.md) — lock correctness  

