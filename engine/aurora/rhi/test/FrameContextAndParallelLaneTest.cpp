#include <aurora/backend/BackendTypes.h>
#include <aurora/backend/IFrameContext.h>
#include <aurora/backend/IRenderBackend.h>
#include <aurora/backend/RenderWorkerContext.h>
#include <aurora/rdg/FrameExecutionTypes.h>
#include <aurora/rdg/FrozenFrameGraph.h>
#include <common/MockRenderBackend.h>
#include <core/async/ThreadPool.h>

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <new>
#include <optional>
#include <span>
#include <thread>
#include <unordered_set>
#include <utility>
#include <variant>
#include <vector>

using namespace sky;
using namespace sky::aurora;
using namespace std::chrono_literals;

namespace {

    struct ScopedWrappedWorkerPool {
        std::vector<RenderWorkerContext *> contexts;
        std::unique_ptr<ThreadPool>        pool;
        std::optional<RenderWorkerPool>    view;

        ScopedWrappedWorkerPool(uint32_t workerCount, uint64_t generation) : contexts(workerCount, nullptr)
        {
            pool = std::make_unique<ThreadPool>(workerCount, [this](uint32_t index) -> ThreadContext * {
                auto *ctx       = new RenderWorkerContext();
                contexts[index] = ctx;
                return ctx;
            });
            auto wrapped = RenderWorkerPool::Wrap(*pool, generation, contexts);
            EXPECT_TRUE(std::holds_alternative<RenderWorkerPool>(wrapped));
            if (std::holds_alternative<RenderWorkerPool>(wrapped)) {
                view = std::get<RenderWorkerPool>(wrapped);
            }
        }

        const RenderWorkerPool *ViewPtr() const noexcept
        {
            return view.has_value() ? &(*view) : nullptr;
        }
    };

    BufferHandle MakeBuffer(IRenderBackend &backend, uint64_t size, MemoryType memory = MemoryType::GPU_ONLY)
    {
        BackendBufferDesc desc{};
        desc.size      = size;
        desc.usage     = BufferUsageFlagBit::TRANSFER_SRC | BufferUsageFlagBit::TRANSFER_DST | BufferUsageFlagBit::STORAGE;
        desc.memory    = memory;
        const auto res = backend.CreateBuffer(desc);
        EXPECT_TRUE(std::holds_alternative<BufferHandle>(res));
        return std::holds_alternative<BufferHandle>(res) ? std::get<BufferHandle>(res) : BufferHandle{};
    }

    ImageHandle MakeImage(IRenderBackend &backend, uint32_t w, uint32_t h)
    {
        BackendImageDesc desc{};
        desc.imageType   = ImageType::IMAGE_2D;
        desc.format      = PixelFormat::RGBA8_UNORM;
        desc.extent      = Extent3D{w, h, 1u};
        desc.mipLevels   = 1u;
        desc.arrayLayers = 1u;
        desc.samples     = SampleCount::X1;
        desc.usage       = ImageUsageFlagBit::TRANSFER_SRC | ImageUsageFlagBit::TRANSFER_DST | ImageUsageFlagBit::SAMPLED;
        const auto res   = backend.CreateImage(desc);
        EXPECT_TRUE(std::holds_alternative<ImageHandle>(res));
        return std::holds_alternative<ImageHandle>(res) ? std::get<ImageHandle>(res) : ImageHandle{};
    }

    void FillBufferViaUpload(IRenderBackend &backend, BufferHandle dst, uint8_t value, uint64_t size)
    {
        const auto stgRes = backend.AcquireUploadStaging(size, 64u);
        ASSERT_TRUE(std::holds_alternative<UploadStaging>(stgRes));
        const auto staging = std::get<UploadStaging>(stgRes);
        ASSERT_TRUE(staging.IsValid());
        std::memset(staging.cpuPtr, value, static_cast<size_t>(size));

        UploadCommand cmd{};
        cmd.kind          = UploadCommandKind::BUFFER;
        cmd.stagingToken  = staging.token;
        cmd.stagingOffset = 0u;
        cmd.byteSize      = size;
        cmd.dstBuffer     = dst;
        cmd.dstOffset     = 0u;
        const std::array<UploadCommand, 1> cmds{cmd};
        const auto                         res = backend.SubmitUploads(cmds, QueueClass::TRANSFER);
        ASSERT_TRUE(std::holds_alternative<SyncPoint>(res));
    }

    std::shared_ptr<const FrozenFrameGraph> BuildSingleCopyGraph(uint64_t graphId, BufferHandle src, BufferHandle dst, uint64_t size)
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

