#include "RenderThreadSystem.h"
#include "prepare/ScenePrepareScheduler.h"
#include "scene/CpuSceneStore.h"

#include <aurora/renderer/ISceneExtensionSnapshot.h>
#include <aurora/renderer/RenderCommands.h>
#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <thread>
#include <vector>

using namespace sky;
using namespace sky::aurora;

namespace {
    struct TestWeatherSnapshot final : SceneExtensionSnapshot<TestWeatherSnapshot, MakeSceneExtensionTypeId("aurora.test.weather")> {
        float fogDensity = 0.25f;
    };

    struct TestParticleSnapshot final : SceneExtensionSnapshot<TestParticleSnapshot, MakeSceneExtensionTypeId("aurora.test.particle")> {
        uint32_t emitterCount = 8u;
    };
} // namespace

TEST(RenderThreadSystemTest, IdleCoordinatorSleepsWithoutPollingAndWakesOnBackgroundCompletion)
{
    auto created = RenderThreadSystem::Create({.frameWorkers = 2, .backgroundWorkers = 2});
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<RenderThreadSystem>>(created));
    auto &threads = *std::get<std::unique_ptr<RenderThreadSystem>>(created);

    EXPECT_EQ(threads.FrameWorkerCount(), 2u);
    EXPECT_EQ(threads.BackgroundWorkerCount(), 2u);
    EXPECT_EQ(threads.Wakeup().WakeCount(), 0u);

    std::atomic<uint32_t> observedWakeMask{0};
    std::atomic<bool>     waitingStarted{false};
    std::thread           coordinator([&]() {
        waitingStarted.store(true, std::memory_order_release);
        const uint32_t mask = threads.Wakeup().Wait();
        observedWakeMask.store(mask, std::memory_order_release);
    });

    while (!waitingStarted.load(std::memory_order_acquire)) {
        std::this_thread::yield();
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(15));
    EXPECT_EQ(threads.Wakeup().WakeCount(), 0u);
    EXPECT_EQ(observedWakeMask.load(std::memory_order_acquire), 0u);

    std::atomic<uint32_t> bgCompleted{0};
    std::atomic<uint32_t> coordCompleted{0};
    ASSERT_TRUE(threads.SubmitBackgroundJob(
        [&](BackgroundWorkerContext &ctx) {
            ctx.scratchBuffer.resize(64u, 0xABu);
            bgCompleted.fetch_add(1u, std::memory_order_relaxed);
        },
        [&]() { coordCompleted.fetch_add(1u, std::memory_order_relaxed); }));

    coordinator.join();
    EXPECT_TRUE(HasWakeBit(observedWakeMask.load(std::memory_order_acquire), CoordinatorWakeBit::ASYNC_JOB_DONE));
    EXPECT_EQ(bgCompleted.load(std::memory_order_relaxed), 1u);
    EXPECT_EQ(threads.AsyncCompletions().Drain(), 1u);
    EXPECT_EQ(coordCompleted.load(std::memory_order_relaxed), 1u);

    // Burst 200 concurrent background jobs and ensure every completion drains cleanly.
    constexpr uint32_t kBurst = 200u;
    std::atomic<uint32_t> burstCount{0};
    for (uint32_t i = 0; i < kBurst; ++i) {
        ASSERT_TRUE(threads.SubmitBackgroundJob(
            [i](BackgroundWorkerContext &ctx) {
                ctx.scratchBuffer.assign(16u, static_cast<uint8_t>(i & 0xFFu));
            },
            [&]() { burstCount.fetch_add(1u, std::memory_order_relaxed); }));
    }
    threads.BackgroundPool().WaitIdle();
    size_t drained = 0;
    while (drained < kBurst) {
        drained += threads.AsyncCompletions().Drain();
    }
    EXPECT_EQ(burstCount.load(std::memory_order_relaxed), kBurst);
    EXPECT_EQ(threads.InFlightBackgroundJobs(), 0u);

    threads.Shutdown();
    EXPECT_FALSE(threads.SubmitBackgroundJob([](BackgroundWorkerContext &) {}));
}

