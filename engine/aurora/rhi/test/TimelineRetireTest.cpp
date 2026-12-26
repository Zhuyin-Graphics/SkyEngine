#include <aurora/backend/BackendTypes.h>
#include <aurora/backend/IFrameContext.h>
#include <aurora/backend/IRenderBackend.h>
#include <aurora/rdg/FrameExecutionTypes.h>
#include <aurora/rdg/FrozenFrameGraph.h>
#include <common/MockRenderBackend.h>

#include <gtest/gtest.h>

#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <span>
#include <thread>
#include <utility>
#include <variant>
#include <vector>

using namespace sky::aurora;
using namespace std::chrono_literals;

namespace {

    MockRenderBackendConfig MakeManualCompleteConfig(uint32_t inflightFrames = 3)
    {
        MockRenderBackendConfig cfg{};
        cfg.inflightFrames       = inflightFrames;
        cfg.autoCompleteOnSubmit = false;
        return cfg;
    }

    BufferHandle CreateCopyBuffer(IRenderBackend &backend, uint64_t size, MemoryType memory = MemoryType::GPU_ONLY)
    {
        BackendBufferDesc desc{};
        desc.size   = size;
        desc.usage  = BufferUsageFlagBit::TRANSFER_SRC | BufferUsageFlagBit::TRANSFER_DST | BufferUsageFlagBit::STORAGE;
        desc.memory = memory;
        const auto res = backend.CreateBuffer(desc);
        EXPECT_TRUE(std::holds_alternative<BufferHandle>(res));
        return std::holds_alternative<BufferHandle>(res) ? std::get<BufferHandle>(res) : BufferHandle{};
    }

    std::shared_ptr<const FrozenFrameGraph> BuildCopyGraph(uint64_t graphId, BufferHandle src, BufferHandle dst, uint64_t size)
    {
        FrameGraphData data{};

        FrameGraphBuffer srcDecl{};
        srcDecl.buffer      = src;
        srcDecl.usage       = BufferUsageFlagBit::TRANSFER_SRC | BufferUsageFlagBit::TRANSFER_DST | BufferUsageFlagBit::STORAGE;
        srcDecl.size        = size;
        srcDecl.initial     = CopyBufferState::COMMON;
        srcDecl.final       = CopyBufferState::COMMON;
        srcDecl.initialized = true;
        data.buffers.push_back(srcDecl);

        FrameGraphBuffer dstDecl{};
        dstDecl.buffer      = dst;
        dstDecl.usage       = BufferUsageFlagBit::TRANSFER_SRC | BufferUsageFlagBit::TRANSFER_DST | BufferUsageFlagBit::STORAGE;
        dstDecl.size        = size;
        dstDecl.initial     = CopyBufferState::COMMON;
        dstDecl.final       = CopyBufferState::COMMON;
        dstDecl.initialized = false;
        data.buffers.push_back(dstDecl);

        BufferCopyPass pass{};
        pass.source            = GraphBufferHandle{graphId, 0u};
        pass.destination       = GraphBufferHandle{graphId, 1u};
        pass.sourceOffset      = 0u;
        pass.destinationOffset = 0u;
        pass.size              = size;
        pass.sideEffect        = true;
        data.passes.emplace_back(pass);
        data.exports.push_back(GraphBufferExport{pass.destination, 0u, size});

        return std::make_shared<const FrozenFrameGraph>(graphId, std::move(data));
    }

    std::unique_ptr<IFrameContext> CreateReadyContext(IRenderBackend &backend, uint32_t inflightFrames = 3)
    {
        FrameContextInit init{};
        init.inflightFrames = inflightFrames;
        auto res            = backend.CreateFrameContext(init);
        EXPECT_TRUE(std::holds_alternative<std::unique_ptr<IFrameContext>>(res));
        if (!std::holds_alternative<std::unique_ptr<IFrameContext>>(res)) {
            return nullptr;
        }
        auto ctx = std::move(std::get<std::unique_ptr<IFrameContext>>(res));
        EXPECT_NE(ctx, nullptr);
        return ctx;
    }

    struct SubmittedSlotInfo {
        BackendFrameSlot slot;
        SubmissionToken  token;
        uint64_t         expectedValue = 0;
        bool             ok            = false;
    };

    SubmittedSlotInfo SubmitSingleCopyFrame(IFrameContext &ctx, uint64_t graphId, BufferHandle src, BufferHandle dst, uint64_t size)
    {
        SubmittedSlotInfo out{};
        const auto        slotRes = ctx.BeginSlot();
        EXPECT_TRUE(std::holds_alternative<BackendFrameSlot>(slotRes));
        if (!std::holds_alternative<BackendFrameSlot>(slotRes)) {
            return out;
        }
        out.slot          = std::get<BackendFrameSlot>(slotRes);
        out.expectedValue = ctx.ExpectedValue(out.slot);
        EXPECT_GT(out.expectedValue, 0u);

        const auto graph = BuildCopyGraph(graphId, src, dst, size);
        auto       comp  = ctx.Compile(out.slot, graph);
        EXPECT_TRUE(std::holds_alternative<std::unique_ptr<BackendCompiledFrame>>(comp));
        if (!std::holds_alternative<std::unique_ptr<BackendCompiledFrame>>(comp)) {
            (void)ctx.Discard(out.slot);
            return out;
        }
        auto       compiled = std::move(std::get<std::unique_ptr<BackendCompiledFrame>>(comp));
        const auto disp     = ctx.Dispatch(compiled, nullptr);
        EXPECT_TRUE(std::holds_alternative<EncodingTicket>(disp));
        if (!std::holds_alternative<EncodingTicket>(disp)) {
            (void)ctx.Discard(out.slot);
            return out;
        }
        const auto ticket   = std::get<EncodingTicket>(disp);
        const auto deadline = std::chrono::steady_clock::now() + 5s;
        auto       coll     = ctx.TryCollect(ticket);
        while (std::holds_alternative<FramePending>(coll) && std::chrono::steady_clock::now() < deadline) {
            std::this_thread::yield();
            coll = ctx.TryCollect(ticket);
        }
        EXPECT_TRUE(std::holds_alternative<std::unique_ptr<RecordedFrame>>(coll));
        if (!std::holds_alternative<std::unique_ptr<RecordedFrame>>(coll)) {
            (void)ctx.Discard(out.slot);
            return out;
        }
        auto       recorded = std::move(std::get<std::unique_ptr<RecordedFrame>>(coll));
        const auto sub      = ctx.Submit(recorded);
        EXPECT_TRUE(std::holds_alternative<SubmissionAccepted>(sub));
        if (!std::holds_alternative<SubmissionAccepted>(sub)) {
            (void)ctx.Discard(out.slot);
            return out;
        }
        out.token = std::get<SubmissionAccepted>(sub).token;
        out.ok    = true;
        return out;
    }

