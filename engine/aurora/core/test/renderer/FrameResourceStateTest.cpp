//
// Created on 2026/10/16.
//

#include "GpuTestSupport.h"

#include "BackendHandleOwner.h"
#include "graph/FrameComposer.h"
#include "graph/FrameGraphBuilder.h"
#include <D3D12Device.h>
#include <aurora/backend/IRenderBackend.h>
#include <common/FrameContext.h>
#include <d3d12sdklayers.h>

namespace {
    struct LedgerFaults {
        explicit LedgerFaults(Device &device)
        {
            if (device.GetAPI() == API::VULKAN) {
                vk      = &const_cast<VulkanDeviceFunctions &>(static_cast<VulkanDevice &>(device).GetDeviceFn());
                savedVk = *vk;
            } else {
                dx      = &const_cast<D3D12Functions &>(static_cast<D3D12Device &>(device).GetFunctions());
                savedDx = *dx;
            }
        }
        ~LedgerFaults()
        {
            Restore();
        }
        void Restore()
        {
            if (vk)
                *vk = savedVk;
            if (dx)
                *dx = savedDx;
        }
        void EncodeFailure()
        {
            if (vk)
                vk->vkEndCommandBuffer = [](VkCommandBuffer) -> VkResult { return VK_ERROR_OUT_OF_HOST_MEMORY; };
            if (dx)
                dx->closeList = [](ID3D12GraphicsCommandList *) -> HRESULT { return E_OUTOFMEMORY; };
        }
        void DeviceLostSubmit()
        {
            if (vk)
                vk->vkQueueSubmit2 = [](VkQueue, uint32_t, const VkSubmitInfo2 *, VkFence) -> VkResult { return VK_ERROR_DEVICE_LOST; };
            if (dx)
                dx->signal = [](ID3D12CommandQueue *, ID3D12Fence *, UINT64) -> HRESULT { return DXGI_ERROR_DEVICE_REMOVED; };
        }
        void QueryFailure()
        {
            if (vk)
                vk->vkGetFenceStatus = [](VkDevice, VkFence) -> VkResult { return VK_ERROR_DEVICE_LOST; };
            if (dx)
                dx->completed = [](ID3D12Fence *) -> UINT64 { return UINT64_MAX; };
        }
        VulkanDeviceFunctions *vk = nullptr;
        VulkanDeviceFunctions  savedVk{};
        D3D12Functions        *dx = nullptr;
        D3D12Functions         savedDx;
    };

    class ResourceStates : public testing::TestWithParam<uint32_t> {
    protected:
        void SetUp() override
        {
            device = gputest::AcquireSharedDevice(GetParam() == 2 ? API::DX12 : API::VULKAN, GetParam() != 1);
            ASSERT_TRUE(device);
            if (GetParam() == 2) {
                ASSERT_TRUE(SUCCEEDED(static_cast<D3D12Device *>(device)->GetNativeHandle()->QueryInterface(IID_PPV_ARGS(&debug))));
                debug->ClearStoredMessages();
            }
            fcInfo.inflightFrames   = 2;
            fcInfo.trackedResources = 2;
            context = CreateTestBackend(*device, info);
            ASSERT_TRUE(context);
            frameContext = CreateTestFrameContext(*context, fcInfo);
            ASSERT_TRUE(frameContext);
            anchor    = std::make_shared<BackendLifetimeAnchor>(context.get());
            framePool = CreateTestWorkerPool(2);
            ASSERT_TRUE(framePool);
            buffer    = BufferOf(MemoryType::GPU_ONLY);
            image.descriptor.format = PixelFormat::RGBA8_UNORM;
            image.descriptor.extent = {4, 4, 1};
            image.descriptor.usage  = ImageUsageFlagBit::TRANSFER_SRC | ImageUsageFlagBit::TRANSFER_DST;
            image.image             = CreateBackendImage(*context, image.descriptor);
            ASSERT_TRUE(buffer.IsValid() && image.image.IsValid());
            ASSERT_TRUE(Ok(frameContext->TrackBuffer(buffer, CopyBufferState::COMMON)));
            ASSERT_TRUE(Ok(frameContext->TrackImage(image.image, ImageLayout::UNDEFINED)));
        }
        void TearDown() override
        {
            if (anchor)
                anchor->Detach();
            anchor.reset();
            ResetTestFrameContext(frameContext);
            if (context)
                context->WaitIdle();
            context.reset();
            framePool.reset();
            readbacks = {};
            buffer    = {};
            image     = {};
            debug.Reset();
            gputest::ReleaseSharedDevice(device);
            device = nullptr;
        }
        static bool Ok(const FrameOperationResult &result)
        {
            return std::holds_alternative<FrameOperationComplete>(result);
        }
        BufferHandle BufferOf(MemoryType memory)
        {
            return CreateBackendBuffer(*context, 64, BufferUsageFlagBit::TRANSFER_SRC | BufferUsageFlagBit::TRANSFER_DST | BufferUsageFlagBit::VERTEX,
                                       memory);
        }
        TrackedBufferStateSnapshot BufferState(BufferHandle handle)
        {
            auto  result = frameContext->GetBufferState(handle);
            auto *value  = std::get_if<TrackedBufferStateSnapshot>(&result);
            EXPECT_TRUE(value);
            return value ? *value : TrackedBufferStateSnapshot{};
        }
        TrackedImageStateSnapshot ImageState(ImageHandle handle)
        {
            auto  result = frameContext->GetImageState(handle);
            auto *value  = std::get_if<TrackedImageStateSnapshot>(&result);
            EXPECT_TRUE(value);
            return value ? *value : TrackedImageStateSnapshot{};
        }
        void Initial()
        {
            const auto b = BufferState(buffer);
            const auto i = ImageState(image.image);
            EXPECT_EQ(b.accepted, CopyBufferState::COMMON);
            EXPECT_EQ(i.accepted, ImageBoundaryState{ImageLayout::UNDEFINED});
            EXPECT_EQ(b.completed, b.accepted);
            EXPECT_EQ(i.completed, i.accepted);
            EXPECT_EQ(b.acceptedSerial, 0u);
            EXPECT_EQ(i.acceptedSerial, 0u);
        }
        BackendFrameSlot Begin()
        {
            auto  result = frameContext->BeginSlot();
            auto *slot   = std::get_if<BackendFrameSlot>(&result);
            EXPECT_TRUE(slot);
            return slot ? *slot : BackendFrameSlot{};
        }
        std::shared_ptr<const FrozenFrameGraph> Freeze(FrameGraphBuilder &builder)
        {
            auto  result = builder.Freeze();
            auto *graph  = std::get_if<std::shared_ptr<const FrozenFrameGraph>>(&result);
            EXPECT_TRUE(graph);
            return graph ? *graph : nullptr;
        }
        std::shared_ptr<const FrozenFrameGraph> Graph(bool read = false)
        {
            FrameGraphBuilder builder;
            const auto        b  = BufferState(buffer);
            const auto        i  = ImageState(image.image);
            const auto        bh = std::get<GraphBufferHandle>(
                ImportBackendBuffer(builder, *context, buffer, b.accepted, read ? CopyBufferState::COMMON : CopyBufferState::RASTER_READ, read));
            auto imported        = image;
            imported.initial     = i.accepted;
            imported.final       = read ? ImageLayout::GENERAL : ImageLayout::TRANSFER_SRC;
            imported.initialized = read;
            const auto ih        = std::get<GraphImageHandle>(builder.Import(imported));
            for (uint32_t index = 0; index < 2; ++index) {
                auto host = BufferOf(read && GetParam() == 2 ? MemoryType::GPU_TO_CPU : MemoryType::CPU_ONLY);
                EXPECT_TRUE(host.IsValid());
                if (!read) {
                    std::array<std::byte, 64> fill;
                    fill.fill(static_cast<std::byte>(0x39 + index));
                    EXPECT_TRUE(Ok(context->WriteHostBuffer(host, 0, fill)));
                } else {
                    readbacks[index] = host;
                }
                const auto state = read ? CopyBufferState::HOST_READ : CopyBufferState::HOST_WRITE;
                const auto hh    = std::get<GraphBufferHandle>(ImportBackendBuffer(builder, *context, host, state, state, !read));
                if (index == 0) {
                    EXPECT_TRUE(Ok(builder.Copy({read ? bh : hh, read ? hh : bh, 0, 0, 64, true})));
                } else {
                    BufferImageCopy region;
                    region.subRange    = {0, 0, 1, AspectFlagBit::COLOR_BIT};
                    region.imageExtent = {4, 4, 1};
                    EXPECT_TRUE(
                        Ok(builder.Copy({hh, ih, region, read ? ImageCopyDirection::IMAGE_TO_BUFFER : ImageCopyDirection::BUFFER_TO_IMAGE, true})));
                }
            }
            return Freeze(builder);
        }
        std::unique_ptr<BackendCompiledFrame> Compile(BackendFrameSlot slot, std::shared_ptr<const FrozenFrameGraph> graph)
        {
            auto  result = frameContext->Compile(slot, std::move(graph));
            auto *plan   = std::get_if<std::unique_ptr<BackendCompiledFrame>>(&result);
            if (!plan) {
                ADD_FAILURE() << "Compile failed: " << (std::get_if<FrameError>(&result) ? std::get<FrameError>(result).message : "no work");
                return {};
            }
            return std::move(*plan);
        }
        FrameCollectResult Collect(const EncodingTicket &ticket)
        {
            const auto start    = std::chrono::steady_clock::now();
            const auto deadline = start + 5s;
            while (std::chrono::steady_clock::now() < deadline) {
                auto result = frameContext->TryCollect(ticket);
                if (!std::holds_alternative<FramePending>(result))
                    return result;
                gputest::PollWait(start);
            }
            ADD_FAILURE() << "Encoding timed out";
            return FrameError{FrameErrorCode::INVALID_STATE};
        }
        std::unique_ptr<RecordedFrame> Record(std::unique_ptr<BackendCompiledFrame> plan)
        {
            auto  result = frameContext->Dispatch(plan, WorkerPoolView(framePool));
            auto *ticket = std::get_if<EncodingTicket>(&result);
            EXPECT_TRUE(ticket);
            if (!ticket)
                return {};
            auto  collected = Collect(*ticket);
            auto *recorded  = std::get_if<std::unique_ptr<RecordedFrame>>(&collected);
            EXPECT_TRUE(recorded);
            return recorded ? std::move(*recorded) : nullptr;
        }
        SubmissionToken Submit(std::unique_ptr<RecordedFrame> recorded, std::span<const ReadbackRequest> rbs = {})
        {
            auto  result   = frameContext->Submit(recorded, {}, rbs);
            auto *accepted = std::get_if<SubmissionAccepted>(&result);
            EXPECT_TRUE(accepted);
            return accepted ? accepted->token : SubmissionToken{};
        }
        FrameCompletion CompleteOne()
        {
            frameContext->WaitIdle();
            std::array<FrameCompletion, 1> result;
            EXPECT_EQ(frameContext->PollCompleted(result), 1u);
            EXPECT_EQ(result[0].status, FrameCompletionStatus::COMPLETE);
            return result[0];
        }
        Device                                *device = nullptr;
        RenderBackendInit                      info;
        FrameContextInit                       fcInfo;
        std::unique_ptr<IRenderBackend>        context;
        std::unique_ptr<IFrameContext>         frameContext;
        std::shared_ptr<BackendLifetimeAnchor> anchor;
        std::unique_ptr<TestRenderWorkerPool>  framePool;
        BufferHandle                        buffer;
        FrameGraphImage                     image;
        std::array<BufferHandle, 2>         readbacks;
        ComPtr<ID3D12InfoQueue>             debug;
    };
    class ResourceStatesRaster : public ResourceStates {};
} // namespace

