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

#ifndef SPALLOCATOR_IMPL_DOMAIN_ENGINE_HPP_
#define SPALLOCATOR_IMPL_DOMAIN_ENGINE_HPP_

#include <array>
#include <atomic>
#include <bit>
#include <cstdint>
#include <limits>
#include <memory>
#include <numeric>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>

#include "alloc_header.hpp"
#include "islab.hpp"
#include "slab.hpp"
#include "slab_mutex.hpp"
#include "slab_proxy.hpp"

namespace spallocator
{

    // ---------------------------------------------------------------------------
    // Public alignment, ladder, configuration, and stats types
    // ---------------------------------------------------------------------------

    // Alignment contract for Pool::allocate and Arena::allocate:
    // - Powers of two in [kMinAlignment, kMaxAlignment]
    // - Request aligns 4/8 map to native alignment class 16 (slot over-align is fine)
    // - Alignment classes 16 / 32 / 64 / 128 use Slab<Alignment, Lock> (runtime
    //   elem_size; one concrete type / vtable per Alignment×Lock ladder)
    // - Beyond that alignment class's max footprint -> SlabProxy on Pool
    //   (align_val_t{max(cache_line, request)}; cache_line =
    //   mlvlib::hardware_destructive_interference_size). Arena throws
    //   std::out_of_range above maxSizeClassUserBytes(alignment).
    // - Returned memory is exclusively owned until matching deallocate;
    //   do not free non-pool pointers or mutate the hidden header
    inline constexpr std::size_t kMinAlignment = 4;
    inline constexpr std::size_t kSlabNativeAlignment = 16;
    inline constexpr std::size_t kMaxAlignment = 128;

    // Default request alignment for Pool::allocate and Arena::allocate —
    // matches ::operator new (C++17 __STDCPP_DEFAULT_NEW_ALIGNMENT__).
    inline constexpr std::size_t kDefaultAlignment = __STDCPP_DEFAULT_NEW_ALIGNMENT__;
    static_assert(kDefaultAlignment >= kMinAlignment &&
                      kDefaultAlignment <= kMaxAlignment,
                  "kDefaultAlignment must be within Pool alignment range");
    static_assert((kDefaultAlignment & (kDefaultAlignment - 1)) == 0,
                  "kDefaultAlignment must be a power of two");

    inline constexpr std::size_t kSlabIndexNpos = std::numeric_limits<std::size_t>::max();

    inline constexpr std::size_t kLadder16[] = {
        16, 32, 48, 64, 96, 128, 192, 256, 384, 512, 768, 1024, 1536, 2048, 3072, 4096};
    inline constexpr std::size_t kLadder32[] = {
        32, 64, 96, 128, 192, 256, 384, 512, 768, 1024, 1536, 2048, 3072, 4096, 6144, 8192};
    inline constexpr std::size_t kLadder64[] = {
        64, 128, 192, 256, 384, 512, 768, 1024, 1536, 2048, 3072, 4096, 6144, 8192, 12288, 16384};
    // Class-128 ladder is 15 rungs (8×kLadder16[0..14]; no 32768) so the
    // non_empty_slabs_ mask fits 16+16+16+15+1 = 64 bits with large_slab at bit 63.
    inline constexpr std::size_t kLadder128[] = {
        128, 256, 384, 512, 768, 1024, 1536, 2048, 3072, 4096, 6144, 8192, 12288, 16384, 24576};

    inline constexpr std::size_t kLadder16Count =
        sizeof(kLadder16) / sizeof(kLadder16[0]);
    inline constexpr std::size_t kLadder32Count =
        sizeof(kLadder32) / sizeof(kLadder32[0]);
    inline constexpr std::size_t kLadder64Count =
        sizeof(kLadder64) / sizeof(kLadder64[0]);
    inline constexpr std::size_t kLadder128Count =
        sizeof(kLadder128) / sizeof(kLadder128[0]);
    static_assert(kLadder16Count <= 16,
                  "Compact 8-byte header encodes slabs16 class_index in 4 bits");

    // Domain cold-start: which size-class engines map a first data block when
    // the engine is constructed. Engines for every alignment class are always
    // constructed (immutable for the engine lifetime -> lock-free resolve).
    // Override via -D / ./configure.
#ifndef SPALLOCATOR_PREALLOCATE_MAX_ELEM_SIZE
#  define SPALLOCATOR_PREALLOCATE_MAX_ELEM_SIZE 256u
#endif
#ifndef SPALLOCATOR_PREALLOCATE_MAX_ALIGNMENT
#  define SPALLOCATOR_PREALLOCATE_MAX_ALIGNMENT 16u
#endif
    inline constexpr std::size_t kPreallocateMaxElemSize =
        SPALLOCATOR_PREALLOCATE_MAX_ELEM_SIZE;
    inline constexpr std::size_t kPreallocateMaxAlignment =
        SPALLOCATOR_PREALLOCATE_MAX_ALIGNMENT;
    static_assert(
        kPreallocateMaxAlignment == 16 || kPreallocateMaxAlignment == 32 ||
            kPreallocateMaxAlignment == 64,
        "kPreallocateMaxAlignment must be 16, 32, or 64");

