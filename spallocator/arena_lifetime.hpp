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

#ifndef ARENA_LIFETIME_HPP_
#define ARENA_LIFETIME_HPP_

#include <atomic>
#include <cstdint>
#include <new>

namespace spallocator
{

    class Arena;

    namespace detail
    {
        // Test-only one-shot failure injection. Production code leaves this at 0.
        enum class ArenaTestFailPoint : std::uint8_t
        {
            none = 0,
            control_block_create = 1,
            engine_construct = 2,
            shared_control_block = 3,
        };

        inline std::atomic<int>& arena_test_fail_point() noexcept
        {
            static std::atomic<int> point{0};
            return point;
        }

        inline void arm_arena_test_failure(ArenaTestFailPoint point) noexcept
        {
            arena_test_fail_point().store(static_cast<int>(point),
                                          std::memory_order_relaxed);
        }

        inline void clear_arena_test_failure() noexcept
        {
            arena_test_fail_point().store(0, std::memory_order_relaxed);
        }

        inline void throw_if_arena_test_failure(ArenaTestFailPoint point)
        {
            const int armed = static_cast<int>(point);
            // Production leaves the hook disarmed. A relaxed load avoids a
            // process-wide locked RMW on every make_arena_shared control-block
            // allocation. CAS only when this fail point is armed.
            if (arena_test_fail_point().load(std::memory_order_relaxed) != armed)
            {
                return;
            }
            int expected = armed;
            if (arena_test_fail_point().compare_exchange_strong(
                    expected, 0, std::memory_order_relaxed))
            {
                throw std::bad_alloc();
            }
        }
    }

    // Heap control block that outlives dispose / ~Arena while tokens remain.
    // Tokens also pin an epoch so Arena::reset stale owners no-op safely.
    class ArenaControlBlock
    {
    public:
        static ArenaControlBlock* create(Arena* arena);

        void add_block_ref() noexcept;
        void release_block_ref() noexcept;

        [[nodiscard]] bool is_alive() const noexcept;
        [[nodiscard]] std::uint64_t epoch() const noexcept;
        [[nodiscard]] Arena* arena() const noexcept;
        [[nodiscard]] std::uint64_t block_ref_count() const noexcept;

        // ~Arena / dispose: publish dead and drop Arena*.
        void mark_dead() noexcept;

        // reset: invalidate prior tokens; Arena* stays live.
        void bump_epoch() noexcept;

    private:
        ArenaControlBlock() = default;
        ~ArenaControlBlock() = default;

        ArenaControlBlock(const ArenaControlBlock&) = delete;
        ArenaControlBlock& operator=(const ArenaControlBlock&) = delete;
        ArenaControlBlock(ArenaControlBlock&&) = delete;
        ArenaControlBlock& operator=(ArenaControlBlock&&) = delete;

        std::atomic<std::uint64_t> block_refs_{0};
        std::atomic<std::uint64_t> epoch_{0};
        std::atomic<bool> alive_{false};
        std::atomic<Arena*> arena_{nullptr};
    };


    // Deleter / factory pin: block_refs + captured epoch.
    class ArenaLifetimeToken
    {
    public:
        ArenaLifetimeToken() noexcept = default;
        ArenaLifetimeToken(const ArenaLifetimeToken& other) noexcept;
        ArenaLifetimeToken(ArenaLifetimeToken&& other) noexcept;
        ~ArenaLifetimeToken();

        ArenaLifetimeToken& operator=(const ArenaLifetimeToken& other) noexcept;
        ArenaLifetimeToken& operator=(ArenaLifetimeToken&& other) noexcept;

        // nullptr if empty, disposed, or epoch stale after reset.
        [[nodiscard]] Arena* get() const noexcept;
        [[nodiscard]] bool alive() const noexcept;
        explicit operator bool() const noexcept;

        [[nodiscard]] ArenaControlBlock* control() const noexcept { return block_; }
        [[nodiscard]] std::uint64_t epoch() const noexcept { return epoch_; }

    private:
        friend class Arena;
        explicit ArenaLifetimeToken(ArenaControlBlock* block) noexcept;

        void retain() noexcept;
        void release() noexcept;

        ArenaControlBlock* block_{nullptr};
        std::uint64_t epoch_{0};
    };


