//
// Created on 2026/12/25.
//

#include <core/async/ThreadPool.h>
#include <core/memory/ConcurrentObjectPool.h>
#include <core/memory/Memory.h>
#include <core/memory/ScratchArena.h>
#include <core/name/Name.h>

#include <gtest/gtest.h>

#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <future>
#include <memory>
#include <span>
#include <sstream>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <vector>

namespace {

    // Ensures global stomp guard state is always restored on test exit.
    struct ScopedStompGuard {
        explicit ScopedStompGuard(bool enable) noexcept
        {
            sky::MemoryManager::SetStompGuardEnabled(enable);
        }

        ~ScopedStompGuard() noexcept
        {
            sky::MemoryManager::SetStompGuardEnabled(false);
        }

        ScopedStompGuard(const ScopedStompGuard &)            = delete;
        ScopedStompGuard &operator=(const ScopedStompGuard &) = delete;
    };

    struct alignas(64) AlignedPoolItem {
        uint64_t id    = 0;
        uint64_t stamp = 0;
        uint64_t pad[6]{};
    };

    struct TinyPoolItem {
        uint8_t value = 0;
    };

    struct alignas(64) ChunkyPoolItem {
        uint64_t tag = 0;
        uint8_t  payload[504]{};
    };

    struct alignas(64) SlabReuseItem {
        uint64_t id    = 0;
        uint64_t check = 0;
        uint8_t  payload[1008]{};
    };

    struct TrackedPoolItem {
        std::atomic<uint32_t> *liveCounter = nullptr;
        uint64_t               value       = 0;

        TrackedPoolItem(std::atomic<uint32_t> *counter, uint64_t val) noexcept
            : liveCounter(counter)
            , value(val)
        {
            if (liveCounter != nullptr) {
                liveCounter->fetch_add(1u, std::memory_order_relaxed);
            }
        }

        ~TrackedPoolItem() noexcept
        {
            if (liveCounter != nullptr) {
                liveCounter->fetch_sub(1u, std::memory_order_relaxed);
            }
        }
    };

    // Tracks TaskFunc capture lifetime to detect leaked TaskNode or DispatchState instances.
    struct CaptureLifetimeTracker {
        std::atomic<int32_t> *liveCount = nullptr;

        explicit CaptureLifetimeTracker(std::atomic<int32_t> *counter) noexcept
            : liveCount(counter)
        {
            if (liveCount != nullptr) {
                liveCount->fetch_add(1, std::memory_order_relaxed);
            }
        }

        CaptureLifetimeTracker(CaptureLifetimeTracker &&other) noexcept
            : liveCount(other.liveCount)
        {
            other.liveCount = nullptr;
        }

        CaptureLifetimeTracker &operator=(CaptureLifetimeTracker &&other) noexcept
        {
            if (this != &other) {
                Release();
                liveCount       = other.liveCount;
                other.liveCount = nullptr;
            }
            return *this;
        }

        CaptureLifetimeTracker(const CaptureLifetimeTracker &)            = delete;
        CaptureLifetimeTracker &operator=(const CaptureLifetimeTracker &) = delete;

        ~CaptureLifetimeTracker() noexcept
        {
            Release();
        }

        void Release() noexcept
        {
            if (liveCount != nullptr) {
                liveCount->fetch_sub(1, std::memory_order_relaxed);
                liveCount = nullptr;
            }
        }
    };

    struct ProbeThreadContext final : public sky::ThreadContext {
        explicit ProbeThreadContext(std::atomic<uint32_t> *attachCounter, std::atomic<uint32_t> *detachCounter) noexcept
            : attachCount(attachCounter)
            , detachCount(detachCounter)
        {
        }

        void OnAttach(uint32_t idx) override
        {
            workerIndex = idx;
            attachCount->fetch_add(1u, std::memory_order_relaxed);
        }

        void OnDetach() override
        {
            detachCount->fetch_add(1u, std::memory_order_relaxed);
        }

        uint32_t               workerIndex = 0;
        std::atomic<uint32_t> *attachCount = nullptr;
        std::atomic<uint32_t> *detachCount = nullptr;
    };

    struct DiamondState {
        std::atomic<uint32_t> rootDone{0};
        std::atomic<uint32_t> midDone{0};
        std::atomic<uint32_t> orderErrors{0};
        std::atomic<uint32_t> *completedDiamonds = nullptr;
    };

    struct ChainState {
        std::atomic<uint32_t> step{0};
        std::atomic<uint32_t> orderErrors{0};
        std::atomic<uint32_t> *completedChains = nullptr;
    };

    void FillPattern(void *ptr, size_t bytes, uint8_t seed) noexcept
    {
        auto *dst = static_cast<uint8_t *>(ptr);
        for (size_t i = 0; i < bytes; ++i) {
            dst[i] = static_cast<uint8_t>((seed + i * 31u) & 0xFFu);
        }
    }

    bool VerifyPattern(const void *ptr, size_t bytes, uint8_t seed) noexcept
    {
        const auto *src = static_cast<const uint8_t *>(ptr);
        for (size_t i = 0; i < bytes; ++i) {
            if (src[i] != static_cast<uint8_t>((seed + i * 31u) & 0xFFu)) {
                return false;
            }
        }
        return true;
    }

    uintptr_t SlabBaseOf(const void *ptr) noexcept
    {
        return reinterpret_cast<uintptr_t>(ptr) & ~(static_cast<uintptr_t>(SKY_MEM_CHUNK_64K) - 1u);
    }

} // namespace

// ============================================================================
// Stomp Guard API & Diagnostics
// ============================================================================

TEST(MemoryStage4CoreTest, StompGuardApiNoexceptAndToggle)
{
    static_assert(noexcept(sky::MemoryManager::SetStompGuardEnabled(true)),
                  "SetStompGuardEnabled must be noexcept");
    static_assert(noexcept(sky::MemoryManager::IsStompGuardEnabled()),
                  "IsStompGuardEnabled must be noexcept");

    ScopedStompGuard resetGuard(false);
    EXPECT_FALSE(sky::MemoryManager::IsStompGuardEnabled());

    sky::MemoryManager::SetStompGuardEnabled(true);
#if SKY_USE_CUSTOM_MEMORY
    EXPECT_TRUE(sky::MemoryManager::IsStompGuardEnabled());
    sky::MemoryManager::SetStompGuardEnabled(true);
    EXPECT_TRUE(sky::MemoryManager::IsStompGuardEnabled());
    sky::MemoryManager::SetStompGuardEnabled(false);
    EXPECT_FALSE(sky::MemoryManager::IsStompGuardEnabled());
    sky::MemoryManager::SetStompGuardEnabled(false);
    EXPECT_FALSE(sky::MemoryManager::IsStompGuardEnabled());
#else
    EXPECT_FALSE(sky::MemoryManager::IsStompGuardEnabled());
    sky::MemoryManager::SetStompGuardEnabled(false);
    EXPECT_FALSE(sky::MemoryManager::IsStompGuardEnabled());
#endif
}

