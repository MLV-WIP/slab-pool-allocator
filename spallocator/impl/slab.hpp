/*
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * Copyright (c) 2025-2026, Michael VanLoon
 * All rights reserved.
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions are met:
 *
 * 1. Redistributions of source code must retain the above copyright notice, this
 *    list of conditions and the following disclaimer.
 *
 * 2. Redistributions in binary form must reproduce the above copyright notice,
 *    this list of conditions and the following disclaimer in the documentation
 *    and/or other materials provided with the distribution.
 *
 * 3. Neither the name of the copyright holder nor the names of its
 *    contributors may be used to endorse or promote products derived from
 *    this software without specific prior written permission.
 *
 * THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS "AS IS"
 * AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
 * IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE ARE
 * DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT HOLDER OR CONTRIBUTORS BE LIABLE
 * FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL
 * DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR
 * SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER
 * CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY,
 * OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE
 * OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
 */

#ifndef SPALLOCATOR_IMPL_SLAB_HPP_
#define SPALLOCATOR_IMPL_SLAB_HPP_

#include <algorithm>
#include <atomic>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <format>
#include <functional>
#include <iterator>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string_view>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

#include "impl/block.hpp"
#include "impl/dyn_bitset.hpp"
#include "impl/helper.hpp"
#include "impl/islab.hpp"
#include "impl/slab_mutex.hpp"

// Number of independent sub-slab shards per thread-safe Slab:
//   0 (default): auto-size at runtime from std::thread::hardware_concurrency(),
//                rounded up to a power of two (2x cores, clamped to
//                [SPALLOCATOR_MIN_AUTO_SLAB_SHARDS, SPALLOCATOR_MAX_SLAB_SHARDS]).
//   1..64 (power of two): force a fixed shard count for thread-safe policies.
// Non-thread-safe policies (NullLock) always compile with 1 shard so sharding,
// thread-id lookup, and shard-id bit-packing compile out completely.
#ifndef SPALLOCATOR_SLAB_SHARDS
#  define SPALLOCATOR_SLAB_SHARDS 0
#endif

#ifndef SPALLOCATOR_MIN_AUTO_SLAB_SHARDS
#  define SPALLOCATOR_MIN_AUTO_SLAB_SHARDS 8
#endif

#ifndef SPALLOCATOR_MAX_SLAB_SHARDS
#  define SPALLOCATOR_MAX_SLAB_SHARDS 64
#endif


namespace spallocator
{

    namespace detail
    {
        // Out-of-line cold throw helpers keep std::format / exception-construction
        // IR and landing pads out of Slab::allocateItem() and Slab::deallocateItem(),
        // allowing the hot fast paths to inline cleanly and avoid stack-frame spills.
        [[noreturn]] SPALLOCATOR_COLD_NOINLINE inline void throwSizeExceedsElemSize(
            std::size_t size, std::size_t elem_size)
        {
            throw std::invalid_argument(
                std::format("Requested size {} exceeds slab element size {}", size, elem_size));
        }

        [[noreturn]] SPALLOCATOR_COLD_NOINLINE inline void throwMaxBlocksExceeded(
            std::size_t max_blocks, std::size_t block_bytes)
        {
            throw std::out_of_range(
                std::format("Cannot allocate more than {} blocks of size {} bytes",
                            max_blocks, block_bytes));
        }

        [[noreturn]] SPALLOCATOR_COLD_NOINLINE inline void throwInvalidArgument(const char* msg)
        {
            throw std::invalid_argument(msg);
        }

        // Format inside the cold helper so std::format / exception IR stays out of
        // hot allocateItem/deallocateItem (same intent as throwSizeExceedsElemSize).
        // Prefer this over inline throw std::invalid_argument(std::format(...)).
        template<class... Args>
        [[noreturn]] SPALLOCATOR_COLD_NOINLINE inline void throwInvalidArgument(
            std::format_string<Args...> fmt, Args&&... args)
        {
            throw std::invalid_argument(
                std::format(fmt, std::forward<Args>(args)...));
        }

        // Per-thread preferred shard hint. Initialized from a monotonic counter
        // so the main thread starts on shard 0 and the first K threads start on
        // disjoint shards with zero collisions. Updated adaptively when try_lock()
        // hopping moves a thread away from a contended or preempted shard.
        inline std::size_t& currentThreadShardHint() noexcept
        {
            static std::atomic<std::size_t> next_index{0};
            static thread_local std::size_t my_shard =
                next_index.fetch_add(1, std::memory_order_relaxed);
            return my_shard;
        }

        // Resolve the default runtime shard count for thread-safe Slabs (cached
        // once per process). Over-sizing to ~2x hardware_concurrency() gives
        // try_lock() hopping immediate uncontended headroom even under heavy
        // oversubscription, while lazy secondary-shard allocation keeps unused
        // shards at 0 mapped Blocks.
        inline std::size_t defaultShardCount() noexcept
        {
            static constexpr auto kConfigured =
                static_cast<std::size_t>(SPALLOCATOR_SLAB_SHARDS);
            static constexpr auto kMinAuto =
                static_cast<std::size_t>(SPALLOCATOR_MIN_AUTO_SLAB_SHARDS);
            static constexpr auto kMaxShards =
                static_cast<std::size_t>(SPALLOCATOR_MAX_SLAB_SHARDS);

            if constexpr (kConfigured != 0)
            {
                return kConfigured;
            }
            else
            {
                static const std::size_t detected = []() noexcept -> std::size_t {
                    const unsigned int hw = std::thread::hardware_concurrency();
                    if (hw == 0)
                    {
                        return kMinAuto;
                    }
                    const std::size_t target = std::bit_ceil(static_cast<std::size_t>(hw) * 2u);
                    return std::clamp(target, kMinAuto, kMaxShards);
                }();
                return detected;
            }
        }

        inline std::size_t normalizeShardCount(std::size_t requested) noexcept
        {
            static constexpr auto kMaxShards =
                static_cast<std::size_t>(SPALLOCATOR_MAX_SLAB_SHARDS);
            if (requested == 0)
            {
                return defaultShardCount();
            }
            if (requested >= kMaxShards)
            {
                return kMaxShards;
            }
            return std::bit_ceil(requested);
        }

        // Geometric capacity reservation so pre-reserving for strong exception
        // safety preserves O(1) amortized growth (std::vector::reserve(n + 1)
        // grows linearly on libstdc++).
        template<typename Vec>
        inline void reserveGeometric(Vec& vec, std::size_t min_cap)
        {
            if (vec.capacity() < min_cap)
            {
                const std::size_t doubled = vec.capacity() * 2;
                vec.reserve(doubled > min_cap ? doubled : min_cap);
            }
        }
    } // namespace detail

    // Compound key: every slot is Alignment-aligned because each Block uses
    // align_val_t{Alignment} and elem_size_ is a multiple of Alignment.
    //
    // Relationship between Slab, Shard, and Block:
    //
    //   Slab<Alignment, Lock>
    //    ├── primary_shard_ (Shard[0], inline — zero extra heap alloc in ST)
    //    └── shard_dir_.secondary_shards (Shard[1..K-1], lazily allocated on first MT touch)
    //          │
    //          ▼   Each Shard (cache-line aligned when thread-safe, owns one Lock)
    //         Shard[s]
    //          ├── lock, blocks_, alloc_cursor_{block,slot}_, live_allocs_   [hot]
    //          ├── block_available_map_, address_index_, trimmed_blocks_     [cold]
    //          └── blocks_[0 .. M-1]
    //                │
    //                ▼   Each live Block owns one aligned OS buffer (block_bytes_)
    //               Block[local_idx]
    //                ├── freemap_ (bitmask of occupied slots), generation_
    //                └── buffer_ ──► [ Slot 0 | Slot 1 | ... | Slot N-1 ]
    //                                 (each slot is runtime elem_size_ bytes, Alignment-aligned)
    //
    //   Encoded routing hint: block_index = (local_idx << shard_dir_.shard_bits) | s
    //
    // Concurrency architecture (dynamic lazy shards + try_lock hopping):
    //   - Thread-safe Slabs partition Blocks across K cache-line-aligned Shards,
    //     where K defaults to clamp(bit_ceil(2 * hardware_concurrency()), 8, 64)
    //     (or an explicit SPALLOCATOR_SLAB_SHARDS / constructor override).
    //     NullLock compiles with K = 1 so all sharding compiles out completely.
    //   - Shard 0 lives inline inside Slab; Shards 1..K-1 are heap-allocated once
    //     on first multi-threaded touch (wait-free acquire load on the fast path),
    //     and each shard's blocks_ remains empty until allocated from, preserving
    //     cold / single-threaded RSS and compact sizeof(Slab).
    //   - Steady-state allocateItem() tries shard.lock.try_lock() on the thread's
    //     preferred shard; on contention (thread collision or lock-holder
    //     preemption under oversubscription), it hops across up to kMaxHopProbes
    //     neighboring shards with try_lock() and updates its preferred shard,
    //     blocking only when all probed shards are simultaneously busy.
    //   - Routing hints pack `(local_idx << shard_bits_) | shard_id` into
    //     block_index so shard 0 / local 0 encodes as 0, and even at K = 64
    //     (6 shard bits) the 20-bit compact-8 header still addresses 16,384
    //     Blocks/shard (128 MiB/shard, 8 GiB/class) with zero header expansion.
    template<std::size_t Alignment = 16,
             mlvlib::BasicLockable Lock = DefaultSlabLock>
    class Slab: public ISlab
    {
    public: // types
        using lock_type = Lock;
        using lock_traits = mlvlib::lock_traits<Lock>;
        using block_type = Block<Alignment>;

