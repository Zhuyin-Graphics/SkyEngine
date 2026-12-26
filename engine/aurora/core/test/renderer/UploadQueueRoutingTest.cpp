#include <aurora/backend/BackendTypes.h>
#include <aurora/backend/IFrameContext.h>
#include <aurora/backend/IRenderBackend.h>
#include <aurora/rdg/FrameExecutionTypes.h>
#include <aurora/rdg/FrozenFrameGraph.h>
#include <aurora/rhi/Core.h>
#include <aurora/rhi/Device.h>
#include <aurora/rhi/Instance.h>
#include <aurora/rhi/VulkanConfig.h>
#include <common/MockRenderBackend.h>
#include <core/platform/Platform.h>

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <memory>
#include <span>
#include <string>
#include <thread>
#include <utility>
#include <variant>
#include <vector>

using namespace sky::aurora;
using namespace std::chrono_literals;

namespace {

    Image::Descriptor ToImageDescriptor(const BackendImageDesc &desc) noexcept
    {
        Image::Descriptor out{};
        out.imageType   = desc.imageType;
        out.format      = desc.format;
        out.extent      = desc.extent;
        out.mipLevels   = desc.mipLevels;
        out.arrayLayers = desc.arrayLayers;
        out.samples     = desc.samples;
        out.usage       = desc.usage;
        out.viewUsage   = desc.viewUsage;
        out.memory      = desc.memory;
        return out;
    }

    BufferHandle MakeTransferBuffer(IRenderBackend &backend, uint64_t size)
    {
        BackendBufferDesc desc{};
        desc.size  = size;
        desc.usage = BufferUsageFlagBit::TRANSFER_SRC | BufferUsageFlagBit::TRANSFER_DST | BufferUsageFlagBit::STORAGE;
        const auto res = backend.CreateBuffer(desc);
        EXPECT_TRUE(std::holds_alternative<BufferHandle>(res));
        return std::holds_alternative<BufferHandle>(res) ? std::get<BufferHandle>(res) : BufferHandle{};
    }

    ImageHandle MakeTransferImage(IRenderBackend &backend, uint32_t width, uint32_t height, PixelFormat format = PixelFormat::RGBA8_UNORM, uint32_t mipLevels = 1u)
    {
        BackendImageDesc desc{};
        desc.imageType   = ImageType::IMAGE_2D;
        desc.format      = format;
        desc.extent      = Extent3D{width, height, 1u};
        desc.mipLevels   = mipLevels;
        desc.arrayLayers = 1u;
        desc.samples     = SampleCount::X1;
        desc.usage       = ImageUsageFlagBit::TRANSFER_DST | ImageUsageFlagBit::TRANSFER_SRC | ImageUsageFlagBit::SAMPLED;
        const auto res   = backend.CreateImage(desc);
        EXPECT_TRUE(std::holds_alternative<ImageHandle>(res));
        return std::holds_alternative<ImageHandle>(res) ? std::get<ImageHandle>(res) : ImageHandle{};
    }

    std::unique_ptr<IFrameContext> CreateTestContext(IRenderBackend &backend, uint32_t inflightFrames = 2u)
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

    bool WaitUploadComplete(const IRenderBackend &backend, SyncPoint pt, std::chrono::milliseconds timeout = 5000ms)
    {
        const auto deadline = std::chrono::steady_clock::now() + timeout;
        while (std::chrono::steady_clock::now() < deadline) {
            const UploadStatus status = backend.QueryUpload(pt);
            if (status == UploadStatus::COMPLETE) {
                return true;
            }
            if (status == UploadStatus::FAILED) {
                return false;
            }
            std::this_thread::yield();
        }
        return backend.QueryUpload(pt) == UploadStatus::COMPLETE;
    }

    std::shared_ptr<const FrozenFrameGraph> BuildBufferCopyGraph(uint64_t graphId, BufferHandle src, BufferHandle dst, uint64_t size)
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

    std::shared_ptr<const FrozenFrameGraph>
    BuildImageToBufferGraph(uint64_t graphId, ImageHandle img, const BackendImageDesc &imgDesc, BufferHandle dstBuf, uint64_t dstSize)
    {
        FrameGraphData data{};

        FrameGraphImage imgDecl{};
        imgDecl.image       = img;
        imgDecl.descriptor  = ToImageDescriptor(imgDesc);
        imgDecl.initial     = ImageLayout::SHADER_READ_ONLY;
        imgDecl.final       = ImageLayout::SHADER_READ_ONLY;
        imgDecl.initialized = true;
        data.images.push_back(imgDecl);

        FrameGraphBuffer dstDecl{};
        dstDecl.buffer      = dstBuf;
        dstDecl.usage       = BufferUsageFlagBit::TRANSFER_SRC | BufferUsageFlagBit::TRANSFER_DST | BufferUsageFlagBit::STORAGE;
        dstDecl.size        = dstSize;
        dstDecl.initial     = CopyBufferState::COMMON;
        dstDecl.final       = CopyBufferState::COMMON;
        dstDecl.initialized = false;
        data.buffers.push_back(dstDecl);

        BufferImageCopyPass pass{};
        pass.buffer                       = GraphBufferHandle{graphId, 0u};
        pass.image                        = GraphImageHandle{graphId, 0u};
        pass.direction                    = ImageCopyDirection::IMAGE_TO_BUFFER;
        pass.region.bufferOffset          = 0u;
        pass.region.bufferRowLength       = 0u;
        pass.region.bufferImageHeight     = 0u;
        pass.region.subRange.level        = 0u;
        pass.region.subRange.baseLayer    = 0u;
        pass.region.subRange.layers       = 1u;
        pass.region.subRange.aspectMask   = AspectFlagBit::COLOR_BIT;
        pass.region.imageOffset           = Offset3D{0, 0, 0};
        pass.region.imageExtent           = imgDesc.extent;
        pass.sideEffect                   = true;
        data.passes.emplace_back(pass);
        data.exports.push_back(GraphBufferExport{pass.buffer, 0u, dstSize});
        return std::make_shared<const FrozenFrameGraph>(graphId, std::move(data));
    }

    FrameCompletion RunFrameSync(IFrameContext &ctx, const std::shared_ptr<const FrozenFrameGraph> &graph, std::span<const ReadbackRequest> readbacks = {})
    {
        const auto slotRes = ctx.BeginSlot();
        EXPECT_TRUE(std::holds_alternative<BackendFrameSlot>(slotRes));
        if (!std::holds_alternative<BackendFrameSlot>(slotRes)) {
            return {};
        }
        const auto slot = std::get<BackendFrameSlot>(slotRes);

        auto compRes = ctx.Compile(slot, graph);
        EXPECT_TRUE(std::holds_alternative<std::unique_ptr<BackendCompiledFrame>>(compRes))
            << (std::holds_alternative<FrameError>(compRes) ? std::get<FrameError>(compRes).message : "no-work");
        if (!std::holds_alternative<std::unique_ptr<BackendCompiledFrame>>(compRes)) {
            (void)ctx.Discard(slot);
            return {};
        }
        auto       compiled = std::move(std::get<std::unique_ptr<BackendCompiledFrame>>(compRes));
        const auto dispRes  = ctx.Dispatch(compiled, nullptr);
        EXPECT_TRUE(std::holds_alternative<EncodingTicket>(dispRes));
        if (!std::holds_alternative<EncodingTicket>(dispRes)) {
            (void)ctx.Discard(slot);
            return {};
        }
        const auto ticket   = std::get<EncodingTicket>(dispRes);
        const auto deadline = std::chrono::steady_clock::now() + 5s;
        auto       collRes  = ctx.TryCollect(ticket);
        while (std::holds_alternative<FramePending>(collRes) && std::chrono::steady_clock::now() < deadline) {
            std::this_thread::yield();
            collRes = ctx.TryCollect(ticket);
        }
        EXPECT_TRUE(std::holds_alternative<std::unique_ptr<RecordedFrame>>(collRes));
        if (!std::holds_alternative<std::unique_ptr<RecordedFrame>>(collRes)) {
            (void)ctx.Discard(slot);
            return {};
        }
        auto       recorded = std::move(std::get<std::unique_ptr<RecordedFrame>>(collRes));
        const auto subRes   = ctx.Submit(recorded, {}, readbacks);
        EXPECT_TRUE(std::holds_alternative<SubmissionAccepted>(subRes))
            << (std::holds_alternative<SubmissionRejected>(subRes) ? std::get<SubmissionRejected>(subRes).error.message : "rejected");
        if (!std::holds_alternative<SubmissionAccepted>(subRes)) {
            (void)ctx.Discard(slot);
            return {};
        }

        std::array<FrameCompletion, 1> completed{};
        const auto                     waitDeadline = std::chrono::steady_clock::now() + 5s;
        while (std::chrono::steady_clock::now() < waitDeadline) {
            if (ctx.PollCompleted(completed) == 1u) {
                return std::move(completed[0]);
            }
            std::this_thread::yield();
        }
        ADD_FAILURE() << "Timed out polling completed frame";
        return {};
    }

} // namespace

