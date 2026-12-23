#include <aurora/rdg/FrozenFrameGraph.h>
#include <common/MockRenderBackend.h>
#include <common/SerialRetirementQueue.h>

#include <atomic>
#include <gtest/gtest.h>

using namespace sky::aurora;

TEST(MockRenderBackendTest, GenerationalHandlesForeignEpochAndBindlessLifecycle)
{
    MockRenderBackend backend;
    const uint32_t    epoch1 = backend.GetDeviceEpoch();
    EXPECT_EQ(epoch1, 1u);

    BackendBufferDesc bufDesc{};
    bufDesc.size  = 256;
    bufDesc.usage = BufferUsageFlagBit::STORAGE | BufferUsageFlagBit::TRANSFER_DST;
    auto bufRes   = backend.CreateBuffer(bufDesc);
    ASSERT_TRUE(std::holds_alternative<BufferHandle>(bufRes));
    const auto h1 = std::get<BufferHandle>(bufRes);
    EXPECT_TRUE(h1.IsValid());
    EXPECT_EQ(h1.epoch, epoch1);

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

    // Foreign-epoch handle is rejected deterministically.
    auto foreign = h2;
    foreign.epoch = epoch1 + 99u;
    EXPECT_TRUE(std::holds_alternative<FrameError>(backend.DestroyBuffer(foreign)));

    // Unregister bindless handle and verify stale bindless rejection.
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(backend.UnregisterBindless(bl1)));
    EXPECT_TRUE(std::holds_alternative<FrameError>(backend.UnregisterBindless(bl1)));

    // Resetting device epoch invalidates all previously created handles.
    backend.ResetDeviceEpoch();
    EXPECT_EQ(backend.GetDeviceEpoch(), epoch1 + 1u);
    EXPECT_TRUE(std::holds_alternative<FrameError>(backend.DestroyBuffer(h2)));
}

TEST(MockRenderBackendTest, StreamingUploadReadbackSerialRetirementAndWakeup)
{
    MockRenderBackend backend;
    std::atomic<uint32_t> wakeups{0};
    backend.SetWakeupCallback([&]() { ++wakeups; });

    BackendBufferDesc bufDesc{};
    bufDesc.size  = 64;
    bufDesc.usage = BufferUsageFlagBit::TRANSFER_DST | BufferUsageFlagBit::TRANSFER_SRC;
    const auto buf = std::get<BufferHandle>(backend.CreateBuffer(bufDesc));

    // Upload 16 bytes into offset 8.
    StreamingUploadBatch upload;
    upload.buffers.push_back({buf, 8, {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16}});
    auto uploadSerialRes = backend.SubmitUploadBatch(upload);
    ASSERT_TRUE(std::holds_alternative<uint64_t>(uploadSerialRes));
    const uint64_t uploadSerial = std::get<uint64_t>(uploadSerialRes);
    EXPECT_EQ(uploadSerial, 1u);

    // Compressed BC7 misaligned upload must fail cleanly.
    BackendImageDesc bc7Desc{};
    bc7Desc.format = PixelFormat::BC7_UNORM_BLOCK;
    bc7Desc.extent = {16, 16, 1};
    bc7Desc.usage  = ImageUsageFlagBit::TRANSFER_DST | ImageUsageFlagBit::SAMPLED;
    const auto bc7 = std::get<ImageHandle>(backend.CreateImage(bc7Desc));

    StreamingUploadBatch badImgUpload;
    badImgUpload.images.push_back({bc7, 0, 0, {2, 0, 0}, {8, 8, 1}, 32, std::vector<uint8_t>(64, 0u)});
    EXPECT_TRUE(std::holds_alternative<FrameError>(backend.SubmitUploadBatch(badImgUpload)));

    // Submit empty graph with a buffer readback request.
    FrameGraphData emptyData;
    auto           graph = std::make_shared<FrozenFrameGraph>(42, std::move(emptyData));
    ReadbackRequest rb{};
    rb.requestId = 777;
    rb.kind      = ReadbackKind::BUFFER;
    rb.buffer    = buf;
    rb.offset    = 8;
    rb.size      = 8;

    auto frameSerialRes = backend.ExecuteFrame(graph, std::span<const ReadbackRequest>(&rb, 1));
    ASSERT_TRUE(std::holds_alternative<uint64_t>(frameSerialRes));
    const uint64_t frameSerial = std::get<uint64_t>(frameSerialRes);
    EXPECT_EQ(frameSerial, 2u);

    // Before completion, serial stays 0 and readback is not ready.
    SerialRetirementQueue retireQueue;
    bool                  retired = false;
    retireQueue.Enqueue(frameSerial, [&]() { retired = true; });
    EXPECT_EQ(backend.PollCompletedSerial(), 0u);
    EXPECT_TRUE(backend.ConsumeCompletedReadbacks().empty());
    EXPECT_EQ(retireQueue.Reclaim(backend.PollCompletedSerial()), 0u);
    EXPECT_FALSE(retired);

    // Complete upload serial (1) -> still not enough for frameSerial (2).
    backend.CompleteUpTo(uploadSerial);
    EXPECT_EQ(backend.PollCompletedSerial(), 1u);
    EXPECT_EQ(retireQueue.Reclaim(backend.PollCompletedSerial()), 0u);
    EXPECT_TRUE(backend.ConsumeCompletedReadbacks().empty());

    // Complete frame serial (2) -> readback arrives with exact uploaded bytes and retirement runs.
    backend.CompleteUpTo(frameSerial);
    EXPECT_EQ(backend.PollCompletedSerial(), 2u);
    EXPECT_GE(wakeups.load(), 2u);
    EXPECT_EQ(retireQueue.Reclaim(backend.PollCompletedSerial()), 1u);
    EXPECT_TRUE(retired);

    const auto completed = backend.ConsumeCompletedReadbacks();
    ASSERT_EQ(completed.size(), 1u);
    EXPECT_TRUE(completed[0].succeeded);
    EXPECT_EQ(completed[0].requestId, 777u);
    EXPECT_EQ(completed[0].payload, (std::vector<uint8_t>{1, 2, 3, 4, 5, 6, 7, 8}));
}