TEST(MemoryStage4CoreTest, StompGuardAllocReadWriteReallocAndRightAlignment)
{
    ScopedStompGuard guard(true);

    const auto sysInfo  = sky::VirtualMemory::QuerySystemInfo();
    const auto pageSize = static_cast<size_t>(sysInfo.pageSize);
    ASSERT_GT(pageSize, 0u);

    constexpr std::array<size_t, 10> kSizes = {0u, 1u, 7u, 16u, 64u, 255u, 2048u, 4096u, 16384u, 65536u};
    constexpr std::array<size_t, 7>  kAligns = {1u, 8u, 16u, 32u, 64u, 256u, 4096u};

    for (size_t sIdx = 0; sIdx < kSizes.size(); ++sIdx) {
        const size_t size = kSizes[sIdx];
        for (size_t aIdx = 0; aIdx < kAligns.size(); ++aIdx) {
            const size_t align = kAligns[aIdx];
            void        *ptr   = sky::MemoryManager::Alloc(size, align, sky::MemoryTag::Core);
            ASSERT_NE(ptr, nullptr) << "size=" << size << " align=" << align;
            EXPECT_EQ(reinterpret_cast<uintptr_t>(ptr) % align, 0u) << "size=" << size << " align=" << align;

            const auto seed = static_cast<uint8_t>((sIdx * 17u + aIdx * 7u + 1u) & 0xFFu);
            if (size > 0u) {
                EXPECT_GE(sky::MemoryManager::UsableSize(ptr), size);
                FillPattern(ptr, size, seed);
                EXPECT_TRUE(VerifyPattern(ptr, size, seed));

#if SKY_USE_CUSTOM_MEMORY
                // When size is an exact multiple of max(align, max_align_t), right-alignment lands on the guard page edge.
                const size_t effectiveAlign = align > alignof(std::max_align_t) ? align : alignof(std::max_align_t);
                if ((size % effectiveAlign) == 0u && (pageSize % effectiveAlign) == 0u) {
                    const uintptr_t endAddr = reinterpret_cast<uintptr_t>(ptr) + size;
                    EXPECT_EQ(endAddr % pageSize, 0u) << "size=" << size << " align=" << align;
                }
#endif
            }
            sky::MemoryManager::Free(ptr);
        }
    }

    // Invalid non-power-of-two alignments must fail cleanly and return nullptr.
    EXPECT_EQ(sky::MemoryManager::Alloc(64u, 3u, sky::MemoryTag::Core), nullptr);
    EXPECT_EQ(sky::MemoryManager::Alloc(64u, 24u, sky::MemoryTag::Core), nullptr);
    sky::MemoryManager::Free(nullptr);

    // Realloc lifecycle under stomp guard: nullptr alloc -> grow -> shrink -> zero free.
    void *buf = sky::MemoryManager::Realloc(nullptr, 128u, 32u, sky::MemoryTag::Core);
    ASSERT_NE(buf, nullptr);
    EXPECT_EQ(reinterpret_cast<uintptr_t>(buf) % 32u, 0u);
    FillPattern(buf, 128u, 0x33u);

    buf = sky::MemoryManager::Realloc(buf, 5120u, 64u, sky::MemoryTag::Core);
    ASSERT_NE(buf, nullptr);
    EXPECT_EQ(reinterpret_cast<uintptr_t>(buf) % 64u, 0u);
    EXPECT_TRUE(VerifyPattern(buf, 128u, 0x33u));
    FillPattern(buf, 5120u, 0x55u);

    buf = sky::MemoryManager::Realloc(buf, 48u, 16u, sky::MemoryTag::Core);
    ASSERT_NE(buf, nullptr);
    EXPECT_EQ(reinterpret_cast<uintptr_t>(buf) % 16u, 0u);
    EXPECT_TRUE(VerifyPattern(buf, 48u, 0x55u));

    void *freed = sky::MemoryManager::Realloc(buf, 0u, 16u, sky::MemoryTag::Core);
    EXPECT_EQ(freed, nullptr);
}

TEST(MemoryStage4CoreTest, StompGuardMixedLifecycleAcrossToggle)
{
    ScopedStompGuard resetGuard(false);

    void *beforeSmall  = sky::MemoryManager::Alloc(128u, 16u, sky::MemoryTag::Core);
    void *beforeMedium = sky::MemoryManager::Alloc(8192u, 64u, sky::MemoryTag::Core);
    void *beforeLarge  = sky::MemoryManager::Alloc(65536u, 64u, sky::MemoryTag::Core);
    ASSERT_NE(beforeSmall, nullptr);
    ASSERT_NE(beforeMedium, nullptr);
    ASSERT_NE(beforeLarge, nullptr);
    FillPattern(beforeSmall, 128u, 0x11u);
    FillPattern(beforeMedium, 8192u, 0x22u);
    FillPattern(beforeLarge, 65536u, 0x33u);

    sky::MemoryManager::SetStompGuardEnabled(true);
    void *duringSmall = sky::MemoryManager::Alloc(96u, 32u, sky::MemoryTag::Core);
    void *duringLarge = sky::MemoryManager::Alloc(65536u, 64u, sky::MemoryTag::Core);
    ASSERT_NE(duringSmall, nullptr);
    ASSERT_NE(duringLarge, nullptr);
    FillPattern(duringSmall, 96u, 0x44u);
    FillPattern(duringLarge, 65536u, 0x55u);

    // Freeing pre-toggle allocation while stomp guard is ON must succeed cleanly.
    EXPECT_TRUE(VerifyPattern(beforeSmall, 128u, 0x11u));
    sky::MemoryManager::Free(beforeSmall);

    sky::MemoryManager::SetStompGuardEnabled(false);

    // Freeing stomp-guarded allocations after stomp guard is OFF must succeed cleanly.
    EXPECT_TRUE(VerifyPattern(duringSmall, 96u, 0x44u));
    EXPECT_TRUE(VerifyPattern(duringLarge, 65536u, 0x55u));
    EXPECT_TRUE(VerifyPattern(beforeMedium, 8192u, 0x22u));
    EXPECT_TRUE(VerifyPattern(beforeLarge, 65536u, 0x33u));
    sky::MemoryManager::Free(duringSmall);
    sky::MemoryManager::Free(duringLarge);
    sky::MemoryManager::Free(beforeMedium);
    sky::MemoryManager::Free(beforeLarge);
}

TEST(MemoryStage4CoreTest, StompGuardConcurrentAllocAndCrossThreadFree)
{
    ScopedStompGuard guard(true);

    constexpr uint32_t kThreads    = 4u;
    constexpr uint32_t kIterations = 24u;

    std::promise<void>       startPromise;
    const auto               startGate = startPromise.get_future().share();
    std::atomic<uint32_t>    failures{0};
    std::vector<void *>      handoffPtrs(kThreads * kIterations, nullptr);
    std::vector<size_t>      handoffSizes(kThreads * kIterations, 0u);
    std::vector<uint8_t>     handoffSeeds(kThreads * kIterations, 0u);
    std::vector<std::thread> producers;
    producers.reserve(kThreads);

    for (uint32_t t = 0; t < kThreads; ++t) {
        producers.emplace_back([&, t]() {
            startGate.wait();
            for (uint32_t i = 0; i < kIterations; ++i) {
                const size_t  size  = (i % 4u == 0u) ? 32u : ((i % 4u == 1u) ? 256u : ((i % 4u == 2u) ? 4096u : 8192u));
                const size_t  align = (i % 2u == 0u) ? 16u : 64u;
                const uint8_t seed  = static_cast<uint8_t>((t * 53u + i * 11u + 3u) & 0xFFu);

                void *localPtr = sky::MemoryManager::Alloc(size, align, sky::MemoryTag::Core);
                if (localPtr == nullptr || (reinterpret_cast<uintptr_t>(localPtr) % align) != 0u) {
                    failures.fetch_add(1u, std::memory_order_relaxed);
                } else {
                    FillPattern(localPtr, size, seed);
                    if (!VerifyPattern(localPtr, size, seed)) {
                        failures.fetch_add(1u, std::memory_order_relaxed);
                    }
                    sky::MemoryManager::Free(localPtr);
                }

                void *remotePtr = sky::MemoryManager::Alloc(size, align, sky::MemoryTag::Core);
                if (remotePtr == nullptr || (reinterpret_cast<uintptr_t>(remotePtr) % align) != 0u) {
                    failures.fetch_add(1u, std::memory_order_relaxed);
                } else {
                    FillPattern(remotePtr, size, static_cast<uint8_t>(seed ^ 0xA5u));
                    const size_t idx  = static_cast<size_t>(t) * kIterations + i;
                    handoffPtrs[idx]  = remotePtr;
                    handoffSizes[idx] = size;
                    handoffSeeds[idx] = static_cast<uint8_t>(seed ^ 0xA5u);
                }
            }
        });
    }

    startPromise.set_value();
    for (auto &th : producers) {
        th.join();
    }

    // Free handoff blocks from rotated consumer threads.
    std::vector<std::thread> consumers;
    consumers.reserve(kThreads);
    for (uint32_t t = 0; t < kThreads; ++t) {
        consumers.emplace_back([&, t]() {
            const uint32_t srcThread = (t + 1u) % kThreads;
            for (uint32_t i = 0; i < kIterations; ++i) {
                const size_t idx = static_cast<size_t>(srcThread) * kIterations + i;
                void        *ptr = handoffPtrs[idx];
                if (ptr != nullptr) {
                    if (!VerifyPattern(ptr, handoffSizes[idx], handoffSeeds[idx])) {
                        failures.fetch_add(1u, std::memory_order_relaxed);
                    }
                    sky::MemoryManager::Free(ptr);
                }
            }
        });
    }
    for (auto &th : consumers) {
        th.join();
    }

    EXPECT_EQ(failures.load(), 0u);
}

