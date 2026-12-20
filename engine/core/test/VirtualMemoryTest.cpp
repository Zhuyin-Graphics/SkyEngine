//
// Created on 2026/12/20.
//

#include <core/memory/FrameAllocator.h>
#include <core/memory/LinearStorage.h>
#include <core/memory/VirtualMemory.h>
#include <core/template/SmallVector.h>
#include <core/template/SpinLock.h>

#include <atomic>
#include <cstdint>
#include <cstring>
#include <gtest/gtest.h>
#include <thread>
#include <vector>

using namespace sky;
using namespace sky::mem;

namespace {

    struct alignas(64) Align64Record {
        uint64_t values[8]{};
        static inline int liveCount = 0;

        explicit Align64Record(uint64_t seed = 0)
        {
            for (uint64_t &v : values) {
                v = seed;
            }
            ++liveCount;
        }

        Align64Record(const Align64Record &other)
        {
            std::memcpy(values, other.values, sizeof(values));
            ++liveCount;
        }

        Align64Record(Align64Record &&other) noexcept
        {
            std::memcpy(values, other.values, sizeof(values));
            ++liveCount;
        }

        ~Align64Record()
        {
            --liveCount;
        }
    };

} // namespace

TEST(VirtualMemoryTest, QuerySystemInfoReturnsValidPowersOfTwo)
{
    const auto info = VirtualMemory::QuerySystemInfo();
    ASSERT_GT(info.pageSize, 0u);
    ASSERT_EQ(info.pageSize & (info.pageSize - 1), 0u);
    ASSERT_GE(info.allocationGranularity, info.pageSize);
    ASSERT_EQ(info.allocationGranularity & (info.allocationGranularity - 1), 0u);
    ASSERT_GT(info.totalPhysicalBytes, 0u);
}

TEST(VirtualMemoryTest, AlignedReserveCommitProtectDecommitRelease)
{
    const auto   info       = VirtualMemory::QuerySystemInfo();
    const size_t regionSize = static_cast<size_t>(info.allocationGranularity) * 4u;
    const size_t alignment  = static_cast<size_t>(info.allocationGranularity) * 4u; // 256 KiB

    void *base = VirtualMemory::Reserve(regionSize, alignment);
    ASSERT_NE(base, nullptr);
    ASSERT_EQ(reinterpret_cast<uintptr_t>(base) % alignment, 0u);

    const size_t commitSize = static_cast<size_t>(info.allocationGranularity);
    ASSERT_TRUE(VirtualMemory::Commit(base, commitSize, PageAccess::READ_WRITE));

    auto *bytes = static_cast<uint8_t *>(base);
    std::memset(bytes, 0x5A, commitSize);
    ASSERT_EQ(bytes[0], 0x5Au);
    ASSERT_EQ(bytes[commitSize - 1], 0x5Au);

    ASSERT_TRUE(VirtualMemory::Protect(base, commitSize, PageAccess::READ_ONLY));
    ASSERT_EQ(bytes[0], 0x5Au);

    ASSERT_TRUE(VirtualMemory::Protect(base, commitSize, PageAccess::NONE));
    ASSERT_TRUE(VirtualMemory::Protect(base, commitSize, PageAccess::READ_WRITE));
    ASSERT_EQ(bytes[commitSize - 1], 0x5Au);

    ASSERT_TRUE(VirtualMemory::Decommit(base, commitSize));
    ASSERT_TRUE(VirtualMemory::Commit(base, commitSize, PageAccess::READ_WRITE));
    bytes[0] = 0xA5u;
    ASSERT_EQ(bytes[0], 0xA5u);

    VirtualMemory::Release(base, regionSize);
}

TEST(VirtualMemoryTest, RejectsInvalidArguments)
{
    ASSERT_EQ(VirtualMemory::Reserve(0, 65536), nullptr);
    ASSERT_EQ(VirtualMemory::Reserve(65536, 12345), nullptr);
    ASSERT_FALSE(VirtualMemory::Commit(nullptr, 4096, PageAccess::READ_WRITE));
    ASSERT_FALSE(VirtualMemory::Decommit(nullptr, 4096));
    ASSERT_FALSE(VirtualMemory::Protect(nullptr, 4096, PageAccess::READ_WRITE));

    void *base = VirtualMemory::Reserve(65536, 65536);
    ASSERT_NE(base, nullptr);
    ASSERT_FALSE(VirtualMemory::Commit(base, 4096, PageAccess::END));
    ASSERT_FALSE(VirtualMemory::Protect(base, 4096, PageAccess::END));
    VirtualMemory::Release(base, 65536);
}