TEST(UploadQueueRoutingBlindTest, UploadQueuePolicyAndCommandKindEnumValidation)
{
    EXPECT_TRUE(IsValidUploadQueuePolicy(UploadQueuePolicy::AUTO));
    EXPECT_TRUE(IsValidUploadQueuePolicy(UploadQueuePolicy::PREFER_COPY));
    EXPECT_TRUE(IsValidUploadQueuePolicy(UploadQueuePolicy::FORCE_GRAPHICS));
    EXPECT_FALSE(IsValidUploadQueuePolicy(UploadQueuePolicy::END));
    EXPECT_FALSE(IsValidUploadQueuePolicy(static_cast<UploadQueuePolicy>(3u)));
    EXPECT_FALSE(IsValidUploadQueuePolicy(static_cast<UploadQueuePolicy>(255u)));

    EXPECT_TRUE(IsValidUploadCommandKind(UploadCommandKind::BUFFER));
    EXPECT_TRUE(IsValidUploadCommandKind(UploadCommandKind::IMAGE));
    EXPECT_FALSE(IsValidUploadCommandKind(UploadCommandKind::END));
    EXPECT_FALSE(IsValidUploadCommandKind(static_cast<UploadCommandKind>(2u)));
    EXPECT_FALSE(IsValidUploadCommandKind(static_cast<UploadCommandKind>(255u)));

    const RenderBackendInit defaults{};
    EXPECT_EQ(defaults.uploadQueuePolicy, UploadQueuePolicy::AUTO);
    EXPECT_EQ(defaults.maxFrameContexts, 4u);
    EXPECT_GT(defaults.deviceUploadRingBytes, 0u);
}

TEST(UploadQueueRoutingBlindTest, StagingAcquireAlignmentAndZeroSizeRejection)
{
    MockRenderBackend backend;

    // Zero size must be rejected.
    {
        const auto res = backend.AcquireUploadStaging(0u, 256u);
        ASSERT_TRUE(std::holds_alternative<FrameError>(res));
        EXPECT_EQ(std::get<FrameError>(res).code, FrameErrorCode::INVALID_ARGUMENT);
    }

    // Zero and non-power-of-two alignments must be rejected.
    const std::array<uint64_t, 5> badAligns{0u, 3u, 12u, 300u, 1000u};
    for (const uint64_t align : badAligns) {
        const auto res = backend.AcquireUploadStaging(128u, align);
        ASSERT_TRUE(std::holds_alternative<FrameError>(res)) << "Expected rejection for alignment=" << align;
        EXPECT_EQ(std::get<FrameError>(res).code, FrameErrorCode::INVALID_ARGUMENT);
    }

    // Valid power-of-two alignments must satisfy pointer alignment and size guarantees.
    const std::array<uint64_t, 7> goodAligns{1u, 4u, 16u, 64u, 256u, 512u, 4096u};
    std::vector<uint64_t>         tokens;
    for (const uint64_t align : goodAligns) {
        const auto res = backend.AcquireUploadStaging(300u, align);
        ASSERT_TRUE(std::holds_alternative<UploadStaging>(res)) << "Failed for alignment=" << align;
        const auto stg = std::get<UploadStaging>(res);
        EXPECT_TRUE(stg.IsValid());
        EXPECT_NE(stg.token, 0u);
        EXPECT_NE(stg.cpuPtr, nullptr);
        EXPECT_GE(stg.size, 300u);
        EXPECT_EQ(reinterpret_cast<uintptr_t>(stg.cpuPtr) % align, 0u) << "Misaligned pointer for align=" << align;
        tokens.push_back(stg.token);
    }

    for (const uint64_t token : tokens) {
        EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(backend.ReleaseUploadStaging(token)));
    }
}

TEST(UploadQueueRoutingBlindTest, StagingTokenLifecycleStaleAndDoubleConsumeRejection)
{
    MockRenderBackend  backend;
    const BufferHandle dst = MakeTransferBuffer(backend, 512u);
    ASSERT_TRUE(dst.IsValid());

    // Invalid token 0 and fabricated token rejected on release.
    EXPECT_TRUE(std::holds_alternative<FrameError>(backend.ReleaseUploadStaging(0u)));
    EXPECT_TRUE(std::holds_alternative<FrameError>(backend.ReleaseUploadStaging(0xCAFEBABE1234ull)));

    // Acquire -> Release -> Double Release rejected; Submit with released token rejected.
    const auto stg1Res = backend.AcquireUploadStaging(256u, 64u);
    ASSERT_TRUE(std::holds_alternative<UploadStaging>(stg1Res));
    const auto stg1 = std::get<UploadStaging>(stg1Res);
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(backend.ReleaseUploadStaging(stg1.token)));
    EXPECT_TRUE(std::holds_alternative<FrameError>(backend.ReleaseUploadStaging(stg1.token)));

    UploadCommand releasedCmd{};
    releasedCmd.kind         = UploadCommandKind::BUFFER;
    releasedCmd.stagingToken = stg1.token;
    releasedCmd.byteSize     = 64u;
    releasedCmd.dstBuffer    = dst;
    const std::array<UploadCommand, 1> releasedSpan{releasedCmd};
    EXPECT_TRUE(std::holds_alternative<FrameError>(backend.SubmitUploads(releasedSpan, QueueClass::TRANSFER)));

    // Acquire -> SubmitUploads consumes token -> Release or second SubmitUploads must fail without advancing timeline.
    const auto stg2Res = backend.AcquireUploadStaging(256u, 64u);
    ASSERT_TRUE(std::holds_alternative<UploadStaging>(stg2Res));
    const auto stg2 = std::get<UploadStaging>(stg2Res);
    std::memset(stg2.cpuPtr, 0x5Au, 256u);

    UploadCommand cmd2{};
    cmd2.kind         = UploadCommandKind::BUFFER;
    cmd2.stagingToken = stg2.token;
    cmd2.byteSize     = 256u;
    cmd2.dstBuffer    = dst;
    const std::array<UploadCommand, 1> cmds2{cmd2};
    const auto                         pt1Res = backend.SubmitUploads(cmds2, QueueClass::TRANSFER);
    ASSERT_TRUE(std::holds_alternative<SyncPoint>(pt1Res));
    const auto pt1 = std::get<SyncPoint>(pt1Res);
    ASSERT_TRUE(WaitUploadComplete(backend, pt1));

    EXPECT_TRUE(std::holds_alternative<FrameError>(backend.ReleaseUploadStaging(stg2.token)));
    EXPECT_TRUE(std::holds_alternative<FrameError>(backend.SubmitUploads(cmds2, QueueClass::TRANSFER)));

    // Next valid upload confirms double-consume rejection did not consume a timeline value.
    const auto stg3Res = backend.AcquireUploadStaging(64u, 64u);
    ASSERT_TRUE(std::holds_alternative<UploadStaging>(stg3Res));
    const auto stg3 = std::get<UploadStaging>(stg3Res);
    std::memset(stg3.cpuPtr, 0xA5u, 64u);
    UploadCommand cmd3{};
    cmd3.kind         = UploadCommandKind::BUFFER;
    cmd3.stagingToken = stg3.token;
    cmd3.byteSize     = 64u;
    cmd3.dstBuffer    = dst;
    const std::array<UploadCommand, 1> cmds3{cmd3};
    const auto                         pt2Res = backend.SubmitUploads(cmds3, QueueClass::TRANSFER);
    ASSERT_TRUE(std::holds_alternative<SyncPoint>(pt2Res));
    EXPECT_EQ(std::get<SyncPoint>(pt2Res).value, pt1.value + 1u);

    (void)backend.DestroyBuffer(dst);
}

