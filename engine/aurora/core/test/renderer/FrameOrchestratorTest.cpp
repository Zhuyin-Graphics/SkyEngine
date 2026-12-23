#include "FrameOrchestrator.h"

#include <common/MockRenderBackend.h>
#include <gtest/gtest.h>

#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <thread>
#include <vector>

using namespace sky;
using namespace sky::aurora;

namespace {
    std::unique_ptr<FramePacket> MakeScenePacket(uint64_t seq, std::vector<RenderCommand> cmds = {}, std::vector<ViewportId> readbacks = {})
    {
        auto pkt       = std::make_unique<FramePacket>();
        pkt->sequence  = seq;
        pkt->commands  = std::move(cmds);
        pkt->readbacks = std::move(readbacks);
        return pkt;
    }

    template <class Pred>
    bool WaitUntil(Pred &&pred, std::chrono::milliseconds timeout = std::chrono::milliseconds(3000))
    {
        const auto deadline = std::chrono::steady_clock::now() + timeout;
        while (!pred()) {
            if (std::chrono::steady_clock::now() >= deadline) {
                return false;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        return true;
    }

    std::vector<RendererEvent> DrainEvents(BackendFrameOrchestrator &orch)
    {
        std::vector<RendererEvent> all;
        std::array<RendererEvent, 16> batch;
        while (const size_t n = orch.PollEvents(batch)) {
            for (size_t i = 0; i < n; ++i) {
                all.push_back(std::move(batch[i]));
            }
        }
        return all;
    }
} // namespace

TEST(FrameOrchestratorTest, IdleReactorHasZeroWakeupsAndOverlapsPrepareWithEncodeInStrictOrder)
{
    MockRenderBackend backend;

    std::mutex              gateMutex;
    std::condition_variable gateCv;
    bool                    encode1Entered  = false;
    bool                    prepare2Entered = false;
    bool                    releaseEncode1  = false;

    BackendOrchestratorInit init;
    init.inflightFrames     = 2;
    init.maxInflightEncodes = 2;
    init.maxPendingPackets  = 4;
    init.frameWorkers       = 3;
    init.backgroundWorkers  = 2;
    init.onEncodeTask       = [&](uint64_t seq, uint32_t) {
        if (seq == 1u) {
            std::unique_lock lock(gateMutex);
            encode1Entered = true;
            gateCv.notify_all();
            gateCv.wait_for(lock, std::chrono::seconds(2), [&] { return releaseEncode1; });
        }
    };
    init.onPrepareTask = [&](uint64_t seq, uint32_t) {
        if (seq == 2u) {
            std::lock_guard lock(gateMutex);
            prepare2Entered = true;
            releaseEncode1  = true;
            gateCv.notify_all();
        }
    };

    auto created = BackendFrameOrchestrator::Create(backend, init);
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<BackendFrameOrchestrator>>(created));
    auto &orch = *std::get<std::unique_ptr<BackendFrameOrchestrator>>(created);
    ASSERT_EQ(orch.GetState(), OrchestratorState::RUNNING);

    // Confirm 0 idle wakeups while no packets are submitted.
    const uint64_t idleWakesBefore = orch.GetTelemetry().wakeCount;
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    EXPECT_EQ(orch.GetTelemetry().wakeCount, idleWakesBefore);

    // Frame 1 creates Scene + Viewport + View; Frame 2 updates scene while Encode(1) is held open.
    const SceneId    scene{0, 1};
    const ViewportId vp{0, 1};
    const ViewId     view{0, 1};
    ViewDesc         vd;
    vd.scene  = scene;
    vd.output = vp;
    auto p1   = MakeScenePacket(1, {CreateScene{scene, {}},
                                    CreateViewport{vp, {ViewportKind::OFFSCREEN, {8, 8}, PixelFormat::RGBA8_UNORM, 0}},
                                    CreateView{view, vd}});
    ASSERT_EQ(orch.TrySubmit(p1).status, PacketSubmitStatus::ACCEPTED);
    EXPECT_EQ(p1, nullptr);

    {
        std::unique_lock lock(gateMutex);
        ASSERT_TRUE(gateCv.wait_for(lock, std::chrono::seconds(2), [&] { return encode1Entered; }));
    }

    // Submit Frame 2 while Encode(1) is still actively executing on RenderFramePool!
    auto p2 = MakeScenePacket(2, {CreateRenderEntity{{scene, {0, 1}}}});
    ASSERT_EQ(orch.TrySubmit(p2).status, PacketSubmitStatus::ACCEPTED);
    {
        std::unique_lock lock(gateMutex);
        ASSERT_TRUE(gateCv.wait_for(lock, std::chrono::seconds(2), [&] { return prepare2Entered; }));
    }

    // Wait for both frames to submit to MockRenderBackend and verify strict ascending sequence order!
    ASSERT_TRUE(WaitUntil([&] { return orch.GetTelemetry().submittedFrames == 2u; }));
    EXPECT_GE(orch.GetTelemetry().overlappedPrepareCount, 1u);

    const auto submittedFrames = backend.GetSubmittedFrames();
    ASSERT_EQ(submittedFrames.size(), 2u);
    EXPECT_LT(submittedFrames[0].serial, submittedFrames[1].serial);

    // Complete GPU work and confirm ordered FrameCompleted events + zero-leak shutdown.
    backend.CompleteUpTo(backend.GetLastSubmittedSerial());
    ASSERT_TRUE(WaitUntil([&] { return orch.GetTelemetry().completedFrames == 2u; }));
    std::vector<uint64_t> completedSeqs;
    for (const auto &ev : DrainEvents(orch)) {
        if (const auto *fc = std::get_if<FrameCompleted>(&ev)) {
            completedSeqs.push_back(fc->sequence);
        }
    }
    EXPECT_EQ(completedSeqs, (std::vector<uint64_t>{1u, 2u}));

    orch.RequestShutdown();
    orch.Join();
    EXPECT_EQ(orch.GetState(), OrchestratorState::STOPPED);
    const auto counts = backend.GetLiveResourceCounts();
    EXPECT_EQ(counts.images, 0u);
    EXPECT_EQ(counts.buffers, 0u);
    EXPECT_EQ(counts.surfaces, 0u);
}

TEST(FrameOrchestratorTest, BackpressureBusyRetainsPacketAndCancelPrepareRecoversCleanly)
{
    MockRenderBackend backend;

    std::mutex              holdMutex;
    std::condition_variable holdCv;
    bool                    prepareEntered = false;
    bool                    releasePrepare = false;

    BackendOrchestratorInit init;
    init.inflightFrames     = 1;
    init.maxInflightEncodes = 1;
    init.maxPendingPackets  = 1;
    init.frameWorkers       = 2;
    init.backgroundWorkers  = 2;
    init.onPrepareTask      = [&](uint64_t seq, uint32_t) {
        if (seq == 1u) {
            std::unique_lock lock(holdMutex);
            prepareEntered = true;
            holdCv.notify_all();
            holdCv.wait_for(lock, std::chrono::seconds(2), [&] { return releasePrepare; });
        }
    };

    auto created = BackendFrameOrchestrator::Create(backend, init);
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<BackendFrameOrchestrator>>(created));
    auto &orch = *std::get<std::unique_ptr<BackendFrameOrchestrator>>(created);

