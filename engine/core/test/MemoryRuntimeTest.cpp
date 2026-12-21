//
// Created on 2026/12/20.
//

#include <core/budget/BudgetRegistry.h>
#include <core/memory/Allocator.h>
#include <core/memory/Memory.h>
#include <core/memory/MemorySanitizer.h>
#include <core/util/DynamicModule.h>

#include <atomic>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <gtest/gtest.h>
#include <new>
#include <string>
#include <thread>
#include <vector>

using namespace sky;

namespace {

    struct alignas(64) OverAlignedHostObj {
        uint64_t payload[8]{};
    };

    class CountingReclaimListener : public IMemoryReclaimListener {
    public:
        void OnMemoryReclaim(SkyMemPressureLevel level) noexcept override
        {
            ++callCount;
            lastLevel = level;
        }

        std::atomic<uint32_t> callCount{0};
        SkyMemPressureLevel   lastLevel = SKY_MEM_PRESSURE_NOMINAL;
    };

} // namespace

TEST(MemoryRuntimeTest, SmallMediumLargeAlignmentAndUsableSize)
{
    const size_t sizes[]  = {1, 7, 8, 16, 24, 33, 64, 127, 256, 513, 1024, 2048, 2560, 4096, 16384, 32768, 65536, 262144};
    const size_t aligns[] = {8, 16, 32, 64, 128, 256, 4096};

    for (const size_t sz : sizes) {
        for (const size_t al : aligns) {
            void *ptr = MemoryManager::Alloc(sz, al, MemoryTag::Core);
            ASSERT_NE(ptr, nullptr) << "sz=" << sz << " al=" << al;
            ASSERT_EQ(reinterpret_cast<uintptr_t>(ptr) % al, 0u) << "sz=" << sz << " al=" << al;
            ASSERT_GE(MemoryManager::UsableSize(ptr), sz) << "sz=" << sz << " al=" << al;
            std::memset(ptr, 0x5E, sz);
            MemoryManager::Free(ptr);
        }
    }
}

TEST(MemoryRuntimeTest, ReallocPreservesContentAcrossTiers)
{
    void *ptr = MemoryManager::Alloc(32, 16, MemoryTag::Core);
    ASSERT_NE(ptr, nullptr);
    auto *bytes = static_cast<uint8_t *>(ptr);
    for (size_t i = 0; i < 32; ++i) {
        bytes[i] = static_cast<uint8_t>(i + 1u);
    }

    // Small -> Medium -> Large -> Small
    ptr = MemoryManager::Realloc(ptr, 8192, 64, MemoryTag::Core);
    ASSERT_NE(ptr, nullptr);
    ASSERT_EQ(reinterpret_cast<uintptr_t>(ptr) % 64u, 0u);
    bytes = static_cast<uint8_t *>(ptr);
    for (size_t i = 0; i < 32; ++i) {
        ASSERT_EQ(bytes[i], static_cast<uint8_t>(i + 1u));
    }
    std::memset(bytes + 32, 0x77, 8192 - 32);

    ptr = MemoryManager::Realloc(ptr, 131072, 128, MemoryTag::Core);
    ASSERT_NE(ptr, nullptr);
    ASSERT_EQ(reinterpret_cast<uintptr_t>(ptr) % 128u, 0u);
    bytes = static_cast<uint8_t *>(ptr);
    ASSERT_EQ(bytes[0], 1u);
    ASSERT_EQ(bytes[31], 32u);
    ASSERT_EQ(bytes[4096], 0x77u);

    ptr = MemoryManager::Realloc(ptr, 64, 16, MemoryTag::Core);
    ASSERT_NE(ptr, nullptr);
    bytes = static_cast<uint8_t *>(ptr);
    ASSERT_EQ(bytes[0], 1u);
    ASSERT_EQ(bytes[31], 32u);

    MemoryManager::Free(ptr);
}

