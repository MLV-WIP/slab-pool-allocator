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

#ifndef POOL_HELPERS_HPP_
#define POOL_HELPERS_HPP_

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <limits>
#include <memory>
#include <new>
#include <ranges>
#include <stdexcept>
#include <utility>

#include "pool.hpp"

namespace spallocator
{
    // Detected misuse on the Pool ownership path: a null Pool* or a free that
    // a live Pool rejected. Use after ~Pool is undefined and not reliably
    // caught here. debug_println is a no-op unless VDEBUG; the stderr line is the
    // abort message in all builds.
    [[noreturn]] inline void pool_abort_misuse(char const* why) noexcept
    {
        debug_println("spallocator Pool misuse: {}", why);
        try
        {
            print(stderr, "spallocator Pool misuse: {}\n", why);
        }
        catch (...)
        {
            // Print can throw; this noexcept abort path must still terminate.
            std::abort();
        }
        std::abort();
    }

    // noexcept free for unique_ptr / allocator paths. Invalid pointers or a
    // missing Pool are programming errors; abort rather than throw through a
    // noexcept boundary. Pool must outlive this call.
    inline void pool_deallocate_noexcept(Pool* pool, std::byte* p) noexcept
    {
        if (!pool)
        {
            pool_abort_misuse(
                "deallocate with no Pool; destroy owners before the Pool "
                "(dispose-with-outstanding-owners is Arena)");
        }
        if (!pool->try_deallocate(p))
        {
            pool_abort_misuse(
                "deallocate failed; invalid pointer or Pool no longer owns "
                "this allocation");
        }
    }

    inline void pool_deallocate_noexcept(Pool& pool, std::byte* p) noexcept
    {
        pool_deallocate_noexcept(&pool, p);
    }

    // Custom deleter for unique_ptr that uses Pool::try_deallocate.
    // Holds a non-owning Pool*; the Pool must outlive this deleter's use.
    // Always finalizes ~T and frees. Dispose-with-outstanding-owners is Arena.
    template<typename T>
    struct PoolDeleter
    {
        Pool* pool = nullptr;

        // Default-constructible so unique_pool_ptr can be empty without wrapping
        // in std::optional (avoids GCC 16 -Werror=maybe-uninitialized false
        // positives on optional payload destruction under -O3).
        PoolDeleter() noexcept = default;
        explicit PoolDeleter(Pool* p) noexcept : pool(p) {}
        explicit PoolDeleter(Pool& p) noexcept : pool(&p) {}
        explicit PoolDeleter(PoolHandle const& handle) noexcept
            : pool(handle.get())
        {
        }
        explicit PoolDeleter(PoolLifetimeToken const& token) noexcept
            : pool(token.get())
        {
        }

        void operator()(T* p) const noexcept
        {
            if (!p)
            {
                return;
            }
            // Explicit dtor: storage came from placement new via make_pool_unique.
            p->~T();
            pool_deallocate_noexcept(pool, reinterpret_cast<std::byte*>(p));
        }
    };

    // Specialization for array types
    template<typename T>
    struct PoolDeleter<T[]>
    {
        Pool* pool = nullptr;
        std::size_t size = 0;

        PoolDeleter() noexcept = default;
        PoolDeleter(Pool* p, std::size_t n) noexcept
            : pool(p), size(n)
        {
        }
        PoolDeleter(Pool& p, std::size_t n) noexcept
            : pool(&p), size(n)
        {
        }
        PoolDeleter(PoolHandle const& handle, std::size_t n) noexcept
            : pool(handle.get()), size(n)
        {
        }
        PoolDeleter(PoolLifetimeToken const& token, std::size_t n) noexcept
            : pool(token.get()), size(n)
        {
        }

        void operator()(T* p) const noexcept  // Note: T*, not T*[]
        {
            if (!p)
            {
                return;
            }
            // Destroy in reverse construction order (same as new[] / unique_ptr).
            std::ranges::for_each(std::views::counted(p, size) | std::views::reverse,
                                  [](T& elem){ elem.~T(); });
            pool_deallocate_noexcept(pool, reinterpret_cast<std::byte*>(p));
        }
    };

    // Type alias for unique_ptr with pool-based deallocation
    template<typename T>
    using unique_pool_ptr = std::unique_ptr<T, PoolDeleter<T>>;

    namespace detail
    {
        inline Pool* require_live_pool(Pool* pool)
        {
            if (!pool)
            {
                debug_println(
                    "spallocator Pool misuse: factory called with no live Pool "
                    "(destroyed or empty handle)");
                throw std::logic_error(
                    "pool factory: Pool is not alive (destroyed or empty handle)");
            }
            return pool;
        }

        inline Pool* require_live_pool(PoolLifetimeToken const& token)
        {
            return require_live_pool(token.get());
        }