        BufferCopyPass copy{};
        copy.source      = GraphBufferHandle{graphId, 0u};
        copy.destination = GraphBufferHandle{graphId, 1u};
        copy.size        = size;
        copy.sideEffect  = true;
        data.passes.emplace_back(copy);
        data.exports.push_back(GraphBufferExport{copy.destination, 0u, size});
        return std::make_shared<const FrozenFrameGraph>(graphId, std::move(data));
    }

    std::shared_ptr<const FrozenFrameGraph>
    BuildParallelCopyGraph(uint64_t graphId, std::span<const BufferHandle> srcs, std::span<const BufferHandle> dsts, uint64_t size)
    {
        FrameGraphData data{};
        const uint32_t count = static_cast<uint32_t>(srcs.size());
        data.buffers.reserve(count * 2u);
        for (uint32_t i = 0; i < count; ++i) {
            FrameGraphBuffer srcDecl{};
            srcDecl.buffer      = srcs[i];
            srcDecl.usage       = BufferUsageFlagBit::TRANSFER_SRC | BufferUsageFlagBit::TRANSFER_DST | BufferUsageFlagBit::STORAGE;
            srcDecl.size        = size;
            srcDecl.initial     = CopyBufferState::COMMON;
            srcDecl.final       = CopyBufferState::COMMON;
            srcDecl.initialized = true;
            data.buffers.push_back(srcDecl);

            FrameGraphBuffer dstDecl{};
            dstDecl.buffer      = dsts[i];
            dstDecl.usage       = BufferUsageFlagBit::TRANSFER_SRC | BufferUsageFlagBit::TRANSFER_DST | BufferUsageFlagBit::STORAGE;
            dstDecl.size        = size;
            dstDecl.initial     = CopyBufferState::COMMON;
            dstDecl.final       = CopyBufferState::COMMON;
            dstDecl.initialized = false;
            data.buffers.push_back(dstDecl);

            BufferCopyPass copy{};
            copy.source      = GraphBufferHandle{graphId, i * 2u};
            copy.destination = GraphBufferHandle{graphId, i * 2u + 1u};
            copy.size        = size;
            copy.sideEffect  = true;
            data.passes.emplace_back(copy);
            data.exports.push_back(GraphBufferExport{copy.destination, 0u, size});
        }
        return std::make_shared<const FrozenFrameGraph>(graphId, std::move(data));
    }

    std::unique_ptr<IFrameContext> CreateReadyContext(IRenderBackend &backend, uint32_t inflightFrames = 3u)
    {
        FrameContextInit init{};
        init.inflightFrames = inflightFrames;
        auto res            = backend.CreateFrameContext(init);
        EXPECT_TRUE(std::holds_alternative<std::unique_ptr<IFrameContext>>(res));
        if (!std::holds_alternative<std::unique_ptr<IFrameContext>>(res)) {
            return nullptr;
        }
        return std::move(std::get<std::unique_ptr<IFrameContext>>(res));
    }

    FrameCollectResult CollectBlocking(IFrameContext &ctx, const EncodingTicket &ticket)
    {
        const auto deadline = std::chrono::steady_clock::now() + 5s;
        auto       res      = ctx.TryCollect(ticket);
        while (std::holds_alternative<FramePending>(res) && std::chrono::steady_clock::now() < deadline) {
            std::this_thread::yield();
            res = ctx.TryCollect(ticket);
        }
        return res;
    }

    std::optional<SubmissionToken>
    SubmitGraph(IFrameContext &ctx, const std::shared_ptr<const FrozenFrameGraph> &graph, const RenderWorkerPool *pool = nullptr)
    {
        const auto slotRes = ctx.BeginSlot();
        EXPECT_TRUE(std::holds_alternative<BackendFrameSlot>(slotRes));
        if (!std::holds_alternative<BackendFrameSlot>(slotRes)) {
            return std::nullopt;
        }
        const auto slot    = std::get<BackendFrameSlot>(slotRes);
        auto       compRes = ctx.Compile(slot, graph);
        EXPECT_TRUE(std::holds_alternative<std::unique_ptr<BackendCompiledFrame>>(compRes))
            << (std::holds_alternative<FrameError>(compRes) ? std::get<FrameError>(compRes).message : "no-work");
        if (!std::holds_alternative<std::unique_ptr<BackendCompiledFrame>>(compRes)) {
            (void)ctx.Discard(slot);
            return std::nullopt;
        }
        auto       compiled = std::move(std::get<std::unique_ptr<BackendCompiledFrame>>(compRes));
        const auto dispRes  = ctx.Dispatch(compiled, pool);
        EXPECT_TRUE(std::holds_alternative<EncodingTicket>(dispRes));
        if (!std::holds_alternative<EncodingTicket>(dispRes)) {
            (void)ctx.Discard(slot);
            return std::nullopt;
        }
        auto collRes = CollectBlocking(ctx, std::get<EncodingTicket>(dispRes));
        EXPECT_TRUE(std::holds_alternative<std::unique_ptr<RecordedFrame>>(collRes));
        if (!std::holds_alternative<std::unique_ptr<RecordedFrame>>(collRes)) {
            (void)ctx.Discard(slot);
            return std::nullopt;
        }
        auto       recorded = std::move(std::get<std::unique_ptr<RecordedFrame>>(collRes));
        const auto subRes   = ctx.Submit(recorded);
        EXPECT_TRUE(std::holds_alternative<SubmissionAccepted>(subRes));
        if (!std::holds_alternative<SubmissionAccepted>(subRes)) {
            (void)ctx.Discard(slot);
            return std::nullopt;
        }
        return std::get<SubmissionAccepted>(subRes).token;
    }

} // namespace