TEST(MemoryRuntimeTest, SystemAllocatorAndAlignMallocWork)
{
    auto *sysAlloc = SystemAllocator::Get();
    ASSERT_NE(sysAlloc, nullptr);

    void *p1 = sysAlloc->Allocate(128, 32);
    ASSERT_NE(p1, nullptr);
    ASSERT_EQ(reinterpret_cast<uintptr_t>(p1) % 32u, 0u);
    std::memset(p1, 0x11, 128);
    sysAlloc->Deallocate(p1);

    void *p2 = AlignMalloc(512, 64);
    ASSERT_NE(p2, nullptr);
    ASSERT_EQ(reinterpret_cast<uintptr_t>(p2) % 64u, 0u);
    std::memset(p2, 0x22, 512);
    AlignFree(p2);
}

TEST(MemoryRuntimeTest, MemoryFacadeContractMatchesSwitch)
{
    ASSERT_EQ(MemoryManager::IsCustomAllocatorEnabled(), SKY_USE_CUSTOM_MEMORY != 0);

    {
        SKY_MEM_TAG_SCOPE(MemoryTag::Core);
        auto *obj = MemoryManager::New<OverAlignedHostObj>(MemoryTag::Core);
        ASSERT_NE(obj, nullptr);
        ASSERT_EQ(reinterpret_cast<uintptr_t>(obj) % 64u, 0u);
        obj->payload[0] = 0xCAFEBABEULL;
        ASSERT_GE(MemoryManager::UsableSize(obj), sizeof(OverAlignedHostObj));
        MemoryManager::Delete(obj);
    }

    // Invalid non-power-of-two alignments must fail cleanly without aborting or losing live pointers.
    ASSERT_EQ(MemoryManager::Alloc(64, 24, MemoryTag::Core), nullptr);
    void *livePtr = MemoryManager::Alloc(64, 16, MemoryTag::Core);
    ASSERT_NE(livePtr, nullptr);
    std::memset(livePtr, 0xA5, 64);
    ASSERT_EQ(MemoryManager::Realloc(livePtr, 128, 24, MemoryTag::Core), nullptr);
    ASSERT_EQ(static_cast<uint8_t *>(livePtr)[0], 0xA5u);
    MemoryManager::Free(livePtr);

    SkyMemBucketStats preserved{123u, 456u, 7u, 8u};
    ASSERT_FALSE(MemoryManager::GetTagStats(MemoryTag::END, preserved));
    ASSERT_EQ(preserved.liveBytes, 123u);
    ASSERT_EQ(preserved.peakBytes, 456u);

    MemoryManager::TickFrame();
    MemoryManager::OnPlatformLowMemory(false);
    static_cast<void>(MemoryManager::Trim(SKY_MEM_PRESSURE_ELEVATED));
    const auto stats = MemoryManager::GetGlobalStats(true);
    static_cast<void>(stats);

    const std::string dump = MemoryManager::FormatDump(false);
    ASSERT_FALSE(dump.empty());
#if !SKY_USE_CUSTOM_MEMORY
    ASSERT_NE(dump.find("disabled"), std::string::npos);
    ASSERT_EQ(MemoryManager::RegisterCustomTag("DisabledModeTag"), 0u);
    CountingReclaimListener listener;
    ASSERT_EQ(MemoryManager::RegisterReclaimListener(&listener), 0u);
#endif
}

#if SKY_USE_CUSTOM_MEMORY
TEST(MemoryRuntimeTest, ScopedTagAndCrossThreadExactDebit)
{
#if !SKY_MEMORY_TRACKING
    GTEST_SKIP() << "Tracking disabled in Shipping build";
#endif
    const uint8_t customTag = MemoryManager::RegisterCustomTag("TestTagCrossThread");
    ASSERT_NE(customTag, 0u);

    SkyMem_FoldStats();
    SkyMemBucketStats before{};
    ASSERT_NE(SkyMem_GetTagStats(customTag, &before), 0);

    std::vector<void *> ptrs;
    ptrs.reserve(128);
    {
        ScopedMemoryTag scope(customTag);
        ASSERT_EQ(SkyMem_CurrentTag(), customTag);
        for (int i = 0; i < 64; ++i) {
            ptrs.push_back(SkyMem_Alloc(96, 16, 0, 0));
        }
        ptrs.push_back(SkyMem_Alloc(4096, 64, 0, 0));
        ptrs.push_back(SkyMem_Alloc(131072, 64, 0, 0));
        // Also verify implicit STL container allocation inside the tag scope debits cleanly on destroy.
        std::vector<uint64_t> implicitTagged(256, 42u);
        ASSERT_EQ(implicitTagged[255], 42u);
    }

    SkyMem_FoldStats();
    SkyMemBucketStats during{};
    ASSERT_NE(SkyMem_GetTagStats(customTag, &during), 0);
    ASSERT_GT(during.liveBytes, before.liveBytes + 131072u);

    // Free all allocations from a different thread without pushing the tag.
    std::thread consumer([&]() {
        for (void *p : ptrs) {
            SkyMem_Free(p);
        }
    });
    consumer.join();

    SkyMem_FoldStats();
    SkyMemBucketStats after{};
    ASSERT_NE(SkyMem_GetTagStats(customTag, &after), 0);
    ASSERT_EQ(after.liveBytes, before.liveBytes);
}
#endif