TEST_P(ResourceStates, AcceptedStateFeedsTheNextGraphBeforeGpuCompletion)
{
    sky::aurora::Semaphore::Descriptor desc;
    desc.type = SemaphoreType::TIMELINE;
    SemaphorePtr gate(device->CreateSema(desc));
    ASSERT_TRUE(gate);
    auto      *queue    = device->GetQueue(QueueType::GRAPHICS);
    bool       signaled = false;
    Finally    drain{[&] {
        if (!signaled)
            gate->Signal(1);
        queue->WaitIdle();
    }};
    SubmitInfo wait;
    wait.waitSemaphores = {{gate.Get(), 1, PipelineStageBit::TOP}};
    ASSERT_EQ(queue->TrySubmit(wait).status, QueueSubmitStatus::ACCEPTED);
    auto plan = Compile(Begin(), Graph());
    ASSERT_TRUE(plan);
    Initial();
    auto recorded = Record(std::move(plan));
    ASSERT_TRUE(recorded);
    Initial();
    const auto first = Submit(std::move(recorded));
    EXPECT_EQ(BufferState(buffer).acceptedSerial, first.serial);
    EXPECT_EQ(ImageState(image.image).acceptedSerial, first.serial);
    EXPECT_EQ(ImageState(image.image).completedSerial, 0u);
    auto                           readGraph = Graph(true);
    std::array<ReadbackRequest, 2> rbReqs{MakeBufferReadback(readbacks[0], 64, 0, 1), MakeBufferReadback(readbacks[1], 64, 0, 2)};
    const auto                     second = Submit(Record(Compile(Begin(), readGraph)), rbReqs);
    EXPECT_GT(second.serial, first.serial);
    EXPECT_EQ(BufferState(buffer).acceptedSerial, second.serial);
    EXPECT_EQ(ImageState(image.image).accepted, ImageBoundaryState{ImageLayout::GENERAL});
    std::array<FrameCompletion, 2> completed;
    EXPECT_EQ(frameContext->PollCompleted(completed), 0u);
    EXPECT_FALSE(Ok(frameContext->UntrackBuffer(buffer)));
    gate->Signal(1);
    signaled = true;
    queue->WaitIdle();
    EXPECT_EQ(frameContext->PollCompleted(completed), 2u);
    EXPECT_EQ(BufferState(buffer).completedSerial, second.serial);
    EXPECT_EQ(ImageState(image.image).completedSerial, second.serial);
    const auto completedRbs = frameContext->ConsumeReadbacks();
    ASSERT_EQ(completedRbs.size(), 2u);
    for (uint32_t index = 0; index < readbacks.size(); ++index) {
        const auto it = std::find_if(completedRbs.begin(), completedRbs.end(),
                                     [&](const CompletedReadback &rb) { return rb.requestId == index + 1; });
        ASSERT_NE(it, completedRbs.end());
        ASSERT_TRUE(it->succeeded);
        ASSERT_EQ(it->payload.size(), 64u);
        for (uint32_t byte = 0; byte < 64; ++byte)
            EXPECT_EQ(it->payload[byte], 0x39 + index);
    }
    EXPECT_TRUE(Ok(frameContext->UntrackBuffer(buffer)));
    EXPECT_TRUE(Ok(frameContext->UntrackImage(image.image)));
}