    public: // Pool / ISlab interface
        // preallocate_first_block: map one data block in primary_shard_ (shard 0)
        // at construction (warm start). false leaves all shards empty until the
        // first allocateItem.
        // shard_count: 0 selects defaultShardCount() (runtime hw_concurrency or
        // SPALLOCATOR_SLAB_SHARDS); non-zero overrides K for this Slab (rounded
        // up to a power of two in [1, kMaxShardCount], ignored for NullLock).
        explicit Slab(std::size_t elem_size,
                            bool preallocate_first_block = false,
                            std::size_t shard_count = 0);
        ~Slab() override;

        AllocateItemResult allocateItem(std::size_t size,
                                        std::size_t alignment = 0) override;
        bool deallocateItem(std::byte* item,
                            std::uint32_t block_index = kInvalidBlockIndex,
                            std::uint16_t slot_index = 0,
                            std::uint16_t block_generation = 0,
                            std::size_t alignment = 0) override;

        // Release backing buffers of fully empty Blocks back to the OS while
        // retaining at least keep_min total live Blocks (clamped to >= 1).
        // Shards are reclaimed high-to-low so secondary shards drain completely
        // to 0 Blocks while shard 0 retains the warm Block.
        std::size_t reclaimEmptyBlocks(std::size_t keep_min = 1) override;

        // Arena::reset: abandon live slots; keep mapped Blocks; bump generations
        // so stale header hints fail closed if someone frees after reset.
        void resetRetainCapacity() override;

        std::size_t getAllocatedMemory() const override { return getBlockCount() * block_bytes_; }
        std::uint64_t liveAllocationCount() const override;

        bool isThreadSafe() const noexcept override { return lock_traits::is_thread_safe; }
        std::string_view lockPolicyName() const noexcept override { return lock_traits::name; }

        void bindLifetimeHook(const SlabLifetimeHook& hook) noexcept override { lifetime_ = hook; }

    public: // Slab inspection & direct-use queries
        std::size_t getElemSize() const noexcept { return elem_size_; }
        constexpr std::size_t getAlignment() const noexcept { return Alignment; }
        std::size_t getAllocSize() const noexcept { return block_bytes_; }
        std::size_t getShardCount() const noexcept;
        std::size_t getBlockCount() const noexcept { return total_live_blocks_.load(std::memory_order_relaxed); }
        std::size_t getBlockCapacity() const noexcept;
        std::size_t getAvailabilityMapBytes() const noexcept;

        // `slot_base` must be an exact Slot start (not a Pool user pointer).
        // Returns the encoded block_index matching AllocateItemResult::block_index.
        std::optional<std::size_t> findBlockForSlot(std::byte* slot_base) const;

        // --- Internal implementation ---

    private: // types
        // Compact {base, local_block_index} entry stored in each shard's
        // lazily-sorted address_index_ so unhinted deallocateItem() and
        // findBlockForSlot() can resolve any slot pointer to its local Block
        // via binary search without scanning blocks_.
        struct BlockAddrEntry
        {
            std::byte* base{nullptr};
            std::uint32_t block_index{0};
        };

        // Self-contained sub-slab shard. Cache-line aligned for thread-safe locks
        // so adjacent shards never false-share (uses
        // mlvlib::hardware_destructive_interference_size — 128 B on Apple Silicon,
        // typically 64 B elsewhere); compactly aligned for NullLock.
        // Hot fields are packed into the leading cache line; cold metadata
        // (growth, availability map, trim, unhinted address index) follows.
        struct alignas(lock_traits::is_thread_safe
                           ? mlvlib::hardware_destructive_interference_size
                           : alignof(void*)) Shard
        {
            // Hot cache line: lock placed first so std::mutex never splits across
            // a destructive-interference boundary; SpinLock/NullLock fit the
            // remaining hot cursor/live fields in the same leading line on
            // typical 64 B platforms (and still within the first line at 128 B).
            MLVLIB_NO_UNIQUE_ADDRESS mutable Lock lock{};
            std::vector<block_type> blocks_;
            std::size_t alloc_cursor_block_{0};
            std::uint64_t live_allocs_{0};
            std::uint16_t alloc_cursor_slot_{0};

            // Live Block gens are [1, 65535]; 0 is reserved (header "no hint" /
            // dead-shell sentinel). nextBlockGenerationLocked skips 0 on wrap.
            std::uint16_t next_block_generation_{1};
            bool address_index_sorted_{true};

            // Cold metadata: touched only on full<->available edges, growth, trim,
            // diagnostics, or unhinted frees.
            DynBitset block_available_map_;
            std::atomic<std::size_t> live_block_count_{0};
            std::vector<BlockAddrEntry> address_index_;
            std::vector<std::uint32_t> trimmed_blocks_;
        };

        // Read-mostly directory for lazily-allocated secondary shards (1..K-1).
        // Cache-line aligned so worker threads reading
        // secondary_shards/shard_mask/shard_bits never false-share with shard 0's
        // hot lock and cursor (and so init_lock is isolated from other Slab
        // members). Hot read-mostly fields are packed first ahead of the cold
        // init_lock. Omitted via EBO when !kCanShard.
        struct alignas(mlvlib::hardware_destructive_interference_size) DynamicShardDir
        {
            std::atomic<Shard*> secondary_shards{nullptr};
            std::size_t shard_mask{0};
            std::uint8_t shard_bits{0};

            // Cold: touched only once on first MT touch and in ~Slab().
            std::unique_ptr<Shard[]> secondary_owner{};
            MLVLIB_NO_UNIQUE_ADDRESS mutable Lock init_lock{};
        };

        struct EmptyShardDir
        {
        };

        // Custom deleter for RawBufferPtr, which stages an aligned OS Block
        // buffer allocated outside shard.lock. Keeping ownership in a unique_ptr
        // ensures the buffer is freed outside all locks on exception or if
        // another thread freed a slot while we allocated the OS buffer.
        struct RawBufferDeleter
        {
            void operator()(std::byte* ptr) const noexcept { block_type::freeRawBuffer(ptr); }
        };
        using RawBufferPtr = std::unique_ptr<std::byte, RawBufferDeleter>;

        // Transactional rollback guard for a single reserved slot against
        // total_live_blocks_ (max_blocks_ budget) held while allocating a new OS
        // buffer outside shard.lock. Calls fetch_sub(1) on scope exit unless
        // commit() is invoked after the Block is published into its shard.
        struct BlockBudgetGuard
        {
            std::atomic<std::size_t>* counter{nullptr};

            BlockBudgetGuard() noexcept = default;
            explicit BlockBudgetGuard(std::atomic<std::size_t>* c) noexcept : counter(c) {}
            ~BlockBudgetGuard() noexcept;

            BlockBudgetGuard(const BlockBudgetGuard&) = delete;
            BlockBudgetGuard& operator=(const BlockBudgetGuard&) = delete;

            void commit() noexcept { counter = nullptr; }
        };

    private: // non-copyable / non-movable
        Slab(const Slab&) = delete;
        Slab& operator=(const Slab&) = delete;
        Slab(Slab&&) = delete;
        Slab& operator=(Slab&&) = delete;

    private: // internal helpers — sharding & index encoding
        Shard* tryGetShard(std::size_t shard_id) noexcept;
        const Shard* tryGetShard(std::size_t shard_id) const noexcept;
        Shard& getOrCreateShard(std::size_t shard_id);
        SPALLOCATOR_COLD_NOINLINE Shard* initSecondaryShards();
        Shard* ensureSecondaryShards();

        std::uint32_t encodeBlockIndex(std::size_t shard_id, std::size_t local_idx) const noexcept;
        std::pair<std::size_t, std::size_t> decodeBlockIndex(
            std::uint32_t block_index) const noexcept;

    private: // internal helpers — allocation
        SPALLOCATOR_ALWAYS_INLINE AllocateItemResult tryAllocateInShardLocked(
            Shard& shard, std::size_t shard_id) noexcept;

        SPALLOCATOR_ALWAYS_INLINE AllocateItemResult allocateSlotFromBlockLocked(
            Shard& shard, std::size_t shard_id, std::size_t local_idx, block_type& blk) noexcept;

        SPALLOCATOR_COLD_NOINLINE std::size_t findAvailableBlockLocked(
            const Shard& shard, std::size_t start, std::size_t nblocks) const noexcept;

