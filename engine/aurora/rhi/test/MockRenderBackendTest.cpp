#include <aurora/backend/IFrameContext.h>
#include <aurora/rdg/FrozenFrameGraph.h>
#include <common/MockRenderBackend.h>

#include <array>
#include <atomic>
#include <cstring>
#include <gtest/gtest.h>

using namespace sky::aurora;

namespace {
    std::shared_ptr<const FrozenFrameGraph> MakeMinimalRasterGraph(uint64_t graphId)
    {
        FrameGraphData  data;
        FrameGraphImage img;
        img.transient         = true;
        img.descriptor.format = PixelFormat::RGBA8_UNORM;
        img.descriptor.extent = {4u, 4u, 1u};
        img.descriptor.usage  = ImageUsageFlagBit::RENDER_TARGET;
        img.final             = ImageLayout::GENERAL;
        data.images.push_back(std::move(img));

        FrameRasterPass pass;
        pass.color      = {graphId, 0u};
        pass.sideEffect = true;
        data.passes.push_back(std::move(pass));
        return std::make_shared<const FrozenFrameGraph>(graphId, std::move(data));
    }

    uint64_t SubmitNonBlockingWithReadback(IFrameContext &ctx, uint64_t graphId, const ReadbackRequest &rb)
    {
        auto slotRes = ctx.BeginSlot();
        EXPECT_TRUE(std::holds_alternative<BackendFrameSlot>(slotRes));
        if (!std::holds_alternative<BackendFrameSlot>(slotRes)) {
            return 0u;
        }
        const auto slot        = std::get<BackendFrameSlot>(slotRes);
        auto       compiledRes = ctx.Compile(slot, MakeMinimalRasterGraph(graphId));
        EXPECT_TRUE(std::holds_alternative<std::unique_ptr<BackendCompiledFrame>>(compiledRes));
        if (!std::holds_alternative<std::unique_ptr<BackendCompiledFrame>>(compiledRes)) {
            (void)ctx.Discard(slot);
            return 0u;
        }
        auto compiled    = std::move(std::get<std::unique_ptr<BackendCompiledFrame>>(compiledRes));
        auto dispatchRes = ctx.Dispatch(compiled, nullptr);
        EXPECT_TRUE(std::holds_alternative<EncodingTicket>(dispatchRes));
        if (!std::holds_alternative<EncodingTicket>(dispatchRes)) {
            (void)ctx.Discard(slot);
            return 0u;
        }
        auto collectRes = ctx.TryCollect(std::get<EncodingTicket>(dispatchRes));
        EXPECT_TRUE(std::holds_alternative<std::unique_ptr<RecordedFrame>>(collectRes));
        if (!std::holds_alternative<std::unique_ptr<RecordedFrame>>(collectRes)) {
            (void)ctx.Discard(slot);
            return 0u;
        }
        auto recorded  = std::move(std::get<std::unique_ptr<RecordedFrame>>(collectRes));
        auto submitRes = ctx.Submit(recorded, {}, std::span<const ReadbackRequest>(&rb, 1));
        EXPECT_TRUE(std::holds_alternative<SubmissionAccepted>(submitRes));
        if (!std::holds_alternative<SubmissionAccepted>(submitRes)) {
            return 0u;
        }
        return std::get<SubmissionAccepted>(submitRes).token.serial;
    }

    std::variant<FrameError, SyncPoint> SubmitZeroCopyBufferBytes(IRenderBackend            &backend,
                                                                  BufferHandle               dst,
                                                                  uint64_t                   dstOffset,
                                                                  std::span<const uint8_t>   bytes)
    {
        auto stgRes = backend.AcquireUploadStaging(bytes.size(), 64u);
        if (auto *err = std::get_if<FrameError>(&stgRes)) {
            return *err;
        }
        const auto staging = std::get<UploadStaging>(stgRes);
        std::memcpy(staging.cpuPtr, bytes.data(), bytes.size());

        UploadCommand cmd{};
        cmd.kind          = UploadCommandKind::BUFFER;
        cmd.stagingToken  = staging.token;
        cmd.stagingOffset = 0u;
        cmd.byteSize      = bytes.size();
        cmd.dstBuffer     = dst;
        cmd.dstOffset     = dstOffset;
        const std::array<UploadCommand, 1> cmds{cmd};
        auto                               res = backend.SubmitUploads(cmds, QueueClass::TRANSFER);
        if (std::holds_alternative<FrameError>(res)) {
            (void)backend.ReleaseUploadStaging(staging.token);
        }
        return res;
    }
} // namespace

