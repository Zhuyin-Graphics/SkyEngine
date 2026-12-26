#include "FrameOrchestrator.h"

#include <aurora/renderer/IRenderFeature.h>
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
    // Minimal production IFrameGraphFeature that clears and exports every requested output viewport.
    class ClearViewportFeature final : public IFrameGraphFeature {
    public:
        explicit ClearViewportFeature(std::string nameStr = "test.clear_viewport") : featureName(std::move(nameStr)) {}

        Name GetName() const override
        {
            return Name(featureName.c_str());
        }

        FrameOperationResult BuildFrame(FrameGraphBuildContext &context, const FrameExtensionPayload &payload) override
        {
            for (const ViewportId vp : payload.outputs) {
                const auto out = context.GetOutput(vp);
                if (!out) {
                    continue;
                }
                ClearImagePass clear;
                clear.image      = out->color;
                clear.color      = ClearValue(0.25f, 0.5f, 0.75f, 1.0f);
                clear.sideEffect = true;
                if (const auto res = context.ClearImage(std::move(clear)); std::holds_alternative<FrameError>(res)) {
                    return res;
                }
                if (const auto res = context.Export(out->color); std::holds_alternative<FrameError>(res)) {
                    return res;
                }
            }
            return FrameOperationComplete{};
        }

    private:
        std::string featureName;
    };

    // Wraps a MockRenderBackend IFrameContext so tests can pause encode collection on a chosen dispatch ordinal.
    class HoldingFrameContext final : public IFrameContext {
    public:
        explicit HoldingFrameContext(std::unique_ptr<IFrameContext> innerCtx) : inner(std::move(innerCtx)) {}

        void HoldDispatchOrdinal(uint32_t ordinal)
        {
            std::lock_guard lock(mutex);
            holdOrdinal = ordinal;
            heldReached = false;
            released    = false;
        }

        bool WaitUntilHeld(std::chrono::milliseconds timeout = std::chrono::milliseconds(3000))
        {
            std::unique_lock lock(mutex);
            return cv.wait_for(lock, timeout, [&]() { return heldReached; });
        }

        void Release()
        {
            std::function<void()> cb;
            {
                std::lock_guard lock(mutex);
                released    = true;
                holdOrdinal = 0u;
                cb          = completionNotify;
            }
            cv.notify_all();
            if (cb) {
                cb();
            }
        }

        BeginBackendSlotResult BeginSlot() noexcept override { return inner->BeginSlot(); }
        std::variant<FrameError, BackendUploadSlice> AllocateFrameUpload(BackendFrameSlot slot, uint64_t size, uint64_t alignment) noexcept override
        {
            return inner->AllocateFrameUpload(slot, size, alignment);
        }
        FrameCompileResult Compile(BackendFrameSlot slot, std::shared_ptr<const FrozenFrameGraph> graph) noexcept override
        {
            return inner->Compile(slot, std::move(graph));
        }
        FrameDispatchResult Dispatch(std::unique_ptr<BackendCompiledFrame> &compiled, const RenderWorkerPool *workerPool) noexcept override
        {
            auto res = inner->Dispatch(compiled, workerPool);
            if (const auto *ticket = std::get_if<EncodingTicket>(&res)) {
                const uint32_t ordinal = dispatchCount.fetch_add(1u, std::memory_order_acq_rel) + 1u;
                std::lock_guard lock(mutex);
                if (holdOrdinal != 0u && ordinal == holdOrdinal) {
                    heldSessionId = ticket->sessionId;
                    heldReached   = true;
                    cv.notify_all();
                }
            }
            return res;
        }
        FrameCollectResult TryCollect(const EncodingTicket &ticket) noexcept override
        {
            {
                std::lock_guard lock(mutex);
                if (heldSessionId != 0u && ticket.sessionId == heldSessionId && !released) {
                    return FramePending{};
                }
            }
            return inner->TryCollect(ticket);
        }
        FrameOperationResult Cancel(const EncodingTicket &ticket) noexcept override { return inner->Cancel(ticket); }
        FrameSubmitResult Submit(std::unique_ptr<RecordedFrame>     &recorded,
                                 std::span<const SurfacePresentItem> presents,
                                 std::span<const ReadbackRequest>    readbacks) noexcept override
        {
            return inner->Submit(recorded, presents, readbacks);
        }
        FrameOperationResult           Discard(BackendFrameSlot slot) noexcept override { return inner->Discard(slot); }
        size_t                         PollCompleted(std::span<FrameCompletion> destination) noexcept override { return inner->PollCompleted(destination); }
        std::vector<CompletedReadback> ConsumeReadbacks() noexcept override { return inner->ConsumeReadbacks(); }
        TimelineId                     GetTimelineId() const noexcept override { return inner->GetTimelineId(); }
        uint64_t                       ExpectedValue(BackendFrameSlot slot) const noexcept override { return inner->ExpectedValue(slot); }
        uint64_t                       CompletedValue() const noexcept override { return inner->CompletedValue(); }
        FrameOperationResult           TrackBuffer(BufferHandle handle, CopyBufferState initial) noexcept override
        {
            return inner->TrackBuffer(handle, initial);
        }
        FrameOperationResult TrackImage(ImageHandle handle, ImageBoundaryState initial) noexcept override
        {
            return inner->TrackImage(handle, initial);
        }
        std::variant<FrameError, TrackedBufferStateSnapshot> GetBufferState(BufferHandle handle) const noexcept override
        {
            return inner->GetBufferState(handle);
        }
        std::variant<FrameError, TrackedImageStateSnapshot> GetImageState(ImageHandle handle) const noexcept override
        {
            return inner->GetImageState(handle);
        }
        FrameOperationResult UntrackBuffer(BufferHandle handle) noexcept override { return inner->UntrackBuffer(handle); }
        FrameOperationResult UntrackImage(ImageHandle handle) noexcept override { return inner->UntrackImage(handle); }
        void                 SetCompletionNotify(std::function<void()> callback) override
        {
            {
                std::lock_guard lock(mutex);
                completionNotify = callback;
            }
            inner->SetCompletionNotify(std::move(callback));
        }
        bool                 SetGpuProfilingEnabled(bool enabled) noexcept override { return inner->SetGpuProfilingEnabled(enabled); }
        bool                 IsGpuProfilingEnabled() const noexcept override { return inner->IsGpuProfilingEnabled(); }
        void                 WaitIdle() noexcept override { inner->WaitIdle(); }

    private:
        std::unique_ptr<IFrameContext> inner;
        std::mutex                     mutex;
        std::condition_variable        cv;
        std::atomic<uint32_t>          dispatchCount{0};
        uint32_t                       holdOrdinal   = 0u;
        uint64_t                       heldSessionId = 0u;
        bool                           heldReached   = false;
        bool                           released      = false;
        std::function<void()>          completionNotify;
    };

    struct ScopedReleaseHold final {
        HoldingFrameContext *ctx = nullptr;
        ~ScopedReleaseHold()
        {
            if (ctx != nullptr) {
                ctx->Release();
            }
        }
    };

    FrameExtensionPayload MakeFeaturePayload(Name feature, std::vector<ViewportId> outputs)
    {
        FrameExtensionPayload payload;
        payload.feature = feature;
        payload.outputs = std::move(outputs);
        return payload;
    }

    std::unique_ptr<FramePacket> MakeScenePacket(uint64_t                           seq,
                                                 std::vector<RenderCommand>         cmds        = {},
                                                 std::vector<ViewportId>            readbacks   = {},
                                                 std::vector<RenderFeatureCommand>  featureCmds = {},
                                                 std::vector<FrameExtensionPayload> extensions  = {})
    {
        auto pkt             = std::make_unique<FramePacket>();
        pkt->sequence        = seq;
        pkt->commands        = std::move(cmds);
        pkt->readbacks       = std::move(readbacks);
        pkt->featureCommands = std::move(featureCmds);
        pkt->extensions      = std::move(extensions);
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

    std::vector<RendererEvent> DrainEvents(FrameOrchestrator &orch)
    {
        std::vector<RendererEvent>    all;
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
    auto              rawCtx = std::get<std::unique_ptr<IFrameContext>>(backend.CreateFrameContext());
    HoldingFrameContext holdingCtx(std::move(rawCtx));
    holdingCtx.HoldDispatchOrdinal(1u);
    ScopedReleaseHold releaseGuard{&holdingCtx};

    FrameOrchestratorInit init;
    init.inflightFrames       = 2;
    init.maxInflightEncodes   = 2;
    init.maxPendingPackets    = 4;
    init.frameWorkers         = 3;
    init.externalFrameContext = &holdingCtx;

    auto created = FrameOrchestrator::Create(backend, init);
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<FrameOrchestrator>>(created));
    auto &orch = *std::get<std::unique_ptr<FrameOrchestrator>>(created);
    ASSERT_EQ(orch.GetState(), OrchestratorState::RUNNING);

    // Confirm 0 idle wakeups while no packets are submitted.
    const uint64_t idleWakesBefore = orch.GetTelemetry().wakeCount;
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    EXPECT_EQ(orch.GetTelemetry().wakeCount, idleWakesBefore);

    const SceneId         scene{0, 1};
    const ViewportId      vp{0, 1};
    const ViewId          view{0, 1};
    const RenderFeatureId featId{0, 1};
    auto                  feature = std::make_shared<ClearViewportFeature>();
    ViewDesc              vd;
    vd.scene  = scene;
    vd.output = vp;

    // Frame 1 creates Scene + Viewport + View + Feature and pauses while Encode(1) is active.
    auto p1 = MakeScenePacket(1,
                              {CreateScene{scene, {}},
                               CreateViewport{vp, {ViewportKind::OFFSCREEN, {8, 8}, PixelFormat::RGBA8_UNORM, 0}},
                               CreateView{view, vd}},
                              {},
                              {RegisterRenderFeature{featId, feature->GetName(), feature}},
                              {MakeFeaturePayload(feature->GetName(), {vp})});
    ASSERT_EQ(orch.TrySubmit(p1).status, PacketSubmitStatus::ACCEPTED);
    EXPECT_EQ(p1, nullptr);
    ASSERT_TRUE(holdingCtx.WaitUntilHeld());

    // Submit Frame 2 while Encode(1) is still actively executing so Prepare(2) overlaps Encode(1).
    auto p2 = MakeScenePacket(2, {CreateRenderEntity{{scene, {0, 1}}}}, {}, {}, {MakeFeaturePayload(feature->GetName(), {vp})});
    ASSERT_EQ(orch.TrySubmit(p2).status, PacketSubmitStatus::ACCEPTED);
    ASSERT_TRUE(WaitUntil([&] { return orch.GetTelemetry().overlappedPrepareCount >= 1u; }));

    holdingCtx.Release();

    // Wait for both frames to submit to MockRenderBackend and verify strict ascending serial order.
    ASSERT_TRUE(WaitUntil([&] { return orch.GetTelemetry().submittedFrames == 2u; }));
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

TEST(FrameOrchestratorTest, BackpressureBusyRetainsPacketAndRecoversCleanly)
{
    MockRenderBackend   backend;
    auto                rawCtx = std::get<std::unique_ptr<IFrameContext>>(backend.CreateFrameContext());
    HoldingFrameContext holdingCtx(std::move(rawCtx));
    holdingCtx.HoldDispatchOrdinal(1u);
    ScopedReleaseHold releaseGuard{&holdingCtx};

    FrameOrchestratorInit init;
    init.inflightFrames       = 1;
    init.maxInflightEncodes   = 1;
    init.maxPendingPackets    = 1;
    init.frameWorkers         = 2;
    init.externalFrameContext = &holdingCtx;

    auto created = FrameOrchestrator::Create(backend, init);
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<FrameOrchestrator>>(created));
    auto &orch = *std::get<std::unique_ptr<FrameOrchestrator>>(created);

    const SceneId         scene{0, 1};
    const ViewportId      vp{0, 1};
    const ViewId          view{0, 1};
    const RenderFeatureId featId{0, 1};
    auto                  feature = std::make_shared<ClearViewportFeature>();
    ViewDesc              vd;
    vd.scene  = scene;
    vd.output = vp;

    auto p1 = MakeScenePacket(1,
                              {CreateScene{scene, {}},
                               CreateViewport{vp, {ViewportKind::OFFSCREEN, {4, 4}, PixelFormat::RGBA8_UNORM, 0}},
                               CreateView{view, vd}},
                              {},
                              {RegisterRenderFeature{featId, feature->GetName(), feature}},
                              {MakeFeaturePayload(feature->GetName(), {vp})});
    ASSERT_EQ(orch.TrySubmit(p1).status, PacketSubmitStatus::ACCEPTED);
    ASSERT_TRUE(holdingCtx.WaitUntilHeld());

    // Frame 2 is consumed into Prepare/readyPrepared while Encode(1) is held; fill pending queue until BUSY fires.
    auto p2 = MakeScenePacket(2, {}, {}, {}, {MakeFeaturePayload(feature->GetName(), {vp})});
    ASSERT_EQ(orch.TrySubmit(p2).status, PacketSubmitStatus::ACCEPTED);
    ASSERT_TRUE(WaitUntil([&] { return orch.GetTelemetry().overlappedPrepareCount >= 1u; }));

    auto p3 = MakeScenePacket(3, {}, {}, {}, {MakeFeaturePayload(feature->GetName(), {vp})});
    ASSERT_EQ(orch.TrySubmit(p3).status, PacketSubmitStatus::ACCEPTED);

    auto p4       = MakeScenePacket(4, {}, {}, {}, {MakeFeaturePayload(feature->GetName(), {vp})});
    auto *rawP4   = p4.get();
    auto  busyRes = orch.TrySubmit(p4);
    EXPECT_EQ(busyRes.status, PacketSubmitStatus::BUSY);
    EXPECT_EQ(p4.get(), rawP4); // Caller retains packet intact on BUSY.

    // Release held encode and pump GPU completions so pending work drains and retrying p4 succeeds.
    holdingCtx.Release();
    ASSERT_TRUE(WaitUntil([&] {
        backend.CompleteUpTo(backend.GetLastSubmittedSerial());
        if (p4) {
            return orch.TrySubmit(p4).status == PacketSubmitStatus::ACCEPTED;
        }
        return true;
    }));
    ASSERT_TRUE(WaitUntil([&] {
        backend.CompleteUpTo(backend.GetLastSubmittedSerial());
        return orch.GetTelemetry().completedFrames >= 4u;
    }));

    orch.RequestShutdown();
    orch.Join();
    EXPECT_EQ(orch.GetState(), OrchestratorState::STOPPED);
    EXPECT_EQ(backend.GetLiveResourceCounts().images, 0u);
}