    // Hot-path success/fail tallies (alloc_ok / free_ok / *_fail) and exact
    // mid-flight live_hwm. Off by default — each bump is a locked atomic RMW on
    // every op. Enable with -DSPALLOCATOR_POOL_COUNTERS=1 or
    // ./configure --enable-pool-counters. When off, live_hwm tracks the peak
    // live_allocations observed at stats() calls (matching retained_hwm).
#ifndef SPALLOCATOR_POOL_COUNTERS
#  define SPALLOCATOR_POOL_COUNTERS 0
#endif
    inline constexpr bool kPoolCountersEnabled = (SPALLOCATOR_POOL_COUNTERS != 0);

    // Best-effort ops snapshot. Counters use relaxed atomics; fields may
    // not form a single transactional freeze under concurrency.
    struct PoolStats
    {
        std::uint64_t live_allocations{0};     // outstanding successful allocs
        std::uint64_t retained_mapped_bytes{0};  // mapped Block bytes held (not live "in use")
        std::uint64_t alloc_ok{0};             // 0 unless kPoolCountersEnabled
        std::uint64_t alloc_fail{0};           // size/align/cap/slab throws
        std::uint64_t free_ok{0};              // successful non-null frees
        std::uint64_t free_fail{0};            // try_deallocate returned false
        std::uint64_t live_hwm{0};             // peak live_allocations (exact if kPoolCountersEnabled, else stats()-observed)
        std::uint64_t retained_hwm{0};         // peak retained_mapped_bytes observed
    };

    // Public size-class selection & preallocation helpers (defined below).
    constexpr bool shouldPreallocateFirstBlock(std::size_t elem_size,
                                               std::size_t alignment) noexcept;
    constexpr std::size_t nativeAlignmentClass(std::size_t alignment) noexcept;
    constexpr std::size_t alignmentClassMaxElem(std::size_t alignment_class) noexcept;
    constexpr std::size_t selectClassIndex(std::size_t alloc_size,
                                           std::size_t alignment_class) noexcept;


    // ---------------------------------------------------------------------------
    // Public size-class selection & preallocation helpers
    // ---------------------------------------------------------------------------

    constexpr bool shouldPreallocateFirstBlock(std::size_t elem_size,
                                               std::size_t alignment) noexcept
    {
        return elem_size <= kPreallocateMaxElemSize &&
               alignment <= kPreallocateMaxAlignment;
    }

    constexpr std::size_t nativeAlignmentClass(std::size_t alignment) noexcept
    {
        if (alignment <= kSlabNativeAlignment)
        {
            return kSlabNativeAlignment;
        }
        return alignment;
    }

    constexpr std::size_t alignmentClassMaxElem(std::size_t alignment_class) noexcept
    {
        // Keep in sync with kLadder* tails (last rung = max size-class ElemSize).
        if (alignment_class <= kSlabNativeAlignment)
        {
            return kLadder16[kLadder16Count - 1];
        }
        if (alignment_class == 32)
        {
            return kLadder32[kLadder32Count - 1];
        }
        if (alignment_class == 64)
        {
            return kLadder64[kLadder64Count - 1];
        }
        return kLadder128[kLadder128Count - 1];
    }

    // Max user bytes that still fit a size-class Slot (footprint ≤ ladder max).
    // Arena (`DomainEngine<false>`) rejects allocations above this for the
    // given alignment; Pool may spill to SlabProxy instead.
    constexpr std::size_t maxSizeClassUserBytes(
        std::size_t alignment = kDefaultAlignment) noexcept
    {
        const std::size_t header_size = 8 < alignment ? alignment : 8;
        const std::size_t alignment_class = nativeAlignmentClass(alignment);
        return alignmentClassMaxElem(alignment_class) - header_size;
    }

    constexpr bool isValidAlignment(std::size_t alignment) noexcept
    {
        // Valid alignments are powers of two in [kMinAlignment (4), kMaxAlignment (128)]:
        // {4, 8, 16, 32, 64, 128}. Dividing by 4 gives {1, 2, 4, 8, 16, 32}, tested
        // with a bitmask to avoid SWAR popcount / 64-bit imul on targets without POPCNT.
        constexpr std::uint64_t kValidShiftMask =
            (std::uint64_t{1} << 1) | (std::uint64_t{1} << 2) | (std::uint64_t{1} << 4) |
            (std::uint64_t{1} << 8) | (std::uint64_t{1} << 16) | (std::uint64_t{1} << 32);
        return (alignment & 3u) == 0 && alignment <= kMaxAlignment &&
               ((kValidShiftMask >> (alignment >> 2)) & 1u) != 0;
    }

    // Typed factories and STL/PMR adapters may see alignof(T) of 1 or 2
    // (char, short, empty types). Raise those to the Pool/Arena floor.
    // Raw allocate still requires a power of two in [kMinAlignment, kMaxAlignment].
    constexpr std::size_t clampTypedAlignment(std::size_t alignment) noexcept
    {
        return alignment < kMinAlignment ? kMinAlignment : alignment;
    }

    static_assert([]() constexpr {
        for (std::size_t a = 0; a <= 256; ++a)
        {
            const bool expected =
                (a >= kMinAlignment && a <= kMaxAlignment && (a & (a - 1)) == 0);
            if (isValidAlignment(a) != expected)
            {
                return false;
            }
        }
        return true;
    }(), "isValidAlignment must match power-of-two alignments in [4, 128]");

