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

#ifndef ARENA_HELPERS_HPP_
#define ARENA_HELPERS_HPP_

#include <algorithm>
#include <cstdlib>
#include <limits>
#include <memory>
#include <new>
#include <ranges>
#include <stdexcept>
#include <type_traits>
#include <utility>

#include "arena.hpp"

namespace spallocator
{
    // =========================================================================
    // Arena ownership — tracked deleters (dispose / reset may outlive owners)
    // =========================================================================

    inline void arena_deallocate_noexcept(ArenaLifetimeToken& token, std::byte* p) noexcept
    {
        Arena* arena = token.get();
        if (!arena)
        {
            return; // disposed or epoch-stale — storage already reclaimed
        }
        if (!arena->try_deallocate(p))
        {
            std::abort();
        }
    }

    template<typename T>
    struct ArenaDeleter
    {
        ArenaLifetimeToken token;

        ArenaDeleter() noexcept = default;
        explicit ArenaDeleter(ArenaLifetimeToken t) noexcept : token(std::move(t)) {}
        explicit ArenaDeleter(Arena& arena) noexcept : token(arena.lifetime_token()) {}

        void operator()(T* p) const noexcept
        {
            if (!p)
            {
                return;
            }
            if (!token.alive())
            {
                return; // dispose / reset: skip ~T and free
            }
            p->~T();
            Arena* arena = token.get();
            if (!arena || !arena->try_deallocate(reinterpret_cast<std::byte*>(p)))
            {
                std::abort();
            }
        }
    };

    template<typename T>
    struct ArenaDeleter<T[]>
    {
        ArenaLifetimeToken token;
        std::size_t size;

        ArenaDeleter() noexcept : size(0) {}
        ArenaDeleter(ArenaLifetimeToken t, std::size_t n) noexcept
            : token(std::move(t)), size(n)
        {
        }
        ArenaDeleter(Arena& arena, std::size_t n) noexcept
            : token(arena.lifetime_token()), size(n)
        {
        }

        void operator()(T* p) const noexcept
        {
            if (!p)
            {
                return;
            }
            if (!token.alive())
            {
                return;
            }
            std::ranges::for_each(std::views::counted(p, size) | std::views::reverse,
                                  [](T& elem){ elem.~T(); });
            Arena* arena = token.get();
            if (!arena || !arena->try_deallocate(reinterpret_cast<std::byte*>(p)))
            {
                std::abort();
            }
        }
    };

    template<typename T>
    using unique_arena_ptr = std::unique_ptr<T, ArenaDeleter<T>>;

    namespace detail
    {
        inline Arena* require_live_arena(ArenaLifetimeToken const& token)
        {
            Arena* arena = token.get();
            if (!arena)
            {
                throw std::logic_error(
                    "arena factory: Arena is not alive (disposed, reset, or empty token)");
            }
            return arena;
        }

        inline std::size_t arena_array_bytes(std::size_t count, std::size_t elem_size)
        {
            if (count > std::numeric_limits<std::size_t>::max() / elem_size)
            {
                throw std::bad_array_new_length();
            }
            return count * elem_size;
        }

        // Heap allocator for make_arena_shared control blocks. Default path is
        // ordinary aligned new/delete. The tester can arm a one-shot throw so
        // shared_ptr construction fails the same way a real control-block
        // allocation would: the deleter runs once, then bad_alloc propagates.
        template<typename T>
        class ArenaSharedHeapAllocator
        {
        public:
            using value_type = T;

            ArenaSharedHeapAllocator() noexcept = default;

            template<typename U>
            ArenaSharedHeapAllocator(const ArenaSharedHeapAllocator<U>& other) noexcept
            {
                (void)other;
            }

            [[nodiscard]] T* allocate(std::size_t n)
            {
                throw_if_arena_test_failure(ArenaTestFailPoint::shared_control_block);
                if (n > (std::numeric_limits<std::size_t>::max)() / sizeof(T))
                {
                    throw std::bad_alloc();
                }
                return static_cast<T*>(::operator new(
                    n * sizeof(T), std::align_val_t{alignof(T)}));
            }

            void deallocate(T* p, std::size_t n) noexcept
            {
                (void)n;
                ::operator delete(p, std::align_val_t{alignof(T)});
            }
        };

        template<typename T, typename U>
        bool operator==(const ArenaSharedHeapAllocator<T>& lhs,
                        const ArenaSharedHeapAllocator<U>& rhs) noexcept
        {
            (void)lhs;
            (void)rhs;
            return true;
        }
    }

    template<typename T, typename... Args>
        requires (!std::is_array_v<T>)
    unique_arena_ptr<T> make_arena_unique(ArenaLifetimeToken token, Args&&... args)
    {
        static_assert(alignof(T) <= kMaxAlignment,
            "make_arena_unique: alignof(T) exceeds max alignment (128)");
        Arena* arena = detail::require_live_arena(token);
        void* mem = arena->allocate(sizeof(T), clampTypedAlignment(alignof(T)));
        try
        {
            T* obj = new (mem) T(std::forward<Args>(args)...);
            return unique_arena_ptr<T>(obj, ArenaDeleter<T>{std::move(token)});
        }
        catch (...)
        {
            arena->deallocate(reinterpret_cast<std::byte*>(mem));
            throw;
        }
    }