// ============================================================================
// ConcurrentObjectPool<T> Parity Under Both SKY_USE_CUSTOM_MEMORY=1 and =0
// ============================================================================

TEST(MemoryStage4CoreTest, ConcurrentObjectPoolContiguousSlabAlignmentAndReuseBothModes)
{
    sky::ConcurrentObjectPool<AlignedPoolItem> pool(sky::MemoryTag::Async);
    EXPECT_EQ(pool.GetActiveSlabCount(), 0u);

    // Null frees must be safe no-ops.
    pool.Free(nullptr);
    pool.DeallocateRaw(nullptr);
    EXPECT_EQ(pool.GetActiveSlabCount(), 0u);

    constexpr size_t                    kCount = 16u;
    std::array<AlignedPoolItem *, kCount> items{};
    for (size_t i = 0; i < kCount; ++i) {
        items[i] = pool.Allocate();
        ASSERT_NE(items[i], nullptr);
        EXPECT_EQ(reinterpret_cast<uintptr_t>(items[i]) % alignof(AlignedPoolItem), 0u);
        items[i]->id    = i + 1u;
        items[i]->stamp = 0xCAFE0000ull + i;
    }

    EXPECT_EQ(pool.GetActiveSlabCount(), 1u);

    const uintptr_t expectedSlab = SlabBaseOf(items[0]);
    for (size_t i = 0; i < kCount; ++i) {
        EXPECT_EQ(SlabBaseOf(items[i]), expectedSlab);
        if (i + 1u < kCount) {
            const uintptr_t delta = reinterpret_cast<uintptr_t>(items[i + 1u]) - reinterpret_cast<uintptr_t>(items[i]);
            EXPECT_EQ(delta, sky::ConcurrentObjectPool<AlignedPoolItem>::kSlotStride);
        }
    }

    // Same-thread free must recycle immediately via LIFO localFree without allocating a new slab.
    AlignedPoolItem *recycledTarget = items[5];
    pool.Free(recycledTarget);
    AlignedPoolItem *reused = pool.Allocate();
    EXPECT_EQ(reused, recycledTarget);
    EXPECT_EQ(pool.GetActiveSlabCount(), 1u);
    items[5] = reused;

    for (auto *item : items) {
        pool.Free(item);
    }

    // Sub-pointer-sized objects must still respect intrusive freelist stride and contiguous slabs.
    sky::ConcurrentObjectPool<TinyPoolItem> tinyPool(sky::MemoryTag::Core);
    TinyPoolItem                           *t0 = tinyPool.Allocate();
    TinyPoolItem                           *t1 = tinyPool.Allocate();
    ASSERT_NE(t0, nullptr);
    ASSERT_NE(t1, nullptr);
    EXPECT_EQ(tinyPool.GetActiveSlabCount(), 1u);
    EXPECT_EQ(SlabBaseOf(t0), SlabBaseOf(t1));
    EXPECT_EQ(reinterpret_cast<uintptr_t>(t1) - reinterpret_cast<uintptr_t>(t0),
              sky::ConcurrentObjectPool<TinyPoolItem>::kSlotStride);
    tinyPool.Free(t0);
    tinyPool.Free(t1);

    // Constructor/destructor balance check.
    std::atomic<uint32_t>                      live{0};
    sky::ConcurrentObjectPool<TrackedPoolItem> trackedPool(sky::MemoryTag::Core);
    std::vector<TrackedPoolItem *>             tracked;
    for (uint64_t i = 0; i < 32u; ++i) {
        auto *obj = trackedPool.Allocate(&live, i * 3u);
        ASSERT_NE(obj, nullptr);
        EXPECT_EQ(obj->value, i * 3u);
        tracked.push_back(obj);
    }
    EXPECT_EQ(live.load(), 32u);
    for (auto *obj : tracked) {
        trackedPool.Free(obj);
    }
    EXPECT_EQ(live.load(), 0u);
}

TEST(MemoryStage4CoreTest, ConcurrentObjectPoolEmptySlabReclamationBothModes)
{
    sky::ConcurrentObjectPool<ChunkyPoolItem> pool(sky::MemoryTag::Async);

    constexpr size_t             kCount = 320u; // Exceeds 2 full 64 KiB slabs (512B stride -> ~127 slots/slab).
    std::vector<ChunkyPoolItem *> items;
    items.reserve(kCount);
    for (size_t i = 0; i < kCount; ++i) {
        auto *obj = pool.Allocate();
        ASSERT_NE(obj, nullptr);
        obj->tag = i;
        items.push_back(obj);
    }

    const uint32_t peakSlabs = pool.GetActiveSlabCount();
    EXPECT_GE(peakSlabs, 3u);

    // Free all objects; empty slabs beyond the single retained hot slab must return to ChunkPool.
    for (auto *obj : items) {
        pool.Free(obj);
    }
    EXPECT_LE(pool.GetActiveSlabCount(), 1u);
}

TEST(MemoryStage4CoreTest, ConcurrentObjectPoolCrossThreadMPSCReuseBothModes)
{
    sky::ConcurrentObjectPool<SlabReuseItem> pool(sky::MemoryTag::Async);

    constexpr size_t            kBatch = 56u; // Fits inside a single 64 KiB slab (1024B stride -> ~63 slots/slab).
    std::vector<SlabReuseItem *> batch;
    batch.reserve(kBatch);
    for (size_t i = 0; i < kBatch; ++i) {
        auto *item = pool.Allocate();
        ASSERT_NE(item, nullptr);
        item->id    = i;
        item->check = 0xA1B2C300ull + i;
        batch.push_back(item);
    }
    ASSERT_EQ(pool.GetActiveSlabCount(), 1u);
    const uintptr_t originalSlab = SlabBaseOf(batch[0]);

    // 4 consumer threads concurrently free all items cross-thread via lock-free MPSC remoteFree.
    constexpr size_t         kConsumers = 4u;
    std::atomic<uint32_t>    corruptions{0};
    std::vector<std::thread> consumers;
    consumers.reserve(kConsumers);
    for (size_t c = 0; c < kConsumers; ++c) {
        consumers.emplace_back([&, c]() {
            for (size_t i = c; i < kBatch; i += kConsumers) {
                SlabReuseItem *item = batch[i];
                if (item->id != i || item->check != (0xA1B2C300ull + i)) {
                    corruptions.fetch_add(1u, std::memory_order_relaxed);
                }
                pool.Free(item);
            }
        });
    }
    for (auto &th : consumers) {
        th.join();
    }
    EXPECT_EQ(corruptions.load(), 0u);

    // Owner thread allocates another full batch and must harvest remoteFree without growing slabs.
    std::vector<SlabReuseItem *> secondBatch;
    secondBatch.reserve(kBatch);
    for (size_t i = 0; i < kBatch; ++i) {
        auto *item = pool.Allocate();
        ASSERT_NE(item, nullptr);
        EXPECT_EQ(SlabBaseOf(item), originalSlab);
        secondBatch.push_back(item);
    }
    EXPECT_EQ(pool.GetActiveSlabCount(), 1u);

    for (auto *item : secondBatch) {
        pool.Free(item);
    }
}

