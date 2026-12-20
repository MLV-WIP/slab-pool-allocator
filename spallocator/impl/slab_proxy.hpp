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

#ifndef SPALLOCATOR_IMPL_SLAB_PROXY_HPP_
#define SPALLOCATOR_IMPL_SLAB_PROXY_HPP_

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <format>
#include <new>
#include <stdexcept>
#include <string_view>

#include "impl/helper.hpp"
#include "impl/islab.hpp"
#include "impl/slab_mutex.hpp"


namespace spallocator
{

    // Oversize / beyond-alignment-class-max path. One multi-align Proxy:
    // operator new[]/delete[] use max(cache_line, requested_alignment) so a
    // request ≤64 on typical Linux x86_64 stays 64-aligned while request 128
    // gets 128. Cache-line size is
    // mlvlib::hardware_destructive_interference_size (64 on typical Linux
    // x86_64; 128 on Apple Silicon).
    inline constexpr std::size_t kProxyNativeAlignment =
        mlvlib::hardware_destructive_interference_size;

    constexpr std::size_t proxyAlignmentFor(std::size_t requested_alignment) noexcept
    {
        return (std::max)(kProxyNativeAlignment, requested_alignment);
    }


    // SlabProxy does not manage its own memory; it delegates to aligned
    // operator new[]/delete[] for large allocations beyond the size-class
    // ladders. Lock guards only the per-proxy live counter and sticky-active /
    // orphaned-drain lifetime hooks (never held across new[]/delete[]).
    template<mlvlib::BasicLockable Lock = DefaultSlabLock>
    class SlabProxy: public ISlab
    {
    public: // types
        using lock_type = Lock;
        using lock_traits = mlvlib::lock_traits<Lock>;

    public: // Pool / ISlab interface
        SlabProxy() = default;
        ~SlabProxy() override = default;

        AllocateItemResult allocateItem(std::size_t size,
                                        std::size_t alignment = 0) override;
        bool deallocateItem(std::byte* item,
                            std::uint32_t block_index = kInvalidBlockIndex,
                            std::uint16_t slot_index = 0,
                            std::uint16_t block_generation = 0,
                            std::size_t alignment = 0) override;

        // No chunk reuse: abandon outstanding new[] (same as destroy-without-free)
        // and zero the live counter so DomainEngine can reuse this Proxy.
        void resetRetainCapacity() override;

        std::uint64_t liveAllocationCount() const override;

        bool isThreadSafe() const noexcept override { return lock_traits::is_thread_safe; }
        std::string_view lockPolicyName() const noexcept override { return lock_traits::name; }

        void bindLifetimeHook(const SlabLifetimeHook& hook) noexcept override { lifetime_ = hook; }

        // --- Internal implementation ---

    private: // non-copyable / non-movable
        SlabProxy(const SlabProxy&) = delete;
        SlabProxy& operator=(const SlabProxy&) = delete;
        SlabProxy(SlabProxy&&) = delete;
        SlabProxy& operator=(SlabProxy&&) = delete;

    private: // data members (ordered for EBO on empty Lock)
        std::uint64_t live_allocs_{0};
        // Placed between 8-byte-aligned fields so [[no_unique_address]] collapses
        // empty Lock types (NullLock in release) to 0 bytes.
        MLVLIB_NO_UNIQUE_ADDRESS mutable Lock live_lock_{};
        SlabLifetimeHook lifetime_{};
        bool slab_published_{false};
    };


    // ---------------------------------------------------------------------------
    // SlabProxy — Pool / ISlab interface
    // ---------------------------------------------------------------------------

    template<mlvlib::BasicLockable Lock>
    inline AllocateItemResult SlabProxy<Lock>::allocateItem(std::size_t elem_size,
                                                            std::size_t alignment)
    {
        // Active in all build types (not runtime_assert): mis-sized large
        // allocations must fail loudly rather than allocate or be rejected
        // only under DEBUG_BUILD. Lower bound guards misuse; real overflow
        // footprints exceed the alignment-class ladder max (see kLadder*).
        if (elem_size <= 1_KB)
        {
            throw std::invalid_argument(
                std::format("SlabProxy should only be used for large allocations, got {}", elem_size));
        }
        if (elem_size > kMaxAllocationBytes)
        {
            throw std::out_of_range(
                std::format("Requested size {} exceeds maximum allowed size for SlabProxy", elem_size));
        }

        const std::size_t proxy_align = proxyAlignmentFor(alignment);
        auto* item = new (std::align_val_t{proxy_align}) std::byte[elem_size];
        {
            typename lock_traits::guard_type guard(live_lock_);
            ++live_allocs_;
            if (!slab_published_) [[unlikely]]
            {
                slab_published_ = true;
                lifetime_.publishActive();
            }
        }
        debug_println("Allocated {} bytes via SlabProxy (align={}), ptr={}",
                      elem_size, proxy_align, static_cast<void*>(item));
        return AllocateItemResult{
            .ptr = item,
            .block_index = kInvalidBlockIndex,
            .slot_index = 0,
            .block_generation = 0,
        };
    }


    template<mlvlib::BasicLockable Lock>
    inline bool SlabProxy<Lock>::deallocateItem(std::byte* item,
                                                std::uint32_t /*block_index*/,
                                                std::uint16_t /*slot_index*/,
                                                std::uint16_t /*block_generation*/,
                                                std::size_t alignment)
    {
        if (!item) [[unlikely]]
        {
            return false;
        }
        debug_println("Deallocated item via SlabProxy, ptr={}", static_cast<void*>(item));

        const std::size_t proxy_align = proxyAlignmentFor(alignment);
        ::operator delete[](item, std::align_val_t{proxy_align});

        typename lock_traits::guard_type guard(live_lock_);
        if (live_allocs_ == 0)
        {
            return false;
        }
        --live_allocs_;
        if (live_allocs_ == 0 && lifetime_.isHeapOwned()) [[unlikely]]
        {
            return lifetime_.tryPinIfOrphanedHeapPool();
        }
        return false;
    }


    template<mlvlib::BasicLockable Lock>
    inline void SlabProxy<Lock>::resetRetainCapacity()
    {
        typename lock_traits::guard_type guard(live_lock_);
        // Outstanding Proxy pointers are abandoned (Arena dispose/reset contract).
        // Size-class Slabs retain mapped Blocks; Proxy has no warm chunk list.
        live_allocs_ = 0;
    }

    template<mlvlib::BasicLockable Lock>
    inline std::uint64_t SlabProxy<Lock>::liveAllocationCount() const
    {
        typename lock_traits::guard_type guard(live_lock_);
        return live_allocs_;
    }

} // namespace spallocator

#endif // SPALLOCATOR_IMPL_SLAB_PROXY_HPP_
