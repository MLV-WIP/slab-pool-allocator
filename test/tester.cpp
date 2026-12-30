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

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <iostream>
#include <limits>
#include <mutex>
#include <optional>
#include <random>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>
#include <gtest/gtest.h>

#include <memory_resource>

#include "mt_torture_helpers.hpp"
#include "spallocator/impl/helper.hpp"
#include "spallocator/impl/islab.hpp"
#include "spallocator/impl/slab.hpp"
#include "spallocator/impl/slab_proxy.hpp"
#include "spallocator/pool.hpp"
#include "spallocator/spallocator.hpp"
#include "spallocator/pool_pmr.hpp"
#include "spallocator/arena_pmr.hpp"

using namespace std::literals;
using namespace spallocator;


TEST(BitsetSearchTest, FindNextClearBit)
{
    constexpr std::size_t N = 256;
    std::bitset<N> bits;

    EXPECT_EQ(find_next_clear_bit(bits, 0), 0u);
    EXPECT_EQ(find_next_clear_bit(bits, 63), 63u);
    EXPECT_EQ(find_next_clear_bit(bits, 64), 64u);
    EXPECT_EQ(find_next_clear_bit(bits, N), N);

    bits.set();
    EXPECT_EQ(find_next_clear_bit(bits, 0), N);

    bits.reset(0);
    bits.reset(63);
    bits.reset(64);
    bits.reset(200);
    EXPECT_EQ(find_next_clear_bit(bits, 0), 0u);
    EXPECT_EQ(find_next_clear_bit(bits, 1), 63u);
    EXPECT_EQ(find_next_clear_bit(bits, 63), 63u);
    EXPECT_EQ(find_next_clear_bit(bits, 64), 64u);
    EXPECT_EQ(find_next_clear_bit(bits, 65), 200u);
    EXPECT_EQ(find_next_clear_bit(bits, 201), N);
}


TEST(SlotFreemapTest, DefaultEmptyState)
{
    // Why: a fresh freemap must report every slot free and no occupied bits.
    constexpr std::size_t N = 200; // partial last word (200 % 64 == 8)
    SlotFreemap<N> bits;

    EXPECT_EQ(bits.size(), N);
    EXPECT_EQ(SlotFreemap<N>::kBitCount, N);
    EXPECT_EQ(SlotFreemap<N>::kWordCount, (N + 63) / 64);
    EXPECT_TRUE(bits.none());
    EXPECT_FALSE(bits.all());
    for (std::size_t i = 0; i < N; ++i)
    {
        EXPECT_FALSE(bits.test(i)) << "bit " << i;
    }
    for (std::uint64_t w : bits.words())
    {
        EXPECT_EQ(w, 0ull);
    }
}


TEST(SlotFreemapTest, SetTestResetRoundTrip)
{
    // Why: set/test/reset must be independent per bit, including word edges.
    SlotFreemap<128> bits;
    constexpr std::size_t edges[] = {0u, 1u, 63u, 64u, 65u, 127u};

    for (std::size_t i : edges)
    {
        EXPECT_FALSE(bits.test(i));
        bits.set(i);
        EXPECT_TRUE(bits.test(i));
        EXPECT_FALSE(bits.none());
        bits.reset(i);
        EXPECT_FALSE(bits.test(i));
    }
    EXPECT_TRUE(bits.none());
    EXPECT_FALSE(bits.all());
}


TEST(SlotFreemapTest, AllAndNoneBoundaries)
{
    // Why: all()/none() must honor a partial last word — spare high bits in the
    // final uint64_t are outside N and must not make all() fail or none() lie.
    {
        SlotFreemap<64> exact;
        EXPECT_TRUE(exact.none());
        EXPECT_FALSE(exact.all());
        for (std::size_t i = 0; i < 64; ++i)
        {
            exact.set(i);
        }
        EXPECT_FALSE(exact.none());
        EXPECT_TRUE(exact.all());
        exact.reset(63);
        EXPECT_FALSE(exact.all());
        EXPECT_FALSE(exact.none());
    }
    {
        SlotFreemap<65> partial; // 2 words; only bit 0 of word 1 is in-range
        EXPECT_TRUE(partial.none());
        EXPECT_FALSE(partial.all());
        for (std::size_t i = 0; i < 65; ++i)
        {
            partial.set(i);
        }
        EXPECT_TRUE(partial.all());
        EXPECT_FALSE(partial.none());
        // Clearing the sole bit in the second word must clear all().
        partial.reset(64);
        EXPECT_FALSE(partial.all());
        EXPECT_TRUE(partial.test(0));
        EXPECT_FALSE(partial.test(64));
    }
    {
        SlotFreemap<1> one;
        EXPECT_TRUE(one.none());
        EXPECT_FALSE(one.all());
        one.set(0);
        EXPECT_TRUE(one.all());
        EXPECT_FALSE(one.none());
        one.reset(0);
        EXPECT_TRUE(one.none());
        EXPECT_FALSE(one.all());
    }
}


TEST(SlotFreemapTest, FindNextClearPositive)
{
    // Why: find_next_clear must return the first free slot at/after start,
    // including across 64-bit word boundaries (same cases as BitsetSearchTest).
    constexpr std::size_t N = 256;
    SlotFreemap<N> bits;

    EXPECT_EQ(bits.find_next_clear(0), 0u);
    EXPECT_EQ(bits.find_next_clear(63), 63u);
    EXPECT_EQ(bits.find_next_clear(64), 64u);
    EXPECT_EQ(find_next_clear_bit(bits, 0), 0u); // free-function wrapper

    for (std::size_t i = 0; i < N; ++i)
    {
        bits.set(i);
    }
    bits.reset(0);
    bits.reset(63);
    bits.reset(64);
    bits.reset(200);

    EXPECT_EQ(bits.find_next_clear(0), 0u);
    EXPECT_EQ(bits.find_next_clear(1), 63u);
    EXPECT_EQ(bits.find_next_clear(63), 63u);
    EXPECT_EQ(bits.find_next_clear(64), 64u);
    EXPECT_EQ(bits.find_next_clear(65), 200u);
    EXPECT_EQ(find_next_clear_bit(bits, 65), 200u);
}


TEST(SlotFreemapTest, FindNextClearNegativeAndSentinels)
{
    // Why: when no clear bit remains at/after start, the API returns N (not a
    // wrapped index). start >= N is also a hard miss.
    constexpr std::size_t N = 256;
    SlotFreemap<N> bits;

    for (std::size_t i = 0; i < N; ++i)
    {
        bits.set(i);
    }
    EXPECT_EQ(bits.find_next_clear(0), N);
    EXPECT_EQ(bits.find_next_clear(N - 1), N);
    EXPECT_EQ(bits.find_next_clear(N), N);
    EXPECT_EQ(bits.find_next_clear(N + 10), N);
    EXPECT_EQ(find_next_clear_bit(bits, 0), N);

    bits.reset(50);
    // Free slot exists, but scanning from past it must still miss.
    EXPECT_EQ(bits.find_next_clear(51), N);
    EXPECT_EQ(bits.find_next_clear(50), 50u);

    // Only the last bit free: start at last succeeds; start past N fails.
    bits.set(50);
    bits.reset(N - 1);
    EXPECT_EQ(bits.find_next_clear(0), N - 1);
    EXPECT_EQ(bits.find_next_clear(N - 1), N - 1);
    EXPECT_EQ(bits.find_next_clear(N), N);
}


TEST(SlotFreemapTest, FindNextClearWordEdgeAndPartialTail)
{
    // Why: CTZ over a partial last word must not report spare high bits as free,
    // and must still find a clear bit that sits on the final in-range bit.
    {
        SlotFreemap<65> bits;
        for (std::size_t i = 0; i < 65; ++i)
        {
            bits.set(i);
        }
        // Full map: must not treat bits 65..63 of word 1 as free.
        EXPECT_EQ(bits.find_next_clear(0), 65u);
        bits.reset(64);
        EXPECT_EQ(bits.find_next_clear(0), 64u);
        EXPECT_EQ(bits.find_next_clear(64), 64u);
        bits.set(64);
        bits.reset(0);
        EXPECT_EQ(bits.find_next_clear(1), 65u); // no clear at/after 1
        EXPECT_EQ(bits.find_next_clear(0), 0u);
    }
    {
        SlotFreemap<63> bits; // single partial word, no second word
        for (std::size_t i = 0; i < 63; ++i)
        {
            bits.set(i);
        }
        EXPECT_TRUE(bits.all());
        EXPECT_EQ(bits.find_next_clear(0), 63u);
        bits.reset(62);
        EXPECT_EQ(bits.find_next_clear(0), 62u);
        EXPECT_EQ(bits.find_next_clear(62), 62u);
        EXPECT_EQ(bits.find_next_clear(63), 63u);
    }
}


TEST(SlabTest, NextFitPrefersCursorOverEarlierFree)
{
    // Why: next-fit must not regress to first-fit. After advancing the cursor,
    // a free slot *behind* it must not win the next allocate — otherwise LIFO
    // churn re-scans the front of the freemap every time.
    //
    // Slot indices are derived from selectBlockSize<>() so the scenario stays
    // valid across kSlabTargetBytes / multiplier configure knobs (old tests
    // hard-coded 200/50 for a 256-slot 4 KiB buffer).
    Slab<16> slab(16);
    constexpr std::size_t kSlots = selectBlockSize<16>() / 16;
    static_assert(kSlots >= 16);
    constexpr std::size_t kCursor = kSlots / 2;
    constexpr std::size_t kEarlier = kCursor / 4;
    std::vector<std::byte*> items;
    items.reserve(kSlots);

    for (std::size_t i = 0; i < kCursor; ++i)
    {
        items.push_back(slab.allocateItem(16));
    }
    std::byte* const base = items.front();
    // Hole behind the cursor (would win under first-fit).
    slab.deallocateItem(items[kEarlier]);
    items[kEarlier] = nullptr;

    std::byte* next = slab.allocateItem(16);
    EXPECT_EQ(next, base + kCursor * 16); // continues forward, ignores hole
    items.push_back(next);
    EXPECT_EQ(slab.getBlockCount(), 1u);

    for (auto* p : items)
    {
        if (p)
        {
            slab.deallocateItem(p);
        }
    }
}


TEST(SlabTest, NextFitWrapsWithinBuffer)
{
    // Why: when the only free slot is below the cursor, next-fit must wrap
    // *once within the same buffer* before growing. Growing here would waste
    // RSS and break the “reuse holes in the current slab” contract.
    //
    // Fill the whole buffer, park the cursor near the end, free a low slot,
    // then prove the next alloc returns that low slot without adding a buffer.
    Slab<16> slab(16);
    constexpr std::size_t kSlots = selectBlockSize<16>() / 16;
    static_assert(kSlots >= 16);
    constexpr std::size_t kHigh = kSlots - 6;
    constexpr std::size_t kLow = 10;
    std::vector<std::byte*> items;
    items.reserve(kSlots);
    for (std::size_t i = 0; i < kSlots; ++i)
    {
        items.push_back(slab.allocateItem(16));
    }
    EXPECT_EQ(slab.getBlockCount(), 1u);
    std::byte* const base = items.front();

    // Re-take kHigh so the cursor sits at kHigh + 1 (past the only soon-free hole).
    slab.deallocateItem(items[kHigh]);
    items[kHigh] = slab.allocateItem(16);
    EXPECT_EQ(items[kHigh], base + kHigh * 16);

    slab.deallocateItem(items[kLow]);
    items[kLow] = nullptr;

    std::byte* wrapped = slab.allocateItem(16);
    EXPECT_EQ(wrapped, base + kLow * 16);
    EXPECT_EQ(slab.getBlockCount(), 1u); // wrap, do not grow
    items[kLow] = wrapped;

    for (auto* p : items)
    {
        slab.deallocateItem(p);
    }
}


TEST(SlabTest, NextFitSurvivesReclaim)
{
    // Why: reclaimEmptyBlocks detaches empty Blocks and pops trailing trimmed
    // shells, so the next-fit cursor must remain valid. After growing to two
    // Blocks, freeing all, and reclaiming one, alloc/free on the survivor must
    // still work.
    Slab<16> slab(16);
    constexpr std::size_t kSlots = selectBlockSize<16>() / 16;
    std::vector<std::byte*> items;
    items.reserve(kSlots + 1);
    for (std::size_t i = 0; i < kSlots + 1; ++i)
    {
        items.push_back(slab.allocateItem(16));
    }
    EXPECT_EQ(slab.getBlockCount(), 2u);

    for (auto* p : items)
    {
        slab.deallocateItem(p);
    }
    EXPECT_EQ(slab.reclaimEmptyBlocks(), 1u);
    EXPECT_EQ(slab.getBlockCount(), 1u);

    auto p = slab.allocateItem(16);
    ASSERT_NE(p, nullptr);
    slab.deallocateItem(p);
}


// Light smoke / RecordProperty timing for the slab engine. Comparative
// baselines vs ::new / pmr live in `make bench` (bench/bench_allocators.cpp),
// not in this suite. Prefer BUILD_TYPE=release for any timing numbers.
TEST(SlabTest, AllocFreeChurnMicrobench)
{
    // Warm a full buffer then LIFO churn; slot count follows selectBlockSize
    // so the warm-up still saturates exactly one buffer under any packing knobs.
    Slab<16> slab(16);
    constexpr std::size_t kSlots = selectBlockSize<16>() / 16;
#if defined(NDEBUG)
    constexpr int kIters = 500000;
#else
    constexpr int kIters = 20000; // keep sanitizer/debug suites snappy
#endif

    // Warm: fill then free so the freemap is dense and the cursor is live.
    std::vector<std::byte*> warm;
    warm.reserve(kSlots);
    for (std::size_t i = 0; i < kSlots; ++i)
    {
        warm.push_back(slab.allocateItem(16));
    }
    for (auto* p : warm)
    {
        slab.deallocateItem(p);
    }

    const auto t0 = std::chrono::steady_clock::now();
    for (int i = 0; i < kIters; ++i)
    {
        std::byte* p = slab.allocateItem(16);
        slab.deallocateItem(p);
    }
    const auto t1 = std::chrono::steady_clock::now();

    const auto ns = std::chrono::duration_cast<std::chrono::nanoseconds>(t1 - t0).count();
    const double ns_per_op = static_cast<double>(ns) / static_cast<double>(kIters);
    RecordProperty("alloc_free_pairs", kIters);
    // RecordProperty is int-sized; store ms total to avoid overflow.
    RecordProperty("total_ms", static_cast<int>(ns / 1'000'000));
    RecordProperty("ns_per_alloc_free", static_cast<int>(ns_per_op));
    // Sanity: churn must complete and stay on the warmed single buffer.
    EXPECT_EQ(slab.getBlockCount(), 1u);
    EXPECT_GT(ns, 0);
}


TEST(SlabTest, ReclaimEmptyBlocksReturnsBuffers)
{
    // Why: empty buffers are retained by default (monotonic growth); reclaim
    // must drop extras while keeping ≥ keep_min. Capacity is selectBlockSize
    // based so “fill one buffer + 1” still forces a second buffer after packing.
    Slab<16> slab(16, /*preallocate_first_block=*/true);
    constexpr std::size_t kSlotsPerSlab = selectBlockSize<16>() / 16;
    EXPECT_EQ(slab.getBlockCount(), 1u);
    const std::size_t baseline = slab.getAllocatedMemory();

    std::vector<std::byte*> items;
    items.reserve(kSlotsPerSlab + 1);
    for (std::size_t i = 0; i < kSlotsPerSlab + 1; ++i)
    {
        items.push_back(slab.allocateItem(16));
    }
    EXPECT_EQ(slab.getBlockCount(), 2u);
    EXPECT_EQ(slab.getAllocatedMemory(), baseline * 2);

    for (auto* p : items)
    {
        slab.deallocateItem(p);
    }
    // Monotonic by default: empty slabs stay until reclaim.
    EXPECT_EQ(slab.getBlockCount(), 2u);
    EXPECT_EQ(slab.reclaimEmptyBlocks(), 1u);
    EXPECT_EQ(slab.getBlockCount(), 1u);
    EXPECT_EQ(slab.getAllocatedMemory(), baseline);
    EXPECT_EQ(slab.reclaimEmptyBlocks(), 0u);

    // Live allocations block reclaim of their slab.
    auto live = slab.allocateItem(16);
    items.clear();
    for (std::size_t i = 0; i < kSlotsPerSlab; ++i)
    {
        items.push_back(slab.allocateItem(16));
    }
    EXPECT_EQ(slab.getBlockCount(), 2u);
    for (auto* p : items)
    {
        slab.deallocateItem(p);
    }
    EXPECT_EQ(slab.reclaimEmptyBlocks(), 1u);
    EXPECT_EQ(slab.getBlockCount(), 1u);
    slab.deallocateItem(live);
}


TEST(PoolTest, ConstructorReleasesControlBlockIfEngineThrows)
{
    struct ThrowOnConstructLock
    {
        ThrowOnConstructLock() { throw std::bad_alloc(); }
        void lock() noexcept {}
        void unlock() noexcept {}
    };

    EXPECT_THROW((void)Pool(std::in_place_type<ThrowOnConstructLock>),
                 std::bad_alloc);

    Pool pool;
    auto* item = pool.allocate(16);
    ASSERT_NE(item, nullptr);
    pool.deallocate(item);
}


// Control block + live_allocs + handle() (stack pool; no heap auto-retire).
TEST(PoolTest, ControlBlockTracksLiveAllocsAndHandle)
{
    Pool pool;
    EXPECT_EQ(pool.live_allocation_count(), 0u);
    ASSERT_NE(pool.control(), nullptr);
    EXPECT_TRUE(pool.control()->is_alive());
    EXPECT_EQ(pool.control()->handle_ref_count(), 0u);
    // Pool holds the initial block_ref.
    EXPECT_EQ(pool.control()->block_ref_count(), 1u);

    auto* a = pool.allocate(32);
    auto* b = pool.allocate(32);
    EXPECT_EQ(pool.live_allocation_count(), 2u);

    pool.deallocate(a);
    EXPECT_EQ(pool.live_allocation_count(), 1u);

    {
        PoolHandle h = pool.handle();
        EXPECT_TRUE(static_cast<bool>(h));
        EXPECT_EQ(h.get(), &pool);
        EXPECT_EQ(pool.control()->handle_ref_count(), 1u);
        EXPECT_EQ(pool.control()->block_ref_count(), 2u);

        PoolHandle h2 = h;
        EXPECT_EQ(pool.control()->handle_ref_count(), 2u);
        EXPECT_EQ(pool.control()->block_ref_count(), 3u);
    }
    EXPECT_EQ(pool.control()->handle_ref_count(), 0u);
    EXPECT_EQ(pool.control()->block_ref_count(), 1u);

    pool.deallocate(b);
    EXPECT_EQ(pool.live_allocation_count(), 0u);
}


TEST(PoolTest, ControlBlockSurvivesPoolWhenHandleRemains)
{
    PoolControlBlock const* block = nullptr;
    {
        PoolHandle h;
        {
            Pool pool;
            block = pool.control();
            h = pool.handle();
            ASSERT_NE(block, nullptr);
            EXPECT_TRUE(block->is_alive());
            EXPECT_EQ(h.get(), &pool);
        } // ~Pool: mark_dead, drop Pool's block_ref; handle keeps block alive
        EXPECT_FALSE(block->is_alive());
        EXPECT_EQ(h.get(), nullptr);
        EXPECT_GE(block->block_ref_count(), 1u);
    } // ~PoolHandle drops last refs → ControlBlock deleted
}


// Heap PoolHandle::create + retire when handles and live allocs are both zero.
TEST(PoolTest, PoolHandleCreateRetiresWhenEmptyHandleDropped)
{
    PoolControlBlock const* block = nullptr;
    {
        PoolHandle h = PoolHandle::create();
        ASSERT_TRUE(static_cast<bool>(h));
        block = h.control();
        ASSERT_NE(block, nullptr);
        EXPECT_TRUE(block->is_heap_owned());
        EXPECT_TRUE(block->is_alive());
        EXPECT_EQ(block->live_allocation_count(), 0u);
        EXPECT_EQ(block->handle_ref_count(), 1u);
        EXPECT_NE(h.get(), nullptr);
    } // last handle drop → retire heap Pool → control block gone with last block_ref
    // Cannot touch `block` here — it was deleted.
}


TEST(PoolTest, PoolHandleRetiresOnLastFreeAfterHandlesDropped)
{
    PoolHandle h = PoolHandle::create();
    Pool* pool = h.get();
    ASSERT_NE(pool, nullptr);
    PoolControlBlock const* block = h.control();

    auto* p = pool->allocate(64);
    EXPECT_EQ(block->live_allocation_count(), 1u);

    // Drop all handles while an allocation remains — pool must stay alive.
    h = PoolHandle{};
    EXPECT_EQ(block->handle_ref_count(), 0u);
    EXPECT_TRUE(block->is_alive());
    EXPECT_EQ(block->pool(), pool);

    // Last free retires the heap pool (and may delete `this` inside try_deallocate).
    EXPECT_TRUE(pool->try_deallocate(p));
    // Pool and its control block are gone; do not touch pool/block.
}


TEST(PoolTest, PoolHandleKeepsEmptyPoolAliveUntilLastHandleDropped)
{
    PoolHandle h1 = PoolHandle::create();
    PoolControlBlock const* block = h1.control();
    PoolHandle h2 = h1;
    EXPECT_EQ(block->handle_ref_count(), 2u);

    auto* p = h1.get()->allocate(16);
    h1.get()->deallocate(p);
    EXPECT_EQ(block->live_allocation_count(), 0u);
    EXPECT_TRUE(block->is_alive()); // handles still pin empty heap pool

    h1 = PoolHandle{};
    EXPECT_EQ(block->handle_ref_count(), 1u);
    EXPECT_TRUE(block->is_alive());

    h2 = PoolHandle{};
    // retired — block deleted with last handle
}


TEST(PoolTest, StackPoolHandleDoesNotHeapRetireOnLastFree)
{
    Pool pool;
    auto* p = pool.allocate(32);
    PoolHandle h = pool.handle();
    h = PoolHandle{}; // handle_refs → 0; stack pool must not be delete'd
    pool.deallocate(p);
    EXPECT_EQ(pool.live_allocation_count(), 0u);
    EXPECT_TRUE(pool.control()->is_alive());
    EXPECT_FALSE(pool.control()->is_heap_owned());
}


namespace
{
struct alignas(8) ArenaDtorProbe
{
    // atomic: ConcurrentResetEpochWithTrackedDeleters destroys from many threads.
    static std::atomic<int> destructions;
    ~ArenaDtorProbe() { destructions.fetch_add(1, std::memory_order_relaxed); }
};
std::atomic<int> ArenaDtorProbe::destructions{0};
} // namespace


// Pool death order: destroy unique_pool_ptr / shared owners first, then ~Pool.
// Dispose-with-outstanding-owners is Arena (see ArenaTest.Dispose*).


TEST(PoolTest, OrderlyUniquePtrRunsDestructor)
{
    ArenaDtorProbe::destructions = 0;
    Pool pool;
    {
        auto ptr = make_pool_unique<ArenaDtorProbe>(pool);
        ASSERT_NE(ptr.get(), nullptr);
    }
    EXPECT_EQ(ArenaDtorProbe::destructions.load(), 1);
    EXPECT_EQ(pool.live_allocation_count(), 0u);
}


TEST(PoolTest, MakePoolUniqueFromHandle)
{
    auto h = PoolHandle::create();
    auto ptr = make_pool_unique<int>(h, 42);
    ASSERT_NE(ptr.get(), nullptr);
    EXPECT_EQ(*ptr, 42);
    ptr.reset();
    EXPECT_EQ(h.get()->live_allocation_count(), 0u);
}


TEST(PoolTest, StatsTracksAllocFreeAndLiveHwm)
{
    // Why: ops need live vs retained pressure and peak live (HWM) before hard
    // caps trip. HWM must not fall when frees drop the current live count.
    // Tester builds with SPALLOCATOR_POOL_COUNTERS=1 so alloc_ok/free_ok move.
    ASSERT_TRUE(kPoolCountersEnabled);
    Pool pool;
    PoolStats empty = pool.stats();
    EXPECT_EQ(empty.live_allocations, 0u);
    EXPECT_EQ(empty.alloc_ok, 0u);
    EXPECT_EQ(empty.alloc_fail, 0u);
    EXPECT_EQ(empty.free_ok, 0u);
    EXPECT_EQ(empty.free_fail, 0u);
    EXPECT_EQ(empty.live_hwm, 0u);
    // retained_mapped_bytes is unsigned; do not EXPECT_GE(..., 0u) (always true).
    EXPECT_GE(empty.retained_hwm, empty.retained_mapped_bytes);

    auto* a = pool.allocate(16);
    auto* b = pool.allocate(16);
    PoolStats mid = pool.stats();
    EXPECT_EQ(mid.live_allocations, 2u);
    EXPECT_EQ(mid.alloc_ok, 2u);
    EXPECT_EQ(mid.live_hwm, 2u);
    EXPECT_GE(mid.retained_hwm, mid.retained_mapped_bytes);

    pool.deallocate(a);
    PoolStats after_one = pool.stats();
    EXPECT_EQ(after_one.live_allocations, 1u);
    EXPECT_EQ(after_one.free_ok, 1u);
    EXPECT_EQ(after_one.live_hwm, 2u); // peak retained after free

    pool.deallocate(b);
    PoolStats done = pool.stats();
    EXPECT_EQ(done.live_allocations, 0u);
    EXPECT_EQ(done.alloc_ok, 2u);
    EXPECT_EQ(done.free_ok, 2u);
    EXPECT_EQ(done.live_hwm, 2u);
}


TEST(PoolTest, StatsCountsAllocAndFreeFailures)
{
    // Why: alloc_fail / free_fail are the alert signals for bad clients and
    // approaching/hitting policy errors (align, size cap) without scraping logs.
    ASSERT_TRUE(kPoolCountersEnabled);
    Pool pool;
    EXPECT_THROW(pool.allocate(16, 12), std::invalid_argument); // not power of two
    EXPECT_THROW(pool.allocate(kMaxAllocationBytes + 1), std::out_of_range);

    // Room for the largest header in front of the pointer; zero bytes are not a
    // valid header tag, so decode rejects it without reading out of bounds.
    alignas(kMaxAlignment) std::byte junk[2 * kMaxAlignment]{};
    EXPECT_FALSE(pool.try_deallocate(junk + kMaxAlignment));

    PoolStats s = pool.stats();
    EXPECT_EQ(s.alloc_ok, 0u);
    EXPECT_GE(s.alloc_fail, 2u);
    EXPECT_EQ(s.free_ok, 0u);
    EXPECT_GE(s.free_fail, 1u);
}


TEST(PoolTest, LiveHwmTracksPeakWithoutCallingStatsMidFlight)
{
    // Why: with kPoolCountersEnabled, live_hwm tracks exact on-alloc peaks
    // from alloc_ok_ - free_ok_, so a post-churn stats() still sees the peak
    // after live drops to zero (without counters, live_hwm is stats()-observed).
    ASSERT_TRUE(kPoolCountersEnabled);
    Pool pool;
    auto* a = pool.allocate(16);
    auto* b = pool.allocate(32);
    pool.deallocate(a);
    pool.deallocate(b);
    PoolStats s = pool.stats();
    EXPECT_EQ(s.live_allocations, 0u);
    EXPECT_EQ(s.live_hwm, 2u);
}


TEST(PoolTest, SingleThreadPhaseThenMultiThreadPreservesHwm)
{
    Pool pool;
    if (!pool.isThreadSafe())
    {
        GTEST_SKIP() << "Multi-threaded HWM transition requires thread-safe Pool";
    }

    std::vector<std::byte*> ptrs;
    ptrs.reserve(50);
    for (int i = 0; i < 50; ++i)
    {
        ptrs.push_back(pool.allocate(24));
    }
    for (std::byte* p : ptrs)
    {
        pool.deallocate(p);
    }

    // Second thread allocates/frees; HWM from prior phase must be preserved.
    std::thread t([&] {
        std::byte* p = pool.allocate(24);
        pool.deallocate(p);
    });
    t.join();

    const PoolStats s = pool.stats();
    EXPECT_EQ(s.live_allocations, 0u);
    if constexpr (kPoolCountersEnabled)
    {
        EXPECT_GE(s.live_hwm, 50u);
    }
}


TEST(PoolTest, LiveHwmBoundedUnderCrossThreadProducerConsumerHandoff)
{
    Pool pool;
    if (!pool.isThreadSafe())
    {
        GTEST_SKIP() << "Cross-thread handoff requires thread-safe Pool";
    }

    constexpr std::size_t kTotal = 4000;
    constexpr std::size_t kMaxDepth = 32;

    std::mutex q_mtx;
    std::condition_variable cv_not_full;
    std::condition_variable cv_not_empty;
    std::deque<std::byte*> q;
    bool done = false;

    std::thread producer([&] {
        for (std::size_t i = 0; i < kTotal; ++i)
        {
            std::byte* p = pool.allocate(24, (i & 1) ? 8 : 16);
            std::unique_lock<std::mutex> lk(q_mtx);
            cv_not_full.wait(lk, [&] { return q.size() < kMaxDepth; });
            q.push_back(p);
            lk.unlock();
            cv_not_empty.notify_one();
        }
        {
            std::lock_guard<std::mutex> lk(q_mtx);
            done = true;
        }
        cv_not_empty.notify_all();
    });

    std::thread consumer([&] {
        for (;;)
        {
            std::unique_lock<std::mutex> lk(q_mtx);
            cv_not_empty.wait(lk, [&] { return !q.empty() || done; });
            if (q.empty() && done)
            {
                break;
            }
            std::byte* p = q.front();
            q.pop_front();
            lk.unlock();
            cv_not_full.notify_one();
            ASSERT_TRUE(pool.try_deallocate(p));
        }
    });

    producer.join();
    consumer.join();

    const PoolStats s = pool.stats();
    EXPECT_EQ(s.live_allocations, 0u);
    if constexpr (kPoolCountersEnabled)
    {
        EXPECT_GE(s.live_hwm, 1u);
    }
    // Must reflect bounded live depth (~<= kMaxDepth + 1), never total_allocs (4000).
    EXPECT_LE(s.live_hwm, 128u);
}