TEST(UploadQueueRoutingBlindTest, MultiCommandSubSlicesFromSingleStagingTokenAndBoundsChecks)
{
    MockRenderBackend  backend;
    const BufferHandle bufA = MakeTransferBuffer(backend, 1024u);
    const BufferHandle bufB = MakeTransferBuffer(backend, 1024u);
    ASSERT_TRUE(bufA.IsValid() && bufB.IsValid());

    const auto stgRes = backend.AcquireUploadStaging(4096u, 256u);
    ASSERT_TRUE(std::holds_alternative<UploadStaging>(stgRes));
    const auto stg = std::get<UploadStaging>(stgRes);
    std::memset(stg.cpuPtr, 0x11u, 512u);
    std::memset(stg.cpuPtr + 1024u, 0x22u, 768u);
    std::memset(stg.cpuPtr + 2048u, 0x33u, 256u);

    std::array<UploadCommand, 3> cmds{};
    cmds[0] = UploadCommand{UploadCommandKind::BUFFER, stg.token, 0u, 512u, bufA, 0u};
    cmds[1] = UploadCommand{UploadCommandKind::BUFFER, stg.token, 1024u, 768u, bufB, 128u};
    cmds[2] = UploadCommand{UploadCommandKind::BUFFER, stg.token, 2048u, 256u, bufA, 512u};

    const auto subRes = backend.SubmitUploads(cmds, QueueClass::TRANSFER);
    ASSERT_TRUE(std::holds_alternative<SyncPoint>(subRes));
    ASSERT_TRUE(WaitUploadComplete(backend, std::get<SyncPoint>(subRes)));

    const auto readA = backend.ReadMockBuffer(bufA);
    const auto readB = backend.ReadMockBuffer(bufB);
    ASSERT_TRUE(std::holds_alternative<std::vector<uint8_t>>(readA));
    ASSERT_TRUE(std::holds_alternative<std::vector<uint8_t>>(readB));
    const auto &bytesA = std::get<std::vector<uint8_t>>(readA);
    const auto &bytesB = std::get<std::vector<uint8_t>>(readB);
    ASSERT_EQ(bytesA.size(), 1024u);
    ASSERT_EQ(bytesB.size(), 1024u);
    for (size_t i = 0; i < 512u; ++i) {
        EXPECT_EQ(bytesA[i], 0x11u);
    }
    for (size_t i = 512u; i < 768u; ++i) {
        EXPECT_EQ(bytesA[i], 0x33u);
    }
    for (size_t i = 128u; i < 896u; ++i) {
        EXPECT_EQ(bytesB[i], 0x22u);
    }

    // Overflow and out-of-bounds checks must fail closed.
    const auto stgBadRes = backend.AcquireUploadStaging(256u, 64u);
    ASSERT_TRUE(std::holds_alternative<UploadStaging>(stgBadRes));
    const auto stgBad = std::get<UploadStaging>(stgBadRes);

    {
        UploadCommand overflowStaging{};
        overflowStaging.kind          = UploadCommandKind::BUFFER;
        overflowStaging.stagingToken  = stgBad.token;
        overflowStaging.stagingOffset = std::numeric_limits<uint64_t>::max() - 8u;
        overflowStaging.byteSize      = 32u;
        overflowStaging.dstBuffer     = bufA;
        const std::array<UploadCommand, 1> span{overflowStaging};
        EXPECT_TRUE(std::holds_alternative<FrameError>(backend.SubmitUploads(span, QueueClass::TRANSFER)));
    }
    {
        UploadCommand overflowDst{};
        overflowDst.kind         = UploadCommandKind::BUFFER;
        overflowDst.stagingToken = stgBad.token;
        overflowDst.byteSize     = 64u;
        overflowDst.dstBuffer    = bufA;
        overflowDst.dstOffset    = std::numeric_limits<uint64_t>::max() - 16u;
        const std::array<UploadCommand, 1> span{overflowDst};
        EXPECT_TRUE(std::holds_alternative<FrameError>(backend.SubmitUploads(span, QueueClass::TRANSFER)));
    }
    {
        UploadCommand dstOob{};
        dstOob.kind         = UploadCommandKind::BUFFER;
        dstOob.stagingToken = stgBad.token;
        dstOob.byteSize     = 128u;
        dstOob.dstBuffer    = bufA;
        dstOob.dstOffset    = 960u;
        const std::array<UploadCommand, 1> span{dstOob};
        EXPECT_TRUE(std::holds_alternative<FrameError>(backend.SubmitUploads(span, QueueClass::TRANSFER)));
    }
    (void)backend.ReleaseUploadStaging(stgBad.token);
    (void)backend.DestroyBuffer(bufA);
    (void)backend.DestroyBuffer(bufB);
}

TEST(UploadQueueRoutingBlindTest, ImageUploadValidationSubRectPreserveContentsAndCompressedBlocks)
{
    MockRenderBackend backend;
    const ImageHandle img = MakeTransferImage(backend, 16u, 16u, PixelFormat::RGBA8_UNORM, 2u);
    ASSERT_TRUE(img.IsValid());

    // 1. Full image upload (base fill = 0x40).
    {
        const uint64_t byteSize = 16u * 16u * 4u;
        const auto     stgRes   = backend.AcquireUploadStaging(byteSize, 256u);
        ASSERT_TRUE(std::holds_alternative<UploadStaging>(stgRes));
        const auto stg = std::get<UploadStaging>(stgRes);
        std::memset(stg.cpuPtr, 0x40u, static_cast<size_t>(byteSize));

        UploadCommand cmd{};
        cmd.kind             = UploadCommandKind::IMAGE;
        cmd.stagingToken     = stg.token;
        cmd.byteSize         = byteSize;
        cmd.dstImage         = img;
        cmd.mipLevel         = 0u;
        cmd.arrayLayer       = 0u;
        cmd.imageOffset      = Offset3D{0, 0, 0};
        cmd.imageExtent      = Extent3D{16u, 16u, 1u};
        cmd.rowPitch         = 0u;
        cmd.preserveContents = false;
        const std::array<UploadCommand, 1> cmds{cmd};
        const auto                         subRes = backend.SubmitUploads(cmds, QueueClass::TRANSFER);
        ASSERT_TRUE(std::holds_alternative<SyncPoint>(subRes));
        ASSERT_TRUE(WaitUploadComplete(backend, std::get<SyncPoint>(subRes)));
    }

    // 2. Partial sub-rect update with preserveContents = true and explicit padded rowPitch = 64.
    {
        const uint32_t rowPitch = 64u;
        const uint64_t byteSize = static_cast<uint64_t>(rowPitch) * 4u;
        const auto     stgRes   = backend.AcquireUploadStaging(byteSize, 256u);
        ASSERT_TRUE(std::holds_alternative<UploadStaging>(stgRes));
        const auto stg = std::get<UploadStaging>(stgRes);
        std::memset(stg.cpuPtr, 0x00u, static_cast<size_t>(byteSize));
        for (uint32_t y = 0; y < 4u; ++y) {
            std::memset(stg.cpuPtr + y * rowPitch, 0xE1u, 4u * 4u);
        }

        UploadCommand cmd{};
        cmd.kind             = UploadCommandKind::IMAGE;
        cmd.stagingToken     = stg.token;
        cmd.byteSize         = byteSize;
        cmd.dstImage         = img;
        cmd.mipLevel         = 0u;
        cmd.arrayLayer       = 0u;
        cmd.imageOffset      = Offset3D{4, 4, 0};
        cmd.imageExtent      = Extent3D{4u, 4u, 1u};
        cmd.rowPitch         = rowPitch;
        cmd.preserveContents = true;
        const std::array<UploadCommand, 1> cmds{cmd};
        const auto                         subRes = backend.SubmitUploads(cmds, QueueClass::TRANSFER);
        ASSERT_TRUE(std::holds_alternative<SyncPoint>(subRes));
        ASSERT_TRUE(WaitUploadComplete(backend, std::get<SyncPoint>(subRes)));

        const auto readImg = backend.ReadMockImage(img);
        ASSERT_TRUE(std::holds_alternative<std::vector<uint8_t>>(readImg));
        const auto &pixels = std::get<std::vector<uint8_t>>(readImg);
        ASSERT_GE(pixels.size(), 16u * 16u * 4u);
        // Corner outside sub-rect must still hold 0x40; interior of sub-rect must hold 0xE1.
        EXPECT_EQ(pixels[0], 0x40u);
        EXPECT_EQ(pixels[(4u * 16u + 4u) * 4u], 0xE1u);
        EXPECT_EQ(pixels[(7u * 16u + 7u) * 4u], 0xE1u);
        EXPECT_EQ(pixels[(8u * 16u + 8u) * 4u], 0x40u);
    }

    // 3. Invalid image upload parameters rejected cleanly.
    const auto badStgRes = backend.AcquireUploadStaging(1024u, 256u);
    ASSERT_TRUE(std::holds_alternative<UploadStaging>(badStgRes));
    const auto badStg = std::get<UploadStaging>(badStgRes);

    auto expectBadImageCmd = [&](UploadCommand cmd) {
        cmd.kind         = UploadCommandKind::IMAGE;
        cmd.stagingToken = badStg.token;
        const std::array<UploadCommand, 1> span{cmd};
        EXPECT_TRUE(std::holds_alternative<FrameError>(backend.SubmitUploads(span, QueueClass::TRANSFER)));
    };

    // Out-of-range mipLevel.
    {
        UploadCommand c{};
        c.dstImage    = img;
        c.mipLevel    = 2u;
        c.imageExtent = Extent3D{4u, 4u, 1u};
        c.byteSize    = 64u;
        expectBadImageCmd(c);
    }
    // Out-of-range arrayLayer.
    {
        UploadCommand c{};
        c.dstImage    = img;
        c.arrayLayer  = 1u;
        c.imageExtent = Extent3D{4u, 4u, 1u};
        c.byteSize    = 64u;
        expectBadImageCmd(c);
    }
    // Zero extent.
    {
        UploadCommand c{};
        c.dstImage    = img;
        c.imageExtent = Extent3D{0u, 4u, 1u};
        c.byteSize    = 64u;
        expectBadImageCmd(c);
    }
    // Out-of-bounds offset + extent.
    {
        UploadCommand c{};
        c.dstImage    = img;
        c.imageOffset = Offset3D{14, 0, 0};
        c.imageExtent = Extent3D{4u, 4u, 1u};
        c.byteSize    = 64u;
        expectBadImageCmd(c);
    }
    // Too-small rowPitch.
    {
        UploadCommand c{};
        c.dstImage    = img;
        c.imageExtent = Extent3D{8u, 4u, 1u};
        c.rowPitch    = 16u;
        c.byteSize    = 128u;
        expectBadImageCmd(c);
    }
    // Compressed BC7 4x4 block alignment checks.
    const ImageHandle bc7Img = MakeTransferImage(backend, 16u, 16u, PixelFormat::BC7_UNORM_BLOCK, 1u);
    ASSERT_TRUE(bc7Img.IsValid());
    {
        UploadCommand unaligned{};
        unaligned.dstImage    = bc7Img;
        unaligned.imageOffset = Offset3D{2, 0, 0};
        unaligned.imageExtent = Extent3D{4u, 4u, 1u};
        unaligned.byteSize    = 16u;
        expectBadImageCmd(unaligned);
    }
    {
        UploadCommand aligned{};
        aligned.kind         = UploadCommandKind::IMAGE;
        aligned.stagingToken = badStg.token;
        aligned.dstImage     = bc7Img;
        aligned.imageOffset  = Offset3D{4, 4, 0};
        aligned.imageExtent  = Extent3D{8u, 8u, 1u};
        aligned.byteSize     = 4u * 16u;
        const std::array<UploadCommand, 1> span{aligned};
        const auto                         okRes = backend.SubmitUploads(span, QueueClass::TRANSFER);
        ASSERT_TRUE(std::holds_alternative<SyncPoint>(okRes));
        ASSERT_TRUE(WaitUploadComplete(backend, std::get<SyncPoint>(okRes)));
    }

    (void)backend.DestroyImage(img);
    (void)backend.DestroyImage(bc7Img);
}