    SyncPoint SubmitZeroCopyBufferUpload(IRenderBackend &backend, BufferHandle dst, uint8_t fillByte, uint64_t size)
    {
        const auto stgRes = backend.AcquireUploadStaging(size, 64u);
        EXPECT_TRUE(std::holds_alternative<UploadStaging>(stgRes));
        if (!std::holds_alternative<UploadStaging>(stgRes)) {
            return {};
        }
        const auto staging = std::get<UploadStaging>(stgRes);
        EXPECT_TRUE(staging.IsValid());
        std::memset(staging.cpuPtr, fillByte, static_cast<size_t>(size));

        UploadCommand cmd{};
        cmd.kind          = UploadCommandKind::BUFFER;
        cmd.stagingToken  = staging.token;
        cmd.stagingOffset = 0u;
        cmd.byteSize      = size;
        cmd.dstBuffer     = dst;
        cmd.dstOffset     = 0u;
        const std::array<UploadCommand, 1> cmds{cmd};
        const auto                         subRes = backend.SubmitUploads(cmds, QueueClass::TRANSFER);
        EXPECT_TRUE(std::holds_alternative<SyncPoint>(subRes));
        return std::holds_alternative<SyncPoint>(subRes) ? std::get<SyncPoint>(subRes) : SyncPoint{};
    }

} // namespace

TEST(TimelineRetireBlindTest, SyncPointAndResourceLastUseBasics)
{
    const SyncPoint defaultPoint{};
    EXPECT_EQ(defaultPoint.timeline, INVALID_TIMELINE_ID);
    EXPECT_EQ(defaultPoint.value, 0u);
    EXPECT_FALSE(defaultPoint.IsValid());

    const SyncPoint zeroVal{0u, 0u};
    EXPECT_FALSE(zeroVal.IsValid());

    const SyncPoint invalidTl{INVALID_TIMELINE_ID, 42u};
    EXPECT_FALSE(invalidTl.IsValid());

    const SyncPoint validPt{3u, 7u};
    EXPECT_TRUE(validPt.IsValid());

    ResourceLastUse lastUse;
    EXPECT_TRUE(lastUse.Empty());

    // Invalid timeline IDs and zero values must be ignored.
    lastUse.Record(INVALID_TIMELINE_ID, 100u);
    lastUse.Record(1u, 0u);
    EXPECT_TRUE(lastUse.Empty());

    // Per-timeline maximum tracking ignores smaller/equal values and keeps the highest.
    lastUse.Record(1u, 10u);
    lastUse.Record(1u, 4u);
    lastUse.Record(1u, 10u);
    lastUse.Record(1u, 25u);
    ASSERT_EQ(lastUse.points.size(), 1u);
    EXPECT_EQ(lastUse.points[0], (SyncPoint{1u, 25u}));

    // Exceed SmallVector<SyncPoint, 4> inline capacity to verify heap spillover + copy/move.
    lastUse.Record(2u, 3u);
    lastUse.Record(3u, 9u);
    lastUse.Record(4u, 12u);
    lastUse.Record(5u, 7u);
    lastUse.Record(2u, 15u);
    lastUse.Record(5u, 2u);
    ASSERT_EQ(lastUse.points.size(), 5u);

    const ResourceLastUse copied(lastUse);
    EXPECT_EQ(copied.points.size(), 5u);

    ResourceLastUse assigned;
    assigned = copied;
    ASSERT_EQ(assigned.points.size(), 5u);

    const RetireSet retired = assigned.ToRetireSet();
    EXPECT_FALSE(retired.Empty());
    ASSERT_EQ(retired.points.size(), 5u);

    const RetireSet retiredCopy(retired);
    RetireSet       retiredAssigned;
    retiredAssigned = retiredCopy;
    ASSERT_EQ(retiredAssigned.points.size(), 5u);

    auto findValue = [&](TimelineId tl) -> uint64_t {
        for (const auto &pt : retiredAssigned.points) {
            if (pt.timeline == tl) {
                return pt.value;
            }
        }
        return 0u;
    };
    EXPECT_EQ(findValue(1u), 25u);
    EXPECT_EQ(findValue(2u), 15u);
    EXPECT_EQ(findValue(3u), 9u);
    EXPECT_EQ(findValue(4u), 12u);
    EXPECT_EQ(findValue(5u), 7u);

    lastUse.Clear();
    EXPECT_TRUE(lastUse.Empty());
    EXPECT_TRUE(lastUse.ToRetireSet().Empty());
}

TEST(TimelineRetireBlindTest, EmptyRetireSetAndZeroPointsAreImmediatelyRetired)
{
    MockRenderBackend backend(MakeManualCompleteConfig());
    const auto        uploadTl = backend.GetUploadTimelineId();
    EXPECT_NE(uploadTl, INVALID_TIMELINE_ID);

    EXPECT_TRUE(backend.IsRetired(RetireSet{}));
    EXPECT_TRUE(backend.IsPointCompleted(SyncPoint{INVALID_TIMELINE_ID, 0u}));
    EXPECT_TRUE(backend.IsPointCompleted(SyncPoint{uploadTl, 0u}));

    std::atomic<uint32_t> called{0u};
    backend.EnqueueRetire(RetireSet{}, [&called]() { called.fetch_add(1u, std::memory_order_relaxed); });
    EXPECT_EQ(backend.ReclaimRetired(), 1u);
    EXPECT_EQ(called.load(), 1u);
    EXPECT_EQ(backend.ReclaimRetired(), 0u);
}