TEST(FrameContextAndParallelLaneBlindTest, CreateFrameContextEnforcesMaxFrameContextsCapAndRecovery)
{
    MockRenderBackend backend;

    // Invalid FrameContextInit parameters rejected cleanly.
    {
        FrameContextInit bad{};
        bad.inflightFrames = 0u;
        const auto res     = backend.CreateFrameContext(bad);
        ASSERT_TRUE(std::holds_alternative<FrameError>(res));
        EXPECT_EQ(std::get<FrameError>(res).code, FrameErrorCode::INVALID_ARGUMENT);
    }
    {
        FrameContextInit bad{};
        bad.maxRecordingsPerSlot = 0u;
        const auto res           = backend.CreateFrameContext(bad);
        ASSERT_TRUE(std::holds_alternative<FrameError>(res));
        EXPECT_EQ(std::get<FrameError>(res).code, FrameErrorCode::INVALID_ARGUMENT);
    }
    {
        FrameContextInit bad{};
        bad.uploadRingBytes = 0u;
        const auto res      = backend.CreateFrameContext(bad);
        ASSERT_TRUE(std::holds_alternative<FrameError>(res));
        EXPECT_EQ(std::get<FrameError>(res).code, FrameErrorCode::INVALID_ARGUMENT);
    }

    // Default RenderBackendInit::maxFrameContexts is 4; 5th creation MUST fail with OUT_OF_MEMORY.
    std::vector<std::unique_ptr<IFrameContext>> contexts;
    std::unordered_set<TimelineId>              timelines;
    for (uint32_t i = 0; i < 4u; ++i) {
        auto res = backend.CreateFrameContext({});
        ASSERT_TRUE(std::holds_alternative<std::unique_ptr<IFrameContext>>(res)) << "Failed creating context " << i;
        auto ctx = std::move(std::get<std::unique_ptr<IFrameContext>>(res));
        ASSERT_NE(ctx, nullptr);
        const TimelineId tl = ctx->GetTimelineId();
        EXPECT_NE(tl, INVALID_TIMELINE_ID);
        EXPECT_NE(tl, backend.GetUploadTimelineId());
        EXPECT_TRUE(timelines.insert(tl).second);
        contexts.push_back(std::move(ctx));
    }

    {
        const auto fifth = backend.CreateFrameContext({});
        ASSERT_TRUE(std::holds_alternative<FrameError>(fifth));
        EXPECT_EQ(std::get<FrameError>(fifth).code, FrameErrorCode::OUT_OF_MEMORY);
    }

    // Destroying one context frees its slot under maxFrameContexts so a replacement succeeds.
    contexts.pop_back();
    {
        auto replacement = backend.CreateFrameContext({});
        ASSERT_TRUE(std::holds_alternative<std::unique_ptr<IFrameContext>>(replacement));
        contexts.push_back(std::move(std::get<std::unique_ptr<IFrameContext>>(replacement)));
    }
    {
        const auto sixth = backend.CreateFrameContext({});
        ASSERT_TRUE(std::holds_alternative<FrameError>(sixth));
        EXPECT_EQ(std::get<FrameError>(sixth).code, FrameErrorCode::OUT_OF_MEMORY);
    }
}

TEST(FrameContextAndParallelLaneBlindTest, CreateFrameContextReadyToUseAndTwoWaySubmitRejection)
{
    static_assert(std::variant_size_v<FrameSubmitResult> == 2u, "FrameSubmitResult must be 2-way (Rejected | Accepted)");

    MockRenderBackend backend;
    auto              ctxRes = backend.CreateFrameContext({});
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<IFrameContext>>(ctxRes));
    auto ctx = std::move(std::get<std::unique_ptr<IFrameContext>>(ctxRes));
    ASSERT_NE(ctx, nullptr);

    // Fresh context is immediately ready for BeginSlot / Discard without Attach.
    const auto slotRes = ctx->BeginSlot();
    ASSERT_TRUE(std::holds_alternative<BackendFrameSlot>(slotRes));
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(ctx->Discard(std::get<BackendFrameSlot>(slotRes))));

    // Injected submission rejection yields SubmissionRejected cleanly and preserves context usability.
    const BufferHandle src = MakeBuffer(backend, 128u);
    const BufferHandle dst = MakeBuffer(backend, 128u);
    FillBufferViaUpload(backend, src, 0x3Au, 128u);

    const auto slot2 = std::get<BackendFrameSlot>(ctx->BeginSlot());
    auto       comp2 = std::move(std::get<std::unique_ptr<BackendCompiledFrame>>(ctx->Compile(slot2, BuildSingleCopyGraph(50u, src, dst, 128u))));
    const auto tk2   = std::get<EncodingTicket>(ctx->Dispatch(comp2, nullptr));
    auto       rec2  = std::move(std::get<std::unique_ptr<RecordedFrame>>(CollectBlocking(*ctx, tk2)));

    backend.InjectNextFrameSubmitRejected(FrameError{FrameErrorCode::SUBMIT_REJECTED, "Injected reject"});
    const auto rej = ctx->Submit(rec2);
    ASSERT_TRUE(std::holds_alternative<SubmissionRejected>(rej));
    EXPECT_EQ(std::get<SubmissionRejected>(rej).error.code, FrameErrorCode::SUBMIT_REJECTED);
    EXPECT_NE(rec2, nullptr);
    rec2.reset();
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(ctx->Discard(slot2)));

    // Subsequent submission succeeds and destructor drains cleanly.
    ASSERT_TRUE(SubmitGraph(*ctx, BuildSingleCopyGraph(51u, src, dst, 128u)).has_value());
    ctx.reset();
    (void)backend.DestroyBuffer(src);
    (void)backend.DestroyBuffer(dst);
}

