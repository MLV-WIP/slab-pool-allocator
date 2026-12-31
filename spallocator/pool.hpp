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

#ifndef POOL_HPP_
#define POOL_HPP_

#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>

#include "impl/domain_engine.hpp"
#include "pool_lifetime.hpp"

namespace spallocator
{

    // ---------------------------------------------------------------------------
    // Pool — thin façade over impl::DomainEngine (long-lived Domain)
    // ---------------------------------------------------------------------------

    class Pool
    {
    public: // construction & destruction
        Pool();

        // Single-binary lock-policy selection (e.g. Pool(std::in_place_type<std::mutex>)).
        // Leaves Pool non-templated while instantiating every Slab with Lock.
        template<mlvlib::BasicLockable Lock>
        explicit Pool(std::in_place_type_t<Lock> tag);

        ~Pool();

    public: // allocation & reclamation
        std::byte* allocate(std::size_t size,
                            std::size_t alignment = kDefaultAlignment);

        // Throws std::invalid_argument (or from the slab layer) on bad pointers.
        void deallocate(std::byte* item);

        // Non-throwing free for noexcept clients (PoolAllocator, PoolDeleter).
        // Returns false if the pointer is not a live allocation of this domain.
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

    public: // lifetime handles & tokens
        // Handle sharing this pool's control block (bumps handle_refs + block_refs).
        PoolHandle handle();

        // Observer / factory token (block_refs only).
        PoolLifetimeToken lifetime_token();
        [[nodiscard]] PoolControlBlock* control() const noexcept { return control_; }

    private: // non-copyable / non-movable
        Pool(const Pool&) = delete;
        Pool& operator=(const Pool&) = delete;
        Pool(Pool&&) = delete;
        Pool& operator=(Pool&&) = delete;

    private: // internal helpers
        // Forwards to the engine; retires a heap Pool when the engine reports pinned.
        void deallocate_live(std::byte* item);

        // Owns the Pool's control-block pin only while the constructor is
        // running. If DomainEngine construction throws, ~Pool does not run, so
        // this guard releases the block. A successful constructor dismisses it
        // and ~Pool keeps the existing mark_dead / release order.
        struct ControlCtorGuard
        {
            PoolControlBlock* block{nullptr};

            explicit ControlCtorGuard(PoolControlBlock* block_in) noexcept
                : block(block_in)
            {
            }

            ~ControlCtorGuard()
            {
                if (block)
                {
                    block->release_block_ref();
                }
            }

            void dismiss() noexcept { block = nullptr; }

            ControlCtorGuard(const ControlCtorGuard&) = delete;
            ControlCtorGuard& operator=(const ControlCtorGuard&) = delete;
        };

    private: // data members
        PoolControlBlock* control_{nullptr};
        ControlCtorGuard control_ctor_guard_{nullptr};
        impl::PoolDomainEngine engine_;
    };


    // ---------------------------------------------------------------------------
    // Pool — Construction & destruction
    // ---------------------------------------------------------------------------

    inline Pool::Pool()
        : Pool(std::in_place_type<DefaultSlabLock>)
    {
    }

    template<mlvlib::BasicLockable Lock>
    inline Pool::Pool(std::in_place_type_t<Lock> /*tag*/)
        : control_(PoolControlBlock::create(this))
        , control_ctor_guard_(control_)
        , engine_(std::in_place_type<Lock>,
                  control_->handle_refs_ptr(),
                  control_->heap_owned_ptr())
    {
        control_ctor_guard_.dismiss();
        control_->bind_engine(&engine_);
    }

    inline Pool::~Pool()
    {
        // Publish dead before ~engine_ tears down slabs so later handle and
        // token observers see !alive.
        if (control_)
        {
            control_->mark_dead();
            control_->release_block_ref();
            control_ = nullptr;
        }
    }

    // ---------------------------------------------------------------------------
    // Pool — Allocation & reclamation
    // ---------------------------------------------------------------------------

    inline std::byte* Pool::allocate(std::size_t size, std::size_t alignment)
    {
        return engine_.allocate(size, alignment);
    }

