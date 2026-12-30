//
// Created on 2026/10/16.
//

#include "GpuTestSupport.h"
#include "rdg/D3D12FrameCompiler.h"
#include "rdg/VulkanFrameCompiler.h"

#include "graph/FrameGraphBuilder.h"
#include <D3D12Device.h>
#include <aurora/backend/IRenderBackend.h>
#include <common/FrameTransientPool.h>
#include <d3d12sdklayers.h>

namespace {
    class BufferAliasBarrierProbe {
    public:
        explicit BufferAliasBarrierProbe(VulkanDevice &device)
            : fn(const_cast<VulkanDeviceFunctions &>(device.GetDeviceFn())), saved(fn.vkCmdPipelineBarrier2)
        {
            active                   = this;
            fn.vkCmdPipelineBarrier2 = Barrier;
        }
        ~BufferAliasBarrierProbe()
        {
            fn.vkCmdPipelineBarrier2 = saved;
            active                   = nullptr;
        }
        uint32_t writeDependencies = 0;

    private:
        static void VKAPI_PTR Barrier(VkCommandBuffer command, const VkDependencyInfo *info)
        {
            for (uint32_t i = 0; i < info->bufferMemoryBarrierCount; ++i) {
                const auto &barrier = info->pBufferMemoryBarriers[i];
                if ((barrier.srcAccessMask & VK_ACCESS_2_TRANSFER_WRITE_BIT) && (barrier.dstAccessMask & VK_ACCESS_2_TRANSFER_WRITE_BIT))
                    ++active->writeDependencies;
            }
            active->saved(command, info);
        }
        inline static BufferAliasBarrierProbe *active = nullptr;
        VulkanDeviceFunctions                 &fn;
        PFN_vkCmdPipelineBarrier2              saved;
    };
    class FrameTransient : public testing::TestWithParam<uint32_t> {
    protected:
        void SetUp() override
        {
            device = gputest::AcquireSharedDevice(GetParam() == 2 ? API::DX12 : API::VULKAN, GetParam() != 1);
            ASSERT_TRUE(device);
            if (GetParam() == 2) {
                ASSERT_TRUE(SUCCEEDED(static_cast<D3D12Device *>(device)->GetNativeHandle()->QueryInterface(IID_PPV_ARGS(&debug))));
                debug->ClearStoredMessages();
            }
            fcInfo.inflightFrames = 2;
            context = CreateTestBackend(*device, info);
            ASSERT_TRUE(context);
            frameContext = CreateTestFrameContext(*context, fcInfo);
            ASSERT_TRUE(frameContext);
            framePool = CreateTestWorkerPool(3);
            ASSERT_TRUE(framePool);
        }
        void TearDown() override
        {
            ResetTestFrameContext(frameContext);
            if (context)
                context->WaitIdle();
            context.reset();
            framePool.reset();
            debug.Reset();
            gputest::ReleaseSharedDevice(device);
            device = nullptr;
        }
        FrameTransientPool &Pool()
        {
            return GetParam() == 2 ? static_cast<D3D12Device *>(device)->GetTransientPool() : static_cast<VulkanDevice *>(device)->GetTransientPool();
        }
        Buffer::Descriptor BufferDesc()
        {
            Buffer::Descriptor desc;
            desc.size  = 256;
            desc.usage = BufferUsageFlagBit::TRANSFER_SRC | BufferUsageFlagBit::TRANSFER_DST;
            return desc;
        }
        Image::Descriptor ImageDesc()
        {
            Image::Descriptor desc;
            desc.format = PixelFormat::RGBA8_UNORM;
            desc.extent = {8, 8, 1};
            desc.usage  = ImageUsageFlagBit::TRANSFER_SRC | ImageUsageFlagBit::TRANSFER_DST;
            return desc;
        }
        BufferHandle Host(bool upload, uint64_t size = 256, IRenderBackend *target = nullptr)
        {
            IRenderBackend &b = target ? *target : *context;
            return CreateBackendBuffer(b, size, upload ? BufferUsageFlagBit::TRANSFER_SRC : BufferUsageFlagBit::TRANSFER_DST,
                                       upload || GetParam() != 2 ? MemoryType::CPU_ONLY : MemoryType::GPU_TO_CPU);
        }
        GraphBufferHandle Import(FrameGraphBuilder &builder, BufferHandle buffer, bool upload, const IRenderBackend *target = nullptr)
        {
            const IRenderBackend &b     = target ? *target : *context;
            const auto            state = upload ? CopyBufferState::HOST_WRITE : CopyBufferState::HOST_READ;
            return std::get<GraphBufferHandle>(ImportBackendBuffer(builder, b, buffer, state, state, upload));
        }
        ResolvedFrameGraphHandles ResolvedFor(const FrameGraphData &data)
        {
            ResolvedFrameGraphHandles resolved;
            resolved.buffers.resize(data.buffers.size());
            resolved.images.resize(data.images.size());
            for (size_t i = 0; i < data.buffers.size(); ++i) {
                if (!data.buffers[i].transient) {
                    Buffer::Descriptor desc{};
                    desc.size          = data.buffers[i].size;
                    desc.usage         = data.buffers[i].usage;
                    desc.memory        = MemoryType::CPU_ONLY;
                    resolved.buffers[i] = BufferPtr(device->CreateBuffer(desc));
                }
            }
            return resolved;
        }
        std::shared_ptr<const FrozenFrameGraph> Freeze(FrameGraphBuilder &builder)
        {
            return std::get<std::shared_ptr<const FrozenFrameGraph>>(builder.Freeze());
        }
        std::shared_ptr<const FrozenFrameGraph>
        Graph(BufferHandle source, BufferHandle output, bool aliases = false, const IRenderBackend *target = nullptr)
        {
            FrameGraphBuilder builder;
            const auto        input  = Import(builder, source, true, target);
            const auto        result = Import(builder, output, false, target);
            const auto        buffer = std::get<GraphBufferHandle>(builder.CreateTransient(BufferDesc()));
            auto              desc   = ImageDesc();
            desc.mipLevels           = 2;
            desc.arrayLayers         = 2;
            const auto image         = std::get<GraphImageHandle>(builder.CreateTransient(desc));
            builder.Copy({input, buffer, 0, 0, 256});
            BufferImageCopy region;
            region.imageExtent = {4, 4, 1};
            region.subRange    = {1, 1, 1, AspectFlagBit::COLOR_BIT};
            builder.Copy({buffer, image, region});
            builder.Copy({result, image, region, ImageCopyDirection::IMAGE_TO_BUFFER});
            if (aliases) {
                const auto nextBuffer = std::get<GraphBufferHandle>(builder.CreateTransient(BufferDesc()));
                const auto nextImage  = std::get<GraphImageHandle>(builder.CreateTransient(desc));
                builder.Copy({input, nextBuffer, 64, 0, 64});
                builder.Copy({nextBuffer, nextImage, region});
                region.bufferOffset = 64;
                builder.Copy({result, nextImage, region, ImageCopyDirection::IMAGE_TO_BUFFER});
            }
            builder.Export({result, 0, aliases ? 128u : 64u});
            return Freeze(builder);
        }
        const FrameResourceBindings &Bindings(const BackendCompiledFrame &plan)
        {
            return GetParam() == 2 ? static_cast<const D3D12CompiledFrame &>(plan).resources
                                   : static_cast<const VulkanCompiledFrame &>(plan).resources;
        }
        ShaderHandle ShaderOf(bool green)
        {
            return CompileGpuGraphicsShader(*context, kGpuFullscreenSource, "VSMain", green ? "Green" : "Red");
        }
        BackendFrameSlot Begin(IFrameContext &ctx)
        {
            auto result = ctx.BeginSlot();
            EXPECT_TRUE(std::holds_alternative<BackendFrameSlot>(result));
            auto *slot = std::get_if<BackendFrameSlot>(&result);
            return slot ? *slot : BackendFrameSlot{};
        }
        std::unique_ptr<BackendCompiledFrame>
        Compile(IFrameContext &ctx, BackendFrameSlot slot, const std::shared_ptr<const FrozenFrameGraph> &graph)
        {
            auto  result = ctx.Compile(slot, graph);
            auto *plan   = std::get_if<std::unique_ptr<BackendCompiledFrame>>(&result);
            EXPECT_TRUE(plan) << (std::holds_alternative<FrameError>(result) ? std::get<FrameError>(result).message : "no-work");
            return plan ? std::move(*plan) : nullptr;
        }
        FrameCollectResult Collect(EncodingTicket ticket)
        {
            const auto start    = std::chrono::steady_clock::now();
            const auto deadline = start + 5s;
            auto       result   = frameContext->TryCollect(ticket);
            while (std::holds_alternative<FramePending>(result) && std::chrono::steady_clock::now() < deadline) {
                gputest::PollWait(start);
                result = frameContext->TryCollect(ticket);
            }
            return result;
        }
        std::unique_ptr<RecordedFrame> Record(std::unique_ptr<BackendCompiledFrame> plan, bool parallel = true)
        {
            auto  dispatched = frameContext->Dispatch(plan, parallel ? WorkerPoolView(framePool) : nullptr);
            auto *ticket     = std::get_if<EncodingTicket>(&dispatched);
            EXPECT_TRUE(ticket);
            if (!ticket)
                return {};
            auto  collected = Collect(*ticket);
            auto *recording = std::get_if<std::unique_ptr<RecordedFrame>>(&collected);
            EXPECT_TRUE(recording);
            return recording ? std::move(*recording) : nullptr;
        }
        void Complete()
        {
            std::array<FrameCompletion, 1> completed;
            const auto                     start    = std::chrono::steady_clock::now();
            const auto                     deadline = start + 5s;
            while (std::chrono::steady_clock::now() < deadline) {
                if (frameContext->PollCompleted(completed)) {
                    EXPECT_EQ(completed[0].status, FrameCompletionStatus::COMPLETE);
                    return;
                }
                gputest::PollWait(start);
            }
            FAIL() << "Completion timed out";
        }
        Device                                *device = nullptr;
        RenderBackendInit                      info;
        FrameContextInit                       fcInfo;
        std::unique_ptr<IRenderBackend>        context;
        std::unique_ptr<IFrameContext>        frameContext;
        std::unique_ptr<TestRenderWorkerPool> framePool;
        ComPtr<ID3D12InfoQueue>         debug;
    };
    class FrameTransientRaster : public FrameTransient {};
} // namespace

