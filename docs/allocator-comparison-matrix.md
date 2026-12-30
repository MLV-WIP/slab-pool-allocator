# C/C++ memory allocator comparison matrix

**Status:** research note (documentation only)  
**Audience:** C++ engineers comparing general-purpose heaps with typed size-class / lifetime domains  
**Library context:** [spallocator](https://github.com/MLV-WIP/slab-pool-allocator) (`Pool` / `Arena`; shared `DomainEngine` impl; `Slab` / `Block` / `Slot`) and its [mlvlib](https://github.com/MLV-WIP/mlvlib) lock primitives  

**Stance:** Compare well-regarded allocators on **features, techniques, and use-case fit**. Experience building spallocator supplies *questions the landscape answers* (contention, free-path cost, locality, trim, alignment). This is not a product backlog or “shipped vs buried” ledger.

Related library docs: [CONCEPTS.md](CONCEPTS.md) (especially [Choosing a memory strategy](CONCEPTS.md#choosing-a-memory-strategy) and [Finalization vs reclamation](CONCEPTS.md#finalization-vs-reclamation)), [IMPLEMENTATION.md](IMPLEMENTATION.md), [terminology-glossary.md](terminology-glossary.md), [API.md](API.md), and [L04b](learning/L04b-post-destroy-arena-owners.md).  
Post-destroy smart-pointer findings are folded into §2.3 below.

---

## 0. How to read this note

| Rule | Meaning |
|------|---------|
| **Research, not roadmap** | Techniques and tradeoffs across the field. spallocator is one data point in the Pool/Slab domain column — not the narrative spine. |
| **Honest sources** | Prefer primary docs / source / papers. Absolute-ns figures from tertiary blogs are illustrative only. |
| **No fake ns** | Qualitative techniques; portable latency claims avoided. Where this library’s benches informed a contrast, say “measured,” not a universal number. Prefer same-run ratios (e.g. vs `::operator new`) on **Linux/x86-64** and **macOS/Apple Silicon** when comparing hosts. |
| **Domain mismatch** | spallocator is typed Pool / Arena with size-class recycle — not a drop-in global `malloc`. Fit is by problem class. |
| **Secondary sources** | Apple nanozone / magazine details from published `libmalloc` and summaries; Darwin shipping can diverge (NanoV2 / xzone). Architectural, not pinned to one OS release. |
| **Measured contrasts kept** | When this library (or literature) compared approaches and **performance** drove the judgment, that contrast stays — as evidence about techniques, not as “case closed.” |
| **Good-enough declines omitted** | Declines that were mainly “not worth more product investment” are left aside here; they do not structure the comparison. |

**Research questions from a Pool/Slab domain design** (open framing)

| Question | Why it comes up | Landscape angles to study |
|----------|-----------------|---------------------------|
| **How is free ownership found cheaply?** | Address-map / tree walks and unstable Block indices show up hot under free | Index/hint in header; address masking; out-of-band bitmaps; page/span headers |
| **Where does MT contention live?** | Shared slab locks and map rwlocks; hot size classes serialize | Thread/CPU caches; arenas; shards; remote-free deferral / messaging |
| **Spin vs block vs no lock?** | Short freemap CS vs contended wait; single-thread domains want zero lock tax | Allocator-hidden sync vs explicit policy; futex-aware spin; no-op lock for ST |
| **Size classes vs alignment?** | Ladder choice, header width, over-align paths interact with density and routing | Fine vs coarse classes; nano slots; align APIs vs align-stratified ladders |
| **How does empty capacity return?** | Trim/reclaim vs stable identity of chunks; RSS after load spikes | Decay/`madvise`; depot recirculation; empty-shell reuse; domain destroy / bump reset |
| **Same-size recycle vs layout packing?** | Uniform slots help density; heterogeneous DAG traversal wants contiguous pack | Size-class GP malloc / slabs vs bump/region monotonic arenas |

---

## 1. Landscape map (what each thing *is*)

| Allocator | Role | Typical use |
|-----------|------|-------------|
| **glibc `ptmalloc2`** | Default Linux libc malloc | Everything unless overridden |
| **musl (`mallocng` ≥ 1.2.1)** | Alternate libc malloc; hardening-first | Alpine, embedded, musl-linked bins |
| **Apple libmalloc** | Darwin zones: nano + scalable magazine (+ evolving xzone) | macOS / iOS default |
| **jemalloc** | Drop-in / embeddable general allocator | Servers, FreeBSD heritage, RSS control |
| **tcmalloc** | Google: classic **gperftools** + modern **abseil/google tcmalloc** | Large MT services (esp. Linux) |
| **mimalloc** | Microsoft Research general allocator | Drop-in, embed, secure/debug modes |
| **snmalloc** | Microsoft Research; message-passing remote free | Strong cross-thread free / batch free |
| **rpmalloc** | Public-domain / MIT game-oriented general allocator | Engines, lock-light heaps |
| **Hoard** (optional) | Classic ASPLOS scalable allocator | Teaching + historical influence |
| **Bump / arena / region** | Monotonic domain, not general free | Compilers, frames, solvers, IR |
| **spallocator Pool / Arena** | Same-size recycle + lifetime contracts (shared engine) | Typed Pool namespaces + Arena dispose; not a libc replacement |

---

## 2. Features matrix

Legend: **Y** = first-class / documented; **P** = partial / tunable / mode-dependent; **N** = not the design focus; **—** = N/A or unknown from sources used here.

**spallocator column:** typed **Pool / Arena → Slab → Block → Slot** (shared `DomainEngine` under both) — size-class recycle + lifetime isolation — **not** a process-wide `malloc`. **Pool** and **Arena** are the first-class public APIs. See [terminology-glossary.md](terminology-glossary.md) and [CONCEPTS.md](CONCEPTS.md#how-this-library-composes-them).

### 2.1 Side-by-side features (libc / drop-ins / spallocator domain)

| Feature | glibc | musl | Apple libmalloc | jemalloc | tcmalloc (gperftools / abseil) | mimalloc | snmalloc | rpmalloc | Hoard | **spallocator** |
|---------|:-----:|:----:|:---------------:|:--------:|:------------------------------:|:--------:|:--------:|:--------:|:-----:|:---------------:|
| **Thread / CPU caches** | Y (tcache) | P (less cache-heavy) | Y (nano + per-CPU magazines) | Y (tcache) | Y (thread → per-CPU / rseq on modern) | Y (thread heaps) | Y (per-allocator; remote via messages) | Y (per-thread heaps) | Y (per-processor heaps) | N (no TLS magazine); **P** via per-Slab **shards** + `try_lock` hop |
| **Size classes / bins** | Y (bins + tcache classes; not pure pow2) | Y (classed groups) | Y (nano slots; tiny/small/medium/large) | Y (fine logarithmic) | Y (configured classes) | Y (~dozens of classes) | Y (small + large classes) | Y (small→large page types ≤ ~2 MiB) | Y (pow-of-b classes) | **Y** — alignment-stratified ladders (`Slab` by `elem_size` × align); large → `SlabProxy` on Pool, throws on Arena |
| **Segregated free lists** | Y | Y (bitmasks in groups) | Y | Y (runs) | Y (spans / transfer caches) | Y (**sharded** per-page lists) | Y | Y | Y (per-superblock LIFO) | **Y** — per-Block `SlotFreemap` (+ Slab–Block availability); not classic pointer freelist |
| **Custom / multiple heaps** | P (`mallopt`/arenas opaque) | N | Y (malloc zones) | Y (arenas, extent hooks) | Y (modern: heaps / NUMA-aware) | Y (`mi_heap_t`) | Y (allocator instances) | Y (heaps) | P (global + per-CPU) | **Y** — each `Pool` is an isolation/lifetime domain; many Pools OK |
| **NUMA awareness** | N/P | N | P (platform) | Y (arena binding) | Y (modern) | Y (detect / env limit) | P | P | N (paper era) | N |
| **Page return / trim** | P (top-chunk / mmap threshold; sticky RSS) | P | P (depot recirculation; zone-specific) | **Y** (dirty/muzzy decay) | Y | Y (purge / abandon reclaim) | Y | Y (unmap large; span reuse) | N historically (reuse, little OS return) | **Y/P** — empty **Block** buffer reclaim / trim shells; Arena `dispose` bulk reclaim; `~Pool` releases retained Blocks; not jemalloc decay |
| **Stats / introspection** | P (`malloc_info`, tunables) | P | Y (zone introspection / tools) | **Y** (`mallctl`) | Y | Y (env + API; rich in debug) | P/Y | P | P | P — allocated/retained style queries; `make bench`; not `mallctl`-class |
| **Security hardening** | P (checks; tcache historically weaker) | **Y** (mallocng design goal) | P (cookies / checksums in magazines) | P | P | **Y** (`MI_SECURE` / guarded modes) | P (design reduces some races) | P | N | P — header magic / footprint / generation checks; not a hardened heap product |
| **Cross-thread free path** | arena locks / tcache quirks | atomics + locks | magazine / depot | tcache flush + arena | transfer / central | atomic `thread_free` lists | **message batching** (design flagship) | deferred to owner heap | return to owning superblock | **P** — shared Pool under Slab lock/shards; no message-passing remote free |
| **Over-alignment** | Y (`aligned_alloc` / `posix_memalign`) | Y | Y | Y | Y | Y | Y | Y | Y | **Y** — align class ladders (incl. over-align paths); Proxy for oversized on Pool; Arena throws |
| **LD_PRELOAD / replace malloc** | built-in | built-in | system | Y | Y | Y | Y | Y | Y | **N** — library API (`Pool` / factories / PMR); not libc interpose |
| **Header / metadata placement** | in-band chunks | out-of-band meta + group hdr | zone + region meta | extent/run meta | span meta | page/segment meta | large ranges, low meta | address-mask headers | superblock headers | **Y** — front header at slot base (Block/Slot/class hints + magic); freemap out-of-band |
| **Lifetime / domain teardown** | N (process heap) | N | N (zones ≠ phase domain) | P (arenas; not typed lifetime) | P | P (`mi_heap` destroy) | P | P | N | **Y** — Pool orderly; Arena `dispose`/`reset`+epoch |
| **Smart ptrs outlive domain dispose (no-op deleter)** | **N** | **N** | **N** | **N** (destroy invalidates) | **N** | **N** (`mi_heap_destroy` invalidates) | **N** | **N** | **N** | **Y** on **Arena** after a quiescent phase end (`ArenaDeleter` + token/epoch; [§2.3](#smart-pointers-outlive-domain-dispose)); Pool is owners-first |
| **Typed factories / PMR** | N | N | N | N | N | N | N | N | N | **Y** — `make_pool_*` / `make_arena_*`, `PoolAllocator` / `ArenaAllocator`, `PoolMemoryResource` / `ArenaMemoryResource` |

### 2.2 Bump / arena / region family (vs spallocator Pool / Arena)

| Feature | LLVM `BumpPtrAllocator` | Zig `ArenaAllocator` | `std::pmr::monotonic_buffer_resource` | folly `Arena` / `SysArena` | Unreal `FMemStack` | Game frame / linear arenas (typical) | Monotonic bump/region (generic) | **spallocator** |
|---------|:-----------------------:|:--------------------:|:-------------------------------------:|:--------------------------:|:------------------:|:------------------------------------:|:-------------------------------:|:---------------:|
| **Individual free** | N | N (except maybe last) | N | N | N (mark/pop bulk) | N | N | **Y** (same-size slot recycle on Pool/Arena) |
| **Bulk reclaim** | Y (destroy / reset slabs) | Y (`deinit` / `reset`) | Y (release upstream) | Y (`clear` / dtor) | Y (`FMemMark` / Flush) | Y (per-frame reset) | Y (reset cursor / slabs) | **Y** — Arena `dispose`/`reset` (Pool is owners-first) |
| **Traversal-order pack** | Y (within slab) | Y (within buffer) | Y (within buffer) | Y | Y | Y | Y | **N** (classed Blocks; mixed sizes jump) |
| **Typed / sized recycle** | N | N | N | N | N | N | N | **Y** |
| **Thread safety** | usually ST / external sync | usually ST | unsync by default | typically ST | engine rules | often **per-thread arenas** | usually ST or TLS | **Y/P** — `SpinLock` / `mutex` / `NullLock`; shards |
| **Domain lifetime (phase teardown)** | Y | Y | Y | Y | Y | Y | Y | **Y** |
| **Smart ptrs outlive dispose** | **N** | **N** | **N** | **N** (`~T` still runs → UAF if domain gone) | **N** | **N** | **N** | **Y** on **Arena** after a quiescent phase end (token/epoch no-op); protobuf UniquePtr = **P** cousin |
| **Layout locality (visit-order pack)** | Y | Y | Y | Y | Y | Y | Y | **weak** for heterogeneous nodes |
| **General `malloc` replacement** | N | N | N | N | N | N | N | **N** |

> **BumpArena** (monotonic cursor peer) remains **deferred** — do not read the spallocator **Arena** column as bump/region. Arena here is slab-backed dispose.

### 2.3 Smart pointers outlive domain dispose

<a id="smart-pointers-outlive-domain-dispose"></a>

**Post-destroy typed owners:** Almost no mainstream arena/region/pool exposes
`unique_ptr`/`shared_ptr` that may outlive dispose with a **live-checked** no-op
deleter. spallocator does on **`Arena`** (`ArenaLifetimeToken` + `ArenaDeleter`; skip `~T`
and free when `!alive` or epoch-stale). Before `dispose`, `reset`, or
`~Arena`, callers must quiesce every Arena call that touches `engine_`: allocate, free (`deallocate` / `try_deallocate`), factories, live-handle destruction, `trim()`, `stats()`, `live_allocation_count()`, `isThreadSafe()`, and `lockPolicyName()`. Destroying leftover handles is rescued after that quiescent phase end;
dropping one concurrently with phase end is undefined. `make_arena_shared` payloads derived
from `std::enable_shared_from_this` must still be destroyed while the Arena
is live. Do **not** confuse with jemalloc /
mimalloc “arena/heap destroy,” which **invalidate** outstanding pointers, or
with Folly/PMR/LLVM bump where the domain must outlive owners (Folly
`allocate_unique` still runs `~T` after free-is-no-op).

| System | Outlive dispose safely? | Notes |
|--------|:-----------------------:|-------|
| **spallocator `Arena`** | **Y** (after a quiescent phase end) | Live token + epoch; dispose-with-owners is a first-class Arena contract |
| **spallocator `Pool`** | **N** (owners first, then `~Pool`) | Destroy-Pool-with-live-owners is undefined behavior |
| C++ PMR monotonic / pool resources | **N** | Resource must outlive containers |
| Folly `Arena` + `allocate_unique` | **N** | `deallocate` no-op while alive; `~T` still runs |
| Abseil `LowLevelAlloc::Arena` | **N** | `DeleteArena` refuses while blocks remain |
| LLVM bump / Zig arena / Rust bumpalo | **N** | Domain / lifetime prevents outlive |
| jemalloc / mimalloc / rpmalloc heap destroy | **N** | Bulk discard; pointers invalid afterward |
| protobuf `Arena::UniquePtr` | **P** cousin | Construction-time arena flag; arena owns messages — not a live CB token |

API: [Lifetime models](API.md#lifetime-models). Glossary: [Arena](terminology-glossary.md).  
Lesson: [L04b — Almost no arena lets the handle outlive dispose](learning/L04b-post-destroy-arena-owners.md).

---

## 3. How the landscape answers the research questions

### 3.1 Contention (many threads, same size class)

| Technique | Who uses it | spallocator | What it buys |
|-----------|-------------|-------------|--------------|
| **Per-thread / per-CPU caches (magazines, tcache, theaps)** | glibc, jemalloc, tcmalloc, Apple magazines, mimalloc, rpmalloc, Hoard | **N** (no TLS magazine) | Hot path avoids shared locks; batch refill/flush amortizes center |
| **Multiple arenas / heaps** | jemalloc, glibc arenas, mimalloc heaps, Hoard per-processor | **Y** — multiple `Pool` domains (not per-CPU arenas inside one Pool) | Spread metadata contention; optional NUMA binding |
| **Shard the hot structure** | Apple magazines by CPU; Hoard heaps | **Y** — dynamic per-Slab shards + `try_lock` hop | Split the lock domain on a hot size class |
| **Remote free without a global freelist lock** | snmalloc message queues; mimalloc per-page `thread_free`; rpmalloc owner-deferred free | **N/P** — free under owning Slab/shard lock; no message-batch remote free | Cross-thread free scales; local alloc stays unsynchronized |
| **Explicit lock policy (spin / mutex / none)** | uncommon in libc (hidden) | **Y** — `mlvlib::SpinLock` / `std::mutex` / `mlvlib::NullLock` | Match CS length and ST vs MT domain |

**Measured contrast (spallocator / mlvlib):** under MT same-class churn, cost tracked **locks and cache-line bounce**, not tag math. Improving SpinLock’s uncontended wake path and adding Slab shards moved `Pool` much closer to `::operator new` on cross-thread handoff workloads — evidence that **sync primitive quality + lock granularity** matter as much as “have a magazine or not.” Magazines remain the dominant *industry* answer; sharding + better locks are a documented alternative when the contended object is a size-class engine you own. See [IMPLEMENTATION.md — Locking](IMPLEMENTATION.md) and [mlvlib SpinLock analysis](../mlvlib/docs/deepdive/SpinLock_Analysis.md).

**Measured contrast (lock kind):** for short critical sections, a futex-aware SpinLock beat `std::mutex` on several MT Pool scenarios after the SpinLock fix; under heavy oversubscription, blocking mutex can win some contended microbenches — hence exposing **policy choice** (`spinlock` / `mutex` / `null`) rather than one forever-default ([API.md](API.md), configure `--with-lock-policy=`).

### 3.2 Locality (same-size density vs traversal order)

| Technique | Who | spallocator | What it buys |
|-----------|-----|-------------|--------------|
| **Size-class pages / runs / Blocks** | GP allocators generally | **Y** — `Slab` / `Block` / `Slot` | Density and fast recycle for **uniform** sizes |
| **LIFO / nearly-full allocation** | Hoard fullness groups; many caches | **P** — freemap scan / growth order; not Hoard fullness groups | Temporal reuse / cache warmth |
| **Bump / monotonic region** | LLVM, Zig, PMR, folly, engines | **N** as Pool/Arena semantics (BumpArena peer deferred) | Contiguous pack in allocation (= often traversal) order; no per-object free meta |
| **Header / trailer placement** | Various (in-band chunks, side tables, trailers) | **Y** — front header at slot base | Density vs routing/validation tradeoff — measure on the target workload |

Size-class designs and bump/region designs answer **different** locality questions. A Pool that recycles fixed slots is strong on density + domain teardown; a bump arena is strong when mixed sizes must sit in visit order. See [CONCEPTS — Choosing a memory strategy](CONCEPTS.md#choosing-a-memory-strategy).

### 3.3 Free-path cost (lookup, locks, validation)

| Technique | Who | spallocator | What it buys |
|-----------|-----|-------------|--------------|
| **Address masking → page/span header** | rpmalloc; many modern designs | **N** — routes by header indices, not VA mask | Free finds metadata without a tree/`map` |
| **Out-of-band bitmaps / freemaps** | musl groups; Apple tiny bitarrays | **Y** — per-Block `SlotFreemap` | Slot occupancy without pointer-chasing freelists |
| **Stable indices / generation hints in headers** | cookie/generation patterns in several heaps | **Y** — Block/Slot/class hints + generation (O(1) free) | Validate + O(1) route instead of `upper_bound` / address-map |
| **Remote free batching** | snmalloc | **N** | Amortize cross-thread synchronization |

**Measured contrast:** free-path address-map / `shared_mutex` unlock dominated threaded profiles before index routing; bulk free improved when header hints avoided multi-block search. Industry parallel: designs that **never search by address** on the hot free path. Current shape: [IMPLEMENTATION.md — Memory layout](IMPLEMENTATION.md#memory-layout) / free path.

### 3.4 Trim / reclaim / RSS

| Technique | Who | spallocator | What it buys |
|-----------|-----|-------------|--------------|
| **Timed decay + `madvise`** | jemalloc dirty/muzzy | **N** | RSS falls after load spikes (ops-friendly) |
| **Depot / recirculation of sparse regions** | Apple magazines | **N** | Rebalance capacity across CPUs before unmap |
| **Empty chunk keeps identity; buffer released** | related “recycle empty span” ideas in GP allocators | **Y** — Block trim shells (buffer null; object stays) | Stable indices / less ABA churn vs swap-with-last destroy |
| **Abandon / steal on thread exit** | mimalloc | **N** | Capacity does not die with the worker |
| **Destroy / reset whole domain** | bump arenas | **Y** — Arena `dispose`/`reset`; Pool `~Pool` after owners | Cheapest reclaim when lifetimes are phase-scoped |
| **Explicit trim under load** | varies | **Y** — `trim` / reclaim empty Blocks (measure under concurrent trim) | Return empty Blocks without destroying the Pool |

glibc’s top-chunk / mmap-threshold behavior is the cautionary tale for “free ≠ return to OS.”

### 3.5 Size classes and alignment

| Technique | Who | spallocator | What it buys |
|-----------|-----|-------------|--------------|
| **Fine logarithmic classes** | jemalloc-style | **N** — coarser ladders | Lower internal fragmentation; more class metadata / external risk |
| **Coarse / alignment-stratified ladders** | some slab caches | **Y** — align class × `elem_size` rungs | Simpler routing; align is part of class identity |
| **Nano quantized small slots** | Apple nanozone | **P** — same *idea* (fixed small slots); different engine | Tiny-object fast path close to a dedicated small Slab |
| **Over-align in-ladder vs huge path** | most GP → large/huge | **Y/P** — over-align ladders when in range; else `SlabProxy` on Pool or a throw on Arena | Keep density for `alignas(N)` clients; Pool Proxy for oversized footprints |
| **Header width tied to alignment** | uncommon in libc | **Y** — `header_size = max(8, alignment)` (incl. align-128 path) | Free recovers alignment class from header |

**Measured contrast:** header-encoding choices for align-128 were A/B’d on Linux and macOS; unpacked encoding + sentinel kept after compare. Heavy hot-path de-virtualization of the slab backend regressed on Apple clang — the library kept a runtime-`elem_size` `Slab` shape that measured cleanly. Technique lessons: encoding cost, and virtual-call / abstraction cost on a given toolchain.

---

## 4. How they achieve high performance (techniques, not ns)

### Shared playbook (GP allocators)

1. **Keep the fast path local** — TLS or CPU-local freelist; no atomics if same thread alloc+free.  
2. **Size-class segregation** — pop/push one word; no coalescing on the hot path.  
3. **Batch to the center** — refill/flush caches in chunks to amortize locks.  
4. **Cheap ownership of metadata** — page/span headers via masking or stable indices; avoid search structures on free.  
5. **Defer OS traffic** — cache virtual memory; return pages on a timer or emptiness threshold.  
6. **Specialize remote free** — atomics to owner, or message lists (snmalloc), not one global lock.

### Distinctive techniques

| Allocator | Notable technique |
|-----------|-------------------|
| **glibc** | tcache before arena lock; multiple arenas; mmap for large; coalescing in slow path |
| **musl mallocng** | Out-of-band meta + slot bitmasks; validate frees hard; simpler concurrency story |
| **Apple** | Nano segregated bands for tiny; magazine racks + depot for scalable zone |
| **jemalloc** | Fine classes; per-CPU arenas; decay-based page return; rich `mallctl` |
| **tcmalloc** | Transfer caches; modern **rseq per-CPU** caches (abseil/google line); dynamic cache sizing |
| **mimalloc** | Per-thread segments; **three freelists per page**; free-list sharding → low CAS contention; secure modes |
| **snmalloc** | Synchronisation-free local free; **batched message-passing** remote free |
| **rpmalloc** | Fixed span alignment → free finds page by masking; owner-deferred remote free |
| **Hoard** | Bounded blowup via emptiness threshold; fullness groups; LIFO for locality |
| **Bump/arena** | Align + add; **zero free metadata**; reclaim = reset pointer / free slabs |
| **spallocator** | Typed size-class **domain** (not libc replace); O(1) header → Block/Slot freemap; compile-time lock policy; per-Slab shards; owners-first `~Pool`; Arena `dispose`/`reset` with lifetime tokens; Pool-only `SlabProxy` overflow |

Playbook overlap: spallocator applies size-class segregation + cheap free ownership + short CS when sizes and lifetime are *known*; it does **not** chase process-wide tcache/rseq or LD_PRELOAD.

---

## 5. Use-case fit (including spallocator)

| Need | Strong fit (field) | **spallocator fit** | Weak / mismatched |
|------|--------------------|---------------------|-------------------|
| **Replace global malloc for a whole process** | jemalloc, mimalloc, tcmalloc, snmalloc, rpmalloc; libc defaults | **N** — wrong API shape | — |
| **Same-size object recycle + typed factories** | kernel slab caches; PMR pool resources (limited) | **Y** — primary job | Pure bump arenas |
| **Phase / solve lifetime, orderly or bulk teardown** | bump arenas; Zig arena; LLVM bump | **Y** — Pool orderly `~Pool`; Arena dispose/reset | Long-lived libc heap alone |
| **Traversal-order packing of mixed node sizes** | Bump/region family | **N** — size classes ≠ visit-order pack | GP size-class malloc alone |
| **MT alloc/free of arbitrary sizes at huge QPS** | snmalloc / mimalloc / tcmalloc / jemalloc | **P** — good for known classes + shards; not a general high-QPS malloc | Single locked Slab, no shards |
| **ST domain, zero lock tax** | thread-local bump | **Y** — `NullLock` Pool | Contended shared Pool |
| **RSS / multi-tenant packing** | jemalloc decay; careful tcmalloc/mimalloc purge | **P** — Block trim / domain destroy; no dirty-decay story | glibc top-chunk pinning; classic Hoard |
| **Security-sensitive heap** | musl mallocng; mimalloc secure; hardened_malloc | **P** — header checks only | Fast unchecked tcache-only paths |
| **macOS-native behavior / tooling** | Apple libmalloc zones | **P** — runs on macOS as a library; not the system zone | Assuming glibc semantics |
| **Teaching scalable malloc** | Hoard + mimalloc/snmalloc READMEs | **N** for libc-replace; **Y** for domains / slabs / freemap | — |
| **Explicit over-align size-class ladders** | uncommon as first-class product surface | **Y** — align-stratified Slabs + Pool-only Proxy | Silent fallback to system `new` only |

**Elevator contrast**

> **General allocators** optimize unknown size mixtures across unknown lifetimes under many threads.  
> **spallocator-style pools** optimize known size classes inside an explicit lifetime domain.  
> **Bump/region** optimizes known short lifetime and layout, refusing individual free.  
> Pick by which of those three problem statements you actually have — often more than one, as separate tools.

---

## 6. Bump / arena / region implementations (beyond textbook)

Concrete open-source / shipping references (not only textbook linear allocators):

| Implementation | Where | Shape | vs **spallocator** | Research note |
|----------------|-------|-------|--------------------|---------------|
| **LLVM `BumpPtrAllocator` / `BumpPtrAllocatorImpl`** | `llvm/Support/Allocator.h` | Slab-backed bump; large allocs own a slab; `MinAlign` fast path | Contrast: no per-object free / freemap | Production gold standard for compiler IR/AST arenas |
| **LLVM `SpecificBumpPtrAllocator<T>`** | same | Typed bump; `DestroyAll()` runs `~T()` | spallocator types via factories + slot recycle; bump types via stride dtor walk | Destructors vs raw bump |
| **Zig `std.heap.ArenaAllocator`** | `lib/std/heap/arena_allocator.zig` | Child allocator + buffer list; `reset` modes; individual free mostly no-op | Closest *lifetime* peer for phase teardown; not size-class recycle | Clear reset/retain knobs |
| **`std::pmr::monotonic_buffer_resource`** | C++17 `<memory_resource>` | Upstream buffer chain; no per-object free | `PoolMemoryResource` is **pool**, not monotonic | Std bump |
| **folly `Arena` / `SysArena`** | `folly/memory/Arena.h` | Block list bump; `deallocate` no-op; `clear` / `merge` | Same bump vs pool split | Industrial C++ arena |
| **Abseil `LowLevelAlloc` arenas** | `absl/base/internal/low_level_alloc.*` | Skiplist free; signal-safe — **not** a bump | Neither bump nor slab domain | Name collision only |
| **Unreal `FMemStack` / `FMemMark`** | `Runtime/Core/.../MemStack.h` | Linear stack; mark/pop bulk free | Mark/pop ≈ scoped domain; no Slot freemap | Game-engine scoped bump |
| **Frame / linear allocators** | Engines (e.g. Hive-style `LinearAllocator`, custom frame arenas) | Per-frame reset; often **per-thread** | One `Arena` per phase/thread is the analogous *domain* choice | “one arena per solve/thread” |
| **spallocator Pool / Arena** | this library | Size-class domain; individual free; bulk reclaim on Arena (`dispose`/`reset`) | **This row** | Lifetime + recycle; not visit-order pack |
| **Monotonic bump/region (peer idea)** | literature + above | Cursor + no individual free | Complements Pool when layout matters; dedicated bump **deferred** in this repo | Keep as separate tool |

**Separation of concerns:** size-class recycle + freemap answers density and individual free inside a domain; monotonic bump answers layout and bulk reset. Implementations usually keep them as **separate tools** — see LLVM (bump vs other allocators), Zig (arena vs GPA), PMR (monotonic vs pool resources), and [CONCEPTS — Choosing a memory strategy](CONCEPTS.md#choosing-a-memory-strategy).

---

## 7. One-page decision cheat sheet

| If you need… | Reach for… | spallocator? |
|--------------|------------|--------------|
| Default Linux behavior | glibc | no |
| Small libc + stricter free checks | musl mallocng | no |
| Darwin-native | Apple libmalloc (nano + magazines) | no (library on top of the system heap) |
| Service RSS that shrinks after load spikes | jemalloc | weak (trim/domain only) |
| Huge MT throughput on Linux services | tcmalloc (modern) / mimalloc / snmalloc | only if the workload is Pool-shaped |
| Cross-thread free as first-class | snmalloc (then mimalloc/rpmalloc deferred free) | shared Pool + shards/locks |
| Embeddable, clear secure/debug builds | mimalloc | embeddable **domain**, not hardened malloc |
| Game-style independent heaps, masking free | rpmalloc | independent **Pools**; index free, not mask |
| Academic scalable-malloc vocabulary | Hoard | different syllabus (domains/slabs) |
| Same-size typed pool + domain teardown | **spallocator Pool** (long-lived) / **Arena** (phase teardown) | **yes — primary** |
| Contiguous mixed-size scratch / IR / frame | bump/arena (LLVM / Zig / PMR / folly / engine) | no (use a bump/region; dedicated peer deferred here) |
| MT contention on a size-class engine you own | caches **or** shards + short-CS locks (measure) | this library uses shards + lock policy |
| Solver / DAG locality | size-class for uniform nodes + lifetime; bump when visit-order pack matters | Pool for domain lifetime; bump for layout |

---

## 8. Source honesty / bibliography (non-exhaustive)

**Primary / near-primary**

- glibc manual: [The GNU Allocator](https://www.sourceware.org/glibc/manual/latest/html_node/The-GNU-Allocator.html)  
- musl mallocng design notes (community writeups of musl source; e.g. MaskRay gist summaries)  
- Apple OSS `libmalloc` (`nano_malloc.c`, magazine zone sources)  
- jemalloc docs / `mallctl`  
- gperftools tcmalloc + Google/abseil tcmalloc tree (`size_classes`, per-CPU cache)  
- mimalloc README / Research blog / `types.h` secure levels  
- snmalloc README (message-passing remote free)  
- rpmalloc README (span alignment, page types)  
- Hoard ASPLOS 2000 paper (Berger et al.)  
- LLVM doxygen: `BumpPtrAllocatorImpl`, `SpecificBumpPtrAllocator`  
- Zig std `arena_allocator.zig`  
- C++ std: `std::pmr::monotonic_buffer_resource`  
- folly `Arena.h`  
- Unreal `FMemStack` docs  

**Secondary / treat carefully**

- Survey blogs with absolute ns — technique OK, numbers not portable  
- Third-party structural summaries of Apple magazines — verify against the OSS tag you care about  

**This repository**

- [CONCEPTS.md](CONCEPTS.md) — pools vs slabs; [Choosing a memory strategy](CONCEPTS.md#choosing-a-memory-strategy)  
- [IMPLEMENTATION.md](IMPLEMENTATION.md) — layout, free path, locking, performance, research backlog  
- [API.md](API.md) — `Pool`, factories, lock policy  
- [terminology-glossary.md](terminology-glossary.md) — Pool / Slab / Block / Slot  
- `make bench` — on-demand allocator comparison harness  

---

## 9. Non-goals of this document

- No recommendation to LD_PRELOAD a third-party allocator into this library’s benches without a separate measure plan.  
- No product backlog of “do / don’t revive” features — research comparison only.  
- Not a substitute for [IMPLEMENTATION.md](IMPLEMENTATION.md) invariants when changing code.