    const SceneId    scene{0, 1};
    const ViewportId vp{0, 1};
    const ViewId     view{0, 1};
    ViewDesc         vd;
    vd.scene  = scene;
    vd.output = vp;
    auto p1   = MakeScenePacket(1, {CreateScene{scene, {}},
                                    CreateViewport{vp, {ViewportKind::OFFSCREEN, {4, 4}, PixelFormat::RGBA8_UNORM, 0}},
                                    CreateView{view, vd}});
    ASSERT_EQ(orch.TrySubmit(p1).status, PacketSubmitStatus::ACCEPTED);

    {
        std::unique_lock lock(holdMutex);
        ASSERT_TRUE(holdCv.wait_for(lock, std::chrono::seconds(2), [&] { return prepareEntered; }));
    }

    // Queue capacity is 1: packet 2 fills queue, packet 3 must return BUSY without taking ownership!
    auto p2 = MakeScenePacket(2);
    ASSERT_EQ(orch.TrySubmit(p2).status, PacketSubmitStatus::ACCEPTED);

    auto p3       = MakeScenePacket(3);
    auto *rawP3   = p3.get();
    auto  busyRes = orch.TrySubmit(p3);
    EXPECT_EQ(busyRes.status, PacketSubmitStatus::BUSY);
    EXPECT_EQ(p3.get(), rawP3); // Caller retains packet intact on BUSY!

    // Cancel active prepare 1 and release gate so coordinator drains cleanly.
    EXPECT_TRUE(orch.RequestCancelPrepare());
    {
        std::lock_guard lock(holdMutex);
        releasePrepare = true;
    }
    holdCv.notify_all();