        // Contended try_lock() shard-hopping path: probes up to kMaxHopProbes
        // neighboring shards without blocking, updating pref_ref on success, and
        // falls back to blocking on start_shard only if all probed shards are busy.
        SPALLOCATOR_NOINLINE AllocateItemResult allocateContended(
            std::size_t& pref_ref, std::size_t start_shard);

        // Cold growth / work-stealing path when the chosen shard has no free slot.
        SPALLOCATOR_COLD_NOINLINE AllocateItemResult allocateSlow(std::size_t shard_id);

        bool tryReserveBlockBudget() noexcept;

        // Publish a pre-allocated buffer into a trimmed Block (O(1)) or append
        // a new Block inside `shard`. Caller must hold shard.lock and a reserved
        // max_blocks_ budget slot. Returns {local_block_index, alloc_result}.
        std::pair<std::size_t, AllocateItemResult> publishBlockBufferLocked(
            Shard& shard,
            std::size_t shard_id,
            RawBufferPtr& raw_buf,
            bool allocate_first_slot);

        static std::uint16_t nextBlockGenerationLocked(Shard& shard) noexcept;

        // Latch this Slab's bit in PoolControlBlock::non_empty_slabs_ once on
        // the very first allocation into this Slab (never runs again in steady state).
        SPALLOCATOR_COLD_NOINLINE void publishSlabActive() noexcept;

    private: // internal helpers — deallocation, reclaim & address index
        void reclaimShardLocked(Shard& shard,
                                std::size_t keep_min,
                                std::vector<std::byte*>& to_free);

        void resetRetainCapacityShardLocked(Shard& shard);

        SPALLOCATOR_NOINLINE bool deallocateUnhinted(std::byte* item);

        // Try to free `item` within `shard` (caller holds shard.lock).
        // Returns {found_in_shard, pinned_for_retirement}. Throws std::invalid_argument
        // if `item` falls inside a live Block of this shard but is misaligned or double-freed.
        std::pair<bool, bool> tryDeallocateUnhintedInShardLocked(Shard& shard, std::byte* item);

        std::optional<std::size_t> findBlockForSlotInShardLocked(
            Shard& shard, std::byte* slot_base) noexcept;
        std::optional<std::size_t> findBlockForSlotInShardConstLocked(
            const Shard& shard, std::byte* slot_base) const noexcept;
        std::optional<std::size_t> binarySearchAddressIndex(
            const Shard& shard, std::byte* slot_base) const noexcept;
        static void appendAddressEntryNoThrow(
            Shard& shard, std::byte* base, std::uint32_t local_idx) noexcept;

    private: // compile-time constants
        static constexpr std::size_t kConfiguredShards{
            static_cast<std::size_t>(SPALLOCATOR_SLAB_SHARDS)};
        static constexpr std::size_t kMinAutoShards{
            static_cast<std::size_t>(SPALLOCATOR_MIN_AUTO_SLAB_SHARDS)};
        static constexpr std::size_t kMaxShardCount{
            static_cast<std::size_t>(SPALLOCATOR_MAX_SLAB_SHARDS)};
        static constexpr std::size_t kMaxShardBits{
            static_cast<std::size_t>(std::countr_zero(kMaxShardCount))};
        static constexpr bool kCanShard{
            lock_traits::is_thread_safe && (kConfiguredShards != 1)};
        static constexpr std::size_t kMaxHopProbes{8};

        static_assert(kMaxShardCount >= 1 && kMaxShardCount <= 64 &&
                          (kMaxShardCount & (kMaxShardCount - 1)) == 0,
                      "SPALLOCATOR_MAX_SLAB_SHARDS must be a power of two in [1, 64]");
        static_assert(kMinAutoShards >= 1 && kMinAutoShards <= kMaxShardCount &&
                          (kMinAutoShards & (kMinAutoShards - 1)) == 0,
                      "SPALLOCATOR_MIN_AUTO_SLAB_SHARDS must be a power of two in [1, SPALLOCATOR_MAX_SLAB_SHARDS]");
        static_assert(kConfiguredShards == 0 ||
                          (kConfiguredShards >= 1 && kConfiguredShards <= kMaxShardCount &&
                           (kConfiguredShards & (kConfiguredShards - 1)) == 0),
                      "SPALLOCATOR_SLAB_SHARDS must be 0 (auto) or a power of two in [1, SPALLOCATOR_MAX_SLAB_SHARDS]");
        // max_blocks_ validated at runtime in the constructor (depends on elem_size).

    private: // data members (ordered for cache locality & EBO)
        // Shard 0 lives inline first so ST engines never heap-allocate secondary
        // shards and so its hot lock/cursor stay isolated from metadata below
        // (perf placement — not visual outward-API order).
        Shard primary_shard_{};

        MLVLIB_NO_UNIQUE_ADDRESS
        std::conditional_t<kCanShard, DynamicShardDir, EmptyShardDir> shard_dir_{};

        // Runtime geometry fixed at construction (cold vs shard-0 hot path).
        std::size_t elem_size_{0};
        std::size_t block_bytes_{0};
        std::size_t slots_per_block_{0};
        std::size_t max_blocks_{0};

        // Exact sum of live Blocks across all shards (updated only on rare Block
        // growth or reclaimEmptyBlocks; never touched in steady-state alloc/free).
        std::atomic<std::size_t> total_live_blocks_{0};

        // Non-owning hook into PoolControlBlock's sticky active-slab mask.
        SlabLifetimeHook lifetime_{};
        std::atomic<bool> slab_published_{false};
    };


    // ---------------------------------------------------------------------------
    // Slab::BlockBudgetGuard
    // ---------------------------------------------------------------------------

    template<std::size_t Alignment, mlvlib::BasicLockable Lock>
    inline Slab<Alignment, Lock>::BlockBudgetGuard::~BlockBudgetGuard() noexcept
    {
        if (counter != nullptr)
        {
            counter->fetch_sub(1, std::memory_order_relaxed);
        }
    }


    // ---------------------------------------------------------------------------
    // Slab — Pool / ISlab interface
    // ---------------------------------------------------------------------------

    template<std::size_t Alignment, mlvlib::BasicLockable Lock>
    inline Slab<Alignment, Lock>::Slab(std::size_t elem_size,
                                                   bool preallocate_first_block,
                                                   std::size_t shard_count)
    {
        if (elem_size == 0 || (elem_size % Alignment) != 0 || elem_size < Alignment) [[unlikely]]
        {
            detail::throwInvalidArgument(
                "Slab elem_size must be a non-zero multiple of Alignment");
        }
        elem_size_ = elem_size;
        block_bytes_ = selectBlockSizeRuntime(elem_size_);
        slots_per_block_ = block_bytes_ / elem_size_;
        if (slots_per_block_ == 0 || slots_per_block_ > block_type::kMaxSlots ||
            slots_per_block_ > std::numeric_limits<std::uint16_t>::max()) [[unlikely]]
        {
            detail::throwInvalidArgument("Slab slots_per_block out of range");
        }
        max_blocks_ = kMaxClassBytes / block_bytes_;
        if (max_blocks_ < 1) [[unlikely]]
        {
            detail::throwInvalidArgument("Slab block_bytes exceeds kMaxClassBytes");
        }
        if (max_blocks_ > (std::numeric_limits<std::uint32_t>::max() >> kMaxShardBits)) [[unlikely]]
        {
            detail::throwInvalidArgument("Slab max_blocks exceeds routing hint width");
        }

        if constexpr (kCanShard)
        {
            const std::size_t count = detail::normalizeShardCount(shard_count);
            shard_dir_.shard_mask = count - 1;
            shard_dir_.shard_bits = static_cast<std::uint8_t>(std::countr_zero(count));
        }
        else
        {
            (void)shard_count;
        }

        debug_println(
            "Slab created with element size: {}, alignment: {}, allocation size: {}, "
            "shards={}, preallocate_first_block={}",
            getElemSize(), getAlignment(), getAllocSize(), getShardCount(), preallocate_first_block);

        if (preallocate_first_block)
        {
            (void)tryReserveBlockBudget();
            BlockBudgetGuard budget(&total_live_blocks_);
            RawBufferPtr staged_buf(block_type::allocateRawBuffer(block_bytes_));
            typename lock_traits::guard_type guard(primary_shard_.lock);
            (void)publishBlockBufferLocked(primary_shard_, 0, staged_buf, false);
            budget.commit();
        }
    }

    template<std::size_t Alignment, mlvlib::BasicLockable Lock>
    inline Slab<Alignment, Lock>::~Slab()
    {
        // Non-virtual: avoid virtualCallInConstructor from ~Slab debug print.
        debug_println("Slab destroyed, freeing {} bytes of memory",
                      getBlockCount() * block_bytes_);
    }