TEST(RenderThreadSystemTest, DoubleBufferedPrepareArenasRemainDecoupledAcrossParities)
{
    auto created = RenderThreadSystem::Create({.frameWorkers = 2, .backgroundWorkers = 1, .prepareArenaInitialBytes = 4096});
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<RenderThreadSystem>>(created));
    auto &threads = *std::get<std::unique_ptr<RenderThreadSystem>>(created);

    auto *ctx0 = threads.GetFrameWorkerContext(0);
    auto *ctx1 = threads.GetFrameWorkerContext(1);
    ASSERT_NE(ctx0, nullptr);
    ASSERT_NE(ctx1, nullptr);

    auto sliceA = ctx0->PrepareArena(0).AllocateArray<uint32_t>(8);
    auto sliceB = ctx0->PrepareArena(1).AllocateArray<uint32_t>(8);
    ASSERT_EQ(sliceA.size(), 8u);
    ASSERT_EQ(sliceB.size(), 8u);
    for (uint32_t i = 0; i < 8; ++i) {
        sliceA[i] = 100u + i;
        sliceB[i] = 200u + i;
    }

    threads.ResetPrepareArena(0);
    EXPECT_EQ(ctx0->PrepareArena(0).BytesUsed(), 0u);
    EXPECT_GT(ctx0->PrepareArena(1).BytesUsed(), 0u);
    for (uint32_t i = 0; i < 8; ++i) {
        EXPECT_EQ(sliceB[i], 200u + i);
    }
}

TEST(RenderThreadSystemTest, ScenePrepareSchedulerBorrowsRenderFramePool)
{
    auto created = RenderThreadSystem::Create({.frameWorkers = 3, .backgroundWorkers = 1});
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<RenderThreadSystem>>(created));
    auto &threads = *std::get<std::unique_ptr<RenderThreadSystem>>(created);

    ScenePrepareInit init;
    init.externalPool = &threads.FramePool();
    auto schedCreated = ScenePrepareScheduler::Create(init);
    ASSERT_TRUE(schedCreated.scheduler != nullptr);
    ASSERT_FALSE(schedCreated.error.has_value());

    CpuSceneStore store;
    FramePacket   pkt;
    pkt.sequence = 1;
    pkt.commands.emplace_back(CreateScene{SceneId{0, 1}, {}});
    for (uint32_t i = 0; i < 64u; ++i) {
        CreateRenderEntity e;
        e.id = {SceneId{0, 1}, RenderEntityId{i, 1}};
        pkt.commands.emplace_back(std::move(e));
    }
    ASSERT_TRUE(store.Apply(pkt).Succeeded());
    auto frozen = store.Freeze();
    ASSERT_TRUE(frozen != nullptr);

    SystemDesc sys{1, "CountRows"};
    sys.accesses = {ComponentAccess<RenderTransform>("scene", SceneAccessOwner(SceneId{0, 1}), AccessMode::READ)};
    std::atomic<uint32_t> visited{0};
    auto submitted = schedCreated.scheduler->Submit(
        *frozen,
        {sys},
        [&](const FrozenPrepareContext &ctx) {
            ctx.Read<RenderTransform>(SceneId{0, 1}).ForEach([&](RenderEntityId, const RenderTransform &) {
                visited.fetch_add(1u, std::memory_order_relaxed);
            });
        },
        {ElementWisePrepare{1, SceneId{0, 1}, 16}});
    ASSERT_TRUE(submitted.Accepted());
    const auto &result = submitted.group->Wait();
    EXPECT_TRUE(result.Succeeded());
    EXPECT_EQ(visited.load(std::memory_order_relaxed), 64u);
    EXPECT_EQ(result.parallelChunks, 4u);
}

TEST(RenderThreadSystemTest, TypedSceneExtensionSnapshotDispatchesSafely)
{
    auto weather         = std::make_shared<TestWeatherSnapshot>();
    weather->fogDensity  = 0.75f;
    auto particles       = std::make_shared<TestParticleSnapshot>();
    particles->emitterCount = 12u;

    std::vector<FrameExtensionPayload> payloads;
    FrameExtensionPayload              p0;
    p0.feature  = Name("weather.medium");
    p0.snapshot = weather;
    payloads.push_back(std::move(p0));

    FrameExtensionPayload p1;
    p1.feature  = Name("particle.vfx");
    p1.snapshot = particles;
    payloads.push_back(std::move(p1));

    const auto *w = FindExtensionSnapshot<TestWeatherSnapshot>(payloads, Name("weather.medium"));
    ASSERT_NE(w, nullptr);
    EXPECT_FLOAT_EQ(w->fogDensity, 0.75f);

    const auto *p = FindExtensionSnapshot<TestParticleSnapshot>(payloads, Name("particle.vfx"));
    ASSERT_NE(p, nullptr);
    EXPECT_EQ(p->emitterCount, 12u);

    EXPECT_EQ(FindExtensionSnapshot<TestParticleSnapshot>(payloads, Name("weather.medium")), nullptr);
    EXPECT_EQ(FindExtensionSnapshot<TestWeatherSnapshot>(payloads, Name("missing.feature")), nullptr);
}
