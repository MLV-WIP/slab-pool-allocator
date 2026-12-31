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

#ifndef POOL_LIFETIME_HPP_
#define POOL_LIFETIME_HPP_

#include <atomic>
#include <cstdint>

// Pool lifetime meta-management: control block, lifetime tokens, and handles.
// Separated from pool.hpp so the allocator facade stays focused on routing.
//
// Methods that require a complete Pool / DomainEngine (PoolHandle::create,
// live_allocation_count, non_empty_slabs, and deleting a heap-owned Pool on
// last handle drop) are defined in pool.hpp after class Pool.

namespace spallocator
{

    class Pool;

    namespace impl
    {
        template<bool EnableSlabProxy>
        class DomainEngine;
        using PoolDomainEngine = DomainEngine<true>;
    }


    // Shared side state for Pool lifetime vs handles / observers.
    // Heap-allocated; outlives Pool when block_refs remain (token / handle pin).
    //
    // Live-allocation sticky bits live on DomainEngine::non_empty_slabs_
    // (bits 0..47 = class 16/32/64, 48..62 = class 128, bit 63 = large_slab).
    class PoolControlBlock
    {
    public: // lifetime & reference counting
        static PoolControlBlock* create(Pool* pool);

        void add_block_ref() noexcept;
        void release_block_ref() noexcept;

        void add_handle_ref() noexcept;
        // Drops handle_refs; may delete heap-owned Pool if also idle.
        // Defined in pool.hpp (needs complete Pool).
        void release_handle_ref() noexcept;

    public: // status & queries
        [[nodiscard]] bool is_alive() const noexcept;
        [[nodiscard]] bool is_heap_owned() const noexcept;
        [[nodiscard]] Pool* pool() const noexcept;

        // Defined in pool.hpp (delegates to DomainEngine when alive).
        [[nodiscard]] std::uint64_t live_allocation_count() const noexcept;
        [[nodiscard]] std::uint64_t non_empty_slabs() const noexcept;
        [[nodiscard]] std::uint64_t handle_ref_count() const noexcept;
        [[nodiscard]] std::uint64_t block_ref_count() const noexcept;

        // --- Internal Pool / DomainEngine integration ---

    public: // Pool / DomainEngine glue
        void set_heap_owned() noexcept;
        void bind_engine(impl::PoolDomainEngine* engine) noexcept;

        [[nodiscard]] std::atomic<std::uint64_t>* handle_refs_ptr() noexcept;
        [[nodiscard]] const bool* heap_owned_ptr() const noexcept;

        // ~Pool / successful retire: publish dead, drop Pool* / engine*.
        void mark_dead() noexcept;

    private: // construction & non-copyable
        PoolControlBlock() = default;
        ~PoolControlBlock() = default;

        PoolControlBlock(const PoolControlBlock&) = delete;
        PoolControlBlock& operator=(const PoolControlBlock&) = delete;
        PoolControlBlock(PoolControlBlock&&) = delete;
        PoolControlBlock& operator=(PoolControlBlock&&) = delete;

    private: // data members (packed into a single 64-byte cache line)
        std::atomic<std::uint64_t> block_refs_{0};
        std::atomic<std::uint64_t> handle_refs_{0};
        std::atomic<std::uint64_t> retire_epoch_{0};
        std::atomic<bool> alive_{false};
        std::atomic<bool> retiring_{false};
        bool heap_owned_{false};
        std::atomic<Pool*> pool_{nullptr};
        std::atomic<impl::PoolDomainEngine*> engine_{nullptr};
    };


    // Observer / factory pin (PoolLifetimeToken): block_refs only (does not keep empty
    // heap pools alive). Outlives Pool so !alive can be observed. PoolDeleter
    // snapshots Pool* at construction; leftover owners after ~Pool are misuse.
    class PoolLifetimeToken
    {
    public: // construction & assignment
        PoolLifetimeToken() noexcept = default;
        PoolLifetimeToken(const PoolLifetimeToken& other) noexcept;
        PoolLifetimeToken(PoolLifetimeToken&& other) noexcept;
        ~PoolLifetimeToken();

        PoolLifetimeToken& operator=(const PoolLifetimeToken& other) noexcept;
        PoolLifetimeToken& operator=(PoolLifetimeToken&& other) noexcept;

    public: // accessors
        // nullptr if empty token or pool already marked dead.
        [[nodiscard]] Pool* get() const noexcept;
        [[nodiscard]] bool alive() const noexcept;
        explicit operator bool() const noexcept;