TEST_P(FrameTransient, CopyContentsAndBackingReuseAfterRetirement)
{
    auto source = Host(true), output = Host(false);
    ASSERT_TRUE(source.IsValid() && output.IsValid());
    const auto graph = Graph(source, output);
    EXPECT_FALSE(graph->GetData().buffers[2].buffer.IsValid());
    EXPECT_FALSE(graph->GetData().images[0].image.IsValid());
    for (uint32_t iteration = 0; iteration < 3; ++iteration) {
        std::array<std::byte, 256> fill;
        fill.fill(static_cast<std::byte>(21 + iteration));
        ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(context->WriteHostBuffer(source, 0, fill)));
        auto plan = Compile(*frameContext, Begin(*frameContext), graph);
        ASSERT_TRUE(plan);
        EXPECT_EQ(Pool().GetStats().borrowed, 2u);
        auto recording = Record(std::move(plan));
        ASSERT_TRUE(recording);
        ASSERT_TRUE(recording->GetGraphReceipt());
        EXPECT_EQ(recording->GetGraphReceipt()->graph.get(), graph.get());
        ReadbackRequest rbReq = MakeBufferReadback(output, 64, 0, 1);
        ASSERT_TRUE(std::holds_alternative<SubmissionAccepted>(frameContext->Submit(recording, {}, std::span{&rbReq, 1})));
        EXPECT_EQ(Pool().GetStats().borrowed, 2u);
        Complete();
        EXPECT_EQ(Pool().GetStats().borrowed, 0u);
        const auto read = TakeReadbackBytes(*frameContext, 1);
        ASSERT_EQ(read.size(), 64u);
        for (uint32_t i = 0; i < 64; ++i)
            EXPECT_EQ(read[i], 21 + iteration);
    }
    EXPECT_EQ(Pool().GetStats().allocations, 2u);
    EXPECT_EQ(Pool().GetStats().reuses, 4u);
}

TEST_P(FrameTransient, DevicePoolSharesRetiredObjectsAndIsolatesActiveBorrowers)
{
    auto       graph      = Graph(Host(true), Host(false), true);
    const auto firstSlot  = Begin(*frameContext);
    auto       first      = Compile(*frameContext, firstSlot, graph);
    ASSERT_TRUE(first);
    const auto secondSlot = Begin(*frameContext);
    auto       second     = Compile(*frameContext, secondSlot, graph);
    ASSERT_TRUE(second);
    EXPECT_EQ(Pool().GetStats().allocations, 4u);
    EXPECT_EQ(Pool().GetStats().borrowed, 4u);
    EXPECT_TRUE(std::holds_alternative<FrameError>(frameContext->Discard(firstSlot)));
    first.reset();
    EXPECT_EQ(Pool().GetStats().borrowed, 2u);
    auto reused = Compile(*frameContext, firstSlot, graph);
    ASSERT_TRUE(reused);
    EXPECT_EQ(Pool().GetStats().reuses, 2u);
    reused.reset();
    second.reset();
    EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(frameContext->Discard(secondSlot)));

    // A second RenderBackend on the same device reuses retired non-borrowed objects from the device pool.
    auto other = CreateTestBackend(*device, info);
    ASSERT_TRUE(other);
    auto otherCtx = CreateTestFrameContext(*other, fcInfo);
    ASSERT_TRUE(otherCtx);
    auto otherGraph = Graph(Host(true, 256, other.get()), Host(false, 256, other.get()), true, other.get());
    auto otherSlot  = Begin(*otherCtx);
    auto sharedUse  = Compile(*otherCtx, otherSlot, otherGraph);
    ASSERT_TRUE(sharedUse);
    EXPECT_EQ(Pool().GetStats().allocations, 4u);
    EXPECT_EQ(Pool().GetStats().reuses, 4u);
    sharedUse.reset();
    EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(otherCtx->Discard(otherSlot)));
    ResetTestFrameContext(otherCtx);
    EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(frameContext->Discard(firstSlot)));
}

TEST_P(FrameTransient, RecordingAndSubmissionKeepPinsUntilPoll)
{
    auto graph     = Graph(Host(true), Host(false), true);
    auto recording = Record(Compile(*frameContext, Begin(*frameContext), graph));
    ASSERT_TRUE(recording);
    auto other = CreateTestBackend(*device, info);
    ASSERT_TRUE(other);
    auto otherCtx = CreateTestFrameContext(*other, fcInfo);
    ASSERT_TRUE(otherCtx);
    EXPECT_TRUE(std::holds_alternative<SubmissionRejected>(otherCtx->Submit(recording)));
    ResetTestFrameContext(otherCtx);
    EXPECT_TRUE(recording);
    EXPECT_EQ(Pool().GetStats().borrowed, 2u);
    ASSERT_TRUE(std::holds_alternative<SubmissionAccepted>(frameContext->Submit(recording)));
    frameContext->WaitIdle();
    const auto secondSlot = Begin(*frameContext);
    auto       another    = Compile(*frameContext, secondSlot, graph);
    ASSERT_TRUE(another);
    EXPECT_EQ(Pool().GetStats().allocations, 4u);
    EXPECT_EQ(Pool().GetStats().borrowed, 4u);
    Complete();
    EXPECT_EQ(Pool().GetStats().borrowed, 2u);
    another.reset();
    EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(frameContext->Discard(secondSlot)));
}

TEST_P(FrameTransient, DeadDeclarationsAndUndefinedContentsDoNotAllocate)
{
    FrameGraphBuilder builder;
    const auto        buffer = std::get<GraphBufferHandle>(builder.CreateTransient(BufferDesc()));
    const auto        other  = std::get<GraphBufferHandle>(builder.CreateTransient(BufferDesc()));
    builder.Copy({buffer, other, 0, 0, 256});
    builder.CreateTransient(ImageDesc());
    auto       graph = Freeze(builder);
    const auto slot  = Begin(*frameContext);
    EXPECT_TRUE(std::holds_alternative<FrameNoWork>(frameContext->Compile(slot, graph)));
    EXPECT_EQ(Pool().GetStats().allocations, 0u);
    auto data = graph->GetData();
    data.exports.push_back({other, 0, 256});
    auto invalid = std::make_shared<const FrozenFrameGraph>(graph->GetId(), std::move(data));
    EXPECT_TRUE(std::holds_alternative<FrameError>(frameContext->Compile(slot, invalid)));
    EXPECT_EQ(Pool().GetStats().allocations, 0u);
    EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(frameContext->Discard(slot)));
}