TEST(MockRenderBackendTest, DeviceLostFailsClosedAndCancelsPendingReadbacks)
{
    MockRenderBackend backend;
    BackendBufferDesc bufDesc{};
    bufDesc.size  = 32;
    bufDesc.usage = BufferUsageFlagBit::TRANSFER_SRC;
    const auto buf = std::get<BufferHandle>(backend.CreateBuffer(bufDesc));

    ReadbackRequest rb{};
    rb.requestId = 99;
    rb.kind      = ReadbackKind::BUFFER;
    rb.buffer    = buf;
    rb.offset    = 0;
    rb.size      = 16;
    ASSERT_TRUE(std::holds_alternative<uint64_t>(backend.ExecuteFrame(nullptr, std::span<const ReadbackRequest>(&rb, 1))));

    backend.InjectDeviceLost("Simulated GPU hang");
    EXPECT_TRUE(backend.IsDeviceLost());

    // Pending readbacks are resolved as DEVICE_LOST.
    const auto readbacks = backend.ConsumeCompletedReadbacks();
    ASSERT_EQ(readbacks.size(), 1u);
    EXPECT_FALSE(readbacks[0].succeeded);
    EXPECT_EQ(readbacks[0].error.code, FrameErrorCode::DEVICE_LOST);

    // Subsequent creates, uploads, and frames fail closed with DEVICE_LOST.
    auto createAfterLoss = backend.CreateBuffer(bufDesc);
    ASSERT_TRUE(std::holds_alternative<FrameError>(createAfterLoss));
    EXPECT_EQ(std::get<FrameError>(createAfterLoss).code, FrameErrorCode::DEVICE_LOST);

    auto frameAfterLoss = backend.ExecuteFrame(nullptr);
    ASSERT_TRUE(std::holds_alternative<FrameError>(frameAfterLoss));
    EXPECT_EQ(std::get<FrameError>(frameAfterLoss).code, FrameErrorCode::DEVICE_LOST);
}

TEST(MockRenderBackendTest, BindlessHandleKindAndSeparateResourceSamplerCapacities)
{
    MockRenderBackendConfig cfg;
    cfg.capabilities.maxBindlessResources = 2u;
    cfg.capabilities.maxBindlessSamplers  = 1u;
    MockRenderBackend backend(cfg);

    BackendBufferDesc bdesc{};
    bdesc.size  = 64u;
    bdesc.usage = BufferUsageFlagBit::STORAGE;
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
    const auto hBuf = std::get<BindlessHandle>(hBufRes);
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

    // 32 MiB buffer exceeds the 16 MiB shadow storage cap; readback beyond shadow cap must not unsigned-underflow.
    BackendBufferDesc bdesc;
    bdesc.size  = 32ull * 1024ull * 1024ull;
    bdesc.usage = BufferUsageFlagBit::STORAGE | BufferUsageFlagBit::TRANSFER_SRC | BufferUsageFlagBit::TRANSFER_DST;
    const auto buf = std::get<BufferHandle>(backend.CreateBuffer(bdesc));

    FrameGraphData emptyData;
    auto           frozen = std::make_shared<FrozenFrameGraph>(99, std::move(emptyData));

    ReadbackRequest highOffsetReq;
    highOffsetReq.requestId = 9001u;
    highOffsetReq.kind      = ReadbackKind::BUFFER;
    highOffsetReq.buffer    = buf;
    highOffsetReq.offset    = 20ull * 1024ull * 1024ull;
    highOffsetReq.size      = 16u;

    const auto serial = std::get<uint64_t>(backend.ExecuteFrame(frozen, std::span<const ReadbackRequest>(&highOffsetReq, 1)));
    backend.CompleteUpTo(serial);
    const auto completed = backend.ConsumeCompletedReadbacks();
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

    StreamingUploadBatch bad3d;
    bad3d.images.push_back({img, 0, 0, {0, 0, 1}, {4, 4, 2}, 16, std::vector<uint8_t>(4u * 4u * 2u * 4u, 0u)});
    const auto uploadRes = backend.SubmitUploadBatch(bad3d);
    ASSERT_TRUE(std::holds_alternative<FrameError>(uploadRes));
    EXPECT_EQ(std::get<FrameError>(uploadRes).code, FrameErrorCode::INVALID_ARGUMENT);

    (void)backend.DestroyBuffer(buf);
    (void)backend.DestroyImage(img);
}
