//
// Created on 2026/12/26.
//

// Jolt requires its configuration header before every other Jolt SDK header.
#include <Jolt/Jolt.h>

#include <Jolt/Core/Memory.h>
#include <Jolt/Core/TempAllocator.h>

#include "JoltBackend.h"
#include "SkyJoltTempAllocator.h"

#include <core/memory/Memory.h>
#include <core/memory/ScratchArena.h>

#include <gtest/gtest.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <future>
#include <thread>
#include <vector>

using namespace sky;
using namespace sky::phy;

namespace {

    uint8_t PatternByte(size_t index, uint8_t seed) noexcept
    {
        return static_cast<uint8_t>((index * 31u + static_cast<size_t>(seed) * 17u + 0x5Au) & 0xFFu);
    }

    void FillPattern(void *ptr, size_t size, uint8_t seed) noexcept
    {
        auto *bytes = static_cast<uint8_t *>(ptr);
        for (size_t i = 0; i < size; ++i) {
            bytes[i] = PatternByte(i, seed);
        }
    }

    bool VerifyPattern(const void *ptr, size_t size, uint8_t seed) noexcept
    {
        const auto *bytes = static_cast<const uint8_t *>(ptr);
        for (size_t i = 0; i < size; ++i) {
            if (bytes[i] != PatternByte(i, seed)) {
                return false;
            }
        }
        return true;
    }

    ShapeDesc MakeBoxShape(const Vector3 &halfExt)
    {
        ShapeDesc shape;
        shape.type    = ShapeType::Box;
        shape.halfExt = halfExt;
        return shape;
    }

    ShapeDesc MakeSphereShape(float radius)
    {
        ShapeDesc shape;
        shape.type   = ShapeType::Sphere;
        shape.radius = radius;
        return shape;
    }

    PhysicsBodyDesc MakeGroundBody()
    {
        PhysicsBodyDesc body;
        body.kind      = BodyKind::Static;
        body.shape     = MakeBoxShape(Vector3(20.f, 0.5f, 20.f));
        body.transform = Transform{{0.f, -0.5f, 0.f}};
        body.filter    = CollisionFilter{1u, 0xFFFFFFFFu};
        return body;
    }

    PhysicsBodyDesc MakeDynamicBody(const Vector3 &position, bool useBox)
    {
        PhysicsBodyDesc body;
        body.kind      = BodyKind::Dynamic;
        body.shape     = useBox ? MakeBoxShape(Vector3(0.45f, 0.45f, 0.45f)) : MakeSphereShape(0.45f);
        body.mass      = 1.5f;
        body.transform = Transform{position};
        body.filter    = CollisionFilter{2u, 0xFFFFFFFFu};
        return body;
    }

} // namespace

#ifndef JPH_DISABLE_CUSTOM_ALLOCATOR