TEST_P(FrameTransient, CompileFailureReturnsPinsAndCancelReleasesRecording)
{
    auto graph                       = Graph(Host(true), Host(false), true);
    auto data                        = graph->GetData();
    data.buffers[2].transient->usage = BufferUsageFlagBit::TRANSFER_DST;
    auto       invalid               = std::make_shared<const FrozenFrameGraph>(graph->GetId(), std::move(data));
    const auto slot                  = Begin(*frameContext);
    EXPECT_TRUE(std::holds_alternative<FrameError>(frameContext->Compile(slot, invalid)));
    EXPECT_EQ(Pool().GetStats().borrowed, 0u);
    auto plan = Compile(*frameContext, slot, graph);
    ASSERT_TRUE(plan);
    auto dispatch = frameContext->Dispatch(plan, WorkerPoolView(framePool));
    ASSERT_TRUE(std::holds_alternative<EncodingTicket>(dispatch));
    const auto ticket = std::get<EncodingTicket>(dispatch);
    EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(frameContext->Cancel(ticket)));
    auto collected = Collect(ticket);
    EXPECT_TRUE(std::holds_alternative<EncodingCancelled>(collected));
    collected = FramePending{};
    EXPECT_EQ(Pool().GetStats().borrowed, 0u);
    EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(frameContext->Discard(slot)));
}

TEST_P(FrameTransient, CacheBudgetNeverEvictsBorrowedObjectsAndFailureRollsBackPins)
{
    auto       graph    = Graph(Host(true), Host(false));
    const auto analyzed = AnalyzeFrameGraph(*graph);
    ASSERT_TRUE(std::holds_alternative<FrameGraphAnalysis>(analyzed));
    const auto        &analysis = std::get<FrameGraphAnalysis>(analyzed);
    const auto         resolved = ResolvedFor(graph->GetData());
    FrameTransientPool pool(*device, {2, 4096});
    auto               first = pool.Acquire(graph->GetData(), analysis, nullptr, &resolved);
    ASSERT_TRUE(std::holds_alternative<FrameResourceBindings>(first));
    auto failed = pool.Acquire(graph->GetData(), analysis, nullptr, &resolved);
    ASSERT_TRUE(std::holds_alternative<FrameError>(failed));
    EXPECT_EQ(std::get<FrameError>(failed).code, FrameErrorCode::OUT_OF_MEMORY);
    EXPECT_EQ(pool.GetStats().borrowed, 2u);
    first = FrameError{FrameErrorCode::INVALID_STATE};
    EXPECT_EQ(pool.GetStats().borrowed, 0u);
    auto changed                       = graph->GetData();
    changed.buffers[2].transient->size = changed.buffers[2].size = 512;
    auto replaced                                                = pool.Acquire(changed, analysis, nullptr, &resolved);
    ASSERT_TRUE(std::holds_alternative<FrameResourceBindings>(replaced));
    EXPECT_EQ(pool.GetStats().evictions, 1u);
    EXPECT_EQ(pool.GetStats().reuses, 1u);
    replaced = FrameError{FrameErrorCode::INVALID_STATE};
    FrameTransientPool tiny(*device, {2, 256});
    EXPECT_TRUE(std::holds_alternative<FrameError>(tiny.Acquire(graph->GetData(), analysis, nullptr, &resolved)));
    EXPECT_EQ(tiny.GetStats().borrowed, 0u);
    EXPECT_EQ(tiny.GetStats().allocations, 1u);
}

TEST_P(FrameTransient, Float32ImageBudgetAndMipLayerCopyRetainHdrValues)
{
    constexpr uint64_t    imageBytes = (4 * 4 + 2 * 2) * 2 * 16;
    std::array<float, 16> expected{};
    for (uint32_t i = 0; i < expected.size(); ++i)
        expected[i] = i % 4 == 0 ? 100000.f + i : i % 4 == 1 ? -3.f : i % 4 == 2 ? 0.125f : 1.f;
    auto source = Host(true, sizeof(expected)), output = Host(false, sizeof(expected));
    ASSERT_TRUE(source.IsValid() && output.IsValid());
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(context->WriteHostBuffer(source, 0, std::as_bytes(std::span{expected}))));

    FrameGraphBuilder builder;
    const auto        input = Import(builder, source, true), result = Import(builder, output, false);
    auto              desc = ImageDesc();
    desc.format            = PixelFormat::RGBA32_SFLOAT;
    desc.extent            = {4, 4, 1};
    desc.mipLevels         = 2;
    desc.arrayLayers       = 2;
    const auto      image  = std::get<GraphImageHandle>(builder.CreateTransient(desc));
    BufferImageCopy region;
    region.imageExtent = {2, 2, 1};
    region.subRange    = {1, 1, 1, AspectFlagBit::COLOR_BIT};
    builder.Copy({input, image, region});
    builder.Copy({result, image, region, ImageCopyDirection::IMAGE_TO_BUFFER});
    builder.Export({result, 0, sizeof(expected)});
    const auto graph    = Freeze(builder);
    const auto analyzed = AnalyzeFrameGraph(*graph);
    ASSERT_TRUE(std::holds_alternative<FrameGraphAnalysis>(analyzed));
    const auto        &analysis = std::get<FrameGraphAnalysis>(analyzed);
    const auto         resolved = ResolvedFor(graph->GetData());
    FrameTransientPool tooSmall(*device, {1, imageBytes - 1});
    const auto         rejected = tooSmall.Acquire(graph->GetData(), analysis, nullptr, &resolved);
    ASSERT_TRUE(std::holds_alternative<FrameError>(rejected));
    EXPECT_EQ(std::get<FrameError>(rejected).code, FrameErrorCode::OUT_OF_MEMORY);
    EXPECT_EQ(tooSmall.GetStats().allocations, 0u);
    FrameTransientPool exact(*device, {1, imageBytes});
    auto               allocated = exact.Acquire(graph->GetData(), analysis, nullptr, &resolved);
    ASSERT_TRUE(std::holds_alternative<FrameResourceBindings>(allocated));
    EXPECT_EQ(exact.GetStats().bytes, imageBytes);
    allocated = FrameError{};
    EXPECT_EQ(exact.GetStats().borrowed, 0u);

    auto plan = Compile(*frameContext, Begin(*frameContext), graph);
    ASSERT_TRUE(plan);
    auto recording = Record(std::move(plan));
    ASSERT_TRUE(recording);
    ReadbackRequest rbReq = MakeBufferReadback(output, sizeof(expected), 0, 1);
    ASSERT_TRUE(std::holds_alternative<SubmissionAccepted>(frameContext->Submit(recording, {}, std::span{&rbReq, 1})));
    Complete();
    const auto read = TakeReadbackBytes(*frameContext, 1);
    ASSERT_EQ(read.size(), sizeof(expected));
    std::array<float, 16> actual{};
    std::memcpy(actual.data(), read.data(), sizeof(actual));
    EXPECT_EQ(actual, expected);
}

TEST_P(FrameTransientRaster, TransientColorAndDepthClearSurviveReuse)
{
    auto              output = Host(false);
    FrameGraphBuilder builder;
    const auto        result = Import(builder, output, false);
    auto              desc   = ImageDesc();
    desc.usage |= ImageUsageFlagBit::RENDER_TARGET;
    const auto color      = std::get<GraphImageHandle>(builder.CreateTransient(desc));
    desc.format           = PixelFormat::D32;
    desc.usage            = ImageUsageFlagBit::DEPTH_STENCIL;
    const auto      depth = std::get<GraphImageHandle>(builder.CreateTransient(desc));
    FrameRasterPass raster;
    raster.color = color;
    raster.clear = ClearValue{1.f, 0.f, 0.f, 1.f};
    raster.depth = RasterDepthAttachment{depth};
    builder.Raster(raster);
    BufferImageCopy region;
    region.imageExtent = {8, 8, 1};
    region.subRange    = {0, 0, 1, AspectFlagBit::COLOR_BIT};
    builder.Copy({result, color, region, ImageCopyDirection::IMAGE_TO_BUFFER});
    builder.Export({result, 0, 256});
    auto graph = Freeze(builder);
    for (uint32_t i = 0; i < 2; ++i) {
        auto recording = Record(Compile(*frameContext, Begin(*frameContext), graph));
        ASSERT_TRUE(recording);
        ReadbackRequest rbReq = MakeBufferReadback(output, 256, 0, i + 1);
        ASSERT_TRUE(std::holds_alternative<SubmissionAccepted>(frameContext->Submit(recording, {}, std::span{&rbReq, 1})));
        Complete();
        const auto bytes = TakeReadbackBytes(*frameContext, i + 1);
        ASSERT_EQ(bytes.size(), 256u);
        for (uint32_t p = 0; p < 256; ++p)
            EXPECT_EQ(bytes[p], p % 4 == 0 || p % 4 == 3 ? 255 : 0);
    }
    EXPECT_EQ(Pool().GetStats().allocations, 2u);
    EXPECT_EQ(Pool().GetStats().reuses, 2u);
}