        inline Pool* require_live_pool(PoolHandle const& handle)
        {
            return require_live_pool(handle.get());
        }

        inline std::size_t pool_array_bytes(std::size_t count, std::size_t elem_size)
        {
            if (count > std::numeric_limits<std::size_t>::max() / elem_size)
            {
                throw std::bad_array_new_length();
            }
            return count * elem_size;
        }
    }

    // Single object: placement new; on ctor throw, return the slot (strong guarantee).
    template<typename T, typename... Args>
        requires (!std::is_array_v<T>)
    // Not constexpr: these helpers perform runtime pool allocation / placement-new.
    unique_pool_ptr<T> make_pool_unique(Pool* pool, Args&&... args)
    {
        static_assert(alignof(T) <= kMaxAlignment,
            "make_pool_unique: alignof(T) exceeds Pool max alignment (128)");
        pool = detail::require_live_pool(pool);
        void* mem = pool->allocate(sizeof(T), clampTypedAlignment(alignof(T)));
        try
        {
            T* obj = new (mem) T(std::forward<Args>(args)...);
            return unique_pool_ptr<T>(obj, PoolDeleter<T>{pool});
        }
        catch (...)
        {
            // Constructor failed: object was never constructed; return the slot.
            pool->deallocate(reinterpret_cast<std::byte*>(mem));
            throw;
        }
    }

    template<typename T, typename... Args>
        requires (!std::is_array_v<T>)
    unique_pool_ptr<T> make_pool_unique(PoolLifetimeToken const& token, Args&&... args)
    {
        return make_pool_unique<T>(detail::require_live_pool(token),
                                   std::forward<Args>(args)...);
    }

    template<typename T, typename... Args>
        requires (!std::is_array_v<T>)
    unique_pool_ptr<T> make_pool_unique(Pool& pool, Args&&... args)
    {
        return make_pool_unique<T>(&pool, std::forward<Args>(args)...);
    }

    template<typename T, typename... Args>
        requires (!std::is_array_v<T>)
    unique_pool_ptr<T> make_pool_unique(PoolHandle const& handle, Args&&... args)
    {
        return make_pool_unique<T>(detail::require_live_pool(handle),
                                   std::forward<Args>(args)...);
    }

    // Unbounded array: Pool::allocate returns the user pointer (header already
    // written). Strong exception guarantee if an element ctor throws.
    template<typename T>
        requires std::is_unbounded_array_v<T>
    unique_pool_ptr<T> make_pool_unique(Pool* pool, std::size_t size)
    {
        using ElementType = std::remove_extent_t<T>;
        static_assert(alignof(ElementType) <= kMaxAlignment,
            "make_pool_unique: alignof(element) exceeds Pool max alignment (128)");

        pool = detail::require_live_pool(pool);
        std::size_t array_size =
            detail::pool_array_bytes(size, sizeof(ElementType));
        std::size_t alignment = clampTypedAlignment(
            alignof(ElementType) > alignof(std::size_t) ?
            alignof(ElementType) : alignof(std::size_t));

        std::byte* mem = pool->allocate(array_size, alignment);
        auto* array_ptr = reinterpret_cast<ElementType*>(mem);

        std::size_t constructed = 0;
        try
        {
            for (; constructed < size; ++constructed)
            {
                new (&array_ptr[constructed]) ElementType();
            }
        }
        catch (...)
        {
            while (constructed > 0)
            {
                array_ptr[--constructed].~ElementType();
            }
            pool->deallocate(mem);
            throw;
        }

        return unique_pool_ptr<T>(array_ptr, PoolDeleter<T>{pool, size});
    }

    template<typename T>
        requires std::is_unbounded_array_v<T>
    unique_pool_ptr<T> make_pool_unique(PoolLifetimeToken const& token, std::size_t size)
    {
        return make_pool_unique<T>(detail::require_live_pool(token), size);
    }

    template<typename T>
        requires std::is_unbounded_array_v<T>
    unique_pool_ptr<T> make_pool_unique(Pool& pool, std::size_t size)
    {
        return make_pool_unique<T>(&pool, size);
    }

    template<typename T>
        requires std::is_unbounded_array_v<T>
    unique_pool_ptr<T> make_pool_unique(PoolHandle const& handle, std::size_t size)
    {
        return make_pool_unique<T>(detail::require_live_pool(handle), size);
    }

    // Known bound array version (deleted - use std::array instead)
    template<typename T, typename... Args>
        requires std::is_bounded_array_v<T>
    void make_pool_unique(Pool& pool, Args&&... args) = delete;

    template<typename T, typename... Args>
        requires std::is_bounded_array_v<T>
    void make_pool_unique(PoolHandle const& handle, Args&&... args) = delete;