TEST(TimelineRetireBlindTest, UploadCompletingAheadOfInFlightGraphicsDoesNotAdvanceGraphicsTimeline)
{
    MockRenderBackend backend(MakeManualCompleteConfig(4u));
    const auto        ctxA = CreateReadyContext(backend, 4u);
    ASSERT_NE(ctxA, nullptr);

    const TimelineId gfxTl    = ctxA->GetTimelineId();
    const TimelineId uploadTl = backend.GetUploadTimelineId();
    EXPECT_NE(gfxTl, INVALID_TIMELINE_ID);
    EXPECT_NE(uploadTl, INVALID_TIMELINE_ID);
    EXPECT_NE(gfxTl, uploadTl);

    const BufferHandle srcBuf    = CreateCopyBuffer(backend, 256u);
    const BufferHandle dstBuf    = CreateCopyBuffer(backend, 256u);
    const BufferHandle uploadBuf = CreateCopyBuffer(backend, 256u);
    ASSERT_TRUE(srcBuf.IsValid() && dstBuf.IsValid() && uploadBuf.IsValid());

    // Submit graphics frame 1 and leave it in flight.
    const auto frame1 = SubmitSingleCopyFrame(*ctxA, 100u, srcBuf, dstBuf, 256u);
    ASSERT_TRUE(frame1.ok);
    EXPECT_LT(ctxA->CompletedValue(), frame1.expectedValue);

    const RetireSet retireWhileGfxInFlight = backend.CaptureRetireSet();
    EXPECT_FALSE(backend.IsRetired(retireWhileGfxInFlight));
    EXPECT_FALSE(backend.IsPointCompleted(SyncPoint{gfxTl, frame1.expectedValue}));

    std::atomic<bool> graphicsResourceReleased{false};
    backend.EnqueueRetire(retireWhileGfxInFlight, [&]() { graphicsResourceReleased.store(true, std::memory_order_release); });
    EXPECT_EQ(backend.ReclaimRetired(), 0u);
    EXPECT_FALSE(graphicsResourceReleased.load());

    // Execute 6 uploads so upload timeline value strictly exceeds graphics frame expectedValue.
    uint64_t  prevUploadVal = 0u;
    SyncPoint lastUploadSync{};
    for (uint32_t i = 0; i < 6u; ++i) {
        const auto pt = SubmitZeroCopyBufferUpload(backend, uploadBuf, static_cast<uint8_t>(0x10u + i), 256u);
        ASSERT_TRUE(pt.IsValid());
        EXPECT_EQ(pt.timeline, uploadTl);
        EXPECT_GT(pt.value, prevUploadVal);
        prevUploadVal  = pt.value;
        lastUploadSync = pt;
    }
    EXPECT_GT(lastUploadSync.value, frame1.expectedValue);

    // Completing uploads on uploadTimeline must NOT advance ctxA or retire gfx-referenced resources.
    EXPECT_EQ(backend.QueryUpload(lastUploadSync), UploadStatus::COMPLETE);
    EXPECT_TRUE(backend.IsPointCompleted(lastUploadSync));
    EXPECT_LT(ctxA->CompletedValue(), frame1.expectedValue);
    EXPECT_FALSE(backend.IsPointCompleted(SyncPoint{gfxTl, frame1.expectedValue}));
    EXPECT_FALSE(backend.IsRetired(retireWhileGfxInFlight));
    EXPECT_EQ(backend.ReclaimRetired(), 0u);
    EXPECT_FALSE(graphicsResourceReleased.load());

    // Now finish graphics frame 1 on ctxA; retirement must unlock cleanly.
    ctxA->WaitIdle();
    EXPECT_GE(ctxA->CompletedValue(), frame1.expectedValue);
    EXPECT_TRUE(backend.IsPointCompleted(SyncPoint{gfxTl, frame1.expectedValue}));
    EXPECT_TRUE(backend.IsRetired(retireWhileGfxInFlight));
    EXPECT_GE(backend.ReclaimRetired(), 1u);
    EXPECT_TRUE(graphicsResourceReleased.load());

    EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(backend.DestroyBuffer(srcBuf)));
    EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(backend.DestroyBuffer(dstBuf)));
    EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(backend.DestroyBuffer(uploadBuf)));
    backend.WaitIdle();
    (void)backend.ReclaimRetired();
}

TEST(TimelineRetireBlindTest, ActivelyEncodingSlotCapturedByRetireSetPreventsPrematureRetirement)
{
    MockRenderBackend backend(MakeManualCompleteConfig(3u));
    const auto        ctxA = CreateReadyContext(backend, 3u);
    const auto        ctxB = CreateReadyContext(backend, 3u);
    ASSERT_NE(ctxA, nullptr);
    ASSERT_NE(ctxB, nullptr);

    const BufferHandle srcBuf = CreateCopyBuffer(backend, 128u);
    const BufferHandle dstBuf = CreateCopyBuffer(backend, 128u);

    // Complete frame 1 on ctxA first so baseline completed > 0.
    const auto frame1 = SubmitSingleCopyFrame(*ctxA, 200u, srcBuf, dstBuf, 128u);
    ASSERT_TRUE(frame1.ok);
    ctxA->WaitIdle();
    EXPECT_GE(ctxA->CompletedValue(), frame1.expectedValue);

    // Begin frame 2 on ctxA (actively encoding, NOT submitted yet).
    const auto slot2Res = ctxA->BeginSlot();
    ASSERT_TRUE(std::holds_alternative<BackendFrameSlot>(slot2Res));
    const auto     slot2 = std::get<BackendFrameSlot>(slot2Res);
    const uint64_t val2  = ctxA->ExpectedValue(slot2);
    EXPECT_GT(val2, ctxA->CompletedValue());

    // CaptureRetireSet must include the actively encoding slot2 value.
    const RetireSet rs = backend.CaptureRetireSet();
    EXPECT_FALSE(backend.IsRetired(rs));
    EXPECT_FALSE(backend.IsPointCompleted(SyncPoint{ctxA->GetTimelineId(), val2}));

    std::atomic<bool> released{false};
    backend.EnqueueRetire(rs, [&]() { released.store(true, std::memory_order_release); });

    // Completing frames on ctxB and uploads must not retire ctxA's actively encoding slot.
    const auto otherFrame = SubmitSingleCopyFrame(*ctxB, 201u, srcBuf, dstBuf, 128u);
    ASSERT_TRUE(otherFrame.ok);
    ctxB->WaitIdle();
    (void)SubmitZeroCopyBufferUpload(backend, srcBuf, 0x55u, 128u);
    EXPECT_FALSE(backend.IsRetired(rs));
    EXPECT_EQ(backend.ReclaimRetired(), 0u);
    EXPECT_FALSE(released.load());

    // Compile, dispatch, collect, and submit slot2, then complete ctxA.
    const auto graph2 = BuildCopyGraph(202u, srcBuf, dstBuf, 128u);
    auto       comp2  = ctxA->Compile(slot2, graph2);
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<BackendCompiledFrame>>(comp2));
    auto       compiled2 = std::move(std::get<std::unique_ptr<BackendCompiledFrame>>(comp2));
    const auto disp2     = ctxA->Dispatch(compiled2, nullptr);
    ASSERT_TRUE(std::holds_alternative<EncodingTicket>(disp2));
    auto coll2 = ctxA->TryCollect(std::get<EncodingTicket>(disp2));
    while (std::holds_alternative<FramePending>(coll2)) {
        std::this_thread::yield();
        coll2 = ctxA->TryCollect(std::get<EncodingTicket>(disp2));
    }
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<RecordedFrame>>(coll2));
    auto       recorded2 = std::move(std::get<std::unique_ptr<RecordedFrame>>(coll2));
    const auto sub2      = ctxA->Submit(recorded2);
    ASSERT_TRUE(std::holds_alternative<SubmissionAccepted>(sub2));

    // Still in flight until ctxA completes.
    EXPECT_FALSE(backend.IsRetired(rs));
    ctxA->WaitIdle();
    EXPECT_TRUE(backend.IsRetired(rs));
    EXPECT_GE(backend.ReclaimRetired(), 1u);
    EXPECT_TRUE(released.load());

    (void)backend.DestroyBuffer(srcBuf);
    (void)backend.DestroyBuffer(dstBuf);
    backend.WaitIdle();
}