    template<typename T, typename... Args>
        requires (!std::is_array_v<T>)
    unique_arena_ptr<T> make_arena_unique(Arena& arena, Args&&... args)
    {
        return make_arena_unique<T>(arena.lifetime_token(), std::forward<Args>(args)...);
    }

    template<typename T>
        requires std::is_unbounded_array_v<T>
    unique_arena_ptr<T> make_arena_unique(ArenaLifetimeToken token, std::size_t size)
    {
        using ElementType = std::remove_extent_t<T>;
        static_assert(alignof(ElementType) <= kMaxAlignment,
            "make_arena_unique: alignof(element) exceeds max alignment (128)");

        Arena* arena = detail::require_live_arena(token);
        std::size_t array_size = detail::arena_array_bytes(size, sizeof(ElementType));
        std::size_t alignment = clampTypedAlignment(
            alignof(ElementType) > alignof(std::size_t) ?
            alignof(ElementType) : alignof(std::size_t));

        std::byte* mem = arena->allocate(array_size, alignment);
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
            arena->deallocate(mem);
            throw;
        }

        return unique_arena_ptr<T>(array_ptr, ArenaDeleter<T>{std::move(token), size});
    }

    template<typename T>
        requires std::is_unbounded_array_v<T>
    unique_arena_ptr<T> make_arena_unique(Arena& arena, std::size_t size)
    {
        return make_arena_unique<T>(arena.lifetime_token(), size);
    }

    template<typename T, typename... Args>
        requires std::is_bounded_array_v<T>
    void make_arena_unique(Arena& arena, Args&&... args) = delete;

    // Split-block: object in the Arena, heap control block + ArenaDeleter.
    // Payloads derived from std::enable_shared_from_this are excluded from
    // the leftover rescue and must be destroyed while the Arena is live,
    // before dispose / reset / ~Arena. Skipping ~T leaves their internal
    // weak_ptr alive, which can leak the heap control block. This applies to
    // every make_arena_shared overload.
    template<typename T, typename... Args>
        requires (!std::is_array_v<T>)
    std::shared_ptr<T> make_arena_shared(ArenaLifetimeToken token, Args&&... args)
    {
        static_assert(alignof(T) <= kMaxAlignment,
            "make_arena_shared: alignof(T) exceeds max alignment (128)");
        Arena* arena = detail::require_live_arena(token);
        void* mem = arena->allocate(sizeof(T), clampTypedAlignment(alignof(T)));
        T* obj = nullptr;
        try
        {
            obj = new (mem) T(std::forward<Args>(args)...);
        }
        catch (...)
        {
            arena->deallocate(reinterpret_cast<std::byte*>(mem));
            throw;
        }

        // shared_ptr control-block allocation is outside the ctor catch: if it
        // throws, the shared_ptr constructor runs ArenaDeleter, which already
        // frees the slot. Catching that throw here would free the slot twice.
        return std::shared_ptr<T>(obj, ArenaDeleter<T>{std::move(token)},
                                  detail::ArenaSharedHeapAllocator<T>{});
    }

    template<typename T, typename... Args>
        requires (!std::is_array_v<T>)
    std::shared_ptr<T> make_arena_shared(Arena& arena, Args&&... args)
    {
        return make_arena_shared<T>(arena.lifetime_token(), std::forward<Args>(args)...);
    }

    // Unbounded array: element count lives in ArenaDeleter (same as unique).
    template<typename T>
        requires std::is_unbounded_array_v<T>
    std::shared_ptr<T> make_arena_shared(ArenaLifetimeToken token, std::size_t size)
    {
        using ElementType = std::remove_extent_t<T>;
        static_assert(alignof(ElementType) <= kMaxAlignment,
            "make_arena_shared: alignof(element) exceeds max alignment (128)");

        Arena* arena = detail::require_live_arena(token);
        std::size_t array_size = detail::arena_array_bytes(size, sizeof(ElementType));
        std::size_t alignment = clampTypedAlignment(
            alignof(ElementType) > alignof(std::size_t) ?
            alignof(ElementType) : alignof(std::size_t));

        std::byte* mem = arena->allocate(array_size, alignment);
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
            arena->deallocate(mem);
            throw;
        }

        return std::shared_ptr<T>(array_ptr, ArenaDeleter<T>{std::move(token), size},
                                  detail::ArenaSharedHeapAllocator<ElementType>{});
    }

    template<typename T>
        requires std::is_unbounded_array_v<T>
    std::shared_ptr<T> make_arena_shared(Arena& arena, std::size_t size)
    {
        return make_arena_shared<T>(arena.lifetime_token(), size);
    }

    // Unbounded array with fill value.
    template<typename T>
        requires std::is_unbounded_array_v<T>
    std::shared_ptr<T> make_arena_shared(ArenaLifetimeToken token, std::size_t size,
                                         const std::remove_extent_t<T>& init_value)
    {
        using ElementType = std::remove_extent_t<T>;
        static_assert(alignof(ElementType) <= kMaxAlignment,
            "make_arena_shared: alignof(element) exceeds max alignment (128)");

        Arena* arena = detail::require_live_arena(token);
        std::size_t array_size = detail::arena_array_bytes(size, sizeof(ElementType));
        std::size_t alignment = clampTypedAlignment(
            alignof(ElementType) > alignof(std::size_t) ?
            alignof(ElementType) : alignof(std::size_t));

        std::byte* mem = arena->allocate(array_size, alignment);
        auto* array_ptr = reinterpret_cast<ElementType*>(mem);

        std::size_t constructed = 0;
        try
        {
            for (; constructed < size; ++constructed)
            {
                new (&array_ptr[constructed]) ElementType(init_value);
            }
        }
        catch (...)
        {
            while (constructed > 0)
            {
                array_ptr[--constructed].~ElementType();
            }
            arena->deallocate(mem);
            throw;
        }

        return std::shared_ptr<T>(array_ptr, ArenaDeleter<T>{std::move(token), size},
                                  detail::ArenaSharedHeapAllocator<ElementType>{});
    }

    template<typename T>
        requires std::is_unbounded_array_v<T>
    std::shared_ptr<T> make_arena_shared(Arena& arena, std::size_t size,
                                         const std::remove_extent_t<T>& init_value)
    {
        return make_arena_shared<T>(arena.lifetime_token(), size, init_value);
    }

    template<typename T, typename... Args>
        requires std::is_bounded_array_v<T>
    void make_arena_shared(Arena& arena, Args&&... args) = delete;

    // =========================================================================
    // ArenaAllocator — C++ standard allocator using Arena
    // =========================================================================

    // Same shape as PoolAllocator; holds ArenaLifetimeToken (alive + epoch).
    // allocate throws bad_alloc if !alive; deallocate no-ops if disposed/reset.
    // Destroy every container using ArenaAllocator before dispose / reset /
    // ~Arena. Only deallocate no-ops afterward; a container destructor can
    // still touch reclaimed storage, even for trivially destructible T. The
    // leftover rescue covers only make_arena_unique / make_arena_shared.
    // Likewise drop every shared_ptr and weak_ptr from allocate_shared with
    // ArenaAllocator before phase end: the control block can live in the
    // Arena. Use make_arena_shared (heap CB + ArenaDeleter) for the rescue.
    template<typename T>
    class ArenaAllocator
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
            "ArenaAllocator: alignof(T) exceeds max alignment (128)");

        explicit ArenaAllocator(ArenaLifetimeToken token) noexcept
            : token_(std::move(token))
        {
        }
        explicit ArenaAllocator(Arena& arena) noexcept
            : token_(arena.lifetime_token())
        {
        }

        ArenaAllocator(const ArenaAllocator&) noexcept = default;

        template<typename U>
        ArenaAllocator(const ArenaAllocator<U>& other) noexcept
            : token_(other.token_)
        {
        }

        [[nodiscard]] T* allocate(std::size_t n)
        {
            if (n > std::numeric_limits<std::size_t>::max() / sizeof(T))
            {
                throw std::bad_array_new_length();
            }

            Arena* arena = token_.get();
            if (!arena)
            {
                throw std::bad_alloc();
            }

            std::size_t bytes = n * sizeof(T);
            try
            {
                std::byte* mem = arena->allocate(
                    bytes, clampTypedAlignment(alignof(T)));
                return reinterpret_cast<T*>(mem);
            }
            catch (std::bad_alloc const&)
            {
                throw;
            }
            catch (...)
            {
                // Arena uses invalid_argument / out_of_range (incl. ladder max);
                // allocator-aware containers expect bad_alloc.
                throw std::bad_alloc();
            }
        }

        void deallocate(T* p, std::size_t n) noexcept
        {
            (void)n;
            if (p)
            {
                arena_deallocate_noexcept(token_, reinterpret_cast<std::byte*>(p));
            }
        }

        template<typename U>
        friend bool operator==(const ArenaAllocator& lhs,
                               const ArenaAllocator<U>& rhs) noexcept
        {
            return lhs.token().control() == rhs.token().control() &&
                   lhs.token().epoch() == rhs.token().epoch();
        }

        template<typename U>
        friend bool operator!=(const ArenaAllocator& lhs,
                               const ArenaAllocator<U>& rhs) noexcept
        {
            return !(lhs == rhs);
        }

        template<typename U>
        friend class ArenaAllocator;

        [[nodiscard]] ArenaLifetimeToken const& token() const noexcept { return token_; }

    private:
        ArenaLifetimeToken token_;
    };

} // namespace spallocator

#endif // ARENA_HELPERS_HPP_