    template<std::size_t Alignment, mlvlib::BasicLockable Lock>
    inline AllocateItemResult Slab<Alignment, Lock>::allocateItem(std::size_t size,
                                                                  std::size_t alignment)
    {
        // Pool passes request alignment so SlabProxy can honor it; size-class
        // Slab ignores it (Block buffers already match template Alignment).
        // Cheap invariant: when non-zero, the request must map to this ladder
        // (align 4/8/16 → Slab<16>; 32→32; 64→64; 128→128).
        runtime_assert(
            alignment == 0 ||
                alignment == Alignment ||
                (Alignment == 16 && (alignment == 4 || alignment == 8)),
            "Slab::allocateItem alignment must map to this Slab Alignment");

        // Must remain active in release builds: an oversized request would
        // otherwise be placed in a too-small slot (silent overrun).
        if (size > elem_size_) [[unlikely]]
        {
            detail::throwSizeExceedsElemSize(size, elem_size_);
        }

        if constexpr (!kCanShard)
        {
            {
                typename lock_traits::guard_type guard(primary_shard_.lock);
                if (AllocateItemResult res = tryAllocateInShardLocked(primary_shard_, 0);
                    res.ptr != nullptr) [[likely]]
                {
                    return res;
                }
            }
            return allocateSlow(0);
        }
        else
        {
            std::size_t& pref_ref = detail::currentThreadShardHint();
            const std::size_t pref = pref_ref & shard_dir_.shard_mask;

            // Fast single-threaded / single-shard path: while no secondary
            // shards have been initialized and this thread maps to shard 0,
            // use lock() instead of try_lock(). On glibc, pthread_mutex_lock
            // elides atomic RMWs in single-threaded processes (~7.5 ns/op),
            // whereas pthread_mutex_trylock does not. Once any second thread
            // touches a secondary shard, secondary_shards becomes non-null and
            // all threads use try_lock() + shard hopping.
            if (pref == 0 &&
                shard_dir_.secondary_shards.load(std::memory_order_relaxed) == nullptr)
            {
                {
                    typename lock_traits::guard_type guard(primary_shard_.lock);
                    if (AllocateItemResult res = tryAllocateInShardLocked(primary_shard_, 0);
                        res.ptr != nullptr) [[likely]]
                    {
                        return res;
                    }
                }
                return allocateSlow(0);
            }

            Shard& shard = getOrCreateShard(pref);

            if constexpr (lock_traits::supports_try_lock)
            {
                if (shard.lock.try_lock()) [[likely]]
                {
                    {
                        std::scoped_lock guard(std::adopt_lock, shard.lock);
                        if (AllocateItemResult res = tryAllocateInShardLocked(shard, pref);
                            res.ptr != nullptr) [[likely]]
                        {
                            return res;
                        }
                    }
                    return allocateSlow(pref);
                }
                return allocateContended(pref_ref, pref);
            }
            else
            {
                {
                    typename lock_traits::guard_type guard(shard.lock);
                    if (AllocateItemResult res = tryAllocateInShardLocked(shard, pref);
                        res.ptr != nullptr) [[likely]]
                    {
                        return res;
                    }
                }
                return allocateSlow(pref);
            }
        }
    }

    template<std::size_t Alignment, mlvlib::BasicLockable Lock>
    inline bool Slab<Alignment, Lock>::deallocateItem(std::byte* item,
                                                                std::uint32_t block_index,
                                                                std::uint16_t slot_index,
                                                                std::uint16_t block_generation,
                                                                std::size_t /*alignment*/)
    {
        if (!item) [[unlikely]]
        {
            return false;
        }

        const bool has_index = (block_index != kInvalidBlockIndex);

        // block_generation == 0 means "no hint" (never a live Block gen).
        const bool has_gen = (block_generation != 0);

        if (has_index && has_gen) [[likely]]
        {
            const auto [shard_id, local_idx] = decodeBlockIndex(block_index);
            Shard* const shard_ptr = tryGetShard(shard_id);
            if (shard_ptr == nullptr) [[unlikely]]
            {
                detail::throwInvalidArgument(
                    "Invalid item pointer; block_index out of range");
            }

            bool pinned = false;
            {
                Shard& shard = *shard_ptr;
                typename lock_traits::guard_type guard(shard.lock);

                if (local_idx >= shard.blocks_.size()) [[unlikely]]
                {
                    detail::throwInvalidArgument(
                        "Invalid item pointer; block_index out of range");
                }

                block_type& blk = shard.blocks_[local_idx];
                if (!blk.isLive()) [[unlikely]]
                {
                    debug_println(
                        "Invalid item pointer; Block not live: "
                        "block_index={}, hint_gen={}",
                        block_index, block_generation);
                    detail::throwInvalidArgument(
                        "Invalid item pointer; block not live (trimmed shell) "
                        "block_index={} hint_gen={}",
                        block_index, block_generation);
                }
                if (blk.generation() != block_generation) [[unlikely]]
                {
                    debug_println(
                        "Invalid item pointer; generation mismatch: "
                        "block_index={}, live={}, blk_gen={}, hint_gen={}",
                        block_index, blk.isLive(), blk.generation(), block_generation);
                    detail::throwInvalidArgument(
                        "Invalid item pointer; block generation mismatch "
                        "block_index={} blk_gen={} hint_gen={} live_count={}",
                        block_index, blk.generation(), block_generation,
                        blk.liveCount());
                }

                if (slot_index >= slots_per_block_ || item != blk.slotAddress(slot_index)) [[unlikely]]
                {
                    debug_println(
                        "Invalid item pointer; slot_index address mismatch: "
                        "slot_index={}, blk_addr={}, blk_slot_addr={}",
                        slot_index, static_cast<void*>(item),
                        static_cast<void*>(blk.slotAddress(slot_index)));
                    detail::throwInvalidArgument(
                        "Invalid item pointer; slot_index address mismatch");
                }

                if (!blk.testSlot(slot_index)) [[unlikely]]
                {
                    debug_println(
                        "Invalid item pointer; slot already free: "
                        "block_index={}, slot_index={}",
                        block_index, slot_index);
                    detail::throwInvalidArgument("Item is already free");
                }

                const bool was_full = blk.isFull();
                blk.deallocateSlot(slot_index);
                if (was_full) [[unlikely]]
                {
                    shard.block_available_map_.set(local_idx);
                    if (shard.alloc_cursor_block_ == local_idx)
                    {
                        shard.alloc_cursor_slot_ = slot_index;
                    }
                }

                if (--shard.live_allocs_ == 0 && lifetime_.isHeapOwned()) [[unlikely]]
                {
                    pinned = lifetime_.tryPinIfOrphanedHeapPool();
                }

                debug_println("Item freed via hint ({}/{}), block.freemap: {}",
                              block_index, slot_index, printHex(blk.freemap()));
            }
            return pinned;
        }

        if (has_index != has_gen) [[unlikely]]
        {
            debug_println(
                "Invalid item pointer; inconsistent block routing hint: "
                "has_index={}, has_gen={}",
                has_index, has_gen);
            detail::throwInvalidArgument(
                "Invalid item pointer; inconsistent block routing hint");
        }

        return deallocateUnhinted(item);
    }

    template<std::size_t Alignment, mlvlib::BasicLockable Lock>
    inline std::size_t Slab<Alignment, Lock>::reclaimEmptyBlocks(std::size_t keep_min)
    {
        keep_min = std::max(keep_min, std::size_t{1});

        // Declared before shard locks so backing buffers are freed outside all locks.
        std::vector<std::byte*> to_free;

        // Reclaim high-to-low across shards so secondary shards drain completely
        // to 0 Blocks while shard 0 retains the warm Block when keep_min == 1.
        if constexpr (kCanShard)
        {
            if (Shard* const sec = shard_dir_.secondary_shards.load(std::memory_order_acquire);
                sec != nullptr)
            {
                for (std::size_t s = shard_dir_.shard_mask; s-- > 0;)
                {
                    Shard& shard = sec[s];
                    typename lock_traits::guard_type guard(shard.lock);
                    reclaimShardLocked(shard, keep_min, to_free);
                }
            }
        }

        {
            typename lock_traits::guard_type guard(primary_shard_.lock);
            reclaimShardLocked(primary_shard_, keep_min, to_free);
        }

        for (std::byte* buf : to_free)
        {
            block_type::freeRawBuffer(buf);
        }

        return to_free.size();
    }

    template<std::size_t Alignment, mlvlib::BasicLockable Lock>
    inline void Slab<Alignment, Lock>::resetRetainCapacity()
    {
        if constexpr (kCanShard)
        {
            if (Shard* const sec = shard_dir_.secondary_shards.load(std::memory_order_acquire);
                sec != nullptr)
            {
                // secondary_shards[0 .. shard_mask) = shards 1..K-1 (same as trim).
                for (std::size_t s = 0; s < shard_dir_.shard_mask; ++s)
                {
                    Shard& shard = sec[s];
                    typename lock_traits::guard_type guard(shard.lock);
                    resetRetainCapacityShardLocked(shard);
                }
            }
        }

        {
            typename lock_traits::guard_type guard(primary_shard_.lock);
            resetRetainCapacityShardLocked(primary_shard_);
        }
    }