TEST(TimelineRetireBlindTest, ActivelyEncodingSlotRetiredCleanlyOnDiscardWhenIdle)
{
    MockRenderBackend backend(MakeManualCompleteConfig(3u));
    const auto        ctx = CreateReadyContext(backend, 3u);
    ASSERT_NE(ctx, nullptr);

    const auto slotRes = ctx->BeginSlot();
    ASSERT_TRUE(std::holds_alternative<BackendFrameSlot>(slotRes));
    const auto     slot = std::get<BackendFrameSlot>(slotRes);
    const uint64_t val  = ctx->ExpectedValue(slot);
    EXPECT_GT(val, ctx->CompletedValue());

    ResourceLastUse lastUse;
    lastUse.Record(ctx->GetTimelineId(), val);
    const RetireSet captured = backend.CaptureRetireSet();
    EXPECT_FALSE(backend.IsRetired(captured));
    EXPECT_FALSE(backend.IsRetired(lastUse.ToRetireSet()));

    std::atomic<bool> released{false};
    backend.EnqueueRetire(lastUse.ToRetireSet(), [&]() { released.store(true, std::memory_order_release); });

    // Discard while no earlier frame is in flight and context remains idle.
    const auto discRes = ctx->Discard(slot);
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(discRes));

    EXPECT_GE(ctx->CompletedValue(), val);
    EXPECT_TRUE(backend.IsPointCompleted(SyncPoint{ctx->GetTimelineId(), val}));
    EXPECT_TRUE(backend.IsRetired(captured));
    EXPECT_TRUE(backend.IsRetired(lastUse.ToRetireSet()));
    EXPECT_GE(backend.ReclaimRetired(), 1u);
    EXPECT_TRUE(released.load());
}

TEST(TimelineRetireBlindTest, DiscardAfterInFlightSubmissionAdvancesOnceEarlierFramesFinish)
{
    MockRenderBackend backend(MakeManualCompleteConfig(4u));
    const auto        ctx = CreateReadyContext(backend, 4u);
    ASSERT_NE(ctx, nullptr);

    const BufferHandle srcBuf = CreateCopyBuffer(backend, 128u);
    const BufferHandle dstBuf = CreateCopyBuffer(backend, 128u);

    // Frame 1 is submitted and remains in flight on GPU.
    const auto frame1 = SubmitSingleCopyFrame(*ctx, 300u, srcBuf, dstBuf, 128u);
    ASSERT_TRUE(frame1.ok);

    // Frame 2 is begun, stamped into ResourceLastUse, and immediately discarded while context goes idle.
    const auto slot2Res = ctx->BeginSlot();
    ASSERT_TRUE(std::holds_alternative<BackendFrameSlot>(slot2Res));
    const auto     slot2 = std::get<BackendFrameSlot>(slot2Res);
    const uint64_t val2  = ctx->ExpectedValue(slot2);
    EXPECT_GT(val2, frame1.expectedValue);

    ResourceLastUse stamped;
    stamped.Record(ctx->GetTimelineId(), val2);
    const RetireSet captured = backend.CaptureRetireSet();

    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(ctx->Discard(slot2)));

    // Frame 1 is still in flight, so completed must NOT skip past frame 1 yet.
    EXPECT_LT(ctx->CompletedValue(), frame1.expectedValue);
    EXPECT_FALSE(backend.IsPointCompleted(SyncPoint{ctx->GetTimelineId(), frame1.expectedValue}));
    EXPECT_FALSE(backend.IsPointCompleted(SyncPoint{ctx->GetTimelineId(), val2}));
    EXPECT_FALSE(backend.IsRetired(captured));
    EXPECT_FALSE(backend.IsRetired(stamped.ToRetireSet()));

    std::atomic<bool> released{false};
    backend.EnqueueRetire(stamped.ToRetireSet(), [&]() { released.store(true, std::memory_order_release); });
    EXPECT_EQ(backend.ReclaimRetired(), 0u);

    // Complete frame 1 with zero subsequent submissions; completed must automatically advance over discarded frame 2.
    backend.CompleteUpTo(frame1.token.serial);
    std::array<FrameCompletion, 4> polled{};
    const size_t                   polledCount = ctx->PollCompleted(polled);
    EXPECT_EQ(polledCount, 1u);
    EXPECT_GE(ctx->CompletedValue(), val2);
    EXPECT_TRUE(backend.IsPointCompleted(SyncPoint{ctx->GetTimelineId(), val2}));
    EXPECT_TRUE(backend.IsRetired(captured));
    EXPECT_TRUE(backend.IsRetired(stamped.ToRetireSet()));
    EXPECT_GE(backend.ReclaimRetired(), 1u);
    EXPECT_TRUE(released.load());

    (void)backend.DestroyBuffer(srcBuf);
    (void)backend.DestroyBuffer(dstBuf);
}

TEST(TimelineRetireBlindTest, MultipleConsecutiveDiscardsAfterInFlightSubmission)
{
    MockRenderBackend backend(MakeManualCompleteConfig(4u));
    const auto        ctx = CreateReadyContext(backend, 4u);
    ASSERT_NE(ctx, nullptr);

    const BufferHandle srcBuf = CreateCopyBuffer(backend, 64u);
    const BufferHandle dstBuf = CreateCopyBuffer(backend, 64u);

    const auto frame1 = SubmitSingleCopyFrame(*ctx, 310u, srcBuf, dstBuf, 64u);
    ASSERT_TRUE(frame1.ok);

    std::vector<uint64_t> discardedVals;
    for (uint32_t i = 0; i < 3u; ++i) {
        const auto slotRes = ctx->BeginSlot();
        ASSERT_TRUE(std::holds_alternative<BackendFrameSlot>(slotRes));
        const auto slot = std::get<BackendFrameSlot>(slotRes);
        discardedVals.push_back(ctx->ExpectedValue(slot));
        ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(ctx->Discard(slot)));
    }
    EXPECT_LT(frame1.expectedValue, discardedVals[0]);
    EXPECT_LT(discardedVals[0], discardedVals[1]);
    EXPECT_LT(discardedVals[1], discardedVals[2]);

    ResourceLastUse lastUse;
    lastUse.Record(ctx->GetTimelineId(), discardedVals.back());
    EXPECT_FALSE(backend.IsRetired(lastUse.ToRetireSet()));

    ctx->WaitIdle();
    EXPECT_GE(ctx->CompletedValue(), discardedVals.back());
    EXPECT_TRUE(backend.IsRetired(lastUse.ToRetireSet()));

    (void)backend.DestroyBuffer(srcBuf);
    (void)backend.DestroyBuffer(dstBuf);
}