TEST_P(FrameTransient, DeviceLostSubmitAndQueryFailureReleasePinsOnTeardown)
{
    auto      *vk      = GetParam() == 2 ? nullptr : &const_cast<VulkanDeviceFunctions &>(static_cast<VulkanDevice *>(device)->GetDeviceFn());
    auto      *dx      = GetParam() == 2 ? &const_cast<D3D12Functions &>(static_cast<D3D12Device *>(device)->GetFunctions()) : nullptr;
    const auto savedVk = vk ? *vk : VulkanDeviceFunctions{};
    const auto savedDx = dx ? *dx : D3D12Functions{};
    Finally    cleanup{[&] {
        if (vk)
            *vk = savedVk;
        if (dx)
            *dx = savedDx;
        ResetTestFrameContext(frameContext);
        context.reset();
    }};
    // Case 1: device-lost submit returns SubmissionRejected fail-fast and releases pins once recording drops.
    {
        ResetTestFrameContext(frameContext);
        context = CreateTestBackend(*device, info);
        ASSERT_TRUE(context);
        frameContext = CreateTestFrameContext(*context, fcInfo);
        ASSERT_TRUE(frameContext);
        auto recording = Record(Compile(*frameContext, Begin(*frameContext), Graph(Host(true), Host(false), true)));
        ASSERT_TRUE(recording);
        if (vk)
            vk->vkQueueSubmit2 = [](VkQueue, uint32_t, const VkSubmitInfo2 *, VkFence) -> VkResult { return VK_ERROR_DEVICE_LOST; };
        if (dx)
            dx->removed = [](ID3D12Device *) -> HRESULT { return DXGI_ERROR_DEVICE_REMOVED; };
        const auto submitted = frameContext->Submit(recording);
        ASSERT_TRUE(std::holds_alternative<SubmissionRejected>(submitted));
        EXPECT_EQ(std::get<SubmissionRejected>(submitted).error.code, FrameErrorCode::DEVICE_LOST);
        if (vk)
            *vk = savedVk;
        if (dx)
            *dx = savedDx;
        recording.reset();
        EXPECT_EQ(Pool().GetStats().borrowed, 0u);
        EXPECT_TRUE(std::holds_alternative<FrameError>(frameContext->BeginSlot()));
        ResetTestFrameContext(frameContext);
        context.reset();
    }
    // Case 2: accepted submit followed by fence query device-lost pins transients until teardown.
    {
        ResetTestFrameContext(frameContext);
        context = CreateTestBackend(*device, info);
        ASSERT_TRUE(context);
        frameContext = CreateTestFrameContext(*context, fcInfo);
        ASSERT_TRUE(frameContext);
        auto recording = Record(Compile(*frameContext, Begin(*frameContext), Graph(Host(true), Host(false), true)));
        ASSERT_TRUE(recording);
        const auto submitted = frameContext->Submit(recording);
        ASSERT_TRUE(std::holds_alternative<SubmissionAccepted>(submitted));
        ASSERT_FALSE(recording);
        if (vk)
            vk->vkGetFenceStatus = [](VkDevice, VkFence) -> VkResult { return VK_NOT_READY; };
        if (dx)
            dx->completed = [](ID3D12Fence *) -> UINT64 { return 0; };
        std::array<FrameCompletion, 1> completed;
        EXPECT_EQ(frameContext->PollCompleted(completed), 0u);
        EXPECT_EQ(Pool().GetStats().borrowed, 2u);
        if (vk)
            vk->vkGetFenceStatus = [](VkDevice, VkFence) -> VkResult { return VK_ERROR_DEVICE_LOST; };
        if (dx)
            dx->completed = [](ID3D12Fence *) -> UINT64 { return UINT64_MAX; };
        ASSERT_EQ(frameContext->PollCompleted(completed), 1u);
        EXPECT_EQ(completed[0].status, FrameCompletionStatus::DEVICE_LOST);
        EXPECT_EQ(frameContext->PollCompleted(completed), 0u);
        EXPECT_EQ(Pool().GetStats().borrowed, 2u);
        EXPECT_TRUE(std::holds_alternative<FrameError>(frameContext->BeginSlot()));
        if (vk)
            *vk = savedVk;
        if (dx)
            *dx = savedDx;
        ResetTestFrameContext(frameContext);
        context.reset();
        EXPECT_EQ(Pool().GetStats().borrowed, 0u);
    }
}

TEST_P(FrameTransient, MalformedDeclarationsFailBeforeAnyAllocation)
{
    auto       graph = Graph(Host(true), Host(false));
    const auto slot  = Begin(*frameContext);
    for (uint32_t test = 0; test < 13; ++test) {
        auto  data   = graph->GetData();
        auto &buffer = data.buffers[2];
        auto &image  = data.images[0];
        switch (test) {
        case 0: buffer.initialized = true; break;
        case 1: buffer.initial = CopyBufferState::HOST_WRITE; break;
        case 2: buffer.final = CopyBufferState::COPY_SOURCE; break;
        case 3: ++buffer.size; break;
        case 4: buffer.transient->memory = MemoryType::CPU_ONLY; break;
        case 5: buffer.transient->usage = BufferUsageFlagBit::NONE; break;
        case 6: buffer.buffer = data.buffers[0].buffer; break;
        case 7: image.initialized = true; break;
        case 8: image.initial = ImageLayout::GENERAL; break;
        case 9: image.final = ImageLayout::TRANSFER_SRC; break;
        case 10: image.descriptor.memory = MemoryType::CPU_ONLY; break;
        case 11: image.descriptor.viewUsage = ImageViewUsageFlagBit::CUBE_MAP_COMPATIBLE; break;
        case 12: image.descriptor.usage |= ImageUsageFlagBit::DEPTH_STENCIL; break;
        }
        auto invalid = std::make_shared<const FrozenFrameGraph>(graph->GetId(), std::move(data));
        EXPECT_TRUE(std::holds_alternative<FrameError>(frameContext->Compile(slot, invalid))) << test;
    }
    EXPECT_EQ(Pool().GetStats().allocations, 0u);
    auto valid = Compile(*frameContext, slot, graph);
    ASSERT_TRUE(valid);
    valid.reset();
    EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(frameContext->Discard(slot)));
}

TEST_P(FrameTransient, SamePassBufferUsePreventsAliasing)
{
    auto                       source = Host(true), output = Host(false);
    std::array<std::byte, 256> fill;
    fill.fill(std::byte{93});
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(context->WriteHostBuffer(source, 0, fill)));
    FrameGraphBuilder builder;
    const auto        input  = Import(builder, source, true);
    const auto        result = Import(builder, output, false);
    const auto        first  = std::get<GraphBufferHandle>(builder.CreateTransient(BufferDesc()));
    const auto        second = std::get<GraphBufferHandle>(builder.CreateTransient(BufferDesc()));
    EXPECT_NE(first, second);
    builder.Copy({input, first, 0, 0, 256});
    builder.Copy({first, second, 0, 0, 256});
    builder.Copy({second, result, 0, 0, 256});
    builder.Export({result, 0, 256});
    auto graph = Freeze(builder);
    EXPECT_TRUE(std::holds_alternative<FrameError>(builder.CreateTransient(BufferDesc())));
    EXPECT_TRUE(std::holds_alternative<FrameError>(builder.CreateTransient(ImageDesc())));
    auto recording = Record(Compile(*frameContext, Begin(*frameContext), graph));
    ASSERT_TRUE(recording);
    EXPECT_EQ(Pool().GetStats().allocations, 2u);
    EXPECT_EQ(Pool().GetStats().reuses, 0u);
    ReadbackRequest rbReq = MakeBufferReadback(output, 256, 0, 1);
    ASSERT_TRUE(std::holds_alternative<SubmissionAccepted>(frameContext->Submit(recording, {}, std::span{&rbReq, 1})));
    Complete();
    const auto read = TakeReadbackBytes(*frameContext, 1);
    ASSERT_EQ(read.size(), 256u);
    for (uint32_t i = 0; i < 256; ++i)
        EXPECT_EQ(read[i], 93);
}