TEST(FrameOrchestratorTest, MinimizedWindowDoesNotBlockOffscreenReadbackAndResizeRetiresOldTarget)
{
    MockRenderBackend     backend;
    FrameOrchestratorInit init;
    init.inflightFrames     = 2;
    init.maxInflightEncodes = 2;
    init.maxPendingPackets  = 4;
    init.frameWorkers       = 2;

    auto created = FrameOrchestrator::Create(backend, init);
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<FrameOrchestrator>>(created));
    auto &orch = *std::get<std::unique_ptr<FrameOrchestrator>>(created);

    const SceneId         scene{0, 1};
    const ViewportId      winVp{0, 1};
    const ViewportId      offVp{1, 1};
    const ViewId          winView{0, 1};
    const ViewId          offView{1, 1};
    const RenderFeatureId featId{0, 1};
    auto                  feature = std::make_shared<ClearViewportFeature>();
    ViewDesc              wd;
    wd.scene  = scene;
    wd.output = winVp;
    ViewDesc od;
    od.scene  = scene;
    od.output = offVp;

    // Frame 1: minimized (0x0) native window + active 4x4 offscreen viewport with readback.
    auto p1 = MakeScenePacket(1,
                              {CreateScene{scene, {}},
                               CreateViewport{winVp, {ViewportKind::NATIVE_WINDOW, {0, 0}, PixelFormat::BGRA8_UNORM, 1}},
                               CreateViewport{offVp, {ViewportKind::OFFSCREEN, {4, 4}, PixelFormat::RGBA8_UNORM, 0}},
                               CreateView{winView, wd},
                               CreateView{offView, od}},
                              {offVp},
                              {RegisterRenderFeature{featId, feature->GetName(), feature}},
                              {MakeFeaturePayload(feature->GetName(), {winVp, offVp})});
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

    // Frame 2: resize offscreen viewport to 8x8 -> old 4x4 image retires once Frame 1 & 2 complete.
    auto p2 = MakeScenePacket(2, {ResizeViewport{offVp, {8, 8}, 1}}, {offVp}, {}, {MakeFeaturePayload(feature->GetName(), {offVp})});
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

