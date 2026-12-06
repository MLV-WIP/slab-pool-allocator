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

#ifndef SPALLOCATOR_IMPL_DYN_BITSET_HPP_
#define SPALLOCATOR_IMPL_DYN_BITSET_HPP_

#include <bit>
#include <cstddef>
#include <cstdint>
#include <vector>


namespace spallocator
{

    // Runtime-sized bit vector over uint64_t words. Used for per-Slab Block
    // availability tracking so empty size classes do not embed bitset<max_blocks>
    // (~128 KiB for 4 KiB Blocks). Word ops are load/mask/store; find_next_set
    // scans 64 blocks per word with std::countr_zero.
    class DynBitset
    {
    public: // constants
        static constexpr std::size_t kWordBits = 64;

    public: // bit operations & search
        [[nodiscard]] bool test(std::size_t bit) const noexcept;
        void set(std::size_t bit) noexcept;
        void reset(std::size_t bit) noexcept;

        // Next set bit at or after `start`. Returns size() if none.
        [[nodiscard]] std::size_t find_next_set(std::size_t start) const noexcept;

        // Highest set bit strictly below `before`. Returns size() if none.
        [[nodiscard]] std::size_t find_prev_set(std::size_t before) const noexcept;

    public: // capacity & growth
        // Reserve word storage for at least `num_bits` bits without changing size().
        void reserve(std::size_t num_bits);

        // Append one bit valued 1 or 0 (grows word storage geometrically).
        void push_set();
        void push_clear();

        // Remove the highest bit and clear it (used when trim() compacts trailing shells).
        void pop_back() noexcept;

        // Release excess word storage above size() (best-effort during trim()).
        void shrink_to_fit();

    public: // queries
        [[nodiscard]] std::size_t size() const noexcept { return size_; }
        // Heap buffer footprint of the word array (capacity, not size).
        [[nodiscard]] std::size_t bytes() const noexcept { return words_.capacity() * sizeof(std::uint64_t); }

        // --- Internal implementation ---

    private: // helpers
        void ensure_capacity_for_push();

    private: // data members
        std::vector<std::uint64_t> words_;
        std::size_t size_{0};
    };


    // ---------------------------------------------------------------------------
    // DynBitset — Bit operations & search
    // ---------------------------------------------------------------------------

    inline bool DynBitset::test(std::size_t bit) const noexcept
    {
        return (words_[bit >> 6] >> (bit & 63)) & 1ull;
    }

    inline void DynBitset::set(std::size_t bit) noexcept
    {
        words_[bit >> 6] |= (std::uint64_t{1} << (bit & 63));
    }

    inline void DynBitset::reset(std::size_t bit) noexcept
    {
        words_[bit >> 6] &= ~(std::uint64_t{1} << (bit & 63));
    }

    inline std::size_t DynBitset::find_next_set(std::size_t start) const noexcept
    {
        if (start >= size_)
        {
            return size_;
        }

        const std::size_t num_words = (size_ + kWordBits - 1) / kWordBits;
        std::size_t word = start / kWordBits;
        std::size_t bit0 = start % kWordBits;
        for (; word < num_words; ++word, bit0 = 0)
        {
            const std::size_t base = word * kWordBits;
            const std::size_t bits_in_word =
                (base + kWordBits <= size_) ? kWordBits : (size_ - base);
            // Use >= so a partial-word path never shifts by kWordBits (UB / tidy FP).
            const std::uint64_t width_mask =
                (bits_in_word >= kWordBits)
                    ? ~std::uint64_t{0}
                    : ((std::uint64_t{1} << bits_in_word) - std::uint64_t{1});
            const std::uint64_t skip_mask =
                (bit0 == 0) ? ~std::uint64_t{0} : (~std::uint64_t{0} << bit0);
            const std::uint64_t active = words_[word] & width_mask & skip_mask;
            if (active != 0)
            {
                return base + static_cast<std::size_t>(std::countr_zero(active));
            }
        }
        return size_;
    }

    inline std::size_t DynBitset::find_prev_set(std::size_t before) const noexcept
    {
        if (before == 0 || size_ == 0)
        {
            return size_;
        }

        const std::size_t limit = before < size_ ? before : size_;
        const std::size_t hi = limit - 1;
        std::size_t word = hi / kWordBits;
        const std::size_t hi_bit = hi % kWordBits;
        std::uint64_t mask = (hi_bit == kWordBits - 1)
            ? ~std::uint64_t{0}
            : ((std::uint64_t{1} << (hi_bit + 1)) - std::uint64_t{1});

        for (;;)
        {
            const std::uint64_t active = words_[word] & mask;
            if (active != 0)
            {
                const std::size_t bit =
                    (kWordBits - 1) - static_cast<std::size_t>(std::countl_zero(active));
                return (word * kWordBits) + bit;
            }
            if (word == 0)
            {
                break;
            }
            --word;
            mask = ~std::uint64_t{0};
        }
        return size_;
    }


    // ---------------------------------------------------------------------------
    // DynBitset — Capacity & growth
    // ---------------------------------------------------------------------------

    inline void DynBitset::reserve(std::size_t num_bits)
    {
        if (num_bits == 0)
        {
            return;
        }
        const std::size_t need = (num_bits + kWordBits - 1) / kWordBits;
        if (need > words_.size())
        {
            const std::size_t grown = words_.empty() ? need : words_.size() * 2;
            words_.resize(grown > need ? grown : need, 0);
        }
    }

    inline void DynBitset::push_set()
    {
        ensure_capacity_for_push();
        const std::size_t bit = size_++;
        set(bit);
    }

    inline void DynBitset::push_clear()
    {
        ensure_capacity_for_push();
        const std::size_t bit = size_++;
        reset(bit);
    }

    inline void DynBitset::pop_back() noexcept
    {
        if (size_ == 0)
        {
            return;
        }
        --size_;
        reset(size_);
    }

    inline void DynBitset::shrink_to_fit()
    {
        const std::size_t need = (size_ + kWordBits - 1) / kWordBits;
        if (words_.size() > need)
        {
            words_.resize(need);
        }
        words_.shrink_to_fit();
    }


    // ---------------------------------------------------------------------------
    // DynBitset — Internal helpers
    // ---------------------------------------------------------------------------

    inline void DynBitset::ensure_capacity_for_push()
    {
        reserve(size_ + 1);
    }

} // namespace spallocator

#endif // SPALLOCATOR_IMPL_DYN_BITSET_HPP_