TEST_P(FrameTransient, BufferAliasUsesLiveIntervalsRatherThanDeclarationOrder)
{
    auto                       source = Host(true), output = Host(false);
    std::array<std::byte, 256> fill{};
    for (uint32_t i = 0; i < 3; ++i)
        std::memset(fill.data() + 64 * i, 31 + i, 64);
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(context->WriteHostBuffer(source, 0, fill)));
    FrameGraphBuilder                builder;
    const auto                       input = Import(builder, source, true), result = Import(builder, output, false);
    std::array<GraphBufferHandle, 3> logical;
    for (auto &handle : logical)
        handle = std::get<GraphBufferHandle>(builder.CreateTransient(BufferDesc()));
    const auto     dead    = std::get<GraphBufferHandle>(builder.CreateTransient(BufferDesc()));
    const uint32_t order[] = {2, 0, 1};
    for (uint32_t i = 0; i < 3; ++i) {
        builder.Copy({input, logical[order[i]], 64 * i, 0, 64});
        builder.Copy({logical[order[i]], result, 0, 64 * i, 64});
    }
    builder.Copy({input, dead, 0, 0, 64});
    builder.Export({result, 0, 192});
    const auto graph    = Freeze(builder);
    const auto analyzed = AnalyzeFrameGraph(*graph);
    ASSERT_TRUE(std::holds_alternative<FrameGraphAnalysis>(analyzed));
    const auto &analysis = std::get<FrameGraphAnalysis>(analyzed);
    EXPECT_EQ(analysis.bufferLifetimes[dead.index].first, UINT32_MAX);
    EXPECT_EQ(analysis.bufferLifetimes[logical[2].index].first, 0u);
    EXPECT_EQ(analysis.bufferLifetimes[logical[2].index].last, 1u);
    {
        const auto         resolved = ResolvedFor(graph->GetData());
        FrameTransientPool limited(*device, {1, 256});
        auto               backing = limited.Acquire(graph->GetData(), analysis, nullptr, &resolved);
        ASSERT_TRUE(std::holds_alternative<FrameResourceBindings>(backing));
        EXPECT_EQ(limited.GetStats().objects, 1u);
        EXPECT_EQ(limited.GetStats().aliases, 2u);
        EXPECT_TRUE(std::holds_alternative<FrameError>(limited.Acquire(graph->GetData(), analysis, nullptr, &resolved)));
        EXPECT_EQ(limited.GetStats().borrowed, 1u);
    }
    for (uint32_t workers : {1u, 3u}) {
        auto plan = Compile(*frameContext, Begin(*frameContext), graph);
        ASSERT_TRUE(plan);
        const auto &bindings = Bindings(*plan);
        EXPECT_FALSE(bindings.buffers[dead.index]);
        for (auto handle : logical) {
            EXPECT_EQ(bindings.bufferBacking[handle.index], logical[2].index);
            EXPECT_EQ(bindings.buffers[handle.index].Get(), bindings.buffers[logical[2].index].Get());
        }
        auto recording = Record(std::move(plan), workers > 1u);
        ASSERT_TRUE(recording);
        ReadbackRequest rbReq = MakeBufferReadback(output, 192, 0, workers);
        ASSERT_TRUE(std::holds_alternative<SubmissionAccepted>(frameContext->Submit(recording, {}, std::span{&rbReq, 1})));
        Complete();
        const auto read = TakeReadbackBytes(*frameContext, workers);
        ASSERT_EQ(read.size(), 192u);
        for (uint32_t i = 0; i < 192; ++i)
            EXPECT_EQ(read[i], 31 + i / 64);
    }
    EXPECT_EQ(Pool().GetStats().allocations, 1u);
    EXPECT_EQ(Pool().GetStats().aliases, 4u);
    EXPECT_EQ(Pool().GetStats().borrowed, 0u);
}

TEST_P(FrameTransient, BufferAndImageAliasesKeepMipContentsAndOneFinalTransition)
{
    auto                       source = Host(true), output = Host(false);
    std::array<std::byte, 256> fill{};
    std::memset(fill.data(), 17, 64);
    std::memset(fill.data() + 64, 83, 64);
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(context->WriteHostBuffer(source, 0, fill)));
    const auto graph = Graph(source, output, true);
    for (uint32_t frame = 0; frame < 3; ++frame) {
        auto plan = Compile(*frameContext, Begin(*frameContext), graph);
        ASSERT_TRUE(plan);
        const auto &bindings = Bindings(*plan);
        EXPECT_EQ(bindings.buffers[2].Get(), bindings.buffers[3].Get());
        EXPECT_EQ(bindings.images[0].Get(), bindings.images[1].Get());
        auto recording = Record(std::move(plan));
        ASSERT_TRUE(recording);
        ReadbackRequest rbReq = MakeBufferReadback(output, 128, 0, frame + 1);
        ASSERT_TRUE(std::holds_alternative<SubmissionAccepted>(frameContext->Submit(recording, {}, std::span{&rbReq, 1})));
        Complete();
        const auto read = TakeReadbackBytes(*frameContext, frame + 1);
        ASSERT_EQ(read.size(), 128u);
        for (uint32_t i = 0; i < 128; ++i)
            EXPECT_EQ(read[i], i < 64 ? 17 : 83);
    }
    EXPECT_EQ(Pool().GetStats().allocations, 2u);
    EXPECT_EQ(Pool().GetStats().aliases, 6u);
    EXPECT_EQ(Pool().GetStats().reuses, 4u);
}

TEST_P(FrameTransient, SameStateAliasWritesHaveNativeMemoryDependency)
{
    auto                       source = Host(true), output = Host(false);
    std::array<std::byte, 256> fill{};
    std::memset(fill.data(), 29, 64);
    std::memset(fill.data() + 64, 101, 64);
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(context->WriteHostBuffer(source, 0, fill)));
    FrameGraphBuilder builder;
    const auto        input = Import(builder, source, true), result = Import(builder, output, false);
    const auto        a = std::get<GraphBufferHandle>(builder.CreateTransient(BufferDesc()));
    const auto        b = std::get<GraphBufferHandle>(builder.CreateTransient(BufferDesc()));
    builder.Copy({input, a, 0, 0, 64, true});
    builder.Copy({input, b, 64, 0, 64});
    builder.Copy({b, result, 0, 0, 64});
    builder.Export({result, 0, 64});
    const auto                               graph = Freeze(builder);
    std::unique_ptr<BufferAliasBarrierProbe> probe;
    if (GetParam() != 2)
        probe = std::make_unique<BufferAliasBarrierProbe>(*static_cast<VulkanDevice *>(device));
    auto plan = Compile(*frameContext, Begin(*frameContext), graph);
    ASSERT_TRUE(plan);
    EXPECT_EQ(Bindings(*plan).buffers[a.index].Get(), Bindings(*plan).buffers[b.index].Get());
    if (GetParam() == 2) {
        const auto &task = static_cast<const D3D12CompiledFrame &>(*plan).encoder->tasks[1];
        ASSERT_EQ(task.beforeAliasing.size(), 1u);
        EXPECT_EQ(task.beforeAliasing[0].Transition.StateBefore, D3D12_RESOURCE_STATE_COPY_DEST);
        EXPECT_EQ(task.beforeAliasing[0].Transition.StateAfter, D3D12_RESOURCE_STATE_COMMON);
        ASSERT_EQ(task.before.size(), 1u);
        EXPECT_EQ(task.before[0].Transition.StateBefore, D3D12_RESOURCE_STATE_COMMON);
        EXPECT_EQ(task.before[0].Transition.StateAfter, D3D12_RESOURCE_STATE_COPY_DEST);
    }
    auto recording = Record(std::move(plan));
    ASSERT_TRUE(recording);
    if (probe)
        EXPECT_GT(probe->writeDependencies, 0u);
    ReadbackRequest rbReq = MakeBufferReadback(output, 64, 0, 1);
    ASSERT_TRUE(std::holds_alternative<SubmissionAccepted>(frameContext->Submit(recording, {}, std::span{&rbReq, 1})));
    Complete();
    const auto read = TakeReadbackBytes(*frameContext, 1);
    ASSERT_EQ(read.size(), 64u);
    for (uint32_t i = 0; i < 64; ++i)
        EXPECT_EQ(read[i], 101);
}