TEST(MockRenderBackendTest, GenerationalHandlesAndBindlessLifecycle)
{
    MockRenderBackend backend;

    BackendBufferDesc bufDesc{};
    bufDesc.size  = 256;
    bufDesc.usage = BufferUsageFlagBit::STORAGE | BufferUsageFlagBit::TRANSFER_DST;
    auto bufRes   = backend.CreateBuffer(bufDesc);
    ASSERT_TRUE(std::holds_alternative<BufferHandle>(bufRes));
    const auto h1 = std::get<BufferHandle>(bufRes);
    EXPECT_TRUE(h1.IsValid());

    auto blRes = backend.RegisterBindlessBuffer(h1, BindlessResourceKind::STORAGE_BUFFER);
    ASSERT_TRUE(std::holds_alternative<BindlessHandle>(blRes));
    const auto bl1 = std::get<BindlessHandle>(blRes);
    EXPECT_TRUE(bl1.IsValid());
    EXPECT_EQ(backend.GetLiveResourceCounts().bindless, 1u);

    // Destroy handle, verify double-destroy fails, and verify reused slot increments generation.
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(backend.DestroyBuffer(h1)));
    EXPECT_TRUE(std::holds_alternative<FrameError>(backend.DestroyBuffer(h1)));

    auto bufRes2 = backend.CreateBuffer(bufDesc);
    ASSERT_TRUE(std::holds_alternative<BufferHandle>(bufRes2));
    const auto h2 = std::get<BufferHandle>(bufRes2);
    EXPECT_EQ(h2.index, h1.index);
    EXPECT_NE(h2.generation, h1.generation);

    // Stale generation handle is rejected deterministically without affecting live h2.
    EXPECT_TRUE(std::holds_alternative<FrameError>(backend.DestroyBuffer(h1)));
    EXPECT_TRUE(backend.GetBufferDesc(h2).has_value());

    // Unregister bindless handle and verify stale bindless rejection.
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(backend.UnregisterBindless(bl1)));
    EXPECT_TRUE(std::holds_alternative<FrameError>(backend.UnregisterBindless(bl1)));

    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(backend.DestroyBuffer(h2)));
}

