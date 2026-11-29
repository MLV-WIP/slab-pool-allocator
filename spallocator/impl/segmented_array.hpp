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

#ifndef SPALLOCATOR_IMPL_SEGMENTED_ARRAY_HPP_
#define SPALLOCATOR_IMPL_SEGMENTED_ARRAY_HPP_

#include <array>
#include <atomic>
#include <bit>
#include <cstddef>

#include "impl/helper.hpp"


namespace spallocator
{

    // Pointer-stable geometric 2-level directory: segment `s` holds
    // (1 << FirstShift) << s elements, allocated on demand and freed only in
    // ~SegmentedArray(). Once allocated, elements never move, allowing lock-free
    // O(1) indexed access after an acquire load of capacity().
    //
    // Thread-safety contract:
    //   - Writers serialize ensureElementStorage() and setCapacity() externally.
    //   - Concurrent readers observe `idx < capacity(std::memory_order_acquire)`
    //     and then index operator[](idx) without locking.
    template<typename T, std::size_t FirstShift = 3, std::size_t MaxSegments = 18>
    class SegmentedArray
    {
    public: // constants
        static constexpr std::size_t kFirstSegmentShift{FirstShift};
        static constexpr std::size_t kFirstSegmentSize{std::size_t{1} << FirstShift};
        static constexpr std::size_t kMaxSegments{MaxSegments};
        static constexpr std::size_t kMaxElements{
            kFirstSegmentSize * ((std::size_t{1} << MaxSegments) - 1)};

    public: // construction & destruction
        SegmentedArray() noexcept;
        ~SegmentedArray() noexcept;

    public: // element access & capacity
        // Lock-free O(1) lookup. Caller must have observed idx < capacity(acquire)
        // or hold the writer lock that serializes growth.
        SPALLOCATOR_ALWAYS_INLINE T& operator[](std::size_t idx) noexcept;
        SPALLOCATOR_ALWAYS_INLINE const T& operator[](std::size_t idx) const noexcept;

        std::size_t capacity(std::memory_order order = std::memory_order_acquire) const noexcept;
        std::size_t capacityRelaxed() const noexcept;
        void setCapacity(std::size_t new_cap,
                         std::memory_order order = std::memory_order_release) noexcept;

        // Allocate the backing segment covering `idx` if not yet present.
        // Caller must serialize concurrent writers externally.
        void ensureElementStorage(std::size_t idx);

        // --- Internal implementation ---

    private: // non-copyable / non-movable
        SegmentedArray(const SegmentedArray&) = delete;
        SegmentedArray& operator=(const SegmentedArray&) = delete;
        SegmentedArray(SegmentedArray&&) = delete;
        SegmentedArray& operator=(SegmentedArray&&) = delete;

    private: // geometric indexing helpers
        static constexpr std::size_t segmentSize(std::size_t seg) noexcept { return kFirstSegmentSize << seg; }
        static constexpr std::size_t segmentIndex(std::size_t idx) noexcept;
        static constexpr std::size_t segmentOffset(std::size_t idx, std::size_t seg) noexcept;

    private: // data members (read-mostly hot directory; keep capacity_ + segments_[0..] contiguous)
        std::atomic<std::size_t> capacity_{0};
        std::array<std::atomic<T*>, MaxSegments> segments_{};
    };


    // ---------------------------------------------------------------------------
    // SegmentedArray — Construction & destruction
    // ---------------------------------------------------------------------------

    template<typename T, std::size_t FirstShift, std::size_t MaxSegments>
    inline SegmentedArray<T, FirstShift, MaxSegments>::SegmentedArray() noexcept
    {
        for (auto& seg : segments_)
        {
            seg.store(nullptr, std::memory_order_relaxed);
        }
    }

    template<typename T, std::size_t FirstShift, std::size_t MaxSegments>
    inline SegmentedArray<T, FirstShift, MaxSegments>::~SegmentedArray() noexcept
    {
        for (auto& seg : segments_)
        {
            delete[] seg.load(std::memory_order_relaxed);
        }
    }


    // ---------------------------------------------------------------------------
    // SegmentedArray — Element access & capacity
    // ---------------------------------------------------------------------------

    template<typename T, std::size_t FirstShift, std::size_t MaxSegments>
    inline T& SegmentedArray<T, FirstShift, MaxSegments>::operator[](std::size_t idx) noexcept
    {
        const std::size_t seg = segmentIndex(idx);
        const std::size_t off = segmentOffset(idx, seg);
        return segments_[seg].load(std::memory_order_relaxed)[off];
    }

    template<typename T, std::size_t FirstShift, std::size_t MaxSegments>
    inline const T&
    SegmentedArray<T, FirstShift, MaxSegments>::operator[](std::size_t idx) const noexcept
    {
        const std::size_t seg = segmentIndex(idx);
        const std::size_t off = segmentOffset(idx, seg);
        return segments_[seg].load(std::memory_order_relaxed)[off];
    }

    template<typename T, std::size_t FirstShift, std::size_t MaxSegments>
    inline std::size_t
    SegmentedArray<T, FirstShift, MaxSegments>::capacity(std::memory_order order) const noexcept
    {
        return capacity_.load(order);
    }

    template<typename T, std::size_t FirstShift, std::size_t MaxSegments>
    inline std::size_t
    SegmentedArray<T, FirstShift, MaxSegments>::capacityRelaxed() const noexcept
    {
        return capacity_.load(std::memory_order_relaxed);
    }

    template<typename T, std::size_t FirstShift, std::size_t MaxSegments>
    inline void SegmentedArray<T, FirstShift, MaxSegments>::setCapacity(
        std::size_t new_cap, std::memory_order order) noexcept
    {
        capacity_.store(new_cap, order);
    }

    template<typename T, std::size_t FirstShift, std::size_t MaxSegments>
    inline void SegmentedArray<T, FirstShift, MaxSegments>::ensureElementStorage(std::size_t idx)
    {
        const std::size_t seg = segmentIndex(idx);
        if (segments_[seg].load(std::memory_order_relaxed) == nullptr)
        {
            T* seg_ptr = new T[segmentSize(seg)];
            segments_[seg].store(seg_ptr, std::memory_order_release);
        }
    }


    // ---------------------------------------------------------------------------
    // SegmentedArray — Internal helpers
    // ---------------------------------------------------------------------------

    template<typename T, std::size_t FirstShift, std::size_t MaxSegments>
    constexpr std::size_t
    SegmentedArray<T, FirstShift, MaxSegments>::segmentIndex(std::size_t idx) noexcept
    {
        return static_cast<std::size_t>(std::bit_width(idx + kFirstSegmentSize))
            - (kFirstSegmentShift + 1);
    }

    template<typename T, std::size_t FirstShift, std::size_t MaxSegments>
    constexpr std::size_t
    SegmentedArray<T, FirstShift, MaxSegments>::segmentOffset(std::size_t idx,
                                                              std::size_t seg) noexcept
    {
        return (idx + kFirstSegmentSize) - (kFirstSegmentSize << seg);
    }

} // namespace spallocator

#endif // SPALLOCATOR_IMPL_SEGMENTED_ARRAY_HPP_