TEST_P(FrameTransientRaster, ColorAndDepthAliasPreserveScopesAndParallelDrawResults)
{
    auto output = Host(false, 512);
    auto red = ShaderOf(false), green = ShaderOf(true);
    ASSERT_TRUE(red.IsValid() && green.IsValid());
    FrameGraphBuilder               builder;
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(RegisterGraphShader(builder, *context, red)));
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(RegisterGraphShader(builder, *context, green)));
    const auto                      result = Import(builder, output, false);
    std::array<GraphImageHandle, 2> colors, depths;
    for (uint32_t i = 0; i < 2; ++i) {
        auto desc = ImageDesc();
        desc.usage |= ImageUsageFlagBit::RENDER_TARGET;
        colors[i]   = std::get<GraphImageHandle>(builder.CreateTransient(desc));
        desc.format = PixelFormat::D32;
        desc.usage  = ImageUsageFlagBit::DEPTH_STENCIL;
        depths[i]   = std::get<GraphImageHandle>(builder.CreateTransient(desc));
        FrameRasterPass pass;
        pass.color = colors[i];
        pass.depth = RasterDepthAttachment{depths[i]};
        RasterDraw draw;
        draw.shader  = i ? green : red;
        draw.command = {3, 1, 0, 0};
        draw.depth   = {true, true, CompareOp::LESS_OR_EQUAL};
        pass.draws.assign(70, draw);
        builder.Raster(pass);
        pass.load = pass.depth->load = LoadOp::LOAD;
        pass.draws.resize(1);
        builder.Raster(pass);
        BufferImageCopy region;
        region.imageExtent  = {8, 8, 1};
        region.subRange     = {0, 0, 1, AspectFlagBit::COLOR_BIT};
        region.bufferOffset = 256 * i;
        builder.Copy({result, colors[i], region, ImageCopyDirection::IMAGE_TO_BUFFER});
    }
    builder.Export({result, 0, 512});
    const auto graph = Freeze(builder);
    for (uint32_t workers : {1u, 3u}) {
        auto plan = Compile(*frameContext, Begin(*frameContext), graph);
        ASSERT_TRUE(plan);
        EXPECT_EQ(Bindings(*plan).images[colors[0].index].Get(), Bindings(*plan).images[colors[1].index].Get());
        EXPECT_EQ(Bindings(*plan).images[depths[0].index].Get(), Bindings(*plan).images[depths[1].index].Get());
        if (GetParam() != 2) {
            const auto &passes   = static_cast<const VulkanCompiledFrame &>(*plan).rasterPasses;
            const bool  canMerge = GetParam() == 1 || device->GetCapability().supportsDynamicRenderingLocalRead;
            ASSERT_EQ(passes.size(), 4u);
            EXPECT_NE(passes[0].nativeScope, passes[2].nativeScope);
            EXPECT_EQ(passes[0].nativeScope == passes[1].nativeScope, canMerge);
        }
        auto recording = Record(std::move(plan), workers > 1u);
        ASSERT_TRUE(recording);
        ReadbackRequest rbReq = MakeBufferReadback(output, 512, 0, workers);
        ASSERT_TRUE(std::holds_alternative<SubmissionAccepted>(frameContext->Submit(recording, {}, std::span{&rbReq, 1})));
        Complete();
        const auto read = TakeReadbackBytes(*frameContext, workers);
        ASSERT_EQ(read.size(), 512u);
        for (uint32_t i = 0; i < 512; ++i)
            EXPECT_EQ(read[i], i % 4 == 3 || i % 4 == (i < 256 ? 0 : 1) ? 255 : 0);
    }
    EXPECT_EQ(Pool().GetStats().allocations, 2u);
    EXPECT_EQ(Pool().GetStats().aliases, 4u);
}

TEST_P(FrameTransientRaster, DiscardedAttachmentWritesStillParticipateInAliasSynchronization)
{
    auto              output = Host(false);
    FrameGraphBuilder builder;
    const auto        result = Import(builder, output, false);
    for (uint32_t i = 0; i < 2; ++i) {
        auto desc = ImageDesc();
        desc.usage |= ImageUsageFlagBit::RENDER_TARGET;
        const auto color      = std::get<GraphImageHandle>(builder.CreateTransient(desc));
        desc.format           = PixelFormat::D32;
        desc.usage            = ImageUsageFlagBit::DEPTH_STENCIL;
        const auto      depth = std::get<GraphImageHandle>(builder.CreateTransient(desc));
        FrameRasterPass pass;
        pass.color = color;
        pass.clear = ClearValue{0.f, 1.f, 0.f, 1.f};
        pass.depth = RasterDepthAttachment{depth};
        if (!i) {
            pass.store = pass.depth->store = StoreOp::DONT_CARE;
            pass.sideEffect                = true;
        }
        builder.Raster(pass);
        if (i) {
            BufferImageCopy region;
            region.imageExtent = {8, 8, 1};
            region.subRange    = {0, 0, 1, AspectFlagBit::COLOR_BIT};
            builder.Copy({result, color, region, ImageCopyDirection::IMAGE_TO_BUFFER});
        }
    }
    builder.Export({result, 0, 256});
    auto plan = Compile(*frameContext, Begin(*frameContext), Freeze(builder));
    ASSERT_TRUE(plan);
    EXPECT_EQ(Pool().GetStats().allocations, 2u);
    EXPECT_EQ(Pool().GetStats().aliases, 2u);
    auto recording = Record(std::move(plan));
    ASSERT_TRUE(recording);
    ReadbackRequest rbReq = MakeBufferReadback(output, 256, 0, 1);
    ASSERT_TRUE(std::holds_alternative<SubmissionAccepted>(frameContext->Submit(recording, {}, std::span{&rbReq, 1})));
    Complete();
    const auto read = TakeReadbackBytes(*frameContext, 1);
    ASSERT_EQ(read.size(), 256u);
    for (uint32_t i = 0; i < 256; ++i)
        EXPECT_EQ(read[i], i % 4 == 1 || i % 4 == 3 ? 255 : 0);
}

TEST_P(FrameTransientRaster, ImageExportsAndOverlappingReadsPreventAliasing)
{
    for (bool exported : {false, true}) {
        FrameGraphBuilder builder;
        const auto        input = Import(builder, Host(true), true), result = Import(builder, Host(false, 512), false);
        const auto        a = std::get<GraphImageHandle>(builder.CreateTransient(ImageDesc()));
        const auto        b = std::get<GraphImageHandle>(builder.CreateTransient(ImageDesc()));
        BufferImageCopy   region;
        region.imageExtent = {8, 8, 1};
        region.subRange    = {0, 0, 1, AspectFlagBit::COLOR_BIT};
        builder.Copy({input, a, region});
        if (!exported)
            builder.Copy({input, b, region});
        builder.Copy({result, a, region, ImageCopyDirection::IMAGE_TO_BUFFER});
        if (exported) {
            builder.Export(a);
            builder.Copy({input, b, region});
        }
        region.bufferOffset = 256;
        builder.Copy({result, b, region, ImageCopyDirection::IMAGE_TO_BUFFER});
        builder.Export({result, 0, 512});
        const auto graph    = Freeze(builder);
        const auto analyzed = AnalyzeFrameGraph(*graph);
        ASSERT_TRUE(std::holds_alternative<FrameGraphAnalysis>(analyzed));
        if (exported)
            EXPECT_EQ(std::get<FrameGraphAnalysis>(analyzed).imageLifetimes[a.index].last, graph->GetData().passes.size());
        const auto slot = Begin(*frameContext);
        auto       plan = Compile(*frameContext, slot, graph);
        ASSERT_TRUE(plan);
        EXPECT_NE(Bindings(*plan).images[a.index].Get(), Bindings(*plan).images[b.index].Get());
        plan.reset();
        EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(frameContext->Discard(slot)));
    }
    EXPECT_EQ(Pool().GetStats().aliases, 0u);
}

TEST_P(FrameTransient, NewLogicalOwnerCannotReadPreviousBufferBytesOrImageMip)
{
    const auto valid = Graph(Host(true), Host(false), true);
    const auto slot  = Begin(*frameContext);
    for (bool image : {false, true}) {
        auto data = valid->GetData();
        if (image) {
            std::get<BufferImageCopyPass>(data.passes[1]).region.subRange.baseLayer = 0;
            std::get<BufferImageCopyPass>(data.passes[2]).region.subRange.baseLayer = 0;
            auto &read                                                              = std::get<BufferImageCopyPass>(data.passes[5]);
            read.region.subRange.baseLayer                                          = 0;
        } else {
            auto &read               = std::get<BufferImageCopyPass>(data.passes[4]);
            read.region.bufferOffset = 64;
        }
        auto invalid = std::make_shared<const FrozenFrameGraph>(valid->GetId(), std::move(data));
        EXPECT_TRUE(std::holds_alternative<FrameError>(frameContext->Compile(slot, invalid)));
    }
    EXPECT_EQ(Pool().GetStats().allocations, 0u);
    auto plan = Compile(*frameContext, slot, valid);
    ASSERT_TRUE(plan);
    EXPECT_EQ(Pool().GetStats().aliases, 2u);
    plan.reset();
    EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(frameContext->Discard(slot)));
}