        [[nodiscard]] PoolControlBlock* control() const noexcept { return block_; }

        // --- Internal implementation ---

    private: // helpers
        friend class Pool;
        friend class PoolHandle;
        explicit PoolLifetimeToken(PoolControlBlock* block) noexcept;

        void retain() noexcept;
        void release() noexcept;

    private: // data members
        PoolControlBlock* block_{nullptr};
    };


    // Share of a PoolControlBlock that pins handle_refs (keeps empty heap pools
    // alive). From Pool::handle() or PoolHandle::create().
    class PoolHandle
    {
    public: // factory & construction
        // Heap domain: new Pool marked heap-owned; retired when handle_refs and
        // live allocations are both zero. Defined in pool.hpp (needs complete Pool).
        static PoolHandle create();

        PoolHandle() noexcept = default;
        PoolHandle(const PoolHandle& other) noexcept;
        PoolHandle(PoolHandle&& other) noexcept;
        ~PoolHandle();

        PoolHandle& operator=(const PoolHandle& other) noexcept;
        PoolHandle& operator=(PoolHandle&& other) noexcept;

    public: // accessors
        // nullptr if empty handle or pool already marked dead.
        [[nodiscard]] Pool* get() const noexcept;
        explicit operator bool() const noexcept;

        // Observer / factory argument (block_refs only; does not bump handle_refs).
        [[nodiscard]] PoolLifetimeToken lifetime_token() const noexcept;

        [[nodiscard]] PoolControlBlock* control() const noexcept { return block_; }

        // --- Internal implementation ---

    private: // helpers
        friend class Pool;
        explicit PoolHandle(PoolControlBlock* block) noexcept;

        void retain() noexcept;
        void release() noexcept;

    private: // data members
        PoolControlBlock* block_{nullptr};
    };


    // ---------------------------------------------------------------------------
    // PoolControlBlock — Lifetime & reference counting
    // ---------------------------------------------------------------------------

    inline PoolControlBlock* PoolControlBlock::create(Pool* pool)
    {
        auto* block = new PoolControlBlock();
        block->pool_.store(pool, std::memory_order_relaxed);
        block->alive_.store(true, std::memory_order_release);
        // One block_ref held by the Pool object for the lifetime of Pool.
        block->block_refs_.store(1, std::memory_order_relaxed);
        return block;
    }

    inline void PoolControlBlock::add_block_ref() noexcept
    {
        block_refs_.fetch_add(1, std::memory_order_relaxed);
    }

    inline void PoolControlBlock::release_block_ref() noexcept
    {
        if (block_refs_.fetch_sub(1, std::memory_order_acq_rel) == 1)
        {
            delete this;
        }
    }

    inline void PoolControlBlock::add_handle_ref() noexcept
    {
        handle_refs_.fetch_add(1, std::memory_order_relaxed);
    }


    // ---------------------------------------------------------------------------
    // PoolControlBlock — Status & queries
    // ---------------------------------------------------------------------------

    inline bool PoolControlBlock::is_alive() const noexcept
    {
        return alive_.load(std::memory_order_acquire);
    }

    inline bool PoolControlBlock::is_heap_owned() const noexcept
    {
        return heap_owned_;
    }

    inline Pool* PoolControlBlock::pool() const noexcept
    {
        return pool_.load(std::memory_order_acquire);
    }

    inline std::uint64_t PoolControlBlock::handle_ref_count() const noexcept
    {
        return handle_refs_.load(std::memory_order_acquire);
    }

    inline std::uint64_t PoolControlBlock::block_ref_count() const noexcept
    {
        return block_refs_.load(std::memory_order_acquire);
    }


    // ---------------------------------------------------------------------------
    // PoolControlBlock — Pool / DomainEngine glue
    // ---------------------------------------------------------------------------

    inline void PoolControlBlock::set_heap_owned() noexcept
    {
        heap_owned_ = true;
    }

    inline void PoolControlBlock::bind_engine(impl::PoolDomainEngine* engine) noexcept
    {
        engine_.store(engine, std::memory_order_release);
    }

    inline std::atomic<std::uint64_t>* PoolControlBlock::handle_refs_ptr() noexcept
    {
        return &handle_refs_;
    }

    inline const bool* PoolControlBlock::heap_owned_ptr() const noexcept
    {
        return &heap_owned_;
    }