TEST(UploadQueueRoutingBlindTest, OversizedStagingOverflowCopiesIntactAndReclaims)
{
    MockRenderBackendConfig cfg{};
    cfg.maxUploadBytes = 32ull * 1024 * 1024;
    MockRenderBackend backend(cfg);

    // 18 MiB exceeds the default 16 MiB RenderBackendInit::deviceUploadRingBytes, forcing dedicated overflow staging.
    constexpr uint64_t kLargeBytes = 18ull * 1024 * 1024;
    const BufferHandle dst         = MakeTransferBuffer(backend, kLargeBytes);
    ASSERT_TRUE(dst.IsValid());

    const auto stgRes = backend.AcquireUploadStaging(kLargeBytes, 256u);
    ASSERT_TRUE(std::holds_alternative<UploadStaging>(stgRes));
    const auto stg = std::get<UploadStaging>(stgRes);
    ASSERT_TRUE(stg.IsValid());
    EXPECT_GE(stg.size, kLargeBytes);

    stg.cpuPtr[0]                    = 0xAAu;
    stg.cpuPtr[kLargeBytes / 2u]     = 0x55u;
    stg.cpuPtr[kLargeBytes - 1u]     = 0xCCu;
    stg.cpuPtr[kLargeBytes - 4096u]  = 0x77u;

    UploadCommand cmd{};
    cmd.kind         = UploadCommandKind::BUFFER;
    cmd.stagingToken = stg.token;
    cmd.byteSize     = kLargeBytes;
    cmd.dstBuffer    = dst;
    const std::array<UploadCommand, 1> cmds{cmd};
    const auto                         subRes = backend.SubmitUploads(cmds, QueueClass::TRANSFER);
    ASSERT_TRUE(std::holds_alternative<SyncPoint>(subRes));
    ASSERT_TRUE(WaitUploadComplete(backend, std::get<SyncPoint>(subRes)));

    const auto readRes = backend.ReadMockBuffer(dst);
    ASSERT_TRUE(std::holds_alternative<std::vector<uint8_t>>(readRes));
    const auto &bytes = std::get<std::vector<uint8_t>>(readRes);
    ASSERT_EQ(bytes.size(), kLargeBytes);
    EXPECT_EQ(bytes[0], 0xAAu);
    EXPECT_EQ(bytes[kLargeBytes / 2u], 0x55u);
    EXPECT_EQ(bytes[kLargeBytes - 4096u], 0x77u);
    EXPECT_EQ(bytes[kLargeBytes - 1u], 0xCCu);

    (void)backend.DestroyBuffer(dst);
    backend.WaitIdle();
    (void)backend.ReclaimRetired();
    EXPECT_EQ(backend.GetLiveResourceCounts().buffers, 0u);
}

TEST(UploadQueueRoutingBlindTest, SubmitUploadsMixedBufferAndImageInSingleBatch)
{
    MockRenderBackend  backend;
    const BufferHandle buf = MakeTransferBuffer(backend, 256u);
    const ImageHandle  img = MakeTransferImage(backend, 8u, 8u, PixelFormat::RGBA8_UNORM);
    ASSERT_TRUE(buf.IsValid() && img.IsValid());

    const auto stgRes = backend.AcquireUploadStaging(512u, 256u);
    ASSERT_TRUE(std::holds_alternative<UploadStaging>(stgRes));
    const auto stg = std::get<UploadStaging>(stgRes);
    std::memset(stg.cpuPtr, 0x6Du, 64u);
    std::memset(stg.cpuPtr + 256u, 0x9Au, 8u * 8u * 4u);

    std::array<UploadCommand, 2> cmds{};
    cmds[0].kind             = UploadCommandKind::BUFFER;
    cmds[0].stagingToken     = stg.token;
    cmds[0].stagingOffset    = 0u;
    cmds[0].byteSize         = 64u;
    cmds[0].dstBuffer        = buf;
    cmds[0].dstOffset        = 32u;
    cmds[1].kind             = UploadCommandKind::IMAGE;
    cmds[1].stagingToken     = stg.token;
    cmds[1].stagingOffset    = 256u;
    cmds[1].byteSize         = 8u * 8u * 4u;
    cmds[1].dstImage         = img;
    cmds[1].imageExtent      = Extent3D{8u, 8u, 1u};
    cmds[1].preserveContents = false;

    const auto res = backend.SubmitUploads(cmds, QueueClass::GRAPHICS);
    ASSERT_TRUE(std::holds_alternative<SyncPoint>(res));
    const auto pt = std::get<SyncPoint>(res);
    EXPECT_EQ(pt.timeline, backend.GetUploadTimelineId());
    ASSERT_TRUE(WaitUploadComplete(backend, pt));

    const auto bufBytes = std::get<std::vector<uint8_t>>(backend.ReadMockBuffer(buf));
    const auto imgBytes = std::get<std::vector<uint8_t>>(backend.ReadMockImage(img));
    EXPECT_EQ(bufBytes[32], 0x6Du);
    EXPECT_EQ(bufBytes[95], 0x6Du);
    EXPECT_EQ(imgBytes[0], 0x9Au);
    EXPECT_EQ(imgBytes.back(), 0x9Au);

    (void)backend.DestroyBuffer(buf);
    (void)backend.DestroyImage(img);
}