TEST(LinearStorageHardeningTest, RealAddressOverAlignmentAndOversize)
{
    LinearStorage storage(128);

    auto *p1 = storage.Allocate(3, 1);
    ASSERT_NE(p1, nullptr);

    auto *p32 = storage.Allocate(32, 32);
    ASSERT_NE(p32, nullptr);
    ASSERT_EQ(reinterpret_cast<uintptr_t>(p32) % 32u, 0u);

    auto *p64 = storage.Allocate(64, 64);
    ASSERT_NE(p64, nullptr);
    ASSERT_EQ(reinterpret_cast<uintptr_t>(p64) % 64u, 0u);

    const auto mark = storage.GetMark();

    // Oversize allocation larger than blockSize succeeds without displacing hot block.
    auto *big = storage.Allocate(1024, 128);
    ASSERT_NE(big, nullptr);
    ASSERT_EQ(reinterpret_cast<uintptr_t>(big) % 128u, 0u);
    ASSERT_EQ(storage.GetOversizeBlockCount(), 1u);
    std::memset(big, 0x33, 1024);

    // Subsequent small allocation still works cleanly.
    auto *smallAfter = storage.Allocate(8, 8);
    ASSERT_NE(smallAfter, nullptr);
    ASSERT_EQ(reinterpret_cast<uintptr_t>(smallAfter) % 8u, 0u);

    storage.Rewind(mark);
    ASSERT_EQ(storage.GetOversizeBlockCount(), 0u);
}

TEST(FrameAllocatorHardeningTest, OversizeAndOverAlignmentWithShrink)
{
    FrameAllocator alloc(128);

    auto *a1 = alloc.Allocate(16, 16);
    ASSERT_NE(a1, nullptr);
    ASSERT_EQ(reinterpret_cast<uintptr_t>(a1) % 16u, 0u);

    const auto mark = alloc.GetMark();

    auto *big = alloc.Allocate(4096, 64);
    ASSERT_NE(big, nullptr);
    ASSERT_EQ(reinterpret_cast<uintptr_t>(big) % 64u, 0u);
    ASSERT_EQ(alloc.GetCurrentBytes(), 16u + 4096u);
    ASSERT_EQ(alloc.GetPeakBytes(), 16u + 4096u);

    alloc.Rewind(mark);
    ASSERT_EQ(alloc.GetCurrentBytes(), 16u);
    ASSERT_EQ(alloc.GetPeakBytes(), 16u + 4096u);
    ASSERT_EQ(alloc.Arena().GetStorage().GetOversizeBlockCount(), 0u);

    alloc.Reset();
    alloc.Shrink();
    ASSERT_EQ(alloc.GetCurrentBytes(), 0u);
    ASSERT_EQ(alloc.Arena().GetStorage().GetBlockCount(), 1u);
}

TEST(SmallVectorHardeningTest, RepeatedHeapGrowthOverAlignedAndBalancedLifecycle)
{
    Align64Record::liveCount = 0;
    {
        SmallVector<Align64Record, 2> vec;
        for (uint64_t i = 0; i < 64; ++i) {
            vec.emplace_back(i + 1u);
            ASSERT_EQ(reinterpret_cast<uintptr_t>(vec.data()) % 64u, 0u);
        }
        ASSERT_EQ(vec.size(), 64u);
        ASSERT_EQ(Align64Record::liveCount, 64);
        for (uint32_t i = 0; i < 64; ++i) {
            ASSERT_EQ(vec[i].values[0], static_cast<uint64_t>(i + 1u));
            ASSERT_EQ(vec[i].values[7], static_cast<uint64_t>(i + 1u));
        }
    }
    ASSERT_EQ(Align64Record::liveCount, 0);
}

TEST(SpinLockHardeningTest, MultiThreadMutualExclusionAndTryLock)
{
    SpinLock lock;
    ASSERT_TRUE(lock.try_lock());
    ASSERT_FALSE(lock.try_lock());
    lock.unlock();

    constexpr int kThreads = 8;
    constexpr int kIters   = 20000;
    int           counter  = 0;

    std::vector<std::thread> workers;
    workers.reserve(kThreads);
    for (int t = 0; t < kThreads; ++t) {
        workers.emplace_back([&]() {
            for (int i = 0; i < kIters; ++i) {
                lock.lock();
                ++counter;
                lock.unlock();
            }
        });
    }
    for (auto &w : workers) {
        w.join();
    }
    ASSERT_EQ(counter, kThreads * kIters);
}
