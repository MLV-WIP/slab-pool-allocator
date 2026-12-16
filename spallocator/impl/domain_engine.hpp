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

#ifndef SPALLOCATOR_IMPL_DOMAIN_ENGINE_HPP_
#define SPALLOCATOR_IMPL_DOMAIN_ENGINE_HPP_

#include <functional>
#include <memory>
#include <string_view>
#include <utility>

#include "slab_mutex.hpp"

// Slice 1: DomainEngine reuses Pool's slab registries + routing. A later slice
// extracts those into this type and turns Pool into a thin façade (Option A).
#include "../pool.hpp"

namespace spallocator
{
namespace impl
{

    // Shared Domain substrate for Pool and Arena (prose: Domain).
    // Slice 1 wraps Pool so Arena can land without a full extract.
    class DomainEngine
    {
    public:
        DomainEngine()
            : DomainEngine(std::in_place_type<DefaultSlabLock>)
        {
        }

        template<mlvlib::BasicLockable Lock>
        explicit DomainEngine(std::in_place_type_t<Lock> /*tag*/)
            : pool_(std::make_unique<Pool>(std::in_place_type<Lock>))
            , reinitialize_([this]() {
                  pool_ = std::make_unique<Pool>(std::in_place_type<Lock>);
              })
        {
        }

        DomainEngine(const DomainEngine&) = delete;
        DomainEngine& operator=(const DomainEngine&) = delete;
        DomainEngine(DomainEngine&&) = delete;
        DomainEngine& operator=(DomainEngine&&) = delete;

        ~DomainEngine() = default;

        // Drop and rebuild slab storage (Arena::reset). Retains lock policy.
        void reinitialize()
        {
            reinitialize_();
        }

        std::byte* allocate(std::size_t size,
                            std::size_t alignment = kDefaultAlignment)
        {
            return pool_->allocate(size, alignment);
        }

        void deallocate(std::byte* item)
        {
            pool_->deallocate(item);
        }

        bool try_deallocate(std::byte* item) noexcept
        {
            return pool_->try_deallocate(item);
        }

        std::size_t trim(std::size_t keep_min = 1)
        {
            return pool_->trim(keep_min);
        }

        PoolStats stats()
        {
            return pool_->stats();
        }

        [[nodiscard]] std::uint64_t live_allocation_count() const noexcept
        {
            return pool_->live_allocation_count();
        }

        [[nodiscard]] bool isThreadSafe() const noexcept
        {
            return pool_->isThreadSafe();
        }

        [[nodiscard]] std::string_view lockPolicyName() const noexcept
        {
            return pool_->lockPolicyName();
        }

    private:
        std::unique_ptr<Pool> pool_;
        std::function<void()> reinitialize_;
    };

} // namespace impl
} // namespace spallocator

#endif // SPALLOCATOR_IMPL_DOMAIN_ENGINE_HPP_