TEST(PoolTest, MultiThreadHeapPoolRetiresOnLastCrossThreadFree)
{
    PoolHandle h = PoolHandle::create();
    ASSERT_NE(h.get(), nullptr);
    if (!h.get()->isThreadSafe())
    {
        GTEST_SKIP() << "Multi-thread retirement requires thread-safe Pool";
    }

    PoolLifetimeToken token = h.lifetime_token();
    Pool* raw_pool = h.get();
    ASSERT_TRUE(token.alive());

    constexpr std::size_t kProducers = 3;
    constexpr std::size_t kConsumers = 3;
    constexpr std::size_t kPerProducer = 1500;
    constexpr std::size_t kHoldBeforeDrop = 200;

    std::mutex q_mtx;
    std::condition_variable cv;
    std::deque<std::byte*> q;
    std::atomic<std::size_t> producers_done{0};

    // Pin a batch of live pointers that outlive the PoolHandle so retirement
    // MUST happen on the final cross-thread free, never prematurely.
    std::vector<std::byte*> held;
    held.reserve(kHoldBeforeDrop);
    for (std::size_t i = 0; i < kHoldBeforeDrop; ++i)
    {
        held.push_back(raw_pool->allocate(32, (i & 1) ? 8 : 16));
    }

    std::vector<std::thread> producers;
    std::vector<std::thread> consumers;

    for (std::size_t p = 0; p < kProducers; ++p)
    {
        producers.emplace_back([&, p] {
            for (std::size_t i = 0; i < kPerProducer; ++i)
            {
                std::byte* ptr = raw_pool->allocate(16 + ((p + i) % 5) * 24,
                                                    (i & 1) ? 8 : 16);
                {
                    std::lock_guard<std::mutex> lk(q_mtx);
                    q.push_back(ptr);
                }
                cv.notify_one();
            }
            if (producers_done.fetch_add(1, std::memory_order_acq_rel) + 1 == kProducers)
            {
                cv.notify_all();
            }
        });
    }

    for (std::size_t c = 0; c < kConsumers; ++c)
    {
        consumers.emplace_back([&] {
            for (;;)
            {
                std::byte* ptr = nullptr;
                {
                    std::unique_lock<std::mutex> lk(q_mtx);
                    cv.wait(lk, [&] {
                        return !q.empty() ||
                               producers_done.load(std::memory_order_acquire) == kProducers;
                    });
                    if (q.empty())
                    {
                        break;
                    }
                    ptr = q.front();
                    q.pop_front();
                }
                ASSERT_TRUE(raw_pool->try_deallocate(ptr));
            }
        });
    }

    for (auto& t : producers)
    {
        t.join();
    }
    // Drop the last PoolHandle while consumers are still draining AND `held`
    // pointers are still live!
    h = PoolHandle{};

    for (auto& t : consumers)
    {
        t.join();
    }

    // Pool must STILL be alive because `held` allocations have not been freed.
    EXPECT_TRUE(token.alive());
    EXPECT_EQ(token.control()->live_allocation_count(), kHoldBeforeDrop);

    // Free all held pointers across 4 distinct threads; the very last free
    // must retire the heap-owned Pool cleanly (verified by ASan/LSan + TSan).
    std::vector<std::thread> drainers;
    constexpr std::size_t kDrainers = 4;
    for (std::size_t d = 0; d < kDrainers; ++d)
    {
        drainers.emplace_back([&, d] {
            for (std::size_t i = d; i < held.size(); i += kDrainers)
            {
                ASSERT_TRUE(raw_pool->try_deallocate(held[i]));
            }
        });
    }
    for (auto& t : drainers)
    {
        t.join();
    }

    EXPECT_FALSE(token.alive());
    EXPECT_EQ(token.get(), nullptr);
    EXPECT_EQ(token.control()->live_allocation_count(), 0u);
}


TEST(PoolTest, PoolHandleCreateRetiresOnLastLargeSlabProxyFree)
{
    PoolHandle h = PoolHandle::create();
    ASSERT_NE(h.get(), nullptr);
    PoolLifetimeToken token = h.lifetime_token();
    Pool* raw_pool = h.get();

    // Mix across slabs16/32/64/128 and SlabProxy (large -> sticky bit 63).
    std::byte* p16 = raw_pool->allocate(24, 8);
    std::byte* p32 = raw_pool->allocate(64, 32);
    std::byte* p64 = raw_pool->allocate(128, 64);
    std::byte* p128 = raw_pool->allocate(128, 128);
    std::byte* plarge1 = raw_pool->allocate(32_KB, 16);
    std::byte* plarge2 = raw_pool->allocate(64_KB, 64);
    ASSERT_EQ(raw_pool->live_allocation_count(), 6u);

    // Drop the last PoolHandle while all tiers are non-empty.
    h = PoolHandle{};
    ASSERT_TRUE(token.alive());

    ASSERT_TRUE(raw_pool->try_deallocate(p16));
    ASSERT_TRUE(raw_pool->try_deallocate(p32));
    ASSERT_TRUE(raw_pool->try_deallocate(p64));
    ASSERT_TRUE(raw_pool->try_deallocate(p128));
    ASSERT_TRUE(token.alive());
    EXPECT_EQ(token.control()->live_allocation_count(), 2u);

    ASSERT_TRUE(raw_pool->try_deallocate(plarge1));
    ASSERT_TRUE(token.alive());
    EXPECT_EQ(token.control()->live_allocation_count(), 1u);

    // Final SlabProxy free drains live count and retires the heap Pool (bit 63 sticky).
    ASSERT_TRUE(raw_pool->try_deallocate(plarge2));
    EXPECT_FALSE(token.alive());
    EXPECT_EQ(token.get(), nullptr);
    EXPECT_EQ(token.control()->live_allocation_count(), 0u);
}


TEST(PoolTest, TokenAndHandleGetNullAfterPoolDeath)
{
    PoolLifetimeToken token;
    PoolHandle handle;
    {
        Pool pool;
        token = pool.lifetime_token();
        handle = pool.handle();
        EXPECT_EQ(token.get(), &pool);
        EXPECT_EQ(handle.get(), &pool);
    }
    EXPECT_FALSE(token.alive());
    EXPECT_EQ(token.get(), nullptr);
    EXPECT_EQ(handle.get(), nullptr);
}


TEST(PoolTest, ConcurrentTokenGetDuringPoolDeath)
{
    auto* pool = new Pool();
    PoolLifetimeToken token = pool->lifetime_token();
    PoolHandle handle = pool->handle();
    handle = PoolHandle{};

    std::atomic<bool> start{false};
    std::thread observer([&] {
        while (!start.load(std::memory_order_acquire))
        {
        }
        for (int i = 0; i < 10000; ++i)
        {
            (void)token.get();
            (void)token.alive();
        }
    });

    start.store(true, std::memory_order_release);
    delete pool;
    observer.join();

    EXPECT_FALSE(token.alive());
    EXPECT_EQ(token.get(), nullptr);
}


TEST(ArenaTest, ConcurrentTokenGetDuringDispose)
{
    auto* arena = new Arena();
    ArenaLifetimeToken token = arena->lifetime_token();

    std::atomic<bool> start{false};
    std::thread observer([&] {
        while (!start.load(std::memory_order_acquire))
        {
        }
        for (int i = 0; i < 10000; ++i)
        {
            (void)token.get();
            (void)token.alive();
        }
    });

    start.store(true, std::memory_order_release);
    arena->dispose();
    observer.join();
    delete arena;

    EXPECT_FALSE(token.alive());
    EXPECT_EQ(token.get(), nullptr);
}


// Pool death order for shared owners is orderly: reset while the Pool is live
// (OrderlySharedPtrRunsDestructor). Leftover shared_ptr after ~Pool is misuse.


TEST(PoolTest, OrderlySharedPtrRunsDestructor)
{
    ArenaDtorProbe::destructions = 0;
    Pool pool;
    {
        auto ptr = make_pool_shared<ArenaDtorProbe>(pool);
        ASSERT_NE(ptr.get(), nullptr);
    }
    EXPECT_EQ(ArenaDtorProbe::destructions.load(), 1);
    EXPECT_EQ(pool.live_allocation_count(), 0u);
}


TEST(PoolTest, MakePoolSharedHasNoPoolDeleter)
{
    Pool pool;
    auto ptr = make_pool_shared<int>(pool, 7);
    ASSERT_NE(ptr.get(), nullptr);
    EXPECT_EQ(std::get_deleter<PoolDeleter<int>>(ptr), nullptr);
    ptr.reset();
    EXPECT_EQ(pool.live_allocation_count(), 0u);
}


TEST(PoolTest, MakePoolSharedWeakPtrKeepsAllocation)
{
    ArenaDtorProbe::destructions = 0;
    Pool pool;
    std::weak_ptr<ArenaDtorProbe> weak;
    {
        auto ptr = make_pool_shared<ArenaDtorProbe>(pool);
        ASSERT_NE(ptr.get(), nullptr);
        EXPECT_EQ(pool.live_allocation_count(), 1u);
        weak = ptr;
    } // last shared_ptr: ~T runs; allocate_shared keeps the Pool block for weak_ptr
    EXPECT_EQ(ArenaDtorProbe::destructions.load(), 1);
    EXPECT_TRUE(weak.expired());
    EXPECT_EQ(pool.live_allocation_count(), 1u);
    weak.reset();
    EXPECT_EQ(pool.live_allocation_count(), 0u);
}


// =============================================================================
// Arena peer (Phase 1 slice) — tracked deleters; dispose / reset with owners
// =============================================================================

// Moved from Pool ArenaDestroy* / MWL-7: dispose-with-owners lives on Arena.
TEST(ArenaTest, DisposeSkipsTypedDestructorInDeleter)
{
    ArenaDtorProbe::destructions = 0;
    unique_arena_ptr<ArenaDtorProbe> ptr;
    {
        Arena arena;
        ptr = make_arena_unique<ArenaDtorProbe>(arena);
        ASSERT_NE(ptr.get(), nullptr);
        EXPECT_EQ(arena.live_allocation_count(), 1u);
    } // ~Arena → dispose; ~T not run
    EXPECT_EQ(ArenaDtorProbe::destructions.load(), 0);
    ptr.reset(); // !alive → no-op
    EXPECT_EQ(ArenaDtorProbe::destructions.load(), 0);
}


TEST(ArenaTest, DisposeThenUniquePtrNoop)
{
    ArenaDtorProbe::destructions = 0;
    unique_arena_ptr<ArenaDtorProbe> ptr;
    Arena arena;
    ptr = make_arena_unique<ArenaDtorProbe>(arena);
    ASSERT_TRUE(ptr.get_deleter().token.alive());
    arena.dispose();
    EXPECT_FALSE(ptr.get_deleter().token.alive());
    EXPECT_FALSE(arena.is_alive());
    ptr.reset();
    EXPECT_EQ(ArenaDtorProbe::destructions.load(), 0);
}


TEST(ArenaTest, TwoUniquePtrsOrderlySiblingThenDispose)
{
    ArenaDtorProbe::destructions = 0;
    unique_arena_ptr<ArenaDtorProbe> kept;
    {
        Arena arena;
        kept = make_arena_unique<ArenaDtorProbe>(arena);
        auto sibling = make_arena_unique<ArenaDtorProbe>(arena);
        ASSERT_NE(kept.get(), nullptr);
        ASSERT_NE(sibling.get(), nullptr);
        EXPECT_EQ(arena.live_allocation_count(), 2u);

        sibling.reset(); // orderly free while alive → ~T
        EXPECT_EQ(ArenaDtorProbe::destructions.load(), 1);
        EXPECT_EQ(arena.live_allocation_count(), 1u);
        EXPECT_TRUE(kept.get_deleter().token.alive());
    }
    EXPECT_EQ(ArenaDtorProbe::destructions.load(), 1);
    EXPECT_FALSE(kept.get_deleter().token.alive());
    kept.reset();
    EXPECT_EQ(ArenaDtorProbe::destructions.load(), 1);
}


TEST(ArenaTest, OrderlyUniquePtrRunsDestructor)
{
    ArenaDtorProbe::destructions = 0;
    Arena arena;
    {
        auto ptr = make_arena_unique<ArenaDtorProbe>(arena);
        ASSERT_NE(ptr.get(), nullptr);
    }
    EXPECT_EQ(ArenaDtorProbe::destructions.load(), 1);
    EXPECT_EQ(arena.live_allocation_count(), 0u);
}


TEST(ArenaTest, FreemapFreeWhileAlive)
{
    Arena arena;
    auto* a = arena.allocate(32);
    auto* b = arena.allocate(32);
    ASSERT_NE(a, nullptr);
    ASSERT_NE(b, nullptr);
    EXPECT_EQ(arena.live_allocation_count(), 2u);
    arena.deallocate(a);
    EXPECT_EQ(arena.live_allocation_count(), 1u);
    EXPECT_TRUE(arena.try_deallocate(b));
    EXPECT_EQ(arena.live_allocation_count(), 0u);
}


TEST(ArenaTest, ResetStalesPriorTokensAndAllowsNewAllocs)
{
    ArenaDtorProbe::destructions = 0;
    Arena arena;
    unique_arena_ptr<ArenaDtorProbe> stale = make_arena_unique<ArenaDtorProbe>(arena);
    ASSERT_TRUE(stale.get_deleter().token.alive());
    const std::uint64_t epoch0 = stale.get_deleter().token.epoch();

    arena.reset();
    EXPECT_TRUE(arena.is_alive());
    EXPECT_FALSE(stale.get_deleter().token.alive());
    EXPECT_EQ(stale.get_deleter().token.epoch(), epoch0);

    stale.reset(); // stale epoch → no-op
    EXPECT_EQ(ArenaDtorProbe::destructions.load(), 0);

    auto fresh = make_arena_unique<ArenaDtorProbe>(arena);
    ASSERT_TRUE(fresh.get_deleter().token.alive());
    EXPECT_NE(fresh.get_deleter().token.epoch(), epoch0);
    fresh.reset();
    EXPECT_EQ(ArenaDtorProbe::destructions.load(), 1);
    EXPECT_EQ(arena.live_allocation_count(), 0u);
}


TEST(ArenaTest, ResetRetainCapacityKeepsMappedBlocks)
{
    // Grow a size class past the first Block, then reset — mapped capacity must
    // stay warm (unlike rebuild-reset which destroyed slabs).
    Arena arena;
    std::vector<std::byte*> ptrs;
    ptrs.reserve(512);
    for (int i = 0; i < 512; ++i)
    {
        ptrs.push_back(arena.allocate(32));
        ASSERT_NE(ptrs.back(), nullptr);
    }
    const auto before = arena.stats();
    ASSERT_GT(before.live_allocations, 0u);
    ASSERT_GT(before.retained_mapped_bytes, 0u);

    arena.reset();

    const auto after = arena.stats();
    EXPECT_EQ(after.live_allocations, 0u);
    EXPECT_EQ(after.retained_mapped_bytes, before.retained_mapped_bytes)
        << "retain-capacity reset must keep warm Blocks";
    EXPECT_GE(after.retained_hwm, before.retained_mapped_bytes);

    // Fresh allocs reuse warm capacity; mapped bytes must not need a full rebuild.
    auto* p = arena.allocate(32);
    ASSERT_NE(p, nullptr);
    EXPECT_EQ(arena.live_allocation_count(), 1u);
    EXPECT_EQ(arena.stats().retained_mapped_bytes, before.retained_mapped_bytes);
    arena.deallocate(p);
}


TEST(ArenaTest, ResetBumpsGenerationSoStaleRawFreeFails)
{
    Arena arena;
    std::byte* p = arena.allocate(32);
    ASSERT_NE(p, nullptr);
    arena.reset();
    EXPECT_EQ(arena.live_allocation_count(), 0u);
    // Header still in the warm Block, but generation bumped → fail closed.
    EXPECT_THROW(arena.deallocate(p), std::invalid_argument);
}


TEST(ArenaTest, RejectsOversizedWithoutSlabProxy)
{
    Arena arena;
    // Just over ladder max for default alignment must throw (no Proxy).
    const std::size_t over = maxSizeClassUserBytes() + 1;
    EXPECT_THROW(arena.allocate(over), std::out_of_range);
    // At the cap still succeeds; Pool would still accept larger via Proxy.
    auto* ok = arena.allocate(maxSizeClassUserBytes());
    ASSERT_NE(ok, nullptr);
    arena.deallocate(ok);
    Pool pool;
    std::byte* pool_over = nullptr;
    EXPECT_NO_THROW(pool_over = pool.allocate(over));
    ASSERT_NE(pool_over, nullptr);
    pool.deallocate(pool_over);
}


TEST(ArenaTest, ResetRetainCapacityFasterThanReconstruct)
{
    // Soft CI smoke vs construct/destroy (not a calibrated SLA). Always log
    // numbers for review; primary correctness is KeepMappedBlocks.
    constexpr int kWarm = 256;
    constexpr int kIters = 200;

    auto grow = [](Arena& a) {
        for (int i = 0; i < kWarm; ++i)
        {
            (void)a.allocate(64);
        }
    };

    Arena retain;
    grow(retain);
    const auto t0 = std::chrono::steady_clock::now();
    for (int i = 0; i < kIters; ++i)
    {
        grow(retain);
        retain.reset();
    }
    const auto retain_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
                               std::chrono::steady_clock::now() - t0)
                               .count();

    const auto t1 = std::chrono::steady_clock::now();
    for (int i = 0; i < kIters; ++i)
    {
        Arena rebuilt;
        grow(rebuilt);
    }
    const auto rebuild_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
                                std::chrono::steady_clock::now() - t1)
                                .count();

    const double ratio =
        rebuild_ns > 0 ? static_cast<double>(retain_ns) / static_cast<double>(rebuild_ns)
                       : 0.0;
    RecordProperty("retain_ns", retain_ns);
    RecordProperty("rebuild_ns", rebuild_ns);
    RecordProperty("retain_over_rebuild", ratio);
    std::cout << "[Arena reset bench] retain_ns=" << retain_ns
              << " rebuild_ns=" << rebuild_ns << " ratio=" << ratio << '\n';

    // Soft expectation: retain path should not be dramatically slower.
    EXPECT_LT(retain_ns, rebuild_ns * 4)
        << "retain_ns=" << retain_ns << " rebuild_ns=" << rebuild_ns;
}


TEST(ArenaTest, DisposeSharedPtrSkipsTypedDestructor)
{
    ArenaDtorProbe::destructions = 0;
    std::shared_ptr<ArenaDtorProbe> ptr;
    {
        Arena arena;
        ptr = make_arena_shared<ArenaDtorProbe>(arena);
        ASSERT_NE(ptr.get(), nullptr);
        EXPECT_EQ(arena.live_allocation_count(), 1u);
    }
    EXPECT_EQ(ArenaDtorProbe::destructions.load(), 0);
    ptr.reset();
    EXPECT_EQ(ArenaDtorProbe::destructions.load(), 0);
}


TEST(ArenaTest, DisposeSharedPtrDeallocateNoops)
{
    std::shared_ptr<int> ptr;
    {
        Arena arena;
        ptr = make_arena_shared<int>(arena, 7);
        ASSERT_NE(ptr.get(), nullptr);
        EXPECT_EQ(*ptr, 7);
        EXPECT_EQ(arena.live_allocation_count(), 1u);
    }
    ptr.reset(); // ~int trivial; ArenaDeleter sees !alive → no-op
}


TEST(ArenaTest, MultiArenaIndependentDispose)
{
    ArenaDtorProbe::destructions = 0;
    unique_arena_ptr<ArenaDtorProbe> a_ptr;
    unique_arena_ptr<ArenaDtorProbe> b_ptr;
    {
        Arena a;
        Arena b;
        a_ptr = make_arena_unique<ArenaDtorProbe>(a);
        b_ptr = make_arena_unique<ArenaDtorProbe>(b);
        a.dispose();
        EXPECT_FALSE(a_ptr.get_deleter().token.alive());
        EXPECT_TRUE(b_ptr.get_deleter().token.alive());
    }
    a_ptr.reset();
    b_ptr.reset();
    EXPECT_EQ(ArenaDtorProbe::destructions.load(), 0);
}


TEST(ArenaTest, LockPolicyParityWithPool)
{
    Arena arena_default;
    Pool pool_default;
    EXPECT_EQ(arena_default.lockPolicyName(), pool_default.lockPolicyName());
    EXPECT_EQ(arena_default.isThreadSafe(), pool_default.isThreadSafe());

    Arena arena_null(std::in_place_type<mlvlib::NullLock>);
    Pool pool_null(std::in_place_type<mlvlib::NullLock>);
    EXPECT_EQ(arena_null.lockPolicyName(), pool_null.lockPolicyName());
    EXPECT_FALSE(arena_null.isThreadSafe());
}


TEST(ArenaTest, MakeArenaSharedArrayAndFill)
{
    Arena arena;
    auto arr = make_arena_shared<int[]>(arena, 4);
    ASSERT_NE(arr.get(), nullptr);
    EXPECT_EQ(arena.live_allocation_count(), 1u);
    arr[0] = 1;
    arr[3] = 4;
    arr.reset();
    EXPECT_EQ(arena.live_allocation_count(), 0u);

    auto filled = make_arena_shared<int[]>(arena, 3, 7);
    ASSERT_NE(filled.get(), nullptr);
    EXPECT_EQ(filled[0], 7);
    EXPECT_EQ(filled[1], 7);
    EXPECT_EQ(filled[2], 7);
    filled.reset();
    EXPECT_EQ(arena.live_allocation_count(), 0u);
}


TEST(ArenaTest, ArrayFactoriesRejectOverflowingCounts)
{
    Arena arena;
    const std::size_t too_many =
        std::numeric_limits<std::size_t>::max() / sizeof(int) + 1;

    EXPECT_THROW((void)make_arena_unique<int[]>(arena, too_many),
                 std::bad_array_new_length);
    EXPECT_THROW((void)make_arena_shared<int[]>(arena, too_many),
                 std::bad_array_new_length);
    EXPECT_THROW((void)make_arena_shared<int[]>(arena, too_many, 0),
                 std::bad_array_new_length);
    EXPECT_EQ(arena.live_allocation_count(), 0u);
}


TEST(ArenaTest, MakeArenaSharedCtorThrowReturnsSlot)
{
    struct ThrowOnConstruct
    {
        ThrowOnConstruct() { throw std::runtime_error("ThrowOnConstruct"); }
    };

    Arena arena;
    EXPECT_THROW((void)make_arena_shared<ThrowOnConstruct>(arena),
                 std::runtime_error);
    EXPECT_EQ(arena.live_allocation_count(), 0u);
    auto* p = arena.allocate(sizeof(int), alignof(int));
    ASSERT_NE(p, nullptr);
    arena.deallocate(p);
}


TEST(ArenaTest, MakeArenaSharedControlBlockThrowFreesOnce)
{
    Arena arena;
    // Warm a size-class Block so the later factory does not grow storage
    // before the shared_ptr control block.
    auto* warm = arena.allocate(sizeof(int), alignof(int));
    ASSERT_NE(warm, nullptr);
    arena.deallocate(warm);

    detail::arm_arena_test_failure(detail::ArenaTestFailPoint::shared_control_block);
    EXPECT_THROW((void)make_arena_shared<int>(arena, 7), std::bad_alloc);
    detail::clear_arena_test_failure();

    EXPECT_EQ(arena.live_allocation_count(), 0u);
    auto again = make_arena_shared<int>(arena, 9);
    ASSERT_NE(again.get(), nullptr);
    EXPECT_EQ(*again, 9);
    again.reset();
    EXPECT_EQ(arena.live_allocation_count(), 0u);
}


TEST(ArenaTest, ConstructorReleasesControlBlockIfEngineThrows)
{
    detail::arm_arena_test_failure(detail::ArenaTestFailPoint::engine_construct);
    EXPECT_THROW((void)Arena{}, std::bad_alloc);
    detail::clear_arena_test_failure();

    Arena arena;
    auto* item = arena.allocate(16);
    ASSERT_NE(item, nullptr);
    arena.deallocate(item);
}


TEST(ArenaTest, ResetLiveHwmIgnoresAbandonedAllocations)
{
    ASSERT_TRUE(kPoolCountersEnabled);
    Arena arena;
    const auto* first = arena.allocate(16);
    ASSERT_NE(first, nullptr);
    EXPECT_EQ(arena.stats().live_hwm, 1u);
    EXPECT_EQ(arena.stats().alloc_ok, 1u);
    EXPECT_EQ(arena.stats().free_ok, 0u);

    arena.reset();
    EXPECT_EQ(arena.live_allocation_count(), 0u);
    ArenaStats after_reset = arena.stats();
    EXPECT_EQ(after_reset.alloc_ok, 1u);
    EXPECT_EQ(after_reset.free_ok, 0u);
    EXPECT_EQ(after_reset.live_hwm, 1u);

    auto* second = arena.allocate(16);
    ASSERT_NE(second, nullptr);
    ArenaStats after_second = arena.stats();
    EXPECT_EQ(after_second.live_allocations, 1u);
    EXPECT_EQ(after_second.alloc_ok, 2u);
    EXPECT_EQ(after_second.free_ok, 0u);
    EXPECT_EQ(after_second.live_hwm, 1u);
    arena.deallocate(second);
}


TEST(ArenaTest, WrongDomainOversizedPoolFreeRestoresHeader)
{
    Pool pool;
    Arena arena;
    const std::size_t over = maxSizeClassUserBytes() + 1;
    std::byte* p = pool.allocate(over);
    ASSERT_NE(p, nullptr);
    EXPECT_EQ(pool.live_allocation_count(), 1u);

    EXPECT_FALSE(arena.try_deallocate(p));
    EXPECT_EQ(pool.live_allocation_count(), 1u);
    EXPECT_NO_THROW(pool.deallocate(p));
    EXPECT_EQ(pool.live_allocation_count(), 0u);
}


TEST(ArenaTest, ArenaAllocatorOversizeThrowsBadAlloc)
{
    Arena arena;
    ArenaAllocator<int> alloc(arena);
    const std::size_t over_elems =
        maxSizeClassUserBytes(alignof(int)) / sizeof(int) + 1;
    EXPECT_THROW((void)alloc.allocate(over_elems), std::bad_alloc);
}


TEST(ArenaTest, TypedAlignBelowMinIsClamped)
{
    Arena arena;
    auto c = make_arena_unique<char>(arena, 'x');
    ASSERT_NE(c.get(), nullptr);
    EXPECT_EQ(*c, 'x');
    c.reset();

    ArenaAllocator<char> alloc(arena);
    char* p = alloc.allocate(4);
    ASSERT_NE(p, nullptr);
    alloc.deallocate(p, 4);

    EXPECT_THROW((void)arena.allocate(8, 1), std::invalid_argument);
    EXPECT_THROW((void)arena.allocate(8, 2), std::invalid_argument);
}


TEST(ArenaTest, ArrayUniqueHandleAssignAndSwap)
{
    Arena arena;
    unique_arena_ptr<int[]> empty;
    EXPECT_EQ(empty.get(), nullptr);

    auto x = make_arena_unique<int[]>(arena, 2);
    auto y = make_arena_unique<int[]>(arena, 3);
    ASSERT_NE(x.get(), nullptr);
    ASSERT_NE(y.get(), nullptr);
    x[0] = 10;
    x[1] = 11;
    y[0] = 20;
    y[2] = 22;
    EXPECT_EQ(arena.live_allocation_count(), 2u);

    x = std::move(y);
    EXPECT_EQ(y.get(), nullptr);
    ASSERT_NE(x.get(), nullptr);
    EXPECT_EQ(x[0], 20);
    EXPECT_EQ(x[2], 22);
    EXPECT_EQ(arena.live_allocation_count(), 1u);

    empty.swap(x);
    EXPECT_EQ(x.get(), nullptr);
    ASSERT_NE(empty.get(), nullptr);
    EXPECT_EQ(empty[0], 20);
    EXPECT_EQ(empty[2], 22);
    empty.reset();
    EXPECT_EQ(arena.live_allocation_count(), 0u);
}


TEST(ArenaTest, ArenaAllocatorMixedEquality)
{
    Arena a;
    Arena b;
    ArenaAllocator<int> ai(a);
    ArenaAllocator<long> al(a);
    ArenaAllocator<int> bi(b);
    EXPECT_TRUE(ai == al);
    EXPECT_TRUE(al == ai);
    EXPECT_FALSE(ai != al);
    EXPECT_FALSE(ai == bi);
    EXPECT_TRUE(ai != bi);

    a.reset();
    ArenaAllocator<long> al_after(a);
    EXPECT_FALSE(ai == al_after);
    EXPECT_TRUE(ai != al_after);
}


TEST(ArenaTest, ArenaAllocatorVectorRoundTrip)
{
    Arena arena;
    ArenaAllocator<int> alloc(arena);
    std::vector<int, ArenaAllocator<int>> v(alloc);
    for (int i = 0; i < 50; ++i)
    {
        v.push_back(i);
    }
    ASSERT_EQ(v.size(), 50u);
    EXPECT_EQ(v.front(), 0);
    EXPECT_EQ(v.back(), 49);
    v.clear();
    v.shrink_to_fit();
    EXPECT_EQ(arena.live_allocation_count(), 0u);
}


TEST(ArenaMemoryResourceTest, AllocateDeallocateRoundTrip)
{
    Arena arena;
    ArenaMemoryResource resource(arena);

    // NOLINTNEXTLINE(clang-analyzer-cplusplus.NewDeleteLeaks) — paired deallocate below
    void* p = resource.allocate(128, 8);
    ASSERT_NE(p, nullptr);
    resource.deallocate(p, 128, 8);
}