TEST(JoltMemoryTest, BackendInitRegistersCustomAllocatorsAndHonorsDefaultAlignment)
{
    JoltBackend backend;
    ASSERT_TRUE(backend.Init());

    ASSERT_NE(JPH::Allocate, nullptr);
    ASSERT_NE(JPH::Reallocate, nullptr);
    ASSERT_NE(JPH::Free, nullptr);
    ASSERT_NE(JPH::AlignedAllocate, nullptr);
    ASSERT_NE(JPH::AlignedFree, nullptr);

    JPH::Free(nullptr);
    JPH::AlignedFree(nullptr);

    void *zeroPtr = JPH::Allocate(0u);
    if (zeroPtr != nullptr) {
        EXPECT_EQ(reinterpret_cast<uintptr_t>(zeroPtr) % static_cast<size_t>(JPH_DEFAULT_ALLOCATE_ALIGNMENT), 0u);
        JPH::Free(zeroPtr);
    }

    constexpr std::array<size_t, 9> kSizes = {1u, 7u, 16u, 33u, 128u, 1024u, 4096u, 65536u, 131072u};
    for (size_t i = 0; i < kSizes.size(); ++i) {
        const size_t size = kSizes[i];
        void        *ptr  = JPH::Allocate(size);
        ASSERT_NE(ptr, nullptr) << "size=" << size;
        EXPECT_EQ(reinterpret_cast<uintptr_t>(ptr) % static_cast<size_t>(JPH_DEFAULT_ALLOCATE_ALIGNMENT), 0u) << "size=" << size;
        const auto seed = static_cast<uint8_t>(i + 1u);
        FillPattern(ptr, size, seed);
        EXPECT_TRUE(VerifyPattern(ptr, size, seed)) << "size=" << size;
        JPH::Free(ptr);
    }

#if SKY_USE_CUSTOM_MEMORY && SKY_MEMORY_TRACKING
    ThreadMemoryContext::FlushCurrentThread();
    MemoryManager::TickFrame();
    SkyMemBucketStats before{};
    ASSERT_TRUE(MemoryManager::GetTagStats(MemoryTag::Physics, before));

    constexpr size_t kLargeBytes = 256u * 1024u;
    void            *largePtr    = JPH::Allocate(kLargeBytes);
    void            *smallPtr    = JPH::Allocate(256u);
    ASSERT_NE(largePtr, nullptr);
    ASSERT_NE(smallPtr, nullptr);
    FillPattern(largePtr, kLargeBytes, 0x11u);
    FillPattern(smallPtr, 256u, 0x22u);

    MemoryManager::TickFrame();
    SkyMemBucketStats during{};
    ASSERT_TRUE(MemoryManager::GetTagStats(MemoryTag::Physics, during));
    EXPECT_GE(during.liveBytes, before.liveBytes + kLargeBytes);
    EXPECT_GE(during.allocCount, before.allocCount + 2u);

    JPH::Free(smallPtr);
    JPH::Free(largePtr);
    ThreadMemoryContext::FlushCurrentThread();
    MemoryManager::TickFrame();

    SkyMemBucketStats after{};
    ASSERT_TRUE(MemoryManager::GetTagStats(MemoryTag::Physics, after));
    EXPECT_EQ(after.liveBytes, before.liveBytes);
    EXPECT_GE(after.freeCount, before.freeCount + 2u);
#endif
}

TEST(JoltMemoryTest, CustomReallocateHandlesNullGrowShrinkAndZeroSize)
{
    JoltBackend backend;
    ASSERT_TRUE(backend.Init());

    // Null input behaves like Allocate.
    void *ptr = JPH::Reallocate(nullptr, 0u, 128u);
    ASSERT_NE(ptr, nullptr);
    EXPECT_EQ(reinterpret_cast<uintptr_t>(ptr) % static_cast<size_t>(JPH_DEFAULT_ALLOCATE_ALIGNMENT), 0u);
    FillPattern(ptr, 128u, 0x31u);

    // Grow across small -> medium -> large tiers while preserving min(old, new) bytes.
    ptr = JPH::Reallocate(ptr, 128u, 1024u);
    ASSERT_NE(ptr, nullptr);
    EXPECT_EQ(reinterpret_cast<uintptr_t>(ptr) % static_cast<size_t>(JPH_DEFAULT_ALLOCATE_ALIGNMENT), 0u);
    EXPECT_TRUE(VerifyPattern(ptr, 128u, 0x31u));
    FillPattern(ptr, 1024u, 0x42u);

    constexpr size_t kLargeSize = 96u * 1024u;
    ptr                         = JPH::Reallocate(ptr, 1024u, kLargeSize);
    ASSERT_NE(ptr, nullptr);
    EXPECT_EQ(reinterpret_cast<uintptr_t>(ptr) % static_cast<size_t>(JPH_DEFAULT_ALLOCATE_ALIGNMENT), 0u);
    EXPECT_TRUE(VerifyPattern(ptr, 1024u, 0x42u));
    FillPattern(ptr, kLargeSize, 0x53u);

    // Shrink across large -> medium -> small tiers while preserving prefix bytes.
    ptr = JPH::Reallocate(ptr, kLargeSize, 512u);
    ASSERT_NE(ptr, nullptr);
    EXPECT_EQ(reinterpret_cast<uintptr_t>(ptr) % static_cast<size_t>(JPH_DEFAULT_ALLOCATE_ALIGNMENT), 0u);
    EXPECT_TRUE(VerifyPattern(ptr, 512u, 0x53u));

    ptr = JPH::Reallocate(ptr, 512u, 37u);
    ASSERT_NE(ptr, nullptr);
    EXPECT_EQ(reinterpret_cast<uintptr_t>(ptr) % static_cast<size_t>(JPH_DEFAULT_ALLOCATE_ALIGNMENT), 0u);
    EXPECT_TRUE(VerifyPattern(ptr, 37u, 0x53u));

    // Reallocate with inNewSize == 0 frees the block and returns nullptr.
    void *freed = JPH::Reallocate(ptr, 37u, 0u);
    EXPECT_EQ(freed, nullptr);

    void *nullZero = JPH::Reallocate(nullptr, 0u, 0u);
    if (nullZero != nullptr) {
        JPH::Free(nullZero);
    }

#if SKY_USE_CUSTOM_MEMORY && SKY_MEMORY_TRACKING
    ThreadMemoryContext::FlushCurrentThread();
    MemoryManager::TickFrame();
    SkyMemBucketStats before{};
    ASSERT_TRUE(MemoryManager::GetTagStats(MemoryTag::Physics, before));

    constexpr size_t kInitialLarge = 128u * 1024u;
    constexpr size_t kGrownLarge   = 256u * 1024u;
    void            *tracked       = JPH::Reallocate(nullptr, 0u, kInitialLarge);
    ASSERT_NE(tracked, nullptr);
    FillPattern(tracked, kInitialLarge, 0x64u);

    MemoryManager::TickFrame();
    SkyMemBucketStats duringInitial{};
    ASSERT_TRUE(MemoryManager::GetTagStats(MemoryTag::Physics, duringInitial));
    EXPECT_GE(duringInitial.liveBytes, before.liveBytes + kInitialLarge);

    tracked = JPH::Reallocate(tracked, kInitialLarge, kGrownLarge);
    ASSERT_NE(tracked, nullptr);
    EXPECT_TRUE(VerifyPattern(tracked, kInitialLarge, 0x64u));

    MemoryManager::TickFrame();
    SkyMemBucketStats duringGrow{};
    ASSERT_TRUE(MemoryManager::GetTagStats(MemoryTag::Physics, duringGrow));
    EXPECT_GE(duringGrow.liveBytes, before.liveBytes + kGrownLarge);

    EXPECT_EQ(JPH::Reallocate(tracked, kGrownLarge, 0u), nullptr);
    ThreadMemoryContext::FlushCurrentThread();
    MemoryManager::TickFrame();

    SkyMemBucketStats after{};
    ASSERT_TRUE(MemoryManager::GetTagStats(MemoryTag::Physics, after));
    EXPECT_EQ(after.liveBytes, before.liveBytes);
#endif
}

