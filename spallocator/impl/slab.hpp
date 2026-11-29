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
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <format>
#include <functional>
#include <iterator>
#include <limits>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string_view>
#include <utility>
#include <vector>

#include "impl/block.hpp"
#include "impl/dyn_bitset.hpp"
#include "impl/helper.hpp"
#include "impl/islab.hpp"
#include "impl/segmented_array.hpp"
#include "impl/slab_mutex.hpp"

// Toggle for Stage B2-split sub-variant benchmarking:
//   1 = B2-split-affinity (1-lock fast path via thread-local preferred Block hint)
//   0 = B2-split-basic    (2-step slab_lock -> block.lock on every allocateItem)
#ifndef SPALLOCATOR_SPLIT_TLS_AFFINITY
#  define SPALLOCATOR_SPLIT_TLS_AFFINITY 1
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

        // Direct-mapped thread-local Block affinity cache shared across all Slab
        // instances on this thread. `slab` is compared for pointer identity only
        // and never dereferenced, so no cleanup or epoch synchronization is needed
        // on ~Slab() or thread exit; every hint is validated against blocks_.capacity()
        // and LockedBlock::block.isLive()/hasFree() under the Block's own lock.
        struct ThreadBlockHint
        {
            const void* slab{nullptr};
            std::uint32_t block_index{0};
        };

        inline constexpr std::size_t kThreadBlockHintSlots = 64;

        inline ThreadBlockHint& threadBlockHintSlot(const void* slab) noexcept
        {
            static thread_local std::array<ThreadBlockHint, kThreadBlockHintSlots> table{};
            const std::uintptr_t addr = reinterpret_cast<std::uintptr_t>(slab);
            const std::size_t slot = ((addr >> 6) ^ (addr >> 12)) & (kThreadBlockHintSlots - 1);
            return table[slot];
        }
    } // namespace detail


    // Compound key: every slot is Alignment-aligned because each Block uses
    // align_val_t{Alignment} and ElemSize is a multiple of Alignment.
    //
    // Concurrency architecture (Stage B2-split):
    //   - Pointer-stable geometric Block directory (`blocks_`): once allocated,
    //     a LockedBlock never moves until ~Slab(), allowing lock-free O(1)
    //     blocks_[idx] lookup after an acquire load of blocks_.capacity().
    //   - Strict lock hierarchy:
    //       Level 1: slab_lock        (directory growth, availability map, trim, address_index)
    //       Level 2: LockedBlock.lock (Block freemap, live_count_, buffer_, alloc_cursor_slot;
    //                                  when locking two Blocks in trim relocation, lower idx first)
    //   - Steady-state allocateItem (via TLS hint) and hinted deallocateItem touch
    //     ONLY the target Block's lock (zero slab_lock and zero Pool-global atomics).
    template<std::size_t ElemSize,
             std::size_t Alignment = 16,
             mlvlib::BasicLockable Lock = DefaultSlabLock>
    class Slab: public ISlab
    {
    public: // types
        using lock_type = Lock;
        using lock_traits = mlvlib::lock_traits<Lock>;
        using block_type = Block<ElemSize, Alignment>;

    public: // Pool / ISlab interface
        // preallocate_first_block: map one data block at construction (warm
        // start). false leaves the engine empty until the first allocateItem
        // (Pool uses this for large / high-align classes — see pool.hpp).
        explicit Slab(bool preallocate_first_block = false);
        ~Slab() override;

        AllocateItemResult allocateItem(std::size_t size) override;
        bool deallocateItem(std::byte* item,
                            std::uint32_t block_index = kInvalidBlockIndex,
                            std::uint16_t slot_index = 0,
                            std::uint16_t block_generation = 0) override;

        // Release backing buffers of fully empty Blocks back to the OS while
        // retaining at least keep_min live Blocks (clamped to >= 1). Block
        // indices remain stable; trimmed shells are reused in O(1) on growth.
        std::size_t reclaimEmptyBlocks(std::size_t keep_min = 1) override;

        std::size_t getAllocatedMemory() const override { return getBlockCount() * block_bytes; }
        std::uint64_t liveAllocationCount() const override;

        bool isThreadSafe() const noexcept override { return lock_traits::is_thread_safe; }
        std::string_view lockPolicyName() const noexcept override { return lock_traits::name; }

        void bindLifetimeHook(const SlabLifetimeHook& hook) noexcept override { lifetime_ = hook; }

    public: // Slab inspection & direct-use queries
        constexpr std::size_t getElemSize() const noexcept { return ElemSize; }
        constexpr std::size_t getAlignment() const noexcept { return Alignment; }
        constexpr std::size_t getAllocSize() const noexcept { return block_bytes; }
        std::size_t getBlockCount() const noexcept { return live_block_count_.load(std::memory_order_relaxed); }
        std::size_t getBlockCapacity() const noexcept { return blocks_.capacity(); }
        std::size_t getAvailabilityMapBytes() const noexcept;

        // `slot_base` must be an exact Slot start (not a Pool user pointer).
        // O(1) when 1 live Block; O(log m) contiguous binary search via address_index_.
        std::optional<std::size_t> findBlockForSlot(std::byte* slot_base) const;

        // --- Internal implementation ---

    private: // types
        // Per-Block wrapper adding a per-Block lock and local next-fit cursor.
        // For thread-safe locks, align to 64 B so adjacent Blocks never false-share
        // a cache line; for NullLock, keep tight alignment for ST spatial locality.
        struct alignas(lock_traits::is_thread_safe ? 64 : alignof(block_type)) LockedBlock
        {
            block_type block{};
            std::uint16_t alloc_cursor_slot{0};

            // True while block_available_map_[idx] == 0 for a live, previously-full
            // Block (guarded by lb.lock; reconciled under slab_lock -> lb.lock once
            // free slots reach kReuseThreshold).
            bool unlisted_full{false};

            MLVLIB_NO_UNIQUE_ADDRESS mutable Lock lock{};
        };

        struct BlockAddrEntry
        {
            std::byte* base{nullptr};
            std::uint32_t block_index{0};
        };

        struct RawBufferGuard
        {
            std::byte* ptr{nullptr};

            RawBufferGuard() noexcept = default;
            explicit RawBufferGuard(std::byte* p) noexcept : ptr(p) {}
            ~RawBufferGuard() noexcept;

            RawBufferGuard(const RawBufferGuard&) = delete;
            RawBufferGuard& operator=(const RawBufferGuard&) = delete;

            std::byte* release() noexcept;
        };

    private: // non-copyable / non-movable
        Slab(const Slab&) = delete;
        Slab& operator=(const Slab&) = delete;
        Slab(Slab&&) = delete;
        Slab& operator=(Slab&&) = delete;

    private: // internal helpers — allocation
        // Try to allocate one slot directly from `block_index` using ONLY lb.lock.
        SPALLOCATOR_ALWAYS_INLINE AllocateItemResult tryAllocateFromBlock(std::size_t block_index) noexcept;

        // Scan block_available_map_ under slab_lock -> lb.lock, lazily clearing
        // stale 1-bits and returning the first allocated slot (or empty result).
        AllocateItemResult tryAllocateFromAvailableMapLocked() noexcept;

        // Cold miss / growth path: picks another available Block or allocates a new
        // backing buffer outside all locks, publishes it, and allocates one slot.
        SPALLOCATOR_COLD_NOINLINE AllocateItemResult allocateSlow();

        // Cold block-availability word scan. Caller holds slab_lock.
        SPALLOCATOR_COLD_NOINLINE std::size_t
        findAvailableBlockLocked(std::size_t start, std::size_t nblocks) const noexcept;

        // Reconcile block_available_map_[block_index] with lb.block.hasFree()
        // under strict slab_lock -> lb.lock ordering.
        SPALLOCATOR_COLD_NOINLINE void syncBlockAvailability(std::size_t block_index) noexcept;

        // Attach `raw_buf` to `blocks_[idx]` under lb.lock and optionally allocate
        // slot 0 atomically. Returns {now_full, alloc_result}. Caller holds slab_lock.
        std::pair<bool, AllocateItemResult> attachAndMaybeAllocateLocked(
            std::size_t idx,
            RawBufferGuard& raw_buf,
            std::uint16_t gen,
            bool allocate_first_slot) noexcept;

        // Publish a pre-allocated buffer into a trimmed Block (O(1)) or append
        // a new Block. Caller must hold slab_lock. Returns {block_index, alloc_result}.
        std::pair<std::size_t, AllocateItemResult>
        publishBlockBuffer(RawBufferGuard& raw_buf, bool allocate_first_slot);

        // Latch this Slab's bit in PoolControlBlock::non_empty_slabs_ once on
        // the very first allocation into this Slab (never runs again in steady state).
        SPALLOCATOR_COLD_NOINLINE void publishSlabActive() noexcept;

    private: // internal helpers — deallocation & address index
        // Unhinted free path (direct unhinted Slab calls or fallback).
        // Acquires slab_lock -> lb.lock.
        SPALLOCATOR_NOINLINE bool deallocateUnhinted(std::byte* item);

        // Lookup owning Block index via address_index_, lazily sorting if needed.
        // Caller must hold slab_lock.
        std::optional<std::size_t> findBlockForSlotLocked(std::byte* slot_base) noexcept;

        // Binary search over a sorted address_index_.
        std::optional<std::size_t> binarySearchAddressIndex(std::byte* slot_base) const noexcept;

        // Append a (base, block_index) pair to address_index_ in O(1), marking
        // address_index_sorted_ false if out of ascending order. Caller must have
        // reserved capacity so append cannot throw.
        void appendAddressEntryNoThrow(std::byte* base, std::uint32_t block_index) noexcept;

    private: // compile-time constants
        static constexpr std::size_t block_bytes{block_type::block_bytes};
        static constexpr std::size_t slots_per_block{block_type::slots_per_block};
        static constexpr std::size_t max_blocks{kMaxClassBytes / block_bytes};
        // Minimum free slots before a previously-full (unlisted) Block re-enters
        // block_available_map_. Prevents (N-1)<->N edge thrashing on slab_lock
        // under random-index eviction while capping extra headroom at <= 25% (<= 32 slots).
        static constexpr std::size_t kReuseThreshold{
            !lock_traits::is_thread_safe
                ? 1
                : ((slots_per_block / 4 > 32)
                       ? 32
                       : ((slots_per_block / 4 > 0) ? (slots_per_block / 4) : 1))};
        static constexpr std::size_t kFirstSegmentShift{3}; // segment 0 holds 8 Blocks
        static constexpr std::size_t kMaxSegments{18};      // up to 2,097,144 Blocks
        using BlockDirectory = SegmentedArray<LockedBlock, kFirstSegmentShift, kMaxSegments>;
        static_assert(max_blocks >= 1,
            "kMaxClassBytes must allow at least one Block of this ElemSize");
        static_assert(max_blocks <= std::numeric_limits<std::uint32_t>::max(),
            "max_blocks must fit in uint32_t block_index routing hint");
        static_assert(max_blocks <= BlockDirectory::kMaxElements,
            "kMaxSegments too small for max_blocks");

    private: // data members (ordered for cache locality & EBO)
        // Read-mostly hot directory (written only on growth/trim; read on every
        // fast-path alloc and hinted free without taking slab_lock).
        BlockDirectory blocks_;

        // Next-fit / round-robin Block cursor (used directly on NullLock fast path
        // and as round-robin start index under slab_lock on thread-safe misses).
        std::size_t alloc_cursor_block_{0};

        // Placed between 8-byte-aligned fields so [[no_unique_address]] collapses
        // NullLock to 0 bytes in NDEBUG while keeping sizeof(NullLock) < sizeof(SpinLock).
        MLVLIB_NO_UNIQUE_ADDRESS mutable Lock slab_lock{};

        // Slab-lock-protected metadata (cold in steady state; touched only on
        // Block full<->available edges, growth, trim, stats, or unhinted free).
        DynBitset block_available_map_;
        std::atomic<std::size_t> live_block_count_{0};

        // Sorted contiguous (base, block_index) array used ONLY for hint-less frees
        // and findBlockForSlot().
        std::vector<BlockAddrEntry> address_index_;

        // LIFO stack of trimmed Block indices (buffer_ == nullptr) for O(1) refill.
        std::vector<std::uint32_t> trimmed_blocks_;

        // Non-owning hook into PoolControlBlock's sticky active-slab mask.
        // Bit is latched once on the very first allocation (`slab_published_`);
        // steady-state 0 <-> 1 transitions do zero atomics on stack Pools.
        SlabLifetimeHook lifetime_{};
        std::atomic<bool> slab_published_{false};
        std::uint16_t next_block_generation_{1};
        bool address_index_sorted_{true};
    };


    // ---------------------------------------------------------------------------
    // Slab::RawBufferGuard
    // ---------------------------------------------------------------------------

    template<std::size_t ElemSize, std::size_t Alignment, mlvlib::BasicLockable Lock>
    inline Slab<ElemSize, Alignment, Lock>::RawBufferGuard::~RawBufferGuard() noexcept
    {
        if (ptr != nullptr)
        {
            block_type::freeRawBuffer(ptr);
        }
    }

    template<std::size_t ElemSize, std::size_t Alignment, mlvlib::BasicLockable Lock>
    inline std::byte* Slab<ElemSize, Alignment, Lock>::RawBufferGuard::release() noexcept
    {
        std::byte* p = ptr;
        ptr = nullptr;
        return p;
    }


    // ---------------------------------------------------------------------------
    // Slab — Pool / ISlab interface
    // ---------------------------------------------------------------------------

    template<std::size_t ElemSize, std::size_t Alignment, mlvlib::BasicLockable Lock>
    inline Slab<ElemSize, Alignment, Lock>::Slab(bool preallocate_first_block)
    {
        debug_println(
            "Slab created with element size: {}, alignment: {}, allocation size: {}, "
            "preallocate_first_block={}",
            getElemSize(), getAlignment(), getAllocSize(), preallocate_first_block);

        if (preallocate_first_block)
        {
            RawBufferGuard staged_buf(block_type::allocateRawBuffer());
            typename lock_traits::guard_type guard(slab_lock);
            (void)publishBlockBuffer(staged_buf, false);
        }
    }

    template<std::size_t ElemSize, std::size_t Alignment, mlvlib::BasicLockable Lock>
    inline Slab<ElemSize, Alignment, Lock>::~Slab()
    {
        debug_println("Slab destroyed, freeing {} bytes of memory", getAllocatedMemory());
    }

    template<std::size_t ElemSize, std::size_t Alignment, mlvlib::BasicLockable Lock>
    inline AllocateItemResult Slab<ElemSize, Alignment, Lock>::allocateItem(std::size_t size)
    {
        // Must remain active in release builds: an oversized request would
        // otherwise be placed in a too-small slot (silent overrun).
        if (size > ElemSize) [[unlikely]]
        {
            detail::throwSizeExceedsElemSize(size, ElemSize);
        }

        if constexpr (lock_traits::is_thread_safe)
        {
#if SPALLOCATOR_SPLIT_TLS_AFFINITY
            const detail::ThreadBlockHint& hint = detail::threadBlockHintSlot(this);
            if (hint.slab == this) [[likely]]
            {
                if (AllocateItemResult res = tryAllocateFromBlock(hint.block_index);
                    res.ptr != nullptr) [[likely]]
                {
                    return res;
                }
            }
#endif
        }
        else
        {
            if (AllocateItemResult res = tryAllocateFromBlock(alloc_cursor_block_);
                res.ptr != nullptr) [[likely]]
            {
                return res;
            }
        }

        return allocateSlow();
    }

    template<std::size_t ElemSize, std::size_t Alignment, mlvlib::BasicLockable Lock>
    inline bool Slab<ElemSize, Alignment, Lock>::deallocateItem(std::byte* item,
                                                                std::uint32_t block_index,
                                                                std::uint16_t slot_index,
                                                                std::uint16_t block_generation)
    {
        if (!item) [[unlikely]]
        {
            return false;
        }

        const bool has_index = (block_index != kInvalidBlockIndex);
        const bool has_gen = (block_generation != 0);

        if (has_index && has_gen) [[likely]]
        {
            // O(1) indexed fast path: zero slab_lock, zero address-index lookup,
            // zero integer division.
            const std::size_t cap = blocks_.capacity(
                lock_traits::is_thread_safe ? std::memory_order_acquire
                                            : std::memory_order_relaxed);
            if (block_index >= cap) [[unlikely]]
            {
                detail::throwInvalidArgument(
                    "Invalid item pointer; block_index out of range");
            }

            LockedBlock& lb = blocks_[block_index];
            bool should_relist = false;
            bool pinned = false;
            {
                typename lock_traits::guard_type blk_guard(lb.lock);

                if (!lb.block.isLive() || lb.block.generation() != block_generation) [[unlikely]]
                {
                    debug_println(
                        "Invalid item pointer; Block not live or generation mismatch: "
                        "block_index={}, live={}, blk_gen={}, hint_gen={}",
                        block_index, lb.block.isLive(), lb.block.generation(), block_generation);
                    detail::throwInvalidArgument(
                        "Invalid item pointer; block generation mismatch");
                }

                if (slot_index >= slots_per_block || item != lb.block.slotAddress(slot_index)) [[unlikely]]
                {
                    debug_println(
                        "Invalid item pointer; slot_index address mismatch: "
                        "slot_index={}, blk_addr={}, blk_slot_addr={}",
                        slot_index, static_cast<void*>(item),
                        static_cast<void*>(lb.block.slotAddress(slot_index)));
                    detail::throwInvalidArgument(
                        "Invalid item pointer; slot_index address mismatch");
                }

                if (!lb.block.testSlot(slot_index)) [[unlikely]]
                {
                    debug_println(
                        "Invalid item pointer; slot already free: "
                        "block_index={}, slot_index={}",
                        block_index, slot_index);
                    detail::throwInvalidArgument("Item is already free");
                }

                lb.block.deallocateSlot(slot_index);
                should_relist =
                    lb.unlisted_full &&
                    (slots_per_block - lb.block.liveCount()) >= kReuseThreshold;

                // Pin heap-owned Pool BEFORE unlocking lb.lock if either:
                //   - should_relist: we still need slab_lock in syncBlockAvailability(), OR
                //   - isEmpty(): this Block hit 0 and handle_refs may already be 0
                //     (orphaned heap Pool ready to probe retirement).
                // On stack Pools (*heap_owned == false) or mid-Block frees, zero
                // extra work runs here.
                if (should_relist) [[unlikely]]
                {
                    // Claim relist under lb.lock so concurrent frees on the same
                    // Block don't also queue up on syncBlockAvailability().
                    lb.unlisted_full = false;
                    if (lifetime_.isHeapOwned()) [[unlikely]]
                    {
                        lifetime_.pinHandleRef();
                        pinned = true;
                    }
                }
                else if (lb.block.isEmpty() && lifetime_.isHeapOwned()) [[unlikely]]
                {
                    pinned = lifetime_.tryPinIfOrphanedHeapPool();
                }

                debug_println("Item freed via hint ({}/{}), block.freemap: {}",
                              block_index, slot_index, printHex(lb.block.freemap()));
            }

            if (should_relist) [[unlikely]]
            {
                syncBlockAvailability(block_index);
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

    template<std::size_t ElemSize, std::size_t Alignment, mlvlib::BasicLockable Lock>
    inline std::size_t Slab<ElemSize, Alignment, Lock>::reclaimEmptyBlocks(std::size_t keep_min)
    {
        if (keep_min < 1)
        {
            keep_min = 1;
        }

        // Declared BEFORE lock so backing buffers are deleted OUTSIDE all locks.
        std::vector<std::byte*> to_free;
        {
            typename lock_traits::guard_type guard(slab_lock);

            std::size_t live_count = live_block_count_.load(std::memory_order_relaxed);
            std::size_t cap = blocks_.capacityRelaxed();

            // Scan high-to-low so lower-indexed empty Blocks are kept first,
            // maximizing trailing empty Block shells that can be popped below
            // without shifting any surviving live Block's durable index.
            std::size_t scan = cap;
            while (live_count > keep_min && scan > 0)
            {
                const std::size_t idx = block_available_map_.find_prev_set(scan);
                if (idx >= cap)
                {
                    break;
                }
                scan = idx;

                LockedBlock& lb = blocks_[idx];
                typename lock_traits::guard_type blk_guard(lb.lock);
                if (!lb.block.isLive() || !lb.block.isEmpty())
                {
                    continue;
                }

                // Reserve/push metadata before mutating Block state so bad_alloc
                // leaves the Slab consistent without leaking or double-freeing.
                to_free.push_back(lb.block.buffer());
                try
                {
                    trimmed_blocks_.push_back(static_cast<std::uint32_t>(idx));
                }
                catch (...)
                {
                    to_free.pop_back();
                    throw;
                }

                (void)lb.block.detachBuffer();
                lb.alloc_cursor_slot = 0;
                lb.unlisted_full = false;
                block_available_map_.reset(idx);
                --live_count;

                if (alloc_cursor_block_ == idx)
                {
                    alloc_cursor_block_ = 0;
                }
            }
            live_block_count_.store(live_count, std::memory_order_relaxed);

            // Batch-remove all detached entries from address_index_ in one
            // linear pass BEFORE shrinking blocks_.capacity(). All writes to
            // block.buffer_ hold slab_lock, so reading isLive() here is safe.
            if (!to_free.empty())
            {
                std::erase_if(address_index_, [this](const BlockAddrEntry& e) {
                    return !blocks_[e.block_index].block.isLive();
                });
                if (address_index_.size() <= 1)
                {
                    address_index_sorted_ = true;
                }
            }

            // Compact trailing trimmed Block shells (logical capacity shrinks;
            // backing segment arrays stay pointer-stable until ~Slab()).
            const std::size_t old_capacity = cap;
            while (cap > 0 && !blocks_[cap - 1].block.isLive())
            {
                --cap;
                block_available_map_.pop_back();
            }

            // If the Slab is completely idle (exactly one live Block, and it is
            // empty) but sits above trimmed shells, relocate its empty backing
            // buffer into index 0 under both Block locks (strict 0 < last order).
            if (live_count == 1 && cap > 1)
            {
                LockedBlock& lb0 = blocks_[0];
                LockedBlock& lb_last = blocks_[cap - 1];
                typename lock_traits::guard_type guard0(lb0.lock);
                typename lock_traits::guard_type guard_last(lb_last.lock);
                if (!lb0.block.isLive() && lb_last.block.isLive() && lb_last.block.isEmpty())
                {
                    const std::uint16_t gen = next_block_generation_;
                    std::uint16_t next_gen = static_cast<std::uint16_t>(gen + 1);
                    if (next_gen == 0)
                    {
                        next_gen = 1; // 0 reserved for "no hint"
                    }

                    std::byte* const buf = lb_last.block.detachBuffer();
                    lb_last.alloc_cursor_slot = 0;
                    lb_last.unlisted_full = false;
                    block_available_map_.reset(cap - 1);
                    lb0.block.attachBuffer(buf, gen);
                    lb0.alloc_cursor_slot = 0;
                    lb0.unlisted_full = false;
                    address_index_[0].block_index = 0;
                    block_available_map_.set(0);
                    next_block_generation_ = next_gen;

                    while (cap > 1)
                    {
                        --cap;
                        block_available_map_.pop_back();
                    }
                    trimmed_blocks_.clear();
                    alloc_cursor_block_ = 0;
                }
            }

            if (cap < old_capacity)
            {
                blocks_.setCapacity(cap, std::memory_order_release);
                if (!trimmed_blocks_.empty())
                {
                    std::erase_if(trimmed_blocks_, [cap](std::uint32_t idx) {
                        return idx >= cap;
                    });
                }
                if (alloc_cursor_block_ >= cap)
                {
                    alloc_cursor_block_ = 0;
                }
            }

            // Release excess metadata vector capacity after large one-time spikes.
            constexpr std::size_t kMinShrinkCapacity = 64;
            if (trimmed_blocks_.capacity() > kMinShrinkCapacity &&
                trimmed_blocks_.capacity() >= 4 * std::max<std::size_t>(cap, 1))
            {
                try
                {
                    trimmed_blocks_.shrink_to_fit();
                    address_index_.shrink_to_fit();
                    block_available_map_.shrink_to_fit();
                }
                catch (...)
                {
                    // Best-effort only: Slab state is already consistent.
                }
            }

            debug_println(
                "reclaimEmptyBlocks<{},{}>: detached {}, remaining live blocks={} (capacity={})",
                ElemSize, Alignment, to_free.size(), live_count, cap);
        }

        for (std::byte* doomed : to_free)
        {
            block_type::freeRawBuffer(doomed);
        }
        return to_free.size();
    }

    template<std::size_t ElemSize, std::size_t Alignment, mlvlib::BasicLockable Lock>
    inline std::uint64_t Slab<ElemSize, Alignment, Lock>::liveAllocationCount() const
    {
        typename lock_traits::guard_type guard(slab_lock);
        const std::size_t cap = blocks_.capacityRelaxed();
        std::uint64_t total = 0;
        for (std::size_t i = 0; i < cap; ++i)
        {
            const LockedBlock& lb = blocks_[i];
            typename lock_traits::guard_type blk_guard(lb.lock);
            total += lb.block.liveCount();
        }
        return total;
    }


    // ---------------------------------------------------------------------------
    // Slab — Inspection & direct-use queries
    // ---------------------------------------------------------------------------

    template<std::size_t ElemSize, std::size_t Alignment, mlvlib::BasicLockable Lock>
    inline std::size_t Slab<ElemSize, Alignment, Lock>::getAvailabilityMapBytes() const noexcept
    {
        typename lock_traits::guard_type guard(slab_lock);
        return block_available_map_.bytes();
    }

    template<std::size_t ElemSize, std::size_t Alignment, mlvlib::BasicLockable Lock>
    inline std::optional<std::size_t>
    Slab<ElemSize, Alignment, Lock>::findBlockForSlot(std::byte* slot_base) const
    {
        typename lock_traits::guard_type guard(slab_lock);
        if (address_index_sorted_)
        {
            return binarySearchAddressIndex(slot_base);
        }

        for (const BlockAddrEntry& entry : address_index_)
        {
            if (!std::ranges::less{}(slot_base, entry.base) &&
                std::ranges::less{}(slot_base, entry.base + block_bytes))
            {
                return entry.block_index;
            }
        }
        return std::nullopt;
    }


    // ---------------------------------------------------------------------------
    // Slab — Internal helpers (allocation)
    // ---------------------------------------------------------------------------

    template<std::size_t ElemSize, std::size_t Alignment, mlvlib::BasicLockable Lock>
    inline AllocateItemResult
    Slab<ElemSize, Alignment, Lock>::tryAllocateFromBlock(std::size_t block_index) noexcept
    {
        const std::size_t cap = blocks_.capacity(
            lock_traits::is_thread_safe ? std::memory_order_acquire : std::memory_order_relaxed);
        if (block_index >= cap) [[unlikely]]
        {
            return {};
        }

        LockedBlock& lb = blocks_[block_index];
        typename lock_traits::guard_type blk_guard(lb.lock);

        const std::size_t item_index = lb.block.allocateSlot(lb.alloc_cursor_slot);
        if (item_index >= slots_per_block) [[unlikely]]
        {
            return {};
        }

        lb.alloc_cursor_slot = static_cast<std::uint16_t>(
            (item_index + 1 < slots_per_block) ? (item_index + 1) : 0);

        if (!slab_published_.load(std::memory_order_relaxed)) [[unlikely]]
        {
            publishSlabActive();
        }

        debug_println("Item allocated ({}/{}), block.freemap<{},{}>: {}",
                      block_index, item_index, ElemSize, Alignment,
                      printHex(lb.block.freemap()));

        return AllocateItemResult{
            .ptr = lb.block.slotAddress(item_index),
            .block_index = static_cast<std::uint32_t>(block_index),
            .slot_index = static_cast<std::uint16_t>(item_index),
            .block_generation = lb.block.generation(),
        };
    }

    template<std::size_t ElemSize, std::size_t Alignment, mlvlib::BasicLockable Lock>
    inline AllocateItemResult
    Slab<ElemSize, Alignment, Lock>::tryAllocateFromAvailableMapLocked() noexcept
    {
        mlvlib::assert_lock_held(slab_lock);

        const std::size_t nblocks = block_available_map_.size();
        while (nblocks > 0)
        {
            const std::size_t start =
                (alloc_cursor_block_ < nblocks) ? alloc_cursor_block_ : 0;
            const std::size_t found = findAvailableBlockLocked(start, nblocks);
            if (found >= nblocks)
            {
                break;
            }

            LockedBlock& lb = blocks_[found];
            typename lock_traits::guard_type blk_guard(lb.lock);
            const std::size_t item_index = lb.block.allocateSlot(lb.alloc_cursor_slot);
            if (item_index < slots_per_block)
            {
                lb.alloc_cursor_slot = static_cast<std::uint16_t>(
                    (item_index + 1 < slots_per_block) ? (item_index + 1) : 0);
                if (!slab_published_.load(std::memory_order_relaxed)) [[unlikely]]
                {
                    publishSlabActive();
                }
                const bool now_full = lb.block.isFull();
                if (now_full)
                {
                    block_available_map_.reset(found);
                    lb.unlisted_full = true;
                }
                if constexpr (lock_traits::is_thread_safe)
                {
                    // Round-robin across available Blocks so concurrent threads
                    // settle on distinct preferred Blocks.
                    alloc_cursor_block_ = (found + 1 < nblocks) ? (found + 1) : 0;
#if SPALLOCATOR_SPLIT_TLS_AFFINITY
                    if (!now_full)
                    {
                        detail::ThreadBlockHint& hint = detail::threadBlockHintSlot(this);
                        hint.slab = this;
                        hint.block_index = static_cast<std::uint32_t>(found);
                    }
#endif
                }
                else
                {
                    alloc_cursor_block_ = found;
                }
                return AllocateItemResult{
                    .ptr = lb.block.slotAddress(item_index),
                    .block_index = static_cast<std::uint32_t>(found),
                    .slot_index = static_cast<std::uint16_t>(item_index),
                    .block_generation = lb.block.generation(),
                };
            }

            // Stale availability bit; lazily clear and mark unlisted_full so
            // frees re-list once free slots reach kReuseThreshold.
            block_available_map_.reset(found);
            lb.unlisted_full = lb.block.isLive();
        }

        return {};
    }

    template<std::size_t ElemSize, std::size_t Alignment, mlvlib::BasicLockable Lock>
    inline AllocateItemResult Slab<ElemSize, Alignment, Lock>::allocateSlow()
    {
        // Phase 1: scan block_available_map_ under slab_lock -> lb.lock.
        {
            typename lock_traits::guard_type guard(slab_lock);
            if (AllocateItemResult res = tryAllocateFromAvailableMapLocked();
                res.ptr != nullptr)
            {
                return res;
            }

            // Before growing (or failing at max_blocks), if at max_blocks check
            // unlisted Blocks so hysteresis never causes a false bad_alloc.
            if (live_block_count_.load(std::memory_order_relaxed) >= max_blocks) [[unlikely]]
            {
                const std::size_t nblocks = block_available_map_.size();
                for (std::size_t idx = 0; idx < nblocks; ++idx)
                {
                    LockedBlock& lb = blocks_[idx];
                    typename lock_traits::guard_type blk_guard(lb.lock);
                    const std::size_t item_index = lb.block.allocateSlot(lb.alloc_cursor_slot);
                    if (item_index < slots_per_block)
                    {
                        lb.alloc_cursor_slot = static_cast<std::uint16_t>(
                            (item_index + 1 < slots_per_block) ? (item_index + 1) : 0);
                        if (!slab_published_.load(std::memory_order_relaxed)) [[unlikely]]
                        {
                            publishSlabActive();
                        }
                        return AllocateItemResult{
                            .ptr = lb.block.slotAddress(item_index),
                            .block_index = static_cast<std::uint32_t>(idx),
                            .slot_index = static_cast<std::uint16_t>(item_index),
                            .block_generation = lb.block.generation(),
                        };
                    }
                }
                detail::throwMaxBlocksExceeded(max_blocks, block_bytes);
            }
        }

        // Phase 2: grow by one Block. Declared BEFORE lock so any redundant staged
        // buffer is freed AFTER slab_lock is released (both normal and exception).
        RawBufferGuard staged_buf;
        for (;;)
        {
            if (staged_buf.ptr == nullptr)
            {
                staged_buf.ptr = block_type::allocateRawBuffer();
            }

            typename lock_traits::guard_type guard(slab_lock);

            // Re-check for a Block that became available while we allocated outside
            // slab_lock; if found, consume it and let staged_buf free outside slab_lock.
            if (AllocateItemResult res = tryAllocateFromAvailableMapLocked();
                res.ptr != nullptr)
            {
                return res;
            }

            if (live_block_count_.load(std::memory_order_relaxed) >= max_blocks)
            {
                detail::throwMaxBlocksExceeded(max_blocks, block_bytes);
            }

            const auto [published_index, result] = publishBlockBuffer(staged_buf, true);
            if constexpr (lock_traits::is_thread_safe)
            {
                const std::size_t new_n = block_available_map_.size();
                alloc_cursor_block_ =
                    (published_index + 1 < new_n) ? (published_index + 1) : 0;
#if SPALLOCATOR_SPLIT_TLS_AFFINITY
                detail::ThreadBlockHint& hint = detail::threadBlockHintSlot(this);
                hint.slab = this;
                hint.block_index = static_cast<std::uint32_t>(published_index);
#endif
            }
            else
            {
                alloc_cursor_block_ = published_index;
            }
            debug_println("New block<{},{}> published at index {}, live blocks: {}",
                          ElemSize, Alignment, published_index,
                          live_block_count_.load(std::memory_order_relaxed));
            return result;
        }
    }

    template<std::size_t ElemSize, std::size_t Alignment, mlvlib::BasicLockable Lock>
    inline std::size_t
    Slab<ElemSize, Alignment, Lock>::findAvailableBlockLocked(std::size_t start,
                                                              std::size_t nblocks) const noexcept
    {
        mlvlib::assert_lock_held(slab_lock);

        std::size_t block_index = block_available_map_.find_next_set(start);
        if (block_index >= nblocks && start > 0)
        {
            block_index = block_available_map_.find_next_set(0);
        }
        return block_index;
    }

    template<std::size_t ElemSize, std::size_t Alignment, mlvlib::BasicLockable Lock>
    inline void Slab<ElemSize, Alignment, Lock>::syncBlockAvailability(std::size_t block_index) noexcept
    {
        typename lock_traits::guard_type guard(slab_lock);
        if (block_index < block_available_map_.size())
        {
            LockedBlock& lb = blocks_[block_index];
            typename lock_traits::guard_type blk_guard(lb.lock);
            if (lb.block.hasFree())
            {
                block_available_map_.set(block_index);
                lb.unlisted_full = false;
            }
            else
            {
                block_available_map_.reset(block_index);
                lb.unlisted_full = lb.block.isLive();
            }
        }
    }

    template<std::size_t ElemSize, std::size_t Alignment, mlvlib::BasicLockable Lock>
    inline std::pair<bool, AllocateItemResult>
    Slab<ElemSize, Alignment, Lock>::attachAndMaybeAllocateLocked(
        std::size_t idx,
        RawBufferGuard& raw_buf,
        std::uint16_t gen,
        bool allocate_first_slot) noexcept
    {
        mlvlib::assert_lock_held(slab_lock);

        LockedBlock& lb = blocks_[idx];
        typename lock_traits::guard_type blk_guard(lb.lock);
        lb.block.attachBuffer(raw_buf.release(), gen);
        lb.alloc_cursor_slot = 0;
        lb.unlisted_full = false;

        if (!allocate_first_slot)
        {
            return {false, AllocateItemResult{}};
        }

        const std::size_t item_index = lb.block.allocateSlot(0);
        lb.alloc_cursor_slot = static_cast<std::uint16_t>(item_index + 1);
        if (!slab_published_.load(std::memory_order_relaxed)) [[unlikely]]
        {
            publishSlabActive();
        }
        const bool now_full = lb.block.isFull();
        lb.unlisted_full = now_full;
        return {
            now_full,
            AllocateItemResult{
                .ptr = lb.block.slotAddress(item_index),
                .block_index = static_cast<std::uint32_t>(idx),
                .slot_index = static_cast<std::uint16_t>(item_index),
                .block_generation = gen,
            },
        };
    }

    template<std::size_t ElemSize, std::size_t Alignment, mlvlib::BasicLockable Lock>
    inline std::pair<std::size_t, AllocateItemResult>
    Slab<ElemSize, Alignment, Lock>::publishBlockBuffer(RawBufferGuard& raw_buf,
                                                        bool allocate_first_slot)
    {
        mlvlib::assert_lock_held(slab_lock);

        const std::uint16_t gen = next_block_generation_;
        std::uint16_t next_gen = static_cast<std::uint16_t>(gen + 1);
        if (next_gen == 0)
        {
            next_gen = 1; // 0 reserved for "no hint"
        }

        // Grow address_index_ geometrically before mutating any Slab container
        // so append below is non-throwing (strong exception safety).
        if (address_index_.size() == address_index_.capacity())
        {
            const std::size_t grown =
                address_index_.empty() ? 1 : address_index_.capacity() * 2;
            address_index_.reserve(grown);
        }

        // O(1) reuse of a previously trimmed Block shell when available.
        if (!trimmed_blocks_.empty())
        {
            const std::size_t idx = trimmed_blocks_.back();
            trimmed_blocks_.pop_back();
            appendAddressEntryNoThrow(raw_buf.ptr, static_cast<std::uint32_t>(idx));

            const auto [now_full, result] =
                attachAndMaybeAllocateLocked(idx, raw_buf, gen, allocate_first_slot);
            if (!now_full)
            {
                block_available_map_.set(idx);
            }
            next_block_generation_ = next_gen;
            live_block_count_.store(
                live_block_count_.load(std::memory_order_relaxed) + 1,
                std::memory_order_relaxed);
            return {idx, result};
        }

        // Append a new Block with strong exception safety: allocate backing
        // segment and reserve bitset capacity before mutating any state.
        const std::size_t idx = blocks_.capacityRelaxed();
        blocks_.ensureElementStorage(idx);
        block_available_map_.reserve(idx + 1);

        // Non-throwing final commit.
        appendAddressEntryNoThrow(raw_buf.ptr, static_cast<std::uint32_t>(idx));
        const auto [now_full, result] =
            attachAndMaybeAllocateLocked(idx, raw_buf, gen, allocate_first_slot);
        block_available_map_.push_set();
        if (now_full)
        {
            block_available_map_.reset(idx);
        }
        next_block_generation_ = next_gen;
        live_block_count_.store(
            live_block_count_.load(std::memory_order_relaxed) + 1,
            std::memory_order_relaxed);
        blocks_.setCapacity(idx + 1, std::memory_order_release);
        return {idx, result};
    }

    template<std::size_t ElemSize, std::size_t Alignment, mlvlib::BasicLockable Lock>
    inline void Slab<ElemSize, Alignment, Lock>::publishSlabActive() noexcept
    {
        lifetime_.publishActive();
        slab_published_.store(true, std::memory_order_relaxed);
    }


    // ---------------------------------------------------------------------------
    // Slab — Internal helpers (deallocation & address index)
    // ---------------------------------------------------------------------------

    template<std::size_t ElemSize, std::size_t Alignment, mlvlib::BasicLockable Lock>
    inline bool Slab<ElemSize, Alignment, Lock>::deallocateUnhinted(std::byte* item)
    {
        bool pinned = false;
        {
            typename lock_traits::guard_type guard(slab_lock);

            std::size_t resolved_block = 0;
            if (block_available_map_.size() == 1 && blocks_[0].block.isLive())
            {
                if (!blocks_[0].block.containsAddress(item)) [[unlikely]]
                {
                    debug_println(
                        "Invalid item pointer; not within sole block: item={}",
                        static_cast<void*>(item));
                    detail::throwInvalidArgument(
                        "Invalid item pointer; no corresponding block found");
                }
                resolved_block = 0;
            }
            else
            {
                const auto block_index_opt = findBlockForSlotLocked(item);
                if (!block_index_opt.has_value()) [[unlikely]]
                {
                    debug_println(
                        "Invalid item pointer; no corresponding block found: item={}",
                        static_cast<void*>(item));
                    detail::throwInvalidArgument(
                        "Invalid item pointer; no corresponding block found");
                }
                resolved_block = *block_index_opt;
            }

            LockedBlock& lb = blocks_[resolved_block];
            typename lock_traits::guard_type blk_guard(lb.lock);
            std::byte* const block_start = lb.block.buffer();
            if (block_start == nullptr) [[unlikely]]
            {
                detail::throwInvalidArgument(
                    "Invalid item pointer; no corresponding block found");
            }

            const auto offset = item - block_start;
            if (offset < 0) [[unlikely]]
            {
                detail::throwInvalidArgument(
                    "Invalid item pointer; address is before block start");
            }
            const std::size_t byte_offset = static_cast<std::size_t>(offset);
            const std::size_t item_index = byte_offset / ElemSize;
            if (item_index >= slots_per_block || item != lb.block.slotAddress(item_index)) [[unlikely]]
            {
                detail::throwInvalidArgument(
                    "Invalid item pointer; not aligned to a slot boundary");
            }

            if (!lb.block.testSlot(item_index)) [[unlikely]]
            {
                detail::throwInvalidArgument("Item is already free");
            }

            lb.block.deallocateSlot(item_index);
            if (lb.unlisted_full &&
                (slots_per_block - lb.block.liveCount()) >= kReuseThreshold)
            {
                block_available_map_.set(resolved_block);
                lb.unlisted_full = false;
            }
            if (lb.block.isEmpty() && lifetime_.isHeapOwned()) [[unlikely]]
            {
                pinned = lifetime_.tryPinIfOrphanedHeapPool();
            }
            debug_println("Item freed ({}/{}), block.freemap: {}",
                          resolved_block, item_index, printHex(lb.block.freemap()));
        }

        return pinned;
    }

    template<std::size_t ElemSize, std::size_t Alignment, mlvlib::BasicLockable Lock>
    inline std::optional<std::size_t>
    Slab<ElemSize, Alignment, Lock>::findBlockForSlotLocked(std::byte* slot_base) noexcept
    {
        mlvlib::assert_lock_held(slab_lock);

        if (!address_index_sorted_) [[unlikely]]
        {
            std::ranges::sort(address_index_, std::ranges::less{}, &BlockAddrEntry::base);
            address_index_sorted_ = true;
        }
        return binarySearchAddressIndex(slot_base);
    }

    template<std::size_t ElemSize, std::size_t Alignment, mlvlib::BasicLockable Lock>
    inline std::optional<std::size_t>
    Slab<ElemSize, Alignment, Lock>::binarySearchAddressIndex(std::byte* slot_base) const noexcept
    {
        const std::size_t n = address_index_.size();
        if (n == 0)
        {
            return std::nullopt;
        }

        // Single-live-Block fast path: O(1) without binary search.
        if (n == 1)
        {
            const BlockAddrEntry& entry = address_index_[0];
            std::byte* const block_start = entry.base;
            std::byte* const block_end = block_start + block_bytes;
            if (!std::ranges::less{}(slot_base, block_start) &&
                std::ranges::less{}(slot_base, block_end))
            {
                return entry.block_index;
            }
            debug_println(
                "Slot base {} is not within sole block range {} - {}; treating as unknown pointer",
                static_cast<void*>(slot_base),
                static_cast<void*>(block_start),
                static_cast<void*>(block_end));
            return std::nullopt;
        }

        // Contiguous binary search for upper_bound(slot_base): find the first
        // entry with base > slot_base (under strict pointer total order), then
        // inspect its predecessor.
        const auto it = std::ranges::upper_bound(
            address_index_, slot_base, std::ranges::less{}, &BlockAddrEntry::base);
        if (it != address_index_.begin())
        {
            const BlockAddrEntry& candidate = *std::prev(it);
            std::byte* const block_start = candidate.base;
            std::byte* const block_end = block_start + block_bytes;

            // Predecessor start is only a candidate. Invalid pointers (or
            // addresses in gaps between Blocks) can upper_bound into this path
            // without falling inside [block_start, block_end).
            if (!std::ranges::less{}(slot_base, block_start) &&
                std::ranges::less{}(slot_base, block_end))
            {
                return candidate.block_index;
            }

            debug_println(
                "Slot base {} is not within candidate block range {} - {}; treating as unknown pointer",
                static_cast<void*>(slot_base),
                static_cast<void*>(block_start),
                static_cast<void*>(block_end));
        }
        return std::nullopt;
    }

    template<std::size_t ElemSize, std::size_t Alignment, mlvlib::BasicLockable Lock>
    inline void Slab<ElemSize, Alignment, Lock>::appendAddressEntryNoThrow(
        std::byte* base, std::uint32_t block_index) noexcept
    {
        if (address_index_sorted_ && !address_index_.empty() &&
            std::ranges::less{}(base, address_index_.back().base))
        {
            address_index_sorted_ = false;
        }
        address_index_.push_back(BlockAddrEntry{base, block_index});
    }

} // namespace spallocator

#endif // SPALLOCATOR_IMPL_SLAB_HPP_
