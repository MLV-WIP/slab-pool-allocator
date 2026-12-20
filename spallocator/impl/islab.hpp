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

#ifndef SPALLOCATOR_IMPL_ISLAB_HPP_
#define SPALLOCATOR_IMPL_ISLAB_HPP_

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <string_view>

#include "impl/helper.hpp"


namespace spallocator
{

    inline constexpr std::uint32_t kInvalidBlockIndex =
        std::numeric_limits<std::uint32_t>::max();


    // Optional PoolControlBlock hook bound once during Pool construction.
    // Each slab owns a unique bit in non_empty_mask, latched once on its first
    // allocation (zero per-op Pool-global atomics in steady state). When a
    // heap-owned Pool's Block or SlabProxy drains to 0 live items while
    // handle_refs == 0, the slab pins handle_refs before unlocking so
    // Pool::try_deallocate can safely probe retirement via release_handle_ref().
    struct SlabLifetimeHook
    {
        std::atomic<std::uint64_t>* non_empty_mask{nullptr};
        std::atomic<std::uint64_t>* handle_refs{nullptr};
        const bool* heap_owned{nullptr};
        std::uint64_t bit{0};

        void publishActive() const noexcept;
        [[nodiscard]] bool isHeapOwned() const noexcept { return heap_owned != nullptr && *heap_owned; }
        void pinHandleRef() const noexcept;

        // Called while holding the slab/block lock after a live count hits 0 on a
        // heap-owned Pool. Fences seq_cst against handle_refs and pins handle_refs
        // iff the Pool is currently orphaned (handle_refs == 0).
        [[nodiscard]] SPALLOCATOR_COLD_NOINLINE inline bool tryPinIfOrphanedHeapPool() const noexcept;
    };


    // Result of allocateItem. For Slab, (block_index, slot_index,
    // block_generation) identify the owning Block and Slot so Pool can stash
    // O(1) routing hints in the front header. SlabProxy leaves block_index
    // as kInvalidBlockIndex and block_generation as 0.
    // block_generation == 0 is a sentinel ("no hint"), never a live Block gen;
    // Slab mints gens via nextBlockGenerationLocked which skips 0.
    struct AllocateItemResult
    {
        std::byte* ptr = nullptr;
        std::uint32_t block_index = kInvalidBlockIndex;
        std::uint16_t slot_index = 0;
        std::uint16_t block_generation = 0;

        // True iff both index and gen are present (gen 0 => no hint).
        [[nodiscard]] constexpr bool hasRoutingHint() const noexcept;

        // Convenience for call sites that only need the slot / allocation base.
        operator std::byte*() const noexcept { return ptr; }
    };


    class ISlab
    {
    public: // core allocation & reclamation
        virtual ~ISlab() = default;

        // `alignment` is the caller's request alignment. Size-class Slab ignores
        // it (Block buffers already match template Alignment). SlabProxy uses
        // max(cache_line, alignment) for operator new[]/delete[] pairing; 0 means
        // "use cache-line size only" (direct Proxy callers / tests without a
        // request align).
        virtual AllocateItemResult allocateItem(std::size_t size,
                                                std::size_t alignment = 0) = 0;

        // Optional (block_index, slot_index, block_generation) hints: when
        // provided (Pool free with header_size >= 16 or compact-8), Slab indexes
        // directly into its Block directory in O(1) and verifies generation +
        // exact slot address. When omitted (kInvalidBlockIndex / gen 0), Slab
        // falls back to O(log m) address-range lookup.
        // `alignment` recovers the Proxy new[] align on free (Pool passes
        // header_size); size-class Slab ignores it.
        // Returns true iff this free pinned handle_refs on a heap-owned Pool
        // (caller must call release_handle_ref() after finishing all Pool accesses).
        virtual bool deallocateItem(std::byte* item,
                                    std::uint32_t block_index = kInvalidBlockIndex,
                                    std::uint16_t slot_index = 0,
                                    std::uint16_t block_generation = 0,
                                    std::size_t alignment = 0) = 0;

        // Release fully empty Blocks back to the OS. Default: no-op
        // (SlabProxy). Returns the number of Blocks deleted.
        virtual std::size_t reclaimEmptyBlocks(std::size_t keep_min = 1);

        // Arena::reset retain-capacity: abandon live items, keep warm size-class
        // Blocks/freemaps (bump Block generations). Default: no-op.
        // SlabProxy abandons outstanding new[] (same leak as destroy-without-free)
        // and zeroes its live count so the engine stays reusable.
        virtual void resetRetainCapacity();

    public: // observability & lifetime integration
        [[nodiscard]] virtual std::size_t getAllocatedMemory() const { return 0; }
        [[nodiscard]] virtual std::uint64_t liveAllocationCount() const = 0;

        // Read-only concurrency contract metadata for this backend.
        [[nodiscard]] virtual bool isThreadSafe() const noexcept = 0;
        [[nodiscard]] virtual std::string_view lockPolicyName() const noexcept = 0;

        virtual void bindLifetimeHook(const SlabLifetimeHook& hook) noexcept = 0;

        // --- Internal implementation ---

    protected: // construction
        ISlab() = default;

    private: // non-copyable / non-movable
        ISlab(const ISlab&) = delete;
        ISlab& operator=(const ISlab&) = delete;
        ISlab(ISlab&&) = delete;
        ISlab& operator=(ISlab&&) = delete;
    };


    // ---------------------------------------------------------------------------
    // SlabLifetimeHook
    // ---------------------------------------------------------------------------

    inline void SlabLifetimeHook::publishActive() const noexcept
    {
        if (non_empty_mask != nullptr)
        {
            non_empty_mask->fetch_or(bit, std::memory_order_release);
        }
    }

    inline void SlabLifetimeHook::pinHandleRef() const noexcept
    {
        handle_refs->fetch_add(1, std::memory_order_relaxed);
    }

    bool SlabLifetimeHook::tryPinIfOrphanedHeapPool() const noexcept
    {
        // Use a seq_cst load instead of atomic_thread_fence: GCC (-Werror=tsan)
        // rejects free-standing thread fences under -fsanitize=thread, and a
        // seq_cst load on handle_refs is the intended synchronization point.
        if (handle_refs->load(std::memory_order_seq_cst) == 0) [[unlikely]]
        {
            handle_refs->fetch_add(1, std::memory_order_relaxed);
            return true;
        }
        return false;
    }


    // ---------------------------------------------------------------------------
    // AllocateItemResult
    // ---------------------------------------------------------------------------

    constexpr bool AllocateItemResult::hasRoutingHint() const noexcept
    {
        return block_index != kInvalidBlockIndex && block_generation != 0;
    }


    // ---------------------------------------------------------------------------
    // ISlab
    // ---------------------------------------------------------------------------

    inline std::size_t ISlab::reclaimEmptyBlocks(std::size_t /*keep_min*/)
    {
        return 0;
    }

    inline void ISlab::resetRetainCapacity()
    {
    }

} // namespace spallocator

#endif // SPALLOCATOR_IMPL_ISLAB_HPP_