TEST(FrameContextAndParallelLaneBlindTest, TrackUntrackBuffersAndImagesAndStateSnapshots)
{
    MockRenderBackend backend;
    auto              ctx = CreateReadyContext(backend, 2u);
    ASSERT_NE(ctx, nullptr);

    const BufferHandle buf = MakeBuffer(backend, 256u);
    const ImageHandle  img = MakeImage(backend, 16u, 16u);
    ASSERT_TRUE(buf.IsValid() && img.IsValid());

    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(ctx->TrackBuffer(buf, CopyBufferState::COPY_DESTINATION)));
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(ctx->TrackImage(img, ImageBoundaryState{ImageLayout::TRANSFER_DST})));

    const auto bufState1 = ctx->GetBufferState(buf);
    const auto imgState1 = ctx->GetImageState(img);
    ASSERT_TRUE(std::holds_alternative<TrackedBufferStateSnapshot>(bufState1));
    ASSERT_TRUE(std::holds_alternative<TrackedImageStateSnapshot>(imgState1));
    EXPECT_EQ(std::get<TrackedBufferStateSnapshot>(bufState1).accepted, CopyBufferState::COPY_DESTINATION);
    EXPECT_EQ(std::get<TrackedImageStateSnapshot>(imgState1).accepted.At(0u), ImageLayout::TRANSFER_DST);

    // Untracking removes ledger entries; querying untracked handles fails closed.
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(ctx->UntrackBuffer(buf)));
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(ctx->UntrackImage(img)));
    EXPECT_TRUE(std::holds_alternative<FrameError>(ctx->GetBufferState(buf)));
    EXPECT_TRUE(std::holds_alternative<FrameError>(ctx->GetImageState(img)));

    // Re-tracking with new states succeeds cleanly.
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(ctx->TrackBuffer(buf, CopyBufferState::COMMON)));
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(ctx->TrackImage(img, ImageBoundaryState{ImageLayout::SHADER_READ_ONLY})));
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(ctx->UntrackBuffer(buf)));
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(ctx->UntrackImage(img)));

    (void)backend.DestroyBuffer(buf);
    (void)backend.DestroyImage(img);
}

TEST(FrameContextAndParallelLaneBlindTest, TwoFrameContextsConcurrentTwoThreads500Frames)
{
    MockRenderBackendConfig cfg{};
    cfg.inflightFrames       = 3u;
    cfg.autoCompleteOnSubmit = true;
    MockRenderBackend backend(cfg);

    auto ctxA = CreateReadyContext(backend, 3u);
    auto ctxB = CreateReadyContext(backend, 3u);
    ASSERT_NE(ctxA, nullptr);
    ASSERT_NE(ctxB, nullptr);

    const BufferHandle sharedSrc = MakeBuffer(backend, 256u);
    const BufferHandle dstA      = MakeBuffer(backend, 256u);
    const BufferHandle dstB      = MakeBuffer(backend, 256u);
    FillBufferViaUpload(backend, sharedSrc, 0x5Cu, 256u);

    constexpr uint32_t    kFrameCount = 500u;
    std::atomic<bool>     startFlag{false};
    std::atomic<uint32_t> notifyA{0u};
    std::atomic<uint32_t> notifyB{0u};
    std::atomic<uint32_t> errors{0u};

    ctxA->SetCompletionNotify([&]() { notifyA.fetch_add(1u, std::memory_order_relaxed); });
    ctxB->SetCompletionNotify([&]() { notifyB.fetch_add(1u, std::memory_order_relaxed); });

    auto runContextLoop = [&](IFrameContext &ctx, BufferHandle dst, uint64_t graphBase) {
        while (!startFlag.load(std::memory_order_acquire)) {
            std::this_thread::yield();
        }
        std::unordered_set<uint64_t>   submittedSerials;
        std::unordered_set<uint64_t>   completedSerials;
        uint64_t                       prevExpected  = 0u;
        uint64_t                       prevCompleted = 0u;
        std::array<FrameCompletion, 8> buf{};

        for (uint32_t f = 0; f < kFrameCount; ++f) {
            const auto slotRes = ctx.BeginSlot();
            if (!std::holds_alternative<BackendFrameSlot>(slotRes)) {
                errors.fetch_add(1u, std::memory_order_relaxed);
                continue;
            }
            const auto     slot = std::get<BackendFrameSlot>(slotRes);
            const uint64_t exp  = ctx.ExpectedValue(slot);
            if (exp <= prevExpected) {
                errors.fetch_add(1u, std::memory_order_relaxed);
            }
            prevExpected = exp;

            const auto g    = BuildSingleCopyGraph(graphBase + f, sharedSrc, dst, 256u);
            auto       comp = ctx.Compile(slot, g);
            if (!std::holds_alternative<std::unique_ptr<BackendCompiledFrame>>(comp)) {
                errors.fetch_add(1u, std::memory_order_relaxed);
                (void)ctx.Discard(slot);
                continue;
            }
            auto       compiled = std::move(std::get<std::unique_ptr<BackendCompiledFrame>>(comp));
            const auto disp     = ctx.Dispatch(compiled, nullptr);
            if (!std::holds_alternative<EncodingTicket>(disp)) {
                errors.fetch_add(1u, std::memory_order_relaxed);
                (void)ctx.Discard(slot);
                continue;
            }
            auto coll = CollectBlocking(ctx, std::get<EncodingTicket>(disp));
            if (!std::holds_alternative<std::unique_ptr<RecordedFrame>>(coll)) {
                errors.fetch_add(1u, std::memory_order_relaxed);
                (void)ctx.Discard(slot);
                continue;
            }
            auto       rec = std::move(std::get<std::unique_ptr<RecordedFrame>>(coll));
            const auto sub = ctx.Submit(rec);
            if (!std::holds_alternative<SubmissionAccepted>(sub)) {
                errors.fetch_add(1u, std::memory_order_relaxed);
                (void)ctx.Discard(slot);
                continue;
            }
            const uint64_t serial = std::get<SubmissionAccepted>(sub).token.serial;
            if (!submittedSerials.insert(serial).second) {
                errors.fetch_add(1u, std::memory_order_relaxed);
            }

            const size_t n = ctx.PollCompleted(buf);
            for (size_t i = 0; i < n; ++i) {
                if (buf[i].status != FrameCompletionStatus::COMPLETE ||
                    submittedSerials.find(buf[i].token.serial) == submittedSerials.end() ||
                    !completedSerials.insert(buf[i].token.serial).second) {
                    errors.fetch_add(1u, std::memory_order_relaxed);
                }
            }
            const uint64_t curCompleted = ctx.CompletedValue();
            if (curCompleted < prevCompleted) {
                errors.fetch_add(1u, std::memory_order_relaxed);
            }
            prevCompleted = curCompleted;
        }

        ctx.WaitIdle();
        for (;;) {
            const size_t n = ctx.PollCompleted(buf);
            if (n == 0u) {
                break;
            }
            for (size_t i = 0; i < n; ++i) {
                if (buf[i].status != FrameCompletionStatus::COMPLETE ||
                    submittedSerials.find(buf[i].token.serial) == submittedSerials.end() ||
                    !completedSerials.insert(buf[i].token.serial).second) {
                    errors.fetch_add(1u, std::memory_order_relaxed);
                }
            }
        }
        if (submittedSerials.size() != kFrameCount || completedSerials.size() != kFrameCount) {
            errors.fetch_add(1u, std::memory_order_relaxed);
        }
        if (ctx.CompletedValue() < prevExpected) {
            errors.fetch_add(1u, std::memory_order_relaxed);
        }
    };

    std::thread thA(runContextLoop, std::ref(*ctxA), dstA, 10000u);
    std::thread thB(runContextLoop, std::ref(*ctxB), dstB, 20000u);
    startFlag.store(true, std::memory_order_release);
    thA.join();
    thB.join();

    EXPECT_EQ(errors.load(), 0u);
    EXPECT_GT(notifyA.load(), 0u);
    EXPECT_GT(notifyB.load(), 0u);

    const auto bytesA = std::get<std::vector<uint8_t>>(backend.ReadMockBuffer(dstA));
    const auto bytesB = std::get<std::vector<uint8_t>>(backend.ReadMockBuffer(dstB));
    EXPECT_EQ(bytesA[0], 0x5Cu);
    EXPECT_EQ(bytesB[255], 0x5Cu);

    ctxA->SetCompletionNotify(nullptr);
    ctxB->SetCompletionNotify(nullptr);
    (void)backend.DestroyBuffer(sharedSrc);
    (void)backend.DestroyBuffer(dstA);
    (void)backend.DestroyBuffer(dstB);
}