TEST(MockRenderBackendTest, StreamingUploadReadbackSerialRetirementAndWakeup)
{
    MockRenderBackendConfig cfg{};
    cfg.autoCompleteUploads = false;
    MockRenderBackend backend(cfg);
    auto              ctxRes = backend.CreateFrameContext();
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<IFrameContext>>(ctxRes));
    auto                  ctx = std::move(std::get<std::unique_ptr<IFrameContext>>(ctxRes));
    std::atomic<uint32_t> wakeups{0};
    const uint64_t        uploadListenerId = backend.AddUploadCompletionListener([&]() { ++wakeups; });
    EXPECT_NE(uploadListenerId, 0u);
    ctx->SetCompletionNotify([&]() { ++wakeups; });

    BackendBufferDesc bufDesc{};
    bufDesc.size   = 64;
    bufDesc.usage  = BufferUsageFlagBit::TRANSFER_DST | BufferUsageFlagBit::TRANSFER_SRC;
    const auto buf = std::get<BufferHandle>(backend.CreateBuffer(bufDesc));

    // Upload 16 bytes into offset 8 via zero-copy staging.
    const std::array<uint8_t, 16> payload{1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16};
    auto                          uploadPointRes = SubmitZeroCopyBufferBytes(backend, buf, 8u, payload);
    ASSERT_TRUE(std::holds_alternative<SyncPoint>(uploadPointRes));
    const SyncPoint uploadPoint = std::get<SyncPoint>(uploadPointRes);
    EXPECT_TRUE(uploadPoint.IsValid());
    EXPECT_EQ(uploadPoint.value, 1u);

    // Compressed BC7 misaligned upload must fail cleanly.
    BackendImageDesc bc7Desc{};
    bc7Desc.format = PixelFormat::BC7_UNORM_BLOCK;
    bc7Desc.extent = {16, 16, 1};
    bc7Desc.usage  = ImageUsageFlagBit::TRANSFER_DST | ImageUsageFlagBit::SAMPLED;
    const auto bc7 = std::get<ImageHandle>(backend.CreateImage(bc7Desc));

    {
        const auto badStgRes = backend.AcquireUploadStaging(64u, 64u);
        ASSERT_TRUE(std::holds_alternative<UploadStaging>(badStgRes));
        const auto    badStg = std::get<UploadStaging>(badStgRes);
        UploadCommand badCmd{};
        badCmd.kind         = UploadCommandKind::IMAGE;
        badCmd.stagingToken = badStg.token;
        badCmd.byteSize     = 64u;
        badCmd.dstImage     = bc7;
        badCmd.imageOffset  = {2, 0, 0};
        badCmd.imageExtent  = {8, 8, 1};
        badCmd.rowPitch     = 32u;
        const std::array<UploadCommand, 1> badCmds{badCmd};
        EXPECT_TRUE(std::holds_alternative<FrameError>(backend.SubmitUploads(badCmds, QueueClass::TRANSFER)));
        (void)backend.ReleaseUploadStaging(badStg.token);
    }

    // Submit non-blocking frame with a buffer readback request so it stays in-flight until manually completed.
    ReadbackRequest rb{};
    rb.requestId = 777;
    rb.kind      = ReadbackKind::BUFFER;
    rb.buffer    = buf;
    rb.offset    = 8;
    rb.size      = 8;

    const uint64_t frameSerial = SubmitNonBlockingWithReadback(*ctx, 42u, rb);
    ASSERT_GE(frameSerial, 1u);

    // Before completion, upload stays PENDING, frame completed stays 0, and readback is not ready.
    bool      retired = false;
    RetireSet retire;
    retire.points.push_back(SyncPoint{ctx->GetTimelineId(), frameSerial});
    backend.EnqueueRetire(std::move(retire), [&]() { retired = true; });
    EXPECT_EQ(backend.QueryUpload(uploadPoint), UploadStatus::PENDING);
    EXPECT_FALSE(backend.IsPointCompleted(uploadPoint));
    EXPECT_EQ(ctx->CompletedValue(), 0u);
    EXPECT_TRUE(ctx->ConsumeReadbacks().empty());
    EXPECT_EQ(backend.ReclaimRetired(), 0u);
    EXPECT_FALSE(retired);

    // Complete upload timeline only -> upload completes while the independent frame timeline remains pending.
    backend.CompleteUploadUpTo(uploadPoint.value);
    EXPECT_EQ(backend.QueryUpload(uploadPoint), UploadStatus::COMPLETE);
    EXPECT_TRUE(backend.IsPointCompleted(uploadPoint));
    EXPECT_LT(ctx->CompletedValue(), frameSerial);
    EXPECT_EQ(backend.ReclaimRetired(), 0u);
    EXPECT_TRUE(ctx->ConsumeReadbacks().empty());

    // Complete frame timeline -> readback arrives with exact uploaded bytes and retirement runs.
    backend.CompleteTimeline(ctx->GetTimelineId(), frameSerial);
    EXPECT_GE(ctx->CompletedValue(), frameSerial);
    EXPECT_TRUE(backend.IsPointCompleted(SyncPoint{ctx->GetTimelineId(), frameSerial}));
    EXPECT_GE(wakeups.load(), 2u);
    EXPECT_EQ(backend.ReclaimRetired(), 1u);
    EXPECT_TRUE(retired);

    const auto completed = ctx->ConsumeReadbacks();
    ASSERT_EQ(completed.size(), 1u);
    EXPECT_TRUE(completed[0].succeeded);
    EXPECT_EQ(completed[0].requestId, 777u);
    EXPECT_EQ(completed[0].payload, (std::vector<uint8_t>{1, 2, 3, 4, 5, 6, 7, 8}));

    backend.RemoveUploadCompletionListener(uploadListenerId);
    ctx->SetCompletionNotify(nullptr);
    ctx->WaitIdle();
}