TEST(MemoryStage4CoreTest, ConcurrentObjectPoolOrphanAdoptionAndTrimOrphansBothModes)
{
    // Part 1: Exiting thread leaves live items -> slab becomes orphan -> TrimOrphans reclaims once drained.
    {
        sky::ConcurrentObjectPool<AlignedPoolItem> pool(sky::MemoryTag::Async);
        std::vector<AlignedPoolItem *>             orphanedItems;

        std::thread producer([&]() {
            for (uint64_t i = 0; i < 16u; ++i) {
                auto *item = pool.Allocate();
                if (item != nullptr) {
                    item->id    = i + 100u;
                    item->stamp = 0x55AA0000ull + i;
                    orphanedItems.push_back(item);
                }
            }
        });
        producer.join();

        ASSERT_EQ(orphanedItems.size(), 16u);
        EXPECT_EQ(pool.GetActiveSlabCount(), 1u);

        // Live orphan slab must not be reclaimed prematurely.
        EXPECT_EQ(pool.TrimOrphans(), 0u);
        EXPECT_EQ(pool.GetActiveSlabCount(), 1u);

        for (uint64_t i = 0; i < orphanedItems.size(); ++i) {
            EXPECT_EQ(orphanedItems[i]->id, i + 100u);
            EXPECT_EQ(orphanedItems[i]->stamp, 0x55AA0000ull + i);
            pool.Free(orphanedItems[i]);
        }

        const uint32_t reclaimed = pool.TrimOrphans();
        EXPECT_GE(reclaimed, 1u);
        EXPECT_EQ(pool.GetActiveSlabCount(), 0u);
        EXPECT_EQ(pool.TrimOrphans(), 0u);
    }

    // Part 2: New thread adopts partially live orphaned slab instead of allocating a fresh slab.
    {
        sky::ConcurrentObjectPool<AlignedPoolItem> pool(sky::MemoryTag::Async);
        AlignedPoolItem                           *keptItem    = nullptr;
        AlignedPoolItem                           *releasedItem = nullptr;

        std::thread producer([&]() {
            keptItem     = pool.Allocate();
            releasedItem = pool.Allocate();
            if (keptItem != nullptr) {
                keptItem->id = 42u;
            }
            if (releasedItem != nullptr) {
                releasedItem->id = 43u;
            }
        });
        producer.join();

        ASSERT_NE(keptItem, nullptr);
        ASSERT_NE(releasedItem, nullptr);
        ASSERT_EQ(pool.GetActiveSlabCount(), 1u);
        const uintptr_t orphanSlabBase = SlabBaseOf(keptItem);

        pool.Free(releasedItem);

        uintptr_t adopterSlabBase = 0u;
        uint32_t  slabsWhileAdopted = 0u;
        std::thread adopter([&]() {
            auto *adopted = pool.Allocate();
            if (adopted != nullptr) {
                adopterSlabBase   = SlabBaseOf(adopted);
                slabsWhileAdopted = pool.GetActiveSlabCount();
                pool.Free(adopted);
            }
        });
        adopter.join();

        EXPECT_EQ(adopterSlabBase, orphanSlabBase);
        EXPECT_EQ(slabsWhileAdopted, 1u);
        EXPECT_EQ(keptItem->id, 42u);

        pool.Free(keptItem);
        EXPECT_GE(pool.TrimOrphans(), 1u);
        EXPECT_EQ(pool.GetActiveSlabCount(), 0u);
    }
}

TEST(MemoryStage4CoreTest, ConcurrentObjectPoolMultiWaveChurnAndThreadExitStressBothModes)
{
    std::atomic<uint32_t>                      liveObjects{0};
    sky::ConcurrentObjectPool<TrackedPoolItem> pool(sky::MemoryTag::Async);

    constexpr uint32_t kWaves   = 2u;
    constexpr uint32_t kThreads = 8u;
    constexpr uint32_t kPerWave = 128u;

    for (uint32_t wave = 0; wave < kWaves; ++wave) {
        std::promise<void>                               startPromise;
        const auto                                       startGate = startPromise.get_future().share();
        std::vector<std::array<TrackedPoolItem *, kPerWave>> handoff(kThreads);
        std::vector<std::thread>                         allocThreads;
        allocThreads.reserve(kThreads);

        for (uint32_t t = 0; t < kThreads; ++t) {
            allocThreads.emplace_back([&, t, wave]() {
                startGate.wait();
                for (uint32_t i = 0; i < kPerWave; ++i) {
                    const uint64_t expectedVal = (static_cast<uint64_t>(wave) << 32u) | (static_cast<uint64_t>(t) << 16u) | i;
                    auto          *obj         = pool.Allocate(&liveObjects, expectedVal);
                    if (obj != nullptr) {
                        // Half freed same-thread immediately, half handed to another thread across thread exit.
                        if ((i & 1u) == 0u) {
                            handoff[t][i] = obj;
                        } else {
                            handoff[t][i] = nullptr;
                            pool.Free(obj);
                        }
                    }
                }
            });
        }

        startPromise.set_value();
        for (auto &th : allocThreads) {
            th.join();
        }

        // All allocator threads exited; free surviving orphaned items concurrently from fresh worker threads.
        std::atomic<uint32_t>    mismatchCount{0};
        std::vector<std::thread> freeThreads;
        freeThreads.reserve(kThreads);
        for (uint32_t t = 0; t < kThreads; ++t) {
            freeThreads.emplace_back([&, t, wave]() {
                const uint32_t src = (t + 3u) % kThreads;
                for (uint32_t i = 0; i < kPerWave; ++i) {
                    TrackedPoolItem *obj = handoff[src][i];
                    if (obj != nullptr) {
                        const uint64_t expectedVal = (static_cast<uint64_t>(wave) << 32u) | (static_cast<uint64_t>(src) << 16u) | i;
                        if (obj->value != expectedVal) {
                            mismatchCount.fetch_add(1u, std::memory_order_relaxed);
                        }
                        pool.Free(obj);
                    }
                }
            });
        }
        for (auto &th : freeThreads) {
            th.join();
        }

        EXPECT_EQ(mismatchCount.load(), 0u);
        EXPECT_EQ(liveObjects.load(), 0u);
        pool.TrimOrphans();
        EXPECT_EQ(pool.GetActiveSlabCount(), 0u);
    }
}

// ============================================================================
// ThreadPool: Lock-Free Pooled TaskNodes, Dispatch, Parallel, Worker Scratch
// ============================================================================