TEST(TimelineRetireBlindTest, InterleavedSubmitDiscardSubmitAdvancesInStrictOrder)
{
    MockRenderBackend backend(MakeManualCompleteConfig(4u));
    const auto        ctx = CreateReadyContext(backend, 4u);
    ASSERT_NE(ctx, nullptr);

    const BufferHandle srcBuf = CreateCopyBuffer(backend, 64u);
    const BufferHandle dstBuf = CreateCopyBuffer(backend, 64u);

    // Submit frame 1 -> begin+discard frame 2 -> submit frame 3.
    const auto frame1 = SubmitSingleCopyFrame(*ctx, 320u, srcBuf, dstBuf, 64u);
    ASSERT_TRUE(frame1.ok);

    const auto slot2Res = ctx->BeginSlot();
    ASSERT_TRUE(std::holds_alternative<BackendFrameSlot>(slot2Res));
    const auto     slot2 = std::get<BackendFrameSlot>(slot2Res);
    const uint64_t val2  = ctx->ExpectedValue(slot2);
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(ctx->Discard(slot2)));

    const auto frame3 = SubmitSingleCopyFrame(*ctx, 321u, srcBuf, dstBuf, 64u);
    ASSERT_TRUE(frame3.ok);
    EXPECT_GT(frame3.expectedValue, val2);

    // Completing only frame 1 advances past frame 1 and discarded frame 2, but NOT frame 3.
    backend.CompleteUpTo(frame1.token.serial);
    std::array<FrameCompletion, 4> polled{};
    const size_t                   firstPolled = ctx->PollCompleted(polled);
    EXPECT_EQ(firstPolled, 1u);
    EXPECT_EQ(ctx->CompletedValue(), val2);
    EXPECT_TRUE(backend.IsPointCompleted(SyncPoint{ctx->GetTimelineId(), val2}));
    EXPECT_FALSE(backend.IsPointCompleted(SyncPoint{ctx->GetTimelineId(), frame3.expectedValue}));

    // Completing frame 3 now finishes timeline through frame 3.
    ctx->WaitIdle();
    EXPECT_GE(ctx->CompletedValue(), frame3.expectedValue);
    EXPECT_TRUE(backend.IsPointCompleted(SyncPoint{ctx->GetTimelineId(), frame3.expectedValue}));
    const size_t secondPolled = ctx->PollCompleted(polled);
    EXPECT_EQ(secondPolled, 1u);
    EXPECT_EQ(polled[0].token, frame3.token);

    (void)backend.DestroyBuffer(srcBuf);
    (void)backend.DestroyBuffer(dstBuf);
}

TEST(TimelineRetireBlindTest, DiscardInvalidAndDuplicateSlotRejected)
{
    MockRenderBackend backend(MakeManualCompleteConfig(2u));
    const auto        ctx = CreateReadyContext(backend, 2u);
    ASSERT_NE(ctx, nullptr);

    const BufferHandle srcBuf = CreateCopyBuffer(backend, 64u);
    const BufferHandle dstBuf = CreateCopyBuffer(backend, 64u);

    // Default invalid slot rejected.
    EXPECT_TRUE(std::holds_alternative<FrameError>(ctx->Discard(BackendFrameSlot{})));

    // Stale-generation slot rejected.
    BackendFrameSlot staleSlot{};
    staleSlot.slot       = 0u;
    staleSlot.generation = 999u;
    EXPECT_TRUE(std::holds_alternative<FrameError>(ctx->Discard(staleSlot)));

    // Double discard rejected without corrupting completed value.
    const auto slotRes = ctx->BeginSlot();
    ASSERT_TRUE(std::holds_alternative<BackendFrameSlot>(slotRes));
    const auto     slot = std::get<BackendFrameSlot>(slotRes);
    const uint64_t val  = ctx->ExpectedValue(slot);
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(ctx->Discard(slot)));
    EXPECT_GE(ctx->CompletedValue(), val);
    EXPECT_TRUE(std::holds_alternative<FrameError>(ctx->Discard(slot)));

    // Discarding an already submitted slot is rejected.
    const auto submitted = SubmitSingleCopyFrame(*ctx, 330u, srcBuf, dstBuf, 64u);
    ASSERT_TRUE(submitted.ok);
    EXPECT_TRUE(std::holds_alternative<FrameError>(ctx->Discard(submitted.slot)));

    ctx->WaitIdle();
    (void)backend.DestroyBuffer(srcBuf);
    (void)backend.DestroyBuffer(dstBuf);
}

TEST(TimelineRetireBlindTest, TwoFrameContextsInterleavedSubmissionsAdvanceIndependently)
{
    MockRenderBackend backend(MakeManualCompleteConfig(4u));
    const auto        ctxA = CreateReadyContext(backend, 4u);
    const auto        ctxB = CreateReadyContext(backend, 4u);
    ASSERT_NE(ctxA, nullptr);
    ASSERT_NE(ctxB, nullptr);
    EXPECT_NE(ctxA->GetTimelineId(), ctxB->GetTimelineId());

    const BufferHandle srcA = CreateCopyBuffer(backend, 64u);
    const BufferHandle dstA = CreateCopyBuffer(backend, 64u);
    const BufferHandle srcB = CreateCopyBuffer(backend, 64u);
    const BufferHandle dstB = CreateCopyBuffer(backend, 64u);

    const auto a1 = SubmitSingleCopyFrame(*ctxA, 400u, srcA, dstA, 64u);
    const auto b1 = SubmitSingleCopyFrame(*ctxB, 401u, srcB, dstB, 64u);
    const auto a2 = SubmitSingleCopyFrame(*ctxA, 402u, srcA, dstA, 64u);
    const auto b2 = SubmitSingleCopyFrame(*ctxB, 403u, srcB, dstB, 64u);
    ASSERT_TRUE(a1.ok && b1.ok && a2.ok && b2.ok);

    const RetireSet bothRs = backend.CaptureRetireSet();
    EXPECT_FALSE(backend.IsRetired(bothRs));

    // Completing only ctxB must advance ctxB completely while leaving ctxA in flight.
    ctxB->WaitIdle();
    EXPECT_GE(ctxB->CompletedValue(), b2.expectedValue);
    EXPECT_TRUE(backend.IsPointCompleted(SyncPoint{ctxB->GetTimelineId(), b2.expectedValue}));
    EXPECT_LT(ctxA->CompletedValue(), a1.expectedValue);
    EXPECT_FALSE(backend.IsPointCompleted(SyncPoint{ctxA->GetTimelineId(), a1.expectedValue}));
    EXPECT_FALSE(backend.IsPointCompleted(SyncPoint{ctxA->GetTimelineId(), a2.expectedValue}));
    EXPECT_FALSE(backend.IsRetired(bothRs));

    ctxA->WaitIdle();
    EXPECT_GE(ctxA->CompletedValue(), a2.expectedValue);
    EXPECT_TRUE(backend.IsPointCompleted(SyncPoint{ctxA->GetTimelineId(), a2.expectedValue}));
    EXPECT_TRUE(backend.IsRetired(bothRs));

    (void)backend.DestroyBuffer(srcA);
    (void)backend.DestroyBuffer(dstA);
    (void)backend.DestroyBuffer(srcB);
    (void)backend.DestroyBuffer(dstB);
}