TEST(MockRenderBackendTest, DeviceLostFailsClosedAndCancelsPendingReadbacks)
{
    MockRenderBackend backend;
    auto              ctxRes = backend.CreateFrameContext();
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<IFrameContext>>(ctxRes));
    auto              ctx = std::move(std::get<std::unique_ptr<IFrameContext>>(ctxRes));
    BackendBufferDesc bufDesc{};
    bufDesc.size   = 32;
    bufDesc.usage  = BufferUsageFlagBit::TRANSFER_SRC;
    const auto buf = std::get<BufferHandle>(backend.CreateBuffer(bufDesc));

    ReadbackRequest rb{};
    rb.requestId = 99;
    rb.kind      = ReadbackKind::BUFFER;
    rb.buffer    = buf;
    rb.offset    = 0;
    rb.size      = 16;
    ASSERT_GE(SubmitNonBlockingWithReadback(*ctx, 43u, rb), 1u);

    backend.InjectDeviceLost("Simulated GPU hang");
    EXPECT_TRUE(backend.IsDeviceLost());

    // Pending readbacks are resolved as DEVICE_LOST.
    const auto readbacks = ctx->ConsumeReadbacks();
    ASSERT_EQ(readbacks.size(), 1u);
    EXPECT_FALSE(readbacks[0].succeeded);
    EXPECT_EQ(readbacks[0].error.code, FrameErrorCode::DEVICE_LOST);

    // Subsequent creates, uploads, and frames fail closed with DEVICE_LOST.
    auto createAfterLoss = backend.CreateBuffer(bufDesc);
    ASSERT_TRUE(std::holds_alternative<FrameError>(createAfterLoss));
    EXPECT_EQ(std::get<FrameError>(createAfterLoss).code, FrameErrorCode::DEVICE_LOST);

    auto slotAfterLoss = ctx->BeginSlot();
    ASSERT_TRUE(std::holds_alternative<FrameError>(slotAfterLoss));
    EXPECT_EQ(std::get<FrameError>(slotAfterLoss).code, FrameErrorCode::DEVICE_LOST);

    ctx->WaitIdle();
}

TEST(MockRenderBackendTest, BindlessHandleKindAndSeparateResourceSamplerCapacities)
{
    MockRenderBackendConfig cfg;
    cfg.capabilities.maxBindlessResources = 2u;
    cfg.capabilities.maxBindlessSamplers  = 1u;
    MockRenderBackend backend(cfg);

    BackendBufferDesc bdesc{};
    bdesc.size        = 64u;
    bdesc.usage       = BufferUsageFlagBit::STORAGE;
    const auto bufRes = backend.CreateBuffer(bdesc);
    ASSERT_TRUE(std::holds_alternative<BufferHandle>(bufRes));
    const auto buf = std::get<BufferHandle>(bufRes);

    BackendImageDesc idesc{};
    idesc.format      = PixelFormat::RGBA8_UNORM;
    idesc.extent      = {4u, 4u, 1u};
    idesc.mipLevels   = 1u;
    idesc.arrayLayers = 1u;
    idesc.usage       = ImageUsageFlagBit::SAMPLED;
    const auto imgRes = backend.CreateImage(idesc);
    ASSERT_TRUE(std::holds_alternative<ImageHandle>(imgRes));
    const auto img = std::get<ImageHandle>(imgRes);

    BackendSamplerDesc sdesc{};
    const auto         smpRes = backend.CreateSampler(sdesc);
    ASSERT_TRUE(std::holds_alternative<SamplerHandle>(smpRes));
    const auto smp = std::get<SamplerHandle>(smpRes);

    const auto hBufRes = backend.RegisterBindlessBuffer(buf, BindlessResourceKind::STORAGE_BUFFER);
    ASSERT_TRUE(std::holds_alternative<BindlessHandle>(hBufRes));
    const auto hBuf    = std::get<BindlessHandle>(hBufRes);
    const auto hImgRes = backend.RegisterBindlessImage(img, BindlessResourceKind::SAMPLED_IMAGE);
    ASSERT_TRUE(std::holds_alternative<BindlessHandle>(hImgRes));
    const auto hImg = std::get<BindlessHandle>(hImgRes);
    EXPECT_EQ(hBuf.kind, BindlessResourceKind::STORAGE_BUFFER);
    EXPECT_EQ(hImg.kind, BindlessResourceKind::SAMPLED_IMAGE);

    // Resource table full, but sampler table still has 1 independent slot.
    const auto resFull = backend.RegisterBindlessBuffer(buf, BindlessResourceKind::STORAGE_BUFFER);
    ASSERT_TRUE(std::holds_alternative<FrameError>(resFull));
    EXPECT_EQ(std::get<FrameError>(resFull).code, FrameErrorCode::OUT_OF_MEMORY);

    const auto hSmp = std::get<BindlessHandle>(backend.RegisterBindlessSampler(smp));
    EXPECT_EQ(hSmp.index, 0u);
    EXPECT_EQ(hSmp.kind, BindlessResourceKind::SAMPLER);
    const auto smpFull = backend.RegisterBindlessSampler(smp);
    ASSERT_TRUE(std::holds_alternative<FrameError>(smpFull));
    EXPECT_EQ(std::get<FrameError>(smpFull).code, FrameErrorCode::OUT_OF_MEMORY);

    auto tampered = hSmp;
    tampered.kind = BindlessResourceKind::SAMPLED_IMAGE;
    EXPECT_TRUE(std::holds_alternative<FrameError>(backend.UnregisterBindless(tampered)));
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(backend.UnregisterBindless(hSmp)));
    const auto hSmp2 = std::get<BindlessHandle>(backend.RegisterBindlessSampler(smp));
    EXPECT_EQ(hSmp2.index, 0u);
    EXPECT_EQ(hSmp2.generation, hSmp.generation + 1u);
}