TEST(ArenaMemoryResourceTest, IsEqualSameControlAndEpoch)
{
    Arena a;
    Arena b;
    ArenaMemoryResource ra(a);
    ArenaMemoryResource ra2(a);
    ArenaMemoryResource rb(b);
    EXPECT_TRUE(ra.is_equal(ra2));
    EXPECT_FALSE(ra.is_equal(rb));

    a.reset();
    ArenaMemoryResource ra_after(a);
    EXPECT_FALSE(ra.is_equal(ra_after)); // epoch bumped
}


TEST(ArenaMemoryResourceTest, PmrVectorBasicUse)
{
    Arena arena;
    ArenaMemoryResource resource(arena);
    std::pmr::vector<int> v{&resource};
    for (int i = 0; i < 100; ++i)
    {
        v.push_back(i);
    }
    ASSERT_EQ(v.size(), 100u);
    EXPECT_EQ(v.front(), 0);
    EXPECT_EQ(v.back(), 99);
    v.clear();
}


// NOLINTBEGIN(clang-analyzer-cplusplus.NewDeleteLeaks)
TEST(ArenaMemoryResourceTest, DisposeAllocateThrowsDeallocateNoops)
{
    void* dangling = nullptr;
    ArenaMemoryResource resource{[&] {
        Arena arena;
        ArenaMemoryResource live(arena);
        dangling = live.allocate(32, 8);
        EXPECT_NE(dangling, nullptr);
        return ArenaMemoryResource(arena.lifetime_token());
    }()};

    EXPECT_THROW((void)resource.allocate(32, 8), std::bad_alloc);
    EXPECT_NO_THROW(resource.deallocate(dangling, 32, 8));
}
// NOLINTEND(clang-analyzer-cplusplus.NewDeleteLeaks)


TEST(ArenaMemoryResourceTest, OversizedMapsToBadAlloc)
{
    Arena arena;
    ArenaMemoryResource resource(arena);
    // Cap is alignment-dependent (default new align is often 16; request is 8).
    constexpr std::size_t align = 8;
    const std::size_t over = maxSizeClassUserBytes(align) + 1;
    EXPECT_THROW((void)resource.allocate(over, align), std::bad_alloc);
}


TEST(PoolTest, MakePoolSharedFromHandle)
{
    auto h = PoolHandle::create();
    auto ptr = make_pool_shared<int>(h, 42);
    ASSERT_NE(ptr.get(), nullptr);
    EXPECT_EQ(*ptr, 42);
    ptr.reset();
    EXPECT_EQ(h.get()->live_allocation_count(), 0u);
}


TEST(PoolTest, TrimReclaimsEmptySizeClassSlabs)
{
    // Why: Pool::trim is the ops path to return peak RSS after load drops.
    // Grow the 32 B size class past one buffer, free everything, then trim
    // back to the eager baseline. Slot count uses selectBlockSize<32>().
    Pool pool;
    const std::size_t before = pool.getAllocatedMemory();

    // allocate(16) → footprint 32 (default 16-byte header) → 32 B class.
    constexpr std::size_t kSlotsPerSlab = selectBlockSize<32>() / 32;
    std::vector<std::byte*> items;
    items.reserve(kSlotsPerSlab + 1);
    for (std::size_t i = 0; i < kSlotsPerSlab + 1; ++i)
    {
        items.push_back(pool.allocate(16));
    }
    EXPECT_GT(pool.getAllocatedMemory(), before);

    for (auto* p : items)
    {
        pool.deallocate(p);
    }
    EXPECT_GT(pool.getAllocatedMemory(), before);
    EXPECT_GE(pool.trim(), 1u);
    EXPECT_EQ(pool.getAllocatedMemory(), before);
    EXPECT_EQ(pool.trim(), 0u);
}


TEST(SlabTest, AvailabilityMapScalesWithLiveSlabs)
{
    // Why: DynBitset must stay tiny vs the old fixed bitset<max_blocks>
    // (~128 KiB when buffers were 4 KiB). Filling one packed buffer + 1 forces
    // a second live slab so we also check the map grows with live count only.
    constexpr std::size_t kLegacyFixedBytes = 128_KB;

    Slab<16> slab(16, /*preallocate_first_block=*/true);
    EXPECT_EQ(slab.getBlockCount(), 1u);
    EXPECT_GT(slab.getAvailabilityMapBytes(), 0u);
    EXPECT_LT(slab.getAvailabilityMapBytes(), kLegacyFixedBytes);
    EXPECT_LE(slab.getAvailabilityMapBytes(), 64u);

    constexpr std::size_t kSlotsPerSlab = selectBlockSize<16>() / 16;
    std::vector<std::byte*> items;
    items.reserve(kSlotsPerSlab + 1);
    for (std::size_t i = 0; i < kSlotsPerSlab; ++i)
    {
        items.push_back(slab.allocateItem(16));
        ASSERT_NE(items.back(), nullptr);
    }
    EXPECT_EQ(slab.getBlockCount(), 1u);
    items.push_back(slab.allocateItem(16));
    EXPECT_EQ(slab.getBlockCount(), 2u);
    EXPECT_LE(slab.getAvailabilityMapBytes(), 64u);

    for (auto* p : items)
    {
        slab.deallocateItem(p);
    }
}


TEST(SlabTest, SelectBlockSizeExactPackAndFloors)
{
    // Why: buffer packing must leave zero unused tail bytes (old fixed 4 KiB
    // buffers wasted up to 6.25% on 384/768) and honor both knobs:
    //   slots = max(kSlabTargetMultiplier, kSlabTargetBytes / ElemSize)
    //   buffer = slots * ElemSize
    // Classes below were the worst historical tails under 4 KiB buffers.
    EXPECT_EQ(selectBlockSize<48>() % 48u, 0u);
    EXPECT_EQ(selectBlockSize<96>() % 96u, 0u);
    EXPECT_EQ(selectBlockSize<192>() % 192u, 0u);
    EXPECT_EQ(selectBlockSize<384>() % 384u, 0u);
    EXPECT_EQ(selectBlockSize<768>() % 768u, 0u);

    // Soft target wins when target/ElemSize > multiplier (may be slightly
    // under kSlabTargetBytes for odd ElemSize — that is intentional exact pack).
    EXPECT_EQ(selectBlockSize<16>(),
              (kSlabTargetBytes / 16) * 16);
    EXPECT_EQ(selectBlockSize<48>(),
              (kSlabTargetBytes / 48) * 48);
    EXPECT_EQ(selectBlockSize<384>(),
              (kSlabTargetBytes / 384) * 384);

    // Hard floor: large classes must not starve at 4 slots (old ElemSize*4);
    // they get exactly kSlabTargetMultiplier slots.
    EXPECT_EQ(selectBlockSize<1_KB>(), kSlabTargetMultiplier * 1_KB);
    EXPECT_EQ(selectBlockSize<4096>(), kSlabTargetMultiplier * 4096u);

    // Slab must publish block bytes matching selectBlockSize for its elem_size.
    Slab<16> s48(48);
    Slab<16> s384(384);
    EXPECT_EQ(s48.getAllocSize(), selectBlockSize<48>());
    EXPECT_EQ(s384.getAllocSize(), selectBlockSize<384>());
    EXPECT_EQ(s48.getAllocSize() / 48u, kSlabTargetBytes / 48u);
    EXPECT_GE(s384.getAllocSize() / 384u, kSlabTargetMultiplier);
}


TEST(SlabTest, CreateSlabs)
{
    // Smoke: getAllocSize/getAllocatedMemory match selectBlockSize for a
    // cross-section of classes, including multiplier-floored large sizes and
    // an odd ElemSize that is not a KiB multiple (KB-multiple assert removed).
    // Pass preallocate_first_block=true so cold engines report one data block.
    {
        Slab<16> slab(64, /*preallocate_first_block=*/true);
        EXPECT_EQ(slab.getElemSize(), 64u);
        EXPECT_EQ(slab.getAllocSize(), selectBlockSize<64>());
        EXPECT_EQ(slab.getAllocatedMemory(), selectBlockSize<64>());
        EXPECT_EQ(slab.getAllocSize() % 64u, 0u);
    }

    {
        Slab<16> slab(128, /*preallocate_first_block=*/true);
        EXPECT_EQ(slab.getElemSize(), 128u);
        EXPECT_EQ(slab.getAllocSize(), selectBlockSize<128>());
        EXPECT_EQ(slab.getAllocatedMemory(), selectBlockSize<128>());
    }

    {
        Slab<16> slab(1_KB, /*preallocate_first_block=*/true);
        EXPECT_EQ(slab.getElemSize(), 1_KB);
        EXPECT_EQ(slab.getAllocSize(), selectBlockSize<1_KB>());
        EXPECT_EQ(slab.getAllocatedMemory(), selectBlockSize<1_KB>());
        EXPECT_EQ(slab.getAllocSize(), kSlabTargetMultiplier * 1_KB);
    }

    {
        Slab<16> slab(2_KB, /*preallocate_first_block=*/true);
        EXPECT_EQ(slab.getElemSize(), 2_KB);
        EXPECT_EQ(slab.getAllocSize(), selectBlockSize<2_KB>());
        EXPECT_EQ(slab.getAllocatedMemory(), selectBlockSize<2_KB>());
        EXPECT_EQ(slab.getAllocSize(), kSlabTargetMultiplier * 2_KB);
    }

    {
        Slab<16> slab(16_KB, /*preallocate_first_block=*/true);
        EXPECT_EQ(slab.getElemSize(), 16_KB);
        EXPECT_EQ(slab.getAllocSize(), selectBlockSize<16_KB>());
        EXPECT_EQ(slab.getAllocatedMemory(), selectBlockSize<16_KB>());
        EXPECT_EQ(slab.getAllocSize(), kSlabTargetMultiplier * 16_KB);
    }

    {
        Slab<16> slab(12336, /*preallocate_first_block=*/true);
        EXPECT_EQ(slab.getElemSize(), 12336u);
        EXPECT_EQ(slab.getAllocSize(), selectBlockSize<12336>());
        EXPECT_EQ(slab.getAllocatedMemory(), selectBlockSize<12336>());
        EXPECT_EQ(slab.getAllocSize() % 12336u, 0u);
    }

}


TEST(SlabTest, ZeroBlockEngineGrowsOnFirstAlloc)
{
    // Why: Pool leaves large / high-align engines empty until first use.
    // allocateItem must create the first data block without a prior warm map.
    Slab<16> slab(512, /*preallocate_first_block=*/false);
    EXPECT_EQ(slab.getBlockCount(), 0u);
    EXPECT_EQ(slab.getAllocatedMemory(), 0u);

    auto p = slab.allocateItem(512);
    ASSERT_NE(p, nullptr);
    EXPECT_EQ(slab.getBlockCount(), 1u);
    EXPECT_EQ(slab.getAllocatedMemory(), selectBlockSize<512>());

    slab.deallocateItem(p);
    EXPECT_EQ(slab.getBlockCount(), 1u); // monotonic until reclaim
    EXPECT_EQ(slab.reclaimEmptyBlocks(/*keep_min=*/1), 0u);
    EXPECT_EQ(slab.getBlockCount(), 1u);
}


TEST(PoolTest, ColdRetainedMatchesPreallocatePolicy)
{
    // Why: default policy warms alignment-class-16 classes with ElemSize <= 256 only;
    // larger alignment-class-16 rungs and all 32/64 engines start with zero data blocks.
    // Guarding the knobs documents the contract for -D overrides.
    EXPECT_TRUE(shouldPreallocateFirstBlock(256, 16));
    EXPECT_FALSE(shouldPreallocateFirstBlock(384, 16));
    EXPECT_FALSE(shouldPreallocateFirstBlock(32, 32));
    EXPECT_FALSE(shouldPreallocateFirstBlock(64, 64));
    EXPECT_EQ(kPreallocateMaxElemSize, 256u);
    EXPECT_EQ(kPreallocateMaxAlignment, 16u);

    constexpr std::size_t expected =
        selectBlockSize<16>() + selectBlockSize<32>() + selectBlockSize<48>() +
        selectBlockSize<64>() + selectBlockSize<96>() + selectBlockSize<128>() +
        selectBlockSize<192>() + selectBlockSize<256>();

    Pool pool;
    EXPECT_EQ(pool.getAllocatedMemory(), expected);

    // Touch a cold large alignment-class-16 class and a high-align class; both grow on demand.
    auto* large = pool.allocate(400); // footprint 408 → 512B alignment class 16
    ASSERT_NE(large, nullptr);
    EXPECT_GT(pool.getAllocatedMemory(), expected);
    pool.deallocate(large);

    auto* hi = pool.allocate(16, 32);
    ASSERT_NE(hi, nullptr);
    EXPECT_EQ(reinterpret_cast<std::uintptr_t>(hi) % 32, 0u);
    pool.deallocate(hi);
}


TEST(SlabTest, AllocateItems)
{
    // Why: growth must happen only after a buffer is full, and retained empty
    // buffers stay mapped until trim/reclaim (monotonic). Drive fills from
    // selectBlockSize so expectations track packing knobs.
    Slab<16> slab(128, /*preallocate_first_block=*/true);

    constexpr std::size_t kBuf = selectBlockSize<128>();
    constexpr std::size_t kSlots = kBuf / 128;
    EXPECT_EQ(slab.getAllocatedMemory(), kBuf);
    EXPECT_EQ(slab.getBlockCount(), 1u);

    std::vector<std::byte*> items;
    items.reserve(2 * kSlots + 1);
    for (std::size_t i = 0; i < kSlots; ++i)
    {
        auto p = slab.allocateItem(120);
        EXPECT_NE(p, nullptr);
        items.push_back(p);
    }
    EXPECT_EQ(slab.getBlockCount(), 1u);

    // One past capacity → second buffer.
    items.push_back(slab.allocateItem(120));
    EXPECT_EQ(slab.getBlockCount(), 2u);
    EXPECT_EQ(slab.getAllocatedMemory(), 2 * kBuf);

    for (std::size_t i = 1; i < kSlots; ++i)
    {
        items.push_back(slab.allocateItem(120));
    }
    EXPECT_EQ(slab.getBlockCount(), 2u);

    items.push_back(slab.allocateItem(120));
    EXPECT_EQ(slab.getBlockCount(), 3u);
    EXPECT_EQ(slab.getAllocatedMemory(), 3 * kBuf);

    for (auto* p : items)
    {
        slab.deallocateItem(p);
    }

    // Reuse retained buffers (monotonic growth until trim).
    for (std::size_t i = 0; i < 2 * kSlots + 1; ++i)
    {
        EXPECT_NE(slab.allocateItem(120), nullptr);
    }
    EXPECT_EQ(slab.getAllocatedMemory(), 3 * kBuf);
}


TEST(SlabTest, DeallocateInvalidItem)
{
    Slab<16> slab(256);

    auto item1 = slab.allocateItem(200);
    EXPECT_NE(item1, nullptr);

    // invalid pointer (not from this slab)
    std::byte* invalid_item = reinterpret_cast<std::byte*>(std::malloc(256));
    EXPECT_THROW(slab.deallocateItem(invalid_item), std::invalid_argument);
    std::free(invalid_item);

    // Interior pointer into a live slot must not clear that (or any) bit.
    EXPECT_THROW(slab.deallocateItem(item1 + 1), std::invalid_argument);
    EXPECT_THROW(slab.deallocateItem(item1 + 128), std::invalid_argument);

    // Valid free still works after rejected interior frees.
    slab.deallocateItem(item1);

    // double free
    EXPECT_THROW(slab.deallocateItem(item1), std::invalid_argument);
}


// Size limits must throw in all build types (not only DEBUG via runtime_assert).
TEST(SlabTest, AllocateOversizedThrows)
{
    Slab<16> slab(128);
    EXPECT_THROW(slab.allocateItem(129), std::invalid_argument);
    EXPECT_NO_THROW(slab.allocateItem(128));
}


TEST(SlabProxyTest, SizeLimitsThrow)
{
    SlabProxy proxy;
    // Must be strictly greater than 1_KB; 1_KB itself is not a large allocation.
    EXPECT_THROW(proxy.allocateItem(1_KB), std::invalid_argument);
    EXPECT_NO_THROW({
        auto p = proxy.allocateItem(1_KB + 1);
        proxy.deallocateItem(p);
    });
    EXPECT_THROW(proxy.allocateItem(kMaxAllocationBytes + 1), std::out_of_range);
}


TEST(SlabTest, Alignment)
{
    Slab<16> slab(64);

    std::vector<std::byte*> items;
    for (int i = 0; i < 10; ++i)
    {
        auto item = slab.allocateItem(60);
        EXPECT_NE(item.ptr, nullptr);
        EXPECT_EQ(reinterpret_cast<std::uintptr_t>(item.ptr) % 16, 0u); // 16-byte alignment
        items.push_back(item.ptr);
    }

    for (auto it : items)
    {
        slab.deallocateItem(it);
    }
}


TEST(PoolTest, Selector)
{
    Pool pool;

    // Default selectClassIndex(size, kSlabNativeAlignment) ⇒ class 16
    EXPECT_EQ(selectClassIndex(16, kSlabNativeAlignment), 0u);
    EXPECT_EQ(selectClassIndex(32, kSlabNativeAlignment), 1u);
    EXPECT_EQ(selectClassIndex(48, kSlabNativeAlignment), 2u);
    EXPECT_EQ(selectClassIndex(64, kSlabNativeAlignment), 3u);
    EXPECT_EQ(selectClassIndex(96, kSlabNativeAlignment), 4u);
    EXPECT_EQ(selectClassIndex(128, kSlabNativeAlignment), 5u);
    EXPECT_EQ(selectClassIndex(192, kSlabNativeAlignment), 6u);
    EXPECT_EQ(selectClassIndex(256, kSlabNativeAlignment), 7u);
    EXPECT_EQ(selectClassIndex(384, kSlabNativeAlignment), 8u);
    EXPECT_EQ(selectClassIndex(512, kSlabNativeAlignment), 9u);
    EXPECT_EQ(selectClassIndex(768, kSlabNativeAlignment), 10u);
    EXPECT_EQ(selectClassIndex(1024, kSlabNativeAlignment), 11u);
    EXPECT_EQ(selectClassIndex(1500, kSlabNativeAlignment), 12u);
    EXPECT_EQ(selectClassIndex(2000, kSlabNativeAlignment), 13u);
    EXPECT_EQ(selectClassIndex(3000, kSlabNativeAlignment), 14u);
    EXPECT_EQ(selectClassIndex(4000, kSlabNativeAlignment), 15u);
    EXPECT_EQ(selectClassIndex(4096, kSlabNativeAlignment), 15u);
    EXPECT_EQ(selectClassIndex(4097, kSlabNativeAlignment), std::numeric_limits<std::size_t>::max());
    EXPECT_EQ(selectClassIndex(5000, kSlabNativeAlignment), std::numeric_limits<std::size_t>::max());

    EXPECT_EQ(selectClassIndex(1, kSlabNativeAlignment), 0u);
    EXPECT_EQ(selectClassIndex(15, kSlabNativeAlignment), 0u);
    EXPECT_EQ(selectClassIndex(17, kSlabNativeAlignment), 1u);
    EXPECT_EQ(selectClassIndex(31, kSlabNativeAlignment), 1u);
    EXPECT_EQ(selectClassIndex(33, kSlabNativeAlignment), 2u);
    EXPECT_EQ(selectClassIndex(47, kSlabNativeAlignment), 2u);
    EXPECT_EQ(selectClassIndex(49, kSlabNativeAlignment), 3u);
    EXPECT_EQ(selectClassIndex(63, kSlabNativeAlignment), 3u);
    EXPECT_EQ(selectClassIndex(65, kSlabNativeAlignment), 4u);
    EXPECT_EQ(selectClassIndex(95, kSlabNativeAlignment), 4u);
    EXPECT_EQ(selectClassIndex(97, kSlabNativeAlignment), 5u);
    EXPECT_EQ(selectClassIndex(127, kSlabNativeAlignment), 5u);
    EXPECT_EQ(selectClassIndex(129, kSlabNativeAlignment), 6u);
    EXPECT_EQ(selectClassIndex(191, kSlabNativeAlignment), 6u);
    EXPECT_EQ(selectClassIndex(193, kSlabNativeAlignment), 7u);
    EXPECT_EQ(selectClassIndex(255, kSlabNativeAlignment), 7u);
    EXPECT_EQ(selectClassIndex(257, kSlabNativeAlignment), 8u);
    EXPECT_EQ(selectClassIndex(383, kSlabNativeAlignment), 8u);
    EXPECT_EQ(selectClassIndex(385, kSlabNativeAlignment), 9u);
    EXPECT_EQ(selectClassIndex(511, kSlabNativeAlignment), 9u);
    EXPECT_EQ(selectClassIndex(513, kSlabNativeAlignment), 10u);
    EXPECT_EQ(selectClassIndex(767, kSlabNativeAlignment), 10u);
    EXPECT_EQ(selectClassIndex(769, kSlabNativeAlignment), 11u);
    EXPECT_EQ(selectClassIndex(1023, kSlabNativeAlignment), 11u);
    EXPECT_EQ(selectClassIndex(1025, kSlabNativeAlignment), 12u);
    EXPECT_EQ(selectClassIndex(1536, kSlabNativeAlignment), 12u);
    EXPECT_EQ(selectClassIndex(2048, kSlabNativeAlignment), 13u);
    EXPECT_EQ(selectClassIndex(3072, kSlabNativeAlignment), 14u);

    // Align 4/8 map to alignment class 16
    EXPECT_EQ(nativeAlignmentClass(4), 16u);
    EXPECT_EQ(nativeAlignmentClass(8), 16u);
    EXPECT_EQ(nativeAlignmentClass(16), 16u);
    EXPECT_EQ(nativeAlignmentClass(32), 32u);
    EXPECT_EQ(nativeAlignmentClass(64), 64u);
    EXPECT_EQ(nativeAlignmentClass(128), 128u);
    EXPECT_EQ(selectClassIndex(64, nativeAlignmentClass(8)), selectClassIndex(64, kSlabNativeAlignment));
    EXPECT_EQ(selectClassIndex(64, nativeAlignmentClass(4)), selectClassIndex(64, kSlabNativeAlignment));

    EXPECT_EQ(alignmentClassMaxElem(16), 4096u);
    EXPECT_EQ(alignmentClassMaxElem(32), 8192u);
    EXPECT_EQ(alignmentClassMaxElem(64), 16384u);
    EXPECT_EQ(alignmentClassMaxElem(128), 24576u);

    // Explicit alignment-class-32 ladder (incl. denser top)
    EXPECT_EQ(selectClassIndex(32, 32), 0u);
    EXPECT_EQ(selectClassIndex(96, 32), 2u);
    EXPECT_EQ(selectClassIndex(1024, 32), 9u);
    EXPECT_EQ(selectClassIndex(1536, 32), 10u);
    EXPECT_EQ(selectClassIndex(2048, 32), 11u);
    EXPECT_EQ(selectClassIndex(2049, 32), 12u);
    EXPECT_EQ(selectClassIndex(8192, 32), 15u);
    EXPECT_EQ(selectClassIndex(8193, 32), std::numeric_limits<std::size_t>::max());

    // Explicit alignment-class-64 ladder
    EXPECT_EQ(selectClassIndex(64, 64), 0u);
    EXPECT_EQ(selectClassIndex(1024, 64), 7u);
    EXPECT_EQ(selectClassIndex(1536, 64), 8u);
    EXPECT_EQ(selectClassIndex(2048, 64), 9u);
    EXPECT_EQ(selectClassIndex(3072, 64), 10u);
    EXPECT_EQ(selectClassIndex(4096, 64), 11u);
    EXPECT_EQ(selectClassIndex(4097, 64), 12u);
    EXPECT_EQ(selectClassIndex(16384, 64), 15u);
    EXPECT_EQ(selectClassIndex(16385, 64), std::numeric_limits<std::size_t>::max());

    // Explicit alignment-class-128 ladder (15 rungs, max 24576)
    EXPECT_EQ(selectClassIndex(128, 128), 0u);
    EXPECT_EQ(selectClassIndex(192, 128), 1u);
    EXPECT_EQ(selectClassIndex(1024, 128), 5u);
    EXPECT_EQ(selectClassIndex(24576, 128), 14u);
    EXPECT_EQ(selectClassIndex(24577, 128), std::numeric_limits<std::size_t>::max());
    EXPECT_EQ(selectClassIndex(32768, 128), std::numeric_limits<std::size_t>::max());
}


TEST(PoolTest, DeallocateValidatesHeader)
{
    Pool pool;

    auto* p = pool.allocate(64);
    ASSERT_NE(p, nullptr);

    // Corrupt magic at user − 6
    auto* live = pool.allocate(32);
    ASSERT_NE(live, nullptr);
    *(live - 6) = std::byte{0};
    EXPECT_THROW(pool.deallocate(live), std::invalid_argument);
    EXPECT_FALSE(pool.try_deallocate(live));

    // Corrupt header_size at user − 5 (keep magic intact on a fresh block)
    auto* live2 = pool.allocate(32);
    ASSERT_NE(live2, nullptr);
    *(live2 - 5) = std::byte{7};
    EXPECT_THROW(pool.deallocate(live2), std::invalid_argument);
    EXPECT_FALSE(pool.try_deallocate(live2));

    // Non-pool pointer
    std::byte stack_buf[64]{};
    EXPECT_THROW(pool.deallocate(stack_buf + 16), std::invalid_argument);
    EXPECT_FALSE(pool.try_deallocate(stack_buf + 16));

    // Double free at Pool layer (magic cleared on first free)
    pool.deallocate(p);
    EXPECT_THROW(pool.deallocate(p), std::invalid_argument);
    EXPECT_FALSE(pool.try_deallocate(p));
}


// Must pass under NDEBUG: interior user pointers are rejected via exceptions /
// try_deallocate false, not debug-only asserts.
TEST(PoolTest, DeallocateRejectsInteriorPointer)
{
    Pool pool;
    auto* p = pool.allocate(64);
    ASSERT_NE(p, nullptr);

    EXPECT_THROW(pool.deallocate(p + 1), std::invalid_argument);
    EXPECT_FALSE(pool.try_deallocate(p + 1));
    EXPECT_THROW(pool.deallocate(p + 32), std::invalid_argument);
    EXPECT_FALSE(pool.try_deallocate(p + 32));

    // Exact user pointer still frees cleanly after rejected interiors.
    EXPECT_NO_THROW(pool.deallocate(p));
}


// Forged header with plausible magic/size but a base that is not
// alignment-class-aligned must fail closed before freemap work.
TEST(PoolTest, DeallocateRejectsMisalignedBase)
{
    Pool pool;
    alignas(16) std::byte buf[64]{};
    // Fake user at buf+24 → recovered base buf+8 is only 8-aligned, not
    // 16-aligned for header_size 16.
    std::byte* fake_user = buf + 24;

    auto* real = pool.allocate(16);
    ASSERT_NE(real, nullptr);
    const auto magic = *reinterpret_cast<std::uint8_t*>(real - 6);
    pool.deallocate(real);

    *reinterpret_cast<std::uint32_t*>(fake_user - 4) = 32; // alloc_size
    *reinterpret_cast<std::uint8_t*>(fake_user - 5) =
        encodeHeaderSizeTag(16); // literal physical width
    *reinterpret_cast<std::uint8_t*>(fake_user - 6) = magic;

    EXPECT_FALSE(pool.try_deallocate(fake_user));
    EXPECT_THROW(pool.deallocate(fake_user), std::invalid_argument);
}


// Default align writes (block_index, slot_index, class_index, block_generation) hints; free consumes them.
TEST(PoolTest, HeaderRoutingHintsRoundTrip)
{
    Pool pool;
    auto* p = pool.allocate(16);
    ASSERT_NE(p, nullptr);
    EXPECT_EQ(*reinterpret_cast<std::uint8_t*>(p - 5), encodeHeaderSizeTag(16));
    const auto hint_block = *reinterpret_cast<std::uint32_t*>(p - 16);
    const auto hint_slot = *reinterpret_cast<std::uint16_t*>(p - 12);
    const auto hint_class = *reinterpret_cast<std::uint16_t*>(p - 10);
    const auto hint_gen = *reinterpret_cast<std::uint16_t*>(p - 8);
    EXPECT_NE(hint_block, kInvalidBlockIndex);
    EXPECT_LT(hint_slot, 65535u);
    // 16B payload + 16B header = 32B -> kLadder16[1].
    EXPECT_EQ(hint_class, 1u);
    EXPECT_NE(hint_gen, 0u);
    EXPECT_NO_THROW(pool.deallocate(p));

    // Large allocations (> 4096B for align 16) encode kHeaderLargeClassIndex.
    auto* large_p = pool.allocate(8192);
    ASSERT_NE(large_p, nullptr);
    EXPECT_EQ(*reinterpret_cast<std::uint16_t*>(large_p - 10), kHeaderLargeClassIndex);
    EXPECT_NO_THROW(pool.deallocate(large_p));
}


TEST(PoolTest, DeallocateRejectsForgedClassIndex)
{
    Pool pool;
    auto* p = pool.allocate(16);
    ASSERT_NE(p, nullptr);

    const auto good_class = *reinterpret_cast<std::uint16_t*>(p - 10);
    EXPECT_EQ(good_class, 1u);

    // Out-of-range class_index is rejected at header decode without clearing magic.
    *reinterpret_cast<std::uint16_t*>(p - 10) = 99u;
    EXPECT_FALSE(pool.try_deallocate(p));
    EXPECT_EQ(*reinterpret_cast<std::uint8_t*>(p - 6), kAllocMagic);

    // Valid-range wrong class_index is rejected by the wrong slab and restores header.
    *reinterpret_cast<std::uint16_t*>(p - 10) = 0u;
    EXPECT_FALSE(pool.try_deallocate(p));
    EXPECT_EQ(*reinterpret_cast<std::uint8_t*>(p - 6), kAllocMagic);

    // Restoring the real class_index succeeds cleanly.
    *reinterpret_cast<std::uint16_t*>(p - 10) = good_class;
    EXPECT_NO_THROW(pool.deallocate(p));
}