TEST_P(ResourceStates, CompletionPollingInSlotOrderNeverRegressesTheLedger)
{
    const auto first = Submit(Record(Compile(Begin(), Graph())));
    EXPECT_EQ(CompleteOne().token, first);
    const auto second = Submit(Record(Compile(Begin(), Graph(true))));
    const auto third  = Submit(Record(Compile(Begin(), Graph())));
    ASSERT_GT(third.serial, second.serial);
    EXPECT_EQ(CompleteOne().token, third);
    EXPECT_EQ(ImageState(image.image).completedSerial, third.serial);
    EXPECT_FALSE(Ok(frameContext->UntrackImage(image.image)));
    EXPECT_EQ(CompleteOne().token, second);
    EXPECT_EQ(BufferState(buffer).completedSerial, third.serial);
    EXPECT_EQ(ImageState(image.image).completedSerial, third.serial);
    EXPECT_EQ(ImageState(image.image).completed, ImageBoundaryState{ImageLayout::TRANSFER_SRC});
    EXPECT_TRUE(Ok(frameContext->UntrackImage(image.image)));
}

TEST_P(ResourceStates, AbandonedPlansAndCancelledEncodingNeverPublishCandidates)
{
    const auto slot = Begin();
    auto       plan = Compile(slot, Graph());
    ASSERT_TRUE(plan);
    EXPECT_FALSE(Ok(frameContext->UntrackBuffer(buffer)));
    EXPECT_FALSE(Ok(frameContext->TrackBuffer(buffer, CopyBufferState::COMMON)));
    plan.reset();
    Initial();
    EXPECT_TRUE(Ok(frameContext->Discard(slot)));
    const auto next = Begin();
    plan            = Compile(next, Graph());
    auto dispatch   = frameContext->Dispatch(plan, WorkerPoolView(framePool));
    ASSERT_TRUE(std::holds_alternative<EncodingTicket>(dispatch));
    const auto ticket = std::get<EncodingTicket>(dispatch);
    EXPECT_TRUE(Ok(frameContext->Cancel(ticket)));
    auto collected = Collect(ticket);
    EXPECT_TRUE(std::holds_alternative<EncodingCancelled>(collected));
    Initial();
    EXPECT_TRUE(Ok(frameContext->Discard(next)));
}

TEST_P(ResourceStates, EncodingFailureLeavesBothSnapshotsUntouched)
{
    const auto   slot = Begin();
    auto         plan = Compile(slot, Graph());
    LedgerFaults faults(*device);
    faults.EncodeFailure();
    auto dispatched = frameContext->Dispatch(plan, WorkerPoolView(framePool));
    ASSERT_TRUE(std::holds_alternative<EncodingTicket>(dispatched));
    auto collected = Collect(std::get<EncodingTicket>(dispatched));
    EXPECT_TRUE(std::holds_alternative<EncodingFailed>(collected));
    faults.Restore();
    Initial();
    EXPECT_TRUE(Ok(frameContext->Discard(slot)));
}

TEST_P(ResourceStates, RejectedRecordingRetainsCandidateAndCanRetry)
{
    auto recorded = Record(Compile(Begin(), Graph()));
    ASSERT_TRUE(recorded);
    auto other = CreateTestBackend(*device, info);
    ASSERT_TRUE(other);
    auto otherCtx = CreateTestFrameContext(*other, fcInfo);
    ASSERT_TRUE(otherCtx);
    EXPECT_TRUE(std::holds_alternative<SubmissionRejected>(otherCtx->Submit(recorded)));
    ResetTestFrameContext(otherCtx);
    ASSERT_TRUE(recorded);
    Initial();
    if (GetParam() != 2) {
        LedgerFaults faults(*device);
        faults.vk->vkQueueSubmit2 = [](VkQueue, uint32_t, const VkSubmitInfo2 *, VkFence) -> VkResult { return VK_ERROR_OUT_OF_HOST_MEMORY; };
        EXPECT_TRUE(std::holds_alternative<SubmissionRejected>(frameContext->Submit(recorded)));
        ASSERT_TRUE(recorded);
        Initial();
    }
    const auto token = Submit(std::move(recorded));
    EXPECT_EQ(BufferState(buffer).acceptedSerial, token.serial);
    EXPECT_EQ(CompleteOne().token, token);
}

TEST_P(ResourceStates, StaleBufferAndImageImportsFailBeforeEncodingAndAllowRecompile)
{
    auto       stale    = Graph();
    const auto first    = Submit(Record(Compile(Begin(), stale)));
    const auto slot     = Begin();
    auto       compiled = frameContext->Compile(slot, stale);
    ASSERT_TRUE(std::holds_alternative<FrameError>(compiled));
    EXPECT_EQ(std::get<FrameError>(compiled).code, FrameErrorCode::INVALID_STATE);
    auto data               = stale->GetData();
    data.buffers[0].initial = CopyBufferState::RASTER_READ;
    auto imageStale         = std::make_shared<const FrozenFrameGraph>(stale->GetId(), std::move(data));
    compiled                = frameContext->Compile(slot, imageStale);
    ASSERT_TRUE(std::holds_alternative<FrameError>(compiled));
    EXPECT_EQ(std::get<FrameError>(compiled).code, FrameErrorCode::INVALID_STATE);
    EXPECT_EQ(ImageState(image.image).acceptedSerial, first.serial);
    const auto second = Submit(Record(Compile(slot, Graph(true))));
    EXPECT_GT(second.serial, first.serial);
    CompleteOne();
    CompleteOne();
}

TEST_P(ResourceStates, NoWorkAndCulledImportsDoNotParticipateInTheLedger)
{
    const auto        first = Submit(Record(Compile(Begin(), Graph())));
    FrameGraphBuilder builder;
    EXPECT_TRUE(std::holds_alternative<GraphImageHandle>(builder.Import(image)));
    auto slot = Begin();
    EXPECT_TRUE(std::holds_alternative<FrameNoWork>(frameContext->Compile(slot, Freeze(builder))));
    EXPECT_TRUE(Ok(frameContext->Discard(slot)));
    EXPECT_EQ(ImageState(image.image).acceptedSerial, first.serial);
    FrameGraphBuilder live;
    EXPECT_TRUE(std::holds_alternative<GraphImageHandle>(live.Import(image)));
    const auto bh = std::get<GraphBufferHandle>(
        ImportBackendBuffer(live, *context, buffer, CopyBufferState::RASTER_READ, CopyBufferState::COMMON, true));
    EXPECT_TRUE(Ok(live.Export({bh, 0, 64})));
    const auto second = Submit(Record(Compile(Begin(), Freeze(live))));
    EXPECT_EQ(ImageState(image.image).acceptedSerial, first.serial);
    EXPECT_EQ(BufferState(buffer).acceptedSerial, second.serial);
    EXPECT_EQ(CompleteOne().token, first);
    EXPECT_EQ(CompleteOne().token, second);
}