    // Once prepare 1 cancels and packet 2 starts, retrying packet 3 succeeds!
    ASSERT_TRUE(WaitUntil([&] {
        if (p3) {
            return orch.TrySubmit(p3).status == PacketSubmitStatus::ACCEPTED;
        }
        return true;
    }));
    ASSERT_TRUE(WaitUntil([&] {
        backend.CompleteUpTo(backend.GetLastSubmittedSerial());
        return orch.GetTelemetry().completedFrames >= 2u;
    }));

    orch.RequestShutdown();
    orch.Join();
    EXPECT_EQ(orch.GetState(), OrchestratorState::STOPPED);
    EXPECT_EQ(backend.GetLiveResourceCounts().images, 0u);
}

TEST(FrameOrchestratorTest, MinimizedWindowDoesNotBlockOffscreenReadbackAndResizeRetiresOldTarget)
{
    MockRenderBackend backend;
    BackendOrchestratorInit init;
    init.inflightFrames     = 2;
    init.maxInflightEncodes = 2;
    init.maxPendingPackets  = 4;
    init.frameWorkers       = 2;
    init.backgroundWorkers  = 2;

    auto created = BackendFrameOrchestrator::Create(backend, init);
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<BackendFrameOrchestrator>>(created));
    auto &orch = *std::get<std::unique_ptr<BackendFrameOrchestrator>>(created);

    const SceneId    scene{0, 1};
    const ViewportId winVp{0, 1};
    const ViewportId offVp{1, 1};
    const ViewId     winView{0, 1};
    const ViewId     offView{1, 1};
    ViewDesc         wd;
    wd.scene  = scene;
    wd.output = winVp;
    ViewDesc od;
    od.scene  = scene;
    od.output = offVp;

    // Frame 1: create minimized (0x0) native window + active 4x4 offscreen viewport with readback!
    auto p1 = MakeScenePacket(1,
                              {CreateScene{scene, {}},
                               CreateViewport{winVp, {ViewportKind::NATIVE_WINDOW, {0, 0}, PixelFormat::BGRA8_UNORM, 1}},
                               CreateViewport{offVp, {ViewportKind::OFFSCREEN, {4, 4}, PixelFormat::RGBA8_UNORM, 0}},
                               CreateView{winView, wd},
                               CreateView{offView, od}},
                              {offVp});
    ASSERT_EQ(orch.TrySubmit(p1).status, PacketSubmitStatus::ACCEPTED);
    ASSERT_TRUE(WaitUntil([&] { return orch.GetTelemetry().submittedFrames == 1u; }));
    backend.CompleteUpTo(backend.GetLastSubmittedSerial());
    ASSERT_TRUE(WaitUntil([&] { return orch.GetTelemetry().completedFrames == 1u; }));

    bool gotReadback = false;
    for (const auto &ev : DrainEvents(orch)) {
        if (const auto *rb = std::get_if<ViewportReadback>(&ev)) {
            gotReadback = (rb->sequence == 1u && rb->viewport == offVp && rb->extent.width == 4u && rb->extent.height == 4u &&
                           rb->bytes.size() == 4u * 4u * 4u);
        }
    }
    EXPECT_TRUE(gotReadback);

    // Frame 2: resize offscreen viewport to 8x8 -> old 4x4 image retires via SerialRetirementQueue once completed.
    auto p2 = MakeScenePacket(2, {ResizeViewport{offVp, {8, 8}, 1}}, {offVp});
    ASSERT_EQ(orch.TrySubmit(p2).status, PacketSubmitStatus::ACCEPTED);
    ASSERT_TRUE(WaitUntil([&] { return orch.GetTelemetry().submittedFrames == 2u; }));
    backend.CompleteUpTo(backend.GetLastSubmittedSerial());
    ASSERT_TRUE(WaitUntil([&] { return orch.GetTelemetry().completedFrames == 2u; }));
    EXPECT_GE(orch.GetTelemetry().retiredCount, 1u);

    orch.RequestShutdown();
    orch.Join();
    const auto counts = backend.GetLiveResourceCounts();
    EXPECT_EQ(counts.images, 0u);
    EXPECT_EQ(counts.surfaces, 0u);
}

