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

#ifndef SPALLOCATOR_IMPL_ALLOC_HEADER_HPP_
#define SPALLOCATOR_IMPL_ALLOC_HEADER_HPP_

#include <cstddef>
#include <cstdint>

#include "impl/helper.hpp"
#include "impl/islab.hpp"

#if defined(__SANITIZE_ADDRESS__)
#  define SPALLOCATOR_HAS_ASAN 1
#elif defined(__has_feature)
#  if __has_feature(address_sanitizer)
#    define SPALLOCATOR_HAS_ASAN 1
#  endif
#endif
#if defined(SPALLOCATOR_HAS_ASAN)
#  include <sanitizer/asan_interface.h>
#endif


namespace spallocator
{

    // Written at user_ptr - 6; validated (then cleared) on deallocate.
    inline constexpr std::uint8_t kAllocMagic = 0xA7;

    // Compact 8-byte header encoding for align=4/8 size-class allocations
    // (all live in slabs16; header_size stays 8 bytes with zero footprint growth):
    //   user - 8 .. -7 : uint16_t block_generation
    //   user - 6       : uint8_t  kAllocMagic (0xA7)
    //   user - 5       : uint8_t  kCompactHeader8Flag | class_index (0x80..0x8F)
    //   user - 4 .. -1 : uint32_t (block_index << 12) | slot_index
    // Large align=4/8 allocations (SlabProxy) or custom builds exceeding the
    // 20-bit block_index / 12-bit slot_index widths fall back transparently to
    // the standard unhinted 8-byte header (header_size = 8, uint32_t alloc_size).
    inline constexpr std::uint8_t kCompactHeader8Mask = 0xF0u;
    inline constexpr std::uint8_t kCompactHeader8Flag = 0x80u;
    inline constexpr unsigned kCompactHeader8SlotBits = 12u;
    inline constexpr std::uint32_t kCompactHeader8SlotMask =
        (1u << kCompactHeader8SlotBits) - 1u;
    inline constexpr std::uint32_t kCompactHeader8MaxBlocks =
        1u << (32u - kCompactHeader8SlotBits);


    namespace detail
    {

        // Parsed front-header state returned by decodeAndInvalidateAllocHeader().
        // Holds everything Pool::try_deallocate needs both to route the free and
        // to restore the header verbatim if the underlying slab rejects it.
        struct DecodedAllocHeader
        {
            bool valid{false};
            bool is_compact8{false};
            bool header_was_poisoned{false};
            std::size_t header_size{0};
            std::size_t alignment_class{0};
            std::size_t alloc_size{0};
            std::size_t compact_class_index{0};
            std::byte* original_ptr{nullptr};
            std::uint32_t block_index{kInvalidBlockIndex};
            std::uint16_t slot_index{0};
            std::uint16_t block_generation{0};
            std::uint32_t saved_compact_packed{0};
        };

