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
    template <typename T>
    concept HasBackgroundPool = requires(T &t) { t.BackgroundPool(); };

    template <typename T>
    concept HasAsyncCompletions = requires(T &t) { t.AsyncCompletions(); };

    template <typename T>
    concept HasBackgroundWorkerCount = requires(const T &t) { t.BackgroundWorkerCount(); };

    static_assert(!HasBackgroundPool<RenderThreadSystem>);
    static_assert(!HasAsyncCompletions<RenderThreadSystem>);
    static_assert(!HasBackgroundWorkerCount<RenderThreadSystem>);
} // namespace

TEST(RenderThreadSystemTest, IdleCoordinatorSleepsWithoutPollingAndWakesOnSignal)
{
    auto created = RenderThreadSystem::Create({.frameWorkers = 2});
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<RenderThreadSystem>>(created));
    auto &threads = *std::get<std::unique_ptr<RenderThreadSystem>>(created);

    EXPECT_EQ(threads.FrameWorkerCount(), 2u);
    EXPECT_NE(threads.FrameWorkerPool(), nullptr);
    EXPECT_GT(threads.PoolGeneration(), 0u);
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

    threads.Wakeup().WakeMask(CoordinatorWakeBit::PACKET_ARRIVED | CoordinatorWakeBit::GPU_COMPLETED);
    coordinator.join();

    const uint32_t mask = observedWakeMask.load(std::memory_order_acquire);
    EXPECT_TRUE(HasWakeBit(mask, CoordinatorWakeBit::PACKET_ARRIVED));
    EXPECT_TRUE(HasWakeBit(mask, CoordinatorWakeBit::GPU_COMPLETED));
    EXPECT_FALSE(HasWakeBit(mask, CoordinatorWakeBit::SHUTDOWN));
    EXPECT_EQ(threads.Wakeup().WakeCount(), 1u);
    EXPECT_EQ(threads.Wakeup().ConsumePending(), 0u);

    threads.Wakeup().Wake(CoordinatorWakeBit::PREPARE_DONE);
    EXPECT_EQ(threads.Wakeup().WaitFor(std::chrono::milliseconds(50)), WakeBitValue(CoordinatorWakeBit::PREPARE_DONE));
    EXPECT_EQ(threads.Wakeup().WaitFor(std::chrono::milliseconds(5)), 0u);

    threads.Shutdown();
    EXPECT_TRUE(HasWakeBit(threads.Wakeup().ConsumePending(), CoordinatorWakeBit::SHUTDOWN));
}

TEST(RenderThreadSystemTest, PoolGenerationIsMonotonicAndWrappedWorkerPoolIdentifiesWorkers)
{
    auto firstCreated = RenderThreadSystem::Create({.frameWorkers = 2});
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<RenderThreadSystem>>(firstCreated));
    auto first = std::move(std::get<std::unique_ptr<RenderThreadSystem>>(firstCreated));

    const uint64_t genA = first->PoolGeneration();
    ASSERT_NE(first->FrameWorkerPool(), nullptr);
    EXPECT_EQ(first->FrameWorkerPool()->GetGeneration(), genA);
    EXPECT_EQ(first->FrameWorkerPool()->GetWorkerCount(), 2u);
    for (uint32_t i = 0; i < 2u; ++i) {
        auto *ctx = first->GetFrameWorkerContext(i);
        ASSERT_NE(ctx, nullptr);
        EXPECT_EQ(ctx->poolGeneration, genA);
        EXPECT_EQ(ctx->workerIndex, i);
    }
    EXPECT_EQ(first->GetFrameWorkerContext(2u), nullptr);

    first->Shutdown();
    first.reset();

    auto secondCreated = RenderThreadSystem::Create({.frameWorkers = 2});
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<RenderThreadSystem>>(secondCreated));
    auto second = std::move(std::get<std::unique_ptr<RenderThreadSystem>>(secondCreated));
    EXPECT_GT(second->PoolGeneration(), genA);
    ASSERT_NE(second->FrameWorkerPool(), nullptr);
    EXPECT_EQ(second->FrameWorkerPool()->GetGeneration(), second->PoolGeneration());
    second->Shutdown();
}

TEST(RenderThreadSystemTest, DoubleBufferedPrepareArenasRemainDecoupledAcrossParities)
{
    auto created = RenderThreadSystem::Create({.frameWorkers = 2, .prepareArenaInitialBytes = 4096});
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
    auto created = RenderThreadSystem::Create({.frameWorkers = 3});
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