TEST(FrameContextAndParallelLaneBlindTest, CrossContextWrongContextAndOutOfOrderSubmitRejection)
{
    MockRenderBackendConfig cfg{};
    cfg.inflightFrames       = 3u;
    cfg.autoCompleteOnSubmit = false;
    MockRenderBackend backend(cfg);

    auto ctxA = CreateReadyContext(backend, 3u);
    auto ctxB = CreateReadyContext(backend, 3u);
    ASSERT_NE(ctxA, nullptr);
    ASSERT_NE(ctxB, nullptr);

    const BufferHandle src = MakeBuffer(backend, 128u);
    const BufferHandle dst = MakeBuffer(backend, 128u);
    const auto         g1  = BuildSingleCopyGraph(300u, src, dst, 128u);
    const auto         g2  = BuildSingleCopyGraph(301u, src, dst, 128u);

    // Foreign slot / compiled / recorded passed into ctxB MUST fail closed.
    const auto slotA = std::get<BackendFrameSlot>(ctxA->BeginSlot());
    EXPECT_TRUE(std::holds_alternative<FrameError>(ctxB->AllocateFrameUpload(slotA, 64u, 64u)));
    EXPECT_TRUE(std::holds_alternative<FrameError>(ctxB->Compile(slotA, g1)));
    EXPECT_TRUE(std::holds_alternative<FrameError>(ctxB->Discard(slotA)));

    auto compA = std::move(std::get<std::unique_ptr<BackendCompiledFrame>>(ctxA->Compile(slotA, g1)));
    EXPECT_TRUE(std::holds_alternative<FrameError>(ctxB->Dispatch(compA, nullptr)));
    ASSERT_NE(compA, nullptr);

    const auto tkA  = std::get<EncodingTicket>(ctxA->Dispatch(compA, nullptr));
    auto       recA = std::move(std::get<std::unique_ptr<RecordedFrame>>(CollectBlocking(*ctxA, tkA)));
    EXPECT_TRUE(std::holds_alternative<SubmissionRejected>(ctxB->Submit(recA)));
    ASSERT_NE(recA, nullptr);

    // Ascending BeginSlot submit order on ctxA: slot2 cannot submit before slot1.
    const auto slotA2 = std::get<BackendFrameSlot>(ctxA->BeginSlot());
    auto       compA2 = std::move(std::get<std::unique_ptr<BackendCompiledFrame>>(ctxA->Compile(slotA2, g2)));
    const auto tkA2   = std::get<EncodingTicket>(ctxA->Dispatch(compA2, nullptr));
    auto       recA2  = std::move(std::get<std::unique_ptr<RecordedFrame>>(CollectBlocking(*ctxA, tkA2)));

    const auto outOfOrderSub = ctxA->Submit(recA2);
    ASSERT_TRUE(std::holds_alternative<SubmissionRejected>(outOfOrderSub));

    // Submitting in exact BeginSlot order (slotA then slotA2) succeeds.
    ASSERT_TRUE(std::holds_alternative<SubmissionAccepted>(ctxA->Submit(recA)));
    ASSERT_TRUE(std::holds_alternative<SubmissionAccepted>(ctxA->Submit(recA2)));

    ctxA->WaitIdle();
    ctxB->WaitIdle();
    (void)backend.DestroyBuffer(src);
    (void)backend.DestroyBuffer(dst);
}