TEST(MemoryStage4CoreTest, ThreadPoolConcurrentSubmitterDAGScalingAndZeroLeaks)
{
    constexpr uint32_t kSubmitters        = 8u;
    constexpr uint32_t kDiamondsPerThread = 48u; // 8 * 48 * 6 = 2304 TaskNodes
    constexpr uint32_t kChainsPerThread   = 16u; // 8 * 16 * 4 = 512 TaskNodes
    constexpr uint32_t kExpectedDiamonds  = kSubmitters * kDiamondsPerThread;
    constexpr uint32_t kExpectedChains    = kSubmitters * kChainsPerThread;

    std::atomic<uint32_t> completedDiamonds{0};
    std::atomic<uint32_t> completedChains{0};
    std::atomic<uint32_t> orderViolations{0};
    std::atomic<int32_t>  liveCaptures{0};

    std::vector<DiamondState> diamondStates(kExpectedDiamonds);
    std::vector<ChainState>   chainStates(kExpectedChains);
    for (auto &st : diamondStates) {
        st.completedDiamonds = &completedDiamonds;
    }
    for (auto &st : chainStates) {
        st.completedChains = &completedChains;
    }

    {
        sky::ThreadPool          pool(4u);
        std::promise<void>       startPromise;
        const auto               startGate = startPromise.get_future().share();
        std::vector<std::thread> submitters;
        submitters.reserve(kSubmitters);

        for (uint32_t s = 0; s < kSubmitters; ++s) {
            submitters.emplace_back([&, s]() {
                startGate.wait();
                std::vector<std::future<void>> sampledFutures;
                sampledFutures.reserve(kDiamondsPerThread / 8u + 1u);

                for (uint32_t d = 0; d < kDiamondsPerThread; ++d) {
                    DiamondState *state = &diamondStates[static_cast<size_t>(s) * kDiamondsPerThread + d];

                    auto root = pool.CreateTask([state, tracker = CaptureLifetimeTracker(&liveCaptures)](sky::ThreadContext &) {
                        state->rootDone.store(1u, std::memory_order_release);
                    });

                    std::array<sky::TaskNodePtr, 4> mids{};
                    for (uint32_t m = 0; m < 4u; ++m) {
                        mids[m] = pool.CreateTask([state, tracker = CaptureLifetimeTracker(&liveCaptures)](sky::ThreadContext &) {
                            if (state->rootDone.load(std::memory_order_acquire) != 1u) {
                                state->orderErrors.fetch_add(1u, std::memory_order_relaxed);
                            }
                            state->midDone.fetch_add(1u, std::memory_order_acq_rel);
                        });
                        mids[m]->DependsOn(root);
                    }

                    auto join = pool.CreateTask([state, tracker = CaptureLifetimeTracker(&liveCaptures)](sky::ThreadContext &) {
                        if (state->midDone.load(std::memory_order_acquire) != 4u) {
                            state->orderErrors.fetch_add(1u, std::memory_order_relaxed);
                        }
                        state->completedDiamonds->fetch_add(1u, std::memory_order_relaxed);
                    });
                    join->DependsOn(std::span<const sky::TaskNodePtr>(mids));

                    if ((d % 8u) == 0u) {
                        sampledFutures.push_back(join->GetFuture());
                    }
                    pool.Submit(root);
                }

                for (uint32_t c = 0; c < kChainsPerThread; ++c) {
                    ChainState *state = &chainStates[static_cast<size_t>(s) * kChainsPerThread + c];

                    auto n0 = pool.CreateTask([state, tracker = CaptureLifetimeTracker(&liveCaptures)](sky::ThreadContext &) {
                        uint32_t expected = 0u;
                        if (!state->step.compare_exchange_strong(expected, 1u, std::memory_order_acq_rel)) {
                            state->orderErrors.fetch_add(1u, std::memory_order_relaxed);
                        }
                    });
                    auto n1 = pool.CreateTask([state, tracker = CaptureLifetimeTracker(&liveCaptures)](sky::ThreadContext &) {
                        uint32_t expected = 1u;
                        if (!state->step.compare_exchange_strong(expected, 2u, std::memory_order_acq_rel)) {
                            state->orderErrors.fetch_add(1u, std::memory_order_relaxed);
                        }
                    });
                    auto n2 = pool.CreateTask([state, tracker = CaptureLifetimeTracker(&liveCaptures)](sky::ThreadContext &) {
                        uint32_t expected = 2u;
                        if (!state->step.compare_exchange_strong(expected, 3u, std::memory_order_acq_rel)) {
                            state->orderErrors.fetch_add(1u, std::memory_order_relaxed);
                        }
                    });
                    auto n3 = pool.CreateTask([state, tracker = CaptureLifetimeTracker(&liveCaptures)](sky::ThreadContext &) {
                        uint32_t expected = 3u;
                        if (!state->step.compare_exchange_strong(expected, 4u, std::memory_order_acq_rel)) {
                            state->orderErrors.fetch_add(1u, std::memory_order_relaxed);
                        }
                        state->completedChains->fetch_add(1u, std::memory_order_relaxed);
                    });

                    n1->DependsOn(n0);
                    n2->DependsOn(n1);
                    n3->DependsOn(n2);
                    pool.Submit(n0);
                }

                for (auto &fut : sampledFutures) {
                    fut.get();
                }
            });
        }

        startPromise.set_value();
        for (auto &th : submitters) {
            th.join();
        }
        pool.WaitIdle();
    }

    for (const auto &st : diamondStates) {
        orderViolations.fetch_add(st.orderErrors.load(std::memory_order_relaxed), std::memory_order_relaxed);
    }
    for (const auto &st : chainStates) {
        orderViolations.fetch_add(st.orderErrors.load(std::memory_order_relaxed), std::memory_order_relaxed);
    }

    EXPECT_EQ(completedDiamonds.load(), kExpectedDiamonds);
    EXPECT_EQ(completedChains.load(), kExpectedChains);
    EXPECT_EQ(orderViolations.load(), 0u);
    EXPECT_EQ(liveCaptures.load(), 0);
}

TEST(MemoryStage4CoreTest, ThreadPoolTaskNodeSlabContiguityAndCrossThreadReuse)
{
    sky::ThreadPool pool(2u);

    constexpr size_t             kBatch = 16u;
    std::vector<sky::TaskNodePtr> firstBatch;
    std::vector<uintptr_t>       firstAddrs;
    firstBatch.reserve(kBatch);
    firstAddrs.reserve(kBatch);

    std::atomic<uint32_t> executed{0};
    for (size_t i = 0; i < kBatch; ++i) {
        auto node = pool.CreateTask([&executed](sky::ThreadContext &) {
            executed.fetch_add(1u, std::memory_order_relaxed);
        });
        ASSERT_NE(node.Get(), nullptr);
        firstAddrs.push_back(reinterpret_cast<uintptr_t>(node.Get()));
        firstBatch.push_back(std::move(node));
    }

    // Fresh TaskNodes on one thread must allocate contiguously on a single 64 KiB aligned slab.
    const uintptr_t expectedSlab = SlabBaseOf(firstBatch[0].Get());
    for (size_t i = 0; i < kBatch; ++i) {
        EXPECT_EQ(SlabBaseOf(firstBatch[i].Get()), expectedSlab);
        if (i + 1u < kBatch) {
            EXPECT_EQ(firstAddrs[i + 1u] - firstAddrs[i], sky::ConcurrentObjectPool<sky::TaskNode>::kSlotStride);
        }
    }

    for (const auto &node : firstBatch) {
        pool.Submit(node);
    }
    firstBatch.clear();
    pool.WaitIdle();
    EXPECT_EQ(executed.load(), static_cast<uint32_t>(kBatch));

    // Subsequent TaskNode creations on the same thread must harvest cross-thread freed slots from the same slab.
    uint32_t reusedCount = 0u;
    std::vector<sky::TaskNodePtr> secondBatch;
    secondBatch.reserve(kBatch);
    for (size_t i = 0; i < kBatch; ++i) {
        auto node = pool.CreateTask([&executed](sky::ThreadContext &) {
            executed.fetch_add(1u, std::memory_order_relaxed);
        });
        ASSERT_NE(node.Get(), nullptr);
        const uintptr_t addr = reinterpret_cast<uintptr_t>(node.Get());
        EXPECT_EQ(SlabBaseOf(node.Get()), expectedSlab);
        for (const uintptr_t prev : firstAddrs) {
            if (addr == prev) {
                ++reusedCount;
                break;
            }
        }
        secondBatch.push_back(std::move(node));
    }
    EXPECT_GT(reusedCount, 0u);

    for (const auto &node : secondBatch) {
        pool.Submit(node);
    }
    secondBatch.clear();
    pool.WaitIdle();
    EXPECT_EQ(executed.load(), static_cast<uint32_t>(kBatch * 2u));
}

TEST(MemoryStage4CoreTest, ThreadPoolDispatchHighVolumeStressAndOrdering)
{
    constexpr uint32_t kCallers   = 4u;
    constexpr uint32_t kPerCaller = 200u;

    std::atomic<uint32_t> executed{0};
    std::atomic<int32_t>  liveCaptures{0};

    {
        sky::ThreadPool pool(4u);

        // Verify strict happens-before ordering on sequential Dispatches.
        uint64_t sequentialValue = 0u;
        for (uint64_t step = 1u; step <= 64u; ++step) {
            auto fut = pool.Dispatch([&sequentialValue, step](sky::ThreadContext &) {
                sequentialValue = step * 10u;
            });
            fut.get();
            EXPECT_EQ(sequentialValue, step * 10u);
        }

        // Multi-threaded high-volume Dispatch stress testing pooled DispatchState reuse.
        std::promise<void>       startPromise;
        const auto               startGate = startPromise.get_future().share();
        std::vector<std::thread> callers;
        callers.reserve(kCallers);
        for (uint32_t c = 0; c < kCallers; ++c) {
            callers.emplace_back([&]() {
                startGate.wait();
                std::vector<std::future<void>> futures;
                futures.reserve(kPerCaller);
                for (uint32_t i = 0; i < kPerCaller; ++i) {
                    futures.push_back(pool.Dispatch([&executed, tracker = CaptureLifetimeTracker(&liveCaptures)](sky::ThreadContext &) {
                        executed.fetch_add(1u, std::memory_order_relaxed);
                    }));
                }
                for (auto &fut : futures) {
                    fut.get();
                }
            });
        }

        startPromise.set_value();
        for (auto &th : callers) {
            th.join();
        }
        pool.WaitIdle();
    }

    EXPECT_EQ(executed.load(), kCallers * kPerCaller);
    EXPECT_EQ(liveCaptures.load(), 0);
}