TEST(MemoryRuntimeTest, SixteenThreadProducerConsumerStressAndBoundedTrim)
{
    constexpr int kProducers = 8;
    constexpr int kConsumers = 8;
    constexpr int kBatchSize = 256;
    constexpr int kRounds    = 40;

    struct QueueSlot {
        std::atomic<void *> ptr{nullptr};
        size_t              size = 0;
    };

    std::vector<QueueSlot> handoff(static_cast<size_t>(kProducers * kBatchSize));
    std::atomic<bool>      done{false};

    std::vector<std::thread> threads;
    threads.reserve(kProducers + kConsumers);

    for (int p = 0; p < kProducers; ++p) {
        threads.emplace_back([&, p]() {
            for (int r = 0; r < kRounds; ++r) {
                for (int i = 0; i < kBatchSize; ++i) {
                    const size_t sz    = (i % 32 == 0) ? 4096u : ((i % 64 == 1) ? 49152u : static_cast<size_t>(16u + (i % 19) * 32u));
                    const size_t align = (i % 8 == 0) ? 64u : 16u;
                    void        *mem   = MemoryManager::Alloc(sz, align, MemoryTag::Async);
                    ASSERT_NE(mem, nullptr);
                    ASSERT_EQ(reinterpret_cast<uintptr_t>(mem) % align, 0u);
                    static_cast<uint8_t *>(mem)[0]      = static_cast<uint8_t>((p + r + i) & 0xFF);
                    static_cast<uint8_t *>(mem)[sz - 1] = 0x5Au;

                    auto &slot = handoff[static_cast<size_t>(p * kBatchSize + i)];
                    while (slot.ptr.load(std::memory_order_acquire) != nullptr) {
                        std::this_thread::yield();
                    }
                    slot.size = sz;
                    slot.ptr.store(mem, std::memory_order_release);
                }
            }
        });
    }

    for (int c = 0; c < kConsumers; ++c) {
        threads.emplace_back([&, c]() {
            int consumed = 0;
            while (consumed < kRounds * kBatchSize) {
                for (int i = 0; i < kBatchSize; ++i) {
                    auto &slot = handoff[static_cast<size_t>(c * kBatchSize + i)];
                    void *mem  = slot.ptr.load(std::memory_order_acquire);
                    if (mem != nullptr) {
                        const size_t sz = slot.size;
                        ASSERT_EQ(static_cast<uint8_t *>(mem)[sz - 1], 0x5Au);
                        slot.ptr.store(nullptr, std::memory_order_release);
                        MemoryManager::Free(mem);
                        ++consumed;
                    }
                }
                if (consumed < kRounds * kBatchSize) {
                    std::this_thread::yield();
                }
            }
        });
    }

    for (auto &t : threads) {
        t.join();
    }
    done.store(true);

    MemoryManager::Trim(SKY_MEM_PRESSURE_CRITICAL);
    const auto stats = MemoryManager::GetGlobalStats(true);
    ASSERT_EQ(stats.chunkPoolHotBytes, 0u);
}