TEST(PoolTest, DeallocateRejectsStaleBlockHint)
{
    Pool pool;
    auto* p = pool.allocate(16);
    ASSERT_NE(p, nullptr);

    const auto good_gen = *reinterpret_cast<std::uint16_t*>(p - 8);
    *reinterpret_cast<std::uint16_t*>(p - 8) =
        static_cast<std::uint16_t>(good_gen + 1);
    EXPECT_FALSE(pool.try_deallocate(p));

    // Failed free restores magic + the (still corrupted) hints we passed in.
    EXPECT_NE(*reinterpret_cast<std::uint8_t*>(p - 6), 0);
    EXPECT_EQ(*reinterpret_cast<std::uint16_t*>(p - 8),
              static_cast<std::uint16_t>(good_gen + 1));
    *reinterpret_cast<std::uint16_t*>(p - 8) = good_gen;
    EXPECT_NO_THROW(pool.deallocate(p));
}


TEST(PoolTest, DeallocateRejectsForgedBlockIndex)
{
    Pool pool;
    auto* p = pool.allocate(16);
    ASSERT_NE(p, nullptr);

    const auto good_block = *reinterpret_cast<std::uint32_t*>(p - 16);
    *reinterpret_cast<std::uint32_t*>(p - 16) = good_block + 42u;
    EXPECT_FALSE(pool.try_deallocate(p));

    *reinterpret_cast<std::uint32_t*>(p - 16) = good_block;
    EXPECT_NO_THROW(pool.deallocate(p));
}


TEST(PoolTest, DeallocateRejectsForgedSlotIndex)
{
    Pool pool;
    auto* p = pool.allocate(16);
    ASSERT_NE(p, nullptr);

    const auto good_slot = *reinterpret_cast<std::uint16_t*>(p - 12);
    *reinterpret_cast<std::uint16_t*>(p - 12) =
        static_cast<std::uint16_t>(good_slot + 1);
    EXPECT_FALSE(pool.try_deallocate(p));

    *reinterpret_cast<std::uint16_t*>(p - 12) = good_slot;
    EXPECT_NO_THROW(pool.deallocate(p));
}


TEST(PoolTest, DeallocateRejectsInconsistentRoutingHint)
{
    Pool pool;
    auto* p = pool.allocate(16);
    ASSERT_NE(p, nullptr);

    const auto good_block = *reinterpret_cast<std::uint32_t*>(p - 16);
    const auto good_gen = *reinterpret_cast<std::uint16_t*>(p - 8);

    // Non-zero gen with invalid block_index must fail closed.
    *reinterpret_cast<std::uint32_t*>(p - 16) = kInvalidBlockIndex;
    EXPECT_FALSE(pool.try_deallocate(p));
    *reinterpret_cast<std::uint32_t*>(p - 16) = good_block;

    // Valid block_index with zero gen must fail closed.
    *reinterpret_cast<std::uint16_t*>(p - 8) = 0;
    EXPECT_FALSE(pool.try_deallocate(p));
    *reinterpret_cast<std::uint16_t*>(p - 8) = good_gen;

    EXPECT_NO_THROW(pool.deallocate(p));
}


TEST(PoolTest, Align8CompactRoutingHintsRoundTrip)
{
    Pool pool;
    // 8-byte request with align=8 has alloc_size=16 -> kLadder16[0] (zero footprint growth).
    auto* tiny = pool.allocate(8, 8);
    ASSERT_NE(tiny, nullptr);
    EXPECT_EQ(*reinterpret_cast<std::uint8_t*>(tiny - 5),
              static_cast<std::uint8_t>(kCompactHeader8Flag));
    EXPECT_NE(*reinterpret_cast<std::uint16_t*>(tiny - 8), 0u);
    EXPECT_NO_THROW(pool.deallocate(tiny));

    // align=4 also uses compact 8-byte header in slabs16.
    auto* a4 = pool.allocate(4, 4);
    ASSERT_NE(a4, nullptr);
    EXPECT_EQ(*reinterpret_cast<std::uint8_t*>(a4 - 5),
              static_cast<std::uint8_t>(kCompactHeader8Flag));
    EXPECT_NO_THROW(pool.deallocate(a4));

    // Grow across multiple Blocks (16 + 8 = 24 -> kLadder16[1] = 32, 256 slots/Block),
    // free via compact O(1) hints, trim empty Blocks, then refill and verify bumped gen.
    std::vector<std::byte*> ptrs;
    ptrs.reserve(600);
    for (int i = 0; i < 600; ++i)
    {
        auto* p = pool.allocate(16, 8);
        ASSERT_NE(p, nullptr);
        EXPECT_EQ(*reinterpret_cast<std::uint8_t*>(p - 5),
                  static_cast<std::uint8_t>(kCompactHeader8Flag | 1u));
        const auto packed = *reinterpret_cast<std::uint32_t*>(p - 4);
        const auto blk_idx = packed >> kCompactHeader8SlotBits;
        const auto slot_idx = packed & kCompactHeader8SlotMask;
        EXPECT_LT(blk_idx, kCompactHeader8MaxBlocks);
        EXPECT_LT(slot_idx, 256u);
        EXPECT_NE(*reinterpret_cast<std::uint16_t*>(p - 8), 0u);
        ptrs.push_back(p);
    }
    for (auto* p : ptrs)
    {
        EXPECT_NO_THROW(pool.deallocate(p));
    }
    EXPECT_GT(pool.trim(1), 0u);

    // Refill after trim to verify compact header carries bumped generation cleanly.
    ptrs.clear();
    for (int i = 0; i < 600; ++i)
    {
        auto* p = pool.allocate(16, 8);
        ASSERT_NE(p, nullptr);
        ptrs.push_back(p);
    }
    for (auto* p : ptrs)
    {
        EXPECT_NO_THROW(pool.deallocate(p));
    }

    // Large align=8 (> kLadder16 max 4096) falls back cleanly to standard width 8.
    auto* large = pool.allocate(8192, 8);
    ASSERT_NE(large, nullptr);
    EXPECT_EQ(*reinterpret_cast<std::uint8_t*>(large - 5), encodeHeaderSizeTag(8));
    EXPECT_NO_THROW(pool.deallocate(large));
}


TEST(PoolTest, Align8CompactDeallocateRejectsForgedHeader)
{
    Pool pool;
    auto* p = pool.allocate(16, 8);
    ASSERT_NE(p, nullptr);

    const auto good_tag = *reinterpret_cast<std::uint8_t*>(p - 5);
    const auto good_gen = *reinterpret_cast<std::uint16_t*>(p - 8);
    const auto good_packed = *reinterpret_cast<std::uint32_t*>(p - 4);

    // Stale generation must fail closed and restore header.
    *reinterpret_cast<std::uint16_t*>(p - 8) =
        static_cast<std::uint16_t>(good_gen + 1u);
    EXPECT_FALSE(pool.try_deallocate(p));
    EXPECT_EQ(*reinterpret_cast<std::uint8_t*>(p - 6), kAllocMagic);
    EXPECT_EQ(*reinterpret_cast<std::uint16_t*>(p - 8),
              static_cast<std::uint16_t>(good_gen + 1u));
    *reinterpret_cast<std::uint16_t*>(p - 8) = good_gen;

    // Zero generation must fail closed (inconsistent hint).
    *reinterpret_cast<std::uint16_t*>(p - 8) = 0;
    EXPECT_FALSE(pool.try_deallocate(p));
    *reinterpret_cast<std::uint16_t*>(p - 8) = good_gen;

    // Forged block_index must fail closed.
    *reinterpret_cast<std::uint32_t*>(p - 4) =
        good_packed + (42u << kCompactHeader8SlotBits);
    EXPECT_FALSE(pool.try_deallocate(p));
    EXPECT_EQ(*reinterpret_cast<std::uint32_t*>(p - 4),
              good_packed + (42u << kCompactHeader8SlotBits));
    *reinterpret_cast<std::uint32_t*>(p - 4) = good_packed;

    // Forged slot_index must fail closed.
    *reinterpret_cast<std::uint32_t*>(p - 4) = good_packed ^ 1u;
    EXPECT_FALSE(pool.try_deallocate(p));
    *reinterpret_cast<std::uint32_t*>(p - 4) = good_packed;

    // Forged class_index pointing to a different slabs16 rung must fail closed.
    *reinterpret_cast<std::uint8_t*>(p - 5) =
        static_cast<std::uint8_t>(kCompactHeader8Flag);
    EXPECT_FALSE(pool.try_deallocate(p));
    *reinterpret_cast<std::uint8_t*>(p - 5) = good_tag;

    // Valid free succeeds, and immediate double-free fails closed.
    EXPECT_TRUE(pool.try_deallocate(p));
    EXPECT_FALSE(pool.try_deallocate(p));
}


TEST(PoolAllocatorTest, AllocateAfterPoolDeathThrows)
{
    PoolLifetimeToken token;
    {
        Pool pool;
        token = pool.lifetime_token();
        PoolAllocator<int> live(pool);
        int* p = live.allocate(1);
        ASSERT_NE(p, nullptr);
        live.deallocate(p, 1);
    }
    PoolAllocator<int> dead(token);
    EXPECT_EQ(dead.pool(), nullptr);
    EXPECT_THROW((void)dead.allocate(1), std::bad_alloc);
}


TEST(PoolDeathTest, AllocatorDeallocateFromDeadTokenAborts)
{
    EXPECT_DEATH(
        {
            PoolLifetimeToken token;
            {
                Pool pool;
                token = pool.lifetime_token();
            }
            PoolAllocator<int> dead(token);
            alignas(alignof(int)) int dummy{};
            dead.deallocate(&dummy, 1);
        },
        "Pool misuse");
}


TEST(PoolDeathTest, LeftoverUniquePtrAfterPoolDeathAborts)
{
    // Release leftover unique drop prints "Pool misuse" and aborts.
    // ASan may terminate first with stack-use-after-scope on the dangling Pool*.
    // TSan reports heap-use-after-free on the freed slot header, then the
    // destroyed Pool faults.
    EXPECT_DEATH(
        {
            unique_pool_ptr<int> ptr;
            {
                Pool pool;
                ptr = make_pool_unique<int>(pool, 7);
            } // ~Pool while the unique handle remains
            ptr.reset();
        },
        "Pool misuse|stack-use-after-scope|heap-use-after-free");
}


TEST(PoolAllocatorTest, DeallocateIsNoexcept)
{
    Pool pool;
    PoolAllocator<int> alloc(pool);

    static_assert(noexcept(alloc.deallocate(nullptr, 0)));
    static_assert(std::is_nothrow_invocable_v<PoolDeleter<int>, int*>);

    int* p = alloc.allocate(1);
    ASSERT_NE(p, nullptr);
    alloc.deallocate(p, 1);

    // try_deallocate is the non-throwing policy under noexcept clients
    EXPECT_TRUE(pool.try_deallocate(nullptr));
    std::byte junk[32]{};
    EXPECT_FALSE(pool.try_deallocate(junk + 16));
}


TEST(PoolMemoryResourceTest, AllocateDeallocateRoundTrip)
{
    Pool pool;
    PoolMemoryResource resource(pool);

    // NOLINTNEXTLINE(clang-analyzer-cplusplus.NewDeleteLeaks) — paired deallocate below
    void* p = resource.allocate(128, 8);
    ASSERT_NE(p, nullptr);
    resource.deallocate(p, 128, 8);
}


TEST(PoolMemoryResourceTest, IsEqualSameControlBlock)
{
    Pool pool_a;
    Pool pool_b;
    PoolMemoryResource ra(pool_a);
    PoolMemoryResource ra2(pool_a);
    PoolMemoryResource rb(pool_b);

    EXPECT_TRUE(ra.is_equal(ra2));
    EXPECT_TRUE(ra2.is_equal(ra));
    EXPECT_FALSE(ra.is_equal(rb));
}


TEST(PoolMemoryResourceTest, PmrVectorBasicUse)
{
    Pool pool;
    PoolMemoryResource resource(pool);
    std::pmr::vector<int> v{&resource};
    for (int i = 0; i < 100; ++i)
    {
        v.push_back(i);
    }
    ASSERT_EQ(v.size(), 100u);
    EXPECT_EQ(v.front(), 0);
    EXPECT_EQ(v.back(), 99);
    v.clear();
}


TEST(PoolMemoryResourceTest, AllocateAfterPoolDeathThrows)
{
    PoolLifetimeToken token;
    {
        Pool pool;
        token = pool.lifetime_token();
        PoolMemoryResource live(pool);
        void* p = live.allocate(32, 8);
        ASSERT_NE(p, nullptr);
        live.deallocate(p, 32, 8);
    }
    PoolMemoryResource dead(token);
    EXPECT_EQ(dead.pool(), nullptr);
    EXPECT_THROW((void)dead.allocate(32, 8), std::bad_alloc);
}


TEST(PoolDeathTest, MemoryResourceDeallocateFromDeadTokenAborts)
{
    EXPECT_DEATH(
        {
            PoolLifetimeToken token;
            {
                Pool pool;
                token = pool.lifetime_token();
            }
            PoolMemoryResource dead(token);
            alignas(8) std::byte dummy[32]{};
            dead.deallocate(dummy, 32, 8);
        },
        "Pool misuse");
}


TEST(PoolMemoryResourceTest, MaxAlignSucceedsOversizeAlignThrows)
{
    Pool pool;
    PoolMemoryResource resource(pool);

    constexpr std::size_t max_align = alignof(std::max_align_t);
    ASSERT_LE(max_align, kMaxAlignment);
    // NOLINTNEXTLINE(clang-analyzer-cplusplus.NewDeleteLeaks) — paired deallocate below
    void* p = resource.allocate(64, max_align);
    ASSERT_NE(p, nullptr);
    resource.deallocate(p, 64, max_align);

    std::size_t oversize = 256;
    std::size_t not_pow2 = 12;
    EXPECT_THROW((void)resource.allocate(16, oversize), std::bad_alloc);
    EXPECT_THROW((void)resource.allocate(16, not_pow2), std::bad_alloc);

    // Align 128 is in-range for Pool / PMR once kMaxAlignment rose.
    // NOLINTNEXTLINE(clang-analyzer-cplusplus.NewDeleteLeaks) — paired deallocate below
    void* p128 = resource.allocate(64, 128);
    ASSERT_NE(p128, nullptr);
    EXPECT_EQ(reinterpret_cast<std::uintptr_t>(p128) % 128, 0u);
    resource.deallocate(p128, 64, 128);
}


TEST(PoolTest, AllocateItems)
{
    Pool pool;

    std::map<std::size_t, std::byte*> items;

    // allocate various sizes
    for (std::size_t size : {8, 16, 24, 32, 40, 48, 56, 64, 80, 96, 112, 128,
                             160, 192, 224, 256, 320, 384, 448, 512, 640, 768,
                             896, 1024, 1280, 1536, 1792, 2048, 2560, 3072,
                             3584, 4096, 4512, 1500, 2000, 3000,
                             4000, 5000, 8000, 16000, 32000})
    {
        auto item = pool.allocate(size);
        EXPECT_NE(item, nullptr);
        items[size] = item;
    }

    // free all items
    for (auto it : items)
    {
        pool.deallocate(it.second);
    }

    items.clear();

    // allocate again to ensure reuse of freed items
    for (std::size_t size : {8, 16, 24, 32, 40, 48, 56, 64, 80, 96, 112, 128,
                             160, 192, 224, 256, 320, 384, 448, 512, 640, 768,
                             896, 1024, 1280, 1536, 1792, 2048, 2560, 3072,
                             3584, 4096, 4512, 1500, 2000, 3000,
                             4000, 5000, 8000, 16000, 32000})
    {
        auto item = pool.allocate(size);
        EXPECT_NE(item, nullptr);
        items[size] = item;
    }

    // free all items again
    for (auto it : items)
    {
        pool.deallocate(it.second);
    }
}


TEST(PoolTest, uniqueBytePoolPtr)
{
    Pool pool;

    // Create the deleter lambda
    auto deleter = [&pool](std::byte* p) {
        pool.deallocate(p);
    };

    using unique_byte_pool_ptr = std::unique_ptr<std::byte, decltype(deleter)>;

    {
        unique_byte_pool_ptr item1(pool.allocate(128), deleter);
        EXPECT_NE(item1.get(), nullptr);

        unique_byte_pool_ptr item2(pool.allocate(2048), deleter);
        EXPECT_NE(item2.get(), nullptr);
    } // items go out of scope and are deallocated

    // allocate again to ensure no issues
    auto item3 = pool.allocate(512);
    EXPECT_NE(item3, nullptr);
    pool.deallocate(item3);

    using shared_byte_pool_ptr = std::shared_ptr<std::byte>;

    {
        shared_byte_pool_ptr item1(pool.allocate(256),
            [&pool](std::byte* p) { pool.deallocate(p); });
        EXPECT_NE(item1.get(), nullptr);

        shared_byte_pool_ptr item2(pool.allocate(4096),
            [&pool](std::byte* p) { pool.deallocate(p); });
        EXPECT_NE(item2.get(), nullptr);
    } // items go out of scope and are deallocated

    // allocate again to ensure no issues
    auto item4 = pool.allocate(1024);
    EXPECT_NE(item4, nullptr);
    pool.deallocate(item4);
}


TEST(PoolTest, sharedBytePoolPtr)
{
    Pool pool;

    // Create the deleter lambda
    auto deleter = [&pool](std::byte* p) {
        pool.deallocate(p);
    };

    using shared_byte_pool_ptr = std::shared_ptr<std::byte>;

    {
        shared_byte_pool_ptr item1(pool.allocate(128), deleter);
        EXPECT_NE(item1.get(), nullptr);

        shared_byte_pool_ptr item2(pool.allocate(2048), deleter);
        EXPECT_NE(item2.get(), nullptr);
    } // items go out of scope and are deallocated

    // allocate again to ensure no issues
    auto item3 = pool.allocate(512);
    EXPECT_NE(item3, nullptr);
    pool.deallocate(item3);

    using shared_byte_pool_ptr = std::shared_ptr<std::byte>;

    {
        shared_byte_pool_ptr item1(pool.allocate(256), deleter);
        EXPECT_NE(item1.get(), nullptr);

        shared_byte_pool_ptr item2(pool.allocate(4096), deleter);
        EXPECT_NE(item2.get(), nullptr);
    } // items go out of scope and are deallocated

    // allocate again to ensure no issues
    auto item4 = pool.allocate(1024);
    EXPECT_NE(item4, nullptr);
    pool.deallocate(item4);
}


TEST(PoolTest, uniquePoolPtr)
{
    Pool pool;

    {
        auto item1 = make_pool_unique<int>(pool, 128);
        EXPECT_NE(item1.get(), nullptr);
        EXPECT_EQ(*item1, 128);

        auto item2 = make_pool_unique<int>(pool);
        EXPECT_NE(item2.get(), nullptr);
        EXPECT_EQ(*item2, 0);
        *item2 = 42;
        EXPECT_EQ(*item2, 42);

        auto item3 = make_pool_unique<int[]>(pool, 10);
        EXPECT_NE(item3.get(), nullptr);

        for (int i = 0; i < 10; ++i)
        {
            item3[i] = i * 10;
        }

        for (int i = 0; i < 10; ++i)
        {
            EXPECT_EQ(item3[i], i * 10);
        }
    } // items go out of scope and are deallocated
}


TEST(PoolTest, ArrayUniqueHandleAssignAndSwap)
{
    Pool pool;
    unique_pool_ptr<int[]> empty;
    EXPECT_EQ(empty.get(), nullptr);

    auto x = make_pool_unique<int[]>(pool, 2);
    auto y = make_pool_unique<int[]>(pool, 3);
    ASSERT_NE(x.get(), nullptr);
    ASSERT_NE(y.get(), nullptr);
    x[0] = 10;
    x[1] = 11;
    y[0] = 20;
    y[2] = 22;
    EXPECT_EQ(pool.live_allocation_count(), 2u);

    x = std::move(y);
    EXPECT_EQ(y.get(), nullptr);
    ASSERT_NE(x.get(), nullptr);
    EXPECT_EQ(x[0], 20);
    EXPECT_EQ(x[2], 22);
    EXPECT_EQ(pool.live_allocation_count(), 1u);

    empty.swap(x);
    EXPECT_EQ(x.get(), nullptr);
    ASSERT_NE(empty.get(), nullptr);
    EXPECT_EQ(empty[0], 20);
    EXPECT_EQ(empty[2], 22);
    empty.reset();
    EXPECT_EQ(pool.live_allocation_count(), 0u);
}


// Throws on the Nth successful live object when constructed == throw_at.
// alignas(8): Pool::allocate requires alignment in [4, 128]; empty types are
// often alignof 1 and would hit the alignment check before the ctor path.
struct alignas(8) ThrowOnNthConstruct
{
    inline static int live = 0;
    inline static int throw_at = -1;

    ThrowOnNthConstruct()
    {
        if (live == throw_at)
        {
            throw std::runtime_error("ThrowOnNthConstruct");
        }
        ++live;
    }

    ~ThrowOnNthConstruct()
    {
        --live;
    }
};


TEST(PoolTest, UniqueArrayRejectsOverflowingCounts)
{
    Pool pool;
    const std::size_t too_many =
        std::numeric_limits<std::size_t>::max() / sizeof(int) + 1;
    EXPECT_THROW((void)make_pool_unique<int[]>(pool, too_many),
                 std::bad_array_new_length);
    EXPECT_EQ(pool.live_allocation_count(), 0u);
}


TEST(PoolTest, SharedArrayRejectsSizeMaxCounts)
{
    Pool pool;
    const std::size_t size_max = std::numeric_limits<std::size_t>::max();

    // Byte counts of SIZE_MAX do not overflow size_t, but they exceed the
    // Pool allocation cap. Reject before allocate_shared, which would wrap.
    EXPECT_THROW((void)make_pool_shared<char[]>(pool, size_max),
                 std::out_of_range);
    EXPECT_THROW((void)make_pool_shared<char[]>(pool, size_max, 'x'),
                 std::out_of_range);
    EXPECT_THROW((void)make_pool_shared<std::byte[]>(pool, size_max),
                 std::out_of_range);
    EXPECT_THROW((void)make_pool_shared<std::byte[]>(pool, size_max, std::byte{1}),
                 std::out_of_range);

    // SIZE_MAX * sizeof(int) overflows, so this stays bad_array_new_length.
    EXPECT_THROW((void)make_pool_shared<int[]>(pool, size_max),
                 std::bad_array_new_length);
    EXPECT_THROW((void)make_pool_shared<int[]>(pool, size_max, 7),
                 std::bad_array_new_length);

    EXPECT_EQ(pool.live_allocation_count(), 0u);

    auto chars = make_pool_shared<char[]>(pool, 4);
    ASSERT_NE(chars.get(), nullptr);
    chars[0] = 'a';
    EXPECT_EQ(chars[0], 'a');
    chars.reset();

    auto filled = make_pool_shared<int[]>(pool, 3, 7);
    ASSERT_NE(filled.get(), nullptr);
    EXPECT_EQ(filled[0], 7);
    EXPECT_EQ(filled[2], 7);
    filled.reset();

    EXPECT_EQ(pool.live_allocation_count(), 0u);
}


TEST(PoolTest, TypedAlignBelowMinIsClamped)
{
    Pool pool;
    auto c = make_pool_unique<char>(pool, 'y');
    ASSERT_NE(c.get(), nullptr);
    EXPECT_EQ(*c, 'y');
    c.reset();

    auto shared_bytes = make_pool_shared<char[]>(pool, 4);
    ASSERT_NE(shared_bytes.get(), nullptr);
    shared_bytes[0] = 'a';
    shared_bytes.reset();

    PoolAllocator<char> alloc(pool);
    char* p = alloc.allocate(4);
    ASSERT_NE(p, nullptr);
    alloc.deallocate(p, 4);

    EXPECT_THROW((void)pool.allocate(8, 1), std::invalid_argument);
    EXPECT_THROW((void)pool.allocate(8, 2), std::invalid_argument);
}


TEST(PoolTest, uniquePoolPtrArrayStrongExceptionSafety)
{
    Pool pool;
    ThrowOnNthConstruct::live = 0;
    ThrowOnNthConstruct::throw_at = 3; // fail while constructing the 4th element (0-based)

    EXPECT_THROW(
        (void)make_pool_unique<ThrowOnNthConstruct[]>(pool, 5),
        std::runtime_error);

    // All partially constructed elements destroyed; pool block returned.
    EXPECT_EQ(ThrowOnNthConstruct::live, 0);

    ThrowOnNthConstruct::throw_at = -1;
    auto ok = make_pool_unique<ThrowOnNthConstruct[]>(pool, 3);
    EXPECT_EQ(ThrowOnNthConstruct::live, 3);
    ok.reset();
    EXPECT_EQ(ThrowOnNthConstruct::live, 0);
}


TEST(PoolTest, uniquePoolPtrSingleStrongExceptionSafety)
{
    Pool pool;
    ThrowOnNthConstruct::live = 0;
    ThrowOnNthConstruct::throw_at = 0; // first construction throws

    EXPECT_THROW(
        (void)make_pool_unique<ThrowOnNthConstruct>(pool),
        std::runtime_error);
    EXPECT_EQ(ThrowOnNthConstruct::live, 0);

    ThrowOnNthConstruct::throw_at = -1;
    auto ok = make_pool_unique<ThrowOnNthConstruct>(pool);
    EXPECT_EQ(ThrowOnNthConstruct::live, 1);
    ok.reset();
    EXPECT_EQ(ThrowOnNthConstruct::live, 0);
}


// Must pass under NDEBUG (exceptions, not runtime_assert).
TEST(PoolTest, sharedPoolPtrArrayStrongExceptionSafety)
{
    Pool pool;
    ThrowOnNthConstruct::live = 0;
    ThrowOnNthConstruct::throw_at = 3;

    EXPECT_THROW(
        (void)make_pool_shared<ThrowOnNthConstruct[]>(pool, 5),
        std::runtime_error);
    EXPECT_EQ(ThrowOnNthConstruct::live, 0);

    ThrowOnNthConstruct::throw_at = -1;
    auto ok = make_pool_shared<ThrowOnNthConstruct[]>(pool, 3);
    EXPECT_EQ(ThrowOnNthConstruct::live, 3);
    ok.reset();
    EXPECT_EQ(ThrowOnNthConstruct::live, 0);
}


TEST(PoolTest, sharedPoolPtrSingleStrongExceptionSafety)
{
    Pool pool;
    ThrowOnNthConstruct::live = 0;
    ThrowOnNthConstruct::throw_at = 0;

    EXPECT_THROW(
        (void)make_pool_shared<ThrowOnNthConstruct>(pool),
        std::runtime_error);
    EXPECT_EQ(ThrowOnNthConstruct::live, 0);

    ThrowOnNthConstruct::throw_at = -1;
    auto ok = make_pool_shared<ThrowOnNthConstruct>(pool);
    EXPECT_EQ(ThrowOnNthConstruct::live, 1);
    ok.reset();
    EXPECT_EQ(ThrowOnNthConstruct::live, 0);
}


TEST(PoolTest, sharedPoolPtr)
{
    Pool pool;

    {
        auto item1 = make_pool_shared<int>(pool, 128);
        EXPECT_NE(item1.get(), nullptr);
        EXPECT_EQ(*item1, 128);

        auto item2 = make_pool_shared<int>(pool);
        EXPECT_NE(item2.get(), nullptr);
        EXPECT_EQ(*item2, 0);
        *item2 = 42;
        EXPECT_EQ(*item2, 42);

        auto item3 = make_pool_shared<int[]>(pool, 10);
        EXPECT_NE(item3.get(), nullptr);

        for (int i = 0; i < 10; ++i)
        {
            item3[i] = i * 10;
        }

        for (int i = 0; i < 10; ++i)
        {
            EXPECT_EQ(item3[i], i * 10);
        }

        item1 = item2;
        EXPECT_EQ(*item1, 42);
        EXPECT_EQ(*item2, 42);
        *item1 = 84;

        auto item4 = item3;
        for (int i = 0; i < 10; ++i)
        {
            EXPECT_EQ(item4[i], i * 10);
        }

        auto item5 = item1;
        EXPECT_EQ(*item5, 84);
        EXPECT_EQ(*item1, 84);
        EXPECT_EQ(*item2, 84);

        *item5 = 99;
        EXPECT_EQ(*item1, 99);
        EXPECT_EQ(*item2, 99);
        EXPECT_EQ(*item5, 99);
    } // items go out of scope and are deallocated
}


TEST(PoolTest, Alignment)
{
    Pool pool;

    for (size_t align : { 4, 8, 16, 32, 64 })
    {
        std::vector<std::byte*> items;
        // Fewer rounds for 32/64: lazy size-class slabs on first use.
        int rounds = (align > 16) ? 8 : 64;
        for (int i = 0; i <= rounds; ++i)
        {
            for (size_t size = 1; size <= 128; ++size)
            {
                auto item = pool.allocate(size, align);
                EXPECT_NE(item, nullptr);
                EXPECT_EQ(reinterpret_cast<std::uintptr_t>(item) % align, 0u);
                items.push_back(item);
            }
        }

        for (auto it : items)
        {
            pool.deallocate(it);
        }
    }

    EXPECT_THROW(pool.allocate(16, 256), std::invalid_argument);
    // Non-power-of-two must fail in all builds (not only debug asserts).
    EXPECT_THROW(pool.allocate(16, 12), std::invalid_argument);
    EXPECT_THROW(pool.allocate(16, 24), std::invalid_argument);
}


TEST(PoolTest, HighAlignmentFactories)
{
    Pool pool;

    struct alignas(32) AvxLike
    {
        std::byte data[32];
    };
    struct alignas(64) CacheLine
    {
        std::byte data[64];
    };
    struct alignas(128) TwoLinePad
    {
        std::byte data[128];
    };

    {
        auto p = make_pool_unique<AvxLike>(pool);
        EXPECT_EQ(reinterpret_cast<std::uintptr_t>(p.get()) % 32, 0u);
    }
    {
        auto p = make_pool_unique<CacheLine>(pool);
        EXPECT_EQ(reinterpret_cast<std::uintptr_t>(p.get()) % 64, 0u);
    }
    {
        auto p = make_pool_shared<CacheLine>(pool);
        EXPECT_EQ(reinterpret_cast<std::uintptr_t>(p.get()) % 64, 0u);
    }
    {
        auto arr = make_pool_unique<CacheLine[]>(pool, 3);
        EXPECT_EQ(reinterpret_cast<std::uintptr_t>(arr.get()) % 64, 0u);
    }
    {
        auto p = make_pool_unique<TwoLinePad>(pool);
        EXPECT_EQ(reinterpret_cast<std::uintptr_t>(p.get()) % 128, 0u);
    }
    {
        auto p = make_pool_shared<TwoLinePad>(pool);
        EXPECT_EQ(reinterpret_cast<std::uintptr_t>(p.get()) % 128, 0u);
    }
}