TEST_P(ResourceStates, TrackingIsBoundedTypedAndIsolatesGenerations)
{
    EXPECT_FALSE(Ok(frameContext->TrackBuffer(BufferHandle{}, CopyBufferState::COMMON)));
    EXPECT_FALSE(Ok(frameContext->TrackImage(ImageHandle{}, ImageLayout::GENERAL)));
    EXPECT_FALSE(Ok(frameContext->TrackBuffer(buffer, CopyBufferState::COMMON)));
    BufferHandle foreign = buffer;
    ++foreign.generation;
    EXPECT_FALSE(Ok(frameContext->TrackBuffer(foreign, CopyBufferState::COMMON)));
    auto       extra = BufferOf(MemoryType::GPU_ONLY);
    const auto full  = frameContext->TrackBuffer(extra, CopyBufferState::COMMON);
    ASSERT_TRUE(std::holds_alternative<FrameError>(full));
    EXPECT_EQ(std::get<FrameError>(full).code, FrameErrorCode::OUT_OF_MEMORY);
    EXPECT_TRUE(Ok(frameContext->UntrackBuffer(buffer)));
    EXPECT_TRUE(std::holds_alternative<FrameError>(frameContext->GetBufferState(buffer)));
    EXPECT_TRUE(Ok(frameContext->TrackBuffer(extra, CopyBufferState::COMMON)));
    auto other = CreateTestBackend(*device, info);
    ASSERT_TRUE(other);
    auto otherCtx = CreateTestFrameContext(*other, fcInfo);
    ASSERT_TRUE(otherCtx);
    EXPECT_TRUE(std::holds_alternative<FrameError>(otherCtx->GetBufferState(extra)));
    EXPECT_TRUE(std::holds_alternative<FrameError>(otherCtx->TrackBuffer(extra, CopyBufferState::COMMON)));
    ResetTestFrameContext(otherCtx);
}

TEST_P(ResourceStates, StateTrackingDoesNotCreateInitializedContent)
{
    const auto first = Submit(Record(Compile(Begin(), Graph())));
    EXPECT_EQ(CompleteOne().token, first);
    FrameGraphBuilder builder;
    auto              imported = image;
    imported.initial           = ImageLayout::TRANSFER_SRC;
    imported.final             = ImageLayout::GENERAL;
    const auto ih              = std::get<GraphImageHandle>(builder.Import(imported));
    EXPECT_TRUE(Ok(builder.Export(ih)));
    const auto slot = Begin();
    EXPECT_TRUE(std::holds_alternative<FrameError>(frameContext->Compile(slot, Freeze(builder))));
    EXPECT_TRUE(Ok(frameContext->Discard(slot)));
    EXPECT_EQ(ImageState(image.image).acceptedSerial, first.serial);
}

TEST_P(ResourceStates, DeviceLostSubmissionRejectsFailFastAndInvalidatesLedgerQueries)
{
    auto         recorded = Record(Compile(Begin(), Graph()));
    LedgerFaults faults(*device);
    faults.DeviceLostSubmit();
    auto submitted = frameContext->Submit(recorded);
    ASSERT_TRUE(std::holds_alternative<SubmissionRejected>(submitted));
    EXPECT_EQ(std::get<SubmissionRejected>(submitted).error.code, FrameErrorCode::DEVICE_LOST);
    faults.Restore();
    recorded.reset();
    EXPECT_TRUE(std::holds_alternative<FrameError>(frameContext->GetBufferState(buffer)));
    EXPECT_TRUE(std::holds_alternative<FrameError>(frameContext->GetImageState(image.image)));
    EXPECT_FALSE(Ok(frameContext->UntrackImage(image.image)));
    EXPECT_TRUE(std::holds_alternative<FrameError>(frameContext->BeginSlot()));
}

TEST_P(ResourceStates, FailedCompletionInvalidatesTheEpochWithoutReleasingPins)
{
    Submit(Record(Compile(Begin(), Graph())));
    frameContext->WaitIdle();
    LedgerFaults faults(*device);
    faults.QueryFailure();
    std::array<FrameCompletion, 2> completed;
    ASSERT_EQ(frameContext->PollCompleted(completed), 1u);
    EXPECT_EQ(completed[0].status, FrameCompletionStatus::DEVICE_LOST);
    faults.Restore();
    EXPECT_TRUE(std::holds_alternative<FrameError>(frameContext->GetBufferState(buffer)));
    EXPECT_FALSE(Ok(frameContext->UntrackImage(image.image)));
}

INSTANTIATE_TEST_SUITE_P(NativeCompilers, ResourceStates, testing::Values(0u, 2u));
INSTANTIATE_TEST_SUITE_P(NativeCompilers, ResourceStatesRaster, testing::Values(0u, 1u, 2u));

TEST_P(ResourceStatesRaster, PersistentImageReadinessFollowsAcceptedSubmissionAcrossGraphs)
{
    ASSERT_TRUE(Ok(frameContext->UntrackImage(image.image)));
    FrameBuildInputs inputs;
    inputs.slot = Begin();
    FrameGraphBuilder builder;
    FrameComposer     composer(*context, builder, inputs, nullptr, anchor, nullptr, nullptr, frameContext.get());
    Image::Descriptor descriptor;
    descriptor.format = PixelFormat::RGBA8_UNORM;
    descriptor.extent = {4, 4, 1};
    descriptor.usage  = ImageUsageFlagBit::RENDER_TARGET | ImageUsageFlagBit::SAMPLED;
    auto created      = composer.CreatePersistentImage(descriptor);
    ASSERT_TRUE(std::holds_alternative<FramePersistentImage>(created));
    auto       persistent = std::move(std::get<FramePersistentImage>(created));
    const auto imported   = composer.ImportPersistentImage(persistent);
    ASSERT_TRUE(std::holds_alternative<FrameImportedImage>(imported));
    const auto first = std::get<FrameImportedImage>(imported);
    EXPECT_FALSE(first.initialized);
    FrameRasterPass pass;
    pass.color = first.image;
    ASSERT_TRUE(Ok(composer.Raster(pass)));
    ASSERT_TRUE(Ok(composer.Export(first.image)));
    const auto graph = Freeze(builder);
    ASSERT_TRUE(graph);
    const auto persistentHandle = graph->GetData().images.front().image;
    auto       recorded         = Record(Compile(inputs.slot, graph));
    ASSERT_TRUE(recorded);
    EXPECT_EQ(ImageState(persistentHandle).acceptedSerial, 0u);
    const auto token = Submit(std::move(recorded));
    ASSERT_NE(token.serial, 0u);
    EXPECT_EQ(ImageState(persistentHandle).completedSerial, 0u);

    inputs.slot = Begin();
    FrameGraphBuilder nextBuilder;
    FrameComposer     next(*context, nextBuilder, inputs, nullptr, anchor, nullptr, nullptr, frameContext.get());
    const auto        reused = next.ImportPersistentImage(persistent);
    ASSERT_TRUE(std::holds_alternative<FrameImportedImage>(reused));
    const auto second = std::get<FrameImportedImage>(reused);
    EXPECT_TRUE(second.initialized);
    EXPECT_NE(second.image.graph, first.image.graph);
    const auto nextGraph = Freeze(nextBuilder);
    ASSERT_TRUE(nextGraph);
    EXPECT_EQ(nextGraph->GetData().images.front().initial, ImageBoundaryState{ImageLayout::SHADER_READ_ONLY});
    ASSERT_TRUE(Ok(frameContext->Discard(inputs.slot)));
    EXPECT_EQ(CompleteOne().token, token);
}