TEST(MemoryStage4CoreTest, ThreadPoolParallelZeroCountAndHighVolumeScratchStress)
{
    // Boundary: Parallel(0, ...) must return an immediately ready future without hanging.
    {
        sky::ThreadPool       singlePool(1u);
        std::atomic<uint32_t> invoked{0};
        auto                  fut = singlePool.Parallel(0u, [&invoked](uint32_t, uint32_t, sky::ThreadContext &) {
            invoked.fetch_add(1u, std::memory_order_relaxed);
        });
        ASSERT_EQ(fut.wait_for(std::chrono::seconds(0)), std::future_status::ready);
        fut.get();
        EXPECT_EQ(invoked.load(), 0u);
    }

    sky::ThreadPool pool(4u);

    // Parallel(0) on multi-worker pool.
    {
        std::atomic<uint32_t> invoked{0};
        auto                  fut = pool.Parallel(0u, [&invoked](uint32_t, uint32_t, sky::ThreadContext &) {
            invoked.fetch_add(1u, std::memory_order_relaxed);
        });
        ASSERT_EQ(fut.wait_for(std::chrono::seconds(0)), std::future_status::ready);
        fut.get();
        EXPECT_EQ(invoked.load(), 0u);
    }

    // Multi-round fan-out across varied task counts with nested worker AcquireScratch.
    constexpr std::array<uint32_t, 8> kTaskCounts = {1u, 2u, 3u, 4u, 7u, 16u, 64u, 128u};
    std::atomic<uint32_t>             scratchErrors{0};

    for (uint32_t round = 0; round < 32u; ++round) {
        const uint32_t                    count = kTaskCounts[round % kTaskCounts.size()];
        std::vector<std::atomic<uint32_t>> hits(count);
        for (auto &h : hits) {
            h.store(0u, std::memory_order_relaxed);
        }

        auto fut = pool.Parallel(count, [&, count, round](uint32_t taskIndex, uint32_t taskCount, sky::ThreadContext &) {
            if (taskCount != count || taskIndex >= count) {
                scratchErrors.fetch_add(1u, std::memory_order_relaxed);
                return;
            }
            hits[taskIndex].fetch_add(1u, std::memory_order_relaxed);

            auto outer = sky::AcquireScratch();
            auto *outerBuf = static_cast<uint8_t *>(outer.Allocate(2048u, 64u));
            if (outerBuf == nullptr || (reinterpret_cast<uintptr_t>(outerBuf) % 64u) != 0u) {
                scratchErrors.fetch_add(1u, std::memory_order_relaxed);
                return;
            }
            const auto seed = static_cast<uint8_t>((round * 13u + taskIndex) & 0xFFu);
            FillPattern(outerBuf, 2048u, seed);

            {
                auto inner = sky::AcquireScratch(&outer.Arena());
                if (&inner.Arena() == &outer.Arena()) {
                    scratchErrors.fetch_add(1u, std::memory_order_relaxed);
                }
                auto *innerBuf = inner.AllocateArray<uint64_t>(128u);
                if (innerBuf == nullptr) {
                    scratchErrors.fetch_add(1u, std::memory_order_relaxed);
                } else {
                    for (size_t k = 0; k < 128u; ++k) {
                        innerBuf[k] = static_cast<uint64_t>(taskIndex) * 1000u + k;
                    }
                }
            }

            if (!VerifyPattern(outerBuf, 2048u, seed)) {
                scratchErrors.fetch_add(1u, std::memory_order_relaxed);
            }
        });
        fut.get();

        for (uint32_t i = 0; i < count; ++i) {
            EXPECT_EQ(hits[i].load(std::memory_order_relaxed), 1u) << "round=" << round << " idx=" << i;
        }
    }
    EXPECT_EQ(scratchErrors.load(), 0u);

    // Concurrent external Parallel submissions must complete independently without interference.
    constexpr uint32_t       kConcurrentCallers = 4u;
    constexpr uint32_t       kRoundsPerCaller   = 8u;
    constexpr uint32_t       kFanOut            = 32u;
    std::atomic<uint32_t>    totalSlices{0};
    std::promise<void>       startPromise;
    const auto               startGate = startPromise.get_future().share();
    std::vector<std::thread> callers;
    callers.reserve(kConcurrentCallers);

    for (uint32_t c = 0; c < kConcurrentCallers; ++c) {
        callers.emplace_back([&]() {
            startGate.wait();
            for (uint32_t r = 0; r < kRoundsPerCaller; ++r) {
                auto fut = pool.Parallel(kFanOut, [&totalSlices](uint32_t, uint32_t, sky::ThreadContext &) {
                    totalSlices.fetch_add(1u, std::memory_order_relaxed);
                });
                fut.get();
            }
        });
    }

    startPromise.set_value();
    for (auto &th : callers) {
        th.join();
    }
    pool.WaitIdle();
    EXPECT_EQ(totalSlices.load(), kConcurrentCallers * kRoundsPerCaller * kFanOut);
}

TEST(MemoryStage4CoreTest, ThreadPoolWorkerMemoryContextFlushAndSteadyStateChunks)
{
    // Verify custom ThreadContextFactory hooks coexist with automatic ThreadMemoryContext attach/flush.
    std::atomic<uint32_t> attachCount{0};
    std::atomic<uint32_t> detachCount{0};

    auto runSpillWorkload = [&](uint32_t workerCount) {
        sky::ThreadPool pool(workerCount, [&](uint32_t) -> sky::ThreadContext * {
            return new ProbeThreadContext(&attachCount, &detachCount);
        });
        EXPECT_EQ(pool.GetThreadCount(), workerCount);
        for (uint32_t i = 0; i < workerCount; ++i) {
            EXPECT_NE(pool.GetContext(i), nullptr);
        }
        EXPECT_EQ(pool.GetContext(workerCount), nullptr);

        std::atomic<uint32_t> errors{0};
        auto                  fut = pool.Parallel(workerCount * 4u, [&errors](uint32_t idx, uint32_t, sky::ThreadContext &) {
            auto &ctx   = sky::ThreadMemoryContext::Current();
            auto  scope = sky::AcquireScratch();
            if (&scope.Arena() != &ctx.scratchBanks[0] && &scope.Arena() != &ctx.scratchBanks[1]) {
                errors.fetch_add(1u, std::memory_order_relaxed);
            }

            // Force multi-chunk spill (> 64 KiB across chunks) plus an oversize allocation (> 64 KiB).
            void *p0       = scope.Allocate(40000u, 64u);
            void *p1       = scope.Allocate(40000u, 64u);
            void *p2       = scope.Allocate(40000u, 64u);
            void *oversize = scope.Allocate(100000u, 64u);
            if (p0 == nullptr || p1 == nullptr || p2 == nullptr || oversize == nullptr) {
                errors.fetch_add(1u, std::memory_order_relaxed);
                return;
            }
            const auto seed = static_cast<uint8_t>((idx * 19u + 5u) & 0xFFu);
            FillPattern(p0, 40000u, seed);
            FillPattern(p1, 40000u, static_cast<uint8_t>(seed + 1u));
            FillPattern(p2, 40000u, static_cast<uint8_t>(seed + 2u));
            FillPattern(oversize, 100000u, static_cast<uint8_t>(seed + 3u));

            if (!VerifyPattern(p0, 40000u, seed) ||
                !VerifyPattern(p1, 40000u, static_cast<uint8_t>(seed + 1u)) ||
                !VerifyPattern(p2, 40000u, static_cast<uint8_t>(seed + 2u)) ||
                !VerifyPattern(oversize, 100000u, static_cast<uint8_t>(seed + 3u))) {
                errors.fetch_add(1u, std::memory_order_relaxed);
            }
        });
        fut.get();
        EXPECT_EQ(errors.load(), 0u);
    };

    // Warm-up cycle so global runtime state stabilizes before measuring chunk reclamation.
    runSpillWorkload(4u);
    EXPECT_EQ(attachCount.load(), 4u);
    EXPECT_EQ(detachCount.load(), 4u);

#if SKY_USE_CUSTOM_MEMORY
    sky::MemoryManager::Trim(SKY_MEM_PRESSURE_CRITICAL);
    sky::MemoryManager::TickFrame();
    const auto beforeStats = sky::MemoryManager::GetGlobalStats(true);
#endif

    runSpillWorkload(4u);
    EXPECT_EQ(attachCount.load(), 8u);
    EXPECT_EQ(detachCount.load(), 8u);

#if SKY_USE_CUSTOM_MEMORY
    sky::MemoryManager::Trim(SKY_MEM_PRESSURE_CRITICAL);
    sky::MemoryManager::TickFrame();
    const auto afterStats = sky::MemoryManager::GetGlobalStats(true);
    EXPECT_LE(afterStats.chunkPoolInUseBytes, beforeStats.chunkPoolInUseBytes);
#endif

    // Steady-state repeated frames on live workers must reuse existing scratch chunks with zero net growth.
    {
        struct WarmupContext final : public sky::ThreadContext {
            std::atomic<bool> warmed{false};
        };

        constexpr uint32_t    kSteadyWorkers = 4u;
        sky::ThreadPool       steadyPool(kSteadyWorkers, [](uint32_t) -> sky::ThreadContext * {
            return new WarmupContext();
        });
        std::atomic<uint32_t> steadyErrors{0};

        auto runSteadyFrame = [&]() {
            auto fut = steadyPool.Parallel(16u, [&steadyErrors](uint32_t idx, uint32_t, sky::ThreadContext &ctx) {
                static_cast<WarmupContext &>(ctx).warmed.store(true, std::memory_order_release);
                auto  scope = sky::AcquireScratch();
                void *buf   = scope.Allocate(16384u, 64u);
                if (buf == nullptr || scope.Arena().GetActiveChunkCount() > 1u) {
                    steadyErrors.fetch_add(1u, std::memory_order_relaxed);
                    return;
                }
                const auto seed = static_cast<uint8_t>((idx * 7u + 1u) & 0xFFu);
                FillPattern(buf, 16384u, seed);
                if (!VerifyPattern(buf, 16384u, seed)) {
                    steadyErrors.fetch_add(1u, std::memory_order_relaxed);
                }
            });
            fut.get();
        };

        // Warm up until all workers have allocated their reusable single 64 KiB scratch chunk.
        bool allWarmed = false;
        for (uint32_t attempt = 0; attempt < 64u && !allWarmed; ++attempt) {
            runSteadyFrame();
            allWarmed = true;
            for (uint32_t w = 0; w < kSteadyWorkers; ++w) {
                const auto *ctx = static_cast<const WarmupContext *>(steadyPool.GetContext(w));
                if (ctx == nullptr || !ctx->warmed.load(std::memory_order_acquire)) {
                    allWarmed = false;
                    break;
                }
            }
        }

#if SKY_USE_CUSTOM_MEMORY
        sky::ThreadMemoryContext::FlushCurrentThread();
        sky::MemoryManager::TickFrame();
        const auto steadyStart = sky::MemoryManager::GetGlobalStats(true).chunkPoolInUseBytes;
#endif
        for (uint32_t frame = 0; frame < 10u; ++frame) {
            runSteadyFrame();
        }
#if SKY_USE_CUSTOM_MEMORY
        if (allWarmed) {
            sky::ThreadMemoryContext::FlushCurrentThread();
            sky::MemoryManager::TickFrame();
            const auto steadyEnd = sky::MemoryManager::GetGlobalStats(true).chunkPoolInUseBytes;
            EXPECT_LE(steadyEnd, steadyStart);
        }
#endif
        EXPECT_EQ(steadyErrors.load(), 0u);
    }

    // Standalone thread explicit FlushCurrentThread check.
    std::atomic<uint32_t> remainingChunks{99u};
    std::thread           standalone([&]() {
        auto &ctx = sky::ThreadMemoryContext::Current();
        {
            auto  scope = sky::AcquireScratch();
            void *p     = scope.Allocate(1024u, 16u);
            if (p != nullptr) {
                std::memset(p, 0xAB, 1024u);
            }
        }
        sky::ThreadMemoryContext::FlushCurrentThread();
        remainingChunks.store(ctx.scratchBanks[0].GetActiveChunkCount() + ctx.scratchBanks[1].GetActiveChunkCount(),
                              std::memory_order_relaxed);
    });
    standalone.join();
    EXPECT_EQ(remainingChunks.load(), 0u);
}