TEST(JoltMemoryTest, CustomAlignedAllocateHonorsPowerOfTwoAlignmentsAndTag)
{
    JoltBackend backend;
    ASSERT_TRUE(backend.Init());

    constexpr std::array<size_t, 6> kAlignments = {16u, 32u, 64u, 128u, 256u, 4096u};
    constexpr std::array<size_t, 5> kSizes      = {1u, 17u, 128u, 4096u, 80000u};

    for (size_t a = 0; a < kAlignments.size(); ++a) {
        const size_t align = kAlignments[a];
        for (size_t s = 0; s < kSizes.size(); ++s) {
            const size_t size = kSizes[s];
            void        *ptr  = JPH::AlignedAllocate(size, align);
            ASSERT_NE(ptr, nullptr) << "size=" << size << " align=" << align;
            EXPECT_EQ(reinterpret_cast<uintptr_t>(ptr) % align, 0u) << "size=" << size << " align=" << align;
            const auto seed = static_cast<uint8_t>((a * 13u + s * 7u + 3u) & 0xFFu);
            FillPattern(ptr, size, seed);
            EXPECT_TRUE(VerifyPattern(ptr, size, seed));
            JPH::AlignedFree(ptr);
        }
    }

#if SKY_USE_CUSTOM_MEMORY && SKY_MEMORY_TRACKING
    ThreadMemoryContext::FlushCurrentThread();
    MemoryManager::TickFrame();
    SkyMemBucketStats before{};
    ASSERT_TRUE(MemoryManager::GetTagStats(MemoryTag::Physics, before));

    constexpr size_t kAlignedLarge = 128u * 1024u;
    void            *ptr           = JPH::AlignedAllocate(kAlignedLarge, 4096u);
    ASSERT_NE(ptr, nullptr);
    EXPECT_EQ(reinterpret_cast<uintptr_t>(ptr) % 4096u, 0u);
    FillPattern(ptr, kAlignedLarge, 0x77u);

    MemoryManager::TickFrame();
    SkyMemBucketStats during{};
    ASSERT_TRUE(MemoryManager::GetTagStats(MemoryTag::Physics, during));
    EXPECT_GE(during.liveBytes, before.liveBytes + kAlignedLarge);

    JPH::AlignedFree(ptr);
    ThreadMemoryContext::FlushCurrentThread();
    MemoryManager::TickFrame();

    SkyMemBucketStats after{};
    ASSERT_TRUE(MemoryManager::GetTagStats(MemoryTag::Physics, after));
    EXPECT_EQ(after.liveBytes, before.liveBytes);
#endif
}