// High-align size classes reuse slots; over-alignment-class-max uses SlabProxy.
TEST(PoolTest, HighAlignmentSlabReuseAndProxy)
{
    Pool pool;

    std::vector<std::byte*> first_round;
    for (int i = 0; i < 32; ++i)
    {
        auto* p = pool.allocate(64, 64);
        EXPECT_EQ(reinterpret_cast<std::uintptr_t>(p) % 64, 0u);
        first_round.push_back(p);
    }
    for (auto* p : first_round)
    {
        pool.deallocate(p);
    }

    // Re-allocate into the same alignment-class-64 size class (engine was eager; block may
    // have been created on the first round).
    for (int i = 0; i < 32; ++i)
    {
        auto* p = pool.allocate(64, 64);
        EXPECT_EQ(reinterpret_cast<std::uintptr_t>(p) % 64, 0u);
        pool.deallocate(p);
    }

    // Footprint > 16384 on alignment class 64 → Proxy (cache-line-or-64 aligned).
    auto* big = pool.allocate(16400, 64);
    EXPECT_NE(big, nullptr);
    EXPECT_EQ(reinterpret_cast<std::uintptr_t>(big) % 64, 0u);
    pool.deallocate(big);

    auto* mid = pool.allocate(2000, 32);
    EXPECT_EQ(reinterpret_cast<std::uintptr_t>(mid) % 32, 0u);
    pool.deallocate(mid);
}


// Align-128 size-class round-trip, just-over-max → Proxy, and header_size=128 decode.
TEST(PoolTest, Align128SlabReuseAndProxy)
{
    Pool pool;

    EXPECT_EQ(kMaxAlignment, 128u);
    EXPECT_EQ(kLadder128Count, 15u);
    EXPECT_THROW(pool.allocate(64, 256), std::invalid_argument);

    std::vector<std::byte*> first_round;
    for (int i = 0; i < 32; ++i)
    {
        auto* p = pool.allocate(64, 128);
        ASSERT_NE(p, nullptr);
        EXPECT_EQ(reinterpret_cast<std::uintptr_t>(p) % 128, 0u);
        // Literal 128 collides with compact-8 flag 0x80; store 0x90 sentinel.
        EXPECT_EQ(*reinterpret_cast<std::uint8_t*>(p - 5),
                  encodeHeaderSizeTag(128));
        EXPECT_EQ(*reinterpret_cast<std::uint8_t*>(p - 5), kStandardHeader128Tag);
        first_round.push_back(p);
    }
    for (auto* p : first_round)
    {
        pool.deallocate(p);
    }

    for (int i = 0; i < 32; ++i)
    {
        auto* p = pool.allocate(64, 128);
        EXPECT_EQ(reinterpret_cast<std::uintptr_t>(p) % 128, 0u);
        pool.deallocate(p);
    }

    // Top in-class rung: footprint 24576 (user N = 24576 - 128).
    auto* top = pool.allocate(24576 - 128, 128);
    ASSERT_NE(top, nullptr);
    EXPECT_EQ(reinterpret_cast<std::uintptr_t>(top) % 128, 0u);
    pool.deallocate(top);

    // Just over class-128 max → SlabProxy; still 128-aligned user pointer.
    auto* over = pool.allocate(24577 - 128, 128);
    ASSERT_NE(over, nullptr);
    EXPECT_EQ(reinterpret_cast<std::uintptr_t>(over) % 128, 0u);
    pool.deallocate(over);

    // Large Proxy with request align 128 (well beyond ladder).
    auto* huge = pool.allocate(32_KB, 128);
    ASSERT_NE(huge, nullptr);
    EXPECT_EQ(reinterpret_cast<std::uintptr_t>(huge) % 128, 0u);
    pool.deallocate(huge);
}


TEST(PoolTest, MultiThreadTest)
{
    if constexpr (!mlvlib::lock_traits<DefaultSlabLock>::is_thread_safe)
    {
        GTEST_SKIP() << "DefaultSlabLock (" << mlvlib::lock_traits<DefaultSlabLock>::name
                     << ") is not thread-safe";
    }

    const std::size_t num_threads = spa_mt_torture::configuredTestThreads();
    println("Using {} test threads (override via --threads=N or SPALLOCATOR_TEST_THREADS)",
            num_threads);
    ASSERT_GT(num_threads, 0u);

    Pool pool;

    constexpr int allocations_per_thread = 10000;

    // Seed on the main thread only — std::random_device is not required to be
    // thread-safe, so workers must not share a single device.
    std::random_device rd;
    std::vector<std::uint32_t> seeds(num_threads);
    std::generate(seeds.begin(), seeds.end(), [&rd]() { return rd(); });

    auto worker = [&pool](std::uint32_t seed) {
        std::mt19937 gen(seed);
        std::uniform_int_distribution<int> dist(0, 1000);

        // Interleave alloc/free so threads are not all allocating then all
        // freeing together. Same totals as before (N of each). Bias toward a
        // mostly-full live set so contention stays comparable to fill-then-drain.
        constexpr int N = allocations_per_thread;
        std::vector<std::byte*> items;
        items.reserve(static_cast<std::size_t>(N));

        int allocs_done = 0;
        int frees_done = 0;
        const std::size_t fill_floor = static_cast<std::size_t>(N) / 2;
        const std::size_t fill_bias = (static_cast<std::size_t>(N) * 3) / 4;
        while (allocs_done < N || frees_done < N)
        {
            const bool can_alloc = allocs_done < N;
            const bool can_free = frees_done < N && !items.empty();
            bool do_alloc = false;
            if (can_alloc && can_free)
            {
                const std::size_t live = items.size();
                if (live < fill_floor)
                {
                    do_alloc = true;
                }
                else if (live > fill_bias)
                {
                    do_alloc = (gen() & 3u) == 0u;
                }
                else
                {
                    do_alloc = (gen() & 1u) != 0u;
                }
            }
            else
            {
                do_alloc = can_alloc;
            }

            if (do_alloc)
            {
                size_t size = 16 + static_cast<size_t>(dist(gen));
                auto item = pool.allocate(size);
                EXPECT_NE(item, nullptr);
                items.push_back(item);
                ++allocs_done;
            }
            else
            {
                std::uniform_int_distribution<std::size_t> pick(0, items.size() - 1);
                const std::size_t idx = pick(gen);
                pool.deallocate(items[idx]);
                items[idx] = items.back();
                items.pop_back();
                ++frees_done;
            }
        }
        EXPECT_TRUE(items.empty());
    };

    std::vector<std::thread> threads;
    threads.reserve(num_threads);
    for (std::size_t i = 0; i < num_threads; ++i)
    {
        threads.emplace_back(worker, seeds[i]);
    }

    for (auto& t : threads)
    {
        t.join();
    }
}


template <typename Lock>
class LockPolicyTest : public ::testing::Test
{
};

using AllLockPolicies = ::testing::Types<mlvlib::SpinLock, std::mutex, mlvlib::NullLock>;
TYPED_TEST_SUITE(LockPolicyTest, AllLockPolicies);

TYPED_TEST(LockPolicyTest, MetadataAndSlabProxy)
{
    using Lock = TypeParam;
    using Traits = mlvlib::lock_traits<Lock>;

    bool expected_thread_safe = false;
    std::string_view expected_name;
    if constexpr (std::is_same_v<Lock, mlvlib::SpinLock>)
    {
        expected_thread_safe = true;
        expected_name = "spinlock";
    }
    else if constexpr (std::is_same_v<Lock, std::mutex>)
    {
        expected_thread_safe = true;
        expected_name = "std::mutex";
    }
    else if constexpr (std::is_same_v<Lock, mlvlib::NullLock>)
    {
        expected_thread_safe = false;
        expected_name = "null";
    }
    else
    {
        static_assert(!std::is_same_v<Lock, Lock>,
                      "Unhandled lock policy in LockPolicyTest");
    }

    EXPECT_EQ(Traits::is_thread_safe, expected_thread_safe);
    EXPECT_EQ(Traits::name, expected_name);

    Slab<16, Lock> slab(64);
    EXPECT_EQ(slab.isThreadSafe(), expected_thread_safe);
    EXPECT_EQ(slab.lockPolicyName(), expected_name);
    EXPECT_EQ(slab.isThreadSafe(), Traits::is_thread_safe);
    EXPECT_EQ(slab.lockPolicyName(), Traits::name);

    const ISlab& islab = slab;
    EXPECT_EQ(islab.isThreadSafe(), expected_thread_safe);
    EXPECT_EQ(islab.lockPolicyName(), expected_name);
    EXPECT_EQ(islab.isThreadSafe(), Traits::is_thread_safe);
    EXPECT_EQ(islab.lockPolicyName(), Traits::name);

    Pool pool(std::in_place_type<Lock>);
    EXPECT_EQ(pool.isThreadSafe(), expected_thread_safe);
    EXPECT_EQ(pool.lockPolicyName(), expected_name);
    EXPECT_EQ(pool.isThreadSafe(), Traits::is_thread_safe);
    EXPECT_EQ(pool.lockPolicyName(), Traits::name);

    SlabProxy<Lock> proxy;
    EXPECT_EQ(proxy.isThreadSafe(), expected_thread_safe);
    EXPECT_EQ(proxy.lockPolicyName(), expected_name);
    EXPECT_EQ(proxy.isThreadSafe(), Traits::is_thread_safe);
    EXPECT_EQ(proxy.lockPolicyName(), Traits::name);
}

TYPED_TEST(LockPolicyTest, SlabLifecycleKnownBaseFreeAndReclaim)
{
    using Lock = TypeParam;

    Slab<16, Lock> slab(64, /*preallocate_first_block=*/true);
    ASSERT_EQ(slab.getBlockCount(), 1u);

    const std::size_t slots_per_block = slab.getAllocSize() / slab.getElemSize();
    const std::size_t total = slots_per_block * 2 + 5;

    std::vector<AllocateItemResult> items;
    items.reserve(total);
    for (std::size_t i = 0; i < total; ++i)
    {
        AllocateItemResult res = slab.allocateItem(64);
        ASSERT_NE(res.ptr, nullptr);
        ASSERT_TRUE(res.hasRoutingHint());
        ASSERT_LT(res.slot_index, slots_per_block);
        EXPECT_EQ(slab.findBlockForSlot(res.ptr), std::optional<std::size_t>{res.block_index});
        items.push_back(res);
    }

    EXPECT_GE(slab.getBlockCount(), 3u);

    // Mix indexed hint frees and O(log m) unhinted fallback frees.
    for (std::size_t i = 0; i < items.size(); ++i)
    {
        if ((i & 1u) == 0u)
        {
            slab.deallocateItem(items[i].ptr,
                                items[i].block_index,
                                items[i].slot_index,
                                items[i].block_generation);
        }
        else
        {
            slab.deallocateItem(items[i].ptr);
        }
    }

    const std::size_t capacity_before = slab.getBlockCapacity();
    EXPECT_GE(capacity_before, 3u);
    // deallocateItem never compacts trailing Block shells; trim() does.
    const std::size_t reclaimed = slab.reclaimEmptyBlocks(1);
    EXPECT_GE(reclaimed, 2u);
    EXPECT_EQ(slab.getBlockCount(), 1u);
    EXPECT_EQ(slab.getBlockCapacity(), 1u);
}

TYPED_TEST(LockPolicyTest, PoolTagCtorAllocFreeTrimAndSmartPtrs)
{
    using Lock = TypeParam;

    Pool pool(std::in_place_type<Lock>);

    // Exercise alignment classes 16, 32, 64 plus oversize SlabProxy fallback.
    std::byte* p16 = pool.allocate(48, 16);
    std::byte* p32 = pool.allocate(128, 32);
    std::byte* p64 = pool.allocate(256, 64);
    std::byte* p_large = pool.allocate(32768, 64);

    ASSERT_NE(p16, nullptr);
    ASSERT_NE(p32, nullptr);
    ASSERT_NE(p64, nullptr);
    ASSERT_NE(p_large, nullptr);
    EXPECT_EQ(reinterpret_cast<std::uintptr_t>(p16) % 16, 0u);
    EXPECT_EQ(reinterpret_cast<std::uintptr_t>(p32) % 32, 0u);
    EXPECT_EQ(reinterpret_cast<std::uintptr_t>(p64) % 64, 0u);
    EXPECT_EQ(reinterpret_cast<std::uintptr_t>(p_large) % 64, 0u);

    pool.deallocate(p16);
    pool.deallocate(p32);
    pool.deallocate(p64);
    pool.deallocate(p_large);

    // Multi-block growth + trim.
    std::vector<std::byte*> bulk;
    bulk.reserve(1024);
    for (int i = 0; i < 1024; ++i)
    {
        bulk.push_back(pool.allocate(48, 16));
    }
    for (std::byte* p : bulk)
    {
        pool.deallocate(p);
    }
    EXPECT_GT(pool.trim(1), 0u);

    // Smart pointer & STL container interoperability on a tag-constructed Pool.
    {
        auto u = make_pool_unique<int>(pool, 42);
        EXPECT_EQ(*u, 42);

        std::vector<int, PoolAllocator<int>> vec{PoolAllocator<int>(pool)};
        for (int i = 0; i < 128; ++i)
        {
            vec.push_back(i);
        }
        EXPECT_EQ(vec.size(), 128u);
    }
    EXPECT_EQ(pool.live_allocation_count(), 0u);
}

TYPED_TEST(LockPolicyTest, ThreadedChurnWhenThreadSafe)
{
    using Lock = TypeParam;
    if constexpr (!mlvlib::lock_traits<Lock>::is_thread_safe)
    {
        GTEST_SKIP() << "Lock policy '" << mlvlib::lock_traits<Lock>::name
                     << "' is not thread-safe";
    }

    Pool pool(std::in_place_type<Lock>);
    const std::size_t kThreads = spa_mt_torture::configuredTestThreads();
    ASSERT_GT(kThreads, 0u);
    constexpr int kPairsPerThread = 2000;

    std::vector<std::thread> threads;
    threads.reserve(kThreads);
    for (std::size_t t = 0; t < kThreads; ++t)
    {
        threads.emplace_back([&pool, t]() {
            std::mt19937 gen(static_cast<std::uint32_t>(0x12345u + t * 997u));
            std::uniform_int_distribution<std::size_t> size_dist(16, 512);

            std::vector<std::byte*> live;
            live.reserve(128);
            for (int i = 0; i < kPairsPerThread; ++i)
            {
                std::byte* p = pool.allocate(size_dist(gen));
                ASSERT_NE(p, nullptr);
                live.push_back(p);
                if (live.size() >= 64)
                {
                    const std::size_t idx = gen() % live.size();
                    pool.deallocate(live[idx]);
                    live[idx] = live.back();
                    live.pop_back();
                }
            }
            for (std::byte* p : live)
            {
                pool.deallocate(p);
            }
        });
    }

    for (auto& th : threads)
    {
        th.join();
    }
    EXPECT_EQ(pool.live_allocation_count(), 0u);
}

// Phase 1.7: lock-policy MT parity for Arena (slice 1 only checked name/safety flags).
TYPED_TEST(LockPolicyTest, ArenaThreadedChurnWhenThreadSafe)
{
    using Lock = TypeParam;
    if constexpr (!mlvlib::lock_traits<Lock>::is_thread_safe)
    {
        GTEST_SKIP() << "Lock policy '" << mlvlib::lock_traits<Lock>::name
                     << "' is not thread-safe";
    }

    Arena arena(std::in_place_type<Lock>);
    const std::size_t kThreads = spa_mt_torture::configuredTestThreads();
    ASSERT_GT(kThreads, 0u);
    constexpr int kPairsPerThread = 2000;

    std::vector<std::thread> threads;
    threads.reserve(kThreads);
    for (std::size_t t = 0; t < kThreads; ++t)
    {
        threads.emplace_back([&arena, t]() {
            std::mt19937 gen(static_cast<std::uint32_t>(0xA7E11Au + t * 991u));
            std::uniform_int_distribution<std::size_t> size_dist(16, 512);

            std::vector<std::byte*> live;
            live.reserve(128);
            for (int i = 0; i < kPairsPerThread; ++i)
            {
                std::byte* p = arena.allocate(size_dist(gen));
                ASSERT_NE(p, nullptr);
                live.push_back(p);
                if (live.size() >= 64)
                {
                    const std::size_t idx = gen() % live.size();
                    arena.deallocate(live[idx]);
                    live[idx] = live.back();
                    live.pop_back();
                }
            }
            for (std::byte* p : live)
            {
                arena.deallocate(p);
            }
        });
    }

    for (auto& th : threads)
    {
        th.join();
    }
    EXPECT_EQ(arena.live_allocation_count(), 0u);
}

TEST(LockPolicyLayoutTest, DefaultPolicyAndEmptyLockOptimization)
{
    Pool default_pool;
    EXPECT_EQ(default_pool.isThreadSafe(),
              mlvlib::lock_traits<DefaultSlabLock>::is_thread_safe);
    EXPECT_EQ(default_pool.lockPolicyName(),
              mlvlib::lock_traits<DefaultSlabLock>::name);

    EXPECT_LT(sizeof(Slab<16, mlvlib::NullLock>),
              sizeof(Slab<16, std::mutex>));

#ifdef NDEBUG
    static_assert(sizeof(Slab<16, mlvlib::NullLock>) <
                  sizeof(Slab<16, mlvlib::SpinLock>),
                  "MLVLIB_NO_UNIQUE_ADDRESS should eliminate NullLock storage in release Slab");
    static_assert(sizeof(Slab<16, mlvlib::NullLock>) <
                  sizeof(Slab<16, std::mutex>));
    static_assert(sizeof(SlabProxy<mlvlib::NullLock>) <
                  sizeof(SlabProxy<mlvlib::SpinLock>),
                  "MLVLIB_NO_UNIQUE_ADDRESS should eliminate NullLock storage in release SlabProxy");
    static_assert(sizeof(SlabProxy<mlvlib::NullLock>) <
                  sizeof(SlabProxy<std::mutex>));
    EXPECT_LT(sizeof(Slab<16, mlvlib::NullLock>),
              sizeof(Slab<16, mlvlib::SpinLock>));
    EXPECT_LT(sizeof(SlabProxy<mlvlib::NullLock>),
              sizeof(SlabProxy<mlvlib::SpinLock>));
#else
    EXPECT_LE(sizeof(Slab<16, mlvlib::NullLock>),
              sizeof(Slab<16, mlvlib::SpinLock>));
    EXPECT_LE(sizeof(SlabProxy<mlvlib::NullLock>),
              sizeof(SlabProxy<mlvlib::SpinLock>));
#endif
}


// ===========================================================================
// Block class, DynBitset::find_next_set, stable-index refill & stale
// hint rejection after trim/refill
// ===========================================================================

TEST(BlockTest, LifecycleNoexceptMoveAndDetachAttach)
{
    using Block64 = Block<16>;
    constexpr std::size_t kBlock64Elem = 64;
    constexpr std::size_t kBlock64Slots = selectBlockSize<64>() / 64;
    constexpr std::size_t kBlock64Bytes = selectBlockSize<64>();
    static_assert(std::is_nothrow_move_constructible_v<Block64>);
    static_assert(std::is_nothrow_move_assignable_v<Block64>);
    static_assert(!std::is_copy_constructible_v<Block64>);

    Block64 empty;
    EXPECT_FALSE(empty.isLive());
    EXPECT_TRUE(empty.isEmpty());
    EXPECT_FALSE(empty.hasFree());
    // Default shell has no geometry yet (slots_per_block_ == 0); allocate fails closed.
    EXPECT_EQ(empty.allocateSlot(0), 0u);
    EXPECT_EQ(empty.slotsPerBlock(), 0u);

    std::byte* buf = Block64::allocateRawBuffer(kBlock64Bytes);
    Block64 blk(buf, 7, kBlock64Elem, static_cast<std::uint16_t>(kBlock64Slots));
    EXPECT_TRUE(blk.isLive());
    EXPECT_TRUE(blk.isEmpty());
    EXPECT_TRUE(blk.hasFree());
    EXPECT_EQ(blk.generation(), 7u);
    EXPECT_EQ(blk.buffer(), buf);

    const std::size_t s0 = blk.allocateSlot(0);
    EXPECT_EQ(s0, 0u);
    EXPECT_EQ(blk.liveCount(), 1u);
    EXPECT_FALSE(blk.isEmpty());
    EXPECT_TRUE(blk.testSlot(0));
    EXPECT_TRUE(blk.containsAddress(blk.slotAddress(0)));

    // Move preserves ownership and nulls source (intentional use-after-move checks).
    Block64 moved(std::move(blk));
    // NOLINTNEXTLINE(bugprone-use-after-move,clang-analyzer-cplusplus.Move)
    EXPECT_FALSE(blk.isLive());
    // NOLINTNEXTLINE(bugprone-use-after-move,clang-analyzer-cplusplus.Move)
    EXPECT_EQ(blk.buffer(), nullptr);
    EXPECT_TRUE(moved.isLive());
    EXPECT_EQ(moved.buffer(), buf);
    EXPECT_EQ(moved.liveCount(), 1u);
    EXPECT_TRUE(moved.testSlot(0));

    moved.deallocateSlot(0);
    EXPECT_TRUE(moved.isEmpty());
    std::byte* detached = moved.detachBuffer();
    EXPECT_EQ(detached, buf);
    EXPECT_FALSE(moved.isLive());
    Block<16>::freeRawBuffer(detached);
}

TEST(DynBitsetTest, FindNextSetAcrossWordBoundaries)
{
    DynBitset bits;
    EXPECT_EQ(bits.find_next_set(0), 0u);

    // 130 bits spans 3 uint64_t words (0..63, 64..127, 128..129).
    for (std::size_t i = 0; i < 130; ++i)
    {
        bits.push_clear();
    }
    EXPECT_EQ(bits.size(), 130u);
    EXPECT_EQ(bits.find_next_set(0), 130u);

    bits.set(0);
    bits.set(63);
    bits.set(64);
    bits.set(127);
    bits.set(129);

    EXPECT_EQ(bits.find_next_set(0), 0u);
    EXPECT_EQ(bits.find_next_set(1), 63u);
    EXPECT_EQ(bits.find_next_set(63), 63u);
    EXPECT_EQ(bits.find_next_set(64), 64u);
    EXPECT_EQ(bits.find_next_set(65), 127u);
    EXPECT_EQ(bits.find_next_set(128), 129u);
    EXPECT_EQ(bits.find_next_set(130), 130u);

    bits.reset(63);
    EXPECT_EQ(bits.find_next_set(1), 64u);
}

TEST(DynBitsetTest, FindPrevSetPopBackAndShrinkToFit)
{
    DynBitset bits;
    EXPECT_EQ(bits.find_prev_set(0), 0u);
    EXPECT_EQ(bits.find_prev_set(10), 0u);
    bits.pop_back(); // safe on empty
    EXPECT_EQ(bits.size(), 0u);

    // 130 bits spans 3 uint64_t words (0..63, 64..127, 128..129).
    for (std::size_t i = 0; i < 130; ++i)
    {
        bits.push_clear();
    }
    EXPECT_EQ(bits.find_prev_set(130), 130u);

    bits.set(0);
    bits.set(63);
    bits.set(64);
    bits.set(127);
    bits.set(129);

    EXPECT_EQ(bits.find_prev_set(200), 129u);
    EXPECT_EQ(bits.find_prev_set(130), 129u);
    EXPECT_EQ(bits.find_prev_set(129), 127u);
    EXPECT_EQ(bits.find_prev_set(127), 64u);
    EXPECT_EQ(bits.find_prev_set(64), 63u);
    EXPECT_EQ(bits.find_prev_set(63), 0u);
    EXPECT_EQ(bits.find_prev_set(1), 0u);
    EXPECT_EQ(bits.find_prev_set(0), 130u);

    // Popping clears the popped bit so re-pushing starts clean.
    bits.pop_back(); // removes bit 129
    EXPECT_EQ(bits.size(), 129u);
    EXPECT_EQ(bits.find_prev_set(129), 127u);
    bits.push_clear();
    EXPECT_FALSE(bits.test(129));

    // Pop down below word boundaries and shrink storage.
    while (bits.size() > 64)
    {
        bits.pop_back();
    }
    bits.shrink_to_fit();
    EXPECT_EQ(bits.size(), 64u);
    EXPECT_EQ(bits.find_prev_set(64), 63u);
    EXPECT_EQ(bits.find_next_set(0), 0u);
    EXPECT_EQ(bits.find_next_set(1), 63u);
}

TEST(SlabStableIndexTest, TrimPreservesLiveBlockIndicesAndRefillsWithBumpedGeneration)
{
    Slab<16> slab(64, /*preallocate_first_block=*/true);
    const std::size_t slots = slab.getAllocSize() / slab.getElemSize();

    // Fill 3 Blocks: block 0, block 1, block 2.
    std::vector<AllocateItemResult> b0, b1, b2;
    for (std::size_t i = 0; i < slots; ++i) b0.push_back(slab.allocateItem(64));
    for (std::size_t i = 0; i < slots; ++i) b1.push_back(slab.allocateItem(64));
    for (std::size_t i = 0; i < slots; ++i) b2.push_back(slab.allocateItem(64));

    ASSERT_EQ(slab.getBlockCount(), 3u);
    ASSERT_EQ(slab.getBlockCapacity(), 3u);

    const auto b0_idx = b0[0].block_index;
    const auto b1_idx = b1[0].block_index;
    const auto b2_idx = b2[0].block_index;
    const auto b1_old_gen = b1[0].block_generation;
    const auto b1_old_ptr = b1[0].ptr;
    const auto b1_old_slot = b1[0].slot_index;

    // Empty block 1 completely while keeping block 0 and block 2 live.
    for (const auto& r : b1)
    {
        slab.deallocateItem(r.ptr, r.block_index, r.slot_index, r.block_generation);
    }

    EXPECT_EQ(slab.reclaimEmptyBlocks(/*keep_min=*/1), 1u);
    EXPECT_EQ(slab.getBlockCount(), 2u);
    EXPECT_EQ(slab.getBlockCapacity(), 3u);
    EXPECT_EQ(slab.getAllocatedMemory(), 2u * slab.getAllocSize());

    // Stale hint into trimmed Block 1 must be rejected.
    EXPECT_THROW(slab.deallocateItem(b1_old_ptr, b1_idx, b1_old_slot, b1_old_gen),
                 std::invalid_argument);

    // Block 0 and Block 2 indices did NOT move when Block 1 was trimmed!
    EXPECT_EQ(slab.findBlockForSlot(b0[0].ptr), std::optional<std::size_t>{b0_idx});
    EXPECT_EQ(slab.findBlockForSlot(b2[0].ptr), std::optional<std::size_t>{b2_idx});

    // Allocate again: should O(1)-refill the trimmed Block 1 shell (no capacity growth)
    // with a strictly new generation.
    AllocateItemResult refilled = slab.allocateItem(64);
    EXPECT_EQ(refilled.block_index, b1_idx);
    EXPECT_NE(refilled.block_generation, b1_old_gen);
    EXPECT_EQ(slab.getBlockCount(), 3u);
    EXPECT_EQ(slab.getBlockCapacity(), 3u);

    // Even after refill, the old generation hint targeting the same (block_index, slot_index)
    // is rejected.
    EXPECT_THROW(slab.deallocateItem(refilled.ptr, refilled.block_index,
                                     refilled.slot_index, b1_old_gen),
                 std::invalid_argument);

    // Clean up all live allocations via their original stable hints.
    slab.deallocateItem(refilled.ptr, refilled.block_index,
                        refilled.slot_index, refilled.block_generation);
    for (const auto& r : b0)
    {
        slab.deallocateItem(r.ptr, r.block_index, r.slot_index, r.block_generation);
    }
    for (const auto& r : b2)
    {
        slab.deallocateItem(r.ptr, r.block_index, r.slot_index, r.block_generation);
    }
    EXPECT_EQ(slab.reclaimEmptyBlocks(1), 2u);
    EXPECT_EQ(slab.getBlockCount(), 1u);
    // High-to-low reclaim keeps Block 0 live and pops trailing trimmed shells (1 and 2).
    EXPECT_EQ(slab.getBlockCapacity(), 1u);
}