    // =========================================================================
    // PoolAllocator - C++ Standard Allocator using Pool
    // =========================================================================

    // C++17-compliant allocator for STL containers (also used by make_pool_shared).
    // Design decisions (see also IMPLEMENTATION.md — Smart pointers):
    // 1. Holds a non-owning Pool*; the Pool must outlive allocator use
    // 2. Stateful — unequal when Pool pointers differ
    // 3. Alignment-aware via Pool::allocate(bytes, alignof(T))
    // 4. POCCA/POCMA/POCS false — pool pin is not transferred by container assign
    // 5. Equal iff same Pool*; allocate throws if pool is null; free always
    //    try_deallocate (abort on failure). Dispose rescue is Arena's job.
    // Note: allocate_shared with PoolAllocator puts the control block in the pool.
    // make_pool_shared uses this path so object + control block share one Pool
    // allocation. Pool must outlive the shared_ptr (and any weak_ptr that keeps
    // the combined block alive).

    template<typename T>
    class PoolAllocator
    {
    public:
        using value_type = T;
        using size_type = std::size_t;
        using difference_type = std::ptrdiff_t;
        using propagate_on_container_copy_assignment = std::false_type;
        using propagate_on_container_move_assignment = std::false_type;
        using propagate_on_container_swap = std::false_type;
        using is_always_equal = std::false_type;

        static_assert(alignof(T) <= kMaxAlignment,
            "PoolAllocator: alignof(T) exceeds Pool max alignment (128)");

        explicit PoolAllocator(Pool* pool) noexcept
            : pool_(pool)
        {
        }
        explicit PoolAllocator(PoolLifetimeToken const& token) noexcept
            : pool_(token.get())
        {
        }
        explicit PoolAllocator(Pool& pool) noexcept
            : pool_(&pool)
        {
        }
        explicit PoolAllocator(PoolHandle const& handle) noexcept
            : pool_(handle.get())
        {
        }

        PoolAllocator(const PoolAllocator&) noexcept = default;

        template<typename U>
        PoolAllocator(const PoolAllocator<U>& other) noexcept
            : pool_(other.pool_)
        {
        }

        [[nodiscard]] T* allocate(std::size_t n)
        {
            if (n > std::numeric_limits<std::size_t>::max() / sizeof(T))
            {
                throw std::bad_array_new_length();
            }

            if (!pool_)
            {
                debug_println(
                    "spallocator Pool misuse: PoolAllocator::allocate with no "
                    "Pool; Pool must outlive allocator use");
                throw std::bad_alloc();
            }

            std::size_t bytes = n * sizeof(T);
            std::byte* mem = pool_->allocate(
                bytes, clampTypedAlignment(alignof(T)));
            return reinterpret_cast<T*>(mem);
        }

        // Must not throw ([allocator.requirements]); a null Pool* or a free
        // rejected by a live Pool aborts. Pool must outlive deallocate.
        void deallocate(T* p, std::size_t n) noexcept
        {
            (void)n;  // Size not needed for pool deallocation
            if (p)
            {
                pool_deallocate_noexcept(pool_, reinterpret_cast<std::byte*>(p));
            }
        }

        template<typename U>
        friend bool operator==(const PoolAllocator& lhs, const PoolAllocator<U>& rhs) noexcept
        {
            return lhs.pool_ == rhs.pool_;
        }

        template<typename U>
        friend bool operator!=(const PoolAllocator& lhs, const PoolAllocator<U>& rhs) noexcept
        {
            return !(lhs == rhs);
        }

        template<typename U>
        friend class PoolAllocator;

        [[nodiscard]] Pool* pool() const noexcept { return pool_; }

    private:
        Pool* pool_ = nullptr;
    };

    // =========================================================================
    // make_pool_shared — allocate_shared + PoolAllocator (one Pool block)
    // =========================================================================

    // Object and shared_ptr control block share one Pool allocation.
    // Pool must outlive owners. Last shared_ptr
    // runs ~T(); the block returns to the Pool when the last weak_ptr drops.
    // Arena stays split-block so leftover shared_ptrs can survive dispose.
    template<typename T, typename... Args>
        requires (!std::is_array_v<T>)
    std::shared_ptr<T> make_pool_shared(Pool* pool, Args&&... args)
    {
        static_assert(alignof(T) <= kMaxAlignment,
            "make_pool_shared: alignof(T) exceeds Pool max alignment (128)");
        pool = detail::require_live_pool(pool);
        PoolAllocator<T> alloc(pool);
        return std::allocate_shared<T>(alloc, std::forward<Args>(args)...);
    }