        // Write the hidden allocation header immediately before the user pointer
        // and return the user pointer (slot_ptr + header_size).
        //
        // Layouts:
        //   Standard (header_size = 16/32/64, or fallback 8 for SlabProxy):
        //     user - 4 .. -1 : uint32_t alloc_size
        //     user - 5       : uint8_t  header_size (8, 16, 32, or 64)
        //     user - 6       : uint8_t  magic (kAllocMagic)
        //     (when header_size >= 16)
        //     user - 8 .. -7 : uint16_t block_generation
        //     user -10 .. -9 : uint16_t reserved (0)
        //     user -12 ..-11 : uint16_t slot_index
        //     user -16 ..-13 : uint32_t block_index
        //
        //   Compact-8 (align 4/8 size-class slabs16 allocations):
        //     user - 4 .. -1 : uint32_t (block_index << 12) | slot_index
        //     user - 5       : uint8_t  kCompactHeader8Flag | class_index (0x80..0x8F)
        //     user - 6       : uint8_t  magic (kAllocMagic)
        //     user - 8 .. -7 : uint16_t block_generation
        SPALLOCATOR_ALWAYS_INLINE std::byte* writeAllocHeader(
            std::byte* slot_ptr,
            std::size_t header_size,
            std::size_t alloc_size,
            bool has_class_index,
            std::size_t class_index,
            const AllocateItemResult& item) noexcept
        {
#if defined(SPALLOCATOR_HAS_ASAN)
            // Slot may have been header-poisoned on a prior free.
            ASAN_UNPOISON_MEMORY_REGION(slot_ptr, header_size);
#endif

            if (header_size >= 16)
            {
                auto* size_ptr = reinterpret_cast<std::uint32_t*>(slot_ptr + header_size - 4);
                *size_ptr = static_cast<std::uint32_t>(alloc_size & 0xffffffffu);

                auto* header_size_ptr = reinterpret_cast<std::uint8_t*>(slot_ptr + header_size - 5);
                *header_size_ptr = static_cast<std::uint8_t>(header_size & 0xffu);

                auto* magic_ptr = reinterpret_cast<std::uint8_t*>(slot_ptr + header_size - 6);
                *magic_ptr = kAllocMagic;

                // Slab populates valid (block_index, slot_index, block_generation);
                // SlabProxy populates (kInvalidBlockIndex, 0, 0), so no branch is needed.
                auto* gen_ptr = reinterpret_cast<std::uint16_t*>(slot_ptr + header_size - 8);
                auto* reserved_ptr = reinterpret_cast<std::uint16_t*>(slot_ptr + header_size - 10);
                auto* slot_idx_ptr = reinterpret_cast<std::uint16_t*>(slot_ptr + header_size - 12);
                auto* block_idx_ptr = reinterpret_cast<std::uint32_t*>(slot_ptr + header_size - 16);
                *reserved_ptr = 0;
                *gen_ptr = item.block_generation;
                *slot_idx_ptr = item.slot_index;
                *block_idx_ptr = item.block_index;
            }
            else if (has_class_index &&
                     item.block_index < kCompactHeader8MaxBlocks &&
                     item.slot_index <= kCompactHeader8SlotMask &&
                     item.block_generation != 0)
            {
                // Compact 8-byte O(1) routed header for slabs16 (align 4/8).
                auto* packed_ptr = reinterpret_cast<std::uint32_t*>(slot_ptr + 4);
                *packed_ptr = (item.block_index << kCompactHeader8SlotBits) |
                              static_cast<std::uint32_t>(item.slot_index);

                auto* tag_ptr = reinterpret_cast<std::uint8_t*>(slot_ptr + 3);
                *tag_ptr = static_cast<std::uint8_t>(kCompactHeader8Flag | class_index);

                auto* magic_ptr = reinterpret_cast<std::uint8_t*>(slot_ptr + 2);
                *magic_ptr = kAllocMagic;

                auto* gen_ptr = reinterpret_cast<std::uint16_t*>(slot_ptr);
                *gen_ptr = item.block_generation;
            }
            else
            {
                // Fallback unhinted 8-byte header (SlabProxy large align=4/8 or
                // extreme custom builds exceeding compact bit widths).
                auto* size_ptr = reinterpret_cast<std::uint32_t*>(slot_ptr + 4);
                *size_ptr = static_cast<std::uint32_t>(alloc_size & 0xffffffffu);

                auto* header_size_ptr = reinterpret_cast<std::uint8_t*>(slot_ptr + 3);
                *header_size_ptr = 8;

                auto* magic_ptr = reinterpret_cast<std::uint8_t*>(slot_ptr + 2);
                *magic_ptr = kAllocMagic;

                auto* pad_ptr = reinterpret_cast<std::uint16_t*>(slot_ptr);
                *pad_ptr = 0;
            }

            return slot_ptr + header_size;
        }