TEST(FrameOrchestratorTest, DeviceLostTransitionsTerminalAndShutsDownWithZeroLeakedHandles)
{
    MockRenderBackend backend;
    BackendOrchestratorInit init;
    init.inflightFrames     = 2;
    init.maxInflightEncodes = 2;
    init.maxPendingPackets  = 4;
    init.frameWorkers       = 2;
    init.backgroundWorkers  = 2;

    auto created = BackendFrameOrchestrator::Create(backend, init);
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<BackendFrameOrchestrator>>(created));
    auto &orch = *std::get<std::unique_ptr<BackendFrameOrchestrator>>(created);

    const SceneId    scene{0, 1};
    const ViewportId vp{0, 1};
    auto p1 = MakeScenePacket(1, {CreateScene{scene, {}}, CreateViewport{vp, {ViewportKind::OFFSCREEN, {4, 4}, PixelFormat::RGBA8_UNORM, 0}}});
    ASSERT_EQ(orch.TrySubmit(p1).status, PacketSubmitStatus::ACCEPTED);
    ASSERT_TRUE(WaitUntil([&] { return orch.GetTelemetry().submittedFrames == 1u; }));

    // Inject device loss before Frame 2 executes!
    backend.InjectDeviceLost("Simulated DXGI_ERROR_DEVICE_HUNG");
    auto p2 = MakeScenePacket(2);
    ASSERT_EQ(orch.TrySubmit(p2).status, PacketSubmitStatus::ACCEPTED);

    ASSERT_TRUE(WaitUntil([&] { return orch.GetState() == OrchestratorState::DEVICE_LOST; }));
    auto p3 = MakeScenePacket(3);
    EXPECT_EQ(orch.TrySubmit(p3).status, PacketSubmitStatus::REJECTED);

    bool sawDeviceLostFailure = false;
    for (const auto &ev : DrainEvents(orch)) {
        if (const auto *fail = std::get_if<RendererFailure>(&ev)) {
            if (fail->error.code == RendererErrorCode::DEVICE_LOST) {
                sawDeviceLostFailure = true;
            }
        }
    }
    EXPECT_TRUE(sawDeviceLostFailure);

    orch.RequestShutdown();
    orch.Join();
    EXPECT_EQ(orch.GetState(), OrchestratorState::STOPPED);
    const auto counts = backend.GetLiveResourceCounts();
    EXPECT_EQ(counts.images, 0u);
    EXPECT_EQ(counts.buffers, 0u);
    EXPECT_EQ(counts.shaders, 0u);
    EXPECT_EQ(counts.surfaces, 0u);
    EXPECT_EQ(counts.bindless, 0u);
}

TEST(FrameOrchestratorTest, CpuRenderCoordinatorIdleSleepsWithoutBusyPolling)
{
    struct IdleProbeRuntime final : CpuCoordinatorRuntime {
        std::atomic<uint32_t> pumpCount{0};
        bool                  HasInFlightWork() const override { return false; }
        std::optional<RendererError> Initialize() override { return {}; }
        std::optional<RendererError> Validate(const FramePacket &) const override { return {}; }
        std::optional<RendererError> Applied(CpuSceneStore &, FramePacket &, const PacketApplyResult &) override { return {}; }
        CpuPrepareBuildResult        Build(const FrozenCpuFrame &) override { return CpuPrepareProgram{}; }
        bool                         RecoverPrepareFailure(const CpuPacketCompleted &) override { return false; }
        std::optional<RendererError> Prepared(CpuSceneStore &, const CpuPacketCompleted &) override { return {}; }
        std::optional<RendererError> Pump(CpuSceneStore &) override
        {
            pumpCount.fetch_add(1u, std::memory_order_relaxed);
            return {};
        }
        std::optional<RendererError> Shutdown(CpuSceneStore &) override { return {}; }
    };

    auto  probe  = std::make_unique<IdleProbeRuntime>();
    auto *rawPtr = probe.get();
    CpuRenderCoordinator coordinator;
    ASSERT_FALSE(coordinator.Init({2, 3, {1}}, {}, std::move(probe)));

    // Wait 30ms while idle: old WaitPopFor(1ms) would have pumped ~30 times; WaitPopOrWake pumps only once at startup!
    std::this_thread::sleep_for(std::chrono::milliseconds(30));
    const uint32_t idlePumps = rawPtr->pumpCount.load(std::memory_order_relaxed);
    EXPECT_LE(idlePumps, 2u);

    // Explicit Wake() immediately runs one Pump pass!
    coordinator.Wake();
    ASSERT_TRUE(WaitUntil([&] { return rawPtr->pumpCount.load(std::memory_order_relaxed) > idlePumps; }));

    coordinator.RequestShutdown();
    coordinator.Join();
    EXPECT_EQ(coordinator.GetState(), CpuCoordinatorState::STOPPED);
}