    // ---------------------------------------------------------------------------
    // ArenaControlBlock
    // ---------------------------------------------------------------------------

    inline ArenaControlBlock* ArenaControlBlock::create(Arena* arena)
    {
        detail::throw_if_arena_test_failure(
            detail::ArenaTestFailPoint::control_block_create);
        auto* block = new ArenaControlBlock();
        block->arena_.store(arena, std::memory_order_relaxed);
        block->alive_.store(true, std::memory_order_release);
        block->epoch_.store(0, std::memory_order_relaxed);
        block->block_refs_.store(1, std::memory_order_relaxed);
        return block;
    }

    inline void ArenaControlBlock::add_block_ref() noexcept
    {
        block_refs_.fetch_add(1, std::memory_order_relaxed);
    }

    inline void ArenaControlBlock::release_block_ref() noexcept
    {
        if (block_refs_.fetch_sub(1, std::memory_order_acq_rel) == 1)
        {
            delete this;
        }
    }

    inline bool ArenaControlBlock::is_alive() const noexcept
    {
        return alive_.load(std::memory_order_acquire);
    }

    inline std::uint64_t ArenaControlBlock::epoch() const noexcept
    {
        return epoch_.load(std::memory_order_acquire);
    }

    inline Arena* ArenaControlBlock::arena() const noexcept
    {
        return arena_.load(std::memory_order_acquire);
    }

    inline std::uint64_t ArenaControlBlock::block_ref_count() const noexcept
    {
        return block_refs_.load(std::memory_order_acquire);
    }

    inline void ArenaControlBlock::mark_dead() noexcept
    {
        alive_.store(false, std::memory_order_release);
        arena_.store(nullptr, std::memory_order_release);
    }

    inline void ArenaControlBlock::bump_epoch() noexcept
    {
        epoch_.fetch_add(1, std::memory_order_acq_rel);
    }


    // ---------------------------------------------------------------------------
    // ArenaLifetimeToken
    // ---------------------------------------------------------------------------

    inline ArenaLifetimeToken::ArenaLifetimeToken(const ArenaLifetimeToken& other) noexcept
        : block_(other.block_)
        , epoch_(other.epoch_)
    {
        retain();
    }

    inline ArenaLifetimeToken::ArenaLifetimeToken(ArenaLifetimeToken&& other) noexcept
        : block_(other.block_)
        , epoch_(other.epoch_)
    {
        other.block_ = nullptr;
        other.epoch_ = 0;
    }

    inline ArenaLifetimeToken::~ArenaLifetimeToken()
    {
        release();
    }

    inline ArenaLifetimeToken& ArenaLifetimeToken::operator=(const ArenaLifetimeToken& other) noexcept
    {
        if (this != &other)
        {
            release();
            block_ = other.block_;
            epoch_ = other.epoch_;
            retain();
        }
        return *this;
    }

    inline ArenaLifetimeToken& ArenaLifetimeToken::operator=(ArenaLifetimeToken&& other) noexcept
    {
        if (this != &other)
        {
            release();
            block_ = other.block_;
            epoch_ = other.epoch_;
            other.block_ = nullptr;
            other.epoch_ = 0;
        }
        return *this;
    }

    inline Arena* ArenaLifetimeToken::get() const noexcept
    {
        if (!alive())
        {
            return nullptr;
        }

        // Atomic load is race-free against mark_dead. The returned Arena* is
        // not safe to use unless the caller separately synchronizes with
        // dispose / reset / ~Arena.
        return block_->arena();
    }

    inline bool ArenaLifetimeToken::alive() const noexcept
    {
        return block_ && block_->is_alive() && block_->epoch() == epoch_;
    }

    inline ArenaLifetimeToken::operator bool() const noexcept
    {
        return alive();
    }

    inline ArenaLifetimeToken::ArenaLifetimeToken(ArenaControlBlock* block) noexcept
        : block_(block)
        , epoch_(block ? block->epoch() : 0)
    {
        retain();
    }

    inline void ArenaLifetimeToken::retain() noexcept
    {
        if (block_)
        {
            block_->add_block_ref();
        }
    }

    inline void ArenaLifetimeToken::release() noexcept
    {
        if (block_)
        {
            block_->release_block_ref();
            block_ = nullptr;
        }
    }

} // namespace spallocator

#endif // ARENA_LIFETIME_HPP_