    namespace detail
    {
        // Shared 256-byte O(1) lookup table mapping u = (alloc_size - 1) >> shift
        // (for shift in {4, 5, 6, 7}, corresponding to alignment classes 16, 32, 64, 128)
        // directly to the ladder index. For classes 16/32/64 the full 16-rung geometry
        // applies (indices 0..15). Class 128 uses the same LUT but caps at rung 14
        // via max_size = 24576 before the lookup.
        inline constexpr std::array<std::uint8_t, 256> kClassIndexLut = []() constexpr {
            std::array<std::uint8_t, 256> lut{};
            for (std::size_t u = 0; u < 256; ++u)
            {
                const std::size_t s = (u + 1u) * 16u;
                std::uint8_t idx = 15u;
                for (std::size_t i = 0; i < kLadder16Count; ++i)
                {
                    if (s <= kLadder16[i])
                    {
                        idx = static_cast<std::uint8_t>(i);
                        break;
                    }
                }
                lut[u] = idx;
            }
            return lut;
        }();
    } // namespace detail

    constexpr std::size_t selectClassIndex(std::size_t alloc_size,
                                           std::size_t alignment_class) noexcept
    {
        // Ladders 16/32/64 share the same 16-rung geometric progression scaled by
        // base = alignment_class (shift in {4, 5, 6}), up to 256 * base.
        // Class 128 uses shift 7 with a 15-rung max (24576 = 8×kLadder16[14]).
        unsigned shift = 7u;
        if (alignment_class <= kSlabNativeAlignment)
        {
            shift = 4u;
        }
        else if (alignment_class == 32)
        {
            shift = 5u;
        }
        else if (alignment_class == 64)
        {
            shift = 6u;
        }
        const std::size_t max_size =
            (alignment_class == 128)
                ? kLadder128[kLadder128Count - 1]
                : (std::size_t{256} << shift);
        if (alloc_size > max_size) [[unlikely]]
        {
            return kSlabIndexNpos;
        }
        const std::size_t u = (alloc_size > 0 ? alloc_size - 1u : 0u) >> shift;
        return detail::kClassIndexLut[u];
    }

    static_assert(kLadder16Count == 16 && kLadder32Count == 16 && kLadder64Count == 16,
                  "Alignment classes 16/32/64 must have 16 rungs for header class_index encoding");
    static_assert(kLadder128Count == 15,
                  "Class-128 ladder has 15 rungs so non_empty_slabs_ fits in uint64");

    static_assert([]() constexpr {
        auto linear = [](const std::size_t* ladder, std::size_t count, std::size_t s) {
            for (std::size_t i = 0; i < count; ++i)
            {
                if (s <= ladder[i])
                {
                    return i;
                }
            }
            return kSlabIndexNpos;
        };
        for (std::size_t i = 0; i < kLadder16Count; ++i)
        {
            if (kLadder32[i] != 2 * kLadder16[i] || kLadder64[i] != 4 * kLadder16[i])
            {
                return false;
            }
            for (std::size_t d = 0; d <= 2; ++d)
            {
                const std::size_t s32 = kLadder32[i] + d - 1;
                const std::size_t s64 = kLadder64[i] + d - 1;
                if (selectClassIndex(s32, 32) != linear(kLadder32, kLadder32Count, s32) ||
                    selectClassIndex(s64, 64) != linear(kLadder64, kLadder64Count, s64))
                {
                    return false;
                }
            }
        }
        for (std::size_t i = 0; i < kLadder128Count; ++i)
        {
            if (kLadder128[i] != 8 * kLadder16[i])
            {
                return false;
            }
            for (std::size_t d = 0; d <= 2; ++d)
            {
                const std::size_t s128 = kLadder128[i] + d - 1;
                if (selectClassIndex(s128, 128) != linear(kLadder128, kLadder128Count, s128))
                {
                    return false;
                }
            }
        }
        // Just over class-128 max must spill to Proxy (npos).
        if (selectClassIndex(kLadder128[kLadder128Count - 1] + 1, 128) != kSlabIndexNpos)
        {
            return false;
        }
        for (std::size_t s = 0; s <= kLadder16[kLadder16Count - 1] + 2; ++s)
        {
            if (selectClassIndex(s, 16) != linear(kLadder16, kLadder16Count, s))
            {
                return false;
            }
        }
        for (std::size_t s = 0; s <= 256; ++s)
        {
            if (selectClassIndex(s, 32) != linear(kLadder32, kLadder32Count, s) ||
                selectClassIndex(s, 64) != linear(kLadder64, kLadder64Count, s) ||
                selectClassIndex(s, 128) != linear(kLadder128, kLadder128Count, s))
            {
                return false;
            }
        }
        return true;
    }(), "Branchless selectClassIndex must match kLadder16/32/64/128 for all sizes");

    // One Slab type per Alignment×Lock (runtime elem_size; shared vtable per ladder).
    template<std::size_t Alignment,
             mlvlib::BasicLockable Lock = DefaultSlabLock>
    inline std::unique_ptr<ISlab> makePoolSlab(std::size_t elem_size)
    {
        const bool pre = shouldPreallocateFirstBlock(elem_size, Alignment);
        return std::make_unique<Slab<Alignment, Lock>>(elem_size, pre);
    }

