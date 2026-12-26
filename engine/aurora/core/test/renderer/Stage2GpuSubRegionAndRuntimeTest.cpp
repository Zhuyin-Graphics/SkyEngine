#include <aurora/backend/BackendTypes.h>
#include <aurora/backend/IFrameContext.h>
#include <aurora/backend/IRenderBackend.h>
#include <aurora/rdg/FrozenFrameGraph.h>
#include <aurora/renderer/IRenderer.h>
#include <aurora/renderer/RenderResourceHost.h>
#include <aurora/renderer/RenderResourceProxies.h>
#include <aurora/renderer/RendererProvider.h>
#include <aurora/resource/MeshBuilder.h>
#include <aurora/rhi/Device.h>
#include <aurora/rhi/Instance.h>
#include <core/math/GeometryGenerator.h>
#include <core/name/Name.h>
#include <core/util/Uuid.h>
#include <gtest/gtest.h>

#include <array>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <memory>
#include <span>
#include <string>
#include <thread>
#include <vector>

using namespace sky;
using namespace sky::aurora;

namespace {

    const char *ApiName(API api)
    {
        switch (api) {
        case API::VULKAN: return "Vulkan";
        case API::DX12: return "DX12";
        case API::METAL: return "Metal";
        default: return "Default";
        }
    }

    std::array<uint8_t, 4> BasePatternPixel(uint32_t x, uint32_t y)
    {
        return {static_cast<uint8_t>((x * 13u + 7u) & 0xFFu), static_cast<uint8_t>((y * 19u + 11u) & 0xFFu),
                static_cast<uint8_t>(((x ^ y) * 15u + 3u) & 0xFFu), 255u};
    }

    std::array<uint8_t, 4> PatchAPixel(uint32_t lx, uint32_t ly)
    {
        return {static_cast<uint8_t>(250u - lx * 10u), static_cast<uint8_t>(15u + ly * 45u), 205u, 255u};
    }

    std::array<uint8_t, 4> PatchBPixel(uint32_t lx, uint32_t ly)
    {
        return {static_cast<uint8_t>(30u + lx * 35u), static_cast<uint8_t>(220u - ly * 25u), 80u, 255u};
    }

    DecodedTextureData MakeCheckerboardRgba8(uint32_t width, uint32_t height)
    {
        DecodedTextureData data;
        data.desc.imageType   = ImageType::IMAGE_2D;
        data.desc.format      = PixelFormat::RGBA8_UNORM;
        data.desc.extent      = {width, height, 1u};
        data.desc.mipLevels   = 1u;
        data.desc.arrayLayers = 1u;
        data.desc.usage       = ImageUsageFlagBit::SAMPLED | ImageUsageFlagBit::TRANSFER_DST | ImageUsageFlagBit::TRANSFER_SRC;

        DecodedImageMip mip;
        mip.mipLevel   = 0u;
        mip.arrayLayer = 0u;
        mip.extent     = {width, height, 1u};
        mip.rowPitch   = width * 4u;
        mip.bytes.resize(static_cast<size_t>(width) * height * 4u);
        for (uint32_t y = 0; y < height; ++y) {
            for (uint32_t x = 0; x < width; ++x) {
                const bool   light = ((x / 4u + y / 4u) & 1u) == 0u;
                const size_t off   = (static_cast<size_t>(y) * width + x) * 4u;
                mip.bytes[off + 0] = light ? 220u : 40u;
                mip.bytes[off + 1] = light ? 210u : 50u;
                mip.bytes[off + 2] = light ? 200u : 60u;
                mip.bytes[off + 3] = 255u;
            }
        }
        data.mips.push_back(std::move(mip));
        return data;
    }

