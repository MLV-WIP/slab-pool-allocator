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
#include <memory>
#include <ranges>
#include <stdexcept>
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
        const std::size_t size;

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
    }

    template<typename T, typename... Args>
        requires (!std::is_array_v<T>)
    unique_arena_ptr<T> make_arena_unique(ArenaLifetimeToken token, Args&&... args)
    {
        static_assert(alignof(T) <= kMaxAlignment,
            "make_arena_unique: alignof(T) exceeds max alignment (128)");
        Arena* arena = detail::require_live_arena(token);
        void* mem = arena->allocate(sizeof(T), alignof(T));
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
        std::size_t array_size = sizeof(ElementType) * size;
        std::size_t alignment = alignof(ElementType) > alignof(std::size_t) ?
                                alignof(ElementType) : alignof(std::size_t);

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

    template<typename T, typename... Args>
        requires (!std::is_array_v<T>)
    std::shared_ptr<T> make_arena_shared(ArenaLifetimeToken token, Args&&... args)
    {
        static_assert(alignof(T) <= kMaxAlignment,
            "make_arena_shared: alignof(T) exceeds max alignment (128)");
        Arena* arena = detail::require_live_arena(token);
        void* mem = arena->allocate(sizeof(T), alignof(T));
        try
        {
            T* obj = new (mem) T(std::forward<Args>(args)...);
            return std::shared_ptr<T>(obj, ArenaDeleter<T>{std::move(token)});
        }
        catch (...)
        {
            arena->deallocate(reinterpret_cast<std::byte*>(mem));
            throw;
        }
    }

    template<typename T, typename... Args>
        requires (!std::is_array_v<T>)
    std::shared_ptr<T> make_arena_shared(Arena& arena, Args&&... args)
    {
        return make_arena_shared<T>(arena.lifetime_token(), std::forward<Args>(args)...);
    }

    template<typename T, typename... Args>
        requires std::is_bounded_array_v<T>
    void make_arena_shared(Arena& arena, Args&&... args) = delete;

} // namespace spallocator

#endif // ARENA_HELPERS_HPP_