TEST_P(ResourceStatesRaster, PersistentImageDiscardAndEncodingFailureDoNotPublishInitialization)
{
    ASSERT_TRUE(Ok(frameContext->UntrackImage(image.image)));
    FrameBuildInputs inputs;
    inputs.slot = Begin();
    FrameGraphBuilder builder;
    FrameComposer     composer(*context, builder, inputs, nullptr, anchor, nullptr, nullptr, frameContext.get());
    Image::Descriptor descriptor;
    descriptor.format = PixelFormat::RGBA8_UNORM;
    descriptor.extent = {4, 4, 1};
    descriptor.usage  = ImageUsageFlagBit::RENDER_TARGET | ImageUsageFlagBit::SAMPLED;
    auto created      = composer.CreatePersistentImage(descriptor);
    ASSERT_TRUE(std::holds_alternative<FramePersistentImage>(created));
    auto       persistent = std::move(std::get<FramePersistentImage>(created));
    const auto imported   = composer.ImportPersistentImage(persistent);
    ASSERT_TRUE(std::holds_alternative<FrameImportedImage>(imported));
    const auto      first = std::get<FrameImportedImage>(imported);
    FrameRasterPass pass;
    pass.color = first.image;
    ASSERT_TRUE(Ok(composer.Raster(pass)));
    ASSERT_TRUE(Ok(composer.Export(first.image)));
    const auto graph = Freeze(builder);
    ASSERT_TRUE(graph);
    const auto persistentHandle = graph->GetData().images.front().image;
    auto       plan             = Compile(inputs.slot, graph);
    ASSERT_TRUE(plan);
    plan.reset();
    ASSERT_TRUE(Ok(frameContext->Discard(inputs.slot)));

    inputs.slot = Begin();
    FrameGraphBuilder retryBuilder;
    FrameComposer     retry(*context, retryBuilder, inputs, nullptr, anchor, nullptr, nullptr, frameContext.get());
    const auto        importedRetry = retry.ImportPersistentImage(persistent);
    ASSERT_TRUE(std::holds_alternative<FrameImportedImage>(importedRetry));
    const auto second = std::get<FrameImportedImage>(importedRetry);
    EXPECT_FALSE(second.initialized);
    EXPECT_NE(second.image.graph, first.image.graph);
    pass.color = second.image;
    ASSERT_TRUE(Ok(retry.Raster(pass)));
    ASSERT_TRUE(Ok(retry.Export(second.image)));
    plan = Compile(inputs.slot, Freeze(retryBuilder));
    ASSERT_TRUE(plan);
    LedgerFaults faults(*device);
    faults.EncodeFailure();
    const auto dispatched = frameContext->Dispatch(plan, WorkerPoolView(framePool));
    ASSERT_TRUE(std::holds_alternative<EncodingTicket>(dispatched));
    const auto collected = Collect(std::get<EncodingTicket>(dispatched));
    EXPECT_TRUE(std::holds_alternative<EncodingFailed>(collected));
    faults.Restore();
    ASSERT_TRUE(Ok(frameContext->Discard(inputs.slot)));
    inputs.slot = Begin();
    FrameGraphBuilder finalBuilder;
    FrameComposer     finalComposer(*context, finalBuilder, inputs, nullptr, anchor, nullptr, nullptr, frameContext.get());
    const auto        afterFailure = finalComposer.ImportPersistentImage(persistent);
    ASSERT_TRUE(std::holds_alternative<FrameImportedImage>(afterFailure));
    EXPECT_FALSE(std::get<FrameImportedImage>(afterFailure).initialized);
    EXPECT_EQ(ImageState(persistentHandle).acceptedSerial, 0u);
    EXPECT_TRUE(Ok(frameContext->Discard(inputs.slot)));
}

TEST_P(ResourceStates, OwnedTrackingExpiresOnReleaseAndSurvivesCrossThreadDrop)
{
    ASSERT_TRUE(Ok(frameContext->UntrackBuffer(buffer)));
    auto owned = BufferOf(MemoryType::GPU_ONLY);
    ASSERT_TRUE(owned.IsValid());
    ASSERT_TRUE(Ok(frameContext->TrackBuffer(owned, CopyBufferState::COMMON)));
    auto owner = MakeOwnedBufferToken(anchor, owned);
    auto copy  = owner;
    std::thread release([owner = std::move(owner)]() mutable { owner.reset(); });
    release.join();
    EXPECT_TRUE(std::holds_alternative<TrackedBufferStateSnapshot>(frameContext->GetBufferState(owned)));
    std::thread last([copy = std::move(copy)]() mutable { copy.reset(); });
    last.join();
    EXPECT_TRUE(std::holds_alternative<FrameError>(frameContext->GetBufferState(owned)));
    EXPECT_FALSE(context->GetBufferDesc(owned).has_value());

    // Dropping an owned token after backend teardown is safe and a no-op via BackendLifetimeAnchor.
    auto another = BufferOf(MemoryType::GPU_ONLY);
    ASSERT_TRUE(Ok(frameContext->TrackBuffer(another, CopyBufferState::COMMON)));
    owner = MakeOwnedBufferToken(anchor, another);
    anchor->Detach();
    ResetTestFrameContext(frameContext);
    context.reset();
    owner.reset();
}

TEST_P(ResourceStates, DestroyedTrackedResourceSurvivesSubmissionUntilRetirement)
{
    auto       plan  = Compile(Begin(), Graph());
    ASSERT_TRUE(plan);
    const auto token = Submit(Record(std::move(plan)));
    EXPECT_EQ(BufferState(buffer).acceptedSerial, token.serial);
    // Destroy while GPU work is in-flight: handle is retired from public lookup, tracking slot stays reserved until poll.
    EXPECT_TRUE(Ok(context->DestroyBuffer(buffer)));
    EXPECT_TRUE(Ok(context->DestroyImage(image.image)));
    EXPECT_TRUE(std::holds_alternative<FrameError>(frameContext->GetBufferState(buffer)));
    EXPECT_TRUE(std::holds_alternative<FrameError>(frameContext->GetImageState(image.image)));
    auto extra = BufferOf(MemoryType::GPU_ONLY);
    EXPECT_EQ(std::get<FrameError>(frameContext->TrackBuffer(extra, CopyBufferState::COMMON)).code, FrameErrorCode::OUT_OF_MEMORY);
    EXPECT_EQ(CompleteOne().token, token);
    // After GPU completion, the deferred tracking slots are reclaimed cleanly.
    EXPECT_TRUE(Ok(frameContext->TrackBuffer(extra, CopyBufferState::COMMON)));
}

