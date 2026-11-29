#include "core/Handle.h"
#include "core/Memory.h"
#include "core/SlotPool.h"

#include <cstdint>
#include <memory_resource>
#include <stdexcept>
#include <string>
#include <unordered_set>
#include <vector>

#include <catch2/catch_test_macros.hpp>

namespace {

struct TestBufferTag {
    static constexpr std::uint8_t kTagId = 1u;
};

struct TestImageTag {
    static constexpr std::uint8_t kTagId = 2u;
};

using TestBufferHandle = ar::core::Handle<TestBufferTag>;
using TestImageHandle = ar::core::Handle<TestImageTag>;

TEST_CASE(
    "T62 Handle 8-byte bitlayout, SlotPool ABA, and DenseSlotMap swap-and-pop",
    "[core-handle-and-memory]") {
    using namespace ar::core;

    static_assert(sizeof(TestBufferHandle) == 8u);
    static_assert(std::is_trivially_copyable_v<TestBufferHandle>);

    const TestBufferHandle invalid{};
    REQUIRE_FALSE(invalid.valid());
    REQUIRE_FALSE(static_cast<bool>(invalid));
    REQUIRE(invalid.raw == 0u);

    const TestBufferHandle h = TestBufferHandle::make(42u, 7u);
    REQUIRE(h.valid());
    REQUIRE(h.tag() == TestBufferTag::kTagId);
    REQUIRE(h.index() == 42u);
    REQUIRE(h.generation() == 7u);
    REQUIRE_FALSE(TestBufferHandle::make(0u, 1u).valid());
    REQUIRE_FALSE(TestBufferHandle::make(1u, 0u).valid());
    REQUIRE_FALSE(TestBufferHandle{1u}.valid()); // zero index is never valid even if raw != 0

    // Hashability
    std::unordered_set<TestBufferHandle> set;
    set.insert(h);
    REQUIRE(set.contains(h));

    // SlotPool create / lookup / destroy / ABA protection / cross-pool salt
    SlotPool<std::string, TestBufferTag> poolA;
    SlotPool<std::string, TestBufferTag> poolB;
    const auto a1 = poolA.create("first");
    const auto a2 = poolA.create("second");
    REQUIRE(a1.valid());
    REQUIRE(a2.valid());
    REQUIRE(poolA.size() == 2u);
    REQUIRE(*poolA.tryGet(a1) == "first");
    REQUIRE(*poolA.tryGet(a2) == "second");

    // Cross-pool handle should fail generation salt check
    const auto b1 = poolB.create("other_pool");
    REQUIRE(poolA.tryGet(b1) == nullptr);
    REQUIRE(poolB.tryGet(a1) == nullptr);

    // Destroy & reuse slot: old handle must stay rejected (ABA protection)
    REQUIRE(poolA.destroy(a1));
    REQUIRE_FALSE(poolA.destroy(a1)); // double destroy returns false safely
    REQUIRE(poolA.tryGet(a1) == nullptr);
    REQUIRE(poolA.size() == 1u);

    const auto a3 = poolA.create("reused");
    REQUIRE(a3.valid());
    REQUIRE(a3.index() == a1.index());
    REQUIRE(a3.generation() != a1.generation());
    REQUIRE(poolA.tryGet(a1) == nullptr);
    REQUIRE(*poolA.tryGet(a3) == "reused");

    // DenseSlotMap contiguous iteration & swap-and-pop stability
    DenseSlotMap<int, TestImageTag> dense;
    const auto d0 = dense.create(100);
    const auto d1 = dense.create(200);
    const auto d2 = dense.create(300);
    const auto d3 = dense.create(400);
    REQUIRE(dense.size() == 4u);
    REQUIRE(dense.values().size() == 4u);

    // Remove middle element (d1): d3 swaps into d1's dense slot, handle d3 must still map to 400
    REQUIRE(dense.destroy(d1));
    REQUIRE(dense.tryGet(d1) == nullptr);
    REQUIRE(dense.size() == 3u);
    REQUIRE(*dense.tryGet(d0) == 100);
    REQUIRE(*dense.tryGet(d2) == 300);
    REQUIRE(*dense.tryGet(d3) == 400);
    REQUIRE(dense.indexOf(d3).has_value());
    REQUIRE(dense.values()[*dense.indexOf(d3)] == 400);

    // Remove last element
    REQUIRE(dense.destroy(d2));
    REQUIRE(dense.size() == 2u);
    REQUIRE(*dense.tryGet(d0) == 100);
    REQUIRE(*dense.tryGet(d3) == 400);

    // C-21: clear() must advance pool salt so stale handles cannot match post-clear objects (ABA).
    poolA.clear();
    REQUIRE(poolA.empty());
    REQUIRE(poolA.tryGet(a2) == nullptr);
    REQUIRE(poolA.tryGet(a3) == nullptr);
    const auto postClearA = poolA.create("fresh_after_clear");
    REQUIRE(postClearA.valid());
    REQUIRE(postClearA.index() == 1u);
    REQUIRE(postClearA != a1);
    REQUIRE(postClearA != a3);
    REQUIRE(poolA.tryGet(a1) == nullptr);
    REQUIRE(poolA.tryGet(a3) == nullptr);
    REQUIRE_FALSE(poolA.destroy(a1));
    REQUIRE_FALSE(poolA.destroy(a3));
    REQUIRE(*poolA.tryGet(postClearA) == "fresh_after_clear");

    dense.clear();
    REQUIRE(dense.empty());
    REQUIRE(dense.tryGet(d0) == nullptr);
    REQUIRE(dense.tryGet(d3) == nullptr);
    const auto postClearD = dense.create(999);
    REQUIRE(postClearD.valid());
    REQUIRE(postClearD.index() == 1u);
    REQUIRE(postClearD != d0);
    REQUIRE(dense.tryGet(d0) == nullptr);
    REQUIRE_FALSE(dense.destroy(d0));
    REQUIRE(*dense.tryGet(postClearD) == 999);

    // Beyond 4095 clears (12-bit pool salt period): per-slot generation history must prevent any
    // wrap-around ABA collision on both SlotPool and DenseSlotMap.
    for (int iter = 0; iter < 5000; ++iter) {
        poolA.clear();
        const auto clearedHandle = poolA.create("loop_slot");
        REQUIRE(clearedHandle.valid());
        REQUIRE(clearedHandle != a1);
        REQUIRE(clearedHandle != a3);
        REQUIRE(clearedHandle != postClearA);
        REQUIRE(poolA.tryGet(a1) == nullptr);
        REQUIRE_FALSE(poolA.destroy(a1));

        dense.clear();
        const auto dh = dense.create(iter);
        REQUIRE(dh.valid());
        REQUIRE(dh != d0);
        REQUIRE(dh != postClearD);
        REQUIRE(dense.tryGet(d0) == nullptr);
        REQUIRE_FALSE(dense.destroy(d0));
    }
}

TEST_CASE(
    "T62 FrameLinearArena, PMR adapter, FixedBlockPool, and MemoryTag",
    "[core-handle-and-memory]") {
    using namespace ar::core;

    static_assert(kCacheLineSize == 64u);

    const auto arenaBefore = MemoryTracker::snapshot(MemoryTag::CoreArena);

    {
        FrameLinearArena arena(1024u);
        REQUIRE(arena.epoch() == 0u);

        // Alignment verification (including 64B cache-line alignment)
        void* p1 = arena.allocate(7u, 1u);
        void* p2 = arena.allocate(16u, 64u);
        REQUIRE(p1 != nullptr);
        REQUIRE(p2 != nullptr);
        REQUIRE((reinterpret_cast<std::uintptr_t>(p2) % 64u) == 0u);

        // Oversized allocation exceeding single page size
        auto bigSpan = arena.allocateSpan<std::uint64_t>(512u); // 4096 bytes > 1024 page
        REQUIRE(bigSpan.size() == 512u);
        bigSpan[0] = 0x123456789ABCDEF0ull;
        bigSpan[511] = 0xFEDCBA9876543210ull;
        REQUIRE(bigSpan[0] == 0x123456789ABCDEF0ull);

        // PMR std::pmr::vector backed by FrameLinearArena (scoped strictly within the frame!)
        {
            ArenaMemoryResource pmrRes(arena);
            std::pmr::vector<int> vec(&pmrRes);
            vec.reserve(128u);
            for (int i = 0; i < 128; ++i) {
                vec.push_back(i * 3);
            }
            REQUIRE(vec[100] == 300);
        }

        const std::size_t capBeforeReset = arena.capacityBytes();
        REQUIRE(capBeforeReset >= 1024u);

        // Reset advances epoch, drops oversized pages, keeps resident page
        arena.reset();
        REQUIRE(arena.epoch() == 1u);
        REQUIRE(arena.usedBytes() == 0u);

        int* v = arena.make<int>(999);
        REQUIRE(*v == 999);
    }

    const auto arenaAfter = MemoryTracker::snapshot(MemoryTag::CoreArena);
    REQUIRE(arenaAfter.currentBytes == arenaBefore.currentBytes);

    // FixedBlockPool reuse & leak-free teardown
    const auto poolBefore = MemoryTracker::snapshot(MemoryTag::JobPool);
    {
        FixedBlockPool<std::uint64_t, 8u> pool(MemoryTag::JobPool);
        std::vector<std::uint64_t*> ptrs;
        for (std::uint64_t i = 0; i < 20u; ++i) {
            ptrs.push_back(pool.allocate(i + 1000u));
        }
        REQUIRE(pool.liveCount() == 20u);
        REQUIRE(pool.capacity() >= 24u);

        std::uint64_t* recycledAddr = ptrs[5];
        pool.deallocate(recycledAddr);
        ptrs[5] = nullptr;
        REQUIRE(pool.liveCount() == 19u);

        std::uint64_t* reused = pool.allocate(7777u);
        REQUIRE(reused == recycledAddr);
        REQUIRE(*reused == 7777u);
        ptrs[5] = reused;

        for (std::uint64_t* p : ptrs) {
            pool.deallocate(p);
        }
        REQUIRE(pool.liveCount() == 0u);
    }

    // Throwing constructor must return slot to FixedBlockPool without leaking slot or liveCount.
    {
        struct ThrowingItem {
            explicit ThrowingItem(bool shouldThrow) {
                if (shouldThrow) {
                    throw std::runtime_error("ctor-failed");
                }
            }
        };
        FixedBlockPool<ThrowingItem, 4u> throwPool(MemoryTag::JobPool);
        bool threw = false;
        try {
            (void)throwPool.allocate(true);
        } catch (const std::runtime_error&) {
            threw = true;
        }
        REQUIRE(threw);
        REQUIRE(throwPool.liveCount() == 0u);
        ThrowingItem* ok = throwPool.allocate(false);
        REQUIRE(ok != nullptr);
        REQUIRE(throwPool.liveCount() == 1u);
        throwPool.deallocate(ok);
        REQUIRE(throwPool.liveCount() == 0u);
    }

    const auto poolAfter = MemoryTracker::snapshot(MemoryTag::JobPool);
    REQUIRE(poolAfter.currentBytes == poolBefore.currentBytes);
}

} // namespace
