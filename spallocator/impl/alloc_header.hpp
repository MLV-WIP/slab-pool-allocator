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
#include <type_traits>

#include "impl/helper.hpp"
#include "impl/islab.hpp"
#include "mlvlib/lock_traits.hpp"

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

    // Header tag at user_ptr - 5 is a packed enum byte (not a sparse literal size):
    //   bit  7      : is_compact (1 = compact-8, 0 = standard/full)
    //   bits 6..4   : AlignId (0=4, 1=8, 2=16, 3=32, 4=64, 5=128)
    //   bits 3..0   : class_index when compact; 0 when standard
    // Physical header width is derived: compact/fallback → 8; else max(8, align).
    // Compact with AlignId==0 stays in 0x80..0x8F (same band as the prior flag|class).
    inline constexpr std::uint8_t kHeaderTagCompactBit = 0x80u;
    inline constexpr std::uint8_t kHeaderTagAlignIdShift = 4u;
    inline constexpr std::uint8_t kHeaderTagAlignIdMask = 0x07u;
    inline constexpr std::uint8_t kHeaderTagClassIndexMask = 0x0Fu;
    inline constexpr std::uint8_t kHeaderAlignIdCount = 6u;

    // Compact-8 field packing (generation / indices). Tag uses the packed form above.
    inline constexpr std::uint8_t kCompactHeader8Flag = kHeaderTagCompactBit;
    inline constexpr std::uint8_t kCompactHeader8Mask = 0xF0u; // AlignId==0 → 0x80..0x8F
    inline constexpr unsigned kCompactHeader8SlotBits = 12u;
    inline constexpr std::uint32_t kCompactHeader8SlotMask =
        (1u << kCompactHeader8SlotBits) - 1u;
    inline constexpr std::uint32_t kCompactHeader8MaxBlocks =
        1u << (32u - kCompactHeader8SlotBits);

    // Encoded in user_ptr - 10 .. -9 of standard headers (header_size >= 16):
    //   0..15                  : size-class ladder index
    //   kHeaderLargeClassIndex : SlabProxy (large_slab)
    // kHeaderResolveClassIndex is used internally in DecodedAllocHeader when an
    // unhinted 8-byte fallback header must resolve its slab from alloc_size.
    inline constexpr std::uint16_t kHeaderLargeClassIndex = 0xFFFFu;
    inline constexpr std::uint16_t kHeaderResolveClassIndex = 0xFFFEu;

    constexpr std::uint8_t headerAlignIdFromAlignment(std::size_t alignment) noexcept
    {
        switch (alignment)
        {
        case 4: return 0;
        case 8: return 1;
        case 16: return 2;
        case 32: return 3;
        case 64: return 4;
        case 128: return 5;
        default: return 0xffu;
        }
    }

    constexpr std::size_t alignmentFromHeaderAlignId(std::uint8_t align_id) noexcept
    {
        constexpr std::size_t kTable[kHeaderAlignIdCount] = {4, 8, 16, 32, 64, 128};
        return (align_id < kHeaderAlignIdCount) ? kTable[align_id] : 0u;
    }

    constexpr std::size_t physicalHeaderWidthForAlignment(std::size_t alignment) noexcept
    {
        return (alignment < 8u) ? 8u : alignment;
    }

    constexpr std::size_t alignmentClassFromRequestAlign(std::size_t alignment) noexcept
    {
        return (alignment <= 16u) ? 16u : alignment;
    }

    constexpr std::uint8_t encodeCompactHeaderTag(std::size_t class_index) noexcept
    {
        // AlignId bits forced 0 so compact tags remain 0x80..0x8F.
        return static_cast<std::uint8_t>(
            kHeaderTagCompactBit | (class_index & kHeaderTagClassIndexMask));
    }

    constexpr std::uint8_t encodeStandardHeaderTag(std::size_t request_alignment) noexcept
    {
        const std::uint8_t align_id = headerAlignIdFromAlignment(request_alignment);
        return static_cast<std::uint8_t>(
            (align_id & kHeaderTagAlignIdMask) << kHeaderTagAlignIdShift);
    }

    struct DecodedHeaderTag
    {
        bool valid{false};
        bool is_compact{false};
        std::uint8_t class_index_nibble{0};
        std::size_t request_alignment{0};
        std::size_t physical_width{0};
        std::size_t alignment_class{0};
    };

    constexpr DecodedHeaderTag decodeHeaderTag(std::uint8_t header_tag) noexcept
    {
        DecodedHeaderTag out{};
        if ((header_tag & kHeaderTagCompactBit) != 0)
        {
            // Compact: require AlignId==0 (tag in 0x80..0x8F).
            if ((header_tag & 0x70u) != 0)
            {
                return out;
            }
            out.valid = true;
            out.is_compact = true;
            out.class_index_nibble =
                static_cast<std::uint8_t>(header_tag & kHeaderTagClassIndexMask);
            out.request_alignment = 8; // size-class compact always maps to class 16
            out.physical_width = 8;
            out.alignment_class = 16;
            return out;
        }

        // Standard: low nibble must be 0; AlignId in 0..5.
        if ((header_tag & kHeaderTagClassIndexMask) != 0)
        {
            return out;
        }
        const std::uint8_t align_id = static_cast<std::uint8_t>(
            (header_tag >> kHeaderTagAlignIdShift) & kHeaderTagAlignIdMask);
        const std::size_t alignment = alignmentFromHeaderAlignId(align_id);
        if (alignment == 0)
        {
            return out;
        }
        out.valid = true;
        out.is_compact = false;
        out.request_alignment = alignment;
        out.physical_width = physicalHeaderWidthForAlignment(alignment);
        out.alignment_class = alignmentClassFromRequestAlign(alignment);
        return out;
    }

    static_assert(encodeCompactHeaderTag(0) == 0x80u);
    static_assert(encodeCompactHeaderTag(15) == 0x8Fu);
    static_assert(encodeStandardHeaderTag(4) == 0x00u);
    static_assert(encodeStandardHeaderTag(8) == 0x10u);
    static_assert(encodeStandardHeaderTag(16) == 0x20u);
    static_assert(encodeStandardHeaderTag(32) == 0x30u);
    static_assert(encodeStandardHeaderTag(64) == 0x40u);
    static_assert(encodeStandardHeaderTag(128) == 0x50u);
    static_assert(decodeHeaderTag(0x50u).physical_width == 128u);
    static_assert(decodeHeaderTag(0x50u).alignment_class == 128u);
    static_assert(decodeHeaderTag(0x80u).is_compact);
    static_assert(!decodeHeaderTag(0x90u).valid); // compact with AlignId!=0 is invalid


    namespace detail
    {

        // Minimal ASan header-poison helpers and per-decode poison state.
        // In non-ASan builds every helper is a no-op and AsanHeaderState is an
        // empty type (0 bytes with MLVLIB_NO_UNIQUE_ADDRESS), keeping all
        // header/pool signatures and hot paths free of #ifdef conditionals.
#if defined(SPALLOCATOR_HAS_ASAN)
        SPALLOCATOR_ALWAYS_INLINE void asanUnpoison(const void* addr, std::size_t bytes) noexcept
        {
            ASAN_UNPOISON_MEMORY_REGION(addr, bytes);
        }

        SPALLOCATOR_ALWAYS_INLINE void asanPoison(const void* addr, std::size_t bytes) noexcept
        {
            ASAN_POISON_MEMORY_REGION(addr, bytes);
        }

        struct AsanHeaderState
        {
            bool was_poisoned{false};

            SPALLOCATOR_ALWAYS_INLINE static AsanHeaderState probe(const void* addr) noexcept
            {
                return AsanHeaderState{__asan_address_is_poisoned(addr) != 0};
            }

            SPALLOCATOR_ALWAYS_INLINE void repoisonIfNeeded(
                const void* addr, std::size_t bytes) const noexcept
            {
                if (was_poisoned)
                {
                    ASAN_POISON_MEMORY_REGION(addr, bytes);
                }
            }
        };
#else
        SPALLOCATOR_ALWAYS_INLINE void asanUnpoison(const void*, std::size_t) noexcept {}
        SPALLOCATOR_ALWAYS_INLINE void asanPoison(const void*, std::size_t) noexcept {}

        struct AsanHeaderState
        {
            SPALLOCATOR_ALWAYS_INLINE static AsanHeaderState probe(const void*) noexcept
            {
                return {};
            }

            SPALLOCATOR_ALWAYS_INLINE void repoisonIfNeeded(
                const void*, std::size_t) const noexcept
            {
            }
        };
#endif

        // Parsed front-header state returned by decodeAndInvalidateAllocHeader().
        // Kept compact so Pool::try_deallocate avoids spilling a large
        // zero-initialized struct onto the stack.
        struct DecodedAllocHeader
        {
            std::byte* original_ptr{nullptr};
            std::uint32_t block_index{kInvalidBlockIndex};
            std::uint32_t alloc_size{0};
            std::uint16_t slot_index{0};
            std::uint16_t block_generation{0};
            std::uint16_t class_index{0};
            std::uint8_t header_size{0};
            bool valid{false};
            bool is_compact8{false};
            MLVLIB_NO_UNIQUE_ADDRESS AsanHeaderState poison_state{};
        };

        // Compact rollback token surviving across slab->deallocateItem() in
        // Pool::try_deallocate(). Packs routing hints into a single uint64_t so
        // non-ASan builds carry only 8 bytes (one register, zero extra spills);
        // under ASan, also preserves the header's prior poison state.
        struct SavedAllocHeader
        {
            std::uint64_t packed_hints{0};
            MLVLIB_NO_UNIQUE_ADDRESS AsanHeaderState poison_state{};

            SPALLOCATOR_ALWAYS_INLINE static SavedAllocHeader from(
                const DecodedAllocHeader& hdr) noexcept
            {
                return SavedAllocHeader{
                    (static_cast<std::uint64_t>(hdr.block_index) << 32) |
                        (static_cast<std::uint64_t>(hdr.slot_index) << 16) |
                        static_cast<std::uint64_t>(hdr.block_generation),
                    hdr.poison_state,
                };
            }
        };

        static_assert(!std::is_empty_v<AsanHeaderState> ||
                          sizeof(SavedAllocHeader) == sizeof(std::uint64_t),
                      "SavedAllocHeader must stay 8 bytes in non-ASan builds");

        // Write the hidden allocation header immediately before the user pointer
        // and return the user pointer (slot_ptr + header_size).
        //
        // Layouts:
        //   Standard (physical width = max(8, request_alignment)):
        //     user - 4 .. -1 : uint32_t alloc_size
        //     user - 5       : packed tag encodeStandardHeaderTag(request_alignment)
        //     user - 6       : uint8_t  magic (kAllocMagic)
        //     (when width >= 16)
        //     user - 8 .. -7 : uint16_t block_generation
        //     user -10 .. -9 : uint16_t class_index (0..15, or kHeaderLargeClassIndex)
        //     user -12 ..-11 : uint16_t slot_index
        //     user -16 ..-13 : uint32_t block_index
        //
        //   Compact-8 (align 4/8 size-class slabs16 allocations):
        //     user - 4 .. -1 : uint32_t (block_index << 12) | slot_index
        //     user - 5       : encodeCompactHeaderTag(class_index) (0x80..0x8F)
        //     user - 6       : uint8_t  magic (kAllocMagic)
        //     user - 8 .. -7 : uint16_t block_generation
        SPALLOCATOR_ALWAYS_INLINE std::byte* writeAllocHeader(
            std::byte* slot_ptr,
            std::size_t header_size,
            std::size_t alloc_size,
            bool has_class_index,
            std::size_t class_index,
            const AllocateItemResult& item,
            std::size_t request_alignment) noexcept
        {
            // Slot may have been header-poisoned on a prior free (e.g., 16B
            // header in slabs16 reused as an 8B compact header + user payload).
            asanUnpoison(slot_ptr, alloc_size);

            if (header_size >= 16)
            {
                auto* size_ptr = reinterpret_cast<std::uint32_t*>(slot_ptr + header_size - 4);
                *size_ptr = static_cast<std::uint32_t>(alloc_size & 0xffffffffu);

                auto* tag_ptr = reinterpret_cast<std::uint8_t*>(slot_ptr + header_size - 5);
                *tag_ptr = encodeStandardHeaderTag(request_alignment);

                auto* magic_ptr = reinterpret_cast<std::uint8_t*>(slot_ptr + header_size - 6);
                *magic_ptr = kAllocMagic;

                // Slab populates valid (block_index, slot_index, block_generation);
                // SlabProxy populates (kInvalidBlockIndex, 0, 0), so no branch is needed.
                auto* gen_ptr = reinterpret_cast<std::uint16_t*>(slot_ptr + header_size - 8);
                auto* class_idx_ptr = reinterpret_cast<std::uint16_t*>(slot_ptr + header_size - 10);
                auto* slot_idx_ptr = reinterpret_cast<std::uint16_t*>(slot_ptr + header_size - 12);
                auto* block_idx_ptr = reinterpret_cast<std::uint32_t*>(slot_ptr + header_size - 16);
                *class_idx_ptr = has_class_index
                    ? static_cast<std::uint16_t>(class_index)
                    : kHeaderLargeClassIndex;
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
                *tag_ptr = encodeCompactHeaderTag(class_index);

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

                auto* tag_ptr = reinterpret_cast<std::uint8_t*>(slot_ptr + 3);
                *tag_ptr = encodeStandardHeaderTag(request_alignment);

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
            std::size_t ladder_class_count,
            std::size_t native_alignment,
            std::size_t max_alignment) noexcept
        {
            // Peek the fixed trailing metadata first; widen if header_size >= 16
            // so routing hints (block/slot/generation) are readable under ASan.
            constexpr std::size_t kHeaderPeek = 8;
            const AsanHeaderState poison_state = AsanHeaderState::probe(user_ptr - 5);
            asanUnpoison(user_ptr - kHeaderPeek, kHeaderPeek);

            const std::uint8_t header_tag = *reinterpret_cast<std::uint8_t*>(user_ptr - 5);
            const DecodedHeaderTag tag = decodeHeaderTag(header_tag);
            if (!tag.valid) [[unlikely]]
            {
                debug_println("Invalid allocation header tag {:#x} at ptr={}",
                              header_tag, static_cast<void*>(user_ptr));
                poison_state.repoisonIfNeeded(user_ptr - kHeaderPeek, kHeaderPeek);
                return DecodedAllocHeader{};
            }

            if (tag.is_compact)
            {
                const std::uint16_t class_index = tag.class_index_nibble;
                const std::uint8_t magic = *reinterpret_cast<std::uint8_t*>(user_ptr - 6);
                std::byte* const original_ptr = user_ptr - kHeaderPeek;
                if (class_index >= ladder_class_count ||
                    magic != kAllocMagic ||
                    (reinterpret_cast<std::uintptr_t>(original_ptr) &
                     (native_alignment - 1)) != 0) [[unlikely]]
                {
                    debug_println(
                        "Invalid compact-8 header at ptr={} (tag={:#x}, magic={:#x})",
                        static_cast<void*>(user_ptr), header_tag, magic);
                    poison_state.repoisonIfNeeded(user_ptr - kHeaderPeek, kHeaderPeek);
                    return DecodedAllocHeader{};
                }

                const std::uint16_t block_generation =
                    *reinterpret_cast<std::uint16_t*>(user_ptr - 8);
                const std::uint32_t compact_packed =
                    *reinterpret_cast<std::uint32_t*>(user_ptr - 4);
                const std::uint32_t block_index =
                    compact_packed >> kCompactHeader8SlotBits;
                const std::uint16_t slot_index = static_cast<std::uint16_t>(
                    compact_packed & kCompactHeader8SlotMask);

                *reinterpret_cast<std::uint8_t*>(user_ptr - 6) = 0;
                *reinterpret_cast<std::uint16_t*>(user_ptr - 8) = 0;
                *reinterpret_cast<std::uint32_t*>(user_ptr - 4) = 0;

                asanPoison(original_ptr, kHeaderPeek);
                DecodedAllocHeader hdr;
                hdr.original_ptr = original_ptr;
                hdr.block_index = block_index;
                hdr.alloc_size = 0;
                hdr.slot_index = slot_index;
                hdr.block_generation = block_generation;
                hdr.class_index = class_index;
                hdr.header_size = static_cast<std::uint8_t>(kHeaderPeek);
                hdr.valid = true;
                hdr.is_compact8 = true;
                hdr.poison_state = poison_state;
                return hdr;
            }

            const std::size_t header_size = tag.physical_width;
            const std::size_t alignment_class = tag.alignment_class;

            if (header_size > kHeaderPeek)
            {
                asanUnpoison(user_ptr - header_size, header_size - kHeaderPeek);
            }

            const std::uint8_t magic = *reinterpret_cast<std::uint8_t*>(user_ptr - 6);
            if (magic != kAllocMagic) [[unlikely]]
            {
                debug_println(
                    "Invalid allocation magic {:#x} at ptr={} "
                    "(not a live pool pointer, or double free)",
                    magic, static_cast<void*>(user_ptr));
                poison_state.repoisonIfNeeded(user_ptr - header_size, header_size);
                return DecodedAllocHeader{};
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
                poison_state.repoisonIfNeeded(user_ptr - header_size, header_size);
                return DecodedAllocHeader{};
            }

            std::byte* const original_ptr = user_ptr - header_size;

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
                poison_state.repoisonIfNeeded(user_ptr - header_size, header_size);
                return DecodedAllocHeader{};
            }

            std::uint32_t block_index = kInvalidBlockIndex;
            std::uint16_t slot_index = 0;
            std::uint16_t block_generation = 0;
            std::uint16_t class_index = kHeaderResolveClassIndex;

            if (header_size >= 16)
            {
                class_index = *reinterpret_cast<std::uint16_t*>(user_ptr - 10);
                if (class_index >= ladder_class_count &&
                    class_index != kHeaderLargeClassIndex) [[unlikely]]
                {
                    debug_println(
                        "Invalid allocation class_index {} at ptr={}",
                        class_index, static_cast<void*>(user_ptr));
                    poison_state.repoisonIfNeeded(user_ptr - header_size, header_size);
                    return DecodedAllocHeader{};
                }
                block_generation = *reinterpret_cast<std::uint16_t*>(user_ptr - 8);
                slot_index = *reinterpret_cast<std::uint16_t*>(user_ptr - 12);
                block_index = *reinterpret_cast<std::uint32_t*>(user_ptr - 16);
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

            asanPoison(original_ptr, header_size);
            DecodedAllocHeader hdr;
            hdr.original_ptr = original_ptr;
            hdr.block_index = block_index;
            hdr.alloc_size = alloc_size_u32;
            hdr.slot_index = slot_index;
            hdr.block_generation = block_generation;
            hdr.class_index = class_index;
            hdr.header_size = static_cast<std::uint8_t>(header_size);
            hdr.valid = true;
            hdr.is_compact8 = false;
            hdr.poison_state = poison_state;
            return hdr;
        }

        // Restore invalidated header bytes (and prior ASan poison state) when
        // slab->deallocateItem() rejects a pointer, so a still-live slot remains usable.
        // `user_ptr - 5` (header_tag) is never cleared on invalidation, so only the
        // saved rollback token needs to survive across slab->deallocateItem().
        SPALLOCATOR_COLD_NOINLINE inline void restoreAllocHeaderOnFailure(
            std::byte* user_ptr,
            SavedAllocHeader saved) noexcept
        {
            const auto block_index = static_cast<std::uint32_t>(saved.packed_hints >> 32);
            const auto slot_index = static_cast<std::uint16_t>((saved.packed_hints >> 16) & 0xFFFFu);
            const auto block_generation = static_cast<std::uint16_t>(saved.packed_hints & 0xFFFFu);

            asanUnpoison(user_ptr - 8, 8);
            const std::uint8_t header_tag = *reinterpret_cast<std::uint8_t*>(user_ptr - 5);
            const DecodedHeaderTag tag = decodeHeaderTag(header_tag);
            // Tag was valid when decode invalidated; treat undecodable as width 8.
            const bool is_compact8 = tag.valid && tag.is_compact;
            const std::size_t header_size =
                tag.valid ? tag.physical_width : 8u;
            if (header_size > 8)
            {
                asanUnpoison(user_ptr - header_size, header_size - 8);
            }

            *reinterpret_cast<std::uint8_t*>(user_ptr - 6) = kAllocMagic;
            if (is_compact8)
            {
                *reinterpret_cast<std::uint16_t*>(user_ptr - 8) = block_generation;
                *reinterpret_cast<std::uint32_t*>(user_ptr - 4) =
                    (block_index << kCompactHeader8SlotBits) |
                    static_cast<std::uint32_t>(slot_index);
            }
            else if (header_size >= 16)
            {
                *reinterpret_cast<std::uint16_t*>(user_ptr - 8) = block_generation;
                *reinterpret_cast<std::uint16_t*>(user_ptr - 12) = slot_index;
                *reinterpret_cast<std::uint32_t*>(user_ptr - 16) = block_index;
            }

            saved.poison_state.repoisonIfNeeded(user_ptr - header_size, header_size);
        }

    } // namespace detail

} // namespace spallocator

#endif // SPALLOCATOR_IMPL_ALLOC_HEADER_HPP_