TEST(FrameContextAndParallelLaneBlindTest, RenderWorkerPoolWrapVerificationWithoutDynamicCast)
{
    // 1. Valid ThreadPool with RenderWorkerContext instances passes Wrap and stamps workerIndex + poolGeneration.
    std::vector<RenderWorkerContext *> ctxPtrs(4u, nullptr);
    ThreadPool                         pool(4u, [&ctxPtrs](uint32_t index) -> ThreadContext * {
        auto *ctx      = new RenderWorkerContext();
        ctxPtrs[index] = ctx;
        return ctx;
    });

    {
        const auto wrapRes = RenderWorkerPool::Wrap(pool, 17u, ctxPtrs);
        ASSERT_TRUE(std::holds_alternative<RenderWorkerPool>(wrapRes));
        const auto &view = std::get<RenderWorkerPool>(wrapRes);
        EXPECT_EQ(&view.Get(), &pool);
        EXPECT_EQ(view.GetWorkerCount(), 4u);
        EXPECT_EQ(view.GetGeneration(), 17u);
        for (uint32_t i = 0; i < 4u; ++i) {
            ASSERT_NE(ctxPtrs[i], nullptr);
            EXPECT_EQ(ctxPtrs[i]->workerIndex, i);
            EXPECT_EQ(ctxPtrs[i]->poolGeneration, 17u);
        }
    }

    // 2. Size mismatch rejected (empty, fewer, more).
    EXPECT_TRUE(std::holds_alternative<FrameError>(RenderWorkerPool::Wrap(pool, 18u, {})));
    {
        std::array<RenderWorkerContext *, 3> tooFew{ctxPtrs[0], ctxPtrs[1], ctxPtrs[2]};
        EXPECT_TRUE(std::holds_alternative<FrameError>(RenderWorkerPool::Wrap(pool, 18u, tooFew)));
    }
    {
        RenderWorkerContext                  extra{};
        std::array<RenderWorkerContext *, 5> tooMany{ctxPtrs[0], ctxPtrs[1], ctxPtrs[2], ctxPtrs[3], &extra};
        EXPECT_TRUE(std::holds_alternative<FrameError>(RenderWorkerPool::Wrap(pool, 18u, tooMany)));
    }

    // 3. Null entry rejected.
    {
        std::array<RenderWorkerContext *, 4> withNull{ctxPtrs[0], nullptr, ctxPtrs[2], ctxPtrs[3]};
        EXPECT_TRUE(std::holds_alternative<FrameError>(RenderWorkerPool::Wrap(pool, 18u, withNull)));
    }

    // 4. Swapped / out-of-order context pointers rejected.
    {
        std::array<RenderWorkerContext *, 4> swapped{ctxPtrs[1], ctxPtrs[0], ctxPtrs[2], ctxPtrs[3]};
        EXPECT_TRUE(std::holds_alternative<FrameError>(RenderWorkerPool::Wrap(pool, 18u, swapped)));
    }

    // 5. Foreign RenderWorkerContext pointer rejected.
    {
        RenderWorkerContext                  foreign{};
        std::array<RenderWorkerContext *, 4> withForeign{ctxPtrs[0], ctxPtrs[1], &foreign, ctxPtrs[3]};
        EXPECT_TRUE(std::holds_alternative<FrameError>(RenderWorkerPool::Wrap(pool, 18u, withForeign)));
    }

    // 6. Plain ThreadPool with base ThreadContext rejected via pointer identity without RTTI.
    {
        ThreadPool                           plainPool(2u);
        RenderWorkerContext                  fake0{};
        RenderWorkerContext                  fake1{};
        std::array<RenderWorkerContext *, 2> fakes{&fake0, &fake1};
        EXPECT_TRUE(std::holds_alternative<FrameError>(RenderWorkerPool::Wrap(plainPool, 19u, fakes)));
    }
}

TEST(FrameContextAndParallelLaneBlindTest, ParallelDispatchMultipleJobsPerWorkerMatchesSerialOutput)
{
    MockRenderBackendConfig cfg{};
    cfg.autoCompleteOnSubmit = true;
    MockRenderBackend backend(cfg);

    auto ctx = CreateReadyContext(backend, 2u);
    ASSERT_NE(ctx, nullptr);

    // 16 independent copy passes dispatched onto 2 workers forces multiple jobs per worker thread.
    constexpr uint32_t        kPassCount = 16u;
    constexpr uint64_t        kBufSize   = 256u;
    std::vector<BufferHandle> srcs;
    std::vector<BufferHandle> dstSerial;
    std::vector<BufferHandle> dstParallel;
    for (uint32_t i = 0; i < kPassCount; ++i) {
        srcs.push_back(MakeBuffer(backend, kBufSize));
        dstSerial.push_back(MakeBuffer(backend, kBufSize));
        dstParallel.push_back(MakeBuffer(backend, kBufSize));
        FillBufferViaUpload(backend, srcs[i], static_cast<uint8_t>(0x10u + i * 7u), kBufSize);
    }

    const auto gSerial   = BuildParallelCopyGraph(500u, srcs, dstSerial, kBufSize);
    const auto gParallel = BuildParallelCopyGraph(501u, srcs, dstParallel, kBufSize);

    ASSERT_TRUE(SubmitGraph(*ctx, gSerial, nullptr).has_value());

    ScopedWrappedWorkerPool pool(2u, 1u);
    ASSERT_NE(pool.ViewPtr(), nullptr);
    ASSERT_TRUE(SubmitGraph(*ctx, gParallel, pool.ViewPtr()).has_value());
    ctx->WaitIdle();

    for (uint32_t i = 0; i < kPassCount; ++i) {
        const auto sBytes = std::get<std::vector<uint8_t>>(backend.ReadMockBuffer(dstSerial[i]));
        const auto pBytes = std::get<std::vector<uint8_t>>(backend.ReadMockBuffer(dstParallel[i]));
        EXPECT_EQ(pBytes, sBytes) << "Mismatch at pass " << i;
    }

    for (uint32_t i = 0; i < kPassCount; ++i) {
        (void)backend.DestroyBuffer(srcs[i]);
        (void)backend.DestroyBuffer(dstSerial[i]);
        (void)backend.DestroyBuffer(dstParallel[i]);
    }
}

