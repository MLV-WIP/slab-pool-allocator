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

#ifndef SPALLOCATOR_ARENA_PMR_HPP_
#define SPALLOCATOR_ARENA_PMR_HPP_

#include <cstddef>
#include <cstdlib>
#include <memory_resource>
#include <new>
#include <utility>

#include "arena_lifetime.hpp"


namespace spallocator
{
    // std::pmr::memory_resource backed by an Arena domain.
    //
    // Additive header (not pulled by spallocator.hpp) — mirrors pool_pmr.hpp.
    // Prefer ArenaAllocator<T> when the container type can bake the allocator in.
    //
    // Holds ArenaLifetimeToken (block_refs + epoch). allocate throws bad_alloc if
    // !alive (disposed / epoch-stale); deallocate no-ops if dead. Arena is
    // size-class only: oversize maps to bad_alloc.
    //
    // Destroy every container using this resource before dispose / reset /
    // ~Arena. Only deallocate no-ops afterward; a container destructor can
    // still touch reclaimed storage, even for trivially destructible T. The
    // leftover rescue covers only make_arena_unique / make_arena_shared.
    class ArenaMemoryResource : public std::pmr::memory_resource
    {
    public:
        explicit ArenaMemoryResource(ArenaLifetimeToken token) noexcept;
        explicit ArenaMemoryResource(Arena& arena) noexcept;

        [[nodiscard]] ArenaLifetimeToken const& token() const noexcept { return token_; }

    protected:
        void* do_allocate(std::size_t bytes, std::size_t alignment) override;
        void do_deallocate(void* p, std::size_t bytes,
                           std::size_t alignment) noexcept override;
        [[nodiscard]] bool do_is_equal(
            std::pmr::memory_resource const& other) const noexcept override;

    private:
        ArenaLifetimeToken token_;
    };

} // namespace spallocator


#include "arena.hpp"


namespace spallocator
{
    // ---------------------------------------------------------------------------
    // ArenaMemoryResource
    // ---------------------------------------------------------------------------

    inline ArenaMemoryResource::ArenaMemoryResource(ArenaLifetimeToken token) noexcept
        : token_(std::move(token))
    {
    }


    inline ArenaMemoryResource::ArenaMemoryResource(Arena& arena) noexcept
        : token_(arena.lifetime_token())
    {
    }


    inline void* ArenaMemoryResource::do_allocate(std::size_t bytes,
                                                  std::size_t alignment)
    {
        Arena* arena = token_.get();
        if (!arena)
        {
            throw std::bad_alloc();
        }

        std::size_t align = alignment < kMinAlignment ? kMinAlignment : alignment;
        if (align > kMaxAlignment || (align & (align - 1)) != 0)
        {
            throw std::bad_alloc();
        }

        try
        {
            return arena->allocate(bytes, align);
        }
        catch (std::bad_alloc const&)
        {
            throw;
        }
        catch (...)
        {
            // Arena uses invalid_argument / out_of_range (incl. ladder max);
            // memory_resource::allocate must surface bad_alloc.
            throw std::bad_alloc();
        }
    }


    inline void ArenaMemoryResource::do_deallocate(void* p, std::size_t /*bytes*/,
                                                   std::size_t /*alignment*/) noexcept
    {
        if (!p)
        {
            return;
        }

        Arena* arena = token_.get();
        if (!arena)
        {
            return; // dispose / reset — storage already reclaimed
        }
        if (!arena->try_deallocate(static_cast<std::byte*>(p)))
        {
            std::abort();
        }
    }


    inline bool ArenaMemoryResource::do_is_equal(
        std::pmr::memory_resource const& other) const noexcept
    {
        auto const* o = dynamic_cast<ArenaMemoryResource const*>(&other);
        if (!o)
        {
            return false;
        }
        // Same control block and epoch ⇒ same Arena phase (reset bumps epoch).
        return token_.control() == o->token_.control() &&
               token_.epoch() == o->token_.epoch();
    }

} // namespace spallocator

#endif // SPALLOCATOR_ARENA_PMR_HPP_