    std::variant<FrameError, std::vector<uint8_t>>
    ReadbackRgba8Image(IRenderBackend &backend, ImageHandle image, const BackendImageDesc &imgDesc, uint64_t graphId, uint64_t requestId)
    {
        const uint64_t totalBytes = static_cast<uint64_t>(imgDesc.extent.width) * imgDesc.extent.height * 4u;

        BackendBufferDesc bufDesc;
        bufDesc.size      = totalBytes;
        bufDesc.usage     = BufferUsageFlagBit::TRANSFER_DST | BufferUsageFlagBit::TRANSFER_SRC;
        bufDesc.memory    = MemoryType::GPU_ONLY;
        bufDesc.debugName = "Stage2SubRectReadbackBuf";
        auto bufRes       = backend.CreateBuffer(bufDesc);
        if (const auto *err = std::get_if<FrameError>(&bufRes)) {
            return *err;
        }
        const BufferHandle dstBuf = std::get<BufferHandle>(bufRes);

        FrameGraphData fg;
        FrameGraphImage gImg;
        gImg.image                  = image;
        gImg.descriptor.imageType   = imgDesc.imageType;
        gImg.descriptor.format      = imgDesc.format;
        gImg.descriptor.extent      = imgDesc.extent;
        gImg.descriptor.mipLevels   = imgDesc.mipLevels;
        gImg.descriptor.arrayLayers = imgDesc.arrayLayers;
        gImg.descriptor.samples     = imgDesc.samples;
        gImg.descriptor.usage       = imgDesc.usage;
        gImg.descriptor.viewUsage   = imgDesc.viewUsage;
        gImg.descriptor.memory      = imgDesc.memory;
        gImg.initial                = ImageLayout::SHADER_READ_ONLY;
        gImg.final                  = ImageLayout::SHADER_READ_ONLY;
        gImg.initialized            = true;
        fg.images.push_back(gImg);

        FrameGraphBuffer gBuf;
        gBuf.buffer      = dstBuf;
        gBuf.usage       = bufDesc.usage;
        gBuf.size        = totalBytes;
        gBuf.initial     = CopyBufferState::COMMON;
        gBuf.final       = CopyBufferState::COPY_SOURCE;
        gBuf.initialized = false;
        fg.buffers.push_back(gBuf);

        BufferImageCopyPass copy;
        copy.buffer                       = GraphBufferHandle{graphId, 0u};
        copy.image                        = GraphImageHandle{graphId, 0u};
        copy.direction                    = ImageCopyDirection::IMAGE_TO_BUFFER;
        copy.sideEffect                   = true;
        copy.profileLabel                 = "Stage2SubRectReadback";
        copy.region.bufferOffset          = 0u;
        copy.region.bufferRowLength       = 0u;
        copy.region.bufferImageHeight     = 0u;
        copy.region.subRange              = {0u, 0u, 1u, AspectFlagBit::COLOR_BIT};
        copy.region.imageOffset           = {0, 0, 0};
        copy.region.imageExtent           = imgDesc.extent;
        fg.passes.push_back(copy);

        fg.exports.push_back(GraphBufferExport{GraphBufferHandle{graphId, 0u}, 0u, totalBytes});
        fg.imageExports.push_back(GraphImageHandle{graphId, 0u});

        auto            graph = std::make_shared<FrozenFrameGraph>(graphId, std::move(fg));
        ReadbackRequest req;
        req.requestId = requestId;
        req.kind      = ReadbackKind::BUFFER;
        req.buffer    = dstBuf;
        req.offset    = 0u;
        req.size      = totalBytes;

        auto ctxRes = backend.CreateFrameContext();
        if (const auto *err = std::get_if<FrameError>(&ctxRes)) {
            (void)backend.DestroyBuffer(dstBuf);
            return *err;
        }
        auto frameContext = std::move(std::get<std::unique_ptr<IFrameContext>>(ctxRes));
        if (!frameContext) {
            (void)backend.DestroyBuffer(dstBuf);
            return FrameError{FrameErrorCode::INVALID_STATE, "Null frame context"};
        }
        struct ContextGuard {
            IFrameContext *ctx = nullptr;
            ~ContextGuard()
            {
                if (ctx) {
                    ctx->WaitIdle();
                }
            }
        } contextGuard{frameContext.get()};

        const auto executeGraph = [&]() -> FrameOperationResult {
            auto slotRes = frameContext->BeginSlot();
            if (const auto *err = std::get_if<FrameError>(&slotRes)) {
                return *err;
            }
            if (!std::holds_alternative<BackendFrameSlot>(slotRes)) {
                return FrameError{FrameErrorCode::INVALID_STATE, "Frame slot unavailable"};
            }
            const auto slot       = std::get<BackendFrameSlot>(slotRes);
            auto       compileRes = frameContext->Compile(slot, graph);
            if (const auto *err = std::get_if<FrameError>(&compileRes)) {
                (void)frameContext->Discard(slot);
                return *err;
            }
            if (std::holds_alternative<FrameNoWork>(compileRes)) {
                (void)frameContext->Discard(slot);
                return FrameOperationComplete{};
            }
            auto plan        = std::move(std::get<std::unique_ptr<BackendCompiledFrame>>(compileRes));
            auto dispatchRes = frameContext->Dispatch(plan, {});
            if (const auto *err = std::get_if<FrameError>(&dispatchRes)) {
                (void)frameContext->Discard(slot);
                return *err;
            }
            const auto ticket   = std::get<EncodingTicket>(dispatchRes);
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
            auto       collect  = frameContext->TryCollect(ticket);
            while (std::holds_alternative<FramePending>(collect) && std::chrono::steady_clock::now() < deadline) {
                std::this_thread::yield();
                collect = frameContext->TryCollect(ticket);
            }
            if (const auto *err = std::get_if<FrameError>(&collect)) {
                (void)frameContext->Discard(slot);
                return *err;
            }
            if (const auto *failed = std::get_if<EncodingFailed>(&collect)) {
                (void)frameContext->Discard(slot);
                return failed->error;
            }
            if (!std::holds_alternative<std::unique_ptr<RecordedFrame>>(collect)) {
                (void)frameContext->Discard(slot);
                return FrameError{FrameErrorCode::INVALID_STATE, "Frame encoding did not complete"};
            }
            auto recorded  = std::move(std::get<std::unique_ptr<RecordedFrame>>(collect));
            auto submitRes = frameContext->Submit(recorded, {}, std::span<const ReadbackRequest>(&req, 1u));
            if (const auto *rejected = std::get_if<SubmissionRejected>(&submitRes)) {
                recorded.reset();
                (void)frameContext->Discard(slot);
                return rejected->error;
            }
            std::array<FrameCompletion, 1> completed{};
            while (std::chrono::steady_clock::now() < deadline) {
                if (frameContext->PollCompleted(completed) > 0u) {
                    if (completed[0].status != FrameCompletionStatus::COMPLETE) {
                        return FrameError{FrameErrorCode::DEVICE_LOST, "Frame completion failed"};
                    }
                    return FrameOperationComplete{};
                }
                std::this_thread::yield();
            }
            return FrameError{FrameErrorCode::INVALID_STATE, "Frame completion timed out"};
        };

        auto execRes = executeGraph();
        frameContext->WaitIdle();
        backend.WaitIdle();
        (void)backend.DestroyBuffer(dstBuf);
        if (const auto *err = std::get_if<FrameError>(&execRes)) {
            return *err;
        }

        auto completed = frameContext->ConsumeReadbacks();
        for (auto &rb : completed) {
            if (rb.requestId == requestId) {
                if (!rb.succeeded) {
                    return rb.error;
                }
                return std::move(rb.payload);
            }
        }
        return FrameError{FrameErrorCode::INVALID_STATE, "Expected readback result was not delivered"};
    }

