//
// Created on 2026/12/26.
//

#include <DetourAlloc.h>
#include <Recast.h>
#include <RecastAlloc.h>

#include <core/async/Task.h>
#include <core/memory/Memory.h>
#include <core/memory/ScratchArena.h>
#include <framework/compression/Compressor.h>
#include <framework/world/World.h>
#include <navigation/INavCrowd.h>
#include <navigation/NaviMeshFactory.h>
#include <navigation/NavigationSystem.h>
#include <recast/RecastMemory.h>
#include <recast/RecastNavCrowd.h>
#include <recast/RecastNaviMesh.h>
#include <recast/RecastNaviMeshGenerator.h>
#include <recast/RecastQueryFilter.h>
#include <recast/RecastTileGenerator.h>

#include <gtest/gtest.h>

#include <array>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <future>
#include <latch>
#include <memory>
#include <span>
#include <string>
#include <thread>
#include <utility>
#include <vector>

using namespace sky;
using namespace sky::ai;

namespace {

    uint8_t PatternByte(size_t index, uint8_t seed) noexcept
    {
        return static_cast<uint8_t>((index * 29u + static_cast<size_t>(seed) * 13u + 0x3Cu) & 0xFFu);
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

    class RecastMemCopyCompressor final : public ICompressor {
    public:
        uint32_t CompressBound(uint32_t size) override
        {
            return size;
        }

        CompressResult Compress(const std::span<const uint8_t> &input,
                                const std::span<uint8_t>       &output,
                                uint32_t) override
        {
            if (input.size() > output.size()) {
                return {false, 0u};
            }
            if (!input.empty()) {
                std::memcpy(output.data(), input.data(), input.size());
            }
            return {true, static_cast<uint32_t>(input.size())};
        }

        CompressResult DeCompress(const std::span<const uint8_t> &input,
                                  const std::span<uint8_t>       &output,
                                  uint32_t                        flags) override
        {
            return Compress(input, output, flags);
        }
    };

    class RecastMemFactory final : public NaviMeshFactory::Impl {
    public:
        NaviMesh *CreateNaviMesh() override
        {
            return new RecastNaviMesh();
        }

        NaviMeshGenerator *CreateGenerator() override
        {
            return new RecastNaviMeshGenerator();
        }

        NaviQueryFilter *CreateQueryFilter() override
        {
            return new RecastQueryFilter();
        }

        INavCrowd *CreateCrowd() override
        {
            return new RecastNavCrowd();
        }
    };

    class RecastMemPlaneProvider final : public INaviGeometryProvider {
    public:
        bool Collect(const AABB &, INaviGeometrySink &sink) override
        {
            const std::array<Vector3, 4> vertices = {
                Vector3(-20.f, 0.f, -10.f),
                Vector3(20.f, 0.f, -10.f),
                Vector3(20.f, 0.f, 10.f),
                Vector3(-20.f, 0.f, 10.f),
            };
            const std::array<uint32_t, 6> indices = {0u, 2u, 1u, 0u, 3u, 2u};
            sink.AddTriangles(vertices.data(), static_cast<uint32_t>(vertices.size()), indices.data(), static_cast<uint32_t>(indices.size()));
            return true;
        }
    };

    struct ScopedRecastServices {
        ScopedRecastServices()
        {
            CompressionManager::Get()->SetEnabled(CompressionMethod::LZ4, true);
            CompressionManager::Get()->Register(CompressionMethod::LZ4, new RecastMemCopyCompressor());
            NaviMeshFactory::Get()->Register(new RecastMemFactory());
        }

        ~ScopedRecastServices()
        {
            TaskExecutor::Get()->WaitForAll();
            NaviMeshFactory::Get()->UnRegister();
            CompressionManager::Get()->UnRegister(CompressionMethod::LZ4);
            CompressionManager::Get()->SetEnabled(CompressionMethod::LZ4, true);
        }

        ScopedRecastServices(const ScopedRecastServices &)            = delete;
        ScopedRecastServices &operator=(const ScopedRecastServices &) = delete;
    };

} // namespace

TEST(RecastMemoryTest, EnsureHooksInstalledIsIdempotentAndThreadSafe)
{
    constexpr uint32_t      kThreadCount = 8u;
    std::latch              start(1);
    std::atomic<uint32_t>   failures{0u};
    std::vector<std::thread> workers;
    workers.reserve(kThreadCount);

    for (uint32_t t = 0; t < kThreadCount; ++t) {
        workers.emplace_back([&, t]() {
            start.wait();
            for (uint32_t iter = 0; iter < 64u; ++iter) {
                EnsureRecastMemoryHooksInstalled();

                const size_t sz    = (iter % 4u == 0u) ? 72u * 1024u : (64u + iter * 17u);
                const auto   rcHint = (iter % 2u == 0u) ? RC_ALLOC_PERM : RC_ALLOC_TEMP;
                const auto   dtHint = (iter % 2u == 0u) ? DT_ALLOC_PERM : DT_ALLOC_TEMP;

                void *rcPtr = rcAlloc(sz, rcHint);
                void *dtPtr = dtAlloc(sz, dtHint);
                if (rcPtr == nullptr || dtPtr == nullptr) {
                    failures.fetch_add(1u, std::memory_order_relaxed);
                    rcFree(rcPtr);
                    dtFree(dtPtr);
                    continue;
                }

                const auto seedRc = static_cast<uint8_t>((t * 11u + iter) & 0xFFu);
                const auto seedDt = static_cast<uint8_t>((t * 23u + iter + 1u) & 0xFFu);
                FillPattern(rcPtr, sz, seedRc);
                FillPattern(dtPtr, sz, seedDt);
                if (!VerifyPattern(rcPtr, sz, seedRc) || !VerifyPattern(dtPtr, sz, seedDt)) {
                    failures.fetch_add(1u, std::memory_order_relaxed);
                }

                rcFree(rcPtr);
                dtFree(dtPtr);
            }
            ThreadMemoryContext::FlushCurrentThread();
        });
    }

    start.count_down();
    for (auto &w : workers) {
        w.join();
    }

    EnsureRecastMemoryHooksInstalled();
    EXPECT_EQ(failures.load(std::memory_order_relaxed), 0u);
}

TEST(RecastMemoryTest, RcAllocAndDtAllocBoundariesAndDataIntegrity)
{
    EnsureRecastMemoryHooksInstalled();

    rcFree(nullptr);
    dtFree(nullptr);

    // Zero-size requests must be safe to free whether they return nullptr or a minimal block.
    void *rcZeroPerm = rcAlloc(0u, RC_ALLOC_PERM);
    void *rcZeroTemp = rcAlloc(0u, RC_ALLOC_TEMP);
    void *dtZeroPerm = dtAlloc(0u, DT_ALLOC_PERM);
    void *dtZeroTemp = dtAlloc(0u, DT_ALLOC_TEMP);
    rcFree(rcZeroPerm);
    rcFree(rcZeroTemp);
    dtFree(dtZeroPerm);
    dtFree(dtZeroTemp);

    constexpr std::array<size_t, 8> kSizes = {1u, 15u, 64u, 512u, 4096u, 32768u, 65536u, 131072u};
    for (size_t i = 0; i < kSizes.size(); ++i) {
        const size_t size = kSizes[i];
        const auto   seed = static_cast<uint8_t>(i * 19u + 7u);

        void *rp = rcAlloc(size, RC_ALLOC_PERM);
        void *rt = rcAlloc(size, RC_ALLOC_TEMP);
        void *dp = dtAlloc(size, DT_ALLOC_PERM);
        void *dt = dtAlloc(size, DT_ALLOC_TEMP);
        ASSERT_NE(rp, nullptr) << "rcAlloc PERM size=" << size;
        ASSERT_NE(rt, nullptr) << "rcAlloc TEMP size=" << size;
        ASSERT_NE(dp, nullptr) << "dtAlloc PERM size=" << size;
        ASSERT_NE(dt, nullptr) << "dtAlloc TEMP size=" << size;

        EXPECT_EQ(reinterpret_cast<uintptr_t>(rp) % alignof(void *), 0u);
        EXPECT_EQ(reinterpret_cast<uintptr_t>(rt) % alignof(void *), 0u);
        EXPECT_EQ(reinterpret_cast<uintptr_t>(dp) % alignof(void *), 0u);
        EXPECT_EQ(reinterpret_cast<uintptr_t>(dt) % alignof(void *), 0u);

        FillPattern(rp, size, seed);
        FillPattern(rt, size, static_cast<uint8_t>(seed + 1u));
        FillPattern(dp, size, static_cast<uint8_t>(seed + 2u));
        FillPattern(dt, size, static_cast<uint8_t>(seed + 3u));

        EXPECT_TRUE(VerifyPattern(rp, size, seed));
        EXPECT_TRUE(VerifyPattern(rt, size, static_cast<uint8_t>(seed + 1u)));
        EXPECT_TRUE(VerifyPattern(dp, size, static_cast<uint8_t>(seed + 2u)));
        EXPECT_TRUE(VerifyPattern(dt, size, static_cast<uint8_t>(seed + 3u)));

        rcFree(rp);
        rcFree(rt);
        dtFree(dp);
        dtFree(dt);
    }

    // Exercise Recast's built-in rcTempVector / rcPermVector growth through rcAlloc/rcFree.
    rcTempVector<uint32_t> tempVec;
    rcPermVector<uint32_t> permVec;
    for (uint32_t i = 0; i < 4096u; ++i) {
        tempVec.push_back(i * 3u + 1u);
        permVec.push_back(i * 5u + 2u);
    }
    ASSERT_EQ(tempVec.size(), 4096);
    ASSERT_EQ(permVec.size(), 4096);
    EXPECT_EQ(tempVec[4095], 4095u * 3u + 1u);
    EXPECT_EQ(permVec[4095], 4095u * 5u + 2u);
}

TEST(RecastMemoryTest, RcAndDtLargeAllocationsAttributeToNavigationTagAndCrossThreadDebit)
{
    EnsureRecastMemoryHooksInstalled();

    // Large blocks (> 32 KiB) bypass TLS slab batching so live byte attribution is deterministic.
    constexpr size_t kLargeBytes = 128u * 1024u;

#if SKY_USE_CUSTOM_MEMORY && SKY_MEMORY_TRACKING
    ThreadMemoryContext::FlushCurrentThread();
    MemoryManager::TickFrame();
    SkyMemBucketStats navBefore{};
    ASSERT_TRUE(MemoryManager::GetTagStats(MemoryTag::Navigation, navBefore));
#endif

    void *rcPerm = rcAlloc(kLargeBytes, RC_ALLOC_PERM);
    void *rcTemp = rcAlloc(kLargeBytes, RC_ALLOC_TEMP);
    ASSERT_NE(rcPerm, nullptr);
    ASSERT_NE(rcTemp, nullptr);
    FillPattern(rcPerm, kLargeBytes, 0x11u);
    FillPattern(rcTemp, kLargeBytes, 0x22u);

#if SKY_USE_CUSTOM_MEMORY && SKY_MEMORY_TRACKING
    MemoryManager::TickFrame();
    SkyMemBucketStats navAfterRc{};
    ASSERT_TRUE(MemoryManager::GetTagStats(MemoryTag::Navigation, navAfterRc));
    EXPECT_GE(navAfterRc.liveBytes, navBefore.liveBytes + 2u * kLargeBytes);
    EXPECT_GE(navAfterRc.allocCount, navBefore.allocCount + 2u);
#endif

    void *dtPerm = dtAlloc(kLargeBytes, DT_ALLOC_PERM);
    void *dtTemp = dtAlloc(kLargeBytes, DT_ALLOC_TEMP);
    ASSERT_NE(dtPerm, nullptr);
    ASSERT_NE(dtTemp, nullptr);
    FillPattern(dtPerm, kLargeBytes, 0x33u);
    FillPattern(dtTemp, kLargeBytes, 0x44u);

#if SKY_USE_CUSTOM_MEMORY && SKY_MEMORY_TRACKING
    MemoryManager::TickFrame();
    SkyMemBucketStats navAfterDt{};
    ASSERT_TRUE(MemoryManager::GetTagStats(MemoryTag::Navigation, navAfterDt));
    EXPECT_GE(navAfterDt.liveBytes, navBefore.liveBytes + 4u * kLargeBytes);
    EXPECT_GE(navAfterDt.allocCount, navBefore.allocCount + 4u);
#endif

    EXPECT_TRUE(VerifyPattern(rcPerm, kLargeBytes, 0x11u));
    EXPECT_TRUE(VerifyPattern(rcTemp, kLargeBytes, 0x22u));
    EXPECT_TRUE(VerifyPattern(dtPerm, kLargeBytes, 0x33u));
    EXPECT_TRUE(VerifyPattern(dtTemp, kLargeBytes, 0x44u));

    rcFree(rcPerm);
    rcFree(rcTemp);
    dtFree(dtPerm);
    dtFree(dtTemp);

#if SKY_USE_CUSTOM_MEMORY && SKY_MEMORY_TRACKING
    ThreadMemoryContext::FlushCurrentThread();
    MemoryManager::TickFrame();
    SkyMemBucketStats navAfterFree{};
    ASSERT_TRUE(MemoryManager::GetTagStats(MemoryTag::Navigation, navAfterFree));
    EXPECT_EQ(navAfterFree.liveBytes, navBefore.liveBytes);
    EXPECT_GE(navAfterFree.freeCount, navBefore.freeCount + 4u);
#endif

    // Cross-thread allocation/free handoff must preserve Navigation tag attribution.
    std::promise<std::pair<void *, void *>> handoffPromise;
    auto                                    handoffFuture = handoffPromise.get_future();
    std::thread                             allocatorThread([&]() {
        void *rcRemote = rcAlloc(kLargeBytes, RC_ALLOC_PERM);
        void *dtRemote = dtAlloc(kLargeBytes, DT_ALLOC_PERM);
        if (rcRemote != nullptr) {
            FillPattern(rcRemote, kLargeBytes, 0x55u);
        }
        if (dtRemote != nullptr) {
            FillPattern(dtRemote, kLargeBytes, 0x66u);
        }
        ThreadMemoryContext::FlushCurrentThread();
        handoffPromise.set_value({rcRemote, dtRemote});
    });

    const auto [rcRemote, dtRemote] = handoffFuture.get();
    allocatorThread.join();
    ASSERT_NE(rcRemote, nullptr);
    ASSERT_NE(dtRemote, nullptr);

#if SKY_USE_CUSTOM_MEMORY && SKY_MEMORY_TRACKING
    MemoryManager::TickFrame();
    SkyMemBucketStats navRemoteLive{};
    ASSERT_TRUE(MemoryManager::GetTagStats(MemoryTag::Navigation, navRemoteLive));
    EXPECT_GE(navRemoteLive.liveBytes, navBefore.liveBytes + 2u * kLargeBytes);
#endif

    EXPECT_TRUE(VerifyPattern(rcRemote, kLargeBytes, 0x55u));
    EXPECT_TRUE(VerifyPattern(dtRemote, kLargeBytes, 0x66u));
    rcFree(rcRemote);
    dtFree(dtRemote);

#if SKY_USE_CUSTOM_MEMORY && SKY_MEMORY_TRACKING
    ThreadMemoryContext::FlushCurrentThread();
    MemoryManager::TickFrame();
    SkyMemBucketStats navRemoteFinal{};
    ASSERT_TRUE(MemoryManager::GetTagStats(MemoryTag::Navigation, navRemoteFinal));
    EXPECT_EQ(navRemoteFinal.liveBytes, navBefore.liveBytes);
#endif
}

TEST(RecastMemoryTest, SubsystemConstructorsInstallHooksAndRunBuildQueryCrowdWithoutModule)
{
    // Direct construction of Recast types must work without loading RecastModule.
    {
        CounterPtr<RecastNaviMesh>          standaloneMesh      = new RecastNaviMesh();
        CounterPtr<RecastNaviMeshGenerator> standaloneGenerator = new RecastNaviMeshGenerator();
        RecastNavCrowd                      standaloneCrowd;

        rcConfig tileCfg{};
        tileCfg.cs       = 0.25f;
        tileCfg.ch       = 0.2f;
        tileCfg.tileSize = 32;
        tileCfg.width    = 32;
        tileCfg.height   = 32;
        RecastTileBuildParam           tileParam{{0, 0}};
        CounterPtr<RecastTileGenerator> standaloneTile = new RecastTileGenerator(tileCfg, tileParam);

        EXPECT_FALSE(standaloneCrowd.IsInitialized());
        EXPECT_FALSE(standaloneTile->HasSucceeded());
        EXPECT_FALSE(standaloneGenerator->HasSucceeded());
        EXPECT_NE(standaloneMesh.Get(), nullptr);
    }

    ScopedRecastServices services;

#if SKY_USE_CUSTOM_MEMORY && SKY_MEMORY_TRACKING
    ThreadMemoryContext::FlushCurrentThread();
    MemoryManager::TickFrame();
    SkyMemBucketStats navBefore{};
    ASSERT_TRUE(MemoryManager::GetTagStats(MemoryTag::Navigation, navBefore));
#endif

    WorldPtr                 world = World::CreateWorld();
    auto                     nav   = std::make_unique<NavigationSystem>();
    NavigationSubSystemConfig config;
    config.cellSize    = 0.25f;
    config.cellHeight  = 0.2f;
    config.tileSize    = 10.f;
    config.agentHeight = 1.6f;
    config.agentRadius = 0.3f;
    std::string error;
    ASSERT_TRUE(nav->Init(config, error)) << error;

    NavigationSystem *system = nav.get();
    world->AddSubSystem(Name(INavigationSystem::NAME.data()), nav.release());

    CounterPtr<NaviMesh> mesh = system->GetNaviMesh();
    ASSERT_NE(mesh, nullptr);
    mesh->SetBounds(AABB(Vector3(-20.f, -2.f, -10.f), Vector3(20.f, 4.f, 10.f)));

    RecastMemPlaneProvider provider;
    system->AddGeometryProvider(&provider);

    CounterPtr<NaviMeshGenerator> generator = new RecastNaviMeshGenerator();
    generator->Setup(world);
    generator->StartAsync();
    TaskExecutor::Get()->WaitForAll();
    ASSERT_TRUE(generator->HasSucceeded()) << generator->GetError();

    NaviQueryFilterPtr filter = new RecastQueryFilter();
    NaviPath           path;
    ASSERT_EQ(mesh->QueryPath({-15.f, 1.f, 0.f}, {15.f, 1.f, 0.f}, filter, {}, path), NaviQueryResult::SUCCESS);
    ASSERT_GE(path.points.size(), 2u);

    NaviPointHit nearest;
    ASSERT_EQ(mesh->FindNearestPoint({0.f, 2.f, 0.f}, {5.f, 5.f, 5.f}, filter, nearest), NaviQueryResult::SUCCESS);
    EXPECT_TRUE(nearest.valid);

    NaviRaycastHit rayHit;
    ASSERT_EQ(mesh->Raycast({-10.f, 0.f, 0.f}, {10.f, 0.f, 0.f}, {2.f, 2.f, 2.f}, filter, rayHit), NaviQueryResult::SUCCESS);
    EXPECT_FALSE(rayHit.hit);

    RecastNavCrowd crowd;
    ASSERT_TRUE(crowd.Init(*mesh, 32u, 1.0f));
    ASSERT_TRUE(crowd.IsInitialized());

    NaviCrowdAgentConfig agentCfg;
    agentCfg.radius   = 0.4f;
    agentCfg.height   = 1.6f;
    agentCfg.maxSpeed = 4.0f;

    const NaviCrowdAgentId agentA = crowd.AddAgent({-10.f, 0.f, -2.f}, agentCfg);
    const NaviCrowdAgentId agentB = crowd.AddAgent({10.f, 0.f, 2.f}, agentCfg);
    ASSERT_NE(agentA, INVALID_CROWD_AGENT);
    ASSERT_NE(agentB, INVALID_CROWD_AGENT);
    ASSERT_TRUE(crowd.SetMoveTarget(agentA, {10.f, 0.f, -2.f}));
    ASSERT_TRUE(crowd.SetMoveTarget(agentB, {-10.f, 0.f, 2.f}));

    // Warmup crowd & queries.
    for (int i = 0; i < 15; ++i) {
        crowd.Update(0.05f);
        path.points.clear();
        path.flags.clear();
        ASSERT_EQ(mesh->QueryPath({-15.f, 0.f, 0.f}, {15.f, 0.f, 0.f}, filter, {}, path), NaviQueryResult::SUCCESS);
    }

    ThreadMemoryContext::FlushCurrentThread();
    MemoryManager::TickFrame();

#if SKY_USE_CUSTOM_MEMORY
    const SkyMemGlobalStats globalBefore = MemoryManager::GetGlobalStats(true);
    #if SKY_MEMORY_TRACKING
    SkyMemBucketStats navDuring{};
    ASSERT_TRUE(MemoryManager::GetTagStats(MemoryTag::Navigation, navDuring));
    EXPECT_GT(navDuring.allocCount, navBefore.allocCount);
    EXPECT_GT(navDuring.liveBytes, navBefore.liveBytes);
    #endif
#endif

    // Steady-state query + crowd ticks must not leak or grow OS chunks unboundedly.
    for (int i = 0; i < 100; ++i) {
        crowd.Update(0.05f);
        path.points.clear();
        path.flags.clear();
        ASSERT_EQ(mesh->QueryPath({-14.f, 0.f, 0.f}, {14.f, 0.f, 0.f}, filter, {}, path), NaviQueryResult::SUCCESS);
        ASSERT_EQ(mesh->FindNearestPoint({0.f, 1.f, 0.f}, {3.f, 3.f, 3.f}, filter, nearest), NaviQueryResult::SUCCESS);
    }

    NaviCrowdAgentState stateA;
    NaviCrowdAgentState stateB;
    ASSERT_TRUE(crowd.GetAgentState(agentA, stateA));
    ASSERT_TRUE(crowd.GetAgentState(agentB, stateB));
    EXPECT_GT(stateA.position.x, -5.f);
    EXPECT_LT(stateB.position.x, 5.f);

    ThreadMemoryContext::FlushCurrentThread();
    MemoryManager::TickFrame();

#if SKY_USE_CUSTOM_MEMORY
    const SkyMemGlobalStats globalAfter = MemoryManager::GetGlobalStats(true);
    EXPECT_LE(globalAfter.chunkPoolInUseBytes, globalBefore.chunkPoolInUseBytes + 256u * 1024u);
    EXPECT_LE(globalAfter.largeLiveBytes, globalBefore.largeLiveBytes + 256u * 1024u);
#endif

    crowd.Reset();
    generator = nullptr;
    mesh      = nullptr;
    world     = nullptr;
    TaskExecutor::Get()->WaitForAll();

#if SKY_USE_CUSTOM_MEMORY && SKY_MEMORY_TRACKING
    ThreadMemoryContext::FlushCurrentThread();
    MemoryManager::TickFrame();
    SkyMemBucketStats navAfterCleanup{};
    ASSERT_TRUE(MemoryManager::GetTagStats(MemoryTag::Navigation, navAfterCleanup));
    EXPECT_LT(navAfterCleanup.liveBytes, navDuring.liveBytes);
#endif
}