TEST(TimelineRetireBlindTest, TerminatedContextAfterWaitIdleCountsAsRetired)
{
    MockRenderBackend backend(MakeManualCompleteConfig(3u));
    auto              ctxA = CreateReadyContext(backend, 3u);
    auto              ctxB = CreateReadyContext(backend, 3u);
    ASSERT_NE(ctxA, nullptr);
    ASSERT_NE(ctxB, nullptr);

    const BufferHandle srcBuf = CreateCopyBuffer(backend, 64u);
    const BufferHandle dstBuf = CreateCopyBuffer(backend, 64u);

    const TimelineId tlB = ctxB->GetTimelineId();
    const auto       b1  = SubmitSingleCopyFrame(*ctxB, 450u, srcBuf, dstBuf, 64u);
    ASSERT_TRUE(b1.ok);

    const RetireSet rsWithB = backend.CaptureRetireSet();
    EXPECT_FALSE(backend.IsRetired(rsWithB));

    std::atomic<bool> released{false};
    backend.EnqueueRetire(rsWithB, [&]() { released.store(true, std::memory_order_release); });

    // WaitIdle and destroy ctxB; its terminated timeline must count as completed.
    ctxB->WaitIdle();
    ctxB.reset();

    EXPECT_TRUE(backend.IsPointCompleted(SyncPoint{tlB, b1.expectedValue}));
    EXPECT_TRUE(backend.IsRetired(rsWithB));
    EXPECT_GE(backend.ReclaimRetired(), 1u);
    EXPECT_TRUE(released.load());

    // Creating a new context afterwards succeeds with a valid timeline.
    auto ctxC = CreateReadyContext(backend, 3u);
    ASSERT_NE(ctxC, nullptr);
    EXPECT_NE(ctxC->GetTimelineId(), INVALID_TIMELINE_ID);
    EXPECT_NE(ctxC->GetTimelineId(), ctxA->GetTimelineId());

    const auto c1 = SubmitSingleCopyFrame(*ctxC, 451u, srcBuf, dstBuf, 64u);
    ASSERT_TRUE(c1.ok);
    ctxC->WaitIdle();
    EXPECT_GE(ctxC->CompletedValue(), c1.expectedValue);

    (void)backend.DestroyBuffer(srcBuf);
    (void)backend.DestroyBuffer(dstBuf);
}

TEST(TimelineRetireBlindTest, ReclaimRetiredRunsReleasersStrictlyOutsideBackendLocks)
{
    MockRenderBackend backend(MakeManualCompleteConfig(2u));
    const BufferHandle tempBuf = CreateCopyBuffer(backend, 256u);
    ASSERT_TRUE(tempBuf.IsValid());

    std::atomic<uint32_t> callbacksRun{0u};
    std::atomic<bool>     nestedRan{false};
    BufferHandle          createdInsideCallback{};

    // Releaser 1 re-enters CaptureRetireSet / IsRetired / IsPointCompleted.
    backend.EnqueueRetire(RetireSet{}, [&]() {
        const RetireSet snap = backend.CaptureRetireSet();
        EXPECT_TRUE(backend.IsRetired(snap));
        EXPECT_TRUE(backend.IsPointCompleted(SyncPoint{backend.GetUploadTimelineId(), 0u}));
        callbacksRun.fetch_add(1u, std::memory_order_relaxed);
    });

    // Releaser 2 re-enters DestroyBuffer and CreateBuffer (resource table locks).
    backend.EnqueueRetire(RetireSet{}, [&]() {
        const auto destroyRes = backend.DestroyBuffer(tempBuf);
        EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(destroyRes));
        createdInsideCallback = CreateCopyBuffer(backend, 128u);
        EXPECT_TRUE(createdInsideCallback.IsValid());
        callbacksRun.fetch_add(1u, std::memory_order_relaxed);
    });

    // Releaser 3 enqueues another retirement while ReclaimRetired is executing.
    backend.EnqueueRetire(RetireSet{}, [&]() {
        backend.EnqueueRetire(RetireSet{}, [&]() { nestedRan.store(true, std::memory_order_release); });
        callbacksRun.fetch_add(1u, std::memory_order_relaxed);
    });

    // Releaser 4 acquires and releases upload staging from inside a releaser.
    backend.EnqueueRetire(RetireSet{}, [&]() {
        const auto stgRes = backend.AcquireUploadStaging(256u, 64u);
        ASSERT_TRUE(std::holds_alternative<UploadStaging>(stgRes));
        const auto relRes = backend.ReleaseUploadStaging(std::get<UploadStaging>(stgRes).token);
        EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(relRes));
        callbacksRun.fetch_add(1u, std::memory_order_relaxed);
    });

    const size_t firstReclaimed = backend.ReclaimRetired();
    EXPECT_GE(firstReclaimed, 4u);
    EXPECT_EQ(callbacksRun.load(), 4u);

    if (!nestedRan.load()) {
        EXPECT_GE(backend.ReclaimRetired(), 1u);
    }
    EXPECT_TRUE(nestedRan.load());

    if (createdInsideCallback.IsValid()) {
        EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(backend.DestroyBuffer(createdInsideCallback)));
    }
    backend.WaitIdle();
    (void)backend.ReclaimRetired();
}