    std::variant<FrameError, SyncPoint> SubmitZeroCopyImageUpload(IRenderBackend            &backend,
                                                                  ImageHandle                destination,
                                                                  const Offset3D            &imageOffset,
                                                                  const Extent3D            &imageExtent,
                                                                  uint32_t                   rowPitch,
                                                                  bool                       preserveContents,
                                                                  std::span<const uint8_t>   pixels)
    {
        auto stagingRes = backend.AcquireUploadStaging(pixels.size(), 512u);
        if (const auto *err = std::get_if<FrameError>(&stagingRes)) {
            return *err;
        }
        const auto slice = std::get<UploadStaging>(stagingRes);
        std::memcpy(slice.cpuPtr, pixels.data(), pixels.size());
        UploadCommand cmd{};
        cmd.kind             = UploadCommandKind::IMAGE;
        cmd.stagingToken     = slice.token;
        cmd.stagingOffset    = 0u;
        cmd.byteSize         = pixels.size();
        cmd.dstImage         = destination;
        cmd.mipLevel         = 0u;
        cmd.arrayLayer       = 0u;
        cmd.imageOffset      = imageOffset;
        cmd.imageExtent      = imageExtent;
        cmd.rowPitch         = rowPitch;
        cmd.preserveContents = preserveContents;
        auto uploadRes       = backend.SubmitUploads(std::span<const UploadCommand>(&cmd, 1u));
        if (std::holds_alternative<FrameError>(uploadRes)) {
            (void)backend.ReleaseUploadStaging(slice.token);
        }
        return uploadRes;
    }