// ============================================================================
// Name / NameDataBase: Pointer-Stable VirtualLinearArena & Wait-Free Reads
// ============================================================================

TEST(MemoryStage4CoreTest, NameEdgeCasesAndOperators)
{
    const sky::Name defaultName;
    EXPECT_TRUE(defaultName.Empty());
    EXPECT_EQ(defaultName.GetHandle(), 0u);
    EXPECT_TRUE(defaultName.GetStr().empty());

    const sky::Name nullName(nullptr);
    EXPECT_TRUE(nullName.Empty());
    EXPECT_EQ(nullName.GetHandle(), 0u);
    EXPECT_TRUE(nullName.GetStr().empty());

    const sky::Name emptyStrName("");
    EXPECT_TRUE(emptyStrName.Empty());
    EXPECT_EQ(emptyStrName.GetHandle(), 0u);
    EXPECT_TRUE(emptyStrName.GetStr().empty());

    EXPECT_EQ(defaultName, nullName);
    EXPECT_EQ(defaultName, emptyStrName);
    EXPECT_FALSE(sky::Name::Equals(defaultName, "non_empty"));
    EXPECT_TRUE(sky::Name::Equals(defaultName, std::string_view("")));

    // Repeated registration returns identical handle and identical pointer.
    const sky::Name a1("Stage4CoreTest.Edge.Duplicate");
    const sky::Name a2("Stage4CoreTest.Edge.Duplicate");
    const sky::Name b1("Stage4CoreTest.Edge.Distinct");

    ASSERT_FALSE(a1.Empty());
    EXPECT_EQ(a1.GetHandle(), a2.GetHandle());
    EXPECT_EQ(a1, a2);
    EXPECT_NE(a1, b1);
    EXPECT_EQ(a1.GetStr().data(), a2.GetStr().data());
    EXPECT_EQ(a1.GetStr(), "Stage4CoreTest.Edge.Duplicate");
    EXPECT_EQ(a1.GetStr().data()[a1.GetStr().size()], '\0');

    EXPECT_TRUE(a1 == "Stage4CoreTest.Edge.Duplicate");
    EXPECT_TRUE("Stage4CoreTest.Edge.Duplicate" == a1);
    EXPECT_TRUE(a1 == std::string_view("Stage4CoreTest.Edge.Duplicate"));
    EXPECT_TRUE(std::string_view("Stage4CoreTest.Edge.Duplicate") == a1);
    EXPECT_FALSE(sky::Name::Equals(a1, static_cast<const char *>(nullptr)));
    static_cast<void>(sky::Name::Equals(defaultName, static_cast<const char *>(nullptr)));
    EXPECT_NE(a1 < b1, a1 > b1);

    // Hash, stream, and unordered_map support.
    EXPECT_EQ(sky::Name::Hash("Stage4CoreTest.Edge.Duplicate", 29u),
              sky::Name::Hash("Stage4CoreTest.Edge.Duplicate", 29u));
    EXPECT_EQ(sky::Name::Hash("", 0u), sky::Name::Hash("", 0u));

    std::ostringstream oss;
    oss << a1;
    EXPECT_EQ(oss.str(), "Stage4CoreTest.Edge.Duplicate");

    std::unordered_map<sky::Name, uint32_t> nameMap;
    nameMap[a1] = 10u;
    nameMap[b1] = 20u;
    EXPECT_EQ(nameMap[a2], 10u);
    EXPECT_EQ(nameMap[b1], 20u);

    // Long name (4096 chars) registration, null-termination, and deduplication.
    std::string longStr = "Stage4CoreTest.Edge.Long.";
    longStr.append(4096u - longStr.size(), 'X');
    ASSERT_EQ(longStr.size(), 4096u);

    const sky::Name longName1(longStr.c_str());
    const sky::Name longName2(longStr.c_str());
    ASSERT_FALSE(longName1.Empty());
    EXPECT_EQ(longName1.GetHandle(), longName2.GetHandle());
    EXPECT_EQ(longName1.GetStr().data(), longName2.GetStr().data());
    EXPECT_EQ(longName1.GetStr().size(), 4096u);
    EXPECT_EQ(longName1.GetStr(), longStr);
    EXPECT_EQ(longName1.GetStr().data()[4096u], '\0');
}