    template<typename T, typename... Args>
        requires (!std::is_array_v<T>)
    std::shared_ptr<T> make_pool_shared(PoolLifetimeToken const& token, Args&&... args)
    {
        return make_pool_shared<T>(detail::require_live_pool(token),
                                   std::forward<Args>(args)...);
    }

    template<typename T, typename... Args>
        requires (!std::is_array_v<T>)
    std::shared_ptr<T> make_pool_shared(Pool& pool, Args&&... args)
    {
        return make_pool_shared<T>(&pool, std::forward<Args>(args)...);
    }

    template<typename T, typename... Args>
        requires (!std::is_array_v<T>)
    std::shared_ptr<T> make_pool_shared(PoolHandle const& handle, Args&&... args)
    {
        return make_pool_shared<T>(detail::require_live_pool(handle),
                                   std::forward<Args>(args)...);
    }

    // Unbounded array (C++20): shared_ptr tracks length in the control block.
    template<typename T>
        requires std::is_unbounded_array_v<T>
    std::shared_ptr<T> make_pool_shared(Pool* pool, std::size_t size)
    {
        using ElementType = std::remove_extent_t<T>;
        static_assert(alignof(ElementType) <= kMaxAlignment,
            "make_pool_shared: alignof(element) exceeds Pool max alignment (128)");

        pool = detail::require_live_pool(pool);

        // allocate_shared adds control-block storage to `size`. For byte
        // elements that sum can wrap, and PoolAllocator then sees only the
        // wrapped count. Reject multiply overflow and the Pool byte cap first.
        const std::size_t array_bytes =
            detail::pool_array_bytes(size, sizeof(ElementType));
        if (array_bytes > kMaxAllocationBytes)
        {
            throw std::out_of_range(
                "Allocation size exceeds maximum limit for domain allocator");
        }

        PoolAllocator<ElementType> alloc(pool);
        return std::allocate_shared<T>(alloc, size);
    }

    template<typename T>
        requires std::is_unbounded_array_v<T>
    std::shared_ptr<T> make_pool_shared(PoolLifetimeToken const& token, std::size_t size)
    {
        return make_pool_shared<T>(detail::require_live_pool(token), size);
    }

    template<typename T>
        requires std::is_unbounded_array_v<T>
    std::shared_ptr<T> make_pool_shared(Pool& pool, std::size_t size)
    {
        return make_pool_shared<T>(&pool, size);
    }

    template<typename T>
        requires std::is_unbounded_array_v<T>
    std::shared_ptr<T> make_pool_shared(PoolHandle const& handle, std::size_t size)
    {
        return make_pool_shared<T>(detail::require_live_pool(handle), size);
    }

    // Unbounded array with fill value.
    template<typename T>
        requires std::is_unbounded_array_v<T>
    std::shared_ptr<T> make_pool_shared(Pool* pool, std::size_t size,
                                        const std::remove_extent_t<T>& init_value)
    {
        using ElementType = std::remove_extent_t<T>;
        static_assert(alignof(ElementType) <= kMaxAlignment,
            "make_pool_shared: alignof(element) exceeds Pool max alignment (128)");

        pool = detail::require_live_pool(pool);

        // Same pre-check as the default array overload: allocate_shared can
        // wrap `size` plus control-block storage before PoolAllocator sees it.
        const std::size_t array_bytes =
            detail::pool_array_bytes(size, sizeof(ElementType));
        if (array_bytes > kMaxAllocationBytes)
        {
            throw std::out_of_range(
                "Allocation size exceeds maximum limit for domain allocator");
        }

        PoolAllocator<ElementType> alloc(pool);
        return std::allocate_shared<T>(alloc, size, init_value);
    }

    template<typename T>
        requires std::is_unbounded_array_v<T>
    std::shared_ptr<T> make_pool_shared(PoolLifetimeToken const& token, std::size_t size,
                                        const std::remove_extent_t<T>& init_value)
    {
        return make_pool_shared<T>(detail::require_live_pool(token), size, init_value);
    }

    template<typename T>
        requires std::is_unbounded_array_v<T>
    std::shared_ptr<T> make_pool_shared(Pool& pool, std::size_t size,
                                        const std::remove_extent_t<T>& init_value)
    {
        return make_pool_shared<T>(&pool, size, init_value);
    }

    template<typename T>
        requires std::is_unbounded_array_v<T>
    std::shared_ptr<T> make_pool_shared(PoolHandle const& handle, std::size_t size,
                                        const std::remove_extent_t<T>& init_value)
    {
        return make_pool_shared<T>(detail::require_live_pool(handle), size, init_value);
    }

    template<typename T, typename... Args>
        requires std::is_bounded_array_v<T>
    void make_pool_shared(Pool& pool, Args&&... args) = delete;

} // namespace spallocator

#endif // POOL_HELPERS_HPP_