    template<std::size_t Alignment, mlvlib::BasicLockable Lock>
    inline void Slab<Alignment, Lock>::resetRetainCapacityShardLocked(Shard& shard)
    {
        mlvlib::assert_lock_held(shard.lock);

        const std::size_t nblocks = shard.blocks_.size();
        for (std::size_t i = 0; i < nblocks; ++i)
        {
            block_type& blk = shard.blocks_[i];
            if (!blk.isLive())
            {
                continue;
            }
            const std::uint16_t gen = nextBlockGenerationLocked(shard);
            blk.resetRetainCapacity(gen);
            // Full Blocks had their available bit cleared; restore after free-all.
            if (i < shard.block_available_map_.size())
            {
                shard.block_available_map_.set(i);
            }
        }
        shard.live_allocs_ = 0;
        shard.alloc_cursor_block_ = 0;
        shard.alloc_cursor_slot_ = 0;
    }

    template<std::size_t Alignment, mlvlib::BasicLockable Lock>
    inline std::uint64_t Slab<Alignment, Lock>::liveAllocationCount() const
    {
        std::uint64_t total = 0;
        {
            typename lock_traits::guard_type guard(primary_shard_.lock);
            total += primary_shard_.live_allocs_;
        }
        if constexpr (kCanShard)
        {
            if (const Shard* const sec = shard_dir_.secondary_shards.load(std::memory_order_acquire);
                sec != nullptr)
            {
                for (std::size_t i = 0; i < shard_dir_.shard_mask; ++i)
                {
                    typename lock_traits::guard_type guard(sec[i].lock);
                    total += sec[i].live_allocs_;
                }
            }
        }
        return total;
    }


    // ---------------------------------------------------------------------------
    // Slab — Inspection & direct-use queries
    // ---------------------------------------------------------------------------

    template<std::size_t Alignment, mlvlib::BasicLockable Lock>
    inline std::size_t Slab<Alignment, Lock>::getShardCount() const noexcept
    {
        if constexpr (kCanShard)
        {
            return shard_dir_.shard_mask + 1;
        }
        else
        {
            return 1u;
        }
    }

    template<std::size_t Alignment, mlvlib::BasicLockable Lock>
    inline std::size_t Slab<Alignment, Lock>::getBlockCapacity() const noexcept
    {
        if constexpr (!kCanShard)
        {
            return primary_shard_.blocks_.size();
        }
        else
        {
            std::size_t total = 0;
            {
                typename lock_traits::guard_type guard(primary_shard_.lock);
                total += primary_shard_.blocks_.size();
            }
            if (const Shard* const sec = shard_dir_.secondary_shards.load(std::memory_order_acquire);
                sec != nullptr)
            {
                for (std::size_t i = 0; i < shard_dir_.shard_mask; ++i)
                {
                    typename lock_traits::guard_type guard(sec[i].lock);
                    total += sec[i].blocks_.size();
                }
            }
            return total;
        }
    }

    template<std::size_t Alignment, mlvlib::BasicLockable Lock>
    inline std::size_t Slab<Alignment, Lock>::getAvailabilityMapBytes() const noexcept
    {
        if constexpr (!kCanShard)
        {
            return primary_shard_.block_available_map_.bytes();
        }
        else
        {
            std::size_t total = 0;
            {
                typename lock_traits::guard_type guard(primary_shard_.lock);
                total += primary_shard_.block_available_map_.bytes();
            }
            if (const Shard* const sec = shard_dir_.secondary_shards.load(std::memory_order_acquire);
                sec != nullptr)
            {
                for (std::size_t i = 0; i < shard_dir_.shard_mask; ++i)
                {
                    typename lock_traits::guard_type guard(sec[i].lock);
                    total += sec[i].block_available_map_.bytes();
                }
            }
            return total;
        }
    }

    template<std::size_t Alignment, mlvlib::BasicLockable Lock>
    inline std::optional<std::size_t> Slab<Alignment, Lock>::findBlockForSlot(
        std::byte* slot_base) const
    {
        if (primary_shard_.live_block_count_.load(std::memory_order_acquire) != 0)
        {
            typename lock_traits::guard_type guard(primary_shard_.lock);
            if (const auto local_idx = findBlockForSlotInShardConstLocked(primary_shard_, slot_base);
                local_idx.has_value())
            {
                return static_cast<std::size_t>(encodeBlockIndex(0, *local_idx));
            }
        }

        if constexpr (kCanShard)
        {
            if (const Shard* const sec = shard_dir_.secondary_shards.load(std::memory_order_acquire);
                sec != nullptr)
            {
                for (std::size_t s = 1; s <= shard_dir_.shard_mask; ++s)
                {
                    const Shard& shard = sec[s - 1];
                    if (shard.live_block_count_.load(std::memory_order_acquire) == 0)
                    {
                        continue;
                    }
                    typename lock_traits::guard_type guard(shard.lock);
                    if (const auto local_idx = findBlockForSlotInShardConstLocked(shard, slot_base);
                        local_idx.has_value())
                    {
                        return static_cast<std::size_t>(encodeBlockIndex(s, *local_idx));
                    }
                }
            }
        }
        return std::nullopt;
    }


    // ---------------------------------------------------------------------------
    // Slab — Internal helpers (sharding & index encoding)
    // ---------------------------------------------------------------------------

    template<std::size_t Alignment, mlvlib::BasicLockable Lock>
    inline Slab<Alignment, Lock>::Shard*
    Slab<Alignment, Lock>::tryGetShard(std::size_t shard_id) noexcept
    {
        if constexpr (!kCanShard)
        {
            return (shard_id == 0) ? &primary_shard_ : nullptr;
        }
        else
        {
            if (shard_id == 0)
            {
                return &primary_shard_;
            }
            if (shard_id > shard_dir_.shard_mask) [[unlikely]]
            {
                return nullptr;
            }
            Shard* const sec = shard_dir_.secondary_shards.load(std::memory_order_acquire);
            return (sec != nullptr) ? (sec + (shard_id - 1)) : nullptr;
        }
    }

    template<std::size_t Alignment, mlvlib::BasicLockable Lock>
    inline const Slab<Alignment, Lock>::Shard*
    Slab<Alignment, Lock>::tryGetShard(std::size_t shard_id) const noexcept
    {
        if constexpr (!kCanShard)
        {
            return (shard_id == 0) ? &primary_shard_ : nullptr;
        }
        else
        {
            if (shard_id == 0)
            {
                return &primary_shard_;
            }
            if (shard_id > shard_dir_.shard_mask) [[unlikely]]
            {
                return nullptr;
            }
            const Shard* const sec = shard_dir_.secondary_shards.load(std::memory_order_acquire);
            return (sec != nullptr) ? (sec + (shard_id - 1)) : nullptr;
        }
    }

    template<std::size_t Alignment, mlvlib::BasicLockable Lock>
    inline Slab<Alignment, Lock>::Shard&
    Slab<Alignment, Lock>::getOrCreateShard(std::size_t shard_id)
    {
        if constexpr (!kCanShard)
        {
            return primary_shard_;
        }
        else
        {
            if (shard_id == 0)
            {
                return primary_shard_;
            }
            return ensureSecondaryShards()[shard_id - 1];
        }
    }

    template<std::size_t Alignment, mlvlib::BasicLockable Lock>
    Slab<Alignment, Lock>::Shard*
    Slab<Alignment, Lock>::initSecondaryShards()
    {
        if constexpr (kCanShard)
        {
            typename lock_traits::guard_type guard(shard_dir_.init_lock);
            Shard* sec = shard_dir_.secondary_shards.load(std::memory_order_relaxed);
            if (sec == nullptr)
            {
                shard_dir_.secondary_owner = std::make_unique<Shard[]>(shard_dir_.shard_mask);
                sec = shard_dir_.secondary_owner.get();
                shard_dir_.secondary_shards.store(sec, std::memory_order_release);
            }
            return sec;
        }
        else
        {
            return nullptr;
        }
    }

    template<std::size_t Alignment, mlvlib::BasicLockable Lock>
    inline Slab<Alignment, Lock>::Shard*
    Slab<Alignment, Lock>::ensureSecondaryShards()
    {
        if constexpr (kCanShard)
        {
            Shard* sec = shard_dir_.secondary_shards.load(std::memory_order_acquire);
            if (sec == nullptr) [[unlikely]]
            {
                sec = initSecondaryShards();
            }
            return sec;
        }
        else
        {
            return nullptr;
        }
    }

    template<std::size_t Alignment, mlvlib::BasicLockable Lock>
    inline std::uint32_t Slab<Alignment, Lock>::encodeBlockIndex(
        std::size_t shard_id, std::size_t local_idx) const noexcept
    {
        if constexpr (!kCanShard)
        {
            return static_cast<std::uint32_t>(local_idx);
        }
        else
        {
            return static_cast<std::uint32_t>((local_idx << shard_dir_.shard_bits) | shard_id);
        }
    }