#endif // !JPH_DISABLE_CUSTOM_ALLOCATOR

TEST(JoltMemoryTest, TempAllocatorEmptyZeroNullAndObservabilityDefaults)
{
    SkyJoltTempAllocator temp;
    JPH::TempAllocator  &base = temp;

    EXPECT_TRUE(temp.IsEmpty());
    EXPECT_EQ(temp.GetCurrentUsage(), 0u);
    EXPECT_EQ(temp.GetPeakUsage(), 0u);
    EXPECT_EQ(temp.GetRetainedChunkCount(), 0u);
    EXPECT_EQ(temp.GetActiveOversizeCount(), 0u);

    EXPECT_EQ(base.Allocate(0u), nullptr);
    base.Free(nullptr, 0u);

    EXPECT_TRUE(temp.IsEmpty());
    EXPECT_EQ(temp.GetCurrentUsage(), 0u);
    EXPECT_EQ(temp.GetPeakUsage(), 0u);
    EXPECT_EQ(temp.GetRetainedChunkCount(), 0u);
    EXPECT_EQ(temp.GetActiveOversizeCount(), 0u);

    temp.ReleaseUnusedChunks();
    EXPECT_EQ(temp.GetRetainedChunkCount(), 0u);
}

TEST(JoltMemoryTest, TempAllocatorAlignmentAndStrictLifoByteIntegrity)
{
    SkyJoltTempAllocator temp;

    struct Block {
        void    *ptr;
        JPH::uint size;
        uint8_t  seed;
    };

    constexpr std::array<JPH::uint, 12> kOddSizes = {1u, 7u, 13u, 33u, 129u, 1025u, 4093u, 17u, 63u, 65u, 255u, 513u};
    std::vector<Block>                  stack;
    stack.reserve(kOddSizes.size());

    size_t cumulativeRequested = 0u;
    for (size_t i = 0; i < kOddSizes.size(); ++i) {
        const JPH::uint sz  = kOddSizes[i];
        void           *ptr = temp.Allocate(sz);
        ASSERT_NE(ptr, nullptr) << "index=" << i << " size=" << sz;
        EXPECT_EQ(reinterpret_cast<uintptr_t>(ptr) % static_cast<size_t>(JPH_RVECTOR_ALIGNMENT), 0u) << "index=" << i;

        const auto seed = static_cast<uint8_t>(i * 19u + 5u);
        FillPattern(ptr, sz, seed);
        stack.push_back(Block{ptr, sz, seed});
        cumulativeRequested += sz;

        EXPECT_FALSE(temp.IsEmpty());
        EXPECT_GE(temp.GetCurrentUsage(), cumulativeRequested);
        EXPECT_GE(temp.GetPeakUsage(), temp.GetCurrentUsage());
        EXPECT_EQ(temp.GetActiveOversizeCount(), 0u);
    }

    // Pop in strict LIFO order while checking that earlier blocks were never overwritten.
    while (!stack.empty()) {
        const Block top = stack.back();
        stack.pop_back();
        EXPECT_TRUE(VerifyPattern(top.ptr, top.size, top.seed)) << "size=" << top.size;
        temp.Free(top.ptr, top.size);
    }

    EXPECT_TRUE(temp.IsEmpty());
    EXPECT_EQ(temp.GetCurrentUsage(), 0u);
    EXPECT_GE(temp.GetPeakUsage(), cumulativeRequested);

    temp.ReleaseUnusedChunks();
    EXPECT_EQ(temp.GetRetainedChunkCount(), 0u);
}