    namespace detail
    {
        template<std::size_t Alignment,
                 mlvlib::BasicLockable Lock,
                 const auto& Ladder,
                 std::size_t N,
                 std::size_t... Is>
        inline void initSlabLadderImpl(std::array<std::unique_ptr<ISlab>, N>& slabs,
                                       std::index_sequence<Is...> /*seq*/)
        {
            ((slabs[Is] = makePoolSlab<Alignment, Lock>(Ladder[Is])), ...);
        }

        template<std::size_t Alignment,
                 mlvlib::BasicLockable Lock,
                 const auto& Ladder,
                 std::size_t N>
        inline void initSlabLadder(std::array<std::unique_ptr<ISlab>, N>& slabs)
        {
            initSlabLadderImpl<Alignment, Lock, Ladder>(
                slabs, std::make_index_sequence<N>{});
        }
    } // namespace detail



namespace impl
{

    // Shared Domain substrate: ladders, routing, headers glue, ISlab registries.
    // Pool and Arena are thin façades over this engine (Option A).
    // EnableSlabProxy: Pool=true (overflow); Arena=false (ladder-only).
    template<bool EnableSlabProxy = true>
    class DomainEngine
    {
    public: // construction & destruction
        DomainEngine();

        // Single-binary lock-policy selection (e.g. DomainEngine(std::in_place_type<std::mutex>)).
        // Leaves DomainEngine parameterized only by EnableSlabProxy while
        // instantiating every Slab with Lock.
        template<mlvlib::BasicLockable Lock>
        explicit DomainEngine(
            std::in_place_type_t<Lock> tag,
            std::atomic<std::uint64_t>* handle_refs = nullptr,
            const bool* heap_owned = nullptr);

        ~DomainEngine() = default;

        // Arena::reset: abandon live items; keep warm size-class Blocks.
        void reset_retain_capacity();

        [[nodiscard]] static constexpr bool slab_proxy_enabled() noexcept
        {
            return EnableSlabProxy;
        }

    public: // allocation & reclamation
        std::byte* allocate(std::size_t size,
                            std::size_t alignment = kDefaultAlignment);

        // Throws std::invalid_argument (or from the slab layer) on bad pointers.
        void deallocate(std::byte* item);

        // Non-throwing free for noexcept clients. Returns false if the pointer
        // is not a live allocation of this domain.
        bool try_deallocate(std::byte* item) noexcept;

        // Release fully empty size-class slab buffers back to the OS.
        // Default growth is monotonic (free reuses slots but does not shrink);
        // call trim() at quiet points when peak RSS should be returned.
        // keep_min is per size class (clamped to >= 1). Returns slabs deleted.
        std::size_t trim(std::size_t keep_min = 1);

    public: // observability & concurrency metadata
        // Best-effort counters + high-water marks; see PoolStats.
        PoolStats stats();

        // Outstanding user allocations (successful allocate minus successful free).
        [[nodiscard]] std::uint64_t live_allocation_count() const noexcept;

        // Sum of size-class slab buffer bytes currently retained (not SlabProxy).
        std::size_t getAllocatedMemory();

        // Concurrency contract of this domain's size-class Slabs.
        [[nodiscard]] bool isThreadSafe() const noexcept;

        [[nodiscard]] std::string_view lockPolicyName() const noexcept;

        [[nodiscard]] std::uint64_t non_empty_slabs() const noexcept
        {
            return non_empty_slabs_.load(std::memory_order_acquire);
        }

        // Non-null free path shared by deallocate() / try_deallocate(). Throws
        // slab-layer std::invalid_argument on fail-closed rejects so deallocate()
        // can surface the specific reason (generation mismatch, already free, …).
        // true => caller (Pool) must release_handle_ref on its control block.
        bool deallocate_live(std::byte* item);

    private: // non-copyable / non-movable
        DomainEngine(const DomainEngine&) = delete;
        DomainEngine& operator=(const DomainEngine&) = delete;
        DomainEngine(DomainEngine&&) = delete;
        DomainEngine& operator=(DomainEngine&&) = delete;

    private: // slab install and lookup
        template<mlvlib::BasicLockable Lock>
        void init_slabs();

        [[nodiscard]] ISlab* resolve_slab(std::size_t alloc_size,
                                          std::size_t alignment_class) const noexcept;
        [[nodiscard]] ISlab* resolve_slab_by_index(std::size_t class_index,
                                                   std::size_t alignment_class) const noexcept;
        [[nodiscard]] const ISlab* slab_by_bit(std::size_t bit) const noexcept;

        SlabLifetimeHook make_slab_hook(std::uint64_t bit) noexcept;

        void note_alloc_ok() noexcept;
        void note_alloc_fail() noexcept;
        void note_free_ok() noexcept;
        void undo_free_ok() noexcept;
        void note_free_fail() noexcept;
        void observe_live_hwm(std::uint64_t live) noexcept;
        void observe_retained_hwm(std::uint64_t retained_bytes) noexcept;

    private: // data members
        // Live-allocation tracking lives in each Slab / SlabProxy under its own lock.
        // This sticky 64-bit mask is latched once per slab on its first allocation,
        // so steady-state allocate/free takes no domain-global atomic and no 0<->1 fence.
        std::atomic<std::uint64_t> non_empty_slabs_{0};
        std::atomic<std::uint64_t>* handle_refs_{nullptr};
        const bool* heap_owned_{nullptr};