    bool SubmitAndWaitForFrame(IRenderer                  &renderer,
                               std::unique_ptr<FramePacket> pkt,
                               std::vector<RendererEvent>  &collectedEvents,
                               std::chrono::milliseconds    timeout = std::chrono::milliseconds(5000))
    {
        const uint64_t targetSeq = pkt->sequence;
        const auto     deadline  = std::chrono::steady_clock::now() + timeout;
        while (pkt) {
            const auto res = renderer.TrySubmit(pkt);
            if (res.status == PacketSubmitStatus::ACCEPTED) {
                break;
            }
            if (res.status == PacketSubmitStatus::REJECTED) {
                return false;
            }
            if (std::chrono::steady_clock::now() >= deadline) {
                return false;
            }
            std::array<RendererEvent, 16> batch;
            const size_t                  n = renderer.PollEvents(batch);
            for (size_t i = 0; i < n; ++i) {
                collectedEvents.push_back(std::move(batch[i]));
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }

        while (std::chrono::steady_clock::now() < deadline) {
            std::array<RendererEvent, 16> batch;
            const size_t                  n = renderer.PollEvents(batch);
            for (size_t i = 0; i < n; ++i) {
                const bool done = std::holds_alternative<FrameCompleted>(batch[i]) && std::get<FrameCompleted>(batch[i]).sequence == targetSeq;
                const bool fail = std::holds_alternative<RendererFailure>(batch[i]);
                collectedEvents.push_back(std::move(batch[i]));
                if (fail) {
                    return false;
                }
                if (done) {
                    return true;
                }
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        return false;
    }

    bool ShutdownAndWaitStopped(IRenderer &renderer, std::chrono::milliseconds timeout = std::chrono::milliseconds(5000))
    {
        renderer.RequestShutdown();
        const auto deadline = std::chrono::steady_clock::now() + timeout;
        bool       sawStop  = (renderer.GetState() == RendererState::STOPPED);
        while (!sawStop && std::chrono::steady_clock::now() < deadline) {
            std::array<RendererEvent, 16> batch;
            const size_t                  n = renderer.PollEvents(batch);
            for (size_t i = 0; i < n; ++i) {
                if (std::holds_alternative<RendererStopped>(batch[i])) {
                    sawStop = true;
                }
            }
            if (renderer.GetState() == RendererState::STOPPED) {
                sawStop = true;
            }
            if (!sawStop) {
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
        }
        return sawStop && renderer.GetState() == RendererState::STOPPED;
    }

    class Stage2GpuSubRegionAndRuntimeTest : public testing::TestWithParam<API> {};

} // namespace

TEST_P(Stage2GpuSubRegionAndRuntimeTest, BackendSubmitUploadsPreserveContentsSubRectBitExactReadback)
{
    const API api = GetParam();

    Instance::Descriptor instDesc;
    instDesc.appName          = "Stage2GpuSubRegionTest";
    instDesc.engineName       = "SkyEngine";
    instDesc.enableDebugLayer = true;
    instDesc.api              = api;

    auto sessionRes = Instance::Get()->Acquire(instDesc);
    if (std::holds_alternative<GpuError>(sessionRes)) {
        GTEST_SKIP() << "Backend " << ApiName(api) << " unavailable: code=" << static_cast<uint32_t>(std::get<GpuError>(sessionRes).code);
    }
    auto session = std::move(std::get<std::unique_ptr<Instance::DeviceSession>>(sessionRes));
    ASSERT_NE(session, nullptr);
    ASSERT_NE(session->GetDevice(), nullptr);

    auto backendRes = session->GetDevice()->CreateRenderBackend(RenderBackendInit{});
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<IRenderBackend>>(backendRes));
    auto backend = std::move(std::get<std::unique_ptr<IRenderBackend>>(backendRes));

    // 64x16 RGBA8 has a 256-byte row pitch, matching both Vulkan tight copies and DX12 256B alignment.
    constexpr uint32_t kWidth  = 64u;
    constexpr uint32_t kHeight = 16u;

    BackendImageDesc imgDesc;
    imgDesc.imageType   = ImageType::IMAGE_2D;
    imgDesc.format      = PixelFormat::RGBA8_UNORM;
    imgDesc.extent      = {kWidth, kHeight, 1u};
    imgDesc.mipLevels   = 1u;
    imgDesc.arrayLayers = 1u;
    imgDesc.samples     = SampleCount::X1;
    imgDesc.usage       = ImageUsageFlagBit::SAMPLED | ImageUsageFlagBit::TRANSFER_DST | ImageUsageFlagBit::TRANSFER_SRC;
    imgDesc.memory      = MemoryType::GPU_ONLY;
    imgDesc.debugName   = "Stage2PreserveContentsTestTex";

    auto imgRes = backend->CreateImage(imgDesc);
    ASSERT_TRUE(std::holds_alternative<ImageHandle>(imgRes));
    const ImageHandle image = std::get<ImageHandle>(imgRes);

    // 1. Initial full-image upload (preserveContents = false).
    {
        std::vector<uint8_t> data(static_cast<size_t>(kWidth) * kHeight * 4u);
        for (uint32_t y = 0; y < kHeight; ++y) {
            for (uint32_t x = 0; x < kWidth; ++x) {
                const auto   px  = BasePatternPixel(x, y);
                const size_t off = (static_cast<size_t>(y) * kWidth + x) * 4u;
                data[off + 0]    = px[0];
                data[off + 1]    = px[1];
                data[off + 2]    = px[2];
                data[off + 3]    = px[3];
            }
        }
        auto uploadRes = SubmitZeroCopyImageUpload(*backend, image, {0, 0, 0}, {kWidth, kHeight, 1u}, kWidth * 4u, false, data);
        ASSERT_TRUE(std::holds_alternative<SyncPoint>(uploadRes));
        backend->WaitIdle();
        EXPECT_EQ(backend->QueryUpload(std::get<SyncPoint>(uploadRes)), UploadStatus::COMPLETE);
    }

    // 2. Interior 4x4 sub-rectangle update A at (18, 5) with preserveContents = true.
    constexpr uint32_t kAx = 18u;
    constexpr uint32_t kAy = 5u;
    {
        std::vector<uint8_t> data(4u * 4u * 4u);
        for (uint32_t ly = 0; ly < 4u; ++ly) {
            for (uint32_t lx = 0; lx < 4u; ++lx) {
                const auto   px  = PatchAPixel(lx, ly);
                const size_t off = (static_cast<size_t>(ly) * 4u + lx) * 4u;
                data[off + 0]    = px[0];
                data[off + 1]    = px[1];
                data[off + 2]    = px[2];
                data[off + 3]    = px[3];
            }
        }
        auto uploadRes = SubmitZeroCopyImageUpload(*backend, image, {static_cast<int32_t>(kAx), static_cast<int32_t>(kAy), 0}, {4u, 4u, 1u}, 4u * 4u, true, data);
        ASSERT_TRUE(std::holds_alternative<SyncPoint>(uploadRes));
        backend->WaitIdle();
        EXPECT_EQ(backend->QueryUpload(std::get<SyncPoint>(uploadRes)), UploadStatus::COMPLETE);
    }

    // Readback #1: interior 4x4 updated AND all 1008 exterior pixels remained bit-exact intact.
    {
        auto rbRes = ReadbackRgba8Image(*backend, image, imgDesc, 1u, 101u);
        ASSERT_TRUE(std::holds_alternative<std::vector<uint8_t>>(rbRes)) << std::get<FrameError>(rbRes).message;
        const auto &bytes = std::get<std::vector<uint8_t>>(rbRes);
        ASSERT_EQ(bytes.size(), static_cast<size_t>(kWidth) * kHeight * 4u);
        for (uint32_t y = 0; y < kHeight; ++y) {
            for (uint32_t x = 0; x < kWidth; ++x) {
                const size_t off = (static_cast<size_t>(y) * kWidth + x) * 4u;
                const auto   exp = (x >= kAx && x < kAx + 4u && y >= kAy && y < kAy + 4u) ? PatchAPixel(x - kAx, y - kAy) : BasePatternPixel(x, y);
                ASSERT_EQ(bytes[off + 0], exp[0]) << "Mismatch R at (" << x << "," << y << ")";
                ASSERT_EQ(bytes[off + 1], exp[1]) << "Mismatch G at (" << x << "," << y << ")";
                ASSERT_EQ(bytes[off + 2], exp[2]) << "Mismatch B at (" << x << "," << y << ")";
                ASSERT_EQ(bytes[off + 3], exp[3]) << "Mismatch A at (" << x << "," << y << ")";
            }
        }
    }

    // 3. Second strided 4x4 sub-rectangle update B at (40, 10) with rowPitch = 32 and 0xEE padding.
    constexpr uint32_t kBx = 40u;
    constexpr uint32_t kBy = 10u;
    {
        std::vector<uint8_t> data(4u * 32u, 0xEEu);
        for (uint32_t ly = 0; ly < 4u; ++ly) {
            for (uint32_t lx = 0; lx < 4u; ++lx) {
                const auto   px  = PatchBPixel(lx, ly);
                const size_t off = static_cast<size_t>(ly) * 32u + static_cast<size_t>(lx) * 4u;
                data[off + 0]    = px[0];
                data[off + 1]    = px[1];
                data[off + 2]    = px[2];
                data[off + 3]    = px[3];
            }
        }
        auto uploadRes = SubmitZeroCopyImageUpload(*backend, image, {static_cast<int32_t>(kBx), static_cast<int32_t>(kBy), 0}, {4u, 4u, 1u}, 32u, true, data);
        ASSERT_TRUE(std::holds_alternative<SyncPoint>(uploadRes));
        backend->WaitIdle();
        EXPECT_EQ(backend->QueryUpload(std::get<SyncPoint>(uploadRes)), UploadStatus::COMPLETE);
    }

    // Readback #2: Patch A, Patch B, and all untouched pixels are all bit-exact with zero padding bleed.
    {
        auto rbRes = ReadbackRgba8Image(*backend, image, imgDesc, 2u, 102u);
        ASSERT_TRUE(std::holds_alternative<std::vector<uint8_t>>(rbRes)) << std::get<FrameError>(rbRes).message;
        const auto &bytes = std::get<std::vector<uint8_t>>(rbRes);
        ASSERT_EQ(bytes.size(), static_cast<size_t>(kWidth) * kHeight * 4u);
        for (uint32_t y = 0; y < kHeight; ++y) {
            for (uint32_t x = 0; x < kWidth; ++x) {
                const size_t off = (static_cast<size_t>(y) * kWidth + x) * 4u;
                std::array<uint8_t, 4> exp;
                if (x >= kAx && x < kAx + 4u && y >= kAy && y < kAy + 4u) {
                    exp = PatchAPixel(x - kAx, y - kAy);
                } else if (x >= kBx && x < kBx + 4u && y >= kBy && y < kBy + 4u) {
                    exp = PatchBPixel(x - kBx, y - kBy);
                } else {
                    exp = BasePatternPixel(x, y);
                }
                ASSERT_EQ(bytes[off + 0], exp[0]) << "Mismatch R at (" << x << "," << y << ")";
                ASSERT_EQ(bytes[off + 1], exp[1]) << "Mismatch G at (" << x << "," << y << ")";
                ASSERT_EQ(bytes[off + 2], exp[2]) << "Mismatch B at (" << x << "," << y << ")";
                ASSERT_EQ(bytes[off + 3], exp[3]) << "Mismatch A at (" << x << "," << y << ")";
            }
        }
    }

    EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(backend->DestroyImage(image)));
    backend->WaitIdle();
    backend.reset();
    session.reset();
}

TEST_P(Stage2GpuSubRegionAndRuntimeTest, LiveRendererResourceHostMeshTextureSubRegionCpuGeometryAndSafePostShutdown)
{
    const API api      = GetParam();
    auto      provider = CreateRendererProvider();
    ASSERT_NE(provider, nullptr);

    RendererInitInfo init;
    init.backend           = api;
    init.enableValidation  = true;
    init.inflightFrames    = 2u;
    init.maxPendingPackets = 4u;
    init.prepareWorkers    = 2u;
    init.encodeWorkers     = 2u;

    RenderMesh                        cube;
    RenderTexture                     tex;
    RenderMaterial                    mat;
    RenderMaterialInstance            inst;
    std::weak_ptr<RenderResourceHost> weakHost;

    {
        auto created = provider->Create(init);
        if (std::holds_alternative<RendererError>(created)) {
            GTEST_SKIP() << "Renderer backend " << ApiName(api) << " unavailable: " << std::get<RendererError>(created).message;
        }
        auto renderer = std::move(std::get<std::unique_ptr<IRenderer>>(created));
        ASSERT_NE(renderer, nullptr);
        ASSERT_EQ(renderer->GetState(), RendererState::RUNNING);

        auto host = renderer->GetResourceHost();
        ASSERT_NE(host, nullptr);
        EXPECT_FALSE(host->IsClosed());
        weakHost = host;

        auto cubeRes = MeshBuilder::FromStreams(GenerateCube(1.0f));
        ASSERT_TRUE(std::holds_alternative<MeshGeometryData>(cubeRes));
        cube = host->CreateMesh(std::get<MeshGeometryData>(std::move(cubeRes)), Uuid::Create(), 1u);
        tex  = host->CreateTexture(MakeCheckerboardRgba8(16u, 16u), Uuid::Create(), 1u);
        mat  = host->CreateMaterial(Uuid::Create(), 1u);
        inst = mat.CreateInstance(Uuid::Create(), 1u);
        ASSERT_TRUE(cube.IsValid());
        ASSERT_TRUE(tex.IsValid());
        ASSERT_TRUE(mat.IsValid());
        ASSERT_TRUE(inst.IsValid());

        ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(inst.SetFloat(Name("roughness"), 0.42f)));
        ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(inst.SetVector(Name("tint"), Vector4{0.9f, 0.7f, 0.3f, 1.f})));
        ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(inst.SetTexture(Name("albedo"), tex)));