TEST(JoltMemoryTest, TempAllocatorMultiChunkSpillBoundedWarmRetentionAndRelease)
{
    SkyJoltTempAllocator temp;

    struct Block {
        void    *ptr;
        JPH::uint size;
        uint8_t  seed;
    };

    // 28 x 8 KiB = 224 KiB spans at least 4 x 64 KiB chunks.
    constexpr uint32_t kBlockCount = 28u;
    constexpr JPH::uint kBlockSize = 8192u;
    std::vector<Block>  blocks;
    blocks.reserve(kBlockCount);

    for (uint32_t i = 0; i < kBlockCount; ++i) {
        void *ptr = temp.Allocate(kBlockSize);
        ASSERT_NE(ptr, nullptr) << "block=" << i;
        EXPECT_EQ(reinterpret_cast<uintptr_t>(ptr) % static_cast<size_t>(JPH_RVECTOR_ALIGNMENT), 0u);
        const auto seed = static_cast<uint8_t>(i + 1u);
        FillPattern(ptr, kBlockSize, seed);
        blocks.push_back(Block{ptr, kBlockSize, seed});
    }

    const size_t totalBytes = static_cast<size_t>(kBlockCount) * static_cast<size_t>(kBlockSize);
    EXPECT_FALSE(temp.IsEmpty());
    EXPECT_GE(temp.GetCurrentUsage(), totalBytes);
    EXPECT_GE(temp.GetPeakUsage(), totalBytes);
    EXPECT_EQ(temp.GetActiveOversizeCount(), 0u);

    // Pop most blocks to retreat across multiple chunks; verify retained spare count stays bounded.
    while (blocks.size() > 2u) {
        const Block top = blocks.back();
        blocks.pop_back();
        EXPECT_TRUE(VerifyPattern(top.ptr, top.size, top.seed));
        temp.Free(top.ptr, top.size);
    }
    EXPECT_FALSE(temp.IsEmpty());

    // Releasing unused chunks while non-empty must preserve remaining live blocks.
    temp.ReleaseUnusedChunks();
    while (!blocks.empty()) {
        const Block top = blocks.back();
        blocks.pop_back();
        EXPECT_TRUE(VerifyPattern(top.ptr, top.size, top.seed));
        temp.Free(top.ptr, top.size);
    }

    EXPECT_TRUE(temp.IsEmpty());
    EXPECT_EQ(temp.GetCurrentUsage(), 0u);
    EXPECT_GE(temp.GetPeakUsage(), totalBytes);
    EXPECT_LE(temp.GetRetainedChunkCount(), 2u);

    // Repeat a multi-chunk spill + full unwind without mid-flight ReleaseUnusedChunks to verify warm retention.
    for (uint32_t i = 0; i < kBlockCount; ++i) {
        void *ptr = temp.Allocate(kBlockSize);
        ASSERT_NE(ptr, nullptr);
        FillPattern(ptr, kBlockSize, static_cast<uint8_t>(i + 0x40u));
        blocks.push_back(Block{ptr, kBlockSize, static_cast<uint8_t>(i + 0x40u)});
    }
    while (!blocks.empty()) {
        const Block top = blocks.back();
        blocks.pop_back();
        EXPECT_TRUE(VerifyPattern(top.ptr, top.size, top.seed));
        temp.Free(top.ptr, top.size);
    }

    EXPECT_TRUE(temp.IsEmpty());
    EXPECT_EQ(temp.GetCurrentUsage(), 0u);
    EXPECT_GE(temp.GetRetainedChunkCount(), 1u);
    EXPECT_LE(temp.GetRetainedChunkCount(), 2u);

    temp.ReleaseUnusedChunks();
    EXPECT_EQ(temp.GetRetainedChunkCount(), 0u);
}