TEST_P(ResourceStates, MixedAcceptedLayoutsRejectOneStaleCellAndFeedAnInflightSuccessor)
{
    ASSERT_TRUE(Ok(frameContext->UntrackImage(image.image)));
    image.descriptor.mipLevels   = 3;
    image.descriptor.arrayLayers = 2;
    image.image                  = CreateBackendImage(*context, image.descriptor);
    ASSERT_TRUE(image.image.IsValid());
    const ImageBoundaryState first{{ImageLayout::GENERAL, ImageLayout::TRANSFER_SRC, ImageLayout::TRANSFER_DST, ImageLayout::TRANSFER_DST,
                                    ImageLayout::GENERAL, ImageLayout::TRANSFER_SRC}};
    const ImageBoundaryState second{{ImageLayout::TRANSFER_DST, ImageLayout::GENERAL, ImageLayout::TRANSFER_SRC, ImageLayout::GENERAL,
                                     ImageLayout::TRANSFER_SRC, ImageLayout::TRANSFER_DST}};
    ASSERT_TRUE(Ok(frameContext->TrackImage(image.image, ImageBoundaryState{std::vector<ImageLayout>(6, ImageLayout::UNDEFINED)})));
    auto upload = BufferOf(MemoryType::CPU_ONLY), output = BufferOf(MemoryType::GPU_TO_CPU);
    std::array<std::byte, 4> fill;
    fill.fill(std::byte{93});
    ASSERT_TRUE(Ok(context->WriteHostBuffer(upload, 0, fill)));
    auto graph = [&](bool read) {
        FrameGraphBuilder builder;
        auto              imported = image;
        imported.initial           = read ? first : ImageBoundaryState{ImageLayout::UNDEFINED};
        imported.final             = read ? second : first;
        if (read)
            imported.initializedRanges = {{2, 1, 1, 1, AspectFlagBit::COLOR_BIT}};
        const auto      ih    = std::get<GraphImageHandle>(builder.Import(imported));
        const auto      state = read ? CopyBufferState::HOST_READ : CopyBufferState::HOST_WRITE;
        const auto      bh    = std::get<GraphBufferHandle>(ImportBackendBuffer(builder, *context, read ? output : upload, state, state, !read));
        BufferImageCopy region;
        region.subRange    = {2, 1, 1, AspectFlagBit::COLOR_BIT};
        region.imageExtent = {1, 1, 1};
        EXPECT_TRUE(Ok(builder.Copy({bh, ih, region, read ? ImageCopyDirection::IMAGE_TO_BUFFER : ImageCopyDirection::BUFFER_TO_IMAGE, true})));
        return Freeze(builder);
    };
    const auto abandonedSlot = Begin();
    auto       abandoned     = Compile(abandonedSlot, graph(false));
    ASSERT_TRUE(abandoned);
    abandoned.reset();
    ASSERT_TRUE(Ok(frameContext->Discard(abandonedSlot)));
    EXPECT_EQ(ImageState(image.image).acceptedSerial, 0u);
    sky::aurora::Semaphore::Descriptor desc;
    desc.type = SemaphoreType::TIMELINE;
    SemaphorePtr gate(device->CreateSema(desc));
    ASSERT_TRUE(gate);
    auto      *queue    = device->GetQueue(QueueType::GRAPHICS);
    bool       signaled = false;
    Finally    drain{[&] {
        if (!signaled)
            gate->Signal(1);
        queue->WaitIdle();
    }};
    SubmitInfo wait;
    wait.waitSemaphores = {{gate.Get(), 1, PipelineStageBit::TOP}};
    ASSERT_EQ(queue->TrySubmit(wait).status, QueueSubmitStatus::ACCEPTED);
    const auto a = Submit(Record(Compile(Begin(), graph(false))));
    EXPECT_EQ(ImageState(image.image).accepted, first);
    EXPECT_EQ(ImageState(image.image).completed, ImageBoundaryState{ImageLayout::UNDEFINED});
    const auto nextSlot                                                        = Begin();
    const auto next                                                            = graph(true);
    auto       data                                                            = next->GetData();
    std::get<std::vector<ImageLayout>>(data.images.front().initial.layouts)[0] = ImageLayout::TRANSFER_SRC;
    const auto rejected = frameContext->Compile(nextSlot, std::make_shared<const FrozenFrameGraph>(next->GetId(), std::move(data)));
    ASSERT_TRUE(std::holds_alternative<FrameError>(rejected));
    EXPECT_EQ(std::get<FrameError>(rejected).code, FrameErrorCode::INVALID_STATE);
    EXPECT_EQ(ImageState(image.image).acceptedSerial, a.serial);
    ReadbackRequest rbReq = MakeBufferReadback(output, 4, 0, 1);
    const auto      b     = Submit(Record(Compile(nextSlot, next)), std::span{&rbReq, 1});
    EXPECT_GT(b.serial, a.serial);
    EXPECT_EQ(ImageState(image.image).accepted, second);
    EXPECT_EQ(ImageState(image.image).completedSerial, 0u);
    std::array<FrameCompletion, 2> completed;
    EXPECT_EQ(frameContext->PollCompleted(completed), 0u);
    EXPECT_FALSE(Ok(frameContext->UntrackImage(image.image)));
    gate->Signal(1);
    signaled = true;
    queue->WaitIdle();
    ASSERT_EQ(frameContext->PollCompleted(completed), 2u);
    EXPECT_EQ(ImageState(image.image).completedSerial, b.serial);
    EXPECT_EQ(ImageState(image.image).completed, second);
    const auto rbBytes = TakeReadbackBytes(*frameContext, 1);
    ASSERT_EQ(rbBytes.size(), 4u);
    EXPECT_TRUE(std::all_of(rbBytes.begin(), rbBytes.end(), [](uint8_t value) { return value == 93; }));
    EXPECT_TRUE(Ok(frameContext->UntrackImage(image.image)));
}