    template<std::size_t Alignment, mlvlib::BasicLockable Lock>
    inline std::pair<std::size_t, std::size_t>
    Slab<Alignment, Lock>::decodeBlockIndex(std::uint32_t block_index) const noexcept
    {
        if constexpr (!kCanShard)
        {
            return {0u, static_cast<std::size_t>(block_index)};
        }
        else
        {
            return {
                static_cast<std::size_t>(block_index & shard_dir_.shard_mask),
                static_cast<std::size_t>(block_index >> shard_dir_.shard_bits),
            };
        }
    }


    // ---------------------------------------------------------------------------
    // Slab — Internal helpers (allocation)
    // ---------------------------------------------------------------------------

    template<std::size_t Alignment, mlvlib::BasicLockable Lock>
    SPALLOCATOR_ALWAYS_INLINE AllocateItemResult
    Slab<Alignment, Lock>::tryAllocateInShardLocked(
        Shard& shard, std::size_t shard_id) noexcept
    {
        const std::size_t nblocks = shard.blocks_.size();
        if (shard.alloc_cursor_block_ < nblocks) [[likely]]
        {
            block_type& blk = shard.blocks_[shard.alloc_cursor_block_];
            if (blk.hasFree()) [[likely]]
            {
                // Empty result means freemap/live_count desync (available bit
                // cleared inside allocateSlotFromBlockLocked) — fall through to
                // another available Block instead of forcing growth.
                if (AllocateItemResult res = allocateSlotFromBlockLocked(
                        shard, shard_id, shard.alloc_cursor_block_, blk);
                    res.ptr != nullptr) [[likely]]
                {
                    return res;
                }
            }
        }

        const std::size_t found = findAvailableBlockLocked(shard, shard.alloc_cursor_block_, nblocks);
        if (found < nblocks) [[likely]]
        {
            shard.alloc_cursor_block_ = found;
            shard.alloc_cursor_slot_ = 0;
            return allocateSlotFromBlockLocked(shard, shard_id, found, shard.blocks_[found]);
        }

        return {};
    }

    template<std::size_t Alignment, mlvlib::BasicLockable Lock>
    SPALLOCATOR_ALWAYS_INLINE AllocateItemResult
    Slab<Alignment, Lock>::allocateSlotFromBlockLocked(
        Shard& shard, std::size_t shard_id, std::size_t local_idx, block_type& blk) noexcept
    {
        const std::size_t item_index = blk.allocateSlot(shard.alloc_cursor_slot_);

        // hasFree() is live_count-based; if freemap is desynced full, allocateSlot
        // returns slots_per_block_. Fail closed instead of minting an OOB result:
        // drop this Block from the available map and nudge the cursor so a later
        // findAvailableBlockLocked (or growth) does not spin on the same shell.
        if (item_index >= slots_per_block_) [[unlikely]]
        {
            shard.block_available_map_.reset(local_idx);
            if (shard.alloc_cursor_block_ == local_idx)
            {
                shard.alloc_cursor_slot_ = 0;
                shard.alloc_cursor_block_ =
                    (local_idx + 1 < shard.blocks_.size()) ? (local_idx + 1) : 0;
            }
            return {};
        }
        shard.alloc_cursor_slot_ = static_cast<std::uint16_t>(
            (item_index + 1 < slots_per_block_) ? (item_index + 1) : 0);
        if (blk.isFull()) [[unlikely]]
        {
            shard.block_available_map_.reset(local_idx);
        }
        ++shard.live_allocs_;
        if (!slab_published_.load(std::memory_order_relaxed)) [[unlikely]]
        {
            publishSlabActive();
        }
        return AllocateItemResult{
            .ptr = blk.slotAddress(item_index),
            .block_index = encodeBlockIndex(shard_id, local_idx),
            .slot_index = static_cast<std::uint16_t>(item_index),
            .block_generation = blk.generation(),
        };
    }

    template<std::size_t Alignment, mlvlib::BasicLockable Lock>
    std::size_t Slab<Alignment, Lock>::findAvailableBlockLocked(
        const Shard& shard, std::size_t start, std::size_t nblocks) const noexcept
    {
        if (nblocks == 0)
        {
            return 0;
        }
        if (start >= nblocks)
        {
            start = 0;
        }
        std::size_t found = shard.block_available_map_.find_next_set(start);
        if (found >= nblocks && start > 0)
        {
            found = shard.block_available_map_.find_next_set(0);
            if (found >= start)
            {
                return nblocks;
            }
        }
        return found;
    }

    template<std::size_t Alignment, mlvlib::BasicLockable Lock>
    AllocateItemResult Slab<Alignment, Lock>::allocateContended(
        std::size_t& pref_ref, std::size_t start_shard)
    {
        if constexpr (kCanShard && lock_traits::supports_try_lock)
        {
            const std::size_t mask = shard_dir_.shard_mask;
            const std::size_t probes = std::min(mask, kMaxHopProbes);
            Shard* const sec = (probes > 0) ? ensureSecondaryShards() : nullptr;

            for (std::size_t step = 1; step <= probes; ++step)
            {
                const std::size_t cand_id = (start_shard + step) & mask;
                Shard& cand = (cand_id == 0) ? primary_shard_ : sec[cand_id - 1];
                if (cand.lock.try_lock())
                {
                    pref_ref = (pref_ref & ~mask) | cand_id;
                    {
                        std::scoped_lock guard(std::adopt_lock, cand.lock);
                        if (AllocateItemResult res = tryAllocateInShardLocked(cand, cand_id);
                            res.ptr != nullptr)
                        {
                            return res;
                        }
                    }
                    return allocateSlow(cand_id);
                }
            }

            // All probed shards were busy; block on start_shard to avoid hint churn
            // when all shards are saturated simultaneously.
            // Prefer getOrCreateShard over `sec[...]`: when mask/probes==0, sec is
            // nullptr, but start_shard is pref&mask so only primary is reachable;
            // getOrCreateShard keeps that invariant without a null index path.
            {
                Shard& fallback = getOrCreateShard(start_shard);
                typename lock_traits::guard_type guard(fallback.lock);
                if (AllocateItemResult res = tryAllocateInShardLocked(fallback, start_shard);
                    res.ptr != nullptr)
                {
                    return res;
                }
            }
            return allocateSlow(start_shard);
        }
        else
        {
            (void)pref_ref;
            return allocateSlow(start_shard);
        }
    }

    template<std::size_t Alignment, mlvlib::BasicLockable Lock>
    AllocateItemResult Slab<Alignment, Lock>::allocateSlow(std::size_t shard_id)
    {
        if (!tryReserveBlockBudget()) [[unlikely]]
        {
            // At max_blocks_: before failing, re-check this shard and steal a free
            // slot from any other shard so sharding never causes a premature
            // out_of_range failure.
            if constexpr (kCanShard)
            {
                const std::size_t mask = shard_dir_.shard_mask;
                const std::size_t count = mask + 1;
                for (std::size_t offset = 0; offset < count; ++offset)
                {
                    const std::size_t other_id = (shard_id + offset) & mask;
                    Shard* const other_ptr = tryGetShard(other_id);
                    if (other_ptr == nullptr ||
                        other_ptr->live_block_count_.load(std::memory_order_acquire) == 0)
                    {
                        continue;
                    }
                    typename lock_traits::guard_type guard(other_ptr->lock);
                    if (AllocateItemResult res = tryAllocateInShardLocked(*other_ptr, other_id);
                        res.ptr != nullptr)
                    {
                        return res;
                    }
                }
            }
            detail::throwMaxBlocksExceeded(max_blocks_, block_bytes_);
        }

        // Declared BEFORE shard.lock so any unused staged buffer (or rollback on
        // exception) is freed outside all locks and releases the reserved budget.
        BlockBudgetGuard budget(&total_live_blocks_);
        RawBufferPtr staged_buf(block_type::allocateRawBuffer(block_bytes_));

        Shard& shard = getOrCreateShard(shard_id);
        typename lock_traits::guard_type guard(shard.lock);

        // Re-check in case another thread freed a slot into this shard while we
        // allocated the OS buffer outside shard.lock.
        if (AllocateItemResult res = tryAllocateInShardLocked(shard, shard_id);
            res.ptr != nullptr)
        {
            return res;
        }

        const auto [local_idx, alloc_res] =
            publishBlockBufferLocked(shard, shard_id, staged_buf, true);
        (void)local_idx;
        budget.commit();
        return alloc_res;
    }

    template<std::size_t Alignment, mlvlib::BasicLockable Lock>
    inline bool Slab<Alignment, Lock>::tryReserveBlockBudget() noexcept
    {
        if constexpr (!kCanShard)
        {
            const std::size_t cur = total_live_blocks_.load(std::memory_order_relaxed);
            if (cur >= max_blocks_) [[unlikely]]
            {
                return false;
            }
            total_live_blocks_.store(cur + 1, std::memory_order_relaxed);
            return true;
        }
        else
        {
            std::size_t cur = total_live_blocks_.load(std::memory_order_relaxed);
            while (cur < max_blocks_)
            {
                if (total_live_blocks_.compare_exchange_weak(
                        cur, cur + 1,
                        std::memory_order_relaxed,
                        std::memory_order_relaxed))
                {
                    return true;
                }
            }
            return false;
        }
    }