TEST(JoltMemoryTest, TempAllocatorInterleavedOversizeLifoAndPhysicsAttribution)
{
    SkyJoltTempAllocator temp;

#if SKY_USE_CUSTOM_MEMORY && SKY_MEMORY_TRACKING
    ThreadMemoryContext::FlushCurrentThread();
    MemoryManager::TickFrame();
    SkyMemBucketStats physBefore{};
    ASSERT_TRUE(MemoryManager::GetTagStats(MemoryTag::Physics, physBefore));
#endif

    constexpr JPH::uint kSizeA = 1024u;
    constexpr JPH::uint kSizeB = 96u * 1024u;
    constexpr JPH::uint kSizeC = 4096u;
    constexpr JPH::uint kSizeD = 256u * 1024u;
    constexpr JPH::uint kSizeE = 60000u;
    constexpr JPH::uint kSizeF = 65537u;

    void *ptrA = temp.Allocate(kSizeA);
    ASSERT_NE(ptrA, nullptr);
    EXPECT_EQ(reinterpret_cast<uintptr_t>(ptrA) % static_cast<size_t>(JPH_RVECTOR_ALIGNMENT), 0u);
    EXPECT_EQ(temp.GetActiveOversizeCount(), 0u);
    FillPattern(ptrA, kSizeA, 0xA1u);

    void *ptrB = temp.Allocate(kSizeB);
    ASSERT_NE(ptrB, nullptr);
    EXPECT_EQ(reinterpret_cast<uintptr_t>(ptrB) % static_cast<size_t>(JPH_RVECTOR_ALIGNMENT), 0u);
    EXPECT_EQ(temp.GetActiveOversizeCount(), 1u);
    FillPattern(ptrB, kSizeB, 0xB2u);

    void *ptrC = temp.Allocate(kSizeC);
    ASSERT_NE(ptrC, nullptr);
    EXPECT_EQ(reinterpret_cast<uintptr_t>(ptrC) % static_cast<size_t>(JPH_RVECTOR_ALIGNMENT), 0u);
    EXPECT_EQ(temp.GetActiveOversizeCount(), 1u);
    FillPattern(ptrC, kSizeC, 0xC3u);

    void *ptrD = temp.Allocate(kSizeD);
    ASSERT_NE(ptrD, nullptr);
    EXPECT_EQ(reinterpret_cast<uintptr_t>(ptrD) % static_cast<size_t>(JPH_RVECTOR_ALIGNMENT), 0u);
    EXPECT_EQ(temp.GetActiveOversizeCount(), 2u);
    FillPattern(ptrD, kSizeD, 0xD4u);

    void *ptrE = temp.Allocate(kSizeE);
    ASSERT_NE(ptrE, nullptr);
    EXPECT_EQ(reinterpret_cast<uintptr_t>(ptrE) % static_cast<size_t>(JPH_RVECTOR_ALIGNMENT), 0u);
    EXPECT_EQ(temp.GetActiveOversizeCount(), 2u);
    FillPattern(ptrE, kSizeE, 0xE5u);

    void *ptrF = temp.Allocate(kSizeF);
    ASSERT_NE(ptrF, nullptr);
    EXPECT_EQ(reinterpret_cast<uintptr_t>(ptrF) % static_cast<size_t>(JPH_RVECTOR_ALIGNMENT), 0u);
    EXPECT_EQ(temp.GetActiveOversizeCount(), 3u);
    FillPattern(ptrF, kSizeF, 0xF6u);

    const size_t totalBytes = static_cast<size_t>(kSizeA) + kSizeB + kSizeC + kSizeD + kSizeE + kSizeF;
    EXPECT_GE(temp.GetCurrentUsage(), totalBytes);

#if SKY_USE_CUSTOM_MEMORY && SKY_MEMORY_TRACKING
    MemoryManager::TickFrame();
    SkyMemBucketStats physDuring{};
    ASSERT_TRUE(MemoryManager::GetTagStats(MemoryTag::Physics, physDuring));
    EXPECT_GE(physDuring.liveBytes, physBefore.liveBytes + kSizeB + kSizeD + kSizeF);
#endif

    EXPECT_TRUE(VerifyPattern(ptrF, kSizeF, 0xF6u));
    temp.Free(ptrF, kSizeF);
    EXPECT_EQ(temp.GetActiveOversizeCount(), 2u);

    EXPECT_TRUE(VerifyPattern(ptrE, kSizeE, 0xE5u));
    temp.Free(ptrE, kSizeE);
    EXPECT_EQ(temp.GetActiveOversizeCount(), 2u);

    EXPECT_TRUE(VerifyPattern(ptrD, kSizeD, 0xD4u));
    temp.Free(ptrD, kSizeD);
    EXPECT_EQ(temp.GetActiveOversizeCount(), 1u);

    EXPECT_TRUE(VerifyPattern(ptrC, kSizeC, 0xC3u));
    temp.Free(ptrC, kSizeC);
    EXPECT_EQ(temp.GetActiveOversizeCount(), 1u);

    EXPECT_TRUE(VerifyPattern(ptrB, kSizeB, 0xB2u));
    temp.Free(ptrB, kSizeB);
    EXPECT_EQ(temp.GetActiveOversizeCount(), 0u);

    EXPECT_TRUE(VerifyPattern(ptrA, kSizeA, 0xA1u));
    temp.Free(ptrA, kSizeA);

    EXPECT_TRUE(temp.IsEmpty());
    EXPECT_EQ(temp.GetCurrentUsage(), 0u);
    EXPECT_EQ(temp.GetActiveOversizeCount(), 0u);

    // Re-allocate after pop to validate ASan unpoisoning on reused warm chunk memory.
    void *reusePtr = temp.Allocate(2048u);
    ASSERT_NE(reusePtr, nullptr);
    FillPattern(reusePtr, 2048u, 0x88u);
    EXPECT_TRUE(VerifyPattern(reusePtr, 2048u, 0x88u));
    temp.Free(reusePtr, 2048u);

    temp.ReleaseUnusedChunks();
    EXPECT_EQ(temp.GetRetainedChunkCount(), 0u);

#if SKY_USE_CUSTOM_MEMORY && SKY_MEMORY_TRACKING
    ThreadMemoryContext::FlushCurrentThread();
    MemoryManager::TickFrame();
    SkyMemBucketStats physAfter{};
    ASSERT_TRUE(MemoryManager::GetTagStats(MemoryTag::Physics, physAfter));
    EXPECT_EQ(physAfter.liveBytes, physBefore.liveBytes);
#endif
}