TEST_P(ResourceStates, ImageCellBudgetValidatesActualStorageAndReclaimsBothOwnershipModes)
{
    anchor->Detach();
    ResetTestFrameContext(frameContext);
    context.reset();
    fcInfo.trackedResources         = 8;
    fcInfo.trackedImageSubresources = 6;
    context = CreateTestBackend(*device, info);
    ASSERT_TRUE(context);
    frameContext = CreateTestFrameContext(*context, fcInfo);
    ASSERT_TRUE(frameContext);
    anchor           = std::make_shared<BackendLifetimeAnchor>(context.get());
    auto smallImage  = CreateBackendImage(*context, image.descriptor);
    auto desc        = image.descriptor;
    desc.mipLevels   = 3;
    desc.arrayLayers = 2;
    auto large       = CreateBackendImage(*context, desc);
    ASSERT_TRUE(smallImage.IsValid() && large.IsValid());
    EXPECT_TRUE(std::holds_alternative<FrameError>(
        frameContext->TrackImage(large, ImageBoundaryState{std::vector<ImageLayout>(5, ImageLayout::UNDEFINED)})));
    ASSERT_TRUE(Ok(frameContext->TrackImage(large, ImageLayout::UNDEFINED)));
    const auto full = frameContext->TrackImage(smallImage, ImageLayout::UNDEFINED);
    ASSERT_TRUE(std::holds_alternative<FrameError>(full));
    EXPECT_EQ(std::get<FrameError>(full).code, FrameErrorCode::OUT_OF_MEMORY);
    const auto        slot = Begin();
    FrameGraphBuilder builder;
    FrameGraphImage   imported;
    imported.image      = large;
    imported.descriptor = desc;
    imported.initial    = ImageLayout::UNDEFINED;
    imported.final      = ImageLayout::GENERAL;
    const auto ih       = std::get<GraphImageHandle>(builder.Import(imported));
    auto       host     = BufferOf(MemoryType::CPU_ONLY);
    const auto bh = std::get<GraphBufferHandle>(ImportBackendBuffer(builder, *context, host, CopyBufferState::HOST_WRITE, CopyBufferState::HOST_WRITE, true));
    BufferImageCopy region;
    region.subRange    = {2, 1, 1, AspectFlagBit::COLOR_BIT};
    region.imageExtent = {1, 1, 1};
    ASSERT_TRUE(Ok(builder.Copy({bh, ih, region, ImageCopyDirection::BUFFER_TO_IMAGE, true})));
    auto       plan  = Compile(slot, Freeze(builder));
    ASSERT_TRUE(plan);
    const auto token = Submit(Record(std::move(plan)));
    ASSERT_TRUE(Ok(context->DestroyImage(large)));
    EXPECT_EQ(std::get<FrameError>(frameContext->TrackImage(smallImage, ImageLayout::UNDEFINED)).code, FrameErrorCode::OUT_OF_MEMORY);
    EXPECT_EQ(CompleteOne().token, token);
    ASSERT_TRUE(Ok(frameContext->TrackImage(smallImage, ImageLayout::UNDEFINED)));
    auto large2 = CreateBackendImage(*context, desc);
    ASSERT_TRUE(large2.IsValid());
    const auto stillFull = frameContext->TrackImage(large2, ImageLayout::UNDEFINED);
    ASSERT_TRUE(std::holds_alternative<FrameError>(stillFull));
    EXPECT_EQ(std::get<FrameError>(stillFull).code, FrameErrorCode::OUT_OF_MEMORY);
    ASSERT_TRUE(Ok(frameContext->UntrackImage(smallImage)));
    ASSERT_TRUE(Ok(frameContext->TrackImage(large2, ImageLayout::UNDEFINED)));
}

TEST_P(ResourceStatesRaster, AcceptedDiscardInvalidatesPersistentContentsAndRejectedSubmitPreservesThem)
{
    ASSERT_TRUE(Ok(frameContext->UntrackImage(image.image)));
    FrameBuildInputs inputs;
    inputs.slot = Begin();
    FrameGraphBuilder builder;
    FrameComposer     composer(*context, builder, inputs, nullptr, anchor, nullptr, nullptr, frameContext.get());
    Image::Descriptor descriptor;
    descriptor.format = PixelFormat::RGBA8_UNORM;
    descriptor.extent = {4, 4, 1};
    descriptor.usage  = ImageUsageFlagBit::RENDER_TARGET | ImageUsageFlagBit::SAMPLED;
    auto created      = composer.CreatePersistentImage(descriptor);
    ASSERT_TRUE(std::holds_alternative<FramePersistentImage>(created));
    auto       persistent = std::move(std::get<FramePersistentImage>(created));
    const auto imported   = composer.ImportPersistentImage(persistent);
    ASSERT_TRUE(std::holds_alternative<FrameImportedImage>(imported));
    FrameRasterPass clear;
    clear.color = std::get<FrameImportedImage>(imported).image;
    ASSERT_TRUE(Ok(composer.Raster(clear)));
    ASSERT_TRUE(Ok(composer.Export(clear.color)));
    const auto graph = Freeze(builder);
    ASSERT_TRUE(graph);
    const auto persistentHandle = graph->GetData().images.front().image;
    const auto first            = Submit(Record(Compile(inputs.slot, graph)));
    EXPECT_EQ(CompleteOne().token, first);
    const auto valid = ImageState(persistentHandle).acceptedContents;
    ASSERT_TRUE(valid);
    EXPECT_EQ(*valid, (std::vector<ImageContentSpan>{{0, 16}}));

    inputs.slot = Begin();
    FrameGraphBuilder discardBuilder;
    FrameComposer     discard(*context, discardBuilder, inputs, nullptr, anchor, nullptr, nullptr, frameContext.get());
    const auto        reused = discard.ImportPersistentImage(persistent);
    ASSERT_TRUE(std::holds_alternative<FrameImportedImage>(reused));
    Image::Descriptor depthDescriptor;
    depthDescriptor.format = PixelFormat::D32;
    depthDescriptor.extent = {4, 4, 1};
    depthDescriptor.usage  = ImageUsageFlagBit::DEPTH_STENCIL;
    const auto depth       = discard.CreateImage(depthDescriptor);
    ASSERT_TRUE(std::holds_alternative<GraphImageHandle>(depth));
    FrameRasterPass wipe;
    wipe.color = std::get<FrameImportedImage>(reused).image;
    wipe.store = StoreOp::DONT_CARE;
    wipe.depth = RasterDepthAttachment{std::get<GraphImageHandle>(depth)};
    ASSERT_TRUE(Ok(discard.Raster(wipe)));
    ASSERT_TRUE(Ok(discard.Export(wipe.depth->image)));
    auto recorded = Record(Compile(inputs.slot, Freeze(discardBuilder)));
    ASSERT_TRUE(recorded);
    auto other = CreateTestBackend(*device, info);
    ASSERT_TRUE(other);
    auto otherCtx = CreateTestFrameContext(*other, fcInfo);
    ASSERT_TRUE(otherCtx);
    EXPECT_TRUE(std::holds_alternative<SubmissionRejected>(otherCtx->Submit(recorded)));
    ResetTestFrameContext(otherCtx);
    EXPECT_EQ(ImageState(persistentHandle).acceptedContents, valid);
    const auto second      = Submit(std::move(recorded));
    const auto afterSubmit = ImageState(persistentHandle);
    ASSERT_TRUE(afterSubmit.acceptedContents);
    EXPECT_TRUE(afterSubmit.acceptedContents->empty());
    EXPECT_EQ(afterSubmit.completedContents, valid);
    EXPECT_EQ(CompleteOne().token, second);
    EXPECT_EQ(ImageState(persistentHandle).completedContents, afterSubmit.acceptedContents);

    for (const bool claimInitialized : {false, true}) {
        inputs.slot = Begin();
        FrameGraphBuilder readBuilder;
        FrameComposer     consumer(*context, readBuilder, inputs, nullptr, anchor, nullptr, nullptr, frameContext.get());
        GraphImageHandle  handle;
        if (claimInitialized) {
            FrameGraphImage claimed;
            claimed.image      = persistentHandle;
            claimed.descriptor = descriptor;
            claimed.initial = claimed.final = ImageLayout::SHADER_READ_ONLY;
            claimed.initialized             = true;
            const auto importedClaim        = readBuilder.Import(claimed);
            ASSERT_TRUE(std::holds_alternative<GraphImageHandle>(importedClaim));
            handle = std::get<GraphImageHandle>(importedClaim);
        } else {
            const auto invalidated = consumer.ImportPersistentImage(persistent);
            ASSERT_TRUE(std::holds_alternative<FrameImportedImage>(invalidated));
            EXPECT_FALSE(std::get<FrameImportedImage>(invalidated).initialized);
            handle = std::get<FrameImportedImage>(invalidated).image;
        }
        FrameRasterPass read;
        read.color = handle;
        read.load  = LoadOp::LOAD;
        ASSERT_TRUE(Ok(consumer.Raster(read)));
        ASSERT_TRUE(Ok(consumer.Export(handle)));
        EXPECT_TRUE(std::holds_alternative<FrameError>(frameContext->Compile(inputs.slot, Freeze(readBuilder))));
        EXPECT_TRUE(Ok(frameContext->Discard(inputs.slot)));
    }
}