TEST(SlabStableIndexTest, TrimCompactsTrailingShellsNotDeallocate)
{
    Slab<16> slab(64, /*preallocate_first_block=*/true);
    const std::size_t slots = slab.getAllocSize() / slab.getElemSize();

    // Grow to 70 Blocks (above shrink hysteresis threshold of 64).
    constexpr std::size_t kNumBlocks = 70;
    std::vector<std::vector<AllocateItemResult>> allocs(kNumBlocks);
    for (std::size_t b = 0; b < kNumBlocks; ++b)
    {
        allocs[b].reserve(slots);
        for (std::size_t s = 0; s < slots; ++s)
        {
            allocs[b].push_back(slab.allocateItem(64));
        }
    }
    ASSERT_EQ(slab.getBlockCount(), kNumBlocks);
    ASSERT_EQ(slab.getBlockCapacity(), kNumBlocks);

    // Remember a stale hint from the tail Block before freeing it.
    const AllocateItemResult tail_sample = allocs.back()[0];

    // Free EVERY slot across all 70 Blocks via deallocateItem — must NOT compact shells!
    for (const auto& blk_allocs : allocs)
    {
        for (const auto& r : blk_allocs)
        {
            slab.deallocateItem(r.ptr, r.block_index, r.slot_index, r.block_generation);
        }
    }
    EXPECT_EQ(slab.getBlockCount(), kNumBlocks);
    EXPECT_EQ(slab.getBlockCapacity(), kNumBlocks);

    // Explicit trim (keep_min=1) detaches 69 trailing Blocks and compacts blocks_ down to 1.
    EXPECT_EQ(slab.reclaimEmptyBlocks(1), kNumBlocks - 1);
    EXPECT_EQ(slab.getBlockCount(), 1u);
    EXPECT_EQ(slab.getBlockCapacity(), 1u);

    // Stale hint for popped tail Block index must fail closed (out of range).
    EXPECT_THROW(slab.deallocateItem(tail_sample.ptr, tail_sample.block_index,
                                     tail_sample.slot_index, tail_sample.block_generation),
                 std::invalid_argument);

    // Re-growing back up to 70 Blocks assigns strictly newer generations, so
    // the old tail_sample hint is STILL rejected even once index 69 exists again.
    std::vector<AllocateItemResult> regrown;
    regrown.reserve(kNumBlocks * slots);
    for (std::size_t i = 0; i < kNumBlocks * slots; ++i)
    {
        regrown.push_back(slab.allocateItem(64));
    }
    ASSERT_EQ(slab.getBlockCapacity(), kNumBlocks);
    const AllocateItemResult& new_tail = regrown.back();
    ASSERT_EQ(new_tail.block_index, tail_sample.block_index);
    EXPECT_NE(new_tail.block_generation, tail_sample.block_generation);

    EXPECT_THROW(slab.deallocateItem(new_tail.ptr, new_tail.block_index,
                                     new_tail.slot_index, tail_sample.block_generation),
                 std::invalid_argument);

    // Keep one slot alive in the highest Block while freeing all others:
    // trim() detaches interior empty Blocks without moving the tail Block's index,
    // then compacts the entire tail once that final Block is freed and trimmed.
    const AllocateItemResult pinned = regrown.back();
    regrown.pop_back();
    for (const auto& r : regrown)
    {
        slab.deallocateItem(r.ptr, r.block_index, r.slot_index, r.block_generation);
    }
    EXPECT_EQ(slab.reclaimEmptyBlocks(1), kNumBlocks - 1);
    EXPECT_EQ(slab.getBlockCount(), 1u);
    EXPECT_EQ(slab.getBlockCapacity(), kNumBlocks);
    EXPECT_EQ(slab.findBlockForSlot(pinned.ptr),
              std::optional<std::size_t>{pinned.block_index});

    // Freeing the pinned slot does not compact until trim() is invoked again.
    slab.deallocateItem(pinned.ptr, pinned.block_index,
                        pinned.slot_index, pinned.block_generation);
    EXPECT_EQ(slab.getBlockCapacity(), kNumBlocks);

    // Once completely idle, trim() relocates the sole empty Block's buffer to
    // index 0 with a bumped generation and compacts all 69 shells down to 1.
    EXPECT_EQ(slab.reclaimEmptyBlocks(0), 0u);
    EXPECT_EQ(slab.getBlockCount(), 1u);
    EXPECT_EQ(slab.getBlockCapacity(), 1u);
    EXPECT_THROW(slab.deallocateItem(pinned.ptr, pinned.block_index,
                                     pinned.slot_index, pinned.block_generation),
                 std::invalid_argument);

    // Allocation after compaction lands at Block 0 and works cleanly.
    AllocateItemResult after_idle = slab.allocateItem(64);
    EXPECT_EQ(after_idle.block_index, 0u);
    EXPECT_EQ(slab.findBlockForSlot(after_idle.ptr), std::optional<std::size_t>{0u});
    slab.deallocateItem(after_idle.ptr, after_idle.block_index,
                        after_idle.slot_index, after_idle.block_generation);
}


// Regression test for lazy-sorted flat address_index_:
// Growing many Blocks after glibc LIFO frees frequently yields descending or
// non-monotonic OS buffer addresses. Both const findBlockForSlot() (before any
// locked sort) and unhinted deallocateItem() (which sorts lazily once) must
// resolve every Block accurately across growth, trim, and refill cycles.
TEST(SlabTest, AddressIndexLazySortAndRefill)
{
    constexpr std::size_t kElem = 64;
    constexpr std::size_t kBlocks = 48;
    constexpr std::size_t kSlots = selectBlockSize<kElem>() / kElem;

    // Seed glibc's free list with many same-sized blocks so the second Slab
    // is likely to receive buffers in non-ascending (LIFO) address order.
    {
        Slab<16, mlvlib::NullLock> primer(64);
        std::vector<std::byte*> primer_ptrs;
        primer_ptrs.reserve(kBlocks * kSlots);
        for (std::size_t i = 0; i < kBlocks * kSlots; ++i)
        {
            primer_ptrs.push_back(primer.allocateItem(kElem).ptr);
        }
        for (std::byte* p : primer_ptrs)
        {
            primer.deallocateItem(p);
        }
    }

    Slab<16, mlvlib::NullLock> slab(64);
    std::vector<AllocateItemResult> items;
    items.reserve(kBlocks * kSlots);
    for (std::size_t i = 0; i < kBlocks * kSlots; ++i)
    {
        items.push_back(slab.allocateItem(kElem));
    }
    ASSERT_EQ(slab.getBlockCount(), kBlocks);

    // Const findBlockForSlot() must work accurately BEFORE any unhinted free
    // triggers lazy sorting of address_index_.
    for (std::size_t b = 0; b < kBlocks; ++b)
    {
        const AllocateItemResult& first = items[b * kSlots];
        const AllocateItemResult& last = items[b * kSlots + (kSlots - 1)];
        EXPECT_EQ(slab.findBlockForSlot(first.ptr), std::optional<std::size_t>{first.block_index});
        EXPECT_EQ(slab.findBlockForSlot(last.ptr), std::optional<std::size_t>{last.block_index});
    }

    // Free odd Blocks via unhinted deallocateItem (triggers lazy sort on first
    // call, then O(log m) binary search), keeping even Blocks live.
    for (std::size_t b = 1; b < kBlocks; b += 2)
    {
        for (std::size_t s = 0; s < kSlots; ++s)
        {
            slab.deallocateItem(items[b * kSlots + s].ptr);
        }
    }

    // Trim odd empty Blocks, then refill them (appends new buffers into
    // trimmed_blocks_ shells, potentially making address_index_ unsorted again).
    const std::size_t trimmed = slab.reclaimEmptyBlocks(1);
    EXPECT_EQ(trimmed, kBlocks / 2);

    std::vector<AllocateItemResult> refilled;
    refilled.reserve((kBlocks / 2) * kSlots);
    for (std::size_t i = 0; i < (kBlocks / 2) * kSlots; ++i)
    {
        refilled.push_back(slab.allocateItem(kElem));
    }
    EXPECT_EQ(slab.getBlockCount(), kBlocks);

    // Verify both surviving even Blocks and newly refilled odd Blocks via
    // findBlockForSlot() and unhinted deallocateItem().
    for (std::size_t b = 0; b < kBlocks; b += 2)
    {
        const AllocateItemResult& sample = items[b * kSlots];
        EXPECT_EQ(slab.findBlockForSlot(sample.ptr), std::optional<std::size_t>{sample.block_index});
        for (std::size_t s = 0; s < kSlots; ++s)
        {
            slab.deallocateItem(items[b * kSlots + s].ptr);
        }
    }
    for (const AllocateItemResult& r : refilled)
    {
        EXPECT_EQ(slab.findBlockForSlot(r.ptr), std::optional<std::size_t>{r.block_index});
        slab.deallocateItem(r.ptr);
    }

    // Unknown pointer still rejected cleanly after sorting + trimming.
    alignas(16) std::byte bogus[64]{};
    EXPECT_EQ(slab.findBlockForSlot(bogus), std::nullopt);
    EXPECT_THROW(slab.deallocateItem(bogus), std::invalid_argument);
}


// ===========================================================================
// Track B: Multi-thread randomized-order churn, concurrent trim, and
// full->available orphaned heap-Pool retirement stress tests
// ===========================================================================

namespace
{
    template<mlvlib::BasicLockable Lock>
    void runRandomizedSizeAndOrderChurn()
    {
        Pool pool(std::in_place_type<Lock>);
        const std::size_t kThreads = spa_mt_torture::configuredTestThreads();
        ASSERT_GT(kThreads, 0u);
        constexpr std::size_t kWorkingSet = 384; // spans multiple Blocks per class
        constexpr std::size_t kStepsPerThread = 2500;
        static constexpr std::size_t kAlignments[] = {8, 16, 32, 64};

        struct LiveAlloc
        {
            std::byte* ptr{nullptr};
            std::size_t size{0};
            std::uint8_t tag{0};
        };

        std::vector<std::vector<LiveAlloc>> leftovers(kThreads);
        std::vector<std::thread> workers;
        workers.reserve(kThreads);

        for (std::size_t t = 0; t < kThreads; ++t)
        {
            workers.emplace_back([&pool, &leftovers, t]() {
                std::mt19937 gen(static_cast<std::uint32_t>(0xB2511u + t * 7919u));
                std::uniform_int_distribution<std::size_t> align_dist(0, 3);
                std::uniform_int_distribution<std::size_t> size_bucket(0, 99);

                auto next_size = [&](std::size_t align) -> std::size_t {
                    const std::size_t r = size_bucket(gen);
                    if (r < 50) return 8 + (gen() % 56);          // 8..63 B (hot small classes)
                    if (r < 85) return 64 + (gen() % 448);        // 64..511 B
                    if (r < 97) return 512 + (gen() % 3072);      // 512..3583 B
                    return (align <= 16) ? 6000u : 18000u;        // occasional SlabProxy large
                };

                std::vector<LiveAlloc> live;
                live.reserve(kWorkingSet);

                for (std::size_t step = 0; step < kStepsPerThread; ++step)
                {
                    if (live.size() >= kWorkingSet || (!live.empty() && (gen() & 1u) == 0 && live.size() > kWorkingSet / 2))
                    {
                        // Random-index eviction: frees scatter out of allocation order
                        // across Blocks and size classes.
                        const std::size_t idx = gen() % live.size();
                        const LiveAlloc& victim = live[idx];
                        ASSERT_EQ(static_cast<std::uint8_t>(victim.ptr[0]), victim.tag);
                        ASSERT_EQ(static_cast<std::uint8_t>(victim.ptr[victim.size - 1]), victim.tag);
                        pool.deallocate(victim.ptr);
                        live[idx] = live.back();
                        live.pop_back();
                    }

                    const std::size_t align = kAlignments[align_dist(gen)];
                    const std::size_t sz = next_size(align);
                    std::byte* p = pool.allocate(sz, align);
                    ASSERT_NE(p, nullptr);
                    ASSERT_EQ(reinterpret_cast<std::uintptr_t>(p) % align, 0u);
                    const std::uint8_t tag = static_cast<std::uint8_t>((t * 53u + step) & 0xFFu);
                    p[0] = static_cast<std::byte>(tag);
                    p[sz - 1] = static_cast<std::byte>(tag);
                    live.push_back(LiveAlloc{p, sz, tag});
                }

                leftovers[t] = std::move(live);
            });
        }

        for (auto& w : workers)
        {
            w.join();
        }

        // Cross-thread shuffled handoff: merge all surviving allocations, shuffle,
        // and let kThreads consumers verify sentinels and free across Blocks.
        std::vector<LiveAlloc> all_leftovers;
        for (auto& vec : leftovers)
        {
            all_leftovers.insert(all_leftovers.end(), vec.begin(), vec.end());
        }
        std::mt19937 shuf_gen(0xC0FFEE42u);
        std::shuffle(all_leftovers.begin(), all_leftovers.end(), shuf_gen);

        std::vector<std::thread> consumers;
        consumers.reserve(kThreads);
        const std::size_t total = all_leftovers.size();
        for (std::size_t t = 0; t < kThreads; ++t)
        {
            const std::size_t begin = (total * t) / kThreads;
            const std::size_t end = (total * (t + 1)) / kThreads;
            consumers.emplace_back([&pool, &all_leftovers, begin, end]() {
                for (std::size_t i = begin; i < end; ++i)
                {
                    const LiveAlloc& a = all_leftovers[i];
                    ASSERT_EQ(static_cast<std::uint8_t>(a.ptr[0]), a.tag);
                    ASSERT_EQ(static_cast<std::uint8_t>(a.ptr[a.size - 1]), a.tag);
                    pool.deallocate(a.ptr);
                }
            });
        }
        for (auto& c : consumers)
        {
            c.join();
        }

        EXPECT_EQ(pool.live_allocation_count(), 0u);
    }

    template<mlvlib::BasicLockable Lock>
    void runRandomizedChurnWithTrimStorm()
    {
        Pool pool(std::in_place_type<Lock>);
        const std::size_t kWorkers = spa_mt_torture::configuredTestThreads();
        ASSERT_GT(kWorkers, 0u);
        constexpr std::size_t kRounds = 40;
        constexpr std::size_t kBurst = 192; // forces multi-Block growth & complete drains

        // Capture the first dealloc failure on a worker thread instead of letting
        // std::terminate hide the slab-layer message (generation mismatch, etc.).
        std::mutex fail_mu;
        std::string fail_msg;
        std::atomic<bool> failed{false};

        std::atomic<bool> stop_trim{false};
        std::thread trimmer([&pool, &stop_trim, &failed]() {
            while (!stop_trim.load(std::memory_order_relaxed) &&
                   !failed.load(std::memory_order_relaxed))
            {
                (void)pool.trim(1);
                std::this_thread::yield();
            }
        });

        std::vector<std::thread> workers;
        workers.reserve(kWorkers);
        for (std::size_t t = 0; t < kWorkers; ++t)
        {
            workers.emplace_back([&pool, &fail_mu, &fail_msg, &failed, t]() {
                std::mt19937 gen(static_cast<std::uint32_t>(0x7713u + t * 3571u));
                constexpr std::size_t kSizes[] = {16, 24, 48, 96, 200};
                std::vector<std::pair<std::byte*, std::uint8_t>> live;
                live.reserve(kBurst);

                for (std::size_t r = 0; r < kRounds && !failed.load(std::memory_order_relaxed); ++r)
                {
                    for (std::size_t i = 0; i < kBurst; ++i)
                    {
                        const std::size_t sz = kSizes[gen() % 5];
                        const std::size_t align = ((i & 3u) == 0) ? 8u : 16u;
                        std::byte* p = pool.allocate(sz, align);
                        ASSERT_NE(p, nullptr);
                        const std::uint8_t tag = static_cast<std::uint8_t>((t + r + i) & 0xFFu);
                        p[0] = static_cast<std::byte>(tag);
                        live.emplace_back(p, tag);
                    }
                    // Free in randomized order so Blocks drain unevenly while trim() runs.
                    std::shuffle(live.begin(), live.end(), gen);
                    for (const auto& [p, tag] : live)
                    {
                        ASSERT_EQ(static_cast<std::uint8_t>(p[0]), tag);
                        try
                        {
                            pool.deallocate(p);
                        }
                        catch (const std::exception& ex)
                        {
                            failed.store(true, std::memory_order_relaxed);
                            std::lock_guard<std::mutex> g(fail_mu);
                            if (fail_msg.empty())
                            {
                                fail_msg = ex.what();
                            }
                            return;
                        }
                    }
                    live.clear();
                }
            });
        }

        for (auto& w : workers)
        {
            w.join();
        }
        stop_trim.store(true, std::memory_order_relaxed);
        trimmer.join();

        EXPECT_TRUE(fail_msg.empty()) << fail_msg;
        EXPECT_EQ(pool.live_allocation_count(), 0u);
        (void)pool.trim(1);
    }
} // namespace

TEST(PoolTest, MultiThreadRandomizedSizeAndOrderChurn)
{
    runRandomizedSizeAndOrderChurn<mlvlib::SpinLock>();
    runRandomizedSizeAndOrderChurn<std::mutex>();
}

TEST(PoolTest, MultiThreadRandomizedChurnWithConcurrentTrimStorm)
{
    runRandomizedChurnWithTrimStorm<mlvlib::SpinLock>();
    runRandomizedChurnWithTrimStorm<std::mutex>();
}

TEST(PoolTest, MultiThreadHeapPoolRetiresAfterFullToAvailableEdge)
{
    // Fill several full Blocks in a heap-owned PoolHandle, drop the handle so
    // the Pool is orphaned, and free all slots concurrently from 4 threads so
    // full->available (was_full) and last-slot (was_last) edges race directly.
    PoolHandle handle = PoolHandle::create();
    ASSERT_NE(handle.get(), nullptr);
    if (!handle.get()->isThreadSafe())
    {
        GTEST_SKIP() << "Multi-thread retirement requires thread-safe Pool";
    }

    PoolLifetimeToken token = handle.lifetime_token();
    Pool* raw_pool = handle.get();
    ASSERT_TRUE(token.alive());

    const std::size_t kThreads = spa_mt_torture::configuredTestThreads();
    ASSERT_GT(kThreads, 0u);
    constexpr std::size_t kItems = 4096; // >= 16 full Blocks for 32-byte class

    std::vector<std::byte*> items;
    items.reserve(kItems);
    for (std::size_t i = 0; i < kItems; ++i)
    {
        std::byte* p = raw_pool->allocate(16, 16);
        ASSERT_NE(p, nullptr);
        items.push_back(p);
    }

    // Orphan the Pool: only live allocations keep it alive.
    handle = PoolHandle{};
    ASSERT_TRUE(token.alive());

    std::mt19937 gen(0xFA11ED01u);
    std::shuffle(items.begin(), items.end(), gen);

    std::atomic<bool> go{false};
    std::vector<std::thread> threads;
    threads.reserve(kThreads);
    for (std::size_t t = 0; t < kThreads; ++t)
    {
        const std::size_t begin = (kItems * t) / kThreads;
        const std::size_t end = (kItems * (t + 1)) / kThreads;
        threads.emplace_back([raw_pool, &items, &go, begin, end]() {
            while (!go.load(std::memory_order_acquire))
            {
                std::this_thread::yield();
            }
            for (std::size_t i = begin; i < end; ++i)
            {
                raw_pool->deallocate(items[i]);
            }
        });
    }
    go.store(true, std::memory_order_release);
    for (auto& th : threads)
    {
        th.join();
    }

    EXPECT_FALSE(token.alive());
}


TEST(SlabTest, ShardedMultiThreadTrimDrainsSecondaryShardsToOneBlock)
{
    Slab<16, std::mutex> slab(64, /*preallocate_first_block=*/true);
    ASSERT_EQ(slab.getBlockCount(), 1u);
    ASSERT_EQ(slab.getBlockCapacity(), 1u);

    constexpr std::size_t kThreads = 6;
    constexpr std::size_t kItemsPerThread = 64;
    std::vector<std::vector<AllocateItemResult>> per_thread(kThreads);
    std::atomic<std::size_t> ready{0};
    std::atomic<bool> release{false};

    std::vector<std::thread> threads;
    threads.reserve(kThreads);
    for (std::size_t t = 0; t < kThreads; ++t)
    {
        threads.emplace_back([&, t]() {
            auto& out = per_thread[t];
            out.reserve(kItemsPerThread);
            for (std::size_t i = 0; i < kItemsPerThread; ++i)
            {
                out.push_back(slab.allocateItem(64));
                ASSERT_NE(out.back().ptr, nullptr);
            }
            ready.fetch_add(1, std::memory_order_release);
            while (!release.load(std::memory_order_acquire))
            {
                std::this_thread::yield();
            }
        });
    }

    while (ready.load(std::memory_order_acquire) < kThreads)
    {
        std::this_thread::yield();
    }

    // With K=8 shards (or any K>=2), 6 concurrent threads allocate across
    // distinct shards, and findBlockForSlot must return the exact encoded index.
    if (slab.getShardCount() >= kThreads)
    {
        EXPECT_GE(slab.getBlockCount(), kThreads);
    }
    EXPECT_EQ(slab.liveAllocationCount(), kThreads * kItemsPerThread);
    for (std::size_t t = 0; t < kThreads; ++t)
    {
        const auto& sample = per_thread[t][0];
        EXPECT_EQ(slab.findBlockForSlot(sample.ptr),
                  std::optional<std::size_t>{sample.block_index});
    }

    release.store(true, std::memory_order_release);
    for (auto& th : threads)
    {
        th.join();
    }

    // Free half via hinted cross-thread path on main thread, half via unhinted path.
    for (std::size_t t = 0; t < kThreads; ++t)
    {
        for (std::size_t i = 0; i < kItemsPerThread; ++i)
        {
            const auto& r = per_thread[t][i];
            if ((i & 1u) == 0)
            {
                slab.deallocateItem(r.ptr, r.block_index, r.slot_index, r.block_generation);
            }
            else
            {
                slab.deallocateItem(r.ptr);
            }
        }
    }

    EXPECT_EQ(slab.liveAllocationCount(), 0u);
    const std::size_t blocks_before_trim = slab.getBlockCount();
    EXPECT_EQ(slab.reclaimEmptyBlocks(1), blocks_before_trim - 1);
    EXPECT_EQ(slab.getBlockCount(), 1u);
    EXPECT_EQ(slab.getBlockCapacity(), 1u);
}


TEST(PoolTest, ShardedAlign8CompactHintsAcrossMultipleThreads)
{
    Pool pool(std::in_place_type<std::mutex>);

    constexpr std::size_t kThreads = 6;
    constexpr std::size_t kItemsPerThread = 400; // forces multi-Block growth per shard
    std::vector<std::byte*> all_ptrs(kThreads * kItemsPerThread, nullptr);

    std::atomic<bool> go{false};
    std::vector<std::thread> producers;
    producers.reserve(kThreads);
    for (std::size_t t = 0; t < kThreads; ++t)
    {
        producers.emplace_back([&, t]() {
            while (!go.load(std::memory_order_acquire))
            {
                std::this_thread::yield();
            }
            const std::size_t base = t * kItemsPerThread;
            for (std::size_t i = 0; i < kItemsPerThread; ++i)
            {
                std::byte* p = pool.allocate(16, 8);
                ASSERT_NE(p, nullptr);
                // Every shard's encoded block_index must fit in the compact-8 header.
                EXPECT_EQ(*reinterpret_cast<std::uint8_t*>(p - 5),
                          static_cast<std::uint8_t>(kCompactHeader8Flag | 1u));
                all_ptrs[base + i] = p;
            }
        });
    }
    go.store(true, std::memory_order_release);
    for (auto& th : producers)
    {
        th.join();
    }

    EXPECT_EQ(pool.live_allocation_count(), kThreads * kItemsPerThread);

    // Shuffle and free across a fresh set of threads so every free crosses shards.
    std::mt19937 gen(0x5A1D0008u);
    std::shuffle(all_ptrs.begin(), all_ptrs.end(), gen);

    go.store(false, std::memory_order_relaxed);
    std::vector<std::thread> consumers;
    consumers.reserve(kThreads);
    for (std::size_t t = 0; t < kThreads; ++t)
    {
        consumers.emplace_back([&, t]() {
            while (!go.load(std::memory_order_acquire))
            {
                std::this_thread::yield();
            }
            const std::size_t begin = t * kItemsPerThread;
            const std::size_t end = begin + kItemsPerThread;
            for (std::size_t i = begin; i < end; ++i)
            {
                EXPECT_NO_THROW(pool.deallocate(all_ptrs[i]));
            }
        });
    }
    go.store(true, std::memory_order_release);
    for (auto& th : consumers)
    {
        th.join();
    }

    EXPECT_EQ(pool.live_allocation_count(), 0u);
    EXPECT_GT(pool.trim(1), 0u);
}


TEST(SlabTest, DynamicShardCountAutoAndOverrides)
{
    Slab<16, std::mutex> auto_slab(64, /*preallocate_first_block=*/true);
    const std::size_t auto_k = auto_slab.getShardCount();
    EXPECT_GE(auto_k, 1u);
    EXPECT_LE(auto_k, 64u);
    EXPECT_EQ(auto_k & (auto_k - 1), 0u);

    // NullLock compiles out sharding regardless of constructor override.
    Slab<16, mlvlib::NullLock> null_slab(64, /*preallocate_first_block=*/false, /*shard_count=*/16);
    EXPECT_EQ(null_slab.getShardCount(), 1u);

    // Explicit per-Slab shard count overrides normalize to power-of-2 in [1, 64].
    Slab<16, std::mutex> s1(64, false, 1);
    Slab<16, std::mutex> s3(64, false, 3);
    Slab<16, std::mutex> s64(64, false, 64);
    Slab<16, std::mutex> s_over(64, false, 256);
    EXPECT_EQ(s1.getShardCount(), 1u);
    EXPECT_EQ(s3.getShardCount(), 4u);
    EXPECT_EQ(s64.getShardCount(), 64u);
    EXPECT_EQ(s_over.getShardCount(), 64u);

    // Hint pointing to an uninitialized secondary shard must throw cleanly.
    auto item = auto_slab.allocateItem(64);
    ASSERT_NE(item.ptr, nullptr);
    if (auto_k > 1)
    {
        EXPECT_THROW(auto_slab.deallocateItem(item.ptr, /*block_index=*/1u, item.slot_index, item.block_generation),
                     std::invalid_argument);
    }
    EXPECT_NO_THROW(auto_slab.deallocateItem(item.ptr, item.block_index, item.slot_index, item.block_generation));
    EXPECT_EQ(auto_slab.liveAllocationCount(), 0u);
}


TEST(SlabTest, OversubscribedShardHoppingUnderHighContention)
{
    // Force K=4 shards with 16 concurrent threads (4x oversubscribed) to exercise
    // try_lock() shard hopping, adaptive hint updates, and cross-shard frees.
    Slab<16, std::mutex> slab(64, /*preallocate_first_block=*/true, /*shard_count=*/4);
    ASSERT_EQ(slab.getShardCount(), 4u);

    constexpr std::size_t kThreads = 16;
    constexpr std::size_t kRounds = 200;
    constexpr std::size_t kBatch = 16;

    std::atomic<bool> go{false};
    std::vector<std::thread> threads;
    threads.reserve(kThreads);
    for (std::size_t t = 0; t < kThreads; ++t)
    {
        threads.emplace_back([&]() {
            while (!go.load(std::memory_order_acquire))
            {
                std::this_thread::yield();
            }
            std::array<AllocateItemResult, kBatch> live{};
            for (std::size_t r = 0; r < kRounds; ++r)
            {
                for (std::size_t i = 0; i < kBatch; ++i)
                {
                    live[i] = slab.allocateItem(64);
                    ASSERT_NE(live[i].ptr, nullptr);
                }
                for (std::size_t i = 0; i < kBatch; ++i)
                {
                    slab.deallocateItem(live[i].ptr, live[i].block_index, live[i].slot_index, live[i].block_generation);
                }
            }
        });
    }
    go.store(true, std::memory_order_release);
    for (auto& th : threads)
    {
        th.join();
    }

    EXPECT_EQ(slab.liveAllocationCount(), 0u);
    const std::size_t before_trim = slab.getBlockCount();
    EXPECT_GE(before_trim, 1u);
    EXPECT_EQ(slab.reclaimEmptyBlocks(1), before_trim - 1);
    EXPECT_EQ(slab.getBlockCount(), 1u);
    EXPECT_EQ(slab.getBlockCapacity(), 1u);
}


TEST(SlabTest, BasicLockableWithoutTryLockCompilesAndWorks)
{
    struct MinimalBasicLock
    {
        std::mutex m;
        void lock() { m.lock(); }
        void unlock() { m.unlock(); }
    };
    static_assert(mlvlib::BasicLockable<MinimalBasicLock>);
    static_assert(!mlvlib::lock_traits<MinimalBasicLock>::supports_try_lock);

    Slab<16, MinimalBasicLock> slab(64, /*preallocate_first_block=*/true, /*shard_count=*/4);
    ASSERT_EQ(slab.getShardCount(), 4u);

    constexpr std::size_t kThreads = 6;
    constexpr std::size_t kItems = 64;
    std::vector<std::thread> threads;
    threads.reserve(kThreads);
    for (std::size_t t = 0; t < kThreads; ++t)
    {
        threads.emplace_back([&]() {
            std::vector<AllocateItemResult> items;
            items.reserve(kItems);
            for (std::size_t i = 0; i < kItems; ++i)
            {
                items.push_back(slab.allocateItem(64));
                ASSERT_NE(items.back().ptr, nullptr);
            }
            for (const auto& r : items)
            {
                slab.deallocateItem(r.ptr, r.block_index, r.slot_index, r.block_generation);
            }
        });
    }
    for (auto& th : threads)
    {
        th.join();
    }
    EXPECT_EQ(slab.liveAllocationCount(), 0u);
    const std::size_t before_trim = slab.getBlockCount();
    EXPECT_EQ(slab.reclaimEmptyBlocks(1), before_trim - 1);
    EXPECT_EQ(slab.getBlockCount(), 1u);
}


// ===========================================================================
// Multi-threaded torture suites (Block / Slab / Pool)
// Shared helpers: test/mt_torture_helpers.hpp
// Knobs: SPALLOCATOR_TORTURE_ROUNDS, SPALLOCATOR_TORTURE_STAGGER_US;
// workers via configuredTestThreads() (--threads=N / SPALLOCATOR_TEST_THREADS).
// TrimStorm above remains the focused concurrent-trim regression canary.
// ===========================================================================

