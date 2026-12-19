/*
 * Feature-surface demo for clang-tidy + coverage.
 *
 * No gtest — keeps clang-tidy from parsing the Google Test tree. Exercises the
 * public spallocator API (and a thin direct Slab/Block path) so instantiated templates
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
#include "spallocator/arena.hpp"
#include "spallocator/arena_pmr.hpp"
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

    // Expose protected do_* so demos can hit override null/edge paths without
    // going through std::pmr::memory_resource::deallocate preconditions.
    struct PoolMemoryResourceProbe final : PoolMemoryResource
    {
        using PoolMemoryResource::PoolMemoryResource;
        using PoolMemoryResource::do_deallocate;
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
            require(arr[0] == 0 && arr[3] == 3, "unique int[] write");
        }
        {
            auto s = make_pool_shared<Widget>(pool, 11);
            require(s && s.use_count() == 1, "shared Widget");
            // Intentional copy: exercise shared_ptr refcount via pool deleters.
            auto copy = s; // NOLINT(performance-unnecessary-copy-initialization)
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
            // Non-PoolMemoryResource peer → do_is_equal false path.
            require(!resource.is_equal(*std::pmr::new_delete_resource()),
                    "pmr is_equal other resource");
            // alignment 1 is legal for PMR; Pool floors to kMinAlignment.
            void* tiny = resource.allocate(8, 1);
            require(tiny != nullptr, "pmr align 1");
            resource.deallocate(tiny, 8, 1);
            // Cover do_deallocate(nullptr) no-op via override (not pmr::deallocate).
            PoolMemoryResourceProbe probe(pool);
            probe.do_deallocate(nullptr, 0, kMinAlignment);
            v.clear();
        }
        {
            // Handle / token ctors + live PMR allocate/deallocate.
            PoolHandle handle = pool.handle();
            PoolMemoryResource from_handle(handle);
            void* p = from_handle.allocate(32, 8);
            require(p != nullptr, "pmr from handle");
            from_handle.deallocate(p, 32, 8);

            bool saw_bad_align = false;
            try
            {
                (void)from_handle.allocate(16, 256);
            }
            catch (const std::bad_alloc&)
            {
                saw_bad_align = true;
            }
            require(saw_bad_align, "pmr oversize align → bad_alloc");

            bool saw_oversize = false;
            try
            {
                (void)from_handle.allocate(kMaxAllocationBytes + 1, 16);
            }
            catch (const std::bad_alloc&)
            {
                // Pool throws out_of_range; PMR maps it to bad_alloc (catch ...).
                saw_oversize = true;
            }
            require(saw_oversize, "pmr oversize bytes → bad_alloc");
        }
        {
            // Pool must outlive the resource. After ~Pool, a token-built
            // resource has no Pool: allocate throws. Do not deallocate
            // leftover storage (that is misuse; dispose no-op is Arena).
            PoolLifetimeToken token;
            {
                Pool local;
                token = local.lifetime_token();
                PoolMemoryResource live(local);
                void* p = live.allocate(32, 8);
                require(p != nullptr, "pmr live alloc before death");
                live.deallocate(p, 32, 8);
            }
            PoolMemoryResource dead(token);
            require(dead.pool() == nullptr, "pmr token after ~Pool has no Pool");
            bool saw_dead_alloc = false;
            try
            {
                (void)dead.allocate(16, 8);
            }
            catch (const std::bad_alloc&)
            {
                saw_dead_alloc = true;
            }
            require(saw_dead_alloc, "pmr dead allocate → bad_alloc");
        }
    }

    void exercise_arena_dispose_pmr()
    {
        void* leftover = nullptr;
        ArenaMemoryResource resource{[&] {
            Arena arena;
            ArenaMemoryResource live(arena);
            leftover = live.allocate(32, 8);
            require(leftover != nullptr, "arena pmr live alloc before dispose");
            return ArenaMemoryResource(arena.lifetime_token());
        }()};
        bool saw_dead_alloc = false;
        try
        {
            (void)resource.allocate(16, 8);
        }
        catch (const std::bad_alloc&)
        {
            saw_dead_alloc = true;
        }
        require(saw_dead_alloc, "arena pmr dead allocate → bad_alloc");
        // deallocate no-ops when the Arena is already disposed.
        resource.deallocate(leftover, 32, 8);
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
        batch.reserve(64);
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
        // Match selected DefaultSlabLock (NullLock when LOCK_POLICY=null).
        require(pool.isThreadSafe() ==
                    mlvlib::lock_traits<DefaultSlabLock>::is_thread_safe,
                "default pool thread-safety matches lock trait");
        require(pool.lockPolicyName() ==
                    mlvlib::lock_traits<DefaultSlabLock>::name,
                "default pool lockPolicyName matches lock trait");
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
        // Intentional moved-from checks (Block leaves source inert).
        // NOLINTNEXTLINE(bugprone-use-after-move,clang-analyzer-cplusplus.Move)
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
        bool saw_oversize = false;
        try
        {
            (void)pool.allocate(16, 256); // oversize align
        }
        catch (const std::invalid_argument& ex)
        {
            saw_oversize = true;
            // find()!=npos keeps C++20 Validation cells; string_view::contains is C++23+.
            require(std::string_view(ex.what()).find("alignment") != // NOLINT(readability-container-contains)
                        std::string_view::npos,
                    "oversize align message");
        }
        require(saw_oversize, "expected invalid_argument for oversize align");

        bool saw_bad = false;
        try
        {
            (void)pool.allocate(16, 12); // not power-of-two
        }
        catch (const std::invalid_argument& ex)
        {
            saw_bad = true;
            require(std::string_view(ex.what()).find("alignment") != // NOLINT(readability-container-contains)
                        std::string_view::npos,
                    "bad align message");
        }
        require(saw_bad, "expected invalid_argument for bad align");
    }
} // namespace

int main()
{
    println("demo_tidy_surface: spallocator feature surface (no gtest)");

    Pool pool;
    exercise_pool_sizes_and_alignments(pool);
    exercise_smart_pointers(pool);
    exercise_allocator_and_pmr(pool);
    exercise_arena_dispose_pmr();
    exercise_handle_create_and_trim();
    exercise_alt_lock_policies();
    exercise_direct_slab_and_block();
    exercise_throwing_edges(pool);

    println("demo_tidy_surface: ok");
    return 0;
}
