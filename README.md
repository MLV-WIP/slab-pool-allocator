# Slab Pool Allocator

A C++ allocator with two first-class domains — **Pool** and **Arena** — backed by **slab** size-class storage, for production services that need fast, thread-safe allocation, with a clear design that also teaches well.

## Overview

**Pool** and **Arena** are isolatable allocation domains backed by **slabs** (fixed-size slot recyclers). Domain and slab are separate ideas — the Pool or Arena owns lifetime and routing; slabs implement size-class storage. Pick **Pool** for a long-lived namespace (owners die first). Pick **Arena** for a phase that can `dispose` / `reset` after callers quiesce every Arena call that touches `engine_`: allocate, free (`deallocate` / `try_deallocate`), factories, live-handle destruction, `trim()`, `stats()`, `live_allocation_count()`, `isThreadSafe()`, and `lockPolicyName()`, while leftover handles remain.

**Terminology:** Pool / Arena → Slab (size-class engine) → **Block** (mapped chunk) → Slot. See [docs/terminology-glossary.md](docs/terminology-glossary.md) and [docs/CONCEPTS.md](docs/CONCEPTS.md#terminology).

## Pool or Arena?

**Pool** and **Arena** are both first-class public types. Pick by lifetime, then pick where the **Pool or Arena object** lives.

**Two scopes**

- **Domain object scope** — the Pool or Arena itself: `Pool pool;`, `std::unique_ptr<Pool>`, `Arena arena;`, `std::unique_ptr<Arena>`, or `PoolHandle::create()`. This is the namespace or phase.
- **Allocation scope** — things stored *in* that domain: `make_pool_unique<Type>`, `make_pool_shared<Type>`, `make_arena_unique<Type>`, `make_arena_shared<Type>`, and containers that allocate from it. These are the clients of the domain.

Stack/scope versus heap below is about the **domain object**. Death order is about **allocations versus that domain object**.

**Two primary use cases**

- **Pool** — a long-lived allocation namespace. Allocate and free independently. Destroy every allocation (`make_pool_unique<Type>`, `make_pool_shared<Type>`, containers) **before** the Pool object, including any `weak_ptr` from `make_pool_shared`. Use this for services, STL containers, and objects whose destructors must run.
- **Arena** — a phase / scratch domain. Allocate during a request, job, or other bounded phase, then quiesce every Arena call that touches `engine_`: allocate, free (`deallocate` / `try_deallocate`), factories, live-handle destruction, `trim()`, `stats()`, `live_allocation_count()`, `isThreadSafe()`, and `lockPolicyName()`, then `dispose` / `reset` / `~Arena` in bulk. Leftover `make_arena_unique<Type>` / `make_arena_shared<Type>` results may still exist after that quiescent phase end; their deleters no-op and skip `~T()`. Concurrent leftover handle drop during phase end is undefined. `make_arena_shared` payloads derived from `std::enable_shared_from_this` must be destroyed while the Arena is still live; leftover handles of those types can leak the heap control block.

**Two primary sub-use-cases for each type** (where the Pool or Arena object lives)

| Type | Stack / scope | Heap |
|------|----------------|------|
| **Pool** | `Pool pool;` in a function, request handler, or object member. The C++ scope (or the enclosing object) destroys the Pool after its allocations (`make_pool_unique<Type>`, and so on) are gone. | `PoolHandle::create()` when the Pool object has no stack/scope home. The heap Pool retires when the last handle is dropped **and** live allocations are zero. `std::unique_ptr<Pool>` / `new Pool` is also heap storage for the Pool object; the caller still destroys that Pool. |
| **Arena** | `Arena arena;` in a function or phase scope. Quiesce every Arena call that touches `engine_`: allocate, free (`deallocate` / `try_deallocate`), factories, live-handle destruction, `trim()`, `stats()`, `live_allocation_count()`, `isThreadSafe()`, and `lockPolicyName()`, then `~Arena` (or `dispose` / `reset`). Leftover `make_arena_unique<Type>` / `make_arena_shared<Type>` results may outlive that quiescent phase end. Concurrent leftover drop during phase end is undefined. | `std::unique_ptr<Arena>`, a heap member, or `new Arena` when the Arena object is held outside one stack frame. The caller still quiesces, then `dispose`s or destroys the Arena object. |

`Domain` is optional prose for “a Pool or an Arena.” Callers construct **Pool** or **Arena**.

More: [CONCEPTS — Pool vs Arena use cases](docs/CONCEPTS.md#pool-vs-arena-use-cases), [API — Lifetime models](docs/API.md#lifetime-models).

**Readiness:** Pool, Arena, smart-pointer helpers, `PoolAllocator`, and `ArenaAllocator` are built for concurrent service use. Pool lifetime vs clients is defined: orderly RAII (`make_pool_unique<Type>`, `make_pool_shared<Type>`, and other Pool allocations die before the Pool object, including any `weak_ptr` from `make_pool_shared`). Dispose while leftover `make_arena_unique<Type>` / `make_arena_shared<Type>` results still exist is the **Arena** contract (`ArenaDeleter` no-ops after a quiescent `dispose` / `~Arena`). Callers must quiesce every Arena call that touches `engine_`: allocate, free (`deallocate` / `try_deallocate`), factories, live-handle destruction, `trim()`, `stats()`, `live_allocation_count()`, `isThreadSafe()`, and `lockPolicyName()` before phase end; concurrent leftover drop during phase end is undefined. `PoolHandle::create()` covers a heap Pool object that retires when idle. Per-slab locking defaults to `mlvlib::SpinLock` (from the [mlvlib](https://github.com/MLV-WIP/mlvlib) submodule) and is compile-time selectable (`spinlock`, `std::mutex`, or zero-overhead `mlvlib::NullLock` for single-threaded domains). Known follow-ons (per-class metrics, SpinLock parameters) are listed under Future Work.

**Directory map:**
```
spallocator/          # header-only allocator library
mlvlib/               # git submodule — general utils (SpinLock, NullLock, lock_traits, LifetimeObserver, helpers)
docs/                 # API, CONCEPTS, IMPLEMENTATION, learning/, glossary, comparison matrix
test/                 # Google Test suite (tester.cpp)
demos/                # example programs
bench/                # on-demand allocator comparison (`make bench`)
README.md             # this overview + build/run
```

## Key Features

- **Pool and Arena as allocation domains** — construct a Pool or Arena, share `Pool&` / `PoolHandle`, destroy Pool allocations first; `dispose` / `reset` an Arena for phase reclaim; shard domains to isolate or reduce contention
- **Slab size classes** — alignment-class ladders 16 (16B–4KB), 32 (32B–8KB), 64 (64B–16KB), 128 (128B–24KB, 15 rungs); Pool large fallback via `SlabProxy`; Arena is size-class only
- **Compile-time selectable per-slab locking** — lock-free routing + per-slab lock (`mlvlib::SpinLock` default, `std::mutex`, or zero-overhead `mlvlib::NullLock` for single-thread domains via `--with-lock-policy=` or `Pool` / `Arena` `std::in_place_type<Lock>`)
- **Smart pointers & STL** — `make_pool_unique` / `make_pool_shared` / `PoolAllocator<T>`, and `make_arena_unique` / `make_arena_shared` / `ArenaAllocator<T>`
- **Optional PMR bridge** — `PoolMemoryResource` in `pool_pmr.hpp` and `ArenaMemoryResource` in `arena_pmr.hpp` for `std::pmr` containers (prefer the typed allocator when types can bake it in)
- **Defined domain lifetime** — orderly RAII (Pool object outlives `make_pool_unique<Type>` / `make_pool_shared<Type>` results, including leftover `weak_ptr`s), Arena dispose/reset bulk reclaim, or `PoolHandle::create()` auto-retire
- **mlvlib dependency** — `SpinLock`, `NullLock`, `lock_traits`, helpers, and optional `LifetimeObserver` via the [mlvlib](https://github.com/MLV-WIP/mlvlib) submodule
- **Modern C++20+** — templates, atomics, ranges, concepts; C++23/26 when the toolchain allows

Design and API detail live under [`docs/`](docs/), not in this README.

## Quick Start

### Build and Test

Without a `config.mk`, the Makefile defaults to `BUILD_TYPE=addrsan`. `./configure` writes a persisted `config.mk` and defaults to `release`.

```bash
# Required once after clone (and after CI checkout without submodules:recursive)
git submodule update --init

# Optional: generate config.mk
./configure --enable-tests --enable-demo
# optional: pin dialect (default = newest of c++26/c++23/c++20 the compiler accepts)
# ./configure --with-cxxstd=c++20
# optional: select default slab lock policy (default = spinlock)
# ./configure --with-lock-policy=spinlock|mutex|null
# optional compile-time size knobs (defaults 8192 / 16 / 1024 MiB / 4096 MiB):
# ./configure --with-slab-target-bytes=16384 --with-slab-target-multiplier=16
# ./configure --with-max-allocation-mib=256 --with-max-class-mib=1024

# Build all enabled targets (tests + demos)
make

# Run the unit test suite
make test

# On-demand allocator comparison (not part of make test; prefer release)
make bench BUILD_TYPE=release
# make bench BUILD_TYPE=release BENCH_ARGS='--threads=4'
# make bench BUILD_TYPE=release BENCH_ARGS='--backend=new,locks'  # side-by-side lock matrix
# make bench BUILD_TYPE=release BENCH_ARGS='--align=64'   # Pool vs ::new spot-check
# make bench BUILD_TYPE=release BENCH_ARGS='--scenario=lifo --backend=pool'
# Focused perf record/report (BUILD_TYPE=profile: -O3 + frame pointers + -g)
# make profile BENCH_ARGS='--scenario=lifo --backend=slab16 --iters=2000000'
```

Binaries land under `obj/<build_type>/` for the default `spinlock` policy (or `obj/<build_type>-mutex/` / `obj/<build_type>-null/` when overridden via `--with-lock-policy=` or `LOCK_POLICY=`), with convenience symlinks in `obj/`:

```bash
./obj/addrsan/tester
# or
./obj/tester
```

**Build types** (override without re-running configure). `memsan` and
`threadsan` always pass the matching `-fsanitize=…` flags, whatever
`./configure` left in `ENABLE_MSAN` / `ENABLE_TSAN`. `addrsan` follows
`ENABLE_ASAN`, `ENABLE_LSAN`, and `ENABLE_UBSAN`, which a default
`./configure` sets to `no`. To get ASan with such a `config.mk`, run
`./configure --build-type=addrsan` or
`make BUILD_TYPE=addrsan ENABLE_ASAN=yes ENABLE_LSAN=yes ENABLE_UBSAN=yes`:

```bash
make BUILD_TYPE=debug       # unoptimized debug
make BUILD_TYPE=release     # optimized (-O3 -DNDEBUG); coverage off by default
make BUILD_TYPE=coverage    # debug flags + gcov into obj/coverage (isolated)
make BUILD_TYPE=profile     # like release + -g -fno-omit-frame-pointer (for perf)
make BUILD_TYPE=addrsan     # AddressSanitizer + LSan + UBSan (default without config.mk)
make BUILD_TYPE=memsan      # MemorySanitizer (Clang; needs host MSan runtime — not in CI)
make BUILD_TYPE=threadsan   # ThreadSanitizer (UBSan opt-in: ENABLE_UBSAN=yes)
make LOCK_POLICY=null BUILD_TYPE=release   # single-threaded NullLock build
make coverage               # → obj/coverage; runs tester + demo_tidy_surface; merges report
```

`make coverage` builds a dedicated **`obj/coverage`** tree (same debug codegen as `BUILD_TYPE=debug`, plus gcov — does not touch `obj/release` or `obj/debug`), runs **tester** and **demo_tidy_surface**, then merges their gcov data into one `spallocator/` line summary (`ci/merge-gcov.py`).

Google Test is required for `make test`. If GTest is not found, tests are disabled automatically.

### Benchmarks

On-demand harness in `bench/` (not built by default `make`, not a CI gate):

| Program | Source | What it compares |
|---------|--------|------------------|
| `bench_allocators` | `bench/bench_allocators.cpp` | `::operator new`, `Pool`, `pool_pmr`, `std::pmr` pool resources, bare `Slab<16>` |

Reports ns/op and **ratio vs `::new`**. Prefer `BUILD_TYPE=release` (`make bench` forces coverage off). Filter with `--scenario=` / `--backend=` for focused runs; `--pool-stats` for optional `PoolStats` dumps. For `perf` stacks use `make profile` (`BUILD_TYPE=profile`: `-O3` + frame pointers + `-g`). See [docs/IMPLEMENTATION.md — Performance](docs/IMPLEMENTATION.md#performance).

### Demos

Sources live in `demos/`. After `make`:

| Program | Source | What it shows |
|---------|--------|----------------|
| `demo_hello_unique` | `demos/demo_hello_unique.cpp` | Minimal `Pool` + `make_pool_unique` (RAII pairing) |
| `demo_unique_move` | `demos/demo_unique_move.cpp` | Exclusive ownership *moves* across a call boundary |
| `demo_shared_minimal` | `demos/demo_shared_minimal.cpp` | `make_pool_shared` + `use_count` |
| `demo_token_vs_handle` | `demos/demo_token_vs_handle.cpp` | `PoolLifetimeToken` vs `PoolHandle::create()` |
| `demo_orderly_vs_arena` | `demos/demo_orderly_vs_arena.cpp` | Orderly **Pool** vs **Arena** dispose/reset (production peer sketch) |
| `demo_exception_array` | `demos/demo_exception_array.cpp` | Array factory strong guarantee (throw mid-construct) |
| `demo_spalloc_shared_ptr` | `demos/demo_spalloc_shared_ptr.cpp` | Longer shared-ownership walkthrough, including `shared_ptr`s held in a `vector` |
| `demo_pool_pmr` | `demos/demo_pool_pmr.cpp` | `PoolMemoryResource` + `pmr::vector`, vs `PoolAllocator`, tracing decorator |
| `demo_tidy_surface` | `demos/demo_tidy_surface.cpp` | gtest-free API surface (clang-tidy TU + coverage companion) |

`LifetimeObserver` demos and tests live in [mlvlib](https://github.com/MLV-WIP/mlvlib).

```bash
# Build everything, then run all demos (Makefile `demo` target)
make demo

# Or run a binary directly (default build type = addrsan)
./obj/addrsan/demo_spalloc_shared_ptr
./obj/addrsan/demo_pool_pmr
# Same via obj/ symlink
./obj/demo_spalloc_shared_ptr
./obj/demo_pool_pmr
```

### Hello (minimal)

Ten lines: a stack `Pool` and RAII via `make_pool_unique`. Prefer this over raw
`allocate` / `deallocate` for objects with destructors. Runnable twin:
[`demos/demo_hello_unique.cpp`](demos/demo_hello_unique.cpp).

```cpp
#include "spallocator/spallocator.hpp"

struct Widget { explicit Widget(int v) : value(v) {} int value; };

int main() {
    // DefaultSlabLock is thread-safe by default (spinlock/mutex).
    // LOCK_POLICY=null / NullLock is single-threaded only.
    spallocator::Pool pool;
    auto w = spallocator::make_pool_unique<Widget>(pool, 42);
    (void)w->value;
    return 0;  // ~unique_pool_ptr → ~Widget → slot returned; then ~pool
}
```

`PoolLifetimeToken` vs `PoolHandle`, and orderly **Pool** vs **Arena** dispose:
[`demos/demo_token_vs_handle.cpp`](demos/demo_token_vs_handle.cpp),
[`demos/demo_orderly_vs_arena.cpp`](demos/demo_orderly_vs_arena.cpp). Hierarchy:
[CONCEPTS — How this library composes them](docs/CONCEPTS.md#how-this-library-composes-them).
Short concept tour:
[CONCEPTS — Reading path](docs/CONCEPTS.md#reading-path-short-tour).

### Basic Usage

```cpp
#include "spallocator/spallocator.hpp"

#include <vector>

int main() {
    spallocator::Pool pool;  // Thread-safe by default

    // Raw allocation (user pointer — not a slot base; see docs/API.md)
    std::byte* ptr = pool.allocate(128);
    // ... use memory ...
    pool.deallocate(ptr);

    // unique_ptr with automatic cleanup
    auto obj = spallocator::make_pool_unique<MyClass>(pool, arg1, arg2);
    auto arr = spallocator::make_pool_unique<int[]>(pool, 100);

    // shared_ptr with reference counting
    auto shared = spallocator::make_pool_shared<MyClass>(pool, arg1, arg2);
    auto copy = shared;  // Both point to same object

    // STL containers with pool allocator
    std::vector<int, spallocator::PoolAllocator<int>> vec{spallocator::PoolAllocator<int>(pool)};
    vec.push_back(42);

    return 0;
}
```

## Architecture

### Hierarchy

```mermaid
flowchart TB
  Pool["Pool — orderly lifetime / routing / isolation domain"]
  Arena["Arena — dispose / reset phase domain"]
  Engine["DomainEngine — shared ladders / headers"]
  Slab["Slab&lt;Alignment, Lock&gt; — size-class engine"]
  Proxy["SlabProxy — Pool oversized new[] / delete[]"]
  Block["Block — mapped chunk + SlotFreemap"]
  Slot["Slot — fixed cell / slot base"]
  User["user pointer = slot base + header"]

  Pool --> Engine
  Arena --> Engine
  Engine --> Slab
  Engine -->|Pool only| Proxy
  Slab --> Block
  Block --> Slot
  Slot --> User
```

Locked vocabulary: [terminology-glossary.md](docs/terminology-glossary.md).

### Core Components

| Component | File | Description |
|-----------|------|-------------|
| **Pool** | `spallocator/pool.hpp` | Orderly allocation domain; owners die before `~Pool` |
| **Pool lifetime** | `spallocator/pool_lifetime.hpp` | `PoolHandle`, `PoolLifetimeToken`, `PoolControlBlock` (also via `pool.hpp`) |
| **Arena** | `spallocator/arena.hpp` | Phase / dispose domain: size-class only, `dispose` / `reset`, tracked deleters |
| **Arena lifetime** | `spallocator/arena_lifetime.hpp` | `ArenaLifetimeToken`, `ArenaControlBlock` (also via `arena.hpp`) |
| **DomainEngine** | `spallocator/impl/domain_engine.hpp` | Shared engine behind Pool and Arena: ladders, routing by footprint/alignment, header protocol, `trim`, stats |
| **Slab** | `spallocator/impl/slab.hpp` | Fixed-size slot recycler for one size class (bitmaps, growth, reclaim) |
| **SlabProxy** | `spallocator/impl/slab_proxy.hpp` | Pool large / overflow path via system `new[]` / `delete[]` (Arena does not install Proxy) |
| **Smart Pointers** | `spallocator/pool_helpers.hpp`, `spallocator/arena_helpers.hpp` | `make_pool_unique` / `make_pool_shared` and `make_arena_unique` / `make_arena_shared` |
| **PoolAllocator** | `spallocator/pool_helpers.hpp` | Standard C++ allocator for STL containers on a Pool |
| **ArenaAllocator** | `spallocator/arena_helpers.hpp` | Standard C++ allocator for STL containers on an Arena |
| **PoolMemoryResource** | `spallocator/pool_pmr.hpp` | Optional Pool `std::pmr::memory_resource` adapter (additive header) |
| **ArenaMemoryResource** | `spallocator/arena_pmr.hpp` | Optional Arena `std::pmr::memory_resource` adapter (additive header) |
| **PoolHandle** | `spallocator/pool_lifetime.hpp` | Heap Pool handle; `create()` retires when idle |
| **Version** | `spallocator/version.hpp` | Library version macros and constants (`kVersionString`) |
| **Helper** | `spallocator/impl/helper.hpp` | Domain size caps; re-exports general helpers from mlvlib (impl/) |
| **Lock policy** | `spallocator/impl/slab_mutex.hpp` | Compile-time default slab lock selection (`SPALLOCATOR_LOCK_*` → `DefaultSlabLock`) |
| **Lock primitives** | `mlvlib/spinlock.hpp`, `null_lock.hpp`, `lock_traits.hpp` (submodule) | `mlvlib::SpinLock`, `mlvlib::NullLock`, `BasicLockable` concepts & `lock_traits` |
| **LifetimeObserver** | `mlvlib/lifetimeobserver.hpp` (submodule) | Standalone liveness helper (optional; not required by Pool or Arena) |

### Size Classes

Per-alignment ladders (`Slab<Alignment, Lock>` with runtime `elem_size`). Align 4/8 use the 16-byte alignment class.

```
Alignment class 16: 16 … 4096 (16 rungs; engines eager, Blocks may map on demand)
Alignment class 32: 32 … 8192
Alignment class 64: 64 … 16384
Alignment class 128: 128 … 24576 (15 rungs; cold)
```

On **Pool**, requests beyond an alignment-class max → `SlabProxy` (`new[]` with
`align_val_t{max(cache_line, request)}`, where cache-line size is
`mlvlib::hardware_destructive_interference_size`). **Arena** has no `SlabProxy`:
`allocate` above `maxSizeClassUserBytes(alignment)` throws `std::out_of_range`,
and `ArenaAllocator` / `ArenaMemoryResource` throw `std::bad_alloc`.

Intermediate sizes (48, 96, 192, 384, 768) reduce internal fragmentation. Slabs are selected by **total footprint** (requested size + allocation header), not the user size alone — see [docs/IMPLEMENTATION.md](docs/IMPLEMENTATION.md).

## Performance Characteristics

| Operation | Complexity | Notes |
|-----------|------------|-------|
| Allocation | O(1) amortized | Two-level bitmap optimization |
| Deallocation | O(1) | Header-indexed free; O(log m) per Shard only on the unhinted fallback (m = Blocks in that Shard) |
| SpinLock lock/unlock | O(1) | No contention case |

**Space Overhead**: Header width is `header_size = max(8, alignment)`. With the
default alignment (`kDefaultAlignment` / `__STDCPP_DEFAULT_NEW_ALIGNMENT__`,
typically 16) that is a **16-byte** header — ~12.5% for a 128-byte user request
before bitset amortization. Explicit `allocate(N, 8)` still uses an 8-byte
header. Details in [docs/IMPLEMENTATION.md](docs/IMPLEMENTATION.md#memory-layout).

## Requirements

- **Minimum**: C++20 with a working `<format>`, `std::ranges`, and `atomic_flag::wait` / `notify_one`
- **Dialect**: `./configure` selects the newest of C++26 / C++23 / C++20 the compiler accepts (`--with-cxxstd=` to pin)
- **`std::print`**: used when `__cpp_lib_print` is set; otherwise a `std::format`-based shim in `helper.hpp`
- **Compilers**: GCC 11+, Clang 18+ recommended for full dialect probing (older may work at C++20)
- **Dependencies**: Google Test (for unit tests)

## Documentation

| Doc | Role |
|-----|------|
| **[docs/API.md](docs/API.md)** | Public API reference: contracts, thread-safety, short usage snippets (including helpers) |
| **[docs/CONCEPTS.md](docs/CONCEPTS.md)** | Conceptual / learning-oriented guide (pools, slabs, lifetime patterns, teaching path) |
| **[docs/learning/](docs/learning/)** | Short lessons on ownership and layout (L00–L10, including L04a and L04b) with diagrams — complements CONCEPTS |
| **[docs/IMPLEMENTATION.md](docs/IMPLEMENTATION.md)** | Architecture, design trade-offs, and production readiness |
| **[docs/terminology-glossary.md](docs/terminology-glossary.md)** | Locked Pool / Slab / Block / Slot vocabulary |
| **[docs/allocator-comparison-matrix.md](docs/allocator-comparison-matrix.md)** | Research note: libc / drop-in heaps / bump arenas vs this Pool/Slab domain |
| **[SpinLock Analysis](mlvlib/docs/deepdive/SpinLock_Analysis.md)** | SpinLock correctness and performance deep dive (linked from IMPLEMENTATION) |

Source headers also carry design comments.

## Testing

The suite in `test/tester.cpp` covers slab growth/trim, size-class routing, header validation (including interior frees), thread safety, compile-time lock policies (`SpinLock`, `std::mutex`, `NullLock`), smart-pointer exception safety, Arena `dispose` / `reset` and leftover handles, `PoolAllocator` / `ArenaAllocator` STL integration, and `PoolMemoryResource` / `ArenaMemoryResource` / `std::pmr`. SpinLock, NullLock, lock_traits, and LifetimeObserver tests live in mlvlib.

Multi-threaded **torture** cases (`BlockTest.MultiThreadTorture*`, `SlabTest.MultiThreadTorture*` — size-class only, no `SlabProxy` — and `PoolTest.MultiThreadTorture*`) sit alongside the focused `PoolTest.MultiThreadRandomizedChurnWithConcurrentTrimStorm` regression. Suite-wide MT worker count (tortures, `MultiThreadTest`, TrimStorm churn, lock-policy threaded churn, heap-retirement drain) is configurable like bench:

```bash
./obj/threadsan/tester --threads=8 --gtest_filter='*Torture*'
# or: SPALLOCATOR_TEST_THREADS=8 ./obj/threadsan/tester …
```

Default when unset: `hardware_concurrency() * 8 / 10`. Scenario-fixed shard tests (e.g. 6-thread trim drain, 16-thread oversubscribed hop) keep their hardcodes. `PoolApiBoundaryTest.*` exercises public Pool / factory / allocator contracts without peeking at headers or freemaps. CI uses small torture round defaults; for longer local soaks:

```bash
SPALLOCATOR_TORTURE_ROUNDS=200 SPALLOCATOR_TORTURE_STAGGER_US=50 \
  ./obj/threadsan/tester --gtest_filter='*Torture*:*TrimStorm*'
```

```bash
make test
# equivalent:
make && ./obj/addrsan/tester
```

CI (`.github/workflows/c-cpp.yml`) runs the full suite for **release** (`-O3 -DNDEBUG`), **addrsan**, and **threadsan** (covering both `SpinLock` and `std::mutex`), plus a **null-st** single-threaded `NullLock` matrix (`addrsan` and `release`; MT tortures skip there), on both clang and gcc. Coverage is a dedicated sibling workflow (`.github/workflows/coverage.yml`): `--build-type=coverage` / `make coverage` → **`obj/coverage`**, with the merged `spallocator/` table published to the Actions **job Summary** and a **`coverage-summary`** artifact (no external coverage host required). Locally:

```bash
./configure --build-type=release --enable-tests && make test
./configure --with-lock-policy=null --build-type=release --enable-tests && make test
```

### Static analysis (clang-tidy / cppcheck)

```bash
make tidy       # regenerate compile_commands.json + clang-tidy (demo_tidy_surface)
make cppcheck   # cppcheck on headers / tests / demos / bench
```

`make tidy` forces **debug**, **no sanitizers**, **no coverage** for the
Makefile-written `compile_commands.json` (gitignored; no bear). Single TU:
`demos/demo_tidy_surface.cpp` (gtest-free; avoids parsing Google Test). Policy
in `.clang-tidy` reports header diagnostics only under `spallocator/` (excludes
mlvlib/gtest/system). CI: `.github/workflows/clang-tidy.yml` — single
**clang-builder** job on every push/PR (`cxxstd=auto`), beside Validation.
cppcheck: `.github/workflows/cppcheck.yml`.

## Future Work

- Per-class metrics breakdown (PoolStats counters/HWMs shipped)
- Configurable SpinLock parameters

### Research / design backlog

Recorded for later (not scheduled). See also
[docs/IMPLEMENTATION.md — Research / design backlog](docs/IMPLEMENTATION.md#research--design-backlog).

- Consider dropping fixed size-class slots in favor of shaping buffers to
  `(element size + header) × N` (or similar multiples)
- Dedicated bump / size-based arena facility — **deferred** (use **Arena**
  `dispose` / `~Arena` for bulk reclaim today; see IMPLEMENTATION backlog for
  revival shape)
- Consider a C99-compliant wrapper API for callers that want the pool interface
  from C (opaque handle ≈ `PoolHandle`)

## References

- [Bonwick (1994) - The Slab Allocator](https://www.usenix.org/legacy/publications/library/proceedings/bos94/full_papers/bonwick.ps) - Original USENIX paper
- [Linux SLAB/SLUB/SLOB](https://www.kernel.org/doc/gorman/html/understand/understand011.html) - Kernel implementations
- [memcached](https://memcached.org/) - Popularized slab allocation for user-space
- Patrice Roy - *C++ Memory Management* (Packt, 2025) - arenas, deferred reclamation, allocators/PMR; strategy mapping in [docs/CONCEPTS.md](docs/CONCEPTS.md#choosing-a-memory-strategy)

## License

BSD 3-Clause License — Copyright (c) 2025-2026, Michael VanLoon.

See [`LICENSE`](LICENSE) for the full text (also referenced via SPDX in headers).

## Contributing

Production quality and clarity are the same bar. Contributions should:
- Prefer simple designs that stay correct under concurrency and failure
- Avoid obscurely complex micro-optimizations, preferring simplicity and clarity
- Always be mindful of performance impact where it is compatible with simplicity and clarity
- Explain *why* in comments and docs, not just *what*; keep claims aligned with the code
- Add or update tests for every behavior change
- Document design, intention, and tradeoffs

### Git / releases

- Prefer **rebase merge** into `main` so each landed commit stays a Conventional Commit (`feat:`, `fix:`, `perf:`, `docs:`, `chore:`, …). CI runs commitlint on PRs and on pushes to any branch (tag pushes skipped).
- Do **not** push from `main`/`master`, and do not push updates to `refs/heads/main`. Trunk advances via pull request only.
- Canonical SemVer is cut by **semantic-release** on `main` only (GitHub Release + `v*` tag + `spallocator/version.hpp`). Dev/PR identity: `git describe --tags --match 'v*' --always`.
- Node / semantic-release / commitlint live in the shared **[MLV-WIP/release-tooling](https://github.com/MLV-WIP/release-tooling)** repo; this project only has thin workflow wrappers and project-specific `scripts/set-version.py`.

Enable local hooks:

```bash
# Cursor-safe (recommended): chain .githooks through Cursor agent-hooks
./scripts/ensure-githooks-chain.sh

# Or point hooksPath at .githooks directly (fine outside Cursor):
# git config core.hooksPath .githooks

# Optional: clone release-tooling next to this repo for offline commitlint config
# git clone git@github.com:MLV-WIP/release-tooling.git ../release-tooling
```

`.githooks/pre-push` aborts if `HEAD` is trunk or if the push destination is trunk (including when a feature branch’s upstream is wrongly `origin/main`).  
`.githooks/commit-msg` runs commitlint (`@commitlint/cli@^21.2.1`; requires **Node ≥ 22.12**) using the shared release-tooling config (`RELEASE_TOOLING_REF` default `v1.4.0`).

## AI Assistance Declaration

Full initial implementation developed with light AI assistance (tab complete and documentation).
Initial implementation designed and coded exclusively by Michael VanLoon.

Standard library adaptations (make_unique and make_shared support, standard allocator support,
traits) developed with AI assistance, but in all cases, all code has been validated, reviewed, and
forged by human hands, and inspired by human software development experience.

Later iterations, including deep dives into micro-performance optimizations, expanding test
coverage, doing A/B tradeoff testing, driven heavily with AI assistance, guided by
my goals and intuition. AI used extensively to implement CI automation, with goals and
direction driven by me.

AI systems used during development: Cursor/Grok Build, Claude Code, Grok, GitHub Copilot.

The current AI-assisted workflow often looks like this:
- Describe idea, design goal, or problem area
- Iterate with AI, sometimes taking multiple iterations to plan and improve
  - Allow AI to write code for one step of the specific goal
  - Read, verify, and iterate over the code changes
  - When ready, allow targeted commit for this specific step
  - No merge and no PR without my explicit consent
  - Move on to the next step only when I give consent
- When a string of small, targeted commits is deemed ready
  - Run unit tests, sometimes on both Linux and macOS
  - Run A/B performance comparisons if appropriate
  - If investigating prospective development direction
    - Evaluate acceptance criteria (performance, complexity, adherence to goal)
    - If all criteria met, move on to merge steps
    - If work fails to meet criteria, abandon branch
  - When ready for merge
    - If working on sub-branch, allow merge up to dev branch
    - If working on dev branch, allow PR and review CI results
    - Iterate on CI code review feedback if necessary before PR is accepted
  - GitHub CI undergoes full validation
    - Multiple CI validation phases are built into the pipeline
      - Multi-config builds (release, addrsan, threadsan, coverage) with unit tests; local dual-host checks on Linux and macOS when relevant
      - Cursor bugbot (bug analysis)
      - Copilot analysis (bug and security analysis)
      - cppcheck (bug analysis)
      - clang tidy (syntax and language usage)
    - Pushes to origin for dev branches receive full CI validation pass
      - All CI validation issues must be addressed before proceeding with further development
    - PRs for merge to main receive full CI validation pass
      - All CI validation issues must be addressed before PR merge to main
- At no point is AI allowed to do development, commit, push, merge steps unsupervised.