TEST(FrameContextAndParallelLaneBlindTest, ParallelDispatchCancelDrainsWorkersAndAllowsRetry)
{
    MockRenderBackendConfig cfg{};
    cfg.autoCompleteOnSubmit = true;
    MockRenderBackend backend(cfg);

    auto ctx = CreateReadyContext(backend, 2u);
    ASSERT_NE(ctx, nullptr);

    ScopedWrappedWorkerPool pool(4u, 1u);
    ASSERT_NE(pool.ViewPtr(), nullptr);

    constexpr uint32_t        kPassCount = 24u;
    std::vector<BufferHandle> srcs;
    std::vector<BufferHandle> dsts;
    for (uint32_t i = 0; i < kPassCount; ++i) {
        srcs.push_back(MakeBuffer(backend, 128u));
        dsts.push_back(MakeBuffer(backend, 128u));
        FillBufferViaUpload(backend, srcs[i], static_cast<uint8_t>(0x20u + i), 128u);
    }

    // Invalid ticket Cancel rejected cleanly.
    EXPECT_TRUE(std::holds_alternative<FrameError>(ctx->Cancel(EncodingTicket{})));

    const auto slotRes = ctx->BeginSlot();
    ASSERT_TRUE(std::holds_alternative<BackendFrameSlot>(slotRes));
    const auto slot = std::get<BackendFrameSlot>(slotRes);

    const auto g    = BuildParallelCopyGraph(600u, srcs, dsts, 128u);
    auto       comp = std::move(std::get<std::unique_ptr<BackendCompiledFrame>>(ctx->Compile(slot, g)));
    const auto tk   = std::get<EncodingTicket>(ctx->Dispatch(comp, pool.ViewPtr()));

    // Cancel must drain all worker jobs before returning.
    const auto cancelRes = ctx->Cancel(tk);
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(cancelRes));

    // Collecting a cancelled ticket must not return a RecordedFrame.
    const auto postCancelCollect = ctx->TryCollect(tk);
    EXPECT_FALSE(std::holds_alternative<std::unique_ptr<RecordedFrame>>(postCancelCollect));

    // Retry cleanly after cancel: discard slot, then execute 10 fresh parallel frames.
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(ctx->Discard(slot)));
    for (uint32_t f = 0; f < 10u; ++f) {
        ASSERT_TRUE(SubmitGraph(*ctx, BuildParallelCopyGraph(610u + f, srcs, dsts, 128u), pool.ViewPtr()).has_value());
        std::array<FrameCompletion, 4> done{};
        (void)ctx->PollCompleted(done);
    }

    ctx->WaitIdle();
    for (uint32_t i = 0; i < kPassCount; ++i) {
        const auto bytes = std::get<std::vector<uint8_t>>(backend.ReadMockBuffer(dsts[i]));
        EXPECT_EQ(bytes[0], static_cast<uint8_t>(0x20u + i));
    }

    for (uint32_t i = 0; i < kPassCount; ++i) {
        (void)backend.DestroyBuffer(srcs[i]);
        (void)backend.DestroyBuffer(dsts[i]);
    }
}