TEST(UploadQueueRoutingBlindTest, MockRoutingAcrossUmaAndNoTransferQueueCapabilities)
{
    struct CapCase {
        bool supportsTransferQueue;
        bool isUMA;
    };
    const std::array<CapCase, 3> cases{{{true, false}, {false, false}, {true, true}}};

    for (const auto &c : cases) {
        MockRenderBackendConfig cfg{};
        cfg.capabilities.supportsTransferQueue = c.supportsTransferQueue;
        cfg.capabilities.isUMA                 = c.isUMA;
        MockRenderBackend backend(cfg);

        const BufferHandle buf = MakeTransferBuffer(backend, 256u);
        const ImageHandle  img = MakeTransferImage(backend, 8u, 8u);
        ASSERT_TRUE(buf.IsValid() && img.IsValid());

        uint64_t prevVal = 0u;
        for (const QueueClass q : {QueueClass::TRANSFER, QueueClass::GRAPHICS}) {
            const auto stgRes = backend.AcquireUploadStaging(512u, 256u);
            ASSERT_TRUE(std::holds_alternative<UploadStaging>(stgRes));
            const auto stg = std::get<UploadStaging>(stgRes);
            std::memset(stg.cpuPtr, 0x3Cu, 256u);
            std::memset(stg.cpuPtr + 256u, 0x7Eu, 256u);

            std::array<UploadCommand, 2> cmds{};
            cmds[0]                  = UploadCommand{UploadCommandKind::BUFFER, stg.token, 0u, 256u, buf, 0u};
            cmds[1].kind             = UploadCommandKind::IMAGE;
            cmds[1].stagingToken     = stg.token;
            cmds[1].stagingOffset    = 256u;
            cmds[1].byteSize         = 256u;
            cmds[1].dstImage         = img;
            cmds[1].imageExtent      = Extent3D{8u, 8u, 1u};
            cmds[1].preserveContents = (q == QueueClass::TRANSFER);

            const auto ptRes = backend.SubmitUploads(cmds, q);
            ASSERT_TRUE(std::holds_alternative<SyncPoint>(ptRes));
            const auto pt = std::get<SyncPoint>(ptRes);
            EXPECT_GT(pt.value, prevVal);
            prevVal = pt.value;
            ASSERT_TRUE(WaitUploadComplete(backend, pt));
        }

        (void)backend.DestroyBuffer(buf);
        (void)backend.DestroyImage(img);
    }
}

TEST(UploadQueueRoutingBlindTest, MultiThreadConcurrentUploadsAndFrameContextSubmitStress)
{
    MockRenderBackendConfig cfg{};
    cfg.inflightFrames       = 3u;
    cfg.autoCompleteOnSubmit = true;
    MockRenderBackend backend(cfg);

    constexpr uint32_t kUploadThreads = 4u;
    constexpr uint32_t kItersPerThread = 80u;
    std::vector<BufferHandle> threadBufs;
    std::vector<ImageHandle>  threadImgs;
    for (uint32_t t = 0; t < kUploadThreads; ++t) {
        threadBufs.push_back(MakeTransferBuffer(backend, 512u));
        threadImgs.push_back(MakeTransferImage(backend, 8u, 8u));
    }
    const BufferHandle frameSrc = MakeTransferBuffer(backend, 256u);
    const BufferHandle frameDst = MakeTransferBuffer(backend, 256u);

    auto ctx = CreateTestContext(backend, 3u);
    ASSERT_NE(ctx, nullptr);

    std::atomic<bool>     startFlag{false};
    std::atomic<uint32_t> totalSucceededUploads{0u};
    std::atomic<uint32_t> failureCount{0u};

    std::vector<std::thread> uploadThreads;
    for (uint32_t t = 0; t < kUploadThreads; ++t) {
        uploadThreads.emplace_back([&, t]() {
            while (!startFlag.load(std::memory_order_acquire)) {
                std::this_thread::yield();
            }
            uint64_t               lastVal = 0u;
            std::vector<SyncPoint> submitted;
            submitted.reserve(kItersPerThread);

            for (uint32_t iter = 0; iter < kItersPerThread; ++iter) {
                const uint8_t pattern = static_cast<uint8_t>((t * 37u + iter) & 0xFFu);
                if ((iter % 7u) == 0u) {
                    // Interleave acquire + explicit release without submit.
                    const auto stgRes = backend.AcquireUploadStaging(128u, 64u);
                    if (!std::holds_alternative<UploadStaging>(stgRes) ||
                        !std::holds_alternative<FrameOperationComplete>(backend.ReleaseUploadStaging(std::get<UploadStaging>(stgRes).token))) {
                        failureCount.fetch_add(1u, std::memory_order_relaxed);
                    }
                    continue;
                }
                if ((iter % 5u) == 0u) {
                    const auto stgRes = backend.AcquireUploadStaging(512u, 256u);
                    if (!std::holds_alternative<UploadStaging>(stgRes)) {
                        failureCount.fetch_add(1u, std::memory_order_relaxed);
                        continue;
                    }
                    const auto stg = std::get<UploadStaging>(stgRes);
                    std::memset(stg.cpuPtr, pattern, 512u);
                    UploadCommand cmd{};
                    cmd.kind         = UploadCommandKind::BUFFER;
                    cmd.stagingToken = stg.token;
                    cmd.byteSize     = 512u;
                    cmd.dstBuffer    = threadBufs[t];
                    const std::array<UploadCommand, 1> span{cmd};
                    const QueueClass                   q     = (iter & 1u) ? QueueClass::TRANSFER : QueueClass::GRAPHICS;
                    const auto                         ptRes = backend.SubmitUploads(span, q);
                    if (!std::holds_alternative<SyncPoint>(ptRes)) {
                        failureCount.fetch_add(1u, std::memory_order_relaxed);
                        (void)backend.ReleaseUploadStaging(stg.token);
                        continue;
                    }
                    const auto pt = std::get<SyncPoint>(ptRes);
                    if (pt.value <= lastVal || pt.timeline != backend.GetUploadTimelineId()) {
                        failureCount.fetch_add(1u, std::memory_order_relaxed);
                    }
                    lastVal = pt.value;
                    submitted.push_back(pt);
                    totalSucceededUploads.fetch_add(1u, std::memory_order_relaxed);
                    continue;
                }

                // Alternate buffer-only TRANSFER (CopyQueue) vs image preserveContents / GRAPHICS (GraphicsQueue).
                const bool doImage = (iter & 1u) != 0u;
                const auto stgRes  = backend.AcquireUploadStaging(512u, 256u);
                if (!std::holds_alternative<UploadStaging>(stgRes)) {
                    failureCount.fetch_add(1u, std::memory_order_relaxed);
                    continue;
                }
                const auto stg = std::get<UploadStaging>(stgRes);
                std::memset(stg.cpuPtr, pattern, 512u);

                UploadCommand cmd{};
                cmd.stagingToken = stg.token;
                if (doImage) {
                    cmd.kind             = UploadCommandKind::IMAGE;
                    cmd.byteSize         = 256u;
                    cmd.dstImage         = threadImgs[t];
                    cmd.imageExtent      = Extent3D{8u, 8u, 1u};
                    cmd.preserveContents = (iter % 3u == 0u);
                } else {
                    cmd.kind      = UploadCommandKind::BUFFER;
                    cmd.byteSize  = 512u;
                    cmd.dstBuffer = threadBufs[t];
                }
                const QueueClass                   pref = (iter % 4u == 0u) ? QueueClass::GRAPHICS : QueueClass::TRANSFER;
                const std::array<UploadCommand, 1> span{cmd};
                const auto                         ptRes = backend.SubmitUploads(span, pref);
                if (!std::holds_alternative<SyncPoint>(ptRes)) {
                    failureCount.fetch_add(1u, std::memory_order_relaxed);
                    (void)backend.ReleaseUploadStaging(stg.token);
                    continue;
                }
                const auto pt = std::get<SyncPoint>(ptRes);
                if (pt.value <= lastVal || pt.timeline != backend.GetUploadTimelineId()) {
                    failureCount.fetch_add(1u, std::memory_order_relaxed);
                }
                lastVal = pt.value;
                submitted.push_back(pt);
                totalSucceededUploads.fetch_add(1u, std::memory_order_relaxed);
            }

            for (const auto &pt : submitted) {
                if (!WaitUploadComplete(backend, pt)) {
                    failureCount.fetch_add(1u, std::memory_order_relaxed);
                }
            }
        });
    }

    std::thread frameThread([&]() {
        while (!startFlag.load(std::memory_order_acquire)) {
            std::this_thread::yield();
        }
        for (uint32_t f = 0; f < 100u; ++f) {
            const auto graph = BuildBufferCopyGraph(5000u + f, frameSrc, frameDst, 256u);
            const auto comp  = RunFrameSync(*ctx, graph);
            if (comp.status != FrameCompletionStatus::COMPLETE) {
                failureCount.fetch_add(1u, std::memory_order_relaxed);
            }
        }
    });

    startFlag.store(true, std::memory_order_release);
    for (auto &th : uploadThreads) {
        th.join();
    }
    frameThread.join();

    EXPECT_EQ(failureCount.load(), 0u);
    EXPECT_GT(totalSucceededUploads.load(), 200u);

    ctx->WaitIdle();
    ctx.reset();
    for (const auto b : threadBufs) {
        (void)backend.DestroyBuffer(b);
    }
    for (const auto im : threadImgs) {
        (void)backend.DestroyImage(im);
    }
    (void)backend.DestroyBuffer(frameSrc);
    (void)backend.DestroyBuffer(frameDst);
    backend.WaitIdle();
    (void)backend.ReclaimRetired();
}