TEST(FrameOrchestratorTest, DeviceLostTransitionsFailedAndShutsDownWithZeroLeakedHandles)
{
    MockRenderBackend     backend;
    FrameOrchestratorInit init;
    init.inflightFrames     = 2;
    init.maxInflightEncodes = 2;
    init.maxPendingPackets  = 4;
    init.frameWorkers       = 2;

    auto created = FrameOrchestrator::Create(backend, init);
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<FrameOrchestrator>>(created));
    auto &orch = *std::get<std::unique_ptr<FrameOrchestrator>>(created);

    const SceneId         scene{0, 1};
    const ViewportId      vp{0, 1};
    const RenderFeatureId featId{0, 1};
    auto                  feature = std::make_shared<ClearViewportFeature>();
    auto                  p1      = MakeScenePacket(1,
                                                    {CreateScene{scene, {}},
                                                     CreateViewport{vp, {ViewportKind::OFFSCREEN, {4, 4}, PixelFormat::RGBA8_UNORM, 0}}},
                                                    {},
                                                    {RegisterRenderFeature{featId, feature->GetName(), feature}},
                                                    {MakeFeaturePayload(feature->GetName(), {vp})});
    ASSERT_EQ(orch.TrySubmit(p1).status, PacketSubmitStatus::ACCEPTED);
    ASSERT_TRUE(WaitUntil([&] { return orch.GetTelemetry().submittedFrames == 1u; }));

    // Inject device loss before Frame 2 executes -> fail-fast transition directly to FAILED.
    backend.InjectDeviceLost("Simulated DXGI_ERROR_DEVICE_HUNG");
    auto p2 = MakeScenePacket(2, {}, {}, {}, {MakeFeaturePayload(feature->GetName(), {vp})});
    ASSERT_EQ(orch.TrySubmit(p2).status, PacketSubmitStatus::ACCEPTED);

    ASSERT_TRUE(WaitUntil([&] { return orch.GetState() == OrchestratorState::FAILED; }));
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

