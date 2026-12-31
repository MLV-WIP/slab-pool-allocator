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

#ifndef ARENA_HPP_
#define ARENA_HPP_

#include <memory>
#include <stdexcept>
#include <string_view>
#include <utility>

#include "arena_lifetime.hpp"
#include "impl/domain_engine.hpp"

namespace spallocator
{

    // Shared Domain counters (same shape as PoolStats).
    using ArenaStats = PoolStats;

    // Slab-backed peer to Pool via DomainEngine. Primary contract is dispose /
    // reset with tracked deleters that may outlive the Arena object.
    //
    // Size-class ladder only — no SlabProxy (`DomainEngine<false>`). Oversized
    // allocate throws (see maxSizeClassUserBytes). Pool keeps Proxy for overflow.
    //
    // Quiescence: before dispose, reset, or ~Arena, callers must quiesce every
    // Arena call that touches engine_: allocate, deallocate / try_deallocate,
    // factories, live-handle destruction, trim(), stats(),
    // live_allocation_count(), isThreadSafe(), and lockPolicyName(). Leftover
    // handles may be destroyed after that quiescent phase end. Dropping one
    // concurrently with phase end is undefined.
    class Arena
    {
    public: // construction & destruction
        Arena();

        // Single-binary lock-policy selection (e.g. Arena(std::in_place_type<std::mutex>)).
        // Leaves Arena non-templated while instantiating every Slab with Lock.
        template<mlvlib::BasicLockable Lock>
        explicit Arena(std::in_place_type_t<Lock> tag);

        ~Arena();

    public: // allocation & reclamation
        std::byte* allocate(std::size_t size,
                            std::size_t alignment = kDefaultAlignment);

        // Throws std::invalid_argument (or from the slab layer) on bad pointers.
        void deallocate(std::byte* item);

        // Non-throwing free for noexcept clients (ArenaAllocator, ArenaDeleter).
        // Returns false if the pointer is not a live allocation of this domain,
        // or if the Arena is already disposed.
        bool try_deallocate(std::byte* item) noexcept;

        // Mark dead + drop DomainEngine storage. Outstanding ArenaDeleters no-op.
        // Requires quiescence first (see the class comment).
        void dispose();

        // Bump epoch + retain-capacity reclaim (warm Blocks/freemaps; bump gens).
        // Prior tokens become stale and no-op; Arena stays alive for new allocs.
        // Requires quiescence first (see the class comment).
        void reset();

        // Release fully empty size-class slab buffers back to the OS.
        // Default growth is monotonic (free reuses slots but does not shrink);
        // call trim() only while the Arena is live, and quiesce it with the
        // other engine calls before dispose, reset, or ~Arena.
        // keep_min is per size class (clamped to >= 1). Returns slabs deleted.
        std::size_t trim(std::size_t keep_min = 1);

    public: // observability & concurrency metadata
        // Best-effort counters + high-water marks; see ArenaStats.
        ArenaStats stats();

        // Outstanding user allocations (successful allocate minus successful free).
        [[nodiscard]] std::uint64_t live_allocation_count() const noexcept;

        // Concurrency contract of this domain's size-class Slabs.
        [[nodiscard]] bool isThreadSafe() const noexcept;

        [[nodiscard]] std::string_view lockPolicyName() const noexcept;

    public: // lifetime handles & tokens
        // Factory token (block_refs + epoch).
        ArenaLifetimeToken lifetime_token();

        [[nodiscard]] ArenaControlBlock* control() const noexcept { return control_; }
        [[nodiscard]] bool is_alive() const noexcept;

    private: // non-copyable / non-movable
        Arena(const Arena&) = delete;
        Arena& operator=(const Arena&) = delete;
        Arena(Arena&&) = delete;
        Arena& operator=(Arena&&) = delete;

    private: // internal helpers
        void require_live_engine() const;

        // Engine construction can throw after the control block exists.
        // ~Arena does not run on a throwing constructor, so release the block
        // here before propagating.
        void release_control_after_failed_construct() noexcept;