TEST(UploadQueueRoutingBlindTest, ZeroCopyUploadTelemetryRatioOnMockFrame)
{
    MockRenderBackendConfig cfg{};
    cfg.autoCompleteOnSubmit = true;
    MockRenderBackend backend(cfg);

    auto ctx = CreateTestContext(backend, 2u);
    ASSERT_NE(ctx, nullptr);

    const BufferHandle dst = MakeTransferBuffer(backend, 1024u);
    ASSERT_TRUE(dst.IsValid());

    const auto slotRes = ctx->BeginSlot();
    ASSERT_TRUE(std::holds_alternative<BackendFrameSlot>(slotRes));
    const auto slot = std::get<BackendFrameSlot>(slotRes);

    const auto sliceRes = ctx->AllocateFrameUpload(slot, 1024u, 256u);
    ASSERT_TRUE(std::holds_alternative<BackendUploadSlice>(sliceRes));
    const auto slice = std::get<BackendUploadSlice>(sliceRes);
    ASSERT_NE(slice.cpuPtr, nullptr);
    std::memset(slice.cpuPtr, 0x42u, 1024u);

    const auto uploadDesc = backend.GetBufferDesc(slice.buffer);
    ASSERT_TRUE(uploadDesc.has_value());

    FrameGraphData data{};
    FrameGraphBuffer srcDecl{};
    srcDecl.buffer      = slice.buffer;
    srcDecl.usage       = uploadDesc->usage;
    srcDecl.size        = uploadDesc->size;
    srcDecl.initial     = CopyBufferState::HOST_WRITE;
    srcDecl.final       = CopyBufferState::COPY_SOURCE;
    srcDecl.initialized = true;
    data.buffers.push_back(srcDecl);

    FrameGraphBuffer dstDecl{};
    dstDecl.buffer      = dst;
    dstDecl.usage       = BufferUsageFlagBit::TRANSFER_SRC | BufferUsageFlagBit::TRANSFER_DST | BufferUsageFlagBit::STORAGE;
    dstDecl.size        = 1024u;
    dstDecl.initial     = CopyBufferState::COMMON;
    dstDecl.final       = CopyBufferState::COMMON;
    dstDecl.initialized = false;
    data.buffers.push_back(dstDecl);

    BufferCopyPass copy{};
    copy.source            = GraphBufferHandle{700u, 0u};
    copy.destination       = GraphBufferHandle{700u, 1u};
    copy.sourceOffset      = slice.offset;
    copy.destinationOffset = 0u;
    copy.size              = 1024u;
    copy.sideEffect        = true;
    data.passes.emplace_back(copy);
    data.exports.push_back(GraphBufferExport{copy.destination, 0u, 1024u});

    const auto graph = std::make_shared<const FrozenFrameGraph>(700u, std::move(data));
    auto       comp  = ctx->Compile(slot, graph);
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<BackendCompiledFrame>>(comp));
    auto       compiled = std::move(std::get<std::unique_ptr<BackendCompiledFrame>>(comp));
    const auto disp     = ctx->Dispatch(compiled, nullptr);
    ASSERT_TRUE(std::holds_alternative<EncodingTicket>(disp));
    auto coll = ctx->TryCollect(std::get<EncodingTicket>(disp));
    while (std::holds_alternative<FramePending>(coll)) {
        std::this_thread::yield();
        coll = ctx->TryCollect(std::get<EncodingTicket>(disp));
    }
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<RecordedFrame>>(coll));
    auto recorded = std::move(std::get<std::unique_ptr<RecordedFrame>>(coll));
    ASSERT_TRUE(std::holds_alternative<SubmissionAccepted>(ctx->Submit(recorded)));

    std::array<FrameCompletion, 1> completed{};
    ASSERT_EQ(ctx->PollCompleted(completed), 1u);
    if (completed[0].telemetry.uploadPayloadBytes > 0u) {
        EXPECT_EQ(completed[0].telemetry.uploadCopyBytes, completed[0].telemetry.uploadPayloadBytes);
    }

    (void)backend.DestroyBuffer(dst);
}

// ============================================================================
// Optional Native GPU tests (Vulkan & DX12): skip gracefully if adapter absent
// ============================================================================

namespace {

    struct NativeGpuConfig {
        API               api                         = API::VULKAN;
        UploadQueuePolicy policy                      = UploadQueuePolicy::AUTO;
        bool              allowDedicatedTransferQueue = true;
    };

    std::unique_ptr<Instance::DeviceSession> AcquireNativeSession(API api, bool allowDedicatedTransferQueue)
    {
        Instance::Descriptor desc{};
        desc.appName                            = "UploadQueueRoutingBlindTest";
        desc.engineName                         = "SkyEngine";
        desc.enableDebugLayer                   = true;
        desc.api                                = api;
        desc.vulkan.allowDedicatedTransferQueue = allowDedicatedTransferQueue;
        auto acquired                           = Instance::Get()->Acquire(desc);
        if (std::holds_alternative<GpuError>(acquired)) {
            return nullptr;
        }
        return std::move(std::get<std::unique_ptr<Instance::DeviceSession>>(acquired));
    }