TEST(FrameOrchestratorTest, UnifiedOrchestratorIdleSleepsWithoutBusyPolling)
{
    MockRenderBackend     backend;
    FrameOrchestratorInit init;
    init.inflightFrames     = 2;
    init.maxInflightEncodes = 2;
    init.maxPendingPackets  = 4;
    init.frameWorkers       = 2;

    auto created = FrameOrchestrator::Create(backend, init);
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<FrameOrchestrator>>(created));
    auto &orch = *std::get<std::unique_ptr<FrameOrchestrator>>(created);

    // Wait 40ms while idle: event-driven wakeup must not spin or busy-poll.
    std::this_thread::sleep_for(std::chrono::milliseconds(40));
    const auto idleTelemetry = orch.GetTelemetry();
    EXPECT_LE(idleTelemetry.wakeCount, 1u);
    EXPECT_EQ(idleTelemetry.submittedFrames, 0u);

    orch.RequestShutdown();
    orch.Join();
    EXPECT_EQ(orch.GetState(), OrchestratorState::STOPPED);
}

TEST(FrameOrchestratorTest, InvalidFirstPacketDoesNotStallSubsequentQueuedPacket)
{
    MockRenderBackend     backend;
    FrameOrchestratorInit init;
    init.inflightFrames     = 2;
    init.maxInflightEncodes = 2;
    init.maxPendingPackets  = 4;
    init.frameWorkers       = 2;

    auto created = FrameOrchestrator::Create(backend, init);
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<FrameOrchestrator>>(created));
    auto &orch = *std::get<std::unique_ptr<FrameOrchestrator>>(created);

    // Packet 1 fails CpuSceneStore::Apply (invalid SceneId{0,0}) followed immediately by valid Packet 2.
    const SceneId         scene{0, 1};
    const ViewportId      vp{0, 1};
    const RenderFeatureId featId{0, 1};
    auto                  feature    = std::make_shared<ClearViewportFeature>();
    auto                  badPacket  = MakeScenePacket(1, {CreateScene{SceneId{0, 0}, {}}});
    auto                  goodPacket = MakeScenePacket(2,
                                                       {CreateScene{scene, {}},
                                                        CreateViewport{vp, {ViewportKind::OFFSCREEN, {4, 4}, PixelFormat::RGBA8_UNORM, 0}}},
                                                       {},
                                                       {RegisterRenderFeature{featId, feature->GetName(), feature}},
                                                       {MakeFeaturePayload(feature->GetName(), {vp})});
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
    MockRenderBackend   backend;
    auto                rawCtx = std::get<std::unique_ptr<IFrameContext>>(backend.CreateFrameContext());
    HoldingFrameContext holdingCtx(std::move(rawCtx));
    holdingCtx.HoldDispatchOrdinal(1u);
    ScopedReleaseHold releaseGuard{&holdingCtx};

    FrameOrchestratorInit init;
    init.inflightFrames       = 2;
    init.maxInflightEncodes   = 2;
    init.maxPendingPackets    = 4;
    init.frameWorkers         = 2;
    init.externalFrameContext = &holdingCtx;

    auto created = FrameOrchestrator::Create(backend, init);
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<FrameOrchestrator>>(created));
    auto &orch = *std::get<std::unique_ptr<FrameOrchestrator>>(created);

    const SceneId         scene{0, 1};
    const ViewportId      vp{0, 1};
    const ViewId          view{0, 1};
    const RenderFeatureId featId{0, 1};
    auto                  feature = std::make_shared<ClearViewportFeature>();
    ViewDesc              vd;
    vd.scene  = scene;
    vd.output = vp;

    // Frame 1 creates 4x4 offscreen viewport + readback, paused inside Encode(1).
    auto p1 = MakeScenePacket(1,
                              {CreateScene{scene, {}},
                               CreateViewport{vp, {ViewportKind::OFFSCREEN, {4, 4}, PixelFormat::RGBA8_UNORM, 0}},
                               CreateView{view, vd}},
                              {vp},
                              {RegisterRenderFeature{featId, feature->GetName(), feature}},
                              {MakeFeaturePayload(feature->GetName(), {vp})});
    ASSERT_EQ(orch.TrySubmit(p1).status, PacketSubmitStatus::ACCEPTED);
    ASSERT_TRUE(holdingCtx.WaitUntilHeld());

    // While Frame 1 is still encoding, Frame 2 resizes viewport to 8x8 and requests readback.
    auto p2 = MakeScenePacket(2, {ResizeViewport{vp, {8, 8}, 1}}, {vp}, {}, {MakeFeaturePayload(feature->GetName(), {vp})});
    ASSERT_EQ(orch.TrySubmit(p2).status, PacketSubmitStatus::ACCEPTED);
    std::this_thread::sleep_for(std::chrono::milliseconds(15));
    // Old 4x4 image must NOT have been retired yet because Frame 1 has not completed.
    EXPECT_EQ(orch.GetTelemetry().retiredCount, 0u);

    holdingCtx.Release();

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
    MockRenderBackend     backend;
    FrameOrchestratorInit init;
    init.inflightFrames     = 2;
    init.maxInflightEncodes = 2;
    init.maxPendingPackets  = 4;
    init.frameWorkers       = 2;

    auto created = FrameOrchestrator::Create(backend, init);
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<FrameOrchestrator>>(created));
    auto &orch = *std::get<std::unique_ptr<FrameOrchestrator>>(created);

    const uint32_t        baselineImages = backend.GetLiveResourceCounts().images;
    const SceneId         scene{0, 1};
    const ViewportId      vpTransient{0, 1};
    const ViewportId      vpZero{1, 1};
    const RenderFeatureId featId{0, 1};
    auto                  feature = std::make_shared<ClearViewportFeature>();

    // Packet 1 creates and destroys vpTransient in the same packet and creates vpZero at {0,0} (FrameNoWork).
    auto p1 = MakeScenePacket(1,
                              {
                                  CreateScene{scene, {}},
                                  CreateViewport{vpTransient, {ViewportKind::OFFSCREEN, {8, 8}, PixelFormat::RGBA8_UNORM, 0}},
                                  DestroyViewport{vpTransient},
                                  CreateViewport{vpZero, {ViewportKind::OFFSCREEN, {0, 0}, PixelFormat::RGBA8_UNORM, 0}},
                              },
                              {},
                              {RegisterRenderFeature{featId, feature->GetName(), feature}},
                              {MakeFeaturePayload(feature->GetName(), {vpZero})});
    ASSERT_EQ(orch.TrySubmit(p1).status, PacketSubmitStatus::ACCEPTED);
    ASSERT_TRUE(WaitUntil([&] { return orch.GetTelemetry().completedFrames == 1u; }));
    // Only baseline fallback images should remain after vpTransient is retired and vpZero has {0,0} extent.
    EXPECT_EQ(backend.GetLiveResourceCounts().images, baselineImages);

    // Packet 2 resizes vpZero to {4,4} and requests readback; must allocate target and produce readback.
    auto p2 = MakeScenePacket(2, {ResizeViewport{vpZero, {4, 4}, 1}}, {vpZero}, {}, {MakeFeaturePayload(feature->GetName(), {vpZero})});
    ASSERT_EQ(orch.TrySubmit(p2).status, PacketSubmitStatus::ACCEPTED);
    ASSERT_TRUE(WaitUntil([&] { return orch.GetTelemetry().submittedFrames == 1u; }));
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

int main(int argc, char **argv)
{
    testing::InitGoogleTest(&argc, argv);
    return RUN_ALL_TESTS();
}