        // Eager, immutable registries: every ladder rung is installed in
        // the DomainEngine constructor and never replaced. Resolve is lock-free;
        // per-shard locks still protect freemaps / data-block growth.
        // Whether a class maps a first data block at birth is controlled by
        // kPreallocateMaxElemSize / kPreallocateMaxAlignment.
        // Each ladder is Slab<Alignment, Lock> (runtime elem_size per rung).
        // large_slab is installed only when EnableSlabProxy is true.
        std::array<std::unique_ptr<ISlab>, kLadder16Count> slabs16{};
        std::array<std::unique_ptr<ISlab>, kLadder32Count> slabs32{};
        std::array<std::unique_ptr<ISlab>, kLadder64Count> slabs64{};
        std::array<std::unique_ptr<ISlab>, kLadder128Count> slabs128{};
        std::unique_ptr<ISlab> large_slab;

#if SPALLOCATOR_POOL_COUNTERS
        std::atomic<std::uint64_t> alloc_ok_{0};
        std::atomic<std::uint64_t> alloc_fail_{0};
        std::atomic<std::uint64_t> free_ok_{0};
        std::atomic<std::uint64_t> free_fail_{0};
        std::atomic<std::uint64_t> reset_abandoned_{0};
#endif
        std::atomic<std::uint64_t> live_hwm_{0};
        std::atomic<std::uint64_t> retained_hwm_{0};
    };

    using PoolDomainEngine = DomainEngine<true>;
    using ArenaDomainEngine = DomainEngine<false>;


    // ---------------------------------------------------------------------------
    // DomainEngine — Construction & destruction
    // ---------------------------------------------------------------------------

    template<bool EnableSlabProxy>
    inline DomainEngine<EnableSlabProxy>::DomainEngine()
        : DomainEngine(std::in_place_type<DefaultSlabLock>)
    {
    }

    template<bool EnableSlabProxy>
    template<mlvlib::BasicLockable Lock>
    inline DomainEngine<EnableSlabProxy>::DomainEngine(
        std::in_place_type_t<Lock> /*tag*/,
        std::atomic<std::uint64_t>* handle_refs,
        const bool* heap_owned)
        : handle_refs_(handle_refs)
        , heap_owned_(heap_owned)
    {
        init_slabs<Lock>();
    }

    template<bool EnableSlabProxy>
    inline void DomainEngine<EnableSlabProxy>::reset_retain_capacity()
    {
#if SPALLOCATOR_POOL_COUNTERS
        const std::uint64_t live_before = live_allocation_count();
#endif
        auto reset_ladder = [](auto& ladder) {
            for (auto& slab : ladder)
            {
                if (slab)
                {
                    slab->resetRetainCapacity();
                }
            }
        };
        reset_ladder(slabs16);
        reset_ladder(slabs32);
        reset_ladder(slabs64);
        reset_ladder(slabs128);
        if (large_slab)
        {
            large_slab->resetRetainCapacity();
        }
        // Sticky non_empty_slabs_ bits stay latched (ever-used). Live counts are
        // zeroed inside each slab so live_allocation_count() reads 0.
        // Peak HWMs intentionally survive across Arena::reset phases.
        // Abandoned live allocations still sit in alloc_ok_ - free_ok_; record
        // them so later live_hwm peaks count only the new phase.
#if SPALLOCATOR_POOL_COUNTERS
        reset_abandoned_.fetch_add(live_before, std::memory_order_relaxed);
#endif
    }

    template<bool EnableSlabProxy>
    inline SlabLifetimeHook DomainEngine<EnableSlabProxy>::make_slab_hook(std::uint64_t bit) noexcept
    {
        return SlabLifetimeHook{
            .non_empty_mask = &non_empty_slabs_,
            .handle_refs = handle_refs_,
            .heap_owned = heap_owned_,
            .bit = bit,
        };
    }

    // ---------------------------------------------------------------------------
    // DomainEngine — Allocation & reclamation
    // ---------------------------------------------------------------------------

    template<bool EnableSlabProxy>
    inline std::byte* DomainEngine<EnableSlabProxy>::allocate(std::size_t item_size,
                                     std::size_t alignment /* = kDefaultAlignment */)
    {
        if (item_size > kMaxAllocationBytes) [[unlikely]]
        {
            note_alloc_fail();
            throw std::out_of_range("Allocation size exceeds maximum limit for domain allocator");
        }

        // Range and power-of-two checks throw in all builds (including release).
        // Non-power-of-two values in [4, 128] (e.g. 12) would break header/alignment-class math.
        if (!isValidAlignment(alignment)) [[unlikely]]
        {
            note_alloc_fail();
            throw std::invalid_argument("Unsupported alignment requested");
        }

        // header_size = max(8, alignment). For align 4/8 this stays 8
        // (alignment class 16); for 16/32/64/128 it equals the request align.
        const std::size_t header_size = 8 < alignment ? alignment : 8;
        const std::size_t alloc_size = item_size + header_size;
        const std::size_t alignment_class = nativeAlignmentClass(alignment);
        const std::size_t class_index = selectClassIndex(alloc_size, alignment_class);

        if constexpr (!EnableSlabProxy)
        {
            if (class_index == kSlabIndexNpos) [[unlikely]]
            {
                note_alloc_fail();
                throw std::out_of_range(
                    "Allocation exceeds Arena size-class ladder maximum for this "
                    "alignment (Arena has no SlabProxy; use Pool for oversized "
                    "allocations)");
            }
        }

        ISlab* const slab = resolve_slab_by_index(class_index, alignment_class);
        if constexpr (!EnableSlabProxy)
        {
            if (slab == nullptr) [[unlikely]]
            {
                note_alloc_fail();
                throw std::out_of_range(
                    "Allocation exceeds size-class ladder (no SlabProxy backend)");
            }
        }

        debug_println("Allocated {} bytes, alignment_class={}, slab={}",
                      alloc_size, alignment_class,
                      (slab == large_slab.get()) ? "large_slab" : "size_class");

        AllocateItemResult item;
        try
        {
            // Pass request alignment so SlabProxy can honor
            // max(cache_line, request); size-class Slab ignores it (Block
            // already matches template Alignment).
            item = slab->allocateItem(alloc_size, alignment);
        }
        catch (...)
        {
            note_alloc_fail();
            throw;
        }

        std::byte* const user_ptr = detail::writeAllocHeader(
            item.ptr, header_size, alloc_size,
            class_index != kSlabIndexNpos, class_index, item);
        note_alloc_ok();
        return user_ptr;
    }