TEST(JoltMemoryTest, TempAllocatorCrossThreadLifoHandoff)
{
    SkyJoltTempAllocator temp;

    struct HandoffBlocks {
        void     *ptrA = nullptr;
        void     *ptrB = nullptr;
        void     *ptrC = nullptr;
        JPH::uint sizeA = 4096u;
        JPH::uint sizeB = 128u * 1024u;
        JPH::uint sizeC = 8192u;
    };

    std::promise<HandoffBlocks> t1ToT2;
    std::future<HandoffBlocks>  f1ToT2 = t1ToT2.get_future();

    std::promise<HandoffBlocks> t2ToT3;
    std::future<HandoffBlocks>  f2ToT3 = t2ToT3.get_future();

    std::thread worker1([&]() {
        HandoffBlocks b;
        b.ptrA = temp.Allocate(b.sizeA);
        b.ptrB = temp.Allocate(b.sizeB);
        b.ptrC = temp.Allocate(b.sizeC);
        ASSERT_NE(b.ptrA, nullptr);
        ASSERT_NE(b.ptrB, nullptr);
        ASSERT_NE(b.ptrC, nullptr);
        FillPattern(b.ptrA, b.sizeA, 0x1Au);
        FillPattern(b.ptrB, b.sizeB, 0x2Bu);
        FillPattern(b.ptrC, b.sizeC, 0x3Cu);
        ThreadMemoryContext::FlushCurrentThread();
        t1ToT2.set_value(b);
    });

    std::thread worker2([&]() {
        const HandoffBlocks b = f1ToT2.get();

        // Push nested standard + oversize blocks on thread 2, pop them, then unwind C from thread 1.
        constexpr JPH::uint kSizeD = 2048u;
        constexpr JPH::uint kSizeE = 96u * 1024u;
        void               *ptrD   = temp.Allocate(kSizeD);
        void               *ptrE   = temp.Allocate(kSizeE);
        ASSERT_NE(ptrD, nullptr);
        ASSERT_NE(ptrE, nullptr);
        EXPECT_EQ(temp.GetActiveOversizeCount(), 2u);
        FillPattern(ptrD, kSizeD, 0x4Du);
        FillPattern(ptrE, kSizeE, 0x5Eu);

        EXPECT_TRUE(VerifyPattern(ptrE, kSizeE, 0x5Eu));
        temp.Free(ptrE, kSizeE);
        EXPECT_EQ(temp.GetActiveOversizeCount(), 1u);

        EXPECT_TRUE(VerifyPattern(ptrD, kSizeD, 0x4Du));
        temp.Free(ptrD, kSizeD);

        EXPECT_TRUE(VerifyPattern(b.ptrC, b.sizeC, 0x3Cu));
        temp.Free(b.ptrC, b.sizeC);
        ThreadMemoryContext::FlushCurrentThread();
        t2ToT3.set_value(b);
    });

    std::thread worker3([&]() {
        const HandoffBlocks b = f2ToT3.get();
        EXPECT_TRUE(VerifyPattern(b.ptrB, b.sizeB, 0x2Bu));
        temp.Free(b.ptrB, b.sizeB);
        EXPECT_EQ(temp.GetActiveOversizeCount(), 0u);

        EXPECT_TRUE(VerifyPattern(b.ptrA, b.sizeA, 0x1Au));
        temp.Free(b.ptrA, b.sizeA);
        ThreadMemoryContext::FlushCurrentThread();
    });

    worker1.join();
    worker2.join();
    worker3.join();

    EXPECT_TRUE(temp.IsEmpty());
    EXPECT_EQ(temp.GetCurrentUsage(), 0u);
    EXPECT_EQ(temp.GetActiveOversizeCount(), 0u);
    temp.ReleaseUnusedChunks();
    EXPECT_EQ(temp.GetRetainedChunkCount(), 0u);
}