#if SKY_USE_CUSTOM_MEMORY
TEST(MemoryRuntimeTest, BudgetRegistryCpuRamSyncAndPressureTrim)
{
    auto *reg = BudgetRegistry::Get();
    reg->ResetForTesting();
    const auto ramPool = reg->RegisterPool(BudgetRootNames::CPU_RAM, BudgetKind::CAPACITY,
                                           {.softCap = 512ULL * 1024 * 1024, .hardCap = 1024ULL * 1024 * 1024});
    ASSERT_NE(ramPool, INVALID_BUDGET_POOL);

    CountingReclaimListener listener;
    const uint32_t          listenerId = MemoryManager::RegisterReclaimListener(&listener);
    ASSERT_NE(listenerId, 0u);

    void *big = MemoryManager::Alloc(512 * 1024, 64, MemoryTag::Asset);
    ASSERT_NE(big, nullptr);

    MemoryManager::TickFrame();
    const auto snapDuring = reg->GetSnapshot(ramPool);
    ASSERT_TRUE(snapDuring.has_value());
#if SKY_MEMORY_TRACKING
    ASSERT_GE(snapDuring->used, 512u * 1024u);
#endif

    MemoryManager::Free(big);

    BudgetPressureState pressure;
    pressure.ramPressure = BudgetPressureLevel::CRITICAL;
    reg->SetPressureState(pressure);
    MemoryManager::TickFrame();

    ASSERT_GE(listener.callCount.load(), 1u);
    ASSERT_EQ(listener.lastLevel, SKY_MEM_PRESSURE_CRITICAL);

    MemoryManager::UnregisterReclaimListener(listenerId);
    reg->ResetForTesting();
}

TEST(MemoryRuntimeTest, StompGuardAllocAndFreeLifecycle)
{
    SkyMem_SetStompGuardEnabled(1);
    ASSERT_EQ(SkyMem_IsStompGuardEnabled(), 1);

    void *p = MemoryManager::Alloc(100, 16, MemoryTag::Core);
    ASSERT_NE(p, nullptr);
    ASSERT_EQ(reinterpret_cast<uintptr_t>(p) % 16u, 0u);
    std::memset(p, 0xCC, 100);
    MemoryManager::Free(p);

    SkyMem_SetStompGuardEnabled(0);
    ASSERT_EQ(SkyMem_IsStompGuardEnabled(), 0);
}

TEST(MemoryRuntimeTest, ForeignCrtPointerFreeFallsBackSafely)
{
    // Simulates freeing a CRT-malloc pointer returned across a third-party DLL boundary.
    void *crtPtr = std::malloc(256);
    ASSERT_NE(crtPtr, nullptr);
    std::memset(crtPtr, 0x3D, 256);
    SkyMem_Free(crtPtr);
}
#endif