TEST(MockRenderBackendTest, ReadbackRejectsOutOfBoundsBufferOffsetAnd3DImageDepth)
{
    MockRenderBackend backend;
    auto              ctxRes = backend.CreateFrameContext();
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<IFrameContext>>(ctxRes));
    auto ctx = std::move(std::get<std::unique_ptr<IFrameContext>>(ctxRes));

    // 32 MiB buffer exceeds the 16 MiB shadow storage cap; readback beyond shadow cap must not unsigned-underflow.
    BackendBufferDesc bdesc;
    bdesc.size     = 32ull * 1024ull * 1024ull;
    bdesc.usage    = BufferUsageFlagBit::STORAGE | BufferUsageFlagBit::TRANSFER_SRC | BufferUsageFlagBit::TRANSFER_DST;
    const auto buf = std::get<BufferHandle>(backend.CreateBuffer(bdesc));

    ReadbackRequest highOffsetReq;
    highOffsetReq.requestId = 9001u;
    highOffsetReq.kind      = ReadbackKind::BUFFER;
    highOffsetReq.buffer    = buf;
    highOffsetReq.offset    = 20ull * 1024ull * 1024ull;
    highOffsetReq.size      = 16u;

    const uint64_t serial = SubmitNonBlockingWithReadback(*ctx, 99u, highOffsetReq);
    ASSERT_GE(serial, 1u);
    backend.CompleteTimeline(ctx->GetTimelineId(), serial);
    const auto completed = ctx->ConsumeReadbacks();
    ASSERT_EQ(completed.size(), 1u);
    EXPECT_EQ(completed[0].requestId, 9001u);
    EXPECT_TRUE(completed[0].succeeded);
    EXPECT_EQ(completed[0].payload.size(), 16u);

    // 3D image upload with z + depth > mip depth must fail bounds validation.
    BackendImageDesc idesc;
    idesc.imageType = ImageType::IMAGE_3D;
    idesc.format    = PixelFormat::RGBA8_UNORM;
    idesc.extent    = {4u, 4u, 2u};
    idesc.usage     = ImageUsageFlagBit::TRANSFER_SRC | ImageUsageFlagBit::TRANSFER_DST;
    const auto img  = std::get<ImageHandle>(backend.CreateImage(idesc));

    const uint64_t bad3dBytes = 4u * 4u * 2u * 4u;
    const auto     badStgRes  = backend.AcquireUploadStaging(bad3dBytes, 64u);
    ASSERT_TRUE(std::holds_alternative<UploadStaging>(badStgRes));
    const auto    badStg = std::get<UploadStaging>(badStgRes);
    UploadCommand bad3d{};
    bad3d.kind         = UploadCommandKind::IMAGE;
    bad3d.stagingToken = badStg.token;
    bad3d.byteSize     = bad3dBytes;
    bad3d.dstImage     = img;
    bad3d.imageOffset  = {0, 0, 1};
    bad3d.imageExtent  = {4, 4, 2};
    bad3d.rowPitch     = 16u;
    const std::array<UploadCommand, 1> cmds{bad3d};
    const auto                         uploadRes = backend.SubmitUploads(cmds, QueueClass::TRANSFER);
    ASSERT_TRUE(std::holds_alternative<FrameError>(uploadRes));
    EXPECT_EQ(std::get<FrameError>(uploadRes).code, FrameErrorCode::INVALID_ARGUMENT);
    (void)backend.ReleaseUploadStaging(badStg.token);

    ctx->WaitIdle();
    (void)backend.DestroyBuffer(buf);
    (void)backend.DestroyImage(img);
}