TEST(JoltMemoryTest, JoltWorldSteadyStateStepBoundedMemoryAndPhysicsAttribution)
{
    JoltBackend backend;
    ASSERT_TRUE(backend.Init());

#if SKY_USE_CUSTOM_MEMORY && SKY_MEMORY_TRACKING
    ThreadMemoryContext::FlushCurrentThread();
    MemoryManager::TickFrame();
    SkyMemBucketStats physBeforeWorld{};
    ASSERT_TRUE(MemoryManager::GetTagStats(MemoryTag::Physics, physBeforeWorld));
#endif

    PhysicsWorldDesc desc;
    desc.workerCount = 2u;
    IPhysicsWorld *world = backend.CreateWorld(desc);
    ASSERT_NE(world, nullptr);

    ASSERT_TRUE(IsValid(world->CreateBody(MakeGroundBody())));

    std::vector<PhysicsObjectId> bodies;
    bodies.reserve(16u);
    for (uint32_t i = 0; i < 16u; ++i) {
        const float   x  = static_cast<float>(i % 4u) * 1.2f - 1.8f;
        const float   y  = 1.0f + static_cast<float>(i / 4u) * 1.1f;
        const float   z  = static_cast<float>((i / 4u) % 2u) * 0.8f - 0.4f;
        const auto    id = world->CreateBody(MakeDynamicBody(Vector3(x, y, z), (i % 2u) == 0u));
        ASSERT_TRUE(IsValid(id));
        bodies.push_back(id);
    }

    std::vector<PhysicsEvent> events;
    events.reserve(128u);

    // Warmup so broadphase, contact caches, and SkyJoltTempAllocator reach steady state.
    for (int step = 0; step < 60; ++step) {
        ASSERT_TRUE(world->Step(1.f / 60.f));
        events.clear();
        world->DrainEvents(events);
    }

    ThreadMemoryContext::FlushCurrentThread();
    MemoryManager::TickFrame();

#if SKY_USE_CUSTOM_MEMORY
    const SkyMemGlobalStats globalBefore = MemoryManager::GetGlobalStats(true);
    #if SKY_MEMORY_TRACKING
    SkyMemBucketStats physWarm{};
    ASSERT_TRUE(MemoryManager::GetTagStats(MemoryTag::Physics, physWarm));
    EXPECT_GT(physWarm.allocCount, physBeforeWorld.allocCount);
    EXPECT_GT(physWarm.liveBytes, physBeforeWorld.liveBytes);
    #endif
#endif

    // Steady-state loop with active collisions and periodic impulses.
    for (int step = 0; step < 100; ++step) {
        if ((step % 25) == 0) {
            const PhysicsObjectId target = bodies[static_cast<size_t>(step / 25) % bodies.size()];
            world->Wake(target);
            world->ApplyImpulse(target, Vector3(0.f, 3.0f, 0.f), Vector3(0.f, 0.f, 0.f));
        }
        ASSERT_TRUE(world->Step(1.f / 60.f));
        events.clear();
        world->DrainEvents(events);
    }

    ThreadMemoryContext::FlushCurrentThread();
    MemoryManager::TickFrame();

#if SKY_USE_CUSTOM_MEMORY
    const SkyMemGlobalStats globalAfter = MemoryManager::GetGlobalStats(true);
    EXPECT_LE(globalAfter.chunkPoolInUseBytes, globalBefore.chunkPoolInUseBytes + 256u * 1024u);
    EXPECT_LE(globalAfter.largeLiveBytes, globalBefore.largeLiveBytes + 256u * 1024u);
    #if SKY_MEMORY_TRACKING
    SkyMemBucketStats physAfterSteady{};
    ASSERT_TRUE(MemoryManager::GetTagStats(MemoryTag::Physics, physAfterSteady));
    EXPECT_LE(physAfterSteady.liveBytes, physWarm.liveBytes + 512u * 1024u);
    #endif
#endif

    backend.DestroyWorld(world);

#if SKY_USE_CUSTOM_MEMORY && SKY_MEMORY_TRACKING
    ThreadMemoryContext::FlushCurrentThread();
    MemoryManager::TickFrame();
    SkyMemBucketStats physAfterDestroy{};
    ASSERT_TRUE(MemoryManager::GetTagStats(MemoryTag::Physics, physAfterDestroy));
    EXPECT_LT(physAfterDestroy.liveBytes, physWarm.liveBytes);
#endif
}