    template<std::size_t Alignment, mlvlib::BasicLockable Lock>
    inline std::pair<std::size_t, AllocateItemResult>
    Slab<Alignment, Lock>::publishBlockBufferLocked(
        Shard& shard,
        std::size_t shard_id,
        RawBufferPtr& raw_buf,
        bool allocate_first_slot)
    {
        mlvlib::assert_lock_held(shard.lock);

        const std::size_t live = shard.live_block_count_.load(std::memory_order_relaxed);

        // Reserve metadata capacity BEFORE mutating state or releasing raw_buf
        // for strong exception safety (geometric growth avoids O(N^2) copies).
        detail::reserveGeometric(shard.address_index_, live + 1);

        std::size_t local_idx = 0;
        const bool reuse_trimmed = !shard.trimmed_blocks_.empty();
        if (reuse_trimmed)
        {
            local_idx = shard.trimmed_blocks_.back();
        }
        else
        {
            local_idx = shard.blocks_.size();
            detail::reserveGeometric(shard.blocks_, local_idx + 1);
            shard.block_available_map_.reserve(local_idx + 1);
        }

        const std::uint16_t gen = nextBlockGenerationLocked(shard);
        std::byte* const base = raw_buf.release();

        if (reuse_trimmed)
        {
            shard.trimmed_blocks_.pop_back();

            // trimmed_blocks_ must only name non-live shells. Re-attaching over a
            // live Block would bump generation and clear freemap under outstanding
            // user pointers (see sole-block relocation + trimmed_blocks_ fix).
            if (shard.blocks_[local_idx].isLive()) [[unlikely]]
            {
                raw_buf.reset(base);
                detail::throwInvalidArgument(
                    "trimmed_blocks_ reuse of live Block shell");
            }
            shard.blocks_[local_idx].attachBuffer(base, gen);
        }
        else
        {
            shard.blocks_.emplace_back(base, gen, elem_size_, static_cast<std::uint16_t>(slots_per_block_));
            shard.block_available_map_.push_clear();
        }

        block_type& blk = shard.blocks_[local_idx];
        AllocateItemResult alloc_res{};
        if (allocate_first_slot)
        {
            const std::size_t item_index = blk.allocateSlot(0);
            shard.alloc_cursor_block_ = local_idx;
            shard.alloc_cursor_slot_ = static_cast<std::uint16_t>(
                (item_index + 1 < slots_per_block_) ? (item_index + 1) : 0);
            ++shard.live_allocs_;
            if (!slab_published_.load(std::memory_order_relaxed)) [[unlikely]]
            {
                publishSlabActive();
            }
            alloc_res = AllocateItemResult{
                .ptr = blk.slotAddress(item_index),
                .block_index = encodeBlockIndex(shard_id, local_idx),
                .slot_index = static_cast<std::uint16_t>(item_index),
                .block_generation = gen,
            };
        }

        if (blk.hasFree())
        {
            shard.block_available_map_.set(local_idx);
        }
        else
        {
            shard.block_available_map_.reset(local_idx);
        }

        appendAddressEntryNoThrow(shard, base, static_cast<std::uint32_t>(local_idx));
        shard.live_block_count_.store(live + 1, std::memory_order_release);

        return {local_idx, alloc_res};
    }

    template<std::size_t Alignment, mlvlib::BasicLockable Lock>
    inline std::uint16_t Slab<Alignment, Lock>::nextBlockGenerationLocked(
        Shard& shard) noexcept
    {
        // Never mint 0: it is the routing/dead-shell sentinel (has_gen / headers).
        std::uint16_t gen = shard.next_block_generation_++;
        if (gen == 0) [[unlikely]]
        {
            gen = shard.next_block_generation_++;
        }
        return gen;
    }

    template<std::size_t Alignment, mlvlib::BasicLockable Lock>
    void Slab<Alignment, Lock>::publishSlabActive() noexcept
    {
        lifetime_.publishActive();
        slab_published_.store(true, std::memory_order_relaxed);
    }


    // ---------------------------------------------------------------------------
    // Slab — Internal helpers (deallocation, reclaim & address index)
    // ---------------------------------------------------------------------------

    template<std::size_t Alignment, mlvlib::BasicLockable Lock>
    inline void Slab<Alignment, Lock>::reclaimShardLocked(
        Shard& shard, std::size_t keep_min, std::vector<std::byte*>& to_free)
    {
        mlvlib::assert_lock_held(shard.lock);

        if (shard.blocks_.empty())
        {
            return;
        }

        std::size_t shard_live = shard.live_block_count_.load(std::memory_order_relaxed);
        std::size_t detached_in_shard = 0;

        // Scan high-to-low inside this shard so lower-indexed Blocks survive,
        // maximizing trailing trimmed shells compacted below.
        std::size_t scan = shard.blocks_.size();
        while (scan > 0)
        {
            const std::size_t idx = shard.block_available_map_.find_prev_set(scan);
            if (idx >= shard.blocks_.size())
            {
                break;
            }
            scan = idx;

            block_type& blk = shard.blocks_[idx];
            // Fail closed on live_count/freemap desync: reclaiming a Block whose
            // freemap still has occupied bits would free a buffer that live
            // user pointers may still reference (concurrent trim vs free).
            if (!blk.isLive() || !blk.isEmpty() || !blk.freemap().none())
            {
                if (blk.isLive() && blk.isEmpty() && !blk.freemap().none()) [[unlikely]]
                {
                    debug_println(
                        "reclaimShardLocked: skip desynced empty Block "
                        "(live_count==0 but freemap not none) local_idx={}",
                        idx);
                }
                continue;
            }

            bool can_reclaim = false;
            if constexpr (!kCanShard)
            {
                if (shard_live > keep_min)
                {
                    total_live_blocks_.store(shard_live - 1, std::memory_order_relaxed);
                    can_reclaim = true;
                }
            }
            else
            {
                std::size_t cur = total_live_blocks_.load(std::memory_order_relaxed);
                while (cur > keep_min)
                {
                    if (total_live_blocks_.compare_exchange_weak(
                            cur, cur - 1,
                            std::memory_order_relaxed,
                            std::memory_order_relaxed))
                    {
                        can_reclaim = true;
                        break;
                    }
                }
            }

            if (!can_reclaim)
            {
                break;
            }

            to_free.push_back(blk.detachBuffer());
            shard.block_available_map_.reset(idx);
            shard.trimmed_blocks_.push_back(static_cast<std::uint32_t>(idx));
            --shard_live;
            ++detached_in_shard;
        }

        if (detached_in_shard > 0)
        {
            shard.live_block_count_.store(shard_live, std::memory_order_release);
            std::erase_if(shard.address_index_, [&shard](const BlockAddrEntry& e) {
                return !shard.blocks_[e.block_index].isLive();
            });
        }

        // If this shard is completely idle with a single empty Block at a high
        // index (blocks_[0] trimmed), relocate its buffer to local index 0 with
        // a bumped generation so trailing shell compaction reclaims the whole tail.
        //
        // Critical: index 0 is often still listed in trimmed_blocks_ from the
        // reclaim that detached it. attachBuffer onto index 0 without removing
        // that entry lets a later publishBlockBufferLocked reuse "steal" index 0
        // again (attachBuffer on a live Block, bumping generation and clearing
        // freemap) while workers still hold pointers — observed as
        // block_generation mismatch in MultiThreadRandomizedChurnWithConcurrentTrimStorm.
        if (shard_live == 1 && shard.blocks_.size() > 1 && !shard.blocks_[0].isLive())
        {
            if (shard.address_index_.empty()) [[unlikely]]
            {
                return;
            }
            const std::size_t sole_idx = shard.address_index_[0].block_index;
            block_type& sole_blk = shard.blocks_[sole_idx];
            if (sole_blk.isLive() && sole_blk.isEmpty() && sole_blk.freemap().none())
            {
                std::byte* const buf = sole_blk.detachBuffer();
                shard.block_available_map_.reset(sole_idx);

                // Index 0 is about to become live again; it must not stay in the
                // trimmed reuse list. sole_idx becomes a trimmed shell (often
                // popped below as trailing).
                std::erase(shard.trimmed_blocks_, std::uint32_t{0});
                shard.trimmed_blocks_.push_back(static_cast<std::uint32_t>(sole_idx));

                const std::uint16_t gen = nextBlockGenerationLocked(shard);
                shard.blocks_[0].attachBuffer(buf, gen);
                shard.block_available_map_.set(0);
                shard.address_index_[0] = BlockAddrEntry{buf, 0};
                shard.address_index_sorted_ = true;
                shard.alloc_cursor_block_ = 0;
                shard.alloc_cursor_slot_ = 0;
            }
        }

        // Pop trailing trimmed shells without shifting any surviving Block index.
        std::size_t new_size = shard.blocks_.size();
        while (new_size > 0 && !shard.blocks_[new_size - 1].isLive())
        {
            --new_size;
        }
        if (new_size < shard.blocks_.size())
        {
            const std::size_t pop_count = shard.blocks_.size() - new_size;
            shard.blocks_.resize(new_size);
            for (std::size_t p = 0; p < pop_count; ++p)
            {
                shard.block_available_map_.pop_back();
            }
            if (new_size == 0)
            {
                shard.trimmed_blocks_.clear();
                shard.address_index_.clear();
                shard.address_index_sorted_ = true;
                shard.alloc_cursor_block_ = 0;
                shard.alloc_cursor_slot_ = 0;
                shard.blocks_.shrink_to_fit();
                shard.trimmed_blocks_.shrink_to_fit();
                shard.address_index_.shrink_to_fit();
                shard.block_available_map_.shrink_to_fit();
            }
            else
            {
                std::erase_if(shard.trimmed_blocks_, [new_size](std::uint32_t idx) {
                    return idx >= new_size;
                });
                if (shard.alloc_cursor_block_ >= new_size)
                {
                    shard.alloc_cursor_block_ = 0;
                    shard.alloc_cursor_slot_ = 0;
                }
                if (shard.blocks_.capacity() > 64 && new_size * 4 <= shard.blocks_.capacity())
                {
                    shard.blocks_.shrink_to_fit();
                    shard.trimmed_blocks_.shrink_to_fit();
                    shard.address_index_.shrink_to_fit();
                    shard.block_available_map_.shrink_to_fit();
                }
            }
        }
        else if (detached_in_shard > 0 && shard.alloc_cursor_block_ < shard.blocks_.size() &&
                 !shard.blocks_[shard.alloc_cursor_block_].isLive())
        {
            const std::size_t first_avail = shard.block_available_map_.find_next_set(0);
            shard.alloc_cursor_block_ = (first_avail < shard.blocks_.size()) ? first_avail : 0;
            shard.alloc_cursor_slot_ = 0;
        }
    }