TEST(FrameContextAndParallelLaneBlindTest, WorkerPoolRebuildWithIncrementedGenerationAndAddressReuse)
{
    MockRenderBackendConfig cfg{};
    cfg.inflightFrames       = 4u;
    cfg.autoCompleteOnSubmit = false;
    MockRenderBackend backend(cfg);

    auto ctx = CreateReadyContext(backend, 4u);
    ASSERT_NE(ctx, nullptr);

    constexpr uint32_t        kPassCount = 8u;
    std::vector<BufferHandle> srcs;
    std::vector<BufferHandle> dsts;
    for (uint32_t i = 0; i < kPassCount; ++i) {
        srcs.push_back(MakeBuffer(backend, 128u));
        dsts.push_back(MakeBuffer(backend, 128u));
        FillBufferViaUpload(backend, srcs[i], static_cast<uint8_t>(0x30u + i), 128u);
    }

    // Reuse the EXACT same ThreadPool memory address across rebuilds to ensure generation (not pointer) triggers lane rebuild.
    alignas(ThreadPool) std::byte poolStorage[sizeof(ThreadPool)]{};

    // Generation 1: 2 workers.
    std::vector<RenderWorkerContext *> ctxs1(2u, nullptr);
    ThreadPool                        *pool1 = new (poolStorage) ThreadPool(2u, [&ctxs1](uint32_t idx) -> ThreadContext * {
        auto *c    = new RenderWorkerContext();
        ctxs1[idx] = c;
        return c;
    });
    const uintptr_t                    addr1 = reinterpret_cast<uintptr_t>(pool1);
    const auto                         view1 = std::get<RenderWorkerPool>(RenderWorkerPool::Wrap(*pool1, 1u, ctxs1));

    for (uint32_t f = 0; f < 3u; ++f) {
        ASSERT_TRUE(SubmitGraph(*ctx, BuildParallelCopyGraph(800u + f, srcs, dsts, 128u), &view1).has_value());
        ctx->WaitIdle();
        std::array<FrameCompletion, 4> done{};
        (void)ctx->PollCompleted(done);
    }

    // Destroy Generation 1 pool and reconstruct Generation 2 (4 workers) at the EXACT SAME address.
    pool1->~ThreadPool();
    std::vector<RenderWorkerContext *> ctxs2(4u, nullptr);
    ThreadPool                        *pool2 = new (poolStorage) ThreadPool(4u, [&ctxs2](uint32_t idx) -> ThreadContext * {
        auto *c    = new RenderWorkerContext();
        ctxs2[idx] = c;
        return c;
    });
    ASSERT_EQ(reinterpret_cast<uintptr_t>(pool2), addr1);
    const auto view2 = std::get<RenderWorkerPool>(RenderWorkerPool::Wrap(*pool2, 2u, ctxs2));

    // Submit a frame on Generation 2 and leave it IN FLIGHT while rebuilding to Generation 3 (2 workers)!
    ASSERT_TRUE(SubmitGraph(*ctx, BuildParallelCopyGraph(810u, srcs, dsts, 128u), &view2).has_value());

    pool2->~ThreadPool();
    std::vector<RenderWorkerContext *> ctxs3(2u, nullptr);
    ThreadPool                        *pool3 = new (poolStorage) ThreadPool(2u, [&ctxs3](uint32_t idx) -> ThreadContext * {
        auto *c    = new RenderWorkerContext();
        ctxs3[idx] = c;
        return c;
    });
    ASSERT_EQ(reinterpret_cast<uintptr_t>(pool3), addr1);
    const auto view3 = std::get<RenderWorkerPool>(RenderWorkerPool::Wrap(*pool3, 3u, ctxs3));

    ASSERT_TRUE(SubmitGraph(*ctx, BuildParallelCopyGraph(820u, srcs, dsts, 128u), &view3).has_value());

    ctx->WaitIdle();
    std::array<FrameCompletion, 8> done{};
    const size_t                   completedCount = ctx->PollCompleted(done);
    EXPECT_EQ(completedCount, 2u);
    for (size_t i = 0; i < completedCount; ++i) {
        EXPECT_EQ(done[i].status, FrameCompletionStatus::COMPLETE);
    }

    for (uint32_t i = 0; i < kPassCount; ++i) {
        const auto bytes = std::get<std::vector<uint8_t>>(backend.ReadMockBuffer(dsts[i]));
        EXPECT_EQ(bytes[0], static_cast<uint8_t>(0x30u + i));
    }

    pool3->~ThreadPool();
    for (uint32_t i = 0; i < kPassCount; ++i) {
        (void)backend.DestroyBuffer(srcs[i]);
        (void)backend.DestroyBuffer(dsts[i]);
    }
}

TEST(FrameContextAndParallelLaneBlindTest, FrameUploadRingWrapOverflowAndGpuProfilingToggle)
{
    MockRenderBackendConfig cfg{};
    cfg.autoCompleteOnSubmit = true;
    MockRenderBackend backend(cfg);

    FrameContextInit initA{};
    initA.inflightFrames  = 2u;
    initA.uploadRingBytes = 64ull * 1024;
    initA.maxUploadBytes  = 128ull * 1024;
    auto ctxARes          = backend.CreateFrameContext(initA);
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<IFrameContext>>(ctxARes));
    auto ctxA = std::move(std::get<std::unique_ptr<IFrameContext>>(ctxARes));

    auto ctxB = CreateReadyContext(backend, 2u);
    ASSERT_NE(ctxB, nullptr);

    // Per-context GPU profiling toggle is independent across contexts.
    EXPECT_FALSE(ctxA->IsGpuProfilingEnabled());
    EXPECT_FALSE(ctxB->IsGpuProfilingEnabled());
    (void)ctxA->SetGpuProfilingEnabled(true);
    EXPECT_TRUE(ctxA->IsGpuProfilingEnabled());
    EXPECT_FALSE(ctxB->IsGpuProfilingEnabled());
    (void)ctxA->SetGpuProfilingEnabled(false);
    EXPECT_FALSE(ctxA->IsGpuProfilingEnabled());

    // Zero-size and single allocation exceeding maxUploadBytes rejected cleanly.
    const auto slotRes = ctxA->BeginSlot();
    ASSERT_TRUE(std::holds_alternative<BackendFrameSlot>(slotRes));
    const auto slot = std::get<BackendFrameSlot>(slotRes);

    EXPECT_TRUE(std::holds_alternative<FrameError>(ctxA->AllocateFrameUpload(slot, 0u, 256u)));
    const auto hugeRes = ctxA->AllocateFrameUpload(slot, 256ull * 1024, 256u);
    ASSERT_TRUE(std::holds_alternative<FrameError>(hugeRes));
    EXPECT_EQ(std::get<FrameError>(hugeRes).code, FrameErrorCode::OUT_OF_MEMORY);
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(ctxA->Discard(slot)));

    // Repeated 16 KiB upload allocations across 24 frames wrap/reclaim cleanly inside the 64 KiB ring.
    for (uint32_t f = 0; f < 24u; ++f) {
        const auto s = std::get<BackendFrameSlot>(ctxA->BeginSlot());
        const auto u = ctxA->AllocateFrameUpload(s, 16ull * 1024, 256u);
        ASSERT_TRUE(std::holds_alternative<BackendUploadSlice>(u)) << "Upload ring failed to wrap/reclaim at frame " << f;
        const auto slice = std::get<BackendUploadSlice>(u);
        EXPECT_NE(slice.cpuPtr, nullptr);
        EXPECT_EQ(slice.offset % 256u, 0u);
        ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(ctxA->Discard(s)));
    }
}