TEST(TimelineRetireBlindTest, PreSubmitUploadFailuresDoNotConsumeUploadTimeline)
{
    MockRenderBackend  backend(MakeManualCompleteConfig(2u));
    const BufferHandle validBuf = CreateCopyBuffer(backend, 256u);
    ASSERT_TRUE(validBuf.IsValid());

    BackendBufferDesc noTransferDesc{};
    noTransferDesc.size  = 256u;
    noTransferDesc.usage = BufferUsageFlagBit::STORAGE;
    const auto noDstRes  = backend.CreateBuffer(noTransferDesc);
    ASSERT_TRUE(std::holds_alternative<BufferHandle>(noDstRes));
    const auto noTransferBuf = std::get<BufferHandle>(noDstRes);

    // Baseline valid upload establishes value N.
    const SyncPoint u1 = SubmitZeroCopyBufferUpload(backend, validBuf, 0x11u, 128u);
    ASSERT_TRUE(u1.IsValid());
    const TimelineId uploadTl = backend.GetUploadTimelineId();
    EXPECT_EQ(u1.timeline, uploadTl);

    // 1. Empty upload commands span.
    EXPECT_TRUE(std::holds_alternative<FrameError>(backend.SubmitUploads({}, QueueClass::TRANSFER)));

    // 2. Invalid staging token 0.
    {
        UploadCommand bad{};
        bad.kind         = UploadCommandKind::BUFFER;
        bad.stagingToken = 0u;
        bad.byteSize     = 64u;
        bad.dstBuffer    = validBuf;
        const std::array<UploadCommand, 1> cmds{bad};
        EXPECT_TRUE(std::holds_alternative<FrameError>(backend.SubmitUploads(cmds, QueueClass::TRANSFER)));
    }

    // 3. Unknown staging token.
    {
        UploadCommand bad{};
        bad.kind         = UploadCommandKind::BUFFER;
        bad.stagingToken = 0xDEADCAFE1234ull;
        bad.byteSize     = 64u;
        bad.dstBuffer    = validBuf;
        const std::array<UploadCommand, 1> cmds{bad};
        EXPECT_TRUE(std::holds_alternative<FrameError>(backend.SubmitUploads(cmds, QueueClass::TRANSFER)));
    }

    // Acquire valid staging to test command-level validation failures without advancing timeline.
    const auto stgRes = backend.AcquireUploadStaging(256u, 64u);
    ASSERT_TRUE(std::holds_alternative<UploadStaging>(stgRes));
    const auto stg = std::get<UploadStaging>(stgRes);

    // 4. Invalid UploadCommandKind::END.
    {
        UploadCommand bad{};
        bad.kind         = UploadCommandKind::END;
        bad.stagingToken = stg.token;
        bad.byteSize     = 64u;
        bad.dstBuffer    = validBuf;
        const std::array<UploadCommand, 1> cmds{bad};
        EXPECT_TRUE(std::holds_alternative<FrameError>(backend.SubmitUploads(cmds, QueueClass::TRANSFER)));
    }

    // 5. Zero byteSize.
    {
        UploadCommand bad{};
        bad.kind         = UploadCommandKind::BUFFER;
        bad.stagingToken = stg.token;
        bad.byteSize     = 0u;
        bad.dstBuffer    = validBuf;
        const std::array<UploadCommand, 1> cmds{bad};
        EXPECT_TRUE(std::holds_alternative<FrameError>(backend.SubmitUploads(cmds, QueueClass::TRANSFER)));
    }

    // 6. Invalid destination buffer handle.
    {
        UploadCommand bad{};
        bad.kind         = UploadCommandKind::BUFFER;
        bad.stagingToken = stg.token;
        bad.byteSize     = 64u;
        bad.dstBuffer    = BufferHandle{};
        const std::array<UploadCommand, 1> cmds{bad};
        EXPECT_TRUE(std::holds_alternative<FrameError>(backend.SubmitUploads(cmds, QueueClass::TRANSFER)));
    }

    // 7. Destination buffer missing TRANSFER_DST usage.
    {
        UploadCommand bad{};
        bad.kind         = UploadCommandKind::BUFFER;
        bad.stagingToken = stg.token;
        bad.byteSize     = 64u;
        bad.dstBuffer    = noTransferBuf;
        const std::array<UploadCommand, 1> cmds{bad};
        EXPECT_TRUE(std::holds_alternative<FrameError>(backend.SubmitUploads(cmds, QueueClass::TRANSFER)));
    }

    // 8. Staging offset + byteSize overflow.
    {
        UploadCommand bad{};
        bad.kind          = UploadCommandKind::BUFFER;
        bad.stagingToken  = stg.token;
        bad.stagingOffset = stg.size - 16u;
        bad.byteSize      = 64u;
        bad.dstBuffer     = validBuf;
        const std::array<UploadCommand, 1> cmds{bad};
        EXPECT_TRUE(std::holds_alternative<FrameError>(backend.SubmitUploads(cmds, QueueClass::TRANSFER)));
    }

    // Release staging if still valid (pre-submit failure should not silently leak it).
    (void)backend.ReleaseUploadStaging(stg.token);

    // Next valid upload MUST receive exactly u1.value + 1 (no timeline values consumed by pre-submit failures).
    const SyncPoint u2 = SubmitZeroCopyBufferUpload(backend, validBuf, 0x22u, 128u);
    ASSERT_TRUE(u2.IsValid());
    EXPECT_EQ(u2.timeline, uploadTl);
    EXPECT_EQ(u2.value, u1.value + 1u);

    (void)backend.DestroyBuffer(validBuf);
    (void)backend.DestroyBuffer(noTransferBuf);
}

TEST(TimelineRetireBlindTest, UploadCompletionNotifyAndQueryUploadBoundaryStates)
{
    EXPECT_TRUE(IsValidUploadStatus(UploadStatus::PENDING));
    EXPECT_TRUE(IsValidUploadStatus(UploadStatus::COMPLETE));
    EXPECT_TRUE(IsValidUploadStatus(UploadStatus::FAILED));
    EXPECT_FALSE(IsValidUploadStatus(UploadStatus::END));
    EXPECT_FALSE(IsValidUploadStatus(static_cast<UploadStatus>(99u)));

    MockRenderBackend  backend(MakeManualCompleteConfig(2u));
    const auto         ctx = CreateReadyContext(backend, 2u);
    ASSERT_NE(ctx, nullptr);
    const BufferHandle buf = CreateCopyBuffer(backend, 128u);
    ASSERT_TRUE(buf.IsValid());

    std::atomic<uint32_t> notifyCount{0u};
    const uint64_t        listenerId = backend.AddUploadCompletionListener([&]() { notifyCount.fetch_add(1u, std::memory_order_relaxed); });
    EXPECT_NE(listenerId, 0u);

    const SyncPoint u1 = SubmitZeroCopyBufferUpload(backend, buf, 0x77u, 128u);
    ASSERT_TRUE(u1.IsValid());
    EXPECT_EQ(backend.QueryUpload(u1), UploadStatus::COMPLETE);
    EXPECT_GE(notifyCount.load(), 1u);

    // Removing listener prevents further invocations.
    const uint32_t beforeClear = notifyCount.load();
    backend.RemoveUploadCompletionListener(listenerId);
    const SyncPoint u2 = SubmitZeroCopyBufferUpload(backend, buf, 0x88u, 128u);
    ASSERT_TRUE(u2.IsValid());
    EXPECT_EQ(backend.QueryUpload(u2), UploadStatus::COMPLETE);
    EXPECT_EQ(notifyCount.load(), beforeClear);

    // Boundary SyncPoint queries must never crash and must return valid enum values.
    const UploadStatus wrongTimelineStatus = backend.QueryUpload(SyncPoint{ctx->GetTimelineId(), 1u});
    EXPECT_TRUE(IsValidUploadStatus(wrongTimelineStatus));
    EXPECT_NE(wrongTimelineStatus, UploadStatus::COMPLETE);

    const UploadStatus invalidStatus = backend.QueryUpload(SyncPoint{INVALID_TIMELINE_ID, 1u});
    EXPECT_TRUE(IsValidUploadStatus(invalidStatus));
    EXPECT_NE(invalidStatus, UploadStatus::COMPLETE);

    const UploadStatus futureStatus = backend.QueryUpload(SyncPoint{backend.GetUploadTimelineId(), u2.value + 1000u});
    EXPECT_TRUE(IsValidUploadStatus(futureStatus));
    EXPECT_NE(futureStatus, UploadStatus::COMPLETE);

    (void)backend.DestroyBuffer(buf);
}