    template<bool EnableSlabProxy>
    inline void DomainEngine<EnableSlabProxy>::deallocate(std::byte* item)
    {
        if (item == nullptr)
        {
            return;
        }
        try
        {
            deallocate_live(item);
        }
        catch (const std::exception& ex)
        {
            // Preserve slab-layer detail (generation mismatch / already free /
            // block_index OOB) so concurrent-trim races are diagnosable in CI.
            throw std::invalid_argument(
                std::string("DomainEngine::deallocate failed: ") + ex.what());
        }
    }

    template<bool EnableSlabProxy>
    inline bool DomainEngine<EnableSlabProxy>::try_deallocate(std::byte* item) noexcept
    {
        if (item == nullptr)
        {
            return true;
        }
        try
        {
            deallocate_live(item);
            return true;
        }
        catch (...)
        {
            // Slab layer may throw; noexcept clients must not see that.
            debug_println(
                "DomainEngine::try_deallocate: slab deallocate failed for ptr={}",
                static_cast<void*>(item));
            return false;
        }
    }

    template<bool EnableSlabProxy>
    inline bool DomainEngine<EnableSlabProxy>::deallocate_live(std::byte* item)
    {
        const detail::DecodedAllocHeader hdr = detail::decodeAndInvalidateAllocHeader(
            item, kLadder16Count, kSlabNativeAlignment, kMaxAlignment);
        if (!hdr.valid) [[unlikely]]
        {
            note_free_fail();
            throw std::invalid_argument(
                "invalid pointer, corrupt header, or double free");
        }

        const std::size_t alignment_class =
            (hdr.header_size <= kSlabNativeAlignment)
                ? kSlabNativeAlignment
                : static_cast<std::size_t>(hdr.header_size);
        // Class 128 has 15 rungs; 16/32/64 have 16. Bound by the live ladder
        // so a forged class_index=15 + header_size=128 cannot OOB slabs128.
        std::size_t ladder_count = kLadder16Count;
        if (alignment_class == 128)
        {
            ladder_count = kLadder128Count;
        }
        else if (alignment_class == 64)
        {
            ladder_count = kLadder64Count;
        }
        else if (alignment_class == 32)
        {
            ladder_count = kLadder32Count;
        }
        ISlab* slab = nullptr;
        if (hdr.class_index < ladder_count) [[likely]]
        {
            slab = resolve_slab_by_index(hdr.class_index, alignment_class);
        }
        else if (hdr.class_index == kHeaderLargeClassIndex)
        {
            slab = large_slab.get();
        }
        else
        {
            slab = resolve_slab(hdr.alloc_size, alignment_class);
        }
        const detail::SavedAllocHeader saved_header =
            detail::SavedAllocHeader::from(hdr);
        if constexpr (!EnableSlabProxy)
        {
            if (slab == nullptr) [[unlikely]]
            {
                // Header was invalidated on decode. Restore it so a rejected
                // wrong-domain free (Arena has no SlabProxy) leaves the Pool slot
                // usable, matching the deallocateItem failure path.
                detail::restoreAllocHeaderOnFailure(item, saved_header);
                note_free_fail();
                throw std::invalid_argument(
                    "invalid pointer: SlabProxy class with Proxy disabled");
            }
        }

        debug_println(
            "Deallocating {} bytes at ptr={}, alignment_class={}, slab={}",
            hdr.alloc_size, static_cast<void*>(hdr.original_ptr), alignment_class,
            (slab == large_slab.get()) ? "large_slab" : "size_class");

        // Record free_ok BEFORE slab->deallocateItem(): once it unlocks, a
        // heap-owned Pool façade may retire. Return pinned so Pool can call
        // release_handle_ref without DomainEngine depending on PoolControlBlock.
        note_free_ok();
        bool pinned_for_retire = false;
        try
        {
            // Pass physical header width for SlabProxy delete[] pairing
            // (max(cache_line, width)); size-class Slab ignores it.
            pinned_for_retire = slab->deallocateItem(hdr.original_ptr,
                                                     hdr.block_index,
                                                     hdr.slot_index,
                                                     hdr.block_generation,
                                                     hdr.header_size);
        }
        catch (...)
        {
            undo_free_ok();
            detail::restoreAllocHeaderOnFailure(item, saved_header);
            note_free_fail();
            throw;
        }
        return pinned_for_retire;
    }