TEST_P(FrameTransient, BufferExportsAndIncompatibleStoragePreventAliasing)
{
    for (uint32_t variant = 0; variant < 3; ++variant) {
        FrameGraphBuilder builder;
        const auto        input = Import(builder, Host(true), true), result = Import(builder, Host(false), false);
        const auto        a    = std::get<GraphBufferHandle>(builder.CreateTransient(BufferDesc()));
        auto              desc = BufferDesc();
        if (variant == 1)
            desc.size *= 2;
        if (variant == 2)
            desc.usage |= BufferUsageFlagBit::VERTEX;
        const auto b = std::get<GraphBufferHandle>(builder.CreateTransient(desc));
        builder.Copy({input, a, 0, 0, 64});
        builder.Copy({a, result, 0, 0, 64});
        builder.Copy({input, b, 0, 0, 64});
        builder.Copy({b, result, 0, 64, 64});
        builder.Export({result, 0, 128});
        if (!variant)
            builder.Export({a, 0, 64});
        const auto slot = Begin(*frameContext);
        auto       plan = Compile(*frameContext, slot, Freeze(builder));
        ASSERT_TRUE(plan);
        EXPECT_NE(Bindings(*plan).buffers[a.index].Get(), Bindings(*plan).buffers[b.index].Get());
        plan.reset();
        EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(frameContext->Discard(slot)));
    }
    EXPECT_EQ(Pool().GetStats().aliases, 0u);
}