        const SceneId    scene{0, 1};
        const ViewportId vp{0, 1};
        const ViewId     view{0, 1};
        ViewDesc         vd;
        vd.scene  = scene;
        vd.output = vp;

        // Frame 1: create scene/viewport/view and upload initial mesh + 16x16 texture.
        std::vector<RendererEvent> events;
        uint64_t                   nextSeq = 1u;
        auto                       p1      = std::make_unique<FramePacket>();
        p1->sequence                       = nextSeq++;
        p1->commands                       = {CreateScene{scene, {}},
                                              CreateViewport{vp, {ViewportKind::OFFSCREEN, {16, 16}, PixelFormat::RGBA8_UNORM, 0}},
                                              CreateView{view, vd}};
        ASSERT_TRUE(SubmitAndWaitForFrame(*renderer, std::move(p1), events));
        EXPECT_EQ(cube.GetCpuGeometry(), nullptr);

        // Frame 2: dirty 4x4 interior sub-rectangle update + SubscribeCpuGeometry.
        TextureSubRegionUpdate sub;
        sub.offset   = {6, 6, 0};
        sub.extent   = {4u, 4u, 1u};
        sub.rowPitch = 4u * 4u;
        sub.pixels   = std::make_shared<std::vector<uint8_t>>(4u * 4u * 4u, 0xCCu);
        ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(tex.UpdateSubRegion(sub)));
        ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(cube.SubscribeCpuGeometry()));

        auto p2      = std::make_unique<FramePacket>();
        p2->sequence = nextSeq++;
        ASSERT_TRUE(SubmitAndWaitForFrame(*renderer, std::move(p2), events));

        // Poll briefly if background publication completes on the next frame boundary.
        if (cube.GetCpuGeometry() == nullptr) {
            auto p2b      = std::make_unique<FramePacket>();
            p2b->sequence = nextSeq++;
            ASSERT_TRUE(SubmitAndWaitForFrame(*renderer, std::move(p2b), events));
        }

        const auto cpuGeo = cube.GetCpuGeometry();
        ASSERT_NE(cpuGeo, nullptr);
        EXPECT_EQ(cpuGeo->positions.size(), 24u);
        EXPECT_EQ(cpuGeo->indices.size(), 36u);
        EXPECT_FALSE(cpuGeo->subMeshes.empty());
        EXPECT_NEAR(cpuGeo->bounds.min.x, -0.5f, 1e-4f);
        EXPECT_NEAR(cpuGeo->bounds.min.y, -0.5f, 1e-4f);
        EXPECT_NEAR(cpuGeo->bounds.min.z, -0.5f, 1e-4f);
        EXPECT_NEAR(cpuGeo->bounds.max.x, 0.5f, 1e-4f);
        EXPECT_NEAR(cpuGeo->bounds.max.y, 0.5f, 1e-4f);
        EXPECT_NEAR(cpuGeo->bounds.max.z, 0.5f, 1e-4f);

        // UnsubscribeCpuGeometry frees CPU pickable geometry cleanly on next frame.
        ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(cube.UnsubscribeCpuGeometry()));
        auto pUnsub      = std::make_unique<FramePacket>();
        pUnsub->sequence = nextSeq++;
        ASSERT_TRUE(SubmitAndWaitForFrame(*renderer, std::move(pUnsub), events));
        EXPECT_EQ(cube.GetCpuGeometry(), nullptr);

        // Clean shutdown closes RenderResourceHost while proxies are still alive.
        ASSERT_TRUE(ShutdownAndWaitStopped(*renderer));
        EXPECT_TRUE(host->IsClosed());
        host.reset();
        renderer.reset();
    }

    // Host and renderer are completely destroyed; post-shutdown proxy operations and destruction are UAF-free.
    EXPECT_TRUE(weakHost.expired());
    EXPECT_EQ(cube.GetCpuGeometry(), nullptr);
    EXPECT_TRUE(std::holds_alternative<FrameError>(cube.SubscribeCpuGeometry()));
    EXPECT_TRUE(std::holds_alternative<FrameError>(tex.UpdateSubRegion({})));
    EXPECT_TRUE(std::holds_alternative<FrameError>(inst.SetFloat(Name("roughness"), 0.1f)));

    inst = RenderMaterialInstance{};
    mat  = RenderMaterial{};
    tex  = RenderTexture{};
    cube = RenderMesh{};
}