        // Validate the hidden header behind `user_ptr`, extract routing metadata,
        // and invalidate (plus ASan-poison) the header so a concurrent double-free
        // fails closed. Returns `valid == false` without mutating the header on any
        // validation failure.
        SPALLOCATOR_ALWAYS_INLINE DecodedAllocHeader decodeAndInvalidateAllocHeader(
            std::byte* user_ptr,
            std::size_t compact_class_count,
            std::size_t native_alignment,
            std::size_t max_alignment) noexcept
        {
            DecodedAllocHeader hdr{};

            // Peek the fixed trailing metadata first; widen if header_size >= 16
            // so routing hints (block/slot/generation) are readable under ASan.
            constexpr std::size_t kHeaderPeek = 8;
#if defined(SPALLOCATOR_HAS_ASAN)
            hdr.header_was_poisoned =
                __asan_address_is_poisoned(user_ptr - 5) != 0;
            ASAN_UNPOISON_MEMORY_REGION(user_ptr - kHeaderPeek, kHeaderPeek);
#endif

            const std::uint8_t header_tag = *reinterpret_cast<std::uint8_t*>(user_ptr - 5);
            hdr.is_compact8 = (header_tag & kCompactHeader8Mask) == kCompactHeader8Flag;

            if (hdr.is_compact8)
            {
                const std::size_t class_index =
                    static_cast<std::size_t>(header_tag & 0x0Fu);
                const std::uint8_t magic = *reinterpret_cast<std::uint8_t*>(user_ptr - 6);
                std::byte* const original_ptr = user_ptr - kHeaderPeek;
                if (class_index >= compact_class_count ||
                    magic != kAllocMagic ||
                    (reinterpret_cast<std::uintptr_t>(original_ptr) &
                     (native_alignment - 1)) != 0) [[unlikely]]
                {
                    debug_println(
                        "Invalid compact-8 header at ptr={} (tag={:#x}, magic={:#x})",
                        static_cast<void*>(user_ptr), header_tag, magic);
#if defined(SPALLOCATOR_HAS_ASAN)
                    if (hdr.header_was_poisoned)
                    {
                        ASAN_POISON_MEMORY_REGION(user_ptr - kHeaderPeek, kHeaderPeek);
                    }
#endif
                    return hdr;
                }

                hdr.header_size = kHeaderPeek;
                hdr.alignment_class = native_alignment;
                hdr.compact_class_index = class_index;
                hdr.original_ptr = original_ptr;
                hdr.block_generation = *reinterpret_cast<std::uint16_t*>(user_ptr - 8);
                hdr.saved_compact_packed = *reinterpret_cast<std::uint32_t*>(user_ptr - 4);
                hdr.block_index = hdr.saved_compact_packed >> kCompactHeader8SlotBits;
                hdr.slot_index = static_cast<std::uint16_t>(
                    hdr.saved_compact_packed & kCompactHeader8SlotMask);

                *reinterpret_cast<std::uint8_t*>(user_ptr - 6) = 0;
                *reinterpret_cast<std::uint16_t*>(user_ptr - 8) = 0;
                *reinterpret_cast<std::uint32_t*>(user_ptr - 4) = 0;

#if defined(SPALLOCATOR_HAS_ASAN)
                ASAN_POISON_MEMORY_REGION(original_ptr, kHeaderPeek);
#endif
                hdr.valid = true;
                return hdr;
            }

            const std::size_t header_size = header_tag;
            if (header_size != 8 && header_size != 16 &&
                header_size != 32 && header_size != 64) [[unlikely]]
            {
                debug_println("Invalid allocation header_size {} at ptr={}",
                              header_size, static_cast<void*>(user_ptr));
#if defined(SPALLOCATOR_HAS_ASAN)
                if (hdr.header_was_poisoned)
                {
                    ASAN_POISON_MEMORY_REGION(user_ptr - kHeaderPeek, kHeaderPeek);
                }
#endif
                return hdr;
            }

#if defined(SPALLOCATOR_HAS_ASAN)
            if (header_size > kHeaderPeek)
            {
                ASAN_UNPOISON_MEMORY_REGION(user_ptr - header_size,
                                            header_size - kHeaderPeek);
            }
#endif

            const std::uint8_t magic = *reinterpret_cast<std::uint8_t*>(user_ptr - 6);
            if (magic != kAllocMagic) [[unlikely]]
            {
                debug_println(
                    "Invalid allocation magic {:#x} at ptr={} "
                    "(not a live pool pointer, or double free)",
                    magic, static_cast<void*>(user_ptr));
#if defined(SPALLOCATOR_HAS_ASAN)
                if (hdr.header_was_poisoned)
                {
                    ASAN_POISON_MEMORY_REGION(user_ptr - header_size, header_size);
                }
#endif
                return hdr;
            }

            const std::uint32_t alloc_size_u32 =
                *reinterpret_cast<std::uint32_t*>(user_ptr - 4);
            const std::size_t alloc_size = alloc_size_u32;
            if (alloc_size < header_size ||
                alloc_size > kMaxAllocationBytes + max_alignment) [[unlikely]]
            {
                debug_println(
                    "Invalid allocation size {} in header at ptr={} (header_size={})",
                    alloc_size, static_cast<void*>(user_ptr), header_size);
#if defined(SPALLOCATOR_HAS_ASAN)
                if (hdr.header_was_poisoned)
                {
                    ASAN_POISON_MEMORY_REGION(user_ptr - header_size, header_size);
                }
#endif
                return hdr;
            }

            std::byte* const original_ptr = user_ptr - header_size;

            // header_size 8 or 16 -> alignment class 16; 32 -> 32; 64 -> 64.
            const std::size_t alignment_class =
                (header_size <= native_alignment) ? native_alignment : header_size;

            // Fail closed on geometry before freemap / proxy delete: slot bases
            // are always alignment_class-aligned. Metadata lives only in the
            // fixed bytes behind the user pointer — do not widen the peek or
            // scan other addresses to invent ownership.
            if ((reinterpret_cast<std::uintptr_t>(original_ptr) &
                 (alignment_class - 1)) != 0) [[unlikely]]
            {
                debug_println(
                    "Invalid allocation base alignment at ptr={} "
                    "(header_size={}, alignment_class={})",
                    static_cast<void*>(user_ptr), header_size, alignment_class);
#if defined(SPALLOCATOR_HAS_ASAN)
                if (hdr.header_was_poisoned)
                {
                    ASAN_POISON_MEMORY_REGION(user_ptr - header_size, header_size);
                }
#endif
                return hdr;
            }

            hdr.header_size = header_size;
            hdr.alignment_class = alignment_class;
            hdr.alloc_size = alloc_size;
            hdr.original_ptr = original_ptr;

            if (header_size >= 16)
            {
                hdr.block_generation = *reinterpret_cast<std::uint16_t*>(user_ptr - 8);
                hdr.slot_index = *reinterpret_cast<std::uint16_t*>(user_ptr - 12);
                hdr.block_index = *reinterpret_cast<std::uint32_t*>(user_ptr - 16);
            }

            // Invalidate header before freemap (double-free while free runs).
            // If slab reject throws, restoreAllocHeaderOnFailure() puts it back.
            *reinterpret_cast<std::uint8_t*>(user_ptr - 6) = 0;
            if (header_size >= 16)
            {
                *reinterpret_cast<std::uint16_t*>(user_ptr - 8) = 0;
                *reinterpret_cast<std::uint16_t*>(user_ptr - 12) = 0;
                *reinterpret_cast<std::uint32_t*>(user_ptr - 16) = kInvalidBlockIndex;
            }

#if defined(SPALLOCATOR_HAS_ASAN)
            ASAN_POISON_MEMORY_REGION(original_ptr, header_size);
#endif
            hdr.valid = true;
            return hdr;
        }