TEST(TimelineRetireBlindTest, DeviceLostFailsUploadsCleanlyAndNeverHangsWaiters)
{
    MockRenderBackend  backend(MakeManualCompleteConfig(2u));
    const auto         ctx = CreateReadyContext(backend, 2u);
    ASSERT_NE(ctx, nullptr);
    const BufferHandle buf = CreateCopyBuffer(backend, 128u);
    ASSERT_TRUE(buf.IsValid());

    const SyncPoint u1 = SubmitZeroCopyBufferUpload(backend, buf, 0x33u, 128u);
    ASSERT_TRUE(u1.IsValid());
    EXPECT_EQ(backend.QueryUpload(u1), UploadStatus::COMPLETE);

    backend.InjectDeviceLost("Simulated upload GPU loss");
    EXPECT_TRUE(backend.IsDeviceLost());

    const auto stgRes = backend.AcquireUploadStaging(128u, 64u);
    ASSERT_TRUE(std::holds_alternative<FrameError>(stgRes));
    EXPECT_EQ(std::get<FrameError>(stgRes).code, FrameErrorCode::DEVICE_LOST);

    UploadCommand cmd{};
    cmd.kind         = UploadCommandKind::BUFFER;
    cmd.stagingToken = 1u;
    cmd.byteSize     = 64u;
    cmd.dstBuffer    = buf;
    const std::array<UploadCommand, 1> cmds{cmd};
    const auto                         submitRes = backend.SubmitUploads(cmds, QueueClass::TRANSFER);
    ASSERT_TRUE(std::holds_alternative<FrameError>(submitRes));
    EXPECT_EQ(std::get<FrameError>(submitRes).code, FrameErrorCode::DEVICE_LOST);

    // WaitIdle on context and device must return promptly without hanging under DEVICE_LOST.
    ctx->WaitIdle();
    backend.WaitIdle();

    const UploadStatus postLossStatus = backend.QueryUpload(u1);
    EXPECT_TRUE(postLossStatus == UploadStatus::COMPLETE || postLossStatus == UploadStatus::FAILED);
    EXPECT_TRUE(backend.IsPointCompleted(u1));
}

TEST(TimelineRetireBlindTest, MultiThreadConcurrentCaptureEnqueueReclaimStress)
{
    MockRenderBackendConfig cfg{};
    cfg.inflightFrames       = 3u;
    cfg.autoCompleteOnSubmit = true;
    MockRenderBackend backend(cfg);

    const auto ctx = CreateReadyContext(backend, 3u);
    ASSERT_NE(ctx, nullptr);

    const BufferHandle srcBuf = CreateCopyBuffer(backend, 128u);
    const BufferHandle dstBuf = CreateCopyBuffer(backend, 128u);
    ASSERT_TRUE(srcBuf.IsValid() && dstBuf.IsValid());

    std::atomic<bool>     stop{false};
    std::atomic<uint32_t> enqueued{0u};
    std::atomic<uint32_t> reclaimedCallbacks{0u};

    std::vector<std::thread> workers;
    workers.reserve(4u);
    for (uint32_t t = 0; t < 4u; ++t) {
        workers.emplace_back([&, t]() {
            uint32_t iter = 0u;
            while (!stop.load(std::memory_order_acquire) || iter < 50u) {
                const RetireSet rs = backend.CaptureRetireSet();
                if ((iter & 1u) == 0u) {
                    const BufferHandle b = CreateCopyBuffer(backend, 64u);
                    if (b.IsValid()) {
                        enqueued.fetch_add(1u, std::memory_order_relaxed);
                        backend.EnqueueRetire(rs, [&, b]() {
                            (void)backend.IsRetired(RetireSet{});
                            (void)backend.DestroyBuffer(b);
                            reclaimedCallbacks.fetch_add(1u, std::memory_order_relaxed);
                        });
                    }
                } else {
                    enqueued.fetch_add(1u, std::memory_order_relaxed);
                    backend.EnqueueRetire(rs, [&]() {
                        (void)backend.CaptureRetireSet();
                        reclaimedCallbacks.fetch_add(1u, std::memory_order_relaxed);
                    });
                }
                (void)backend.ReclaimRetired();
                ++iter;
                if (iter >= 200u && stop.load(std::memory_order_acquire)) {
                    break;
                }
            }
        });
    }

    std::array<FrameCompletion, 8> polled{};
    for (uint32_t f = 0; f < 120u; ++f) {
        const auto sub = SubmitSingleCopyFrame(*ctx, 1000u + f, srcBuf, dstBuf, 128u);
        ASSERT_TRUE(sub.ok);
        if ((f & 3u) == 0u) {
            (void)SubmitZeroCopyBufferUpload(backend, srcBuf, static_cast<uint8_t>(f & 0xFFu), 128u);
        }
        (void)ctx->PollCompleted(polled);
    }

    stop.store(true, std::memory_order_release);
    for (auto &w : workers) {
        w.join();
    }

    ctx->WaitIdle();
    backend.WaitIdle();
    while (backend.ReclaimRetired() > 0u) {
    }
    EXPECT_EQ(reclaimedCallbacks.load(), enqueued.load());

    (void)backend.DestroyBuffer(srcBuf);
    (void)backend.DestroyBuffer(dstBuf);
    backend.WaitIdle();
    (void)backend.ReclaimRetired();
    EXPECT_EQ(backend.GetLiveResourceCounts().buffers, 0u);
}