namespace
{
    template<std::size_t Alignment, typename ExternalLock>
    void runBlockMtTorture(std::size_t elem_size)
    {
        using namespace spa_mt_torture;
        using Blk = Block<Alignment>;

        ASSERT_EQ(elem_size % Alignment, 0u);
        const std::size_t block_bytes = selectBlockSizeRuntime(elem_size);
        ASSERT_EQ(block_bytes % elem_size, 0u);
        const auto slots =
            static_cast<std::uint16_t>(block_bytes / elem_size);
        ASSERT_GT(slots, 1u);

        // Freed via detachBuffer + freeRawBuffer after workers join (below).
        // Analyzer flags the ASSERT path as a leak; ownership is blk → detach/free.
        std::byte* buf = Blk::allocateRawBuffer(block_bytes);
        // NOLINTNEXTLINE(clang-analyzer-cplusplus.NewDeleteLeaks)
        ASSERT_NE(buf, nullptr);
        Blk blk(buf, /*generation=*/1, elem_size, slots);
        ExternalLock lock;
        std::vector<LiveSlot> shared_live;
        shared_live.reserve(slots);

        const std::size_t workers = configuredTestThreads();
        ASSERT_GT(workers, 0u);
        const std::size_t rounds = tortureRounds(24);
        const std::size_t burst =
            std::min<std::size_t>(std::max<std::size_t>(slots / 2, 8u),
                                  static_cast<std::size_t>(64));

        FailState fail;
        std::uint16_t reclaim_gen = 1;
        std::vector<std::thread> threads;
        threads.reserve(workers);

        for (std::size_t t = 0; t < workers; ++t)
        {
            threads.emplace_back([&, t]() {
                std::mt19937 gen(threadSeed(t, 0xB10C0001u));

                auto try_alloc = [&](std::size_t cursor) -> bool {
                    std::lock_guard<ExternalLock> g(lock);
                    if (!fail.ok() || !blk.isLive() || !blk.hasFree())
                    {
                        return false;
                    }
                    const std::size_t slot = blk.allocateSlot(cursor % slots);
                    if (slot >= slots)
                    {
                        return false;
                    }
                    if (!blk.testSlot(slot))
                    {
                        fail.record("Block allocateSlot returned unoccupied index");
                        return false;
                    }
                    std::byte* p = blk.slotAddress(slot);
                    const std::uint8_t tag =
                        static_cast<std::uint8_t>(
                            (t * 31u + slot + shared_live.size()) & 0xFFu);
                    paintSentinel(p, elem_size, tag);
                    shared_live.push_back(LiveSlot{slot, tag});
                    return true;
                };

                auto try_free_at = [&](std::size_t idx) {
                    std::lock_guard<ExternalLock> g(lock);
                    if (!fail.ok() || shared_live.empty() || idx >= shared_live.size())
                    {
                        return;
                    }
                    const LiveSlot victim = shared_live[idx];
                    shared_live[idx] = shared_live.back();
                    shared_live.pop_back();
                    const std::byte* p = blk.slotAddress(victim.slot);
                    if (!checkSentinel(p, elem_size, victim.tag))
                    {
                        fail.record("Block torture sentinel mismatch on free");
                        return;
                    }
                    if (!blk.testSlot(victim.slot))
                    {
                        fail.record("Block free of already-clear slot");
                        return;
                    }
                    blk.deallocateSlot(victim.slot);
                    if (blk.testSlot(victim.slot))
                    {
                        fail.record("Block freemap still set after deallocateSlot");
                    }
                };

                auto try_reclaim = [&]() {
                    std::lock_guard<ExternalLock> g(lock);
                    if (!fail.ok() || !shared_live.empty() || !blk.isEmpty())
                    {
                        return; // other workers still hold slots
                    }
                    std::byte* detached = blk.detachBuffer();
                    if (detached != buf || blk.isLive())
                    {
                        fail.record("Block detachBuffer failed");
                        return;
                    }
                    reclaim_gen = static_cast<std::uint16_t>(reclaim_gen + 1u);
                    if (reclaim_gen == 0)
                    {
                        reclaim_gen = 1;
                    }
                    blk.attachBuffer(detached, reclaim_gen);
                    if (!blk.isLive() || !blk.isEmpty() ||
                        blk.generation() != reclaim_gen)
                    {
                        fail.record("Block attachBuffer after reclaim failed");
                    }
                };

                for (std::size_t r = 0; r < rounds && fail.ok(); ++r)
                {
                    const std::uint32_t mode = gen() % 4u;

                    if (mode == 0)
                    {
                        // P-random: bias toward a mid/high live set.
                        const std::size_t steps = burst * 2;
                        for (std::size_t s = 0; s < steps && fail.ok(); ++s)
                        {
                            std::size_t live_n = 0;
                            {
                                std::lock_guard<ExternalLock> g(lock);
                                live_n = shared_live.size();
                            }
                            const bool can_alloc = live_n < slots;
                            const bool can_free = live_n > 0;
                            bool do_alloc = can_alloc;
                            if (can_alloc && can_free)
                            {
                                if (live_n < burst / 2)
                                {
                                    do_alloc = true;
                                }
                                else if (live_n > (burst * 3) / 2)
                                {
                                    do_alloc = (gen() & 3u) == 0u;
                                }
                                else
                                {
                                    do_alloc = (gen() & 1u) != 0u;
                                }
                            }
                            if (do_alloc)
                            {
                                (void)try_alloc(gen() % slots);
                            }
                            else if (can_free)
                            {
                                try_free_at(gen() % live_n);
                            }
                        }
                    }
                    else if (mode == 1 || mode == 2)
                    {
                        // P-burst-drain (+ P-stagger on mode 2).
                        for (std::size_t i = 0; i < burst && fail.ok(); ++i)
                        {
                            if (!try_alloc(gen() % slots))
                            {
                                break;
                            }
                        }
                        // Free with random index picks (cross-thread live set).
                        for (std::size_t i = 0; i < burst && fail.ok(); ++i)
                        {
                            std::size_t live_n = 0;
                            {
                                std::lock_guard<ExternalLock> g(lock);
                                live_n = shared_live.size();
                            }
                            if (live_n == 0)
                            {
                                break;
                            }
                            try_free_at(gen() % live_n);
                            if (mode == 2)
                            {
                                staggerPause(gen);
                            }
                        }
                    }
                    else
                    {
                        // Opportunistic reclaim simulation when the Block is empty.
                        try_reclaim();
                        staggerPause(gen);
                    }
                }
            });
        }

        for (auto& th : threads)
        {
            th.join();
        }

        EXPECT_TRUE(fail.msg.empty()) << fail.msg;
        {
            std::lock_guard<ExternalLock> g(lock);
            while (!shared_live.empty())
            {
                const LiveSlot victim = shared_live.back();
                shared_live.pop_back();
                ASSERT_TRUE(checkSentinel(blk.slotAddress(victim.slot), elem_size,
                                          victim.tag));
                blk.deallocateSlot(victim.slot);
            }
            EXPECT_TRUE(blk.isEmpty());
            EXPECT_EQ(blk.liveCount(), 0u);
            std::byte* detached = blk.detachBuffer();
            Blk::freeRawBuffer(detached);
        }
    }

    template<std::size_t Alignment, typename Lock>
    void runSlabMtTorture(std::size_t elem_size, std::size_t shard_count = 0)
    {
        using namespace spa_mt_torture;
        if constexpr (!mlvlib::lock_traits<Lock>::is_thread_safe)
        {
            GTEST_SKIP() << "Lock policy '" << mlvlib::lock_traits<Lock>::name
                         << "' is not thread-safe; skipping Slab MT torture";
        }

        Slab<Alignment, Lock> slab(elem_size, /*preallocate_first_block=*/true,
                                   shard_count);
        ASSERT_GE(slab.getBlockCount(), 1u);

        const std::size_t workers = configuredTestThreads();
        ASSERT_GT(workers, 0u);
        const std::size_t rounds = tortureRounds(20);
        const std::size_t burst = 96;

        FailState fail;
        std::atomic<bool> stop_trim{false};
        std::thread trimmer([&]() {
            while (!stop_trim.load(std::memory_order_relaxed) && fail.ok())
            {
                try
                {
                    (void)slab.reclaimEmptyBlocks(1);
                }
                catch (const std::exception& ex)
                {
                    fail.record(ex);
                    return;
                }
                std::this_thread::yield();
            }
        });

        std::vector<std::thread> threads;
        threads.reserve(workers);
        for (std::size_t t = 0; t < workers; ++t)
        {
            threads.emplace_back([&, t]() {
                std::mt19937 gen(threadSeed(t, 0x51AB0001u));
                std::vector<AllocateItemResult> live;
                live.reserve(burst);
                std::vector<std::uint8_t> tags;
                tags.reserve(burst);

                for (std::size_t r = 0; r < rounds && fail.ok(); ++r)
                {
                    const std::uint32_t mode = gen() % 3u;
                    if (mode == 0)
                    {
                        // P-random mid/high live set.
                        for (std::size_t s = 0; s < burst * 2 && fail.ok(); ++s)
                        {
                            const bool can_alloc = live.size() < burst;
                            const bool can_free = !live.empty();
                            bool do_alloc = can_alloc;
                            if (can_alloc && can_free)
                            {
                                do_alloc = live.size() < burst / 2 ? true
                                                                  : ((gen() & 1u) != 0u);
                            }
                            if (do_alloc)
                            {
                                AllocateItemResult item = slab.allocateItem(elem_size);
                                ASSERT_NE(item.ptr, nullptr);
                                const std::uint8_t tag =
                                    static_cast<std::uint8_t>((t + r + s) & 0xFFu);
                                paintSentinel(item.ptr, elem_size, tag);
                                live.push_back(item);
                                tags.push_back(tag);
                            }
                            else if (can_free)
                            {
                                const std::size_t idx = gen() % live.size();
                                const AllocateItemResult victim = live[idx];
                                const std::uint8_t tag = tags[idx];
                                live[idx] = live.back();
                                tags[idx] = tags.back();
                                live.pop_back();
                                tags.pop_back();
                                if (!checkSentinel(victim.ptr, elem_size, tag))
                                {
                                    fail.record("Slab torture sentinel mismatch");
                                    return;
                                }
                                try
                                {
                                    if ((gen() & 3u) == 0u)
                                    {
                                        slab.deallocateItem(victim.ptr);
                                    }
                                    else
                                    {
                                        slab.deallocateItem(victim.ptr,
                                                            victim.block_index,
                                                            victim.slot_index,
                                                            victim.block_generation);
                                    }
                                }
                                catch (const std::exception& ex)
                                {
                                    fail.record(ex);
                                    return;
                                }
                            }
                        }
                    }
                    else
                    {
                        // P-burst-drain (+ stagger when mode == 2).
                        while (live.size() < burst && fail.ok())
                        {
                            AllocateItemResult item = slab.allocateItem(elem_size);
                            ASSERT_NE(item.ptr, nullptr);
                            const std::uint8_t tag =
                                static_cast<std::uint8_t>((t + r + live.size()) & 0xFFu);
                            paintSentinel(item.ptr, elem_size, tag);
                            live.push_back(item);
                            tags.push_back(tag);
                        }
                        // Shuffle free order.
                        for (std::size_t i = live.size(); i > 1; --i)
                        {
                            const std::size_t j = gen() % i;
                            std::swap(live[i - 1], live[j]);
                            std::swap(tags[i - 1], tags[j]);
                        }
                        while (!live.empty() && fail.ok())
                        {
                            const AllocateItemResult victim = live.back();
                            const std::uint8_t tag = tags.back();
                            live.pop_back();
                            tags.pop_back();
                            if (!checkSentinel(victim.ptr, elem_size, tag))
                            {
                                fail.record("Slab torture sentinel mismatch on drain");
                                return;
                            }
                            try
                            {
                                slab.deallocateItem(victim.ptr,
                                                    victim.block_index,
                                                    victim.slot_index,
                                                    victim.block_generation);
                            }
                            catch (const std::exception& ex)
                            {
                                fail.record(ex);
                                return;
                            }
                            if (mode == 2)
                            {
                                staggerPause(gen);
                            }
                        }
                    }
                }

                while (!live.empty() && fail.ok())
                {
                    const AllocateItemResult victim = live.back();
                    const std::uint8_t tag = tags.back();
                    live.pop_back();
                    tags.pop_back();
                    if (!checkSentinel(victim.ptr, elem_size, tag))
                    {
                        fail.record("Slab torture sentinel mismatch on cleanup");
                        return;
                    }
                    try
                    {
                        slab.deallocateItem(victim.ptr);
                    }
                    catch (const std::exception& ex)
                    {
                        fail.record(ex);
                        return;
                    }
                }
            });
        }

        for (auto& th : threads)
        {
            th.join();
        }
        stop_trim.store(true, std::memory_order_relaxed);
        trimmer.join();

        EXPECT_TRUE(fail.msg.empty()) << fail.msg;
        EXPECT_EQ(slab.liveAllocationCount(), 0u);
        (void)slab.reclaimEmptyBlocks(1);
    }

    template<typename Lock>
    void runPoolMtTorture()
    {
        using namespace spa_mt_torture;
        if constexpr (!mlvlib::lock_traits<Lock>::is_thread_safe)
        {
            GTEST_SKIP() << "Lock policy '" << mlvlib::lock_traits<Lock>::name
                         << "' is not thread-safe; skipping Pool MT torture";
        }

        Pool pool(std::in_place_type<Lock>);
        constexpr std::size_t kAlignments[] = {8, 16, 32, 64, 128};
        const std::size_t workers = configuredTestThreads();
        ASSERT_GT(workers, 0u);
        const std::size_t rounds = tortureRounds(24);
        const std::size_t burst = 128;

        FailState fail;
        std::atomic<bool> stop_trim{false};
        std::thread trimmer([&]() {
            while (!stop_trim.load(std::memory_order_relaxed) && fail.ok())
            {
                try
                {
                    (void)pool.trim(1);
                }
                catch (const std::exception& ex)
                {
                    fail.record(ex);
                    return;
                }
                std::this_thread::yield();
            }
        });

        std::vector<std::vector<LiveTagged>> leftovers(workers);
        std::vector<std::thread> threads;
        threads.reserve(workers);

        for (std::size_t t = 0; t < workers; ++t)
        {
            threads.emplace_back([&, t]() {
                std::mt19937 gen(threadSeed(t, 0x50010001u));
                std::uniform_int_distribution<std::size_t> align_dist(0, 4);
                std::uniform_int_distribution<std::size_t> size_bucket(0, 99);

                auto next_size = [&](std::size_t align) -> std::size_t {
                    const std::size_t r = size_bucket(gen);
                    if (r < 55)
                    {
                        return 8 + (gen() % 56); // 8..63
                    }
                    if (r < 88)
                    {
                        return 64 + (gen() % 448); // 64..511
                    }
                    if (r < 97)
                    {
                        return 512 + (gen() % 2048); // 512..2559
                    }
                    // Occasional large / SlabProxy path (Pool suite only).
                    return (align <= 16) ? 6000u : 18000u;
                };

                std::vector<LiveTagged> live;
                live.reserve(burst);

                for (std::size_t r = 0; r < rounds && fail.ok(); ++r)
                {
                    const std::uint32_t mode = gen() % 3u;
                    if (mode == 0)
                    {
                        // P-random + P-align-size
                        for (std::size_t s = 0; s < burst * 2 && fail.ok(); ++s)
                        {
                            const bool can_alloc = live.size() < burst;
                            const bool can_free = !live.empty();
                            bool do_alloc = can_alloc;
                            if (can_alloc && can_free)
                            {
                                if (live.size() < burst / 3)
                                {
                                    do_alloc = true;
                                }
                                else if (live.size() > (burst * 3) / 4)
                                {
                                    do_alloc = (gen() & 3u) == 0u;
                                }
                                else
                                {
                                    do_alloc = (gen() & 1u) != 0u;
                                }
                            }
                            if (do_alloc)
                            {
                                const std::size_t align = kAlignments[align_dist(gen)];
                                const std::size_t sz = next_size(align);
                                std::byte* p = pool.allocate(sz, align);
                                ASSERT_NE(p, nullptr);
                                ASSERT_EQ(reinterpret_cast<std::uintptr_t>(p) % align, 0u);
                                const std::uint8_t tag =
                                    static_cast<std::uint8_t>((t * 41u + r + s) & 0xFFu);
                                paintSentinel(p, sz, tag);
                                live.push_back(LiveTagged{p, sz, tag});
                            }
                            else if (can_free)
                            {
                                const std::size_t idx = gen() % live.size();
                                const LiveTagged victim = live[idx];
                                live[idx] = live.back();
                                live.pop_back();
                                if (!checkSentinel(victim.ptr, victim.size, victim.tag))
                                {
                                    fail.record("Pool torture sentinel mismatch");
                                    return;
                                }
                                try
                                {
                                    pool.deallocate(victim.ptr);
                                }
                                catch (const std::exception& ex)
                                {
                                    fail.record(ex);
                                    return;
                                }
                            }
                        }
                    }
                    else
                    {
                        // P-burst-drain (+ stagger when mode == 2)
                        while (live.size() < burst && fail.ok())
                        {
                            const std::size_t align = kAlignments[align_dist(gen)];
                            const std::size_t sz = next_size(align);
                            std::byte* p = pool.allocate(sz, align);
                            ASSERT_NE(p, nullptr);
                            const std::uint8_t tag =
                                static_cast<std::uint8_t>((t + r + live.size()) & 0xFFu);
                            paintSentinel(p, sz, tag);
                            live.push_back(LiveTagged{p, sz, tag});
                        }
                        shuffleFreeOrder(live, gen);
                        while (!live.empty() && fail.ok())
                        {
                            const LiveTagged victim = live.back();
                            live.pop_back();
                            if (!checkSentinel(victim.ptr, victim.size, victim.tag))
                            {
                                fail.record("Pool torture sentinel mismatch on drain");
                                return;
                            }
                            try
                            {
                                pool.deallocate(victim.ptr);
                            }
                            catch (const std::exception& ex)
                            {
                                fail.record(ex);
                                return;
                            }
                            if (mode == 2)
                            {
                                staggerPause(gen);
                            }
                        }
                    }
                }

                leftovers[t] = std::move(live);
            });
        }

        for (auto& th : threads)
        {
            th.join();
        }
        stop_trim.store(true, std::memory_order_relaxed);
        trimmer.join();

        EXPECT_TRUE(fail.msg.empty()) << fail.msg;

        // P-handoff: shuffle leftovers across consumer threads.
        std::vector<LiveTagged> all;
        for (auto& vec : leftovers)
        {
            all.insert(all.end(), vec.begin(), vec.end());
        }
        std::mt19937 shuf(0xAADDF00Du);
        std::shuffle(all.begin(), all.end(), shuf);

        std::vector<std::thread> consumers;
        consumers.reserve(workers);
        const std::size_t total = all.size();
        for (std::size_t t = 0; t < workers; ++t)
        {
            const std::size_t begin = (total * t) / workers;
            const std::size_t end = (total * (t + 1)) / workers;
            consumers.emplace_back([&, begin, end]() {
                for (std::size_t i = begin; i < end; ++i)
                {
                    const LiveTagged& a = all[i];
                    ASSERT_TRUE(checkSentinel(a.ptr, a.size, a.tag));
                    try
                    {
                        pool.deallocate(a.ptr);
                    }
                    catch (const std::exception& ex)
                    {
                        fail.record(ex);
                        return;
                    }
                }
            });
        }
        for (auto& c : consumers)
        {
            c.join();
        }

        EXPECT_TRUE(fail.msg.empty()) << fail.msg;
        EXPECT_EQ(pool.live_allocation_count(), 0u);
        (void)pool.trim(1);
    }
} // namespace


TEST(BlockTest, MultiThreadTortureExternalLock)
{
    if constexpr (!mlvlib::lock_traits<DefaultSlabLock>::is_thread_safe)
    {
        GTEST_SKIP() << "DefaultSlabLock (" << mlvlib::lock_traits<DefaultSlabLock>::name
                     << ") is not thread-safe; skipping Block MT torture under null-st";
    }

    runBlockMtTorture<16, mlvlib::SpinLock>(16);
    runBlockMtTorture<16, std::mutex>(64);
    runBlockMtTorture<32, mlvlib::SpinLock>(32);
    runBlockMtTorture<64, std::mutex>(64);
    runBlockMtTorture<128, mlvlib::SpinLock>(128);
}


TEST(SlabTest, MultiThreadTortureSizeClassOnly)
{
    if constexpr (!mlvlib::lock_traits<DefaultSlabLock>::is_thread_safe)
    {
        GTEST_SKIP() << "DefaultSlabLock (" << mlvlib::lock_traits<DefaultSlabLock>::name
                     << ") is not thread-safe; skipping Slab MT torture under null-st";
    }

    // Size-class Slab only — no SlabProxy / ProxySlab in this suite.
    runSlabMtTorture<16, mlvlib::SpinLock>(64);
    runSlabMtTorture<16, std::mutex>(48);
    runSlabMtTorture<32, mlvlib::SpinLock>(32);
    runSlabMtTorture<64, std::mutex>(128);
    // Forced multi-shard oversubscription case.
    runSlabMtTorture<16, std::mutex>(64, /*shard_count=*/4);
}


TEST(PoolTest, MultiThreadTorturePatterns)
{
    if constexpr (!mlvlib::lock_traits<DefaultSlabLock>::is_thread_safe)
    {
        GTEST_SKIP() << "DefaultSlabLock (" << mlvlib::lock_traits<DefaultSlabLock>::name
                     << ") is not thread-safe; skipping Pool MT torture under null-st";
    }

    runPoolMtTorture<mlvlib::SpinLock>();
    runPoolMtTorture<std::mutex>();
}


// ===========================================================================
// Black-box API / class-interface boundary tests
//
// Only public Pool / factory / PoolAllocator / PMR surface. No header poking,
// freemap inspection, block/slot/generation hints, or other impl details.
// Complements white-box header/hint suites and the MT tortures above.
// ===========================================================================

namespace
{
    bool isPowerOfTwo(std::size_t n) noexcept
    {
        return n >= 1 && (n & (n - 1)) == 0;
    }

    void expectAligned(const void* p, std::size_t alignment)
    {
        ASSERT_NE(p, nullptr);
        ASSERT_TRUE(isPowerOfTwo(alignment));
        EXPECT_EQ(reinterpret_cast<std::uintptr_t>(p) % alignment, 0u);
    }
} // namespace


TEST(PoolApiBoundaryTest, AllocateHonorsAlignmentAndWritableSize)
{
    Pool pool;
    static constexpr std::size_t kSizes[] = {1, 7, 16, 64, 100, 4096, 16384};
    static constexpr std::size_t kAligns[] = {4, 8, 16, 32, 64, 128};

    std::vector<std::byte*> live;
    live.reserve(std::size(kSizes) * std::size(kAligns));

    for (std::size_t size : kSizes)
    {
        for (std::size_t align : kAligns)
        {
            std::byte* p = pool.allocate(size, align);
            expectAligned(p, align);
            // Observable contract: caller may write the full requested size.
            std::memset(p, 0xA5, size);
            EXPECT_EQ(static_cast<std::uint8_t>(p[0]), 0xA5);
            EXPECT_EQ(static_cast<std::uint8_t>(p[size - 1]), 0xA5);
            live.push_back(p);
        }
    }

    EXPECT_EQ(pool.live_allocation_count(), live.size());
    for (std::byte* p : live)
    {
        pool.deallocate(p);
    }
    EXPECT_EQ(pool.live_allocation_count(), 0u);
}


TEST(PoolApiBoundaryTest, AllocateRejectsInvalidAlignmentAndOversize)
{
    Pool pool;

    EXPECT_THROW(pool.allocate(16, 0), std::invalid_argument);
    EXPECT_THROW(pool.allocate(16, 3), std::invalid_argument);   // not power of two
    EXPECT_THROW(pool.allocate(16, 6), std::invalid_argument);
    EXPECT_THROW(pool.allocate(16, 256), std::invalid_argument); // > kMaxAlignment
    EXPECT_THROW(pool.allocate(kMaxAllocationBytes + 1), std::out_of_range);

    // Failures must not leak into the live counter.
    EXPECT_EQ(pool.live_allocation_count(), 0u);
}


TEST(PoolApiBoundaryTest, TryDeallocateNullForeignAndDoubleFree)
{
    Pool pool;

    EXPECT_TRUE(pool.try_deallocate(nullptr));
    EXPECT_NO_THROW(pool.deallocate(nullptr));

    std::byte stack[128]{};
    EXPECT_FALSE(pool.try_deallocate(stack + 16));
    EXPECT_THROW(pool.deallocate(stack + 16), std::invalid_argument);

    std::byte* p = pool.allocate(64);
    ASSERT_NE(p, nullptr);
    EXPECT_TRUE(pool.try_deallocate(p));
    EXPECT_EQ(pool.live_allocation_count(), 0u);

    EXPECT_FALSE(pool.try_deallocate(p));
    EXPECT_THROW(pool.deallocate(p), std::invalid_argument);
}


TEST(PoolApiBoundaryTest, CrossPoolFreeFailsClosed)
{
    Pool a;
    Pool b;

    std::byte* p = a.allocate(128, 32);
    expectAligned(p, 32);
    std::memset(p, 0x3C, 128);

    EXPECT_FALSE(b.try_deallocate(p));
    EXPECT_THROW(b.deallocate(p), std::invalid_argument);

    // Still owned by A — writable and freeable there.
    EXPECT_EQ(static_cast<std::uint8_t>(p[0]), 0x3C);
    EXPECT_TRUE(a.try_deallocate(p));
    EXPECT_EQ(a.live_allocation_count(), 0u);
    EXPECT_EQ(b.live_allocation_count(), 0u);
}


TEST(PoolApiBoundaryTest, TrimDoesNotDisturbLiveAllocs)
{
    Pool pool;

    std::vector<std::byte*> live;
    for (int i = 0; i < 256; ++i)
    {
        std::byte* p = pool.allocate(96, 16);
        expectAligned(p, 16);
        p[0] = static_cast<std::byte>(i & 0xFF);
        live.push_back(p);
    }
    const auto live_n = pool.live_allocation_count();
    const std::size_t retained_before = pool.getAllocatedMemory();
    ASSERT_GT(retained_before, 0u);

    // Quiet-point trim with live traffic outstanding must not free user pointers.
    (void)pool.trim(1);
    EXPECT_EQ(pool.live_allocation_count(), live_n);
    for (std::size_t i = 0; i < live.size(); ++i)
    {
        EXPECT_EQ(static_cast<std::uint8_t>(live[i][0]), static_cast<std::uint8_t>(i & 0xFF));
    }

    for (std::byte* p : live)
    {
        pool.deallocate(p);
    }
    EXPECT_EQ(pool.live_allocation_count(), 0u);

    (void)pool.trim(1);
    EXPECT_LE(pool.getAllocatedMemory(), retained_before);
}


TEST(PoolApiBoundaryTest, LargePathRoundTripViaPublicAllocate)
{
    // Size well above size-class ladders — still just Pool::allocate/deallocate.
    Pool pool;
    constexpr std::size_t kLarge = 32_KB;
    std::byte* p = pool.allocate(kLarge, 64);
    expectAligned(p, 64);
    std::memset(p, 0x5A, kLarge);
    EXPECT_EQ(static_cast<std::uint8_t>(p[0]), 0x5A);
    EXPECT_EQ(static_cast<std::uint8_t>(p[kLarge - 1]), 0x5A);
    EXPECT_EQ(pool.live_allocation_count(), 1u);
    pool.deallocate(p);
    EXPECT_EQ(pool.live_allocation_count(), 0u);
}


TEST(PoolApiBoundaryTest, SelectClassIndexMonotonicAtFixedAlign)
{
    // Public free function: larger footprints never select an earlier rung.
    for (std::size_t align : {std::size_t{16}, std::size_t{32}, std::size_t{64},
                              std::size_t{128}})
    {
        std::size_t prev = 0;
        bool saw_npos = false;
        for (std::size_t size = 1; size <= 40_KB; size = size < 256 ? size + 1
                                                                   : size + 64)
        {
            const std::size_t idx = selectClassIndex(size, align);
            if (idx == std::numeric_limits<std::size_t>::max())
            {
                saw_npos = true;
                continue;
            }
            EXPECT_FALSE(saw_npos) << "npos then valid for size=" << size;
            EXPECT_GE(idx, prev);
            prev = idx;
        }
    }
}


TEST(PoolApiBoundaryTest, PoolAllocatorVectorRoundTrip)
{
    Pool pool;
    {
        std::vector<int, PoolAllocator<int>> v(PoolAllocator<int>{pool});
        for (int i = 0; i < 1000; ++i)
        {
            v.push_back(i);
        }
        EXPECT_EQ(v.size(), 1000u);
        EXPECT_EQ(v.front(), 0);
        EXPECT_EQ(v.back(), 999);
        EXPECT_GT(pool.live_allocation_count(), 0u);
    }
    EXPECT_EQ(pool.live_allocation_count(), 0u);
}


TEST(PoolApiBoundaryTest, MultiThreadPublicApiChurn)
{
    if constexpr (!mlvlib::lock_traits<DefaultSlabLock>::is_thread_safe)
    {
        GTEST_SKIP() << "DefaultSlabLock (" << mlvlib::lock_traits<DefaultSlabLock>::name
                     << ") is not thread-safe";
    }

    using namespace spa_mt_torture;
    Pool pool;
    const std::size_t workers = configuredTestThreads();
    ASSERT_GT(workers, 0u);
    constexpr int kOps = 1500;

    FailState fail;
    std::vector<std::thread> threads;
    threads.reserve(workers);
    for (std::size_t t = 0; t < workers; ++t)
    {
        threads.emplace_back([&, t]() {
            try
            {
                std::mt19937 gen(threadSeed(t, 0xA11CEu));
                std::uniform_int_distribution<std::size_t> size_dist(1, 2048);
                std::uniform_int_distribution<int> align_pick(0, 4);
                static constexpr std::size_t kAligns[] = {8, 16, 32, 64, 128};
                const auto tag = static_cast<std::uint8_t>(t + 1);

                std::vector<LiveTagged> live;
                live.reserve(64);
                for (int i = 0; i < kOps; ++i)
                {
                    if (!fail.ok())
                    {
                        break;
                    }
                    const bool do_alloc =
                        live.empty() || ((gen() & 3u) != 0u) || live.size() < 8;
                    if (do_alloc)
                    {
                        const std::size_t align = kAligns[align_pick(gen)];
                        const std::size_t size = size_dist(gen);
                        std::byte* p = pool.allocate(size, align);
                        if (p == nullptr ||
                            (reinterpret_cast<std::uintptr_t>(p) % align) != 0u)
                        {
                            fail.record("allocate returned null or misaligned");
                            break;
                        }
                        paintSentinel(p, size, tag);
                        live.push_back(LiveTagged{p, size, tag});
                    }
                    else
                    {
                        const std::size_t idx = gen() % live.size();
                        LiveTagged item = live[idx];
                        if (!checkSentinel(item.ptr, item.size, item.tag))
                        {
                            fail.record("sentinel mismatch before free");
                            break;
                        }
                        if (!pool.try_deallocate(item.ptr))
                        {
                            fail.record("try_deallocate failed for live pointer");
                            break;
                        }
                        live[idx] = live.back();
                        live.pop_back();
                    }
                }
                for (const LiveTagged& item : live)
                {
                    if (!pool.try_deallocate(item.ptr))
                    {
                        fail.record("drain try_deallocate failed");
                        break;
                    }
                }
            }
            catch (const std::exception& ex)
            {
                fail.record(ex);
            }
        });
    }
    for (auto& th : threads)
    {
        th.join();
    }

    EXPECT_TRUE(fail.ok()) << fail.msg;
    EXPECT_EQ(pool.live_allocation_count(), 0u);
    (void)pool.trim(1);
}