        // Restore invalidated header bytes (and prior ASan poison state) when
        // slab->deallocateItem() rejects a pointer, so a still-live slot remains usable.
        SPALLOCATOR_COLD_NOINLINE inline void restoreAllocHeaderOnFailure(
            std::byte* user_ptr, const DecodedAllocHeader& hdr) noexcept
        {
#if defined(SPALLOCATOR_HAS_ASAN)
            ASAN_UNPOISON_MEMORY_REGION(hdr.original_ptr, hdr.header_size);
#endif
            *reinterpret_cast<std::uint8_t*>(user_ptr - 6) = kAllocMagic;
            if (hdr.is_compact8)
            {
                *reinterpret_cast<std::uint16_t*>(user_ptr - 8) = hdr.block_generation;
                *reinterpret_cast<std::uint32_t*>(user_ptr - 4) = hdr.saved_compact_packed;
            }
            else if (hdr.header_size >= 16)
            {
                *reinterpret_cast<std::uint16_t*>(user_ptr - 8) = hdr.block_generation;
                *reinterpret_cast<std::uint16_t*>(user_ptr - 12) = hdr.slot_index;
                *reinterpret_cast<std::uint32_t*>(user_ptr - 16) = hdr.block_index;
            }
#if defined(SPALLOCATOR_HAS_ASAN)
            if (hdr.header_was_poisoned)
            {
                ASAN_POISON_MEMORY_REGION(hdr.original_ptr, hdr.header_size);
            }
#endif
        }

    } // namespace detail

} // namespace spallocator

#endif // SPALLOCATOR_IMPL_ALLOC_HEADER_HPP_