    template<std::size_t Alignment, mlvlib::BasicLockable Lock>
    bool Slab<Alignment, Lock>::deallocateUnhinted(std::byte* item)
    {
        if constexpr (!kCanShard)
        {
            typename lock_traits::guard_type guard(primary_shard_.lock);
            const auto [found, pinned] = tryDeallocateUnhintedInShardLocked(primary_shard_, item);
            if (!found) [[unlikely]]
            {
                detail::throwInvalidArgument(
                    "Invalid item pointer; no corresponding block found");
            }
            return pinned;
        }
        else
        {
            const std::size_t mask = shard_dir_.shard_mask;
            const std::size_t count = mask + 1;
            const std::size_t start = detail::currentThreadShardHint() & mask;
            for (std::size_t offset = 0; offset < count; ++offset)
            {
                const std::size_t s = (start + offset) & mask;
                Shard* const shard_ptr = tryGetShard(s);
                if (shard_ptr == nullptr ||
                    shard_ptr->live_block_count_.load(std::memory_order_acquire) == 0)
                {
                    continue;
                }
                typename lock_traits::guard_type guard(shard_ptr->lock);
                const auto [found, pinned] = tryDeallocateUnhintedInShardLocked(*shard_ptr, item);
                if (found)
                {
                    return pinned;
                }
            }
            detail::throwInvalidArgument(
                "Invalid item pointer; no corresponding block found");
        }
    }

    template<std::size_t Alignment, mlvlib::BasicLockable Lock>
    inline std::pair<bool, bool>
    Slab<Alignment, Lock>::tryDeallocateUnhintedInShardLocked(
        Shard& shard, std::byte* item)
    {
        mlvlib::assert_lock_held(shard.lock);

        std::size_t resolved_block = 0;
        if (shard.blocks_.size() == 1 && shard.blocks_[0].isLive())
        {
            if (!shard.blocks_[0].containsAddress(item))
            {
                return {false, false};
            }
            resolved_block = 0;
        }
        else
        {
            const auto block_index_opt = findBlockForSlotInShardLocked(shard, item);
            if (!block_index_opt.has_value())
            {
                return {false, false};
            }
            resolved_block = *block_index_opt;
        }

        block_type& blk = shard.blocks_[resolved_block];
        std::byte* const block_start = blk.buffer();
        if (block_start == nullptr) [[unlikely]]
        {
            return {false, false};
        }

        const auto offset = item - block_start;
        if (offset < 0) [[unlikely]]
        {
            detail::throwInvalidArgument(
                "Invalid item pointer; address is before block start");
        }
        const auto byte_offset = static_cast<std::size_t>(offset);
        const std::size_t item_index = byte_offset / elem_size_;
        if (item_index >= slots_per_block_ || item != blk.slotAddress(item_index)) [[unlikely]]
        {
            detail::throwInvalidArgument(
                "Invalid item pointer; not aligned to a slot boundary");
        }

        if (!blk.testSlot(item_index)) [[unlikely]]
        {
            detail::throwInvalidArgument("Item is already free");
        }

        const bool was_full = blk.isFull();
        blk.deallocateSlot(item_index);
        if (was_full) [[unlikely]]
        {
            shard.block_available_map_.set(resolved_block);
        }

        bool pinned = false;
        if (--shard.live_allocs_ == 0 && lifetime_.isHeapOwned()) [[unlikely]]
        {
            pinned = lifetime_.tryPinIfOrphanedHeapPool();
        }

        debug_println("Item freed unhinted ({}/{}), block.freemap: {}",
                      resolved_block, item_index, printHex(blk.freemap()));
        return {true, pinned};
    }

    template<std::size_t Alignment, mlvlib::BasicLockable Lock>
    inline std::optional<std::size_t>
    Slab<Alignment, Lock>::findBlockForSlotInShardLocked(
        Shard& shard, std::byte* slot_base) noexcept
    {
        mlvlib::assert_lock_held(shard.lock);

        if (!shard.address_index_sorted_) [[unlikely]]
        {
            std::ranges::sort(shard.address_index_, std::ranges::less{}, &BlockAddrEntry::base);
            shard.address_index_sorted_ = true;
        }
        return binarySearchAddressIndex(shard, slot_base);
    }

    template<std::size_t Alignment, mlvlib::BasicLockable Lock>
    inline std::optional<std::size_t>
    Slab<Alignment, Lock>::findBlockForSlotInShardConstLocked(
        const Shard& shard, std::byte* slot_base) const noexcept
    {
        mlvlib::assert_lock_held(shard.lock);

        if (!shard.address_index_sorted_) [[unlikely]]
        {
            for (const BlockAddrEntry& entry : shard.address_index_)
            {
                std::byte* const block_start = entry.base;
                std::byte* const block_end = block_start + block_bytes_;
                if (!std::ranges::less{}(slot_base, block_start) &&
                    std::ranges::less{}(slot_base, block_end))
                {
                    return entry.block_index;
                }
            }
            return std::nullopt;
        }
        return binarySearchAddressIndex(shard, slot_base);
    }

    template<std::size_t Alignment, mlvlib::BasicLockable Lock>
    inline std::optional<std::size_t>
    Slab<Alignment, Lock>::binarySearchAddressIndex(
        const Shard& shard, std::byte* slot_base) const noexcept
    {
        const std::size_t n = shard.address_index_.size();
        if (n == 0)
        {
            return std::nullopt;
        }

        if (n == 1)
        {
            const BlockAddrEntry& entry = shard.address_index_[0];
            std::byte* const block_start = entry.base;
            std::byte* const block_end = block_start + block_bytes_;
            if (!std::ranges::less{}(slot_base, block_start) &&
                std::ranges::less{}(slot_base, block_end))
            {
                return entry.block_index;
            }
            return std::nullopt;
        }

        const auto it = std::ranges::upper_bound(
            shard.address_index_, slot_base, std::ranges::less{}, &BlockAddrEntry::base);
        if (it != shard.address_index_.begin())
        {
            const BlockAddrEntry& candidate = *std::prev(it);
            std::byte* const block_start = candidate.base;
            std::byte* const block_end = block_start + block_bytes_;
            if (!std::ranges::less{}(slot_base, block_start) &&
                std::ranges::less{}(slot_base, block_end))
            {
                return candidate.block_index;
            }
        }
        return std::nullopt;
    }

    template<std::size_t Alignment, mlvlib::BasicLockable Lock>
    inline void Slab<Alignment, Lock>::appendAddressEntryNoThrow(
        Shard& shard, std::byte* base, std::uint32_t local_idx) noexcept
    {
        if (shard.address_index_sorted_ && !shard.address_index_.empty() &&
            std::ranges::less{}(base, shard.address_index_.back().base))
        {
            shard.address_index_sorted_ = false;
        }
        shard.address_index_.push_back(BlockAddrEntry{base, local_idx});
    }

} // namespace spallocator



#endif // SPALLOCATOR_IMPL_SLAB_HPP_
