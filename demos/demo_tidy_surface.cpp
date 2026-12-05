/*
 * Feature-surface demo for clang-tidy + coverage.
 *
 * No gtest — keeps clang-tidy from parsing the Google Test tree. Exercises the
 * public spa API (and a thin direct Slab/Block path) so instantiated templates
 * under spallocator/ are visible to tidy and to gcov when this binary is run.
 */

#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <memory>
#include <memory_resource>
#include <mutex>
#include <new>
#include <stdexcept>
#include <string_view>
#include <utility>
#include <vector>

#include "mlvlib/null_lock.hpp"
#include "spallocator/impl/block.hpp"
#include "spallocator/impl/helper.hpp"
#include "spallocator/impl/slab.hpp"
#include "spallocator/pool.hpp"
#include "spallocator/pool_pmr.hpp"
#include "spallocator/spallocator.hpp"
#include "spallocator/version.hpp"

using namespace spallocator;

namespace
{
    [[noreturn]] void fail(std::string_view msg)
    {
        println("demo_tidy_surface FAIL: {}", msg);
        std::abort();
    }

    void require(bool cond, std::string_view msg)
    {
        if (!cond)
        {
            fail(msg);
        }
    }

    struct Widget
    {
        int value;
        explicit Widget(int v) : value(v) {}
    };

    void exercise_pool_sizes_and_alignments(Pool& pool)
    {
        std::vector<std::byte*> live;
        live.reserve(64);

        const std::size_t sizes[] = {
            8, 16, 24, 32, 48, 64, 96, 128, 256, 512, 1024, 2048, 4096,
            8192, 16384, 32000 // large → SlabProxy path
        };
        const std::size_t aligns[] = {4, 8, 16, 32, 64, 128};

        for (std::size_t size : sizes)
        {
            std::byte* p = pool.allocate(size);
            require(p != nullptr, "allocate(size) null");
            live.push_back(p);
        }
        for (std::size_t align : aligns)
        {
            std::byte* p = pool.allocate(64, align);
            require(p != nullptr, "allocate(align) null");
            require((reinterpret_cast<std::uintptr_t>(p) % align) == 0,
                    "alignment mismatch");
            live.push_back(p);
        }

        for (std::byte* p : live)
        {
            pool.deallocate(p);
        }
        live.clear();

        // Reuse path after free.
        for (std::size_t size : {16, 64, 256, 1024})
        {
            std::byte* p = pool.allocate(size);
            require(p != nullptr, "allocate reuse null");
            require(pool.try_deallocate(p), "try_deallocate failed");
        }

        require(pool.try_deallocate(nullptr), "try_deallocate(nullptr)");
        std::byte junk[32]{};
        require(!pool.try_deallocate(junk + 8), "try_deallocate(interior) should fail");
    }

    void exercise_smart_pointers(Pool& pool)
    {
        {
            auto u = make_pool_unique<Widget>(pool, 7);
            require(u && u->value == 7, "unique Widget");
            auto moved = std::move(u);
            require(moved && moved->value == 7, "unique move");
        }
        {
            auto arr = make_pool_unique<int[]>(pool, 4);
            require(arr != nullptr, "unique int[]");
            for (int i = 0; i < 4; ++i)
            {
                arr[i] = i;
            }
        }
        {
            auto s = make_pool_shared<Widget>(pool, 11);
            require(s && s.use_count() == 1, "shared Widget");
            auto copy = s;
            require(s.use_count() == 2, "shared use_count");
            require(copy->value == 11, "shared value");
        }
        {
            auto arr = make_pool_shared<int[]>(pool, 3, 42);
            require(arr != nullptr, "shared int[] value-init");
            require(arr[0] == 42 && arr[2] == 42, "shared array init");
        }

        PoolHandle handle = pool.handle();
        {
            auto u = make_pool_unique<Widget>(handle, 99);
            require(u && u->value == 99, "unique from handle");
            auto s = make_pool_shared<Widget>(handle, 100);
            require(s && s->value == 100, "shared from handle");
        }
    }

    void exercise_allocator_and_pmr(Pool& pool)
    {
        {
            PoolAllocator<int> alloc(pool);
            std::vector<int, PoolAllocator<int>> v(alloc);
            for (int i = 0; i < 32; ++i)
            {
                v.push_back(i);
            }
            require(v.size() == 32 && v.front() == 0 && v.back() == 31,
                    "PoolAllocator vector");
            v.clear();
        }
        {
            PoolMemoryResource resource(pool);
            std::pmr::vector<int> v{&resource};
            for (int i = 0; i < 16; ++i)
            {
                v.push_back(i * 2);
            }
            require(v.size() == 16, "pmr vector");
            PoolMemoryResource same(pool);
            require(resource.is_equal(same), "pmr is_equal same pool");
            v.clear();
        }
    }