TEST_P(FrameTransientRaster, CrossFormatHeapAliasingSavesMemoryAndPassesValidationSerialAndParallel)
{
    ASSERT_TRUE(context->GetCapabilities().supportsTransientHeapAliasing);
    const auto computeShader = CompileGpuComputeShader(*context, kGpuComputeImageSource, "CSMain");
    const auto sampleShader  = CompileGpuGraphicsShader(*context, kGpuSampleSource, "VSMain", "PSMain");
    const auto sampler       = CreateBackendSampler(*context);
    ASSERT_TRUE(computeShader.IsValid() && sampleShader.IsValid() && sampler.IsValid());
    const auto sampleRefl = context->GetShaderReflection(sampleShader);
    ASSERT_TRUE(sampleRefl);

    const auto pollOne = [&]() -> FrameCompletion {
        std::array<FrameCompletion, 1> completed;
        const auto                     start    = std::chrono::steady_clock::now();
        const auto                     deadline = start + 5s;
        while (std::chrono::steady_clock::now() < deadline) {
            if (frameContext->PollCompleted(completed))
                return completed[0];
            gputest::PollWait(start);
        }
        ADD_FAILURE() << "Completion timed out";
        return {};
    };

    const auto buildGraph = [&](BufferHandle readback) {
        FrameGraphBuilder builder;
        EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(RegisterGraphShader(builder, *context, computeShader)));
        EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(RegisterGraphShader(builder, *context, sampleShader)));
        EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(RegisterGraphSampler(builder, *context, sampler)));
        const auto rb = Import(builder, readback, false);

        // 4 disjoint-lifetime different-format/extent RT_DS images (logical sum = 10 MiB, peak = 4 MiB).
        // Image A: RGBA16_SFLOAT 512x512 (2 MiB) -> Raster clear (1,0,0,1) -> sampled into tiny output (WAR shader read!).
        Image::Descriptor descA;
        descA.format = PixelFormat::RGBA16_SFLOAT;
        descA.extent = {512, 512, 1};
        descA.usage  = ImageUsageFlagBit::RENDER_TARGET | ImageUsageFlagBit::SAMPLED;
        const auto imgA = std::get<GraphImageHandle>(builder.CreateTransient(descA));

        Image::Descriptor descSmall;
        descSmall.format = PixelFormat::RGBA8_UNORM;
        descSmall.extent = {8, 8, 1};
        descSmall.usage  = ImageUsageFlagBit::RENDER_TARGET | ImageUsageFlagBit::TRANSFER_SRC;
        const auto imgSmall = std::get<GraphImageHandle>(builder.CreateTransient(descSmall));

        FrameRasterPass passA;
        passA.color = imgA;
        passA.load  = LoadOp::CLEAR;
        passA.clear = ClearValue{1.f, 0.f, 0.f, 1.f};
        EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(builder.Raster(std::move(passA))));

        FrameRasterPass passSampleA;
        passSampleA.color = imgSmall;
        passSampleA.load  = LoadOp::CLEAR;
        RasterDraw sampleDraw;
        sampleDraw.shader  = sampleShader;
        sampleDraw.command = {3, 1, 0, 0};
        RasterBindingDraft sampleBindings;
        sampleBindings.images.push_back({0, 0, imgA, {}});
        sampleBindings.samplers.push_back({0, 1, sampler});
        EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(SetRasterBindings(sampleDraw, *sampleRefl, std::move(sampleBindings))));
        passSampleA.draws.push_back(std::move(sampleDraw));
        EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(builder.Raster(std::move(passSampleA))));

        BufferImageCopy copyA{};
        copyA.bufferOffset    = 0;
        copyA.imageExtent     = {1, 1, 1};
        copyA.subRange.layers = 1;
        EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(
            builder.Copy(BufferImageCopyPass{rb, imgSmall, copyA, ImageCopyDirection::IMAGE_TO_BUFFER})));

        // Image B: RGBA8_UNORM 1024x1024 (4 MiB) with RENDER_TARGET | STORAGE | TRANSFER_SRC, first-written by Compute UAV!
        // Exercises WAR (shader-read on A -> aliased UAV write on B) and DX12 RT/DS DiscardResource before UAV write.
        Image::Descriptor descB;
        descB.format = PixelFormat::RGBA8_UNORM;
        descB.extent = {1024, 1024, 1};
        descB.usage  = ImageUsageFlagBit::RENDER_TARGET | ImageUsageFlagBit::STORAGE | ImageUsageFlagBit::TRANSFER_SRC;
        const auto imgB = std::get<GraphImageHandle>(builder.CreateTransient(descB));

        FrameComputePass passB;
        passB.shader   = computeShader;
        passB.dispatch = CmdDispatch{4, 4, 1};
        ComputeBindingDraft cb;
        cb.images.push_back({0, 0, imgB, {}, FrameAccessMode::WRITE});
        EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(SetComputeBindings(passB, std::move(cb))));
        EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(builder.Compute(std::move(passB))));

        BufferImageCopy copyB{};
        copyB.bufferOffset    = 512;
        copyB.imageExtent     = {1, 1, 1};
        copyB.subRange.layers = 1;
        EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(
            builder.Copy(BufferImageCopyPass{rb, imgB, copyB, ImageCopyDirection::IMAGE_TO_BUFFER})));

        // Image C: RG16_SFLOAT 1024x512 (2 MiB) -> Raster clear (0.5, 0.25, 0, 1) -> copy to readback.
        Image::Descriptor descC;
        descC.format = PixelFormat::RG16_SFLOAT;
        descC.extent = {1024, 512, 1};
        descC.usage  = ImageUsageFlagBit::RENDER_TARGET | ImageUsageFlagBit::TRANSFER_SRC;
        const auto imgC = std::get<GraphImageHandle>(builder.CreateTransient(descC));

        FrameRasterPass passC;
        passC.color = imgC;
        passC.load  = LoadOp::CLEAR;
        passC.clear = ClearValue{0.5f, 0.25f, 0.f, 1.f};
        EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(builder.Raster(std::move(passC))));

        BufferImageCopy copyC{};
        copyC.bufferOffset    = 1024;
        copyC.imageExtent     = {1, 1, 1};
        copyC.subRange.layers = 1;
        EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(
            builder.Copy(BufferImageCopyPass{rb, imgC, copyC, ImageCopyDirection::IMAGE_TO_BUFFER})));

        // Image D: RGBA8_UNORM 512x1024 (2 MiB) with D32 depth -> Raster clear blue (0,0,1,1) -> copy to readback.
        Image::Descriptor descD;
        descD.format = PixelFormat::RGBA8_UNORM;
        descD.extent = {512, 1024, 1};
        descD.usage  = ImageUsageFlagBit::RENDER_TARGET | ImageUsageFlagBit::TRANSFER_SRC;
        const auto imgD = std::get<GraphImageHandle>(builder.CreateTransient(descD));

        Image::Descriptor descDepth;
        descDepth.format = PixelFormat::D32;
        descDepth.extent = {512, 1024, 1};
        descDepth.usage  = ImageUsageFlagBit::DEPTH_STENCIL;
        const auto imgDepth = std::get<GraphImageHandle>(builder.CreateTransient(descDepth));

        FrameRasterPass passD;
        passD.color = imgD;
        passD.load  = LoadOp::CLEAR;
        passD.clear = ClearValue{0.f, 0.f, 1.f, 1.f};
        passD.depth = RasterDepthAttachment{imgDepth};
        EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(builder.Raster(std::move(passD))));

        BufferImageCopy copyD{};
        copyD.bufferOffset    = 1536;
        copyD.imageExtent     = {1, 1, 1};
        copyD.subRange.layers = 1;
        EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(
            builder.Copy(BufferImageCopyPass{rb, imgD, copyD, ImageCopyDirection::IMAGE_TO_BUFFER})));

        EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(builder.Export({rb, 0, 4})));
        EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(builder.Export({rb, 512, 4})));
        EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(builder.Export({rb, 1024, 4})));
        EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(builder.Export({rb, 1536, 4})));
        return Freeze(builder);
    };

    const auto checkReadback = [](const std::vector<uint8_t> &px) {
        ASSERT_EQ(px.size(), 2048u);
        // imgSmall sampled imgA (red)
        EXPECT_EQ(px[0], 255u);
        EXPECT_EQ(px[1], 0u);
        EXPECT_EQ(px[2], 0u);
        EXPECT_EQ(px[3], 255u);
        // imgB written by compute (green)
        EXPECT_EQ(px[512], 0u);
        EXPECT_EQ(px[513], 255u);
        EXPECT_EQ(px[514], 0u);
        EXPECT_EQ(px[515], 255u);
        // imgD cleared blue
        EXPECT_EQ(px[1536], 0u);
        EXPECT_EQ(px[1537], 0u);
        EXPECT_EQ(px[1538], 255u);
        EXPECT_EQ(px[1539], 255u);
    };

    // 1. OBJECT mode baseline: zero heap blocks/aliases.
    ASSERT_TRUE(context->SetTransientAliasingMode(TransientAliasingMode::OBJECT));
    EXPECT_EQ(context->GetTransientAliasingMode(), TransientAliasingMode::OBJECT);
    {
        auto            rb        = Host(false, 2048);
        auto            graph     = buildGraph(rb);
        auto            recording = Record(Compile(*frameContext, Begin(*frameContext), graph));
        ASSERT_TRUE(recording);
        ReadbackRequest rbReq = MakeBufferReadback(rb, 2048, 0, 1);
        ASSERT_TRUE(std::holds_alternative<SubmissionAccepted>(frameContext->Submit(recording, {}, std::span{&rbReq, 1})));
        const auto done = pollOne();
        ASSERT_EQ(done.status, FrameCompletionStatus::COMPLETE);
        EXPECT_EQ(done.telemetry.aliasingMode, TransientAliasingMode::OBJECT);
        EXPECT_EQ(done.telemetry.transientHeapBlocks, 0u);
        EXPECT_EQ(done.telemetry.transientHeapAliases, 0u);
        EXPECT_GE(done.telemetry.transientLogicalBytes, 10ull * 1024 * 1024);
        EXPECT_EQ(done.telemetry.transientPhysicalBytes, done.telemetry.transientLogicalBytes);
        checkReadback(TakeReadbackBytes(*frameContext, 1));
    }

    // 2. HEAP mode under serial (workers=1) and parallel (workers=3), plus steady-state reuse & in-flight isolation.
    ASSERT_TRUE(context->SetTransientAliasingMode(TransientAliasingMode::HEAP));
    EXPECT_EQ(context->GetTransientAliasingMode(), TransientAliasingMode::HEAP);
    for (const uint32_t workers : {1u, 3u}) {
        SCOPED_TRACE(workers);
        auto rb0 = Host(false, 2048);
        auto rb1 = Host(false, 2048);
        auto g0  = buildGraph(rb0);
        auto g1  = buildGraph(rb1);

        // Two consecutive frames in flight simultaneously -> distinct heap blocks while in flight, both valid.
        auto rec0 = Record(Compile(*frameContext, Begin(*frameContext), g0), workers > 1u);
        ASSERT_TRUE(rec0);
        ReadbackRequest req0 = MakeBufferReadback(rb0, 2048, 0, 10);
        ASSERT_TRUE(std::holds_alternative<SubmissionAccepted>(frameContext->Submit(rec0, {}, std::span{&req0, 1})));
        auto rec1 = Record(Compile(*frameContext, Begin(*frameContext), g1), workers > 1u);
        ASSERT_TRUE(rec1);
        ReadbackRequest req1 = MakeBufferReadback(rb1, 2048, 0, 11);
        ASSERT_TRUE(std::holds_alternative<SubmissionAccepted>(frameContext->Submit(rec1, {}, std::span{&req1, 1})));
        const auto done0 = pollOne();
        const auto done1 = pollOne();
        ASSERT_EQ(done0.status, FrameCompletionStatus::COMPLETE);
        ASSERT_EQ(done1.status, FrameCompletionStatus::COMPLETE);
        EXPECT_EQ(done0.telemetry.aliasingMode, TransientAliasingMode::HEAP);
        EXPECT_GE(done0.telemetry.transientHeapBlocks, 1u);
        EXPECT_GE(done0.telemetry.transientHeapAliases, 2u);
        EXPECT_LT(done0.telemetry.transientPhysicalBytes, done0.telemetry.transientLogicalBytes);
        const auto rbs = frameContext->ConsumeReadbacks();
        ASSERT_EQ(rbs.size(), 2u);
        for (const auto &item : rbs) {
            ASSERT_TRUE(item.succeeded);
            checkReadback(item.payload);
        }

        // 3rd steady-state frame reuses pooled heap blocks and placed resources (framebufferHits > 0 on RenderPass2).
        const uint64_t  heapAllocsBefore = Pool().GetStats().heapAllocations;
        auto            rec2             = Record(Compile(*frameContext, Begin(*frameContext), g0), workers > 1u);
        ASSERT_TRUE(rec2);
        ReadbackRequest req2 = MakeBufferReadback(rb0, 2048, 0, 12);
        ASSERT_TRUE(std::holds_alternative<SubmissionAccepted>(frameContext->Submit(rec2, {}, std::span{&req2, 1})));
        const auto done2 = pollOne();
        ASSERT_EQ(done2.status, FrameCompletionStatus::COMPLETE);
        EXPECT_EQ(Pool().GetStats().heapAllocations, heapAllocsBefore);
        if (GetParam() == 1) {
            EXPECT_GT(done2.telemetry.framebufferHits, 0u);
        }
        checkReadback(TakeReadbackBytes(*frameContext, 12));
    }

    // 3. Hot-switch back to OBJECT mode at runtime and verify clean execution.
    ASSERT_TRUE(context->SetTransientAliasingMode(TransientAliasingMode::OBJECT));
    {
        auto            rb        = Host(false, 2048);
        auto            recording = Record(Compile(*frameContext, Begin(*frameContext), buildGraph(rb)));
        ASSERT_TRUE(recording);
        ReadbackRequest req = MakeBufferReadback(rb, 2048, 0, 20);
        ASSERT_TRUE(std::holds_alternative<SubmissionAccepted>(frameContext->Submit(recording, {}, std::span{&req, 1})));
        const auto done = pollOne();
        ASSERT_EQ(done.status, FrameCompletionStatus::COMPLETE);
        EXPECT_EQ(done.telemetry.aliasingMode, TransientAliasingMode::OBJECT);
        EXPECT_EQ(done.telemetry.transientHeapBlocks, 0u);
        checkReadback(TakeReadbackBytes(*frameContext, 20));
    }
}

INSTANTIATE_TEST_SUITE_P(NativeCompilers, FrameTransient, testing::Values(0u, 2u));
INSTANTIATE_TEST_SUITE_P(NativeCompilers, FrameTransientRaster, testing::Values(0u, 1u, 2u));