TEST(FrameOrchestratorTest, InvalidFirstPacketDoesNotStallSubsequentQueuedPacket)
{
    MockRenderBackend       backend;
    BackendOrchestratorInit init;
    init.inflightFrames     = 2;
    init.maxInflightEncodes = 2;
    init.maxPendingPackets  = 4;
    init.frameWorkers       = 2;
    init.backgroundWorkers  = 1;

    auto created = BackendFrameOrchestrator::Create(backend, init);
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<BackendFrameOrchestrator>>(created));
    auto &orch = *std::get<std::unique_ptr<BackendFrameOrchestrator>>(created);

    // Packet 1 fails CpuSceneStore::Apply (invalid SceneId{0,0}) followed immediately by valid Packet 2; coordinator must drain Packet 2!
    const SceneId    scene{0, 1};
    const ViewportId vp{0, 1};
    auto             badPacket  = MakeScenePacket(1, {CreateScene{SceneId{0, 0}, {}}});
    auto             goodPacket = MakeScenePacket(2, {CreateScene{scene, {}},
                                                      CreateViewport{vp, {ViewportKind::OFFSCREEN, {4, 4}, PixelFormat::RGBA8_UNORM, 0}}});
    ASSERT_EQ(orch.TrySubmit(badPacket).status, PacketSubmitStatus::ACCEPTED);
    ASSERT_EQ(orch.TrySubmit(goodPacket).status, PacketSubmitStatus::ACCEPTED);

    ASSERT_TRUE(WaitUntil([&] { return orch.GetTelemetry().submittedFrames == 1u; }));
    backend.CompleteUpTo(backend.GetLastSubmittedSerial());
    ASSERT_TRUE(WaitUntil([&] { return orch.GetTelemetry().completedFrames == 1u; }));

    orch.RequestShutdown();
    orch.Join();
    EXPECT_EQ(orch.GetState(), OrchestratorState::STOPPED);
}

TEST(FrameOrchestratorTest, OverlappingResizeAndDestroyDeferUntilOlderFramesComplete)
{
    MockRenderBackend       backend;
    std::mutex              gateMutex;
    std::condition_variable gateCv;
    bool                    encode1Entered = false;
    bool                    releaseEncode1 = false;

    BackendOrchestratorInit init;
    init.inflightFrames     = 2;
    init.maxInflightEncodes = 2;
    init.maxPendingPackets  = 4;
    init.frameWorkers       = 2;
    init.backgroundWorkers  = 1;
    init.onEncodeTask       = [&](uint64_t seq, uint32_t) {
        if (seq == 1u) {
            std::unique_lock lock(gateMutex);
            encode1Entered = true;
            gateCv.notify_all();
            gateCv.wait_for(lock, std::chrono::seconds(2), [&] { return releaseEncode1; });
        }
    };

    auto created = BackendFrameOrchestrator::Create(backend, init);
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<BackendFrameOrchestrator>>(created));
    auto &orch = *std::get<std::unique_ptr<BackendFrameOrchestrator>>(created);

    const SceneId    scene{0, 1};
    const ViewportId vp{0, 1};
    const ViewId     view{0, 1};
    ViewDesc         vd;
    vd.scene  = scene;
    vd.output = vp;

    // Frame 1 creates 4x4 offscreen viewport + readback, paused inside Encode(1).
    auto p1 = MakeScenePacket(
        1,
        {CreateScene{scene, {}}, CreateViewport{vp, {ViewportKind::OFFSCREEN, {4, 4}, PixelFormat::RGBA8_UNORM, 0}}, CreateView{view, vd}},
        {vp});
    ASSERT_EQ(orch.TrySubmit(p1).status, PacketSubmitStatus::ACCEPTED);
    {
        std::unique_lock lock(gateMutex);
        ASSERT_TRUE(gateCv.wait_for(lock, std::chrono::seconds(2), [&] { return encode1Entered; }));
    }

    // While Frame 1 is still encoding, Frame 2 resizes viewport to 8x8 and requests readback.
    auto p2 = MakeScenePacket(2, {ResizeViewport{vp, {8, 8}, 1}}, {vp});
    ASSERT_EQ(orch.TrySubmit(p2).status, PacketSubmitStatus::ACCEPTED);
    // Give Coordinator a moment to apply Frame 2 while Frame 1 is still in encodingQueue.
    std::this_thread::sleep_for(std::chrono::milliseconds(15));
    // Old 4x4 image must NOT have been retired yet because Frame 1 has not completed!
    EXPECT_EQ(orch.GetTelemetry().retiredCount, 0u);

    {
        std::lock_guard lock(gateMutex);
        releaseEncode1 = true;
    }
    gateCv.notify_all();

    ASSERT_TRUE(WaitUntil([&] { return orch.GetTelemetry().submittedFrames == 2u; }));
    backend.CompleteUpTo(backend.GetLastSubmittedSerial());
    ASSERT_TRUE(WaitUntil([&] { return orch.GetTelemetry().completedFrames == 2u; }));

    bool got4x4 = false;
    bool got8x8 = false;
    for (const auto &ev : DrainEvents(orch)) {
        if (const auto *rb = std::get_if<ViewportReadback>(&ev)) {
            if (rb->sequence == 1u && rb->extent.width == 4u && rb->extent.height == 4u) {
                got4x4 = true;
            }
            if (rb->sequence == 2u && rb->extent.width == 8u && rb->extent.height == 8u) {
                got8x8 = true;
            }
        }
    }
    EXPECT_TRUE(got4x4);
    EXPECT_TRUE(got8x8);
    EXPECT_GE(orch.GetTelemetry().retiredCount, 1u);

    orch.RequestShutdown();
    orch.Join();
    EXPECT_EQ(backend.GetLiveResourceCounts().images, 0u);
}