TEST(MemoryStage4CoreTest, NamePointerStabilityAcrossRehashesAndCommitBoundaries)
{
    struct CapturedName {
        sky::Name            name;
        sky::NameEntryHandle handle = 0;
        const char          *ptr    = nullptr;
        size_t               len    = 0;
        std::string          expected;
    };

    constexpr size_t          kInitialCount = 256u;
    std::vector<CapturedName> initial;
    initial.reserve(kInitialCount);

    for (size_t i = 0; i < kInitialCount; ++i) {
        std::string text = "Stage4CoreTest.PtrStable.Init." + std::to_string(i);
        if ((i % 8u) == 0u) {
            text.append(160u, static_cast<char>('a' + (i % 26u)));
        }
        const sky::Name        n(text.c_str());
        const std::string_view sv = n.GetStr();
        ASSERT_FALSE(n.Empty());
        ASSERT_NE(sv.data(), nullptr);
        ASSERT_EQ(sv.size(), text.size());
        ASSERT_EQ(sv.data()[sv.size()], '\0');
        ASSERT_EQ(sv, text);

        initial.push_back(CapturedName{n, n.GetHandle(), sv.data(), sv.size(), std::move(text)});
    }

    // Register 6,000 distinct names (~450 KiB payload) to force multiple hash-table rehashes and VA page commits.
    constexpr size_t       kBulkCount = 6000u;
    std::vector<sky::Name> bulkNames;
    bulkNames.reserve(kBulkCount);

    for (size_t k = 0; k < kBulkCount; ++k) {
        const std::string text = "Stage4CoreTest.PtrStable.Bulk.PayloadPadding0123456789." + std::to_string(k);
        const sky::Name   n(text.c_str());
        ASSERT_FALSE(n.Empty());
        bulkNames.push_back(n);
    }

    // Every initial pointer must remain permanently stable, unchanged, and null-terminated.
    for (const auto &entry : initial) {
        const std::string_view current = entry.name.GetStr();
        EXPECT_EQ(entry.name.GetHandle(), entry.handle);
        EXPECT_EQ(current.data(), entry.ptr);
        EXPECT_EQ(current.size(), entry.len);
        EXPECT_EQ(entry.ptr[entry.len], '\0');
        EXPECT_EQ(std::memcmp(entry.ptr, entry.expected.data(), entry.len + 1u), 0);

        const sky::Name relookup(entry.expected.c_str());
        EXPECT_EQ(relookup.GetHandle(), entry.handle);
        EXPECT_EQ(relookup.GetStr().data(), entry.ptr);
    }

    // Spot-check bulk names remain intact and null-terminated.
    for (size_t k = 0; k < kBulkCount; k += 37u) {
        const std::string      expected = "Stage4CoreTest.PtrStable.Bulk.PayloadPadding0123456789." + std::to_string(k);
        const std::string_view sv       = bulkNames[k].GetStr();
        EXPECT_EQ(sv, expected);
        EXPECT_EQ(sv.data()[sv.size()], '\0');
    }
}

TEST(MemoryStage4CoreTest, NameEightThreadConcurrentReadAndWriteStress)
{
    struct SeedEntry {
        sky::Name            name;
        sky::NameEntryHandle handle = 0;
        const char          *ptr    = nullptr;
        std::string          expected;
    };

    constexpr size_t       kSeedCount   = 128u;
    constexpr uint32_t     kWriters     = 4u;
    constexpr uint32_t     kReaders     = 4u;
    constexpr uint32_t     kUniqueEach  = 1500u; // 6,000 total concurrent new names across rehashes.
    constexpr uint32_t     kSharedCount = 500u;
    constexpr uint64_t     kMinReads    = 16000u;

    std::vector<SeedEntry> seeds;
    seeds.reserve(kSeedCount);
    for (size_t i = 0; i < kSeedCount; ++i) {
        std::string     text = "Stage4CoreTest.Conc.Seed." + std::to_string(i);
        const sky::Name n(text.c_str());
        const auto      sv = n.GetStr();
        ASSERT_FALSE(n.Empty());
        ASSERT_NE(sv.data(), nullptr);
        ASSERT_EQ(sv.data()[sv.size()], '\0');
        seeds.push_back(SeedEntry{n, n.GetHandle(), sv.data(), std::move(text)});
    }

    std::vector<std::vector<sky::NameEntryHandle>> sharedHandles(kWriters, std::vector<sky::NameEntryHandle>(kSharedCount, 0u));
    std::vector<std::vector<const char *>>         sharedPtrs(kWriters, std::vector<const char *>(kSharedCount, nullptr));

    std::promise<void>    startPromise;
    const auto            startGate = startPromise.get_future().share();
    std::atomic<bool>     writersDone{false};
    std::atomic<uint64_t> totalReads{0};
    std::atomic<uint32_t> errors{0};

    std::vector<std::thread> writers;
    writers.reserve(kWriters);
    for (uint32_t w = 0; w < kWriters; ++w) {
        writers.emplace_back([&, w]() {
            startGate.wait();
            for (uint32_t i = 0; i < kUniqueEach; ++i) {
                const std::string uniqueText = "Stage4CoreTest.Conc.Unique.W" + std::to_string(w) + "." + std::to_string(i);
                const sky::Name   uniqueName(uniqueText.c_str());
                const auto        sv = uniqueName.GetStr();
                if (uniqueName.Empty() || sv != uniqueText || sv.data()[sv.size()] != '\0') {
                    errors.fetch_add(1u, std::memory_order_relaxed);
                }

                if (i < kSharedCount) {
                    const std::string sharedText = "Stage4CoreTest.Conc.Shared." + std::to_string(i);
                    const sky::Name   sharedName(sharedText.c_str());
                    const auto        sharedSv = sharedName.GetStr();
                    if (sharedName.Empty() || sharedSv != sharedText || sharedSv.data()[sharedSv.size()] != '\0') {
                        errors.fetch_add(1u, std::memory_order_relaxed);
                    }
                    sharedHandles[w][i] = sharedName.GetHandle();
                    sharedPtrs[w][i]    = sharedSv.data();
                }

                if ((i & 7u) == 0u) {
                    const auto     &seed = seeds[i % kSeedCount];
                    const sky::Name lookup(seed.expected.c_str());
                    if (lookup.GetHandle() != seed.handle || lookup.GetStr().data() != seed.ptr) {
                        errors.fetch_add(1u, std::memory_order_relaxed);
                    }
                }
            }
        });
    }

    std::vector<std::thread> readers;
    readers.reserve(kReaders);
    for (uint32_t r = 0; r < kReaders; ++r) {
        readers.emplace_back([&, r]() {
            startGate.wait();
            uint64_t localReads = 0u;
            size_t   cursor     = r * 17u;
            while (!writersDone.load(std::memory_order_acquire) || localReads < kMinReads) {
                const auto            &seed = seeds[cursor % kSeedCount];
                const std::string_view sv   = seed.name.GetStr();
                if (sv.data() != seed.ptr || sv.size() != seed.expected.size() || sv.data()[sv.size()] != '\0' || sv != seed.expected) {
                    errors.fetch_add(1u, std::memory_order_relaxed);
                    break;
                }
                if ((localReads & 15u) == 0u) {
                    const sky::Name existing(seed.expected.c_str());
                    if (existing.GetHandle() != seed.handle || existing.GetStr().data() != seed.ptr) {
                        errors.fetch_add(1u, std::memory_order_relaxed);
                        break;
                    }
                }
                ++cursor;
                ++localReads;
            }
            totalReads.fetch_add(localReads, std::memory_order_relaxed);
        });
    }

    startPromise.set_value();
    for (auto &th : writers) {
        th.join();
    }
    writersDone.store(true, std::memory_order_release);
    for (auto &th : readers) {
        th.join();
    }

    EXPECT_EQ(errors.load(), 0u);
    EXPECT_GE(totalReads.load(), static_cast<uint64_t>(kReaders) * kMinReads);

    // Every writer registering the same overlapping name must have converged on the exact same handle and pointer.
    for (uint32_t i = 0; i < kSharedCount; ++i) {
        const sky::NameEntryHandle canonicalHandle = sharedHandles[0][i];
        const char                *canonicalPtr    = sharedPtrs[0][i];
        ASSERT_NE(canonicalHandle, 0u);
        ASSERT_NE(canonicalPtr, nullptr);
        for (uint32_t w = 1u; w < kWriters; ++w) {
            EXPECT_EQ(sharedHandles[w][i], canonicalHandle) << "shared idx=" << i << " writer=" << w;
            EXPECT_EQ(sharedPtrs[w][i], canonicalPtr) << "shared idx=" << i << " writer=" << w;
        }
    }

    // All initial seed pointers remain intact post-stress.
    for (const auto &seed : seeds) {
        const auto sv = seed.name.GetStr();
        EXPECT_EQ(sv.data(), seed.ptr);
        EXPECT_EQ(sv, seed.expected);
        EXPECT_EQ(seed.ptr[seed.expected.size()], '\0');
    }
}