    inline void PoolControlBlock::mark_dead() noexcept
    {
        alive_.store(false, std::memory_order_release);
        pool_.store(nullptr, std::memory_order_release);
        engine_.store(nullptr, std::memory_order_release);
    }


    // ---------------------------------------------------------------------------
    // PoolLifetimeToken — Public API
    // ---------------------------------------------------------------------------

    inline PoolLifetimeToken::PoolLifetimeToken(const PoolLifetimeToken& other) noexcept
        : block_(other.block_)
    {
        retain();
    }

    inline PoolLifetimeToken::PoolLifetimeToken(PoolLifetimeToken&& other) noexcept
        : block_(other.block_)
    {
        other.block_ = nullptr;
    }

    inline PoolLifetimeToken::~PoolLifetimeToken()
    {
        release();
    }

    inline PoolLifetimeToken& PoolLifetimeToken::operator=(const PoolLifetimeToken& other) noexcept
    {
        if (this != &other)
        {
            release();
            block_ = other.block_;
            retain();
        }
        return *this;
    }

    inline PoolLifetimeToken& PoolLifetimeToken::operator=(PoolLifetimeToken&& other) noexcept
    {
        if (this != &other)
        {
            release();
            block_ = other.block_;
            other.block_ = nullptr;
        }
        return *this;
    }

    inline Pool* PoolLifetimeToken::get() const noexcept
    {
        if (!block_ || !block_->is_alive())
        {
            return nullptr;
        }

        // Atomic load is race-free against mark_dead. The returned Pool* is
        // not safe to use unless the caller separately synchronizes with
        // Pool destruction.
        return block_->pool();
    }

    inline bool PoolLifetimeToken::alive() const noexcept
    {
        return block_ && block_->is_alive();
    }

    inline PoolLifetimeToken::operator bool() const noexcept
    {
        return alive();
    }


    // ---------------------------------------------------------------------------
    // PoolLifetimeToken — Internal helpers
    // ---------------------------------------------------------------------------

    inline PoolLifetimeToken::PoolLifetimeToken(PoolControlBlock* block) noexcept
        : block_(block)
    {
        retain();
    }

    inline void PoolLifetimeToken::retain() noexcept
    {
        if (block_)
        {
            block_->add_block_ref();
        }
    }

    inline void PoolLifetimeToken::release() noexcept
    {
        if (block_)
        {
            block_->release_block_ref();
            block_ = nullptr;
        }
    }


    // ---------------------------------------------------------------------------
    // PoolHandle — Public API
    // ---------------------------------------------------------------------------

    inline PoolHandle::PoolHandle(const PoolHandle& other) noexcept
        : block_(other.block_)
    {
        retain();
    }

    inline PoolHandle::PoolHandle(PoolHandle&& other) noexcept
        : block_(other.block_)
    {
        other.block_ = nullptr;
    }

    inline PoolHandle::~PoolHandle()
    {
        release();
    }

    inline PoolHandle& PoolHandle::operator=(const PoolHandle& other) noexcept
    {
        if (this != &other)
        {
            release();
            block_ = other.block_;
            retain();
        }
        return *this;
    }

    inline PoolHandle& PoolHandle::operator=(PoolHandle&& other) noexcept
    {
        if (this != &other)
        {
            release();
            block_ = other.block_;
            other.block_ = nullptr;
        }
        return *this;
    }

    inline Pool* PoolHandle::get() const noexcept
    {
        if (!block_ || !block_->is_alive())
        {
            return nullptr;
        }

        // Atomic load is race-free against mark_dead. The returned Pool* is
        // not safe to use unless the caller separately synchronizes with
        // Pool destruction.
        return block_->pool();
    }

    inline PoolHandle::operator bool() const noexcept
    {
        return get() != nullptr;
    }

    inline PoolLifetimeToken PoolHandle::lifetime_token() const noexcept
    {
        return PoolLifetimeToken(block_);
    }


    // ---------------------------------------------------------------------------
    // PoolHandle — Internal helpers
    // ---------------------------------------------------------------------------

    inline PoolHandle::PoolHandle(PoolControlBlock* block) noexcept
        : block_(block)
    {
        retain();
    }

    inline void PoolHandle::retain() noexcept
    {
        if (block_)
        {
            block_->add_block_ref();
            block_->add_handle_ref();
        }
    }

    inline void PoolHandle::release() noexcept
    {
        if (block_)
        {
            block_->release_handle_ref();
            block_->release_block_ref();
            block_ = nullptr;
        }
    }

} // namespace spallocator

#endif // POOL_LIFETIME_HPP_