    void RunNativePolicyMatrixCase(const NativeGpuConfig &cfg)
    {
        auto session = AcquireNativeSession(cfg.api, cfg.allowDedicatedTransferQueue);
        if (!session || !session->GetDevice()) {
            GTEST_SKIP() << "Native GPU adapter unavailable for API=" << static_cast<uint32_t>(cfg.api);
        }

        RenderBackendInit init{};
        init.inflightFrames        = 2u;
        init.uploadQueuePolicy     = cfg.policy;
        init.deviceUploadRingBytes = 256ull * 1024;
        auto bkRes                 = session->GetDevice()->CreateRenderBackend(init);
        ASSERT_TRUE(std::holds_alternative<std::unique_ptr<IRenderBackend>>(bkRes))
            << (std::holds_alternative<FrameError>(bkRes) ? std::get<FrameError>(bkRes).message : "unknown");
        auto backend = std::move(std::get<std::unique_ptr<IRenderBackend>>(bkRes));
        ASSERT_NE(backend, nullptr);

        if (cfg.api == API::VULKAN && !cfg.allowDedicatedTransferQueue) {
            EXPECT_FALSE(backend->GetCapabilities().supportsTransferQueue);
        }

        auto ctx = CreateTestContext(*backend, 2u);
        ASSERT_NE(ctx, nullptr);

        // 1. Buffer-only upload on QueueClass::TRANSFER and QueueClass::GRAPHICS.
        constexpr uint64_t kBufSize = 4096u;
        const BufferHandle dstBuf   = MakeTransferBuffer(*backend, kBufSize);
        const BufferHandle copyBuf  = MakeTransferBuffer(*backend, kBufSize);
        ASSERT_TRUE(dstBuf.IsValid() && copyBuf.IsValid());

        for (const QueueClass q : {QueueClass::TRANSFER, QueueClass::GRAPHICS}) {
            const uint8_t tag    = (q == QueueClass::TRANSFER) ? 0x3Au : 0x6Bu;
            const auto    stgRes = backend->AcquireUploadStaging(kBufSize, 256u);
            ASSERT_TRUE(std::holds_alternative<UploadStaging>(stgRes));
            const auto stg = std::get<UploadStaging>(stgRes);
            for (size_t i = 0; i < kBufSize; ++i) {
                stg.cpuPtr[i] = static_cast<uint8_t>((tag + i) & 0xFFu);
            }
            UploadCommand cmd{};
            cmd.kind         = UploadCommandKind::BUFFER;
            cmd.stagingToken = stg.token;
            cmd.byteSize     = kBufSize;
            cmd.dstBuffer    = dstBuf;
            const std::array<UploadCommand, 1> span{cmd};
            const auto                         ptRes = backend->SubmitUploads(span, q);
            ASSERT_TRUE(std::holds_alternative<SyncPoint>(ptRes));
            ASSERT_TRUE(WaitUploadComplete(*backend, std::get<SyncPoint>(ptRes)));

            const auto      graph = BuildBufferCopyGraph(9000u + static_cast<uint64_t>(q), dstBuf, copyBuf, kBufSize);
            ReadbackRequest rb{};
            rb.requestId = 1u;
            rb.kind      = ReadbackKind::BUFFER;
            rb.buffer    = copyBuf;
            rb.offset    = 0u;
            rb.size      = kBufSize;
            const std::array<ReadbackRequest, 1> rbs{rb};
            const auto                           comp = RunFrameSync(*ctx, graph, rbs);
            ASSERT_EQ(comp.status, FrameCompletionStatus::COMPLETE);
            const auto readbacks = ctx->ConsumeReadbacks();
            ASSERT_EQ(readbacks.size(), 1u);
            ASSERT_TRUE(readbacks[0].succeeded);
            ASSERT_EQ(readbacks[0].payload.size(), kBufSize);
            EXPECT_EQ(readbacks[0].payload[0], tag);
            EXPECT_EQ(readbacks[0].payload[kBufSize - 1u], static_cast<uint8_t>((tag + kBufSize - 1u) & 0xFFu));
        }

        // 2. Image full upload + partial preserveContents sub-rect update.
        const ImageHandle img     = MakeTransferImage(*backend, 16u, 16u, PixelFormat::RGBA8_UNORM);
        const auto        imgDesc = backend->GetImageDesc(img);
        ASSERT_TRUE(img.IsValid() && imgDesc.has_value());
        constexpr uint64_t kImgBytes = 16u * 16u * 4u;
        const BufferHandle imgOutBuf = MakeTransferBuffer(*backend, kImgBytes);
        ASSERT_TRUE(imgOutBuf.IsValid());

        {
            const auto stgRes = backend->AcquireUploadStaging(kImgBytes, 256u);
            ASSERT_TRUE(std::holds_alternative<UploadStaging>(stgRes));
            const auto stg = std::get<UploadStaging>(stgRes);
            std::memset(stg.cpuPtr, 0x24u, static_cast<size_t>(kImgBytes));
            UploadCommand cmd{};
            cmd.kind             = UploadCommandKind::IMAGE;
            cmd.stagingToken     = stg.token;
            cmd.byteSize         = kImgBytes;
            cmd.dstImage         = img;
            cmd.imageExtent      = Extent3D{16u, 16u, 1u};
            cmd.preserveContents = false;
            const std::array<UploadCommand, 1> span{cmd};
            const auto                         ptRes = backend->SubmitUploads(span, QueueClass::TRANSFER);
            ASSERT_TRUE(std::holds_alternative<SyncPoint>(ptRes));
            ASSERT_TRUE(WaitUploadComplete(*backend, std::get<SyncPoint>(ptRes)));
        }
        {
            const uint64_t subBytes = 4u * 4u * 4u;
            const auto     stgRes   = backend->AcquireUploadStaging(subBytes, 256u);
            ASSERT_TRUE(std::holds_alternative<UploadStaging>(stgRes));
            const auto stg = std::get<UploadStaging>(stgRes);
            std::memset(stg.cpuPtr, 0xD2u, static_cast<size_t>(subBytes));
            UploadCommand cmd{};
            cmd.kind             = UploadCommandKind::IMAGE;
            cmd.stagingToken     = stg.token;
            cmd.byteSize         = subBytes;
            cmd.dstImage         = img;
            cmd.imageOffset      = Offset3D{4, 4, 0};
            cmd.imageExtent      = Extent3D{4u, 4u, 1u};
            cmd.preserveContents = true;
            const std::array<UploadCommand, 1> span{cmd};
            const auto                         ptRes = backend->SubmitUploads(span, QueueClass::TRANSFER);
            ASSERT_TRUE(std::holds_alternative<SyncPoint>(ptRes));
            ASSERT_TRUE(WaitUploadComplete(*backend, std::get<SyncPoint>(ptRes)));
        }
        {
            const auto      graph = BuildImageToBufferGraph(9100u, img, *imgDesc, imgOutBuf, kImgBytes);
            ReadbackRequest rb{};
            rb.requestId = 2u;
            rb.kind      = ReadbackKind::BUFFER;
            rb.buffer    = imgOutBuf;
            rb.size      = kImgBytes;
            const std::array<ReadbackRequest, 1> rbs{rb};
            const auto                           comp = RunFrameSync(*ctx, graph, rbs);
            ASSERT_EQ(comp.status, FrameCompletionStatus::COMPLETE);
            const auto readbacks = ctx->ConsumeReadbacks();
            ASSERT_EQ(readbacks.size(), 1u);
            ASSERT_TRUE(readbacks[0].succeeded);
            ASSERT_EQ(readbacks[0].payload.size(), kImgBytes);
            EXPECT_EQ(readbacks[0].payload[0], 0x24u);
            EXPECT_EQ(readbacks[0].payload[(4u * 16u + 4u) * 4u], 0xD2u);
            EXPECT_EQ(readbacks[0].payload[(15u * 16u + 15u) * 4u], 0x24u);
        }

        // 3. Oversized 512 KiB staging overflow (> 256 KiB deviceUploadRingBytes).
        constexpr uint64_t kOverflowBytes = 512ull * 1024;
        const BufferHandle bigDst         = MakeTransferBuffer(*backend, kOverflowBytes);
        const BufferHandle bigCopy        = MakeTransferBuffer(*backend, kOverflowBytes);
        ASSERT_TRUE(bigDst.IsValid() && bigCopy.IsValid());
        {
            const auto stgRes = backend->AcquireUploadStaging(kOverflowBytes, 256u);
            ASSERT_TRUE(std::holds_alternative<UploadStaging>(stgRes));
            const auto stg = std::get<UploadStaging>(stgRes);
            std::memset(stg.cpuPtr, 0x00u, static_cast<size_t>(kOverflowBytes));
            stg.cpuPtr[0]                      = 0xF1u;
            stg.cpuPtr[kOverflowBytes / 2u]    = 0xF2u;
            stg.cpuPtr[kOverflowBytes - 1u]    = 0xF3u;
            UploadCommand cmd{};
            cmd.kind         = UploadCommandKind::BUFFER;
            cmd.stagingToken = stg.token;
            cmd.byteSize     = kOverflowBytes;
            cmd.dstBuffer    = bigDst;
            const std::array<UploadCommand, 1> span{cmd};
            const auto                         ptRes = backend->SubmitUploads(span, QueueClass::TRANSFER);
            ASSERT_TRUE(std::holds_alternative<SyncPoint>(ptRes));
            ASSERT_TRUE(WaitUploadComplete(*backend, std::get<SyncPoint>(ptRes)));

            const auto      graph = BuildBufferCopyGraph(9200u, bigDst, bigCopy, kOverflowBytes);
            ReadbackRequest rb{};
            rb.requestId = 3u;
            rb.kind      = ReadbackKind::BUFFER;
            rb.buffer    = bigCopy;
            rb.size      = kOverflowBytes;
            const std::array<ReadbackRequest, 1> rbs{rb};
            const auto                           comp = RunFrameSync(*ctx, graph, rbs);
            ASSERT_EQ(comp.status, FrameCompletionStatus::COMPLETE);
            const auto readbacks = ctx->ConsumeReadbacks();
            ASSERT_EQ(readbacks.size(), 1u);
            ASSERT_TRUE(readbacks[0].succeeded);
            ASSERT_EQ(readbacks[0].payload.size(), kOverflowBytes);
            EXPECT_EQ(readbacks[0].payload[0], 0xF1u);
            EXPECT_EQ(readbacks[0].payload[kOverflowBytes / 2u], 0xF2u);
            EXPECT_EQ(readbacks[0].payload[kOverflowBytes - 1u], 0xF3u);
        }

        ctx->WaitIdle();
        ctx.reset();
        (void)backend->DestroyBuffer(dstBuf);
        (void)backend->DestroyBuffer(copyBuf);
        (void)backend->DestroyBuffer(imgOutBuf);
        (void)backend->DestroyBuffer(bigDst);
        (void)backend->DestroyBuffer(bigCopy);
        (void)backend->DestroyImage(img);
        backend->WaitIdle();
        backend.reset();
        session.reset();
    }