    inline void Pool::deallocate(std::byte* item)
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
            throw std::invalid_argument(
                std::string("Pool::deallocate failed: ") + ex.what());
        }
    }

    inline bool Pool::try_deallocate(std::byte* item) noexcept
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
            debug_println(
                "Pool::try_deallocate: slab deallocate failed for ptr={}",
                static_cast<void*>(item));
            return false;
        }
    }

    inline void Pool::deallocate_live(std::byte* item)
    {
        // Cache control_ before the engine free: once deallocateItem unlocks,
        // another thread may retire and delete this heap Pool. Do not touch
        // Pool members after engine_.deallocate_live returns.
        PoolControlBlock* const ctrl = control_;
        if (engine_.deallocate_live(item)) [[unlikely]]
        {
            ctrl->release_handle_ref();
        }
    }

    inline std::size_t Pool::trim(std::size_t keep_min)
    {
        return engine_.trim(keep_min);
    }

    // ---------------------------------------------------------------------------
    // Pool — Observability & concurrency metadata
    // ---------------------------------------------------------------------------

    inline PoolStats Pool::stats()
    {
        return engine_.stats();
    }

    inline std::uint64_t Pool::live_allocation_count() const noexcept
    {
        return engine_.live_allocation_count();
    }

    inline std::size_t Pool::getAllocatedMemory()
    {
        return engine_.getAllocatedMemory();
    }

    inline bool Pool::isThreadSafe() const noexcept
    {
        return engine_.isThreadSafe();
    }

    inline std::string_view Pool::lockPolicyName() const noexcept
    {
        return engine_.lockPolicyName();
    }

    // ---------------------------------------------------------------------------
    // Pool — Lifetime handles & tokens
    // ---------------------------------------------------------------------------

    inline PoolHandle Pool::handle()
    {
        return PoolHandle(control_);
    }

    inline PoolLifetimeToken Pool::lifetime_token()
    {
        return PoolLifetimeToken(control_);
    }


    // ---------------------------------------------------------------------------
    // PoolControlBlock / PoolHandle — Deferred lifetime methods (need complete Pool)
    // ---------------------------------------------------------------------------

    inline void PoolControlBlock::release_handle_ref() noexcept
    {
        // Keep PoolControlBlock alive until this function returns, even if a
        // concurrent or winning retirement deletes Pool (which drops Pool's
        // own block_ref).
        add_block_ref();

        if (handle_refs_.fetch_sub(1, std::memory_order_seq_cst) == 1 && heap_owned_)
        {
            retire_epoch_.fetch_add(1, std::memory_order_seq_cst);

            for (;;)
            {
                bool expected = false;
                if (!retiring_.compare_exchange_strong(
                        expected, true,
                        std::memory_order_seq_cst, std::memory_order_acquire))
                {
                    break;
                }

                const std::uint64_t seen_epoch =
                    retire_epoch_.load(std::memory_order_seq_cst);

                if (!alive_.load(std::memory_order_acquire))
                {
                    retiring_.store(false, std::memory_order_release);
                    break;
                }

                Pool* p = pool_.load(std::memory_order_acquire);
                const bool idle =
                    (handle_refs_.load(std::memory_order_seq_cst) == 0) &&
                    (p != nullptr && p->live_allocation_count() == 0) &&
                    (handle_refs_.load(std::memory_order_seq_cst) == 0);

                if (idle)
                {
                    mark_dead();
                    retiring_.store(false, std::memory_order_release);
                    delete p;
                    break;
                }

                retiring_.store(false, std::memory_order_seq_cst);
                if (retire_epoch_.load(std::memory_order_seq_cst) == seen_epoch)
                {
                    break;
                }
            }
        }

        release_block_ref();
    }

    inline std::uint64_t PoolControlBlock::non_empty_slabs() const noexcept
    {
        // Atomic load of engine_ makes the pointer read race-free. Chasing
        // DomainEngine counts is not death-safe; callers must not race death.
        impl::PoolDomainEngine* engine = engine_.load(std::memory_order_acquire);
        return engine ? engine->non_empty_slabs() : 0;
    }

    inline std::uint64_t PoolControlBlock::live_allocation_count() const noexcept
    {
        if (!alive_.load(std::memory_order_acquire))
        {
            return 0;
        }
        impl::PoolDomainEngine* engine = engine_.load(std::memory_order_acquire);
        if (!engine)
        {
            return 0;
        }
        if (engine->non_empty_slabs() == 0)
        {
            return 0;
        }
        return engine->live_allocation_count();
    }

    inline PoolHandle PoolHandle::create()
    {
        Pool* pool = new Pool();
        pool->control()->set_heap_owned();
        return PoolHandle(pool->control());
    }

} // namespace spallocator

#endif // POOL_HPP_

// Ownership helpers (PoolDeleter, make_pool_*, PoolAllocator). Included after
// the Pool guard so a standalone #include "pool_helpers.hpp" still works via
// pool.hpp, and #include "pool.hpp" pulls the helpers for convenience.
#include "pool_helpers.hpp"