TEST(FrameOrchestratorTest, SamePacketCreateDestroyAndZeroExtentResizeCleanlyManageTargets)
{
    MockRenderBackend       backend;
    BackendOrchestratorInit init;
    init.inflightFrames     = 2;
    init.maxInflightEncodes = 2;
    init.maxPendingPackets  = 4;
    init.frameWorkers       = 2;
    init.backgroundWorkers  = 1;

    auto created = BackendFrameOrchestrator::Create(backend, init);
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<BackendFrameOrchestrator>>(created));
    auto &orch = *std::get<std::unique_ptr<BackendFrameOrchestrator>>(created);

    const uint32_t   baselineImages = backend.GetLiveResourceCounts().images;
    const SceneId    scene{0, 1};
    const ViewportId vpTransient{0, 1};
    const ViewportId vpZero{1, 1};
    // Packet 1 creates and destroys vpTransient in the same packet (must not leak GPU image) and creates vpZero at {0,0}.
    auto p1 = MakeScenePacket(1, {
                                     CreateScene{scene, {}},
                                     CreateViewport{vpTransient, {ViewportKind::OFFSCREEN, {8, 8}, PixelFormat::RGBA8_UNORM, 0}},
                                     DestroyViewport{vpTransient},
                                     CreateViewport{vpZero, {ViewportKind::OFFSCREEN, {0, 0}, PixelFormat::RGBA8_UNORM, 0}},
                                 });
    ASSERT_EQ(orch.TrySubmit(p1).status, PacketSubmitStatus::ACCEPTED);
    ASSERT_TRUE(WaitUntil([&] { return orch.GetTelemetry().submittedFrames == 1u; }));
    backend.CompleteUpTo(backend.GetLastSubmittedSerial());
    ASSERT_TRUE(WaitUntil([&] { return orch.GetTelemetry().completedFrames == 1u; }));
    // Only baseline fallback images should remain after vpTransient is retired and vpZero has {0,0} extent.
    EXPECT_EQ(backend.GetLiveResourceCounts().images, baselineImages);

    // Packet 2 resizes vpZero to {4,4} and requests readback; must allocate target and produce readback!
    auto p2 = MakeScenePacket(2, {ResizeViewport{vpZero, {4, 4}, 1}}, {vpZero});
    ASSERT_EQ(orch.TrySubmit(p2).status, PacketSubmitStatus::ACCEPTED);
    ASSERT_TRUE(WaitUntil([&] { return orch.GetTelemetry().submittedFrames == 2u; }));
    backend.CompleteUpTo(backend.GetLastSubmittedSerial());
    ASSERT_TRUE(WaitUntil([&] { return orch.GetTelemetry().completedFrames == 2u; }));
    bool gotReadback = false;
    for (const auto &ev : DrainEvents(orch)) {
        if (const auto *rb = std::get_if<ViewportReadback>(&ev); rb && rb->viewport == vpZero && rb->extent.width == 4u) {
            gotReadback = true;
        }
    }
    EXPECT_TRUE(gotReadback);

    orch.RequestShutdown();
    orch.Join();
    EXPECT_EQ(backend.GetLiveResourceCounts().images, 0u);
}