    void RunNativeConcurrentQueueSwitchStress(API api)
    {
        auto session = AcquireNativeSession(api, true);
        if (!session || !session->GetDevice()) {
            GTEST_SKIP() << "Native GPU adapter unavailable for API=" << static_cast<uint32_t>(api);
        }

        RenderBackendInit init{};
        init.inflightFrames    = 2u;
        init.uploadQueuePolicy = UploadQueuePolicy::AUTO;
        auto bkRes             = session->GetDevice()->CreateRenderBackend(init);
        ASSERT_TRUE(std::holds_alternative<std::unique_ptr<IRenderBackend>>(bkRes));
        auto backend = std::move(std::get<std::unique_ptr<IRenderBackend>>(bkRes));

        constexpr uint32_t kWorkers = 3u;
        std::vector<BufferHandle> bufs;
        std::vector<ImageHandle>  imgs;
        for (uint32_t w = 0; w < kWorkers; ++w) {
            bufs.push_back(MakeTransferBuffer(*backend, 1024u));
            imgs.push_back(MakeTransferImage(*backend, 8u, 8u));
        }
        const BufferHandle frameSrc = MakeTransferBuffer(*backend, 512u);
        const BufferHandle frameDst = MakeTransferBuffer(*backend, 512u);

        auto ctx = CreateTestContext(*backend, 2u);
        ASSERT_NE(ctx, nullptr);

        std::atomic<bool>     go{false};
        std::atomic<uint32_t> failures{0u};
        std::vector<std::thread> threads;

        for (uint32_t w = 0; w < kWorkers; ++w) {
            threads.emplace_back([&, w]() {
                while (!go.load(std::memory_order_acquire)) {
                    std::this_thread::yield();
                }
                uint64_t               lastVal = 0u;
                std::vector<SyncPoint> pts;
                for (uint32_t i = 0; i < 30u; ++i) {
                    const auto stgRes = backend->AcquireUploadStaging(1024u, 256u);
                    if (!std::holds_alternative<UploadStaging>(stgRes)) {
                        failures.fetch_add(1u, std::memory_order_relaxed);
                        continue;
                    }
                    const auto stg = std::get<UploadStaging>(stgRes);
                    std::memset(stg.cpuPtr, static_cast<int>((w * 19u + i) & 0xFFu), 1024u);

                    UploadCommand cmd{};
                    cmd.stagingToken = stg.token;
                    if ((i & 1u) == 0u) {
                        cmd.kind      = UploadCommandKind::BUFFER;
                        cmd.byteSize  = 1024u;
                        cmd.dstBuffer = bufs[w];
                    } else {
                        cmd.kind             = UploadCommandKind::IMAGE;
                        cmd.byteSize         = 8u * 8u * 4u;
                        cmd.dstImage         = imgs[w];
                        cmd.imageExtent      = Extent3D{8u, 8u, 1u};
                        cmd.preserveContents = (i % 3u == 0u);
                    }
                    const QueueClass                   pref = (i % 4u == 0u) ? QueueClass::GRAPHICS : QueueClass::TRANSFER;
                    const std::array<UploadCommand, 1> span{cmd};
                    const auto                         ptRes = backend->SubmitUploads(span, pref);
                    if (!std::holds_alternative<SyncPoint>(ptRes)) {
                        failures.fetch_add(1u, std::memory_order_relaxed);
                        (void)backend->ReleaseUploadStaging(stg.token);
                        continue;
                    }
                    const auto pt = std::get<SyncPoint>(ptRes);
                    if (pt.value <= lastVal || pt.timeline != backend->GetUploadTimelineId()) {
                        failures.fetch_add(1u, std::memory_order_relaxed);
                    }
                    lastVal = pt.value;
                    pts.push_back(pt);
                }
                for (const auto &pt : pts) {
                    if (!WaitUploadComplete(*backend, pt)) {
                        failures.fetch_add(1u, std::memory_order_relaxed);
                    }
                }
            });
        }

        std::thread frameWorker([&]() {
            while (!go.load(std::memory_order_acquire)) {
                std::this_thread::yield();
            }
            for (uint32_t f = 0; f < 40u; ++f) {
                const auto graph = BuildBufferCopyGraph(9500u + f, frameSrc, frameDst, 512u);
                const auto comp  = RunFrameSync(*ctx, graph);
                if (comp.status != FrameCompletionStatus::COMPLETE) {
                    failures.fetch_add(1u, std::memory_order_relaxed);
                }
            }
        });

        go.store(true, std::memory_order_release);
        for (auto &th : threads) {
            th.join();
        }
        frameWorker.join();

        EXPECT_EQ(failures.load(), 0u);
        ctx->WaitIdle();
        ctx.reset();
        for (const auto b : bufs) {
            (void)backend->DestroyBuffer(b);
        }
        for (const auto im : imgs) {
            (void)backend->DestroyImage(im);
        }
        (void)backend->DestroyBuffer(frameSrc);
        (void)backend->DestroyBuffer(frameDst);
        backend->WaitIdle();
        backend.reset();
        session.reset();
    }

} // namespace

TEST(UploadQueueRoutingBlindTest, NativeVulkanInvalidUploadQueuePolicyRejected)
{
    auto session = AcquireNativeSession(API::VULKAN, true);
    if (!session || !session->GetDevice()) {
        GTEST_SKIP() << "Vulkan adapter unavailable";
    }
    RenderBackendInit badEnd{};
    badEnd.uploadQueuePolicy = UploadQueuePolicy::END;
    const auto res1          = session->GetDevice()->CreateRenderBackend(badEnd);
    ASSERT_TRUE(std::holds_alternative<FrameError>(res1));
    EXPECT_EQ(std::get<FrameError>(res1).code, FrameErrorCode::INVALID_ARGUMENT);

    RenderBackendInit badCast{};
    badCast.uploadQueuePolicy = static_cast<UploadQueuePolicy>(99u);
    const auto res2           = session->GetDevice()->CreateRenderBackend(badCast);
    ASSERT_TRUE(std::holds_alternative<FrameError>(res2));
    EXPECT_EQ(std::get<FrameError>(res2).code, FrameErrorCode::INVALID_ARGUMENT);
}

TEST(UploadQueueRoutingBlindTest, NativeVulkanUploadQueuePolicyAutoPreferCopyForceGraphicsAndSingleQueue)
{
    RunNativePolicyMatrixCase({API::VULKAN, UploadQueuePolicy::AUTO, true});
    RunNativePolicyMatrixCase({API::VULKAN, UploadQueuePolicy::PREFER_COPY, true});
    RunNativePolicyMatrixCase({API::VULKAN, UploadQueuePolicy::FORCE_GRAPHICS, true});
    RunNativePolicyMatrixCase({API::VULKAN, UploadQueuePolicy::AUTO, false});
    RunNativePolicyMatrixCase({API::VULKAN, UploadQueuePolicy::PREFER_COPY, false});
}

TEST(UploadQueueRoutingBlindTest, NativeVulkanConcurrentQueueSwitchAndFrameContextStress)
{
    RunNativeConcurrentQueueSwitchStress(API::VULKAN);
}

#if defined(SKY_PLATFORM_WINDOWS)
TEST(UploadQueueRoutingBlindTest, NativeDx12InvalidUploadQueuePolicyAndRoutingMatrix)
{
    {
        auto session = AcquireNativeSession(API::DX12, true);
        if (!session || !session->GetDevice()) {
            GTEST_SKIP() << "DX12 adapter unavailable";
        }
        RenderBackendInit badEnd{};
        badEnd.uploadQueuePolicy = UploadQueuePolicy::END;
        const auto res           = session->GetDevice()->CreateRenderBackend(badEnd);
        ASSERT_TRUE(std::holds_alternative<FrameError>(res));
        EXPECT_EQ(std::get<FrameError>(res).code, FrameErrorCode::INVALID_ARGUMENT);
    }

    RunNativePolicyMatrixCase({API::DX12, UploadQueuePolicy::AUTO, true});
    RunNativePolicyMatrixCase({API::DX12, UploadQueuePolicy::PREFER_COPY, true});
    RunNativePolicyMatrixCase({API::DX12, UploadQueuePolicy::FORCE_GRAPHICS, true});
}

TEST(UploadQueueRoutingBlindTest, NativeDx12ConcurrentQueueSwitchAndFrameContextStress)
{
    RunNativeConcurrentQueueSwitchStress(API::DX12);
}
#endif

int main(int argc, char **argv)
{
    testing::InitGoogleTest(&argc, argv);
    return RUN_ALL_TESTS();
}