#if SKY_USE_CUSTOM_MEMORY && !SKY_HAS_ASAN && !defined(SKY_MODULE_STATIC)
TEST(MemoryRuntimeTest, CrossDllAllocationAndOriginalModuleDebit)
{
    DynamicModule probe("MemoryRuntimeProbe");
    ASSERT_TRUE(probe.Load());

    using GetIdFn       = uint8_t (*)();
    using SkyAllocFn    = void *(*)(size_t, size_t);
    using SkyFreeFn     = void (*)(void *);
    using NewBytesFn    = void *(*)(size_t);
    using NewAlign64Fn  = void *(*)();
    using NewStringFn   = void *(*)(size_t);
    using DeleteBytesFn = void (*)(void *);

    const auto getId      = probe.GetAddress<GetIdFn>("MemoryRuntimeProbe_GetModuleId");
    const auto skyAlloc   = probe.GetAddress<SkyAllocFn>("MemoryRuntimeProbe_SkyAlloc");
    const auto skyFree    = probe.GetAddress<SkyFreeFn>("MemoryRuntimeProbe_SkyFree");
    const auto newBytes   = probe.GetAddress<NewBytesFn>("MemoryRuntimeProbe_NewBytes");
    const auto newAlign64 = probe.GetAddress<NewAlign64Fn>("MemoryRuntimeProbe_NewAlign64");
    const auto newString  = probe.GetAddress<NewStringFn>("MemoryRuntimeProbe_NewString");
    const auto delBytes   = probe.GetAddress<DeleteBytesFn>("MemoryRuntimeProbe_DeleteBytes");
    ASSERT_NE(getId, nullptr);
    ASSERT_NE(skyAlloc, nullptr);
    ASSERT_NE(skyFree, nullptr);
    ASSERT_NE(newBytes, nullptr);
    ASSERT_NE(newAlign64, nullptr);
    ASSERT_NE(newString, nullptr);
    ASSERT_NE(delBytes, nullptr);

    const uint8_t probeModId = getId();
    ASSERT_NE(probeModId, 0u);

    SkyMem_FoldStats();
    SkyMemBucketStats probeBefore{};
    ASSERT_TRUE(MemoryManager::GetModuleStats(probeModId, probeBefore));

    // Verify process-wide cross-DLL SkyMemory sharing + original-module debit (works regardless of global new override).
    void *cSmall  = skyAlloc(64, 16);
    void *cMedium = skyAlloc(8192, 64);
    void *cLarge  = skyAlloc(1024 * 1024, 64);
    ASSERT_NE(cSmall, nullptr);
    ASSERT_NE(cMedium, nullptr);
    ASSERT_NE(cLarge, nullptr);
    ASSERT_EQ(reinterpret_cast<uintptr_t>(cMedium) % 64u, 0u);

    SkyMem_FoldStats();
    SkyMemBucketStats probeDuringC{};
    ASSERT_TRUE(MemoryManager::GetModuleStats(probeModId, probeDuringC));
#if SKY_MEMORY_TRACKING
    ASSERT_GE(probeDuringC.liveBytes, probeBefore.liveBytes + 1024u * 1024u);
#endif

    // Free DLL-allocated blocks directly from host executable and verify original-module debit.
    SkyMem_Free(cSmall);
    SkyMem_Free(cMedium);
    SkyMem_Free(cLarge);

    // Also test host -> DLL free direction via SkyMem_Alloc/SkyMem_Free.
    void *hostSkyPtr = SkyMem_Alloc(256, 16, 0, 0);
    ASSERT_NE(hostSkyPtr, nullptr);
    skyFree(hostSkyPtr);

    SkyMem_FoldStats();
    SkyMemBucketStats probeAfterC{};
    ASSERT_TRUE(MemoryManager::GetModuleStats(probeModId, probeAfterC));
    ASSERT_EQ(probeAfterC.liveBytes, probeBefore.liveBytes);

#if defined(SKY_OVERRIDE_GLOBAL_NEW) && SKY_OVERRIDE_GLOBAL_NEW
    // When global operator new/delete override is active, verify implicit operator new / STL attribution too.
    void *dllSmall   = newBytes(64);
    void *dllMedium  = newBytes(8192);
    void *dllLarge   = newBytes(1024 * 1024);
    auto *dllAlign64 = static_cast<OverAlignedHostObj *>(newAlign64());
    auto *dllStr     = static_cast<std::string *>(newString(4096));

    ASSERT_NE(dllSmall, nullptr);
    ASSERT_NE(dllMedium, nullptr);
    ASSERT_NE(dllLarge, nullptr);
    ASSERT_NE(dllAlign64, nullptr);
    ASSERT_EQ(reinterpret_cast<uintptr_t>(dllAlign64) % 64u, 0u);
    ASSERT_EQ(dllAlign64->payload[0], 0x1122334455667788ULL);
    ASSERT_NE(dllStr, nullptr);
    ASSERT_EQ(dllStr->size(), 4096u);

    SkyMem_FoldStats();
    SkyMemBucketStats probeDuring{};
    ASSERT_TRUE(MemoryManager::GetModuleStats(probeModId, probeDuring));
#if SKY_MEMORY_TRACKING
    ASSERT_GE(probeDuring.liveBytes, probeBefore.liveBytes + 1024u * 1024u);
#endif

    ::operator delete(dllSmall);
    ::operator delete(dllMedium);
    ::operator delete(dllLarge);
    delete dllAlign64;
    delete dllStr;

    void *hostPtr = ::operator new(256);
    ASSERT_NE(hostPtr, nullptr);
    delBytes(hostPtr);

    SkyMem_FoldStats();
    SkyMemBucketStats probeAfter{};
    ASSERT_TRUE(MemoryManager::GetModuleStats(probeModId, probeAfter));
    ASSERT_EQ(probeAfter.liveBytes, probeBefore.liveBytes);
#endif

    const std::string dump = MemoryManager::FormatDump(false);
    ASSERT_NE(dump.find("MemoryRuntimeProbe"), std::string::npos);
}
#endif