    template<bool EnableSlabProxy>
    inline std::size_t DomainEngine<EnableSlabProxy>::trim(std::size_t keep_min)
    {
        std::size_t reclaimed = 0;

        for (auto& slab : slabs16)
        {
            if (slab)
            {
                reclaimed += slab->reclaimEmptyBlocks(keep_min);
            }
        }
        for (auto& slab : slabs32)
        {
            if (slab)
            {
                reclaimed += slab->reclaimEmptyBlocks(keep_min);
            }
        }
        for (auto& slab : slabs64)
        {
            if (slab)
            {
                reclaimed += slab->reclaimEmptyBlocks(keep_min);
            }
        }
        for (auto& slab : slabs128)
        {
            if (slab)
            {
                reclaimed += slab->reclaimEmptyBlocks(keep_min);
            }
        }

        debug_println("DomainEngine::trim(keep_min={}): reclaimed {} slabs", keep_min, reclaimed);
        observe_retained_hwm(getAllocatedMemory());
        return reclaimed;
    }


    // ---------------------------------------------------------------------------
    // DomainEngine — Observability & concurrency metadata
    // ---------------------------------------------------------------------------

    template<bool EnableSlabProxy>
    inline PoolStats DomainEngine<EnableSlabProxy>::stats()
    {
        PoolStats s;
        s.live_allocations = live_allocation_count();
        s.retained_mapped_bytes = getAllocatedMemory();
        observe_live_hwm(s.live_allocations);
        observe_retained_hwm(s.retained_mapped_bytes);
#if SPALLOCATOR_POOL_COUNTERS
        s.alloc_ok = alloc_ok_.load(std::memory_order_relaxed);
        s.alloc_fail = alloc_fail_.load(std::memory_order_relaxed);
        s.free_ok = free_ok_.load(std::memory_order_relaxed);
        s.free_fail = free_fail_.load(std::memory_order_relaxed);
#endif
        s.live_hwm = live_hwm_.load(std::memory_order_relaxed);
        s.retained_hwm = retained_hwm_.load(std::memory_order_relaxed);
        return s;
    }

    template<bool EnableSlabProxy>
    inline std::uint64_t DomainEngine<EnableSlabProxy>::live_allocation_count() const noexcept
    {
        std::uint64_t mask = non_empty_slabs_.load(std::memory_order_acquire);
        std::uint64_t total = 0;
        while (mask != 0)
        {
            const auto bit = static_cast<std::size_t>(std::countr_zero(mask));
            if (const ISlab* slab = slab_by_bit(bit))
            {
                total += slab->liveAllocationCount();
            }
            mask &= (mask - 1);
        }
        return total;
    }

    template<bool EnableSlabProxy>
    inline std::size_t DomainEngine<EnableSlabProxy>::getAllocatedMemory()
    {
        auto add_slab = [](std::size_t acc, const auto& slab) {
            return slab ? acc + slab->getAllocatedMemory() : acc;
        };
        std::size_t total = 0;
        total = std::accumulate(slabs16.begin(), slabs16.end(), total, add_slab);
        total = std::accumulate(slabs32.begin(), slabs32.end(), total, add_slab);
        total = std::accumulate(slabs64.begin(), slabs64.end(), total, add_slab);
        total = std::accumulate(slabs128.begin(), slabs128.end(), total, add_slab);
        return total;
    }

    template<bool EnableSlabProxy>
    inline bool DomainEngine<EnableSlabProxy>::isThreadSafe() const noexcept
    {
        return slabs16[0] ? slabs16[0]->isThreadSafe() : false;
    }

    template<bool EnableSlabProxy>
    inline std::string_view DomainEngine<EnableSlabProxy>::lockPolicyName() const noexcept
    {
        return slabs16[0] ? slabs16[0]->lockPolicyName() : std::string_view{};
    }


    // ---------------------------------------------------------------------------
    // DomainEngine — Internal helpers
    // ---------------------------------------------------------------------------

    template<bool EnableSlabProxy>
    template<mlvlib::BasicLockable Lock>
    inline void DomainEngine<EnableSlabProxy>::init_slabs()
    {
        // Every alignment-class engine is installed here (immutable thereafter).
        // First data-block mapping follows shouldPreallocateFirstBlock().
        // Each ladder shares one Slab<Alignment, Lock> type (runtime elem_size).
        detail::initSlabLadder<16, Lock, kLadder16>(slabs16);
        detail::initSlabLadder<32, Lock, kLadder32>(slabs32);
        detail::initSlabLadder<64, Lock, kLadder64>(slabs64);
        detail::initSlabLadder<128, Lock, kLadder128>(slabs128);
        if constexpr (EnableSlabProxy)
        {
            large_slab = std::make_unique<SlabProxy<Lock>>();
        }

        // Bind each slab to its disjoint bit in non_empty_slabs_:
        // bits 0..15 = slabs16, 16..31 = slabs32, 32..47 = slabs64,
        // 48..62 = slabs128 (15), 63 = large_slab when Proxy enabled.
        static_assert(
            kLadder16Count + kLadder32Count + kLadder64Count + kLadder128Count + 1 == 64,
            "DomainEngine::non_empty_slabs_ uses all 64 bits");
        std::size_t bit_index = 0;
        for (auto& slab : slabs16)
        {
            slab->bindLifetimeHook(make_slab_hook(std::uint64_t{1} << bit_index++));
        }
        for (auto& slab : slabs32)
        {
            slab->bindLifetimeHook(make_slab_hook(std::uint64_t{1} << bit_index++));
        }
        for (auto& slab : slabs64)
        {
            slab->bindLifetimeHook(make_slab_hook(std::uint64_t{1} << bit_index++));
        }
        for (auto& slab : slabs128)
        {
            slab->bindLifetimeHook(make_slab_hook(std::uint64_t{1} << bit_index++));
        }
        if constexpr (EnableSlabProxy)
        {
            large_slab->bindLifetimeHook(make_slab_hook(std::uint64_t{1} << bit_index));
        }
    }

