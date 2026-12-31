# API Reference

Public surface of the library: what each type and function does, parameters,
return values, failure modes, thread-safety, and usage examples.

Architecture and trade-offs live in [IMPLEMENTATION.md](IMPLEMENTATION.md).
Conceptual / learning material lives in [CONCEPTS.md](CONCEPTS.md). Locked
vocabulary (Pool → Slab → **Block** → Slot) lives in
[terminology-glossary.md](terminology-glossary.md). Build instructions stay in
the [root README](../README.md).

Unless noted, types are in namespace `spallocator`. General locking and
liveness utilities live in the [mlvlib](https://github.com/MLV-WIP/mlvlib)
submodule (`mlvlib::SpinLock`, `mlvlib::NullLock`, `mlvlib::lock_traits`,
`mlvlib::LifetimeObserver`, helpers). This
package’s `impl/helper.hpp` re-exports those helpers into `spallocator` for
convenience and defines allocator-only size caps.

---

## Table of contents

- [Pool vs Arena use cases](#pool-vs-arena-use-cases)
- [Headers & namespace](#headers--namespace)
  - [Item vs Slot vs user pointer](#item-vs-slot-vs-user-pointer)
- [Pool](#pool)
  - [Constants](#constants)
  - [Construction](#construction)
  - [`PoolHandle`](#poolhandle)
  - [`PoolLifetimeToken`](#poollifetimetoken)
  - [`PoolLifetimeToken` vs `PoolHandle`](#poollifetimetoken-vs-poolhandle)
  - [`allocate`](#allocate)
  - [`deallocate` / `try_deallocate`](#deallocate--try_deallocate)
  - [`trim`](#trim)
  - [`getAllocatedMemory`](#getallocatedmemory)
  - [`stats` / `PoolStats`](#stats--poolstats)
  - [`selectClassIndex`](#selectclassindex)
  - [Lifetime models](#lifetime-models)
- [Arena](#arena)
- [Slab & SlabProxy](#slab--slabproxy)
  - [`ISlab`](#islab)
  - [`Slab`](#slab)
  - [`SlabProxy`](#slabproxy)
  - [`DynBitset`](#dynbitset)
- [Smart pointers](#smart-pointers)
  - [`unique_pool_ptr` / `PoolDeleter`](#unique_pool_ptr--pooldeleter)
  - [`make_pool_unique`](#make_pool_unique)
  - [`make_pool_shared`](#make_pool_shared)
  - [`unique_arena_ptr` / `ArenaDeleter`](#unique_arena_ptr--arenadeleter)
  - [`make_arena_unique` / `make_arena_shared`](#make_arena_unique--make_arena_shared)
- [PoolAllocator](#poolallocator)
- [PoolMemoryResource](#poolmemoryresource)
- [ArenaAllocator](#arenaallocator)
- [ArenaMemoryResource](#arenamemoryresource)
- [Helpers & mlvlib](#helpers--mlvlib)
- [Contracts cheat-sheet](#contracts-cheat-sheet)

---

## Pool vs Arena use cases

**Pool** and **Arena** are both first-class public APIs. Choose the type by
lifetime, then choose stack/scope or heap for the **Pool or Arena object**.
`Domain` is optional prose for “a Pool or an Arena”; it is not a public type.

### Two scopes

| Scope | What it is | Examples |
|-------|------------|----------|
| **Domain object** | The Pool or Arena itself — the namespace or phase | `Pool pool;`, `std::unique_ptr<Pool>`, `PoolHandle::create()`, `Arena arena;`, `std::unique_ptr<Arena>` |
| **Allocation** | Things stored *in* that Pool or Arena | `make_pool_unique<Type>`, `make_pool_shared<Type>`, `make_arena_unique<Type>`, `make_arena_shared<Type>`, `PoolAllocator` / Arena containers |

Stack/scope versus heap is the lifetime of the **domain object**. Death order
is the lifetime of **allocations** relative to that domain object.

### Two primary use cases

| Type | Primary use | Death order |
|------|-------------|-------------|
| **Pool** | Long-lived allocation **namespace**: independent allocate/free, STL containers, objects whose `~T()` must run | Destroy allocations (`make_pool_unique<Type>`, `make_pool_shared<Type>`, containers) **first**, then `~Pool`. A `weak_ptr` from `make_pool_shared` keeps the combined Pool block until that weak pointer drops |
| **Arena** | **Phase / scratch** domain: allocate during a request or job, then bulk reclaim | Quiesce every Arena call that touches `engine_`: allocate, free (`deallocate` / `try_deallocate`), factories, live-handle destruction, `trim()`, `stats()`, `live_allocation_count()`, `isThreadSafe()`, and `lockPolicyName()`, then `dispose` / `reset` / `~Arena`. Leftover `make_arena_unique<Type>` / `make_arena_shared<Type>` results may still exist after that quiescent phase end; those deleters no-op and skip `~T()`. Concurrent leftover handle drop during phase end is undefined. `make_arena_shared` payloads derived from `std::enable_shared_from_this` must be destroyed while the Arena is still live |

### Two primary sub-use-cases: stack/scope vs heap

These rows are about where the **Pool or Arena object** lives, not where
`make_pool_unique<Type>` / `make_pool_shared<Type>` or
`make_arena_unique<Type>` / `make_arena_shared<Type>` store their `Type`
(those objects live in the domain’s slabs).

| | **Stack / scope** | **Heap** |
|--|-------------------|----------|
| **Pool** | `Pool pool;` — the enclosing C++ scope or member destroys the Pool object after its allocations are gone | `PoolHandle::create()` — heap Pool object with no stack/scope home; retires when handles and live allocations are both zero. `std::unique_ptr<Pool>` / `new Pool` is heap storage for the Pool object; the caller still destroys that Pool |
| **Arena** | `Arena arena;` — scope end runs `~Arena` (or you call `dispose` / `reset`). Leftover `make_arena_unique<Type>` / `make_arena_shared<Type>` results may still exist after the Arena object; destroying those handles is rescued after a quiescent phase end (quiesce every Arena call that touches `engine_`: allocate, free (`deallocate` / `try_deallocate`), factories, live-handle destruction, `trim()`, `stats()`, `live_allocation_count()`, `isThreadSafe()`, and `lockPolicyName()` first; see [Lifetime models](#lifetime-models)). `enable_shared_from_this` payloads must die while the Arena is live | `std::unique_ptr<Arena>`, heap member, or `new Arena` — the caller still disposes or destroys the Arena object |

Details and sketches: [Lifetime models](#lifetime-models). Concepts:
[CONCEPTS.md — Pool vs Arena use cases](CONCEPTS.md#pool-vs-arena-use-cases).

---

## Headers & namespace

| Header | Primary contents |
|--------|------------------|
| `spallocator/pool.hpp` | `Pool` (includes `pool_lifetime.hpp`, `pool_helpers.hpp`, and `impl/domain_engine.hpp`) |
| `spallocator/pool_helpers.hpp` | `make_pool_*`, `PoolAllocator`, `PoolDeleter` |
| `spallocator/pool_lifetime.hpp` | `PoolHandle`, `PoolLifetimeToken`, `PoolControlBlock` |
| `spallocator/arena.hpp` | `Arena`, `dispose` / `reset` (includes `arena_lifetime.hpp`, `arena_helpers.hpp`, and `impl/domain_engine.hpp`) |
| `spallocator/arena_helpers.hpp` | `make_arena_*`, `ArenaAllocator`, `ArenaDeleter` |
| `spallocator/arena_lifetime.hpp` | `ArenaLifetimeToken`, `ArenaControlBlock` |
| `spallocator/impl/domain_engine.hpp` | `DomainEngine`, ladders, alignment constants, `PoolStats`, `selectClassIndex` |
| `spallocator/impl/islab.hpp` | `ISlab` |
| `spallocator/impl/slab_mutex.hpp` | Compile-time default slab lock policy (`SPALLOCATOR_LOCK_*` → `DefaultSlabLock`) |
| `spallocator/impl/slab.hpp` | `Slab` (runtime `elem_size`) |
| `spallocator/impl/block.hpp` | `Block`, `SlotFreemap`, `selectBlockSize` / `selectBlockSizeRuntime` |
| `spallocator/impl/dyn_bitset.hpp` | `DynBitset` |
| `spallocator/impl/slab_proxy.hpp` | `SlabProxy` |
| `spallocator/spallocator.hpp` | Umbrella header for `pool.hpp`, `arena.hpp`, and `version.hpp` |
| `spallocator/version.hpp` | Library version macros and constants (`kVersionString`) |
| `spallocator/pool_pmr.hpp` | `PoolMemoryResource` (`std::pmr::memory_resource`; additive — not pulled by `spallocator.hpp`) |
| `spallocator/arena_pmr.hpp` | `ArenaMemoryResource` (additive; Arena dispose/reset no-op deallocate) |
| `spallocator/impl/helper.hpp` | Pool size caps; re-exports mlvlib helpers into `spallocator` |
| `mlvlib/lock_traits.hpp` | `BasicLockable`, `Lockable`, `DebugIntrospectableLock`, `lock_traits`, `assert_lock_held`, `MLVLIB_NO_UNIQUE_ADDRESS` (submodule) |
| `mlvlib/spinlock.hpp` | `mlvlib::SpinLock` (submodule; default lock for `Slab`) |
| `mlvlib/null_lock.hpp` | `mlvlib::NullLock` (submodule; zero-overhead single-thread lock) |
| `mlvlib/lifetimeobserver.hpp` | `mlvlib::LifetimeObserver` (submodule; optional) |

```
  Pool (orderly)  ── DomainEngine (+ SlabProxy) ──► Slab / SlabProxy → Block → Slot
  Arena (dispose) ── DomainEngine (size-class only; no Proxy) ──► Slab → Block → Slot
  make_pool_* / PoolAllocator / pool_pmr ──► Pool* (may be built from a PoolLifetimeToken / PoolHandle)
  make_arena_* / ArenaAllocator / arena_pmr ──► ArenaLifetimeToken / ArenaDeleter
  mlvlib locks / helpers (DefaultSlabLock = SpinLock|mutex|NullLock)
```

### Item vs Slot vs user pointer

Do not conflate these three names — free paths and debugging depend on them:

```text
  Slot / Item (slab layer)     header                 Caller
  ┌──────────────────────┬──────────────────┬─────────────────────────┐
  │ slot base (= Item)   │ hidden header    │ user pointer            │
  │ ISlab::allocateItem  │ magic, tag, …    │ Pool/Arena::allocate    │
  └──────────────────────┴──────────────────┴─────────────────────────┘
  ▲                      ▲                  ▲
  │                      │                  └── free / deallocate this
  │                      └── Pool/Arena owns; Slab never interprets
  └── exact cell base; freemap bit / geometry keyed here
```

**Stack:** Pool / Arena → `Slab` → Block → Slot (shared `DomainEngine`).
**Item** (`allocateItem` / `deallocateItem`) is the backend allocation handle at
the slab layer (a **slot base** for `Slab`); the **user pointer** is
`slot_base + header_size`.

`Pool` and `Arena` are the first-class public APIs (different lifetime
contracts); each `Slab<Alignment, Lock>` is a size-class engine (runtime
`elem_size`) they route into. Each alignment ladder shares one concrete `Slab`
type / vtable. See [CONCEPTS.md](CONCEPTS.md) and
[terminology-glossary.md](terminology-glossary.md).

Typical includes for pool allocation plus factories:

```cpp
#include "spallocator/pool.hpp"
#include "spallocator/spallocator.hpp"
```

Add `spallocator/impl/helper.hpp` as needed. For SpinLock / LifetimeObserver
directly, include the mlvlib headers (see [mlvlib API](../mlvlib/docs/API.md)).

---

## Pool

**Header:** `spallocator/pool.hpp`

`Pool` is the long-lived **named allocation domain**: construct a Pool for a
component or shard, allocate from it, destroy allocations first, then `~Pool`.
Multiple Pools isolate resources and can reduce contention by partitioning
traffic — that is the domain’s job, independent of how each size class stores
bytes. Phase dispose while leftover handles remain is **`Arena`**.

Operationally it is a thread-safe facade: you request a byte count (and optional
alignment); the pool chooses a backend (`Slab` size class or `SlabProxy`),
writes a small hidden header, and returns a pointer to the user payload.

**Ownership rules**

- Each successful `allocate` returns a pointer you exclusively own until a
  matching free (`deallocate` / `try_deallocate`, or a smart-pointer deleter).
- Do **not** pass pointers from another pool (or the system heap) to free, free
  the same pointer twice, or write into the hidden bytes *before* the user
  pointer.
- The pool is non-copyable and non-movable (it owns slab registries and locks).
- Always use **orderly** teardown on a **Pool**: destroy allocations
  (`make_pool_unique<Type>`, `make_pool_shared<Type>`, containers, and any
  `weak_ptr` from `make_pool_shared`) first, then the Pool object (normal
  `~T()` + return slots). For phase dispose while `make_arena_unique<Type>` /
  `make_arena_shared<Type>` results still exist, use **`Arena`**. Quiesce every Arena call that touches `engine_`: allocate, free (`deallocate` / `try_deallocate`), factories, live-handle destruction, `trim()`, `stats()`, `live_allocation_count()`, `isThreadSafe()`, and `lockPolicyName()` first; leftover `ArenaDeleter`s no-op after that phase end.
  See [Lifetime models](#lifetime-models).

Routing uses **footprint** `size + header_size` where
`header_size = max(8, alignment)`, not the bare user size. Layout details:
[IMPLEMENTATION.md — Memory layout](IMPLEMENTATION.md#memory-layout).
Why pools exist as a concept: [CONCEPTS.md — Pool](CONCEPTS.md#what-is-a-pool-and-why-use-one).

### Constants

| Name | Meaning |
|------|---------|
| `kMinAlignment` | Smallest allowed alignment (`4`) |
| `kMaxAlignment` | Largest allowed alignment (`128`) |
| `kDefaultAlignment` | Default alignment for `allocate` (`__STDCPP_DEFAULT_NEW_ALIGNMENT__`, typically `16`) |
| `kSlabNativeAlignment` | Native alignment class for request align 4/8/16 (`16`) |
| `kLadder16` / `kLadder32` / `kLadder64` / `kLadder128` | Slot sizes available on each alignment class |
| `kLadder*Count` | Number of entries in each ladder (128 has **15** rungs; others 16) |
| `kAllocMagic` | Byte written into the allocation header; checked (then cleared) on free |
| `kSlabIndexNpos` | Sentinel from class selection meaning “use large path” |

```
Alignment class 16 (eager): 16 … 4096 (16 rungs)
Alignment class 32:  32 … 8192 (16 rungs)
Alignment class 64:  64 … 16384 (16 rungs)
Alignment class 128: 128 … 24576 (15 rungs; cold — not preallocated)
```

If the footprint exceeds the maximum class on that alignment class, the pool uses
`SlabProxy` (`new[]` / `delete[]` with
`align_val_t{max(cache_line, request)}`, where cache-line size is
`mlvlib::hardware_destructive_interference_size`).

Helpers you may see in headers (usually not called directly from apps):

| Function | Role |
|----------|------|
| `nativeAlignmentClass(alignment)` | Maps request align 4/8 → 16; otherwise returns 32, 64, or 128 |
| `alignmentClassMaxElem(alignment_class)` | Max size-class slot on that alignment class |
| `maxSizeClassUserBytes(alignment)` | Max **user** bytes that still fit a size-class Slot (ladder max − header). **Arena** rejects larger; **Pool** spills to `SlabProxy` |
| `selectClassIndex(alloc_size, alignment_class)` | Ladder index or `kSlabIndexNpos` for large |

### Construction

```cpp
Pool();  // uses DefaultSlabLock (compile-time default: mlvlib::SpinLock)

template<mlvlib::BasicLockable Lock>
explicit Pool(std::in_place_type_t<Lock>);

~Pool();
PoolHandle handle();
PoolLifetimeToken lifetime_token();
std::uint64_t live_allocation_count() const noexcept;
PoolStats stats();
bool isThreadSafe() const noexcept;
std::string_view lockPolicyName() const noexcept;
PoolControlBlock* control() const noexcept;  // diagnostics
```

| | |
|--|--|
| **Effects** | Constructs an empty pool with a heap `PoolControlBlock` (`heap_owned_ == false`); all alignment-class Slabs installed with `DefaultSlabLock` (or the requested `Lock` via `std::in_place_type<Lock>`); first **Blocks** follow preallocate knobs (default: alignment class ≤16 and ElemSize ≤256). |
| **Default lock macro** | Set `SPALLOCATOR_LOCK_POLICY` to one of the constants `SPALLOCATOR_LOCK_SPINLOCK` (default), `SPALLOCATOR_LOCK_STD_MUTEX`, or `SPALLOCATOR_LOCK_NULL`, for example `-DSPALLOCATOR_LOCK_POLICY=SPALLOCATOR_LOCK_NULL` (or pass `./configure --with-lock-policy=spinlock\|mutex\|null` / `make LOCK_POLICY=...`). Any other value is a compile-time error (`slab_mutex.hpp`). |
| **`isThreadSafe()` / `lockPolicyName()`** | Report whether this `Pool`’s slabs use a thread-safe lock (`mlvlib::lock_traits<Lock>::is_thread_safe`) and its policy name (`"spinlock"`, `"std::mutex"`, `"null"`, or `"custom"`). |
| **`~Pool`** | Marks the control block dead, then destroys slabs. Destroy allocations (`make_pool_unique<Type>`, `make_pool_shared<Type>`, containers) **before** the Pool object, including any `weak_ptr` from `make_pool_shared` that still holds the combined block. Outstanding `PoolLifetimeToken`s may observe `!alive`. Leftover deleters / `PoolAllocator` / Pool PMR after `~Pool` are misuse and undefined behavior: the stored `Pool*` is dangling, so a later free is not a guaranteed abort. A release build may still print `spallocator Pool misuse` and abort if that dangling pointer reaches deallocate; a sanitizer may terminate first. A deleter or allocator constructed from an already-dead token stores a null `Pool*`; that null path is a defined abort on deallocate. Dispose while `make_arena_unique<Type>` / `make_arena_shared<Type>` results remain is **Arena**. |
| **Thread safety** | Construct/destroy from one thread; do not use the pool concurrently with its destructor. Runtime allocate/free concurrency is supported iff `isThreadSafe()` is `true` (pools built with `mlvlib::NullLock` require single-threaded or externally serialized access). |
| **Copy / move** | Deleted. |

```cpp
spallocator::Pool pool;                                     // DefaultSlabLock
spallocator::Pool mutex_pool(std::in_place_type<std::mutex>);
spallocator::Pool st_pool(std::in_place_type<mlvlib::NullLock>);
auto h = pool.handle();  // optional handle pin (does not make stack pool heap-owned)
```

### `PoolHandle`

**Header:** `spallocator/pool_lifetime.hpp` (also via `pool.hpp`)

```cpp
class PoolHandle {
public:
    PoolHandle() noexcept;
    PoolHandle(const PoolHandle&) noexcept;
    PoolHandle(PoolHandle&&) noexcept;
    static PoolHandle create();
    Pool* get() const noexcept;
    explicit operator bool() const noexcept;
    PoolControlBlock* control() const noexcept;
    PoolLifetimeToken lifetime_token() const noexcept;
};
```

| | |
|--|--|
| **`create()`** | `new Pool` + mark **heap-owned**; returns a handle (`handle_refs ≥ 1`). When `handle_refs == 0` and `live_allocs == 0`, the runtime may `delete` that pool. |
| **`pool.handle()`** | Shares the existing control block; does **not** set heap-owned (stack / caller-owned pools stay caller-destroyed). |
| **`get()`** | Live `Pool*`, or `nullptr` if empty / pool already dead. The pointer load is race-free against death; using the returned `Pool*` still requires synchronization with `~Pool` / heap retire. |

```cpp
auto h = spallocator::PoolHandle::create();
std::byte* p = h.get()->allocate(64);
h.get()->deallocate(p);
// drop last handle with no live allocs → heap Pool retired
```

### `PoolLifetimeToken`

**Header:** `spallocator/pool_lifetime.hpp` (also via `pool.hpp`)

```cpp
class PoolLifetimeToken {
public:
    Pool* get() const noexcept;
    bool alive() const noexcept;
    explicit operator bool() const noexcept;
    PoolControlBlock* control() const noexcept;
};
```

Observer / factory pin: bumps **`block_refs` only** (not `handle_refs`). Obtained
via `pool.lifetime_token()` or `handle.lifetime_token()`. Keeps the control block
readable after `~Pool` so observers can see `!alive`. `PoolDeleter` /
`PoolAllocator` / `PoolMemoryResource` snapshot `Pool*` at construction; the Pool
must outlive those objects.

### `PoolLifetimeToken` vs `PoolHandle`

One comparison — no new types. Prefer the row that matches your ownership story:

| | **`PoolLifetimeToken`** | **`PoolHandle`** |
|--|-------------------------|------------------|
| **What it pins** | `block_refs` only | **`block_refs` and `handle_refs`** (`PoolHandle::retain`); can also mint tokens |
| **Typical source** | `pool.lifetime_token()` / factories | `pool.handle()` or `PoolHandle::create()` |
| **Keeps empty heap pool alive?** | No | Yes — `handle_refs` (+ heap-owned from `create()`) |
| **After `~Pool`** | Control block stays readable; `alive()` false; `get()` nullptr | `get()` nullptr once dead; drop handles after teardown |
| **When to use** | Observe liveness; factories accept a token while the Pool is live | Share a domain across APIs; optional heap domain that retires when idle |

Runnable sketch: [`demos/demo_token_vs_handle.cpp`](../demos/demo_token_vs_handle.cpp).

### Lifetime models

The same two use cases, two domain-object storage choices, and two scopes as
[Pool vs Arena use cases](#pool-vs-arena-use-cases). Leaving
`make_pool_unique<Type>` / `make_pool_shared<Type>` results, leftover
`weak_ptr`s from `make_pool_shared`, or `PoolAllocator` containers alive across
`~Pool` is misuse and undefined behavior. `PoolHandle::create()` is the heap
Pool-object path that retires when idle.

| Model | Type | Domain-object storage | Teardown order | When to use |
|-------|------|-----------------------|----------------|-------------|
| **Orderly, scoped** | `Pool` | Stack / scope / member (`Pool pool;`) | Destroy `make_pool_unique<Type>` / `make_pool_shared<Type>` results, leftover `weak_ptr`s, and containers **first**, then destroy the Pool object | Services, STL containers, non-trivial `~T()`; long-lived namespaces |
| **Orderly, heap** | `Pool` | `PoolHandle::create()` or `std::unique_ptr<Pool>` | Same allocation-first rule; heap-owned Pool auto-`delete`s when handles and live allocs are both zero | Shared Pool object with no stack/scope home |
| **Dispose, scoped** | `Arena` | Stack / scope / member (`Arena arena;`) | Quiesce every Arena call that touches `engine_`: allocate, free (`deallocate` / `try_deallocate`), factories, live-handle destruction, `trim()`, `stats()`, `live_allocation_count()`, `isThreadSafe()`, and `lockPolicyName()`; then `dispose` / `~Arena` / `reset`. Leftover `make_arena_unique<Type>` / `make_arena_shared<Type>` **no-op** after that phase end. Destroy `enable_shared_from_this` payloads while the Arena is live | Request/job scratch in one scope |
| **Dispose, heap** | `Arena` | `std::unique_ptr<Arena>` / heap member / `new Arena` | Same dispose contract; caller still destroys the Arena object | Arena object held outside one stack frame |

Vocabulary: [terminology-glossary.md](terminology-glossary.md). Design depth:
[IMPLEMENTATION.md — Pool lifetime](IMPLEMENTATION.md#pool-lifetime-controlblock--poolhandle).
Destroying a Pool object while `make_pool_unique<Type>` / `make_pool_shared<Type>`
results (or leftover `weak_ptr`s from `make_pool_shared`) remain is misuse and
undefined behavior (`PoolDeleter` still runs `~T` and free against a dangling
`Pool*`; `make_pool_shared` uses `allocate_shared`).
Dispose while leftover `make_arena_unique<Type>` / `make_arena_shared<Type>`
results remain uses **`Arena`**. Callers must quiesce every Arena call that touches `engine_`: allocate, free
(`deallocate` / `try_deallocate`), factories, live-handle destruction,
`trim()`, `stats()`, `live_allocation_count()`, `isThreadSafe()`, and
`lockPolicyName()`, before `dispose`, `reset`, or `~Arena`. Destroying leftover Arena handles after that quiescent phase end
is rescued; concurrent leftover drop during phase end is undefined. Using
the objects after dispose is invalid. `make_arena_shared` payloads derived from
`std::enable_shared_from_this` are the exception: destroy them while the
Arena is still live.

#### Orderly Pool (long-lived namespaces)

The Pool **outlives** everything allocated from it. Destructors run, slots
return to freemaps, then `~Pool` tears down the engine. Ordinary RAII — same
mental model as “`unique_ptr` before the allocator goes away.”

```cpp
void handle_request() {
    spallocator::Pool pool;

    auto widget = spallocator::make_pool_unique<Widget>(pool /* , args */);
    auto buf = spallocator::make_pool_shared<std::byte[]>(pool, 4096);

    spallocator::PoolAllocator<int> alloc(pool);
    std::vector<int, spallocator::PoolAllocator<int>> nums(alloc);
    nums.push_back(42);

    use(widget.get(), buf.get(), nums);
    // widget / buf / nums destroy here → ~T(); buf's Pool block returns
    // when the last shared_ptr (and any weak_ptr) drops
}   // ~pool last → slabs freed; nothing left outstanding
```

Use orderly Pool whenever `Widget` (or container elements) must run real
destructors — file handles, locks, nested owning pointers, etc.

#### Arena dispose (bulk reclaim)

Quiesce every Arena call that touches `engine_`: allocate, free (`deallocate` / `try_deallocate`), factories, live-handle destruction, `trim()`, `stats()`, `live_allocation_count()`, `isThreadSafe()`, and `lockPolicyName()`, then destroy
or `dispose` the Arena object while some `make_arena_unique<Type>` /
`make_arena_shared<Type>` results may still exist. That marks the control block dead
and frees slab storage. (`reset` instead bumps **epoch** and keeps the Blocks mapped for the next phase.) When those smart
pointers later run `ArenaDeleter` after that quiescent phase end, they see
`!alive` / stale epoch and **no-op**: no `~T()`, no `try_deallocate`.
Concurrent leftover handle drop during phase end is undefined. Intentional
APR-style “throw away the region” speed — **destructors do not run** for
abandoned objects. (`shared_ptr` control blocks stay on the ordinary heap.)
`make_arena_shared` payloads derived from `std::enable_shared_from_this`
must be destroyed while the Arena is still live, before `dispose`, `reset`,
or `~Arena`. Leftover handles of those types after phase end can leak the
heap control block, because skip-`~T` leaves the internal `weak_ptr` alive.

```cpp
void scratch_phase() {
    spallocator::unique_arena_ptr<ScratchNode> leak_into_outer;
    {
        spallocator::Arena arena;

        auto a = spallocator::make_arena_unique<ScratchNode>(arena);
        auto b = spallocator::make_arena_unique<ScratchNode>(arena);
        // … build a large graph in `arena` …

        leak_into_outer = std::move(a);  // still holds an ArenaLifetimeToken
        // b destroyed here while arena is alive → normal ~ScratchNode + free
    }   // ~arena → dispose: mark dead, drop slabs (storage for *leak_into_outer)

    leak_into_outer.reset();  // deleter: !alive → skip ~ScratchNode and free
}
```

**Rules of thumb for Arena**

- Prefer `unique_arena_ptr` / `make_arena_shared` / raw `allocate`+`deallocate`
  while alive. Factories use `ArenaDeleter` (token outside the slab).
- **Size-class only:** Arena has **no `SlabProxy`**. Footprints above the
  alignment-class ladder max throw (`std::out_of_range`). Cap helper:
  `maxSizeClassUserBytes(alignment)` (e.g. default align → last `kLadder16`
  rung minus header). That limit is fixed for this build — use **Pool** for
  oversized / Proxy overflow.
- Do **not** confuse with `PoolAllocator` / Pool PMR across dispose — those are
  Pool APIs; Pool must outlive containers.
- Do not park durable resources (fds, mutexes, owning pointers to non-Arena
  memory) only inside objects you might abandon on dispose.
- `reset` invalidates prior tokens via **epoch** and **retain-capacity** reclaim
  (warm Blocks/freemaps; Block generations bump). Dispose is one-shot dead;
  reset keeps the Arena object alive for a new phase. Size-class Blocks are
  retained; there is no Proxy abandon path because Arena never installs Proxy.

#### Heap handle domain (optional)

When the Pool object has no stack/scope home, `PoolHandle::create()`
heap-allocates a pool, marks it **heap-owned**, and retires it automatically
when the last handle is dropped **and** `live_allocation_count() == 0`.
Allocations from that Pool (`make_pool_unique<Type>`, and so on) still die
before the Pool object retires.

```cpp
spallocator::PoolHandle make_shard() {
    return spallocator::PoolHandle::create();
}

void worker(spallocator::PoolHandle h) {
    auto p = spallocator::make_pool_unique<JobState>(h);
    run(*p);
    p.reset();  // live_allocs → 0; pool stays while `h` (or copies) exist
}

void run_shard() {
    auto h = make_shard();
    worker(h);           // copy bumps handle_refs
    // drop h → handle_refs 0, live_allocs 0 → delete heap Pool
}
```

`pool.handle()` on a stack pool also returns a `PoolHandle`, but does **not**
set heap-owned: dropping those handles never `delete`s the stack object.

### `allocate`

```cpp
std::byte* allocate(std::size_t size,
                    std::size_t alignment = kDefaultAlignment);
```

Reserves `size` bytes of user payload with the requested alignment and returns
a pointer to that payload (past the hidden header).

| Parameter | Description |
|-----------|-------------|
| `size` | Number of bytes the caller will use. Must be `≤ kMaxAllocationBytes` (default 1 GiB). |
| `alignment` | Required alignment of the returned pointer. Default `kDefaultAlignment` (`__STDCPP_DEFAULT_NEW_ALIGNMENT__`, typically **16** — same guarantee as `::operator new`). Must be a power of two in `[kMinAlignment, kMaxAlignment]` (`4`…`128`). |

| | |
|--|--|
| **Returns** | Pointer to `size` usable bytes, aligned to `alignment`. Exclusive ownership until free. |
| **Throws** | `std::out_of_range` if `size > kMaxAllocationBytes` or the size class has reached its `kMaxClassBytes` cap; `std::invalid_argument` if `alignment` is out of range or not a power of two; may also throw from the underlying system allocator (`std::bad_alloc` / `new`). |
| **Thread safety** | Safe for concurrent callers on the same `Pool` when `pool.isThreadSafe()` is `true`; single-threaded / externally serialized when constructed with `mlvlib::NullLock`. |

```cpp
std::byte* p = pool.allocate(100);        // default align → typically 16-byte header
std::byte* q = pool.allocate(64, 64);     // alignment-class-64 size class
```

### `deallocate` / `try_deallocate`

```cpp
void deallocate(std::byte* item);
bool try_deallocate(std::byte* item) noexcept;
```

Return a pointer previously obtained from this pool's `allocate`. Both validate the hidden header (magic, header size,
footprint) before releasing the slot.

| Parameter | Description |
|-----------|-------------|
| `item` | User pointer from `allocate`, or `nullptr`. |

| | `deallocate` | `try_deallocate` |
|--|--------------|------------------|
| **`nullptr`** | Treated as success (no-op) | Returns `true` |
| **Success** | Slot returned to the slab (or `delete[]` on large path) | Returns `true` |
| **Detected failure** | Throws `std::invalid_argument` (invalid / corrupt header, double-free of a Slot that is still free, or slab-layer rejection) | Returns `false` (does not throw) |
| **Thread safety** | Safe for concurrent callers when `pool.isThreadSafe()` is `true` | Same as `deallocate` |

These checks are best-effort misuse detection on size-class Slots. They do
not make an invalid free safe. Once a freed Slot has been reused, freeing the
stale pointer releases the new owner's Slot. The header is read before any
check, so a pointer that did not come from this library can fault.
`SlabProxy` allocations carry no hints to verify.

Prefer `try_deallocate` from `noexcept` contexts (`PoolDeleter`,
`PoolAllocator::deallocate`). Prefer throwing `deallocate` when the caller can
handle errors as exceptions.

Freeing a Slot does **not** necessarily return Slab **Blocks** to the OS; see
[`trim`](#trim).

```cpp
pool.deallocate(p);
if (!pool.try_deallocate(q)) {
    // programming error or already freed — handle without unwinding
}
```

### `trim`

```cpp
std::size_t trim(std::size_t keep_min = 1);
```

Reclaims **fully empty** size-class **Blocks** so peak RSS can drop after a
burst. Default growth is monotonic: ordinary free reuses Slots but keeps empty
Blocks mapped. (Under the hood each Slab’s `reclaimEmptyBlocks` counts/deletes Blocks.)

| Parameter | Description |
|-----------|-------------|
| `keep_min` | Minimum number of **Blocks** to retain **per size class** after reclaim. Clamped to at least `1` so the next allocation in that class stays warm. |

| | |
|--|--|
| **Returns** | Number of **Blocks** deleted across size classes. |
| **Throws** | Does not throw under normal operation. |
| **Thread safety** | Safe for concurrent callers when `pool.isThreadSafe()` is `true`. |
| **Note** | Does not affect in-flight allocations. `SlabProxy` large allocations are already returned on each free. |

```cpp
// After a spike of short-lived allocations:
pool.trim();      // keep ≥1 Block per class
pool.trim(2);     // keep a slightly larger warm set
```

### `getAllocatedMemory`

```cpp
std::size_t getAllocatedMemory();
```

| | |
|--|--|
| **Returns** | Sum of bytes in **retained size-class Blocks** currently held by the pool (not a live “bytes in use by clients” counter, and not counting transient `SlabProxy` allocations). |
| **Thread safety** | Safe for concurrent callers when `pool.isThreadSafe()` is `true`. |
| **Use** | Approximate RSS contribution of pooled Slabs; pair with `trim` when investigating retention. |

### `stats` / `PoolStats`

```cpp
struct PoolStats {
    std::uint64_t live_allocations;     // outstanding successful allocs
    std::uint64_t retained_mapped_bytes;  // size-class Block bytes held (same basis as getAllocatedMemory)
    std::uint64_t alloc_ok;
    std::uint64_t alloc_fail;           // size/align/cap/slab failures
    std::uint64_t free_ok;              // successful non-null frees
    std::uint64_t free_fail;            // try_deallocate returned false
    std::uint64_t live_hwm;             // peak live_allocations
    std::uint64_t retained_hwm;         // peak retained_mapped_bytes observed
};

PoolStats stats();
```

| | |
|--|--|
| **Returns** | Best-effort snapshot of counters and high-water marks (HWMs). Not a single transactional freeze under concurrency. |
| **`live_*` vs `retained_*`** | Live = outstanding client allocations. Retained = bytes in size-class **Blocks** still mapped (may stay high after free until `trim`). |
| **`live_hwm`** | Best-effort peak live count. By default (`SPALLOCATOR_POOL_COUNTERS=0`) it is the highest live count observed at `stats()` calls. With `SPALLOCATOR_POOL_COUNTERS=1` it is also updated by a relaxed max on each successful allocate. After `Arena::reset`, allocations abandoned by that reset are not treated as still live for later peaks. Cumulative `alloc_ok` / `free_ok` are unchanged by reset. |
| **`retained_hwm`** | Advanced when `stats()` or `trim()` observes a higher retained total (not on every allocate). |
| **`alloc_ok` / `free_ok` / `*_fail`** | Hot-path tallies; **off by default** (`SPALLOCATOR_POOL_COUNTERS=0`) so allocate/free avoid extra atomic RMWs. Enable with `-DSPALLOCATOR_POOL_COUNTERS=1` or `./configure --enable-pool-counters`. When disabled, these fields read as 0. `kPoolCountersEnabled` reports the build setting. |
| **Thread safety** | Safe for concurrent callers when `pool.isThreadSafe()` is `true`; enabled counters use relaxed atomics. |

```cpp
auto s = pool.stats();
if (s.live_hwm > threshold) { /* alert */ }
```

### `selectClassIndex`

```cpp
constexpr std::size_t selectClassIndex(std::size_t alloc_size,
                                       std::size_t alignment_class);
```

Free function (namespace `spallocator`). Maps a **footprint** onto a size-class
**index** for the given **alignment class** (16 / 32 / 64 / 128) — not a `Slab*`.
Use `nativeAlignmentClass(alignment)` to map a request alignment onto a class
before calling. Overflow past that ladder’s max returns `kSlabIndexNpos`
(large / `SlabProxy` path).

| Parameter | Description |
|-----------|-------------|
| `alloc_size` | Footprint to classify (user size + header when matching the pool path). |
| `alignment_class` | `16`, `32`, `64`, or `128` (from `nativeAlignmentClass` or an explicit ladder). |

| | |
|--|--|
| **Returns** | Ladder index, or `kSlabIndexNpos` for the large-allocation path. |
| **Thread safety** | Pure / constexpr-friendly; no shared mutable state. |

Most applications never call this; tests and tooling use it to assert which
class a footprint would hit. (`selectSlab` was removed.)

---

## Arena

**Header:** `spallocator/arena.hpp`

`Arena` is the first-class **phase / scratch** peer to Pool. Same slab engine
(`DomainEngine`) **without `SlabProxy`**: size-class ladder only; oversized
`allocate` throws. Construct `Arena arena;` (or `std::in_place_type<Lock>`),
allocate during the phase, then `dispose` / `reset` / `~Arena`.

| Member | Contract |
|--------|----------|
| **`dispose` / `~Arena`** | Marks the control block dead and drops slabs. Callers must quiesce every Arena call that touches `engine_`: allocate, free (`deallocate` / `try_deallocate`), factories, live-handle destruction, `trim()`, `stats()`, `live_allocation_count()`, `isThreadSafe()`, and `lockPolicyName()` first. Outstanding `make_arena_unique<Type>` / `make_arena_shared<Type>` results may still exist after that quiescent phase end; their `ArenaDeleter`s no-op (`!alive` → skip `~T` and free). Concurrent leftover handle drop during phase end is undefined. Destroy `make_arena_shared` payloads derived from `std::enable_shared_from_this` while the Arena is live; leftover handles of those types can leak the heap control block. Using the objects after dispose is invalid. Dispose is one-shot; calling `dispose` again does nothing. |
| **`reset`** | Quiesce every Arena call that touches `engine_`: allocate, free (`deallocate` / `try_deallocate`), factories, live-handle destruction, `trim()`, `stats()`, `live_allocation_count()`, `isThreadSafe()`, and `lockPolicyName()` first. Bumps **epoch** and retain-capacity reclaim. Prior tokens become stale and no-op after that quiescent phase end; the Arena stays alive for new allocations. Concurrent leftover drop during reset is undefined. Destroy `enable_shared_from_this` payloads before reset. After dispose, `reset` throws `std::logic_error`. |
| **`allocate` / `deallocate`** | Same header protocol as Pool while the Arena is live. Concurrent allocate/free is supported during the phase when `arena.isThreadSafe()` is `true`. Those operations, and every other Arena call that touches `engine_`, must be quiet at `dispose` / `reset` / `~Arena`. After dispose, `allocate` and `deallocate` throw `std::logic_error` and `try_deallocate` returns `false`. Leftover handles go through `ArenaDeleter`. |
| **`trim(keep_min = 1)`** | Same as [`Pool::trim`](#trim): reclaims empty Blocks and returns the count. After dispose, throws `std::logic_error`. |
| **`stats()`** | Returns an `ArenaStats`, an alias of [`PoolStats`](#stats--poolstats). After dispose, throws `std::logic_error`. |
| **`live_allocation_count()`** | Number of live allocations. Returns `0` after dispose. |
| **`isThreadSafe()` / `lockPolicyName()`** | Report the lock policy's thread safety and name. After dispose, return `false` and an empty string. |
| **`is_alive()`** | `true` until `dispose`. |
| **`control()`** | `ArenaControlBlock*` for diagnostics. |
| **`lifetime_token()`** | `ArenaLifetimeToken` (alive + epoch). Factories snapshot that token into `ArenaDeleter`. On the token, `alive()` / `operator bool` are true only while the Arena is live and the epoch matches, `get()` returns the `Arena*` in that case and `nullptr` otherwise, `epoch()` is the captured epoch, and `control()` is the control block. |
| **Lock policy** | Same compile-time `DefaultSlabLock` / `std::in_place_type<Lock>` choices as Pool. |

`make_arena_shared` stays **split-block**: object in Arena storage, heap
`shared_ptr` control block + `ArenaDeleter`. Payloads derived from
`std::enable_shared_from_this` must be destroyed while the Arena is still
live, before `dispose`, `reset`, or `~Arena`. Leftover handles of those
types after phase end can leak the heap control block, because skip-`~T`
leaves the internal `weak_ptr` alive. See [Lifetime models](#lifetime-models)
and [Smart pointers](#smart-pointers).

---

## Slab & SlabProxy

**Headers:** `spallocator/impl/islab.hpp`, `spallocator/impl/slab.hpp`,
`spallocator/impl/block.hpp`, `spallocator/impl/slab_proxy.hpp`

A **Slab** is a size-class engine: **Blocks** carved into equal **Slots**, with
bitmaps (and related maps) tracking free vs in-use. Slot size is a **runtime**
constructor argument (`elem_size`); `Alignment` (16 / 32 / 64 / 128) remains a
template parameter so each Pool ladder shares one concrete type / vtable.
That is a storage strategy, not a lifetime domain — the **Pool** or **Arena**
owns which Slabs exist and when they go away. `SlabProxy` implements the same
backend interface for oversized Pool requests via system `new[]` / `delete[]`
(no Block/Slot recycling). Arena does not install Proxy.

Application code usually stays on `Pool` / `Arena` and the smart-pointer
helpers. Use `Slab` directly only when embedding a single size class or
extending the allocator. Conceptual background:
[CONCEPTS.md — Slab](CONCEPTS.md#what-is-a-slab-and-why-use-one);
[terminology-glossary.md](terminology-glossary.md).

### `ISlab`

Polymorphic interface shared by size-class Slabs and the large-allocation proxy.

```cpp
class ISlab {
public:
    virtual AllocateItemResult allocateItem(std::size_t size,
                                            std::size_t alignment = 0) = 0;
    virtual bool deallocateItem(std::byte* item,
                                std::uint32_t block_index = /*invalid*/,
                                std::uint16_t slot_index = 0,
                                std::uint16_t block_generation = 0,
                                std::size_t alignment = 0) = 0;
    virtual std::size_t reclaimEmptyBlocks(std::size_t keep_min = 1);
    virtual void resetRetainCapacity();
    virtual std::size_t getAllocatedMemory() const;
    virtual std::uint64_t liveAllocationCount() const = 0;
    virtual bool isThreadSafe() const noexcept = 0;
    virtual std::string_view lockPolicyName() const noexcept = 0;
    virtual void bindLifetimeHook(const SlabLifetimeHook& hook) noexcept = 0;
    virtual ~ISlab() = default;
};
```

| Method | Description |
|--------|-------------|
| `allocateItem(size, alignment=0)` | Allocate an **Item**. Returns `AllocateItemResult` (`ptr`, optional routing hints for `Slab`). `ptr` is a **slot base** for `Slab` — *not* the Pool user pointer. `alignment` is the caller request; size-class `Slab` ignores it, `SlabProxy` uses `max(cache_line, alignment)`. |
| `deallocateItem(..., alignment=0)` | Free an **Item** (a **slot base** for `Slab`). With header routing hints, uses an exact indexed free; otherwise searches by address. `alignment` recovers Proxy `delete[]` pairing from the header. |
| `reclaimEmptyBlocks(keep_min)` | Drop fully empty **Blocks**; keep at least `keep_min` (default 1). |
| `resetRetainCapacity()` | Abandon all live Items and keep **Blocks** mapped with new generations (used by `Arena::reset`; default no-op). |
| `getAllocatedMemory()` | Bytes retained by this backend’s **Blocks** (default `0`). |
| `liveAllocationCount()` | Number of live Items in this backend. |
| `isThreadSafe()` / `lockPolicyName()` | Report lock thread-safety and name via `mlvlib::lock_traits<Lock>`. |
| `bindLifetimeHook(hook)` | Attach the `DomainEngine` hook for the active-slab mask and heap-Pool retirement. |

Copy/move of `ISlab` are deleted.

### `Slab`

```cpp
template<std::size_t Alignment = 16,
         mlvlib::BasicLockable Lock = DefaultSlabLock>
class Slab : public ISlab;
```

Fixed-alignment Slot allocator: each Slot is `elem_size` bytes (runtime) and
`Alignment`-aligned (`Alignment` must be 16, 32, 64, or 128; `elem_size` must be a
non-zero multiple of `Alignment`). Internally uses `Block<Alignment>`. Thread-safe
policies partition **Blocks** across `K` cache-line-aligned **Shards**;
`mlvlib::NullLock` compiles out sharding (`K = 1`).

| Method | Description |
|--------|-------------|
| `Slab(elem_size, preallocate_first_block = false, shard_count = 0)` | Construct for one size class; optional warm first Block; optional shard-count override (ignored for `NullLock`). |
| `allocateItem` / `deallocateItem` | See `ISlab`; guarded by each Shard’s `Lock`. |
| `getElemSize()` / `getAlignment()` / `getAllocSize()` | Runtime Slot size, compile-time alignment, and **Block** bytes (`selectBlockSizeRuntime`). |
| `getShardCount()` / `getBlockCount()` / `getBlockCapacity()` | Shard and Block accounting. |
| `reclaimEmptyBlocks(keep_min)` | Detach empty **Block** buffers; retain ≥ `keep_min` live Blocks. |
| `findBlockForSlot(slot_base)` | Optional encoded `block_index` for an exact **slot base**. |

`Pool` installs `Slab<16|32|64|128, Lock>` for every rung of the corresponding
ladder (class 128 has 15 rungs; the others have 16).

Empty Blocks remain mapped after free until reclaim/`Pool::trim` — intentional
monotonic growth for alloc/free latency.

### `SlabProxy`

```cpp
template<mlvlib::BasicLockable Lock = DefaultSlabLock>
class SlabProxy : public ISlab;
```

Large / overflow path: each `allocateItem(size, alignment)` is a distinct
`new[]` aligned to `max(cache_line, alignment)` (cache-line size =
`mlvlib::hardware_destructive_interference_size`); `deallocateItem` recovers
the same align from the Pool header and `delete[]`s that pointer. No freemap,
no retention across frees. Returns a **slot base** equivalent (allocation
base); the Pool still attaches its usual allocation header and returns the
**user pointer**. Uses `Lock` (with `MLVLIB_NO_UNIQUE_ADDRESS`) to guard only
its per-proxy live counter and the one-time latch of its lifetime-mask bit (never
held across `new[]`/`delete[]`). `isThreadSafe()` and `lockPolicyName()` report
`mlvlib::lock_traits<Lock>::is_thread_safe` and `mlvlib::lock_traits<Lock>::name`.

### `DynBitset`

Growable bitset used internally for “does this Block still have free Slots?”
metadata. Not part of the stable application-facing API; listed so readers of
`impl/slab.hpp` know what it is. Prefer `Pool` / `Slab` accessors for diagnostics.

---

## Smart pointers

**Headers:** `spallocator/pool_helpers.hpp` and `spallocator/arena_helpers.hpp` (both via `spallocator/spallocator.hpp`)

RAII wrappers so callers rarely manage raw `std::byte*` from `Pool` or `Arena`.

### `unique_pool_ptr` / `PoolDeleter`

```cpp
template<typename T>
using unique_pool_ptr = std::unique_ptr<T, PoolDeleter<T>>;

template<typename T>
struct PoolDeleter {
    Pool* pool = nullptr;
    void operator()(T* p) const noexcept;   // ~T() then try_deallocate; abort if Pool* is null or free fails while the Pool is live
};

template<typename T>
struct PoolDeleter<T[]> {
    Pool* pool = nullptr;
    std::size_t size = 0;                   // element count
    void operator()(T* p) const noexcept;   // reverse-order dtors, then free
};
```

| Piece | Description |
|-------|-------------|
| `pool` | Non-owning `Pool*` (from `Pool*` / `Pool&` / `PoolHandle` / token ctors). Pool must outlive the deleter. |
| `size` (array) | Number of elements to destroy; stored in the deleter when the array was created. Array unique handles default-construct, move-assign, and swap like scalar handles. |
| `operator()` | If `p` is null: no-op. Else: destructor(s), then `try_deallocate`. While the Pool is live, a bad pointer or a null `Pool*` **`std::abort()`**. Free after `~Pool` uses a dangling `Pool*` and is undefined behavior, not a guaranteed abort. Dispose-with-owners is Arena. |

Array destruction order matches stack arrays (last constructed → first
destroyed).

### `make_pool_unique`

```cpp
template<typename T, typename... Args>
    requires (!std::is_array_v<T>)
unique_pool_ptr<T> make_pool_unique(Pool* pool, Args&&... args);
// also: Pool&, PoolHandle const&, PoolLifetimeToken const&

template<typename T>  // T = U[]
    requires std::is_unbounded_array_v<T>
unique_pool_ptr<T> make_pool_unique(Pool* pool, std::size_t size);
// also: Pool&, PoolHandle const&, PoolLifetimeToken const&

// Bounded array forms are deleted — use std::array or U[].
```

**Single object**

| Parameter | Description |
|-----------|-------------|
| `pool` / `handle` / `token` | Live domain used for `allocate` / free. |
| `args...` | Forwarded to `T`’s constructor via placement new. |

| | |
|--|--|
| **Returns** | `unique_pool_ptr<T>` owning the constructed object. |
| **Alignment** | Uses `alignof(T)`, raised to `kMinAlignment` (`4`) when the type asks for 1 or 2. `static_assert` that it is `≤ kMaxAlignment` (`128`). Raw `Pool::allocate` / `Arena::allocate` still require a power of two in `[4, 128]`. |
| **Exceptions** | `std::logic_error` if `pool` is null or the token / handle is dead or empty. If construction throws, the raw block is returned to the pool, then the exception propagates (**strong guarantee**). Allocation failures throw as from `Pool::allocate`. |

**Unbounded array `T = U[]`**

| Parameter | Description |
|-----------|-------------|
| `pool` / `handle` / `token` | Live domain for the block. |
| `size` | Number of default-constructed `U` elements. |

| | |
|--|--|
| **Returns** | `unique_pool_ptr<U[]>` with deleter holding `size`. |
| **Exceptions** | `std::logic_error` if `pool` is null or the token / handle is dead or empty. `std::bad_array_new_length` if `sizeof(U) * size` would overflow. If the *k*-th element constructor throws, elements `[0, k)` are destroyed in reverse order, the block is freed, then the exception propagates. |

```cpp
auto u = spallocator::make_pool_unique<Widget>(pool, arg1, arg2);
auto a = spallocator::make_pool_unique<int[]>(pool, 100);
auto h = spallocator::PoolHandle::create();
auto u2 = spallocator::make_pool_unique<Widget>(h, arg1);
```

### `make_pool_shared`

```cpp
template<typename T, typename... Args>
    requires (!std::is_array_v<T>)
std::shared_ptr<T> make_pool_shared(Pool* pool, Args&&... args);
// also: Pool&, PoolHandle const&, PoolLifetimeToken const&

template<typename T>
    requires std::is_unbounded_array_v<T>
std::shared_ptr<T> make_pool_shared(Pool* pool, std::size_t size);
// also: Pool&, PoolHandle const&, PoolLifetimeToken const&

template<typename T>
    requires std::is_unbounded_array_v<T>
std::shared_ptr<T> make_pool_shared(Pool* pool, std::size_t size,
                                    const std::remove_extent_t<T>& init_value);
// also: Pool&, PoolHandle const&, PoolLifetimeToken const&
```

Builds a `std::shared_ptr` with `std::allocate_shared` and `PoolAllocator`, so
the object and the control block share **one Pool allocation**. Last
`shared_ptr` runs `~T()`. The block returns to the Pool when the last
`weak_ptr` drops. `std::get_deleter<PoolDeleter<Type>>` is null: this path
does not install `PoolDeleter`. Pool must outlive the `shared_ptr` and any
`weak_ptr` that still holds the combined block. `make_arena_shared` stays
split-block (object in the Arena, heap control block + `ArenaDeleter`).
Payloads derived from `std::enable_shared_from_this` must be destroyed while
the Arena is still live; leftover handles of those types can leak the heap
control block because skip-`~T` leaves the internal `weak_ptr` alive.

| Overload | Parameters | Behavior |
|----------|------------|----------|
| Single object | domain, ctor `args...` | `allocate_shared<T>(PoolAllocator<T>{…}, args...)` |
| Array | domain, `size` | `size` default-initialized elements; length in the control block. `alignof(U)` of 1 or 2 is raised to `kMinAlignment`. |
| Array + value | domain, `size`, `init_value` | `size` elements copy-initialized from `init_value` |

**Exceptions:** `std::logic_error` if `pool` is null or the token / handle is dead or empty. The array overloads throw `std::bad_array_new_length` if `sizeof(U) * size` would overflow and `std::out_of_range` if that byte count exceeds `kMaxAllocationBytes`. Other allocation and construction failures propagate from `std::allocate_shared` / `PoolAllocator`.

Bounded array overloads are deleted. Do **not** leave outstanding
`make_pool_shared<Type>` results or `weak_ptr`s from them across `~Pool`;
use Arena when leftover `make_arena_unique<Type>` / `make_arena_shared<Type>`
results must outlive dispose.

```cpp
auto s = spallocator::make_pool_shared<Widget>(pool, arg1);
auto arr = spallocator::make_pool_shared<int[]>(pool, 100);
auto filled = spallocator::make_pool_shared<int[]>(pool, 100, 42);
std::weak_ptr<Widget> w = s;
```

### `unique_arena_ptr` / `ArenaDeleter`

```cpp
template<typename T>
using unique_arena_ptr = std::unique_ptr<T, ArenaDeleter<T>>;
```

`ArenaDeleter` holds an `ArenaLifetimeToken` (alive + epoch). While the token
matches, the deleter runs `~T()` and frees. After `dispose` / `~Arena` or a
`reset` that stales the epoch, the deleter skips `~T()` and free. Leftover
handles may be destroyed after a quiescent phase end; using `*p` after
dispose is invalid. Before `dispose`, `reset`, or `~Arena`, quiesce every
Arena call that touches `engine_`: allocate, free (`deallocate` /
`try_deallocate`), factories, live-handle destruction, `trim()`, `stats()`,
`live_allocation_count()`, `isThreadSafe()`, and `lockPolicyName()`.
Concurrent leftover drop during phase end is undefined.
`make_arena_shared` payloads derived from `std::enable_shared_from_this`
are excluded from that leftover-handle rescue: destroy them while the Arena
is still live. Array unique handles default-construct, move-assign, and swap
like scalar handles; the stored element count travels with the deleter.

### `make_arena_unique` / `make_arena_shared`

Same factory shapes as the Pool helpers, taking `Arena&` or
`ArenaLifetimeToken`. `make_arena_shared` is **split-block**: object in Arena
storage, heap `shared_ptr` control block + `ArenaDeleter`. Payloads derived
from `std::enable_shared_from_this` must be destroyed while the Arena is
still live, before phase end; leftover handles of those types can leak the
heap control block. Oversized footprints throw (`Arena` has no `SlabProxy`).
Typed Arena factories raise `alignof(T)` of 1 or 2 to `kMinAlignment`.

---

## PoolAllocator

**Header:** `spallocator/pool_helpers.hpp` (also via `spallocator/spallocator.hpp`)

Standard-library-style allocator that obtains storage from a pool domain.
Enables `std::vector` and other allocator-aware facilities. The Pool must
outlive the allocator and every container that uses it. `make_pool_shared`
uses `std::allocate_shared` with this allocator, so the control block lives
in the Pool with the object.

```cpp
template<typename T>
class PoolAllocator {
public:
    using value_type = T;
    // POCCA / POCMA / POCS = false_type; is_always_equal = false_type

    explicit PoolAllocator(Pool* pool) noexcept;
    explicit PoolAllocator(PoolLifetimeToken const& token) noexcept;
    explicit PoolAllocator(Pool& pool) noexcept;
    explicit PoolAllocator(PoolHandle const& handle) noexcept;
    PoolAllocator(const PoolAllocator&) noexcept = default;
    template<typename U>
    PoolAllocator(const PoolAllocator<U>& other) noexcept;  // rebind

    [[nodiscard]] T* allocate(std::size_t n);
    void deallocate(T* p, std::size_t n) noexcept;
    [[nodiscard]] Pool* pool() const noexcept;
};
```

| Member / parameter | Description |
|--------------------|-------------|
| Constructor | Takes `Pool*`, `PoolLifetimeToken`, `Pool&`, or `PoolHandle` (snapshots `Pool*`). |
| Rebind ctor | Shares the same `Pool*` when containers rebind to node types. |
| `allocate(n)` | Space for `n` × `T` at `alignof(T)`, raised to `kMinAlignment` (`4`) when `alignof(T)` is 1 or 2. Throws `bad_array_new_length` on overflow; **`bad_alloc`** if the Pool pointer is null; otherwise same as `Pool::allocate`. |
| `deallocate(p, n)` | Returns storage for `p`. `n` ignored. `noexcept`. While the Pool is live, a bad pointer or a null `Pool*` **aborts**. Use after `~Pool` is undefined behavior. |
| `pool()` | Returns the stored `Pool*`, or `nullptr` if built from a null, dead, or empty source. |
| Equality | True iff both allocators share the same `Pool*`. |

Propagation traits are false because the domain is external and must not
silently move to another container’s allocator state.

```cpp
spallocator::Pool pool;
spallocator::PoolAllocator<int> alloc(pool);
std::vector<int, spallocator::PoolAllocator<int>> v(alloc);
v.push_back(42);
```

---

## PoolMemoryResource

**Header:** `spallocator/pool_pmr.hpp` (include explicitly; not part of
`spallocator.hpp`, so non-PMR clients avoid `<memory_resource>`).

`std::pmr::memory_resource` backed by a pool domain. Prefer
`PoolAllocator<T>` when the container type can bake the allocator in (no
virtual dispatch). Use this for polymorphic `std::pmr` containers and runtime
composition (for example a tracing decorator over the resource).

Same lifetime model as `PoolAllocator`: snapshots `Pool*`; allocate throws
`bad_alloc` if that pointer is null; deallocate **aborts** on a null Pool or
bad pointer while the Pool is live. Use after `~Pool` is undefined behavior.
Pool must outlive the resource and its containers.

```cpp
class PoolMemoryResource : public std::pmr::memory_resource {
public:
    explicit PoolMemoryResource(Pool* pool) noexcept;
    explicit PoolMemoryResource(PoolLifetimeToken const& token) noexcept;
    explicit PoolMemoryResource(Pool& pool) noexcept;
    explicit PoolMemoryResource(PoolHandle const& handle) noexcept;

    Pool* pool() const noexcept;
};
```

| Surface | Behavior |
|---------|----------|
| Constructors | `Pool*`, `PoolLifetimeToken`, `Pool&`, or `PoolHandle` (snapshots `Pool*`). |
| `allocate(bytes, alignment)` | Alignment below `kMinAlignment` (4) is raised to 4. Non-power-of-two or `> kMaxAlignment` (128) throws `bad_alloc`. Null Pool throws `bad_alloc`. Pool contract failures (`invalid_argument` / `out_of_range`) are mapped to `bad_alloc` (PMR contract). |
| `deallocate(p, bytes, alignment)` | `noexcept`. Null is a no-op. While the Pool is live, a bad pointer or a null `Pool*` **aborts**. Use after `~Pool` is undefined behavior. `bytes` / `alignment` are unused (pool frees by header). |
| `is_equal` | True iff `other` is a `PoolMemoryResource` on the same `Pool*`. |

```cpp
#include <memory_resource>
#include "spallocator/pool_pmr.hpp"

spallocator::Pool pool;
spallocator::PoolMemoryResource resource(pool);
std::pmr::vector<int> v{&resource};
v.push_back(42);
```

Demo: `demos/demo_pool_pmr.cpp` (also shows an in-demo tracing decorator).
Bench token: `--backend=pool_pmr` on `make bench`.

---

## ArenaAllocator

Pulled by `spallocator/arena.hpp` / `spallocator.hpp` (via `arena_helpers.hpp`).
Same STL allocator shape as `PoolAllocator`, but holds an `ArenaLifetimeToken`
(alive + epoch). `allocate` throws `bad_alloc` if disposed/epoch-stale, and
maps Arena ladder-max / oversize failures to `bad_alloc`. `alignof(T)` of 1
or 2 is raised to `kMinAlignment`. `deallocate` no-ops when `!alive`.
Equality: same control block **and** epoch.

**Destroy every container that uses `ArenaAllocator` before `dispose`,
`reset`, or `~Arena`.** Only the adapter's `deallocate` no-ops afterward. A
container destructor can still walk nodes or destroy elements in reclaimed
storage, even for trivially destructible elements (for example
`std::list<int>` or `std::map<int, int>`). The leftover-handle rescue covers
only `make_arena_unique` and `make_arena_shared` results. The same rule
applies to `std::allocate_shared` with an `ArenaAllocator`: drop every
`shared_ptr` and `weak_ptr` before phase end, because the control block can
live in the Arena.

```cpp
spallocator::Arena arena;
spallocator::ArenaAllocator<int> alloc(arena);
std::vector<int, spallocator::ArenaAllocator<int>> v(alloc);
v.push_back(42);
```

---

## ArenaMemoryResource

**Header:** `spallocator/arena_pmr.hpp` (include explicitly; not part of
`spallocator.hpp`).

`std::pmr::memory_resource` backed by an Arena. After dispose or reset,
`allocate` throws `bad_alloc` and `deallocate` no-ops.
Oversize / ladder-max failures map to `bad_alloc`. `is_equal` requires the same
control block **and** epoch.

**Destroy every container that uses `ArenaMemoryResource` before `dispose`,
`reset`, or `~Arena`.** Only the adapter's `deallocate` no-ops afterward. A
container destructor can still touch reclaimed storage, even for trivially
destructible elements (for example `std::pmr::list<int>`). The
leftover-handle rescue covers only `make_arena_unique` and
`make_arena_shared` results.

```cpp
#include "spallocator/arena_pmr.hpp"

spallocator::Arena arena;
spallocator::ArenaMemoryResource resource(arena);
std::pmr::vector<int> v{&resource};
```

---

## Helpers & mlvlib

**Allocator helper header:** `spallocator/impl/helper.hpp`

- Re-exports `mlvlib` helpers into `spallocator` (`print` / `println`,
  `debug_print*`, `runtime_assert`, `_KB` / `_MB` / `_GB` literals).
- Defines compile-time pool caps: `kMaxAllocationBytes`, `kMaxClassBytes`
  (override via `./configure --with-max-*-mib` / `-DSPALLOCATOR_MAX_*`).

**External utilities (submodule):** see [mlvlib](https://github.com/MLV-WIP/mlvlib)
and local docs under `mlvlib/docs/` after `git submodule update --init`.

| Utility | Header | Notes |
|---------|--------|-------|
| `mlvlib::lock_traits` & concepts | `mlvlib/lock_traits.hpp` | `BasicLockable`, `Lockable`, `DebugIntrospectableLock`, `assert_lock_held`, `MLVLIB_NO_UNIQUE_ADDRESS` |
| `mlvlib::SpinLock` | `mlvlib/spinlock.hpp` | Default lock for `Slab`; deep dive in `mlvlib/docs/deepdive/SpinLock_Analysis.md` |
| `mlvlib::NullLock` | `mlvlib/null_lock.hpp` | Zero-overhead no-op lock for single-threaded domains (debug owner assertions in `!NDEBUG`) |
| `mlvlib::LifetimeObserver` | `mlvlib/lifetimeobserver.hpp` | Optional; not required by the allocator |
| Helpers | `mlvlib/helper.hpp` | Canonical home; re-exported via `spallocator/impl/helper.hpp` |

Build requires `-Imlvlib` (Makefile sets this) so `#include "mlvlib/..."` resolves
against the submodule root.

---

## Contracts cheat-sheet

| Surface | On failure | Threads |
|---------|------------|---------|
| `Pool::allocate` | throws | Concurrent allocate/free supported when `pool.isThreadSafe()` is `true`; single-thread / externally serialized with `NullLock` |
| `Pool::deallocate` | throws | Same |
| `Pool::try_deallocate` | `false` | Same |
| `Pool::trim` / `getAllocatedMemory` | — | Same |
| `PoolDeleter` / `PoolAllocator::deallocate` | `abort` on bad pointer or null Pool while the Pool is live; leftover use after `~Pool` is undefined behavior | Pool object must outlive `make_pool_unique<Type>` results, `make_pool_shared<Type>` results (including leftover `weak_ptr`s), and containers; pointer handoff is the caller’s protocol |
| `PoolMemoryResource::allocate` | `bad_alloc` (null Pool / unsupported align / mapped Pool throws) | Same as Pool |
| `PoolMemoryResource::deallocate` | `abort` on bad pointer or null Pool while the Pool is live; leftover use after `~Pool` is undefined behavior | Same as PoolAllocator |
| `PoolHandle::create` / handle drop | may `delete` heap pool when idle | Destroy/create from one thread |
| `make_pool_unique` construction | throw; slot returned | Pool-safe |
| `Arena::allocate` | throws (disposed / oversize / caps) | Concurrent allocate/free supported during the phase when `arena.isThreadSafe()` is `true`; must be quiet at `dispose` / `reset` / `~Arena` |
| `Arena::dispose` / `reset` / `~Arena` | leftover handles no-op after quiescent phase end | Callers must quiesce every Arena call that touches `engine_`: allocate, free (`deallocate` / `try_deallocate`), factories, live-handle destruction, `trim()`, `stats()`, `live_allocation_count()`, `isThreadSafe()`, and `lockPolicyName()`. Running phase end on one thread is not sufficient. Concurrent leftover handle drop during phase end is undefined. `enable_shared_from_this` payloads must die while the Arena is live |
| `ArenaDeleter` | no-op if `!alive` or epoch-stale; otherwise `~T` + free | Arena may die while leftover handles remain, after phase-end quiescence. Concurrent leftover drop during phase end is undefined. `enable_shared_from_this` payloads must die while the Arena is live; leftover handles of those types can leak the heap control block |
| `ArenaAllocator::deallocate` / `ArenaMemoryResource::deallocate` | no-op if disposed / epoch-stale | Same as Arena. Destroy containers before `dispose` / `reset` / `~Arena`; only the adapter `deallocate` no-ops, and the leftover rescue covers only `make_arena_unique` / `make_arena_shared` results |
| `LifetimeObserver::isAlive` | — | Race-free liveness bit |
| `PoolLifetimeToken::get` / `PoolHandle::get` / `ArenaLifetimeToken::get` | — | Pointer load is race-free against death; using the returned pointer still needs shared sync with destroy |
| `PoolControlBlock::non_empty_slabs` / `live_allocation_count` | — | Chase `DomainEngine`; callers must not race `~Pool` / heap retire |
| Object members after `isAlive` | — | Complete on one strand; cross-thread needs shared sync with destroy |
| `SpinLock::lock` / `unlock` | — | Mutual exclusion + TSan annotations when built with TSan |
| `runtime_assert` | abort (debug only) | N/A |

**Prose contracts today:** alignment must be a power of two in
`[kMinAlignment, kMaxAlignment]`; size caps throw; bad frees throw or abort
on noexcept paths. These remain documentation + runtime checks.

**C++26 language contracts:** intentional follow-on for `pre` / `post` /
`contract_assert` on allocate/deallocate when the toolchain actually accepts
contract syntax. `./configure` may already select `-std=c++26` while contract
keywords are still unsupported — do not gate the library on them yet. See
[IMPLEMENTATION.md — Future work](IMPLEMENTATION.md#future-work).

See also: [IMPLEMENTATION.md](IMPLEMENTATION.md) for header layout and lock
ordering; [CONCEPTS.md](CONCEPTS.md) for when to choose each tool.