TEST(PoolApiBoundaryTest, ConcurrentTrimWhileAllocating)
{
    if constexpr (!mlvlib::lock_traits<DefaultSlabLock>::is_thread_safe)
    {
        GTEST_SKIP() << "DefaultSlabLock (" << mlvlib::lock_traits<DefaultSlabLock>::name
                     << ") is not thread-safe";
    }

    using namespace spa_mt_torture;
    Pool pool;
    const std::size_t workers = configuredTestThreads();
    ASSERT_GT(workers, 0u);

    FailState fail;
    std::atomic<bool> stop{false};
    std::thread trimmer([&]() {
        while (!stop.load(std::memory_order_relaxed) && fail.ok())
        {
            (void)pool.trim(1);
            std::this_thread::yield();
        }
    });

    std::vector<std::thread> threads;
    threads.reserve(workers);
    for (std::size_t t = 0; t < workers; ++t)
    {
        threads.emplace_back([&, t]() {
            try
            {
                std::mt19937 gen(threadSeed(t, 0xB0A7u));
                const auto tag = static_cast<std::uint8_t>(0x40 + t);
                for (int round = 0; round < 40 && fail.ok(); ++round)
                {
                    std::vector<LiveTagged> batch;
                    batch.reserve(64);
                    for (int i = 0; i < 64; ++i)
                    {
                        const std::size_t size = 48 + (gen() % 200);
                        std::byte* p = pool.allocate(size, 16);
                        if (p == nullptr ||
                            (reinterpret_cast<std::uintptr_t>(p) % 16u) != 0u)
                        {
                            fail.record("allocate null/misaligned under trim");
                            return;
                        }
                        paintSentinel(p, size, tag);
                        batch.push_back(LiveTagged{p, size, tag});
                    }
                    shuffleInPlace(batch, gen);
                    for (const LiveTagged& item : batch)
                    {
                        if (!checkSentinel(item.ptr, item.size, item.tag))
                        {
                            fail.record("sentinel mismatch under concurrent trim");
                            return;
                        }
                        pool.deallocate(item.ptr);
                    }
                }
            }
            catch (const std::exception& ex)
            {
                fail.record(ex);
            }
        });
    }
    for (auto& th : threads)
    {
        th.join();
    }
    stop.store(true, std::memory_order_relaxed);
    trimmer.join();

    EXPECT_TRUE(fail.ok()) << fail.msg;
    EXPECT_EQ(pool.live_allocation_count(), 0u);
}


// MWL-16 Scenario A: ≥2 shared domains under concurrent cross-thread traffic.
// Four adjacent stack Pools + N workers rotating/randomizing pool_id; sentinel
// integrity; wrong-pool try_deallocate must fail closed; rotating trim.
TEST(PoolApiBoundaryTest, FourPoolMultiThreadDomainIsolation)
{
    if constexpr (!mlvlib::lock_traits<DefaultSlabLock>::is_thread_safe)
    {
        GTEST_SKIP() << "DefaultSlabLock (" << mlvlib::lock_traits<DefaultSlabLock>::name
                     << ") is not thread-safe";
    }

    using namespace spa_mt_torture;
    constexpr std::size_t kPools = 4;
    Pool pools[kPools];
    const std::size_t workers = configuredTestThreads();
    ASSERT_GT(workers, 0u);
    constexpr int kOps = 1200;

    struct LiveAcrossPool
    {
        std::size_t pool_id{0};
        std::byte* ptr{nullptr};
        std::size_t size{0};
        std::uint8_t tag{0};
    };

    FailState fail;
    std::atomic<bool> stop_trim{false};
    std::thread trimmer([&]() {
        std::size_t rotating = 0;
        while (!stop_trim.load(std::memory_order_relaxed) && fail.ok())
        {
            (void)pools[rotating % kPools].trim(1);
            ++rotating;
            std::this_thread::yield();
        }
    });

    std::vector<std::thread> threads;
    threads.reserve(workers);
    for (std::size_t t = 0; t < workers; ++t)
    {
        threads.emplace_back([&, t]() {
            try
            {
                std::mt19937 gen(threadSeed(t, 0x4F001u));
                std::uniform_int_distribution<std::size_t> size_dist(1, 2048);
                std::uniform_int_distribution<int> align_pick(0, 4);
                static constexpr std::size_t kAligns[] = {8, 16, 32, 64, 128};
                const auto tag = static_cast<std::uint8_t>(0x10 + t);

                std::vector<LiveAcrossPool> live;
                live.reserve(64);
                for (int i = 0; i < kOps && fail.ok(); ++i)
                {
                    // Mix rotating affinity with RNG so every pool sees many threads.
                    const std::size_t pool_id =
                        ((gen() & 1u) != 0u) ? ((t + static_cast<std::size_t>(i)) % kPools)
                                             : (gen() % kPools);

                    const bool do_alloc =
                        live.empty() || ((gen() & 3u) != 0u) || live.size() < 8;
                    if (do_alloc)
                    {
                        const std::size_t align = kAligns[align_pick(gen)];
                        const std::size_t size = size_dist(gen);
                        std::byte* p = pools[pool_id].allocate(size, align);
                        if (p == nullptr ||
                            (reinterpret_cast<std::uintptr_t>(p) % align) != 0u)
                        {
                            fail.record("multi-pool allocate null or misaligned");
                            break;
                        }
                        paintSentinel(p, size, tag);
                        live.push_back(LiveAcrossPool{pool_id, p, size, tag});

                        // Occasional deliberate wrong-pool free while owner still holds.
                        if (!live.empty() && (gen() % 17u) == 0u)
                        {
                            const LiveAcrossPool& probe = live[gen() % live.size()];
                            const std::size_t wrong =
                                (probe.pool_id + 1u + (gen() % (kPools - 1u))) % kPools;
                            if (pools[wrong].try_deallocate(probe.ptr))
                            {
                                // Regression path: pointer may already be freed. Do not
                                // fall through to drain (sentinel / second free = UAF).
                                fail.record("wrong-pool try_deallocate unexpectedly succeeded");
                                return;
                            }
                        }
                    }
                    else
                    {
                        const std::size_t idx = gen() % live.size();
                        LiveAcrossPool item = live[idx];
                        if (!checkSentinel(item.ptr, item.size, item.tag))
                        {
                            fail.record("multi-pool sentinel mismatch before free");
                            break;
                        }
                        if (!pools[item.pool_id].try_deallocate(item.ptr))
                        {
                            fail.record("matching-pool try_deallocate failed");
                            break;
                        }
                        live[idx] = live.back();
                        live.pop_back();
                    }
                }
                for (const LiveAcrossPool& item : live)
                {
                    if (!checkSentinel(item.ptr, item.size, item.tag))
                    {
                        fail.record("multi-pool sentinel mismatch on drain");
                        break;
                    }
                    if (!pools[item.pool_id].try_deallocate(item.ptr))
                    {
                        fail.record("multi-pool drain try_deallocate failed");
                        break;
                    }
                }
            }
            catch (const std::exception& ex)
            {
                fail.record(ex);
            }
        });
    }
    for (auto& th : threads)
    {
        th.join();
    }
    stop_trim.store(true, std::memory_order_relaxed);
    trimmer.join();

    EXPECT_TRUE(fail.ok()) << fail.msg;
    // Skip live-count asserts when a worker aborted after a wrong-pool free:
    // remaining owned allocs are reclaimed by ~Pool, not drained by that worker.
    if (fail.ok())
    {
        for (std::size_t i = 0; i < kPools; ++i)
        {
            EXPECT_EQ(pools[i].live_allocation_count(), 0u) << "pool " << i;
        }
    }
}


// MWL-16 Scenario B: N NullLock private domains — thread i only touches pools[i],
// all concurrent. Catches global/static crosstalk / freemap isolation without
// shared-pool locking (NullLock is not thread-safe; domains must stay private).
TEST(PoolApiBoundaryTest, NullLockPrivatePoolPerThreadIsolation)
{
    using namespace spa_mt_torture;
    const std::size_t n = configuredTestThreads();
    ASSERT_GT(n, 0u);
    constexpr int kOps = 1500;

    std::vector<std::unique_ptr<Pool>> pools;
    pools.reserve(n);
    for (std::size_t i = 0; i < n; ++i)
    {
        pools.push_back(std::make_unique<Pool>(std::in_place_type<mlvlib::NullLock>));
        ASSERT_FALSE(pools.back()->isThreadSafe());
        EXPECT_EQ(pools.back()->lockPolicyName(), mlvlib::lock_traits<mlvlib::NullLock>::name);
    }

    FailState fail;
    std::vector<std::thread> threads;
    threads.reserve(n);
    for (std::size_t t = 0; t < n; ++t)
    {
        threads.emplace_back([&, t]() {
            try
            {
                Pool& pool = *pools[t];
                std::mt19937 gen(threadSeed(t, 0xA011u));
                std::uniform_int_distribution<std::size_t> size_dist(1, 1024);
                std::uniform_int_distribution<int> align_pick(0, 4);
                static constexpr std::size_t kAligns[] = {8, 16, 32, 64, 128};
                const auto tag = static_cast<std::uint8_t>(0x80 + (t & 0x7Fu));

                std::vector<LiveTagged> live;
                live.reserve(64);
                for (int i = 0; i < kOps && fail.ok(); ++i)
                {
                    const bool do_alloc =
                        live.empty() || ((gen() & 3u) != 0u) || live.size() < 8;
                    if (do_alloc)
                    {
                        const std::size_t align = kAligns[align_pick(gen)];
                        const std::size_t size = size_dist(gen);
                        std::byte* p = pool.allocate(size, align);
                        if (p == nullptr ||
                            (reinterpret_cast<std::uintptr_t>(p) % align) != 0u)
                        {
                            fail.record("NullLock private allocate null or misaligned");
                            break;
                        }
                        paintSentinel(p, size, tag);
                        live.push_back(LiveTagged{p, size, tag});
                    }
                    else
                    {
                        const std::size_t idx = gen() % live.size();
                        LiveTagged item = live[idx];
                        if (!checkSentinel(item.ptr, item.size, item.tag))
                        {
                            fail.record("NullLock private sentinel mismatch before free");
                            break;
                        }
                        if (!pool.try_deallocate(item.ptr))
                        {
                            fail.record("NullLock private try_deallocate failed");
                            break;
                        }
                        live[idx] = live.back();
                        live.pop_back();
                    }

                    if ((i % 64) == 0)
                    {
                        (void)pool.trim(1);
                    }
                }
                for (const LiveTagged& item : live)
                {
                    if (!checkSentinel(item.ptr, item.size, item.tag))
                    {
                        fail.record("NullLock private sentinel mismatch on drain");
                        break;
                    }
                    if (!pool.try_deallocate(item.ptr))
                    {
                        fail.record("NullLock private drain try_deallocate failed");
                        break;
                    }
                }
            }
            catch (const std::exception& ex)
            {
                fail.record(ex);
            }
        });
    }
    for (auto& th : threads)
    {
        th.join();
    }

    EXPECT_TRUE(fail.ok()) << fail.msg;
    for (std::size_t i = 0; i < n; ++i)
    {
        EXPECT_EQ(pools[i]->live_allocation_count(), 0u) << "pool " << i;
    }
}


// ---------------------------------------------------------------------------
// Phase 1.7 — Multi-Arena / MT lock-policy stress (beyond slice 1)
// Mirrors PoolApiBoundary MT scenarios; sizes stay within ladder max (no Proxy).
// ---------------------------------------------------------------------------

TEST(ArenaApiBoundaryTest, MultiThreadPublicApiChurn)
{
    if constexpr (!mlvlib::lock_traits<DefaultSlabLock>::is_thread_safe)
    {
        GTEST_SKIP() << "DefaultSlabLock (" << mlvlib::lock_traits<DefaultSlabLock>::name
                     << ") is not thread-safe";
    }

    using namespace spa_mt_torture;
    Arena arena;
    const std::size_t workers = configuredTestThreads();
    ASSERT_GT(workers, 0u);
    constexpr int kOps = 1500;

    FailState fail;
    std::vector<std::thread> threads;
    threads.reserve(workers);
    for (std::size_t t = 0; t < workers; ++t)
    {
        threads.emplace_back([&, t]() {
            try
            {
                std::mt19937 gen(threadSeed(t, 0xA7E1Cu));
                std::uniform_int_distribution<int> align_pick(0, 4);
                static constexpr std::size_t kAligns[] = {8, 16, 32, 64, 128};
                const auto tag = static_cast<std::uint8_t>(t + 1);

                std::vector<LiveTagged> live;
                live.reserve(64);
                for (int i = 0; i < kOps; ++i)
                {
                    if (!fail.ok())
                    {
                        break;
                    }
                    const bool do_alloc =
                        live.empty() || ((gen() & 3u) != 0u) || live.size() < 8;
                    if (do_alloc)
                    {
                        const std::size_t align = kAligns[align_pick(gen)];
                        const std::size_t max_bytes = maxSizeClassUserBytes(align);
                        std::uniform_int_distribution<std::size_t> size_dist(
                            1, max_bytes > 1 ? max_bytes : 1);
                        const std::size_t size = size_dist(gen);
                        std::byte* p = arena.allocate(size, align);
                        if (p == nullptr ||
                            (reinterpret_cast<std::uintptr_t>(p) % align) != 0u)
                        {
                            fail.record("arena allocate returned null or misaligned");
                            break;
                        }
                        paintSentinel(p, size, tag);
                        live.push_back(LiveTagged{p, size, tag});
                    }
                    else
                    {
                        const std::size_t idx = gen() % live.size();
                        LiveTagged item = live[idx];
                        if (!checkSentinel(item.ptr, item.size, item.tag))
                        {
                            fail.record("arena sentinel mismatch before free");
                            break;
                        }
                        if (!arena.try_deallocate(item.ptr))
                        {
                            fail.record("arena try_deallocate failed for live pointer");
                            break;
                        }
                        live[idx] = live.back();
                        live.pop_back();
                    }
                }
                for (const LiveTagged& item : live)
                {
                    if (!arena.try_deallocate(item.ptr))
                    {
                        fail.record("arena drain try_deallocate failed");
                        break;
                    }
                }
            }
            catch (const std::exception& ex)
            {
                fail.record(ex);
            }
        });
    }
    for (auto& th : threads)
    {
        th.join();
    }

    EXPECT_TRUE(fail.ok()) << fail.msg;
    EXPECT_EQ(arena.live_allocation_count(), 0u);
    (void)arena.trim(1);
}


TEST(ArenaApiBoundaryTest, ConcurrentTrimWhileAllocating)
{
    if constexpr (!mlvlib::lock_traits<DefaultSlabLock>::is_thread_safe)
    {
        GTEST_SKIP() << "DefaultSlabLock (" << mlvlib::lock_traits<DefaultSlabLock>::name
                     << ") is not thread-safe";
    }

    using namespace spa_mt_torture;
    Arena arena;
    const std::size_t workers = configuredTestThreads();
    ASSERT_GT(workers, 0u);

    FailState fail;
    std::atomic<bool> stop{false};
    std::thread trimmer([&]() {
        while (!stop.load(std::memory_order_relaxed) && fail.ok())
        {
            (void)arena.trim(1);
            std::this_thread::yield();
        }
    });

    std::vector<std::thread> threads;
    threads.reserve(workers);
    for (std::size_t t = 0; t < workers; ++t)
    {
        threads.emplace_back([&, t]() {
            try
            {
                std::mt19937 gen(threadSeed(t, 0xB0A7Au));
                const auto tag = static_cast<std::uint8_t>(0x40 + t);
                for (int round = 0; round < 40 && fail.ok(); ++round)
                {
                    std::vector<LiveTagged> batch;
                    batch.reserve(64);
                    for (int i = 0; i < 64; ++i)
                    {
                        const std::size_t size = 48 + (gen() % 200);
                        std::byte* p = arena.allocate(size, 16);
                        if (p == nullptr ||
                            (reinterpret_cast<std::uintptr_t>(p) % 16u) != 0u)
                        {
                            fail.record("arena allocate null/misaligned under trim");
                            return;
                        }
                        paintSentinel(p, size, tag);
                        batch.push_back(LiveTagged{p, size, tag});
                    }
                    shuffleInPlace(batch, gen);
                    for (const LiveTagged& item : batch)
                    {
                        if (!checkSentinel(item.ptr, item.size, item.tag))
                        {
                            fail.record("arena sentinel mismatch under concurrent trim");
                            return;
                        }
                        arena.deallocate(item.ptr);
                    }
                }
            }
            catch (const std::exception& ex)
            {
                fail.record(ex);
            }
        });
    }
    for (auto& th : threads)
    {
        th.join();
    }
    stop.store(true, std::memory_order_relaxed);
    trimmer.join();

    EXPECT_TRUE(fail.ok()) << fail.msg;
    EXPECT_EQ(arena.live_allocation_count(), 0u);
}


// Four adjacent stack Arenas + N workers; wrong-arena try_deallocate fail-closed;
// rotating trim. Arena-specific: sizes capped to ladder max.
TEST(ArenaApiBoundaryTest, FourArenaMultiThreadDomainIsolation)
{
    if constexpr (!mlvlib::lock_traits<DefaultSlabLock>::is_thread_safe)
    {
        GTEST_SKIP() << "DefaultSlabLock (" << mlvlib::lock_traits<DefaultSlabLock>::name
                     << ") is not thread-safe";
    }

    using namespace spa_mt_torture;
    constexpr std::size_t kArenas = 4;
    Arena arenas[kArenas];
    const std::size_t workers = configuredTestThreads();
    ASSERT_GT(workers, 0u);
    constexpr int kOps = 1200;

    struct LiveAcrossArena
    {
        std::size_t arena_id{0};
        std::byte* ptr{nullptr};
        std::size_t size{0};
        std::uint8_t tag{0};
    };

    FailState fail;
    std::atomic<bool> stop_trim{false};
    std::thread trimmer([&]() {
        std::size_t rotating = 0;
        while (!stop_trim.load(std::memory_order_relaxed) && fail.ok())
        {
            (void)arenas[rotating % kArenas].trim(1);
            ++rotating;
            std::this_thread::yield();
        }
    });

    std::vector<std::thread> threads;
    threads.reserve(workers);
    for (std::size_t t = 0; t < workers; ++t)
    {
        threads.emplace_back([&, t]() {
            try
            {
                std::mt19937 gen(threadSeed(t, 0x4A7E1u));
                std::uniform_int_distribution<int> align_pick(0, 4);
                static constexpr std::size_t kAligns[] = {8, 16, 32, 64, 128};
                const auto tag = static_cast<std::uint8_t>(0x10 + t);

                std::vector<LiveAcrossArena> live;
                live.reserve(64);
                for (int i = 0; i < kOps && fail.ok(); ++i)
                {
                    const std::size_t arena_id =
                        ((gen() & 1u) != 0u) ? ((t + static_cast<std::size_t>(i)) % kArenas)
                                             : (gen() % kArenas);

                    const bool do_alloc =
                        live.empty() || ((gen() & 3u) != 0u) || live.size() < 8;
                    if (do_alloc)
                    {
                        const std::size_t align = kAligns[align_pick(gen)];
                        const std::size_t max_bytes = maxSizeClassUserBytes(align);
                        std::uniform_int_distribution<std::size_t> size_dist(
                            1, max_bytes > 1 ? max_bytes : 1);
                        const std::size_t size = size_dist(gen);
                        std::byte* p = arenas[arena_id].allocate(size, align);
                        if (p == nullptr ||
                            (reinterpret_cast<std::uintptr_t>(p) % align) != 0u)
                        {
                            fail.record("multi-arena allocate null or misaligned");
                            break;
                        }
                        paintSentinel(p, size, tag);
                        live.push_back(LiveAcrossArena{arena_id, p, size, tag});

                        if (!live.empty() && (gen() % 17u) == 0u)
                        {
                            const LiveAcrossArena& probe = live[gen() % live.size()];
                            const std::size_t wrong =
                                (probe.arena_id + 1u + (gen() % (kArenas - 1u))) % kArenas;
                            if (arenas[wrong].try_deallocate(probe.ptr))
                            {
                                fail.record("wrong-arena try_deallocate unexpectedly succeeded");
                                return;
                            }
                        }
                    }
                    else
                    {
                        const std::size_t idx = gen() % live.size();
                        LiveAcrossArena item = live[idx];
                        if (!checkSentinel(item.ptr, item.size, item.tag))
                        {
                            fail.record("multi-arena sentinel mismatch before free");
                            break;
                        }
                        if (!arenas[item.arena_id].try_deallocate(item.ptr))
                        {
                            fail.record("matching-arena try_deallocate failed");
                            break;
                        }
                        live[idx] = live.back();
                        live.pop_back();
                    }
                }
                for (const LiveAcrossArena& item : live)
                {
                    if (!checkSentinel(item.ptr, item.size, item.tag))
                    {
                        fail.record("multi-arena sentinel mismatch on drain");
                        break;
                    }
                    if (!arenas[item.arena_id].try_deallocate(item.ptr))
                    {
                        fail.record("multi-arena drain try_deallocate failed");
                        break;
                    }
                }
            }
            catch (const std::exception& ex)
            {
                fail.record(ex);
            }
        });
    }
    for (auto& th : threads)
    {
        th.join();
    }
    stop_trim.store(true, std::memory_order_relaxed);
    trimmer.join();

    EXPECT_TRUE(fail.ok()) << fail.msg;
    if (fail.ok())
    {
        for (std::size_t i = 0; i < kArenas; ++i)
        {
            EXPECT_EQ(arenas[i].live_allocation_count(), 0u) << "arena " << i;
        }
    }
}


// N NullLock private Arenas — thread i only touches arenas[i], all concurrent.
TEST(ArenaApiBoundaryTest, NullLockPrivateArenaPerThreadIsolation)
{
    using namespace spa_mt_torture;
    const std::size_t n = configuredTestThreads();
    ASSERT_GT(n, 0u);
    constexpr int kOps = 1500;

    std::vector<std::unique_ptr<Arena>> arenas;
    arenas.reserve(n);
    for (std::size_t i = 0; i < n; ++i)
    {
        arenas.push_back(std::make_unique<Arena>(std::in_place_type<mlvlib::NullLock>));
        ASSERT_FALSE(arenas.back()->isThreadSafe());
        EXPECT_EQ(arenas.back()->lockPolicyName(), mlvlib::lock_traits<mlvlib::NullLock>::name);
    }

    FailState fail;
    std::vector<std::thread> threads;
    threads.reserve(n);
    for (std::size_t t = 0; t < n; ++t)
    {
        threads.emplace_back([&, t]() {
            try
            {
                Arena& arena = *arenas[t];
                std::mt19937 gen(threadSeed(t, 0xA011Au));
                std::uniform_int_distribution<int> align_pick(0, 4);
                static constexpr std::size_t kAligns[] = {8, 16, 32, 64, 128};
                const auto tag = static_cast<std::uint8_t>(0x80 + (t & 0x7Fu));

                std::vector<LiveTagged> live;
                live.reserve(64);
                for (int i = 0; i < kOps && fail.ok(); ++i)
                {
                    const bool do_alloc =
                        live.empty() || ((gen() & 3u) != 0u) || live.size() < 8;
                    if (do_alloc)
                    {
                        const std::size_t align = kAligns[align_pick(gen)];
                        const std::size_t max_bytes = maxSizeClassUserBytes(align);
                        std::uniform_int_distribution<std::size_t> size_dist(
                            1, max_bytes > 1 ? max_bytes : 1);
                        const std::size_t size = size_dist(gen);
                        std::byte* p = arena.allocate(size, align);
                        if (p == nullptr ||
                            (reinterpret_cast<std::uintptr_t>(p) % align) != 0u)
                        {
                            fail.record("NullLock private arena allocate null or misaligned");
                            break;
                        }
                        paintSentinel(p, size, tag);
                        live.push_back(LiveTagged{p, size, tag});
                    }
                    else
                    {
                        const std::size_t idx = gen() % live.size();
                        LiveTagged item = live[idx];
                        if (!checkSentinel(item.ptr, item.size, item.tag))
                        {
                            fail.record("NullLock private arena sentinel mismatch before free");
                            break;
                        }
                        if (!arena.try_deallocate(item.ptr))
                        {
                            fail.record("NullLock private arena try_deallocate failed");
                            break;
                        }
                        live[idx] = live.back();
                        live.pop_back();
                    }

                    if ((i % 64) == 0)
                    {
                        (void)arena.trim(1);
                    }
                }
                for (const LiveTagged& item : live)
                {
                    if (!checkSentinel(item.ptr, item.size, item.tag))
                    {
                        fail.record("NullLock private arena sentinel mismatch on drain");
                        break;
                    }
                    if (!arena.try_deallocate(item.ptr))
                    {
                        fail.record("NullLock private arena drain try_deallocate failed");
                        break;
                    }
                }
            }
            catch (const std::exception& ex)
            {
                fail.record(ex);
            }
        });
    }
    for (auto& th : threads)
    {
        th.join();
    }

    EXPECT_TRUE(fail.ok()) << fail.msg;
    for (std::size_t i = 0; i < n; ++i)
    {
        EXPECT_EQ(arenas[i]->live_allocation_count(), 0u) << "arena " << i;
    }
}


// Arena-specific: concurrent reset bumps epoch; outstanding unique_arena_ptrs no-op;
// fresh allocs after barrier still succeed. Workers pause across reset (no UAF).
TEST(ArenaApiBoundaryTest, ConcurrentResetEpochWithTrackedDeleters)
{
    if constexpr (!mlvlib::lock_traits<DefaultSlabLock>::is_thread_safe)
    {
        GTEST_SKIP() << "DefaultSlabLock (" << mlvlib::lock_traits<DefaultSlabLock>::name
                     << ") is not thread-safe";
    }

    using namespace spa_mt_torture;
    Arena arena;
    const std::size_t workers = configuredTestThreads();
    ASSERT_GT(workers, 0u);
    constexpr int kPhases = 8;
    constexpr int kAllocsPerPhase = 64;

    FailState fail;
    std::atomic<std::size_t> phase{0};
    std::atomic<std::size_t> arrived{0};
    std::atomic<std::size_t> released{0};

    auto barrier = [&](std::size_t target_phase) {
        arrived.fetch_add(1, std::memory_order_acq_rel);
        while (phase.load(std::memory_order_acquire) < target_phase)
        {
            if (!fail.ok())
            {
                return;
            }
            std::this_thread::yield();
        }
        released.fetch_add(1, std::memory_order_acq_rel);
    };

    std::thread resetter([&]() {
        try
        {
            for (int p = 0; p < kPhases; ++p)
            {
                while (arrived.load(std::memory_order_acquire) < workers * static_cast<std::size_t>(p + 1) &&
                       fail.ok())
                {
                    std::this_thread::yield();
                }
                if (!fail.ok())
                {
                    break;
                }
                // All workers have dropped their phase-p ptrs (or will no-op after reset).
                arena.reset();
                phase.fetch_add(1, std::memory_order_release);
                while (released.load(std::memory_order_acquire) <
                           workers * static_cast<std::size_t>(p + 1) &&
                       fail.ok())
                {
                    std::this_thread::yield();
                }
            }
        }
        catch (const std::exception& ex)
        {
            fail.record(ex);
        }
    });

    std::vector<std::thread> threads;
    threads.reserve(workers);
    for (std::size_t t = 0; t < workers; ++t)
    {
        (void)t;
        threads.emplace_back([&]() {
            try
            {
                for (int p = 0; p < kPhases && fail.ok(); ++p)
                {
                    std::vector<unique_arena_ptr<ArenaDtorProbe>> held;
                    held.reserve(kAllocsPerPhase);
                    for (int i = 0; i < kAllocsPerPhase; ++i)
                    {
                        held.push_back(make_arena_unique<ArenaDtorProbe>(arena));
                        if (!held.back())
                        {
                            fail.record("make_arena_unique failed under MT reset stress");
                            return;
                        }
                    }
                    // Drop owners before reset so ~T runs while alive; leftover
                    // would no-op after epoch bump (covered by slice-1 dispose tests).
                    held.clear();
                    barrier(static_cast<std::size_t>(p + 1));
                }
            }
            catch (const std::exception& ex)
            {
                fail.record(ex);
            }
        });
    }

    for (auto& th : threads)
    {
        th.join();
    }
    resetter.join();

    EXPECT_TRUE(fail.ok()) << fail.msg;
    EXPECT_TRUE(arena.is_alive());
    auto fresh = make_arena_unique<ArenaDtorProbe>(arena);
    ASSERT_TRUE(fresh);
    EXPECT_TRUE(fresh.get_deleter().token.alive());
    fresh.reset();
    EXPECT_EQ(arena.live_allocation_count(), 0u);
}


void pre_test()
{
    println("Running pre-test setup...");
}


int main(int argc, char** argv)
{
    pre_test();

    // Bench-style --threads=N (also SPALLOCATOR_TEST_THREADS); strip before gtest.
    spa_mt_torture::applyTestThreadArgs(argc, argv);

    testing::InitGoogleTest(&argc, argv);
    return RUN_ALL_TESTS();
}