    void exercise_handle_create_and_trim()
    {
        PoolHandle handle = PoolHandle::create();
        require(static_cast<bool>(handle), "PoolHandle::create");
        Pool* pool_ptr = handle.get();
        require(pool_ptr != nullptr, "PoolHandle::get");
        Pool& pool = *pool_ptr;
        std::byte* p = pool.allocate(128);
        require(p != nullptr, "handle pool allocate");

        // Observe HWM while live (counters-off builds only bump hwm in stats()).
        PoolStats mid = pool.stats();
        require(mid.live_allocations >= 1, "stats live while held");
        pool.deallocate(p);

        // Fill + free one size class so trim has empty slabs to reclaim.
        std::vector<std::byte*> batch;
        for (int i = 0; i < 64; ++i)
        {
            batch.push_back(pool.allocate(64));
        }
        for (std::byte* q : batch)
        {
            pool.deallocate(q);
        }
        (void)pool.trim(1);

        PoolStats st = pool.stats();
        require(st.live_hwm >= 1, "stats live_hwm");
        require(pool.live_allocation_count() == 0, "live count after free");
        (void)pool.getAllocatedMemory();
        require(pool.isThreadSafe(), "default pool thread-safe");
        require(!pool.lockPolicyName().empty(), "lockPolicyName");
        require(SPALLOCATOR_VERSION_STRING[0] != '\0', "version string");
    }

    void exercise_alt_lock_policies()
    {
        {
            Pool mutex_pool(std::in_place_type<std::mutex>);
            require(mutex_pool.lockPolicyName() == "std::mutex", "mutex policy name");
            std::byte* p = mutex_pool.allocate(32);
            require(p != nullptr, "mutex pool alloc");
            mutex_pool.deallocate(p);
        }
        {
            Pool null_pool(std::in_place_type<mlvlib::NullLock>);
            require(!null_pool.isThreadSafe(), "NullLock not thread-safe");
            require(null_pool.lockPolicyName() == "null", "null policy name");
            std::byte* p = null_pool.allocate(32);
            require(p != nullptr, "null pool alloc");
            null_pool.deallocate(p);
        }
    }

    void exercise_direct_slab_and_block()
    {
        // Instantiates impl templates tidy should see (without gtest).
        constexpr std::size_t kAlign = 64;
        constexpr std::size_t kElem = 64;
        constexpr std::uint16_t kSlots = 8;
        constexpr std::size_t kBytes = kElem * kSlots;

        std::byte* buf = Block<kAlign>::allocateRawBuffer(kBytes);
        require(buf != nullptr, "Block buffer");
        Block<kAlign> blk(buf, /*generation=*/1, kElem, kSlots);
        require(blk.isLive() && blk.isEmpty() && blk.hasFree(), "Block state");
        const std::size_t slot = blk.allocateSlot(0);
        require(slot < kSlots && blk.testSlot(slot), "allocateSlot");
        blk.deallocateSlot(slot);
        require(blk.isEmpty(), "Block empty after free");

        Block<kAlign> moved(std::move(blk));
        require(!blk.isLive() && moved.isLive(), "Block move");
        std::byte* detached = moved.detachBuffer();
        require(detached == buf, "detachBuffer");
        Block<kAlign>::freeRawBuffer(detached);

        Slab<kAlign> slab(kElem, /*preallocate_first_block=*/true, /*shard_count=*/1);
        AllocateItemResult item = slab.allocateItem(kElem);
        require(item.ptr != nullptr, "Slab::allocateItem");
        slab.deallocateItem(item.ptr);
    }

    void exercise_throwing_edges(Pool& pool)
    {
        try
        {
            (void)pool.allocate(16, 256); // oversize align
            fail("expected invalid_argument for oversize align");
        }
        catch (const std::invalid_argument&)
        {
        }

        try
        {
            (void)pool.allocate(16, 12); // not power-of-two
            fail("expected invalid_argument for bad align");
        }
        catch (const std::invalid_argument&)
        {
        }
    }
} // namespace

int main()
{
    println("demo_tidy_surface: spa feature surface (no gtest)");

    Pool pool;
    exercise_pool_sizes_and_alignments(pool);
    exercise_smart_pointers(pool);
    exercise_allocator_and_pmr(pool);
    exercise_handle_create_and_trim();
    exercise_alt_lock_policies();
    exercise_direct_slab_and_block();
    exercise_throwing_edges(pool);

    println("demo_tidy_surface: ok");
    return 0;
}