    private: // data members
        ArenaControlBlock* control_{nullptr};
        std::unique_ptr<impl::ArenaDomainEngine> engine_;
    };


    // ---------------------------------------------------------------------------
    // Arena — Construction & destruction
    // ---------------------------------------------------------------------------

    inline Arena::Arena()
        : Arena(std::in_place_type<DefaultSlabLock>)
    {
    }

    template<mlvlib::BasicLockable Lock>
    inline Arena::Arena(std::in_place_type_t<Lock> tag)
        : control_(ArenaControlBlock::create(this))
    {
        try
        {
            // Test-only: fail after the control block exists so the constructor
            // catch can release it. Production leaves the hook disarmed.
            detail::throw_if_arena_test_failure(
                detail::ArenaTestFailPoint::engine_construct);
            engine_ = std::make_unique<impl::ArenaDomainEngine>(tag);
        }
        catch (...)
        {
            release_control_after_failed_construct();
            throw;
        }
    }

    inline void Arena::release_control_after_failed_construct() noexcept
    {
        if (control_)
        {
            control_->release_block_ref();
            control_ = nullptr;
        }
    }

    inline Arena::~Arena()
    {
        dispose();
        if (control_)
        {
            control_->release_block_ref();
            control_ = nullptr;
        }
    }


    // ---------------------------------------------------------------------------
    // Arena — Allocation & reclamation
    // ---------------------------------------------------------------------------

    inline void Arena::require_live_engine() const
    {
        if (!control_ || !control_->is_alive() || !engine_)
        {
            throw std::logic_error("Arena is disposed");
        }
    }

    inline std::byte* Arena::allocate(std::size_t size, std::size_t alignment)
    {
        require_live_engine();
        return engine_->allocate(size, alignment);
    }

    inline void Arena::deallocate(std::byte* item)
    {
        require_live_engine();
        engine_->deallocate(item);
    }

    inline bool Arena::try_deallocate(std::byte* item) noexcept
    {
        if (!control_ || !control_->is_alive() || !engine_)
        {
            return false;
        }
        return engine_->try_deallocate(item);
    }

    inline void Arena::dispose()
    {
        if (!control_ || !control_->is_alive())
        {
            engine_.reset();
            return;
        }
        // Publish dead before dropping slabs so outstanding tokens observe !alive.
        control_->mark_dead();
        engine_.reset();
    }

    inline void Arena::reset()
    {
        require_live_engine();
        // Invalidate prior tokens before freemap recycle so stale deleters
        // no-op instead of freeing into reused Slots.
        control_->bump_epoch();
        engine_->reset_retain_capacity();
    }

    inline std::size_t Arena::trim(std::size_t keep_min)
    {
        require_live_engine();
        return engine_->trim(keep_min);
    }


    // ---------------------------------------------------------------------------
    // Arena — Observability & lifetime
    // ---------------------------------------------------------------------------

    inline ArenaStats Arena::stats()
    {
        require_live_engine();
        return engine_->stats();
    }

    inline std::uint64_t Arena::live_allocation_count() const noexcept
    {
        if (!control_ || !control_->is_alive() || !engine_)
        {
            return 0;
        }
        return engine_->live_allocation_count();
    }

    inline bool Arena::isThreadSafe() const noexcept
    {
        return engine_ ? engine_->isThreadSafe() : false;
    }

    inline std::string_view Arena::lockPolicyName() const noexcept
    {
        return engine_ ? engine_->lockPolicyName() : std::string_view{};
    }

    inline ArenaLifetimeToken Arena::lifetime_token()
    {
        return ArenaLifetimeToken(control_);
    }

    inline bool Arena::is_alive() const noexcept
    {
        return control_ && control_->is_alive();
    }

} // namespace spallocator

#endif // ARENA_HPP_

// Ownership helpers (ArenaDeleter, make_arena_*). Same include-after-guard
// pattern as pool.hpp / pool_helpers.hpp.
#include "arena_helpers.hpp"