TEST_P(ResourceStatesRaster, PersistentImagePreservesOtherMipLayersAfterPartialDiscard)
{
    ASSERT_TRUE(Ok(frameContext->UntrackImage(image.image)));
    FrameBuildInputs inputs;
    inputs.slot = Begin();
    FrameGraphBuilder builder;
    FrameComposer     composer(*context, builder, inputs, nullptr, anchor, nullptr, nullptr, frameContext.get());
    Image::Descriptor descriptor;
    descriptor.format    = PixelFormat::RGBA8_UNORM;
    descriptor.extent    = {4, 4, 1};
    descriptor.mipLevels = descriptor.arrayLayers = 2;
    descriptor.usage                              = ImageUsageFlagBit::RENDER_TARGET | ImageUsageFlagBit::SAMPLED;
    auto created                                  = composer.CreatePersistentImage(descriptor);
    ASSERT_TRUE(std::holds_alternative<FramePersistentImage>(created));
    auto       persistent = std::move(std::get<FramePersistentImage>(created));
    const auto imported   = composer.ImportPersistentImage(persistent);
    ASSERT_TRUE(std::holds_alternative<FrameImportedImage>(imported));
    FrameRasterPass clear;
    clear.color = std::get<FrameImportedImage>(imported).image;
    for (uint32_t layer = 0; layer < 2; ++layer)
        for (uint32_t mip = 0; mip < 2; ++mip) {
            clear.colorView = {mip, layer};
            ASSERT_TRUE(Ok(composer.Raster(clear)));
        }
    ASSERT_TRUE(Ok(composer.Export(clear.color)));
    const auto graph = Freeze(builder);
    ASSERT_TRUE(graph);
    const auto persistentHandle = graph->GetData().images.front().image;
    const auto first            = Submit(Record(Compile(inputs.slot, graph)));
    EXPECT_EQ(CompleteOne().token, first);

    inputs.slot = Begin();
    FrameGraphBuilder discardBuilder;
    FrameComposer     discard(*context, discardBuilder, inputs, nullptr, anchor, nullptr, nullptr, frameContext.get());
    const auto        reused = discard.ImportPersistentImage(persistent);
    ASSERT_TRUE(std::holds_alternative<FrameImportedImage>(reused));
    FrameRasterPass wipe;
    wipe.color      = std::get<FrameImportedImage>(reused).image;
    wipe.colorView  = {1, 0};
    wipe.store      = StoreOp::DONT_CARE;
    wipe.sideEffect = true;
    ASSERT_TRUE(Ok(discard.Raster(wipe)));
    const auto second = Submit(Record(Compile(inputs.slot, Freeze(discardBuilder))));
    EXPECT_EQ(CompleteOne().token, second);
    const auto partial = ImageState(persistentHandle).acceptedContents;
    ASSERT_TRUE(partial);
    EXPECT_EQ(*partial, (std::vector<ImageContentSpan>{{0, 16}, {20, 40}}));

    for (const bool readDiscarded : {false, true}) {
        inputs.slot = Begin();
        FrameGraphBuilder readBuilder;
        FrameComposer     consumer(*context, readBuilder, inputs, nullptr, anchor, nullptr, nullptr, frameContext.get());
        const auto        ready = consumer.ImportPersistentImage(persistent);
        ASSERT_TRUE(std::holds_alternative<FrameImportedImage>(ready));
        EXPECT_FALSE(std::get<FrameImportedImage>(ready).initialized);
        FrameRasterPass read;
        read.color      = std::get<FrameImportedImage>(ready).image;
        read.colorView  = readDiscarded ? RasterAttachmentView{1, 0} : RasterAttachmentView{0, 1};
        read.load       = LoadOp::LOAD;
        read.sideEffect = true;
        ASSERT_TRUE(Ok(consumer.Raster(read)));
        auto compiled = frameContext->Compile(inputs.slot, Freeze(readBuilder));
        EXPECT_EQ(std::holds_alternative<FrameError>(compiled), readDiscarded);
        compiled = FrameNoWork{};
        EXPECT_TRUE(Ok(frameContext->Discard(inputs.slot)));
    }
    inputs.slot = Begin();
    FrameGraphBuilder restoreBuilder;
    FrameComposer     restore(*context, restoreBuilder, inputs, nullptr, anchor, nullptr, nullptr, frameContext.get());
    const auto        importedRestore = restore.ImportPersistentImage(persistent);
    ASSERT_TRUE(std::holds_alternative<FrameImportedImage>(importedRestore));
    clear.color     = std::get<FrameImportedImage>(importedRestore).image;
    clear.colorView = {1, 0};
    ASSERT_TRUE(Ok(restore.Raster(clear)));
    ASSERT_TRUE(Ok(restore.Export(clear.color)));
    const auto third = Submit(Record(Compile(inputs.slot, Freeze(restoreBuilder))));
    EXPECT_EQ(CompleteOne().token, third);
    EXPECT_EQ(*ImageState(persistentHandle).acceptedContents, (std::vector<ImageContentSpan>{{0, 40}}));
}

TEST_P(ResourceStates, ExternalContentsAreDeclaredUntilTheFirstTrackedSubmission)
{
    const auto first = Submit(Record(Compile(Begin(), Graph())));
    EXPECT_EQ(CompleteOne().token, first);
    const auto prior = ImageState(image.image).accepted;
    ASSERT_TRUE(Ok(frameContext->UntrackImage(image.image)));
    ASSERT_TRUE(Ok(frameContext->TrackImage(image.image, prior)));
    EXPECT_FALSE(ImageState(image.image).acceptedContents);
    const auto second = Submit(Record(Compile(Begin(), Graph(true))));
    EXPECT_EQ(CompleteOne().token, second);
    const auto imported = ImageState(image.image);
    ASSERT_TRUE(imported.acceptedContents);
    EXPECT_EQ(*imported.acceptedContents, (std::vector<ImageContentSpan>{{0, 16}}));
}