TEST_P(Stage2GpuSubRegionAndRuntimeTest, LiveRendererProceduralMeshUpdateMultiSubRectAndRuntimeSwitches)
{
    const API api      = GetParam();
    auto      provider = CreateRendererProvider();
    ASSERT_NE(provider, nullptr);

    RendererInitInfo init;
    init.backend           = api;
    init.enableValidation  = true;
    init.inflightFrames    = 2u;
    init.maxPendingPackets = 4u;
    init.prepareWorkers    = 2u;
    init.encodeWorkers     = 2u;

    auto created = provider->Create(init);
    if (std::holds_alternative<RendererError>(created)) {
        GTEST_SKIP() << "Renderer backend " << ApiName(api) << " unavailable: " << std::get<RendererError>(created).message;
    }
    auto renderer = std::move(std::get<std::unique_ptr<IRenderer>>(created));
    ASSERT_NE(renderer, nullptr);

    // Runtime switches work live on IRenderer without error.
    (void)renderer->SetGpuProfilingEnabled(true);
    (void)renderer->SetGpuProfilingEnabled(false);
    EXPECT_FALSE(renderer->SetTransientAliasingMode(TransientAliasingMode::END));

    auto host = renderer->GetResourceHost();
    ASSERT_NE(host, nullptr);

    auto cubeRes = MeshBuilder::FromStreams(GenerateCube(1.0f));
    ASSERT_TRUE(std::holds_alternative<MeshGeometryData>(cubeRes));
    RenderMesh    mesh = host->CreateMesh(std::get<MeshGeometryData>(std::move(cubeRes)), Uuid::Create(), 1u);
    RenderTexture tex  = host->CreateTexture(MakeCheckerboardRgba8(16u, 16u), Uuid::Create(), 1u);
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(mesh.SubscribeCpuGeometry()));

    const SceneId    scene{0, 1};
    const ViewportId vp{0, 1};
    const ViewId     view{0, 1};
    ViewDesc         vd;
    vd.scene  = scene;
    vd.output = vp;

    std::vector<RendererEvent> events;
    auto                       p1 = std::make_unique<FramePacket>();
    p1->sequence                  = 1u;
    p1->commands                  = {CreateScene{scene, {}},
                                     CreateViewport{vp, {ViewportKind::OFFSCREEN, {16, 16}, PixelFormat::RGBA8_UNORM, 0}},
                                     CreateView{view, vd}};
    ASSERT_TRUE(SubmitAndWaitForFrame(*renderer, std::move(p1), events));

    // Sequential dirty subrect updates across 4 interior quadrants + procedural mesh replacement to sphere.
    const std::array<Offset3D, 4> offsets = {{{2, 2, 0}, {10, 2, 0}, {2, 10, 0}, {10, 10, 0}}};
    for (uint32_t i = 0; i < 4u; ++i) {
        TextureSubRegionUpdate sub;
        sub.offset   = offsets[i];
        sub.extent   = {4u, 4u, 1u};
        sub.rowPitch = 4u * 4u;
        sub.pixels   = std::make_shared<std::vector<uint8_t>>(4u * 4u * 4u, static_cast<uint8_t>(40u + i * 50u));
        ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(tex.UpdateSubRegion(sub)));

        if (i == 2u) {
            auto sphereRes = MeshBuilder::FromStreams(GenerateSphere(1.5f, 8u, 16u));
            ASSERT_TRUE(std::holds_alternative<MeshGeometryData>(sphereRes));
            ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(mesh.Update(std::get<MeshGeometryData>(std::move(sphereRes)))));
        }

        auto pkt      = std::make_unique<FramePacket>();
        pkt->sequence = static_cast<uint64_t>(i + 2u);
        ASSERT_TRUE(SubmitAndWaitForFrame(*renderer, std::move(pkt), events));
    }

    const auto updatedGeo = mesh.GetCpuGeometry();
    ASSERT_NE(updatedGeo, nullptr);
    EXPECT_GT(updatedGeo->positions.size(), 24u);
    EXPECT_NEAR(updatedGeo->bounds.min.y, -1.5f, 1e-3f);
    EXPECT_NEAR(updatedGeo->bounds.max.y, 1.5f, 1e-3f);

    ASSERT_TRUE(ShutdownAndWaitStopped(*renderer));
}

INSTANTIATE_TEST_SUITE_P(VulkanAndDx12,
                         Stage2GpuSubRegionAndRuntimeTest,
                         testing::Values(API::VULKAN, API::DX12),
                         [](const testing::TestParamInfo<API> &info) { return ApiName(info.param); });