    template<bool EnableSlabProxy>
    inline ISlab* DomainEngine<EnableSlabProxy>::resolve_slab(std::size_t alloc_size,
                                    std::size_t alignment_class) const noexcept
    {
        return resolve_slab_by_index(selectClassIndex(alloc_size, alignment_class), alignment_class);
    }

    template<bool EnableSlabProxy>
    inline ISlab* DomainEngine<EnableSlabProxy>::resolve_slab_by_index(std::size_t class_index,
                                           std::size_t alignment_class) const noexcept
    {
        if (class_index == kSlabIndexNpos)
        {
            return large_slab.get(); // nullptr when Arena disables Proxy
        }
        if (alignment_class <= kSlabNativeAlignment)
        {
            return slabs16[class_index].get();
        }
        if (alignment_class == 32)
        {
            return slabs32[class_index].get();
        }
        if (alignment_class == 64)
        {
            return slabs64[class_index].get();
        }
        return slabs128[class_index].get();
    }

    template<bool EnableSlabProxy>
    inline const ISlab* DomainEngine<EnableSlabProxy>::slab_by_bit(std::size_t bit) const noexcept
    {
        if (bit < kLadder16Count)
        {
            return slabs16[bit].get();
        }
        bit -= kLadder16Count;
        if (bit < kLadder32Count)
        {
            return slabs32[bit].get();
        }
        bit -= kLadder32Count;
        if (bit < kLadder64Count)
        {
            return slabs64[bit].get();
        }
        bit -= kLadder64Count;
        if (bit < kLadder128Count)
        {
            return slabs128[bit].get();
        }
        bit -= kLadder128Count;
        if (bit == 0)
        {
            return large_slab.get();
        }
        return nullptr;
    }

    template<bool EnableSlabProxy>
    inline void DomainEngine<EnableSlabProxy>::note_alloc_ok() noexcept
    {
#if SPALLOCATOR_POOL_COUNTERS
        const std::uint64_t a = alloc_ok_.fetch_add(1, std::memory_order_relaxed) + 1;
        const std::uint64_t f = free_ok_.load(std::memory_order_relaxed);
        const std::uint64_t abandoned =
            reset_abandoned_.load(std::memory_order_relaxed);
        if (a > f + abandoned)
        {
            observe_live_hwm(a - f - abandoned);
        }
#endif
    }

    template<bool EnableSlabProxy>
    inline void DomainEngine<EnableSlabProxy>::note_alloc_fail() noexcept
    {
#if SPALLOCATOR_POOL_COUNTERS
        alloc_fail_.fetch_add(1, std::memory_order_relaxed);
#endif
    }

    template<bool EnableSlabProxy>
    inline void DomainEngine<EnableSlabProxy>::note_free_ok() noexcept
    {
#if SPALLOCATOR_POOL_COUNTERS
        free_ok_.fetch_add(1, std::memory_order_relaxed);
#endif
    }

    template<bool EnableSlabProxy>
    inline void DomainEngine<EnableSlabProxy>::undo_free_ok() noexcept
    {
#if SPALLOCATOR_POOL_COUNTERS
        free_ok_.fetch_sub(1, std::memory_order_relaxed);
#endif
    }

    template<bool EnableSlabProxy>
    inline void DomainEngine<EnableSlabProxy>::note_free_fail() noexcept
    {
#if SPALLOCATOR_POOL_COUNTERS
        free_fail_.fetch_add(1, std::memory_order_relaxed);
#endif
    }

    template<bool EnableSlabProxy>
    inline void DomainEngine<EnableSlabProxy>::observe_live_hwm(std::uint64_t live) noexcept
    {
        std::uint64_t cur = live_hwm_.load(std::memory_order_relaxed);
        while (live > cur &&
               !live_hwm_.compare_exchange_weak(
                   cur, live,
                   std::memory_order_relaxed, std::memory_order_relaxed))
        {
        }
    }

    template<bool EnableSlabProxy>
    inline void DomainEngine<EnableSlabProxy>::observe_retained_hwm(std::uint64_t retained_bytes) noexcept
    {
        std::uint64_t cur = retained_hwm_.load(std::memory_order_relaxed);
        while (retained_bytes > cur &&
               !retained_hwm_.compare_exchange_weak(
                   cur, retained_bytes,
                   std::memory_order_relaxed, std::memory_order_relaxed))
        {
        }
    }



} // namespace impl
} // namespace spallocator

#endif // SPALLOCATOR_IMPL_DOMAIN_ENGINE_HPP_
