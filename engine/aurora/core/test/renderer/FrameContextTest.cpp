#include "GpuTestSupport.h"
#include "graph/FrameGraphBuilder.h"
#include <D3D12Device.h>
#include <algorithm>
#include <common/FrameContext.h>
#include <thread>

namespace {
    class FrameSlots : public testing::TestWithParam<API> {
    protected:
        void SetUp() override
        {
            device = gputest::AcquireSharedDevice(GetParam(), true);
            ASSERT_NE(device, nullptr);
            RenderBackendInit info{};
            backend = CreateTestBackend(*device, info);
            ASSERT_TRUE(backend);
            FrameContextInit fcInfo{};
            fcInfo.inflightFrames       = 2;
            fcInfo.maxRecordingsPerSlot = 2;
            frameContext = CreateTestFrameContext(*backend, fcInfo);
            ASSERT_TRUE(frameContext);
        }
        void TearDown() override
        {
            ResetTestFrameContext(frameContext);
            if (backend)
                backend->WaitIdle();
            backend.reset();
            gputest::ReleaseSharedDevice(device);
            device = nullptr;
        }
        std::unique_ptr<RecordedFrame> RecordMinimal(BackendFrameSlot slot, std::shared_ptr<const void> payload = {})
        {
            FrameGraphBuilder builder;
            Image::Descriptor desc;
            desc.format      = PixelFormat::RGBA8_UNORM;
            desc.extent      = {4, 4, 1};
            desc.usage       = ImageUsageFlagBit::RENDER_TARGET;
            const auto image = std::get<GraphImageHandle>(builder.CreateTransient(desc));
            FrameRasterPass clear;
            clear.color      = image;
            clear.sideEffect = true;
            EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(builder.Raster(clear)));
            if (payload)
                EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(builder.KeepAlive(std::move(payload))));
            auto graph    = std::get<std::shared_ptr<const FrozenFrameGraph>>(builder.Freeze());
            auto compiled = frameContext->Compile(slot, std::move(graph));
            auto *plan    = std::get_if<std::unique_ptr<BackendCompiledFrame>>(&compiled);
            if (!plan) {
                ADD_FAILURE() << "Compile failed";
                return {};
            }
            auto  dispatched = frameContext->Dispatch(*plan, nullptr);
            auto *ticket     = std::get_if<EncodingTicket>(&dispatched);
            if (!ticket) {
                ADD_FAILURE() << "Dispatch failed";
                return {};
            }
            auto       collected = frameContext->TryCollect(*ticket);
            const auto start     = std::chrono::steady_clock::now();
            const auto deadline  = start + 5s;
            while (std::holds_alternative<FramePending>(collected) && std::chrono::steady_clock::now() < deadline) {
                gputest::PollWait(start);
                collected = frameContext->TryCollect(*ticket);
            }
            auto *recorded = std::get_if<std::unique_ptr<RecordedFrame>>(&collected);
            if (!recorded) {
                ADD_FAILURE() << "TryCollect failed";
                return {};
            }
            return std::move(*recorded);
        }
        std::vector<FrameCompletion> Collect(size_t expected)
        {
            std::vector<FrameCompletion> result;
            const auto                   start    = std::chrono::steady_clock::now();
            const auto                   deadline = start + 5s;
            while (result.size() < expected && std::chrono::steady_clock::now() < deadline) {
                std::array<FrameCompletion, 2> batch;
                const auto count = frameContext->PollCompleted(std::span(batch).first(std::min(batch.size(), expected - result.size())));
                for (size_t i = 0; i < count; ++i)
                    result.push_back(std::move(batch[i]));
                if (result.size() < expected)
                    gputest::PollWait(start);
            }
            return result;
        }
        Device                         *device = nullptr;
        std::unique_ptr<IRenderBackend> backend;
        std::unique_ptr<IFrameContext>  frameContext;
    };

    class VulkanFrameSlots : public FrameSlots {};

    VkResult VKAPI_PTR RejectSlotSubmit(VkQueue, uint32_t, const VkSubmitInfo2 *, VkFence)
    {
        return VK_ERROR_OUT_OF_HOST_MEMORY;
    }
    VkResult VKAPI_PTR DeviceLostSlotSubmit(VkQueue, uint32_t, const VkSubmitInfo2 *, VkFence)
    {
        return VK_ERROR_DEVICE_LOST;
    }
    VkResult VKAPI_PTR PendingSlotQuery(VkDevice, VkFence)
    {
        return VK_NOT_READY;
    }
    VkResult VKAPI_PTR FailedSlotReset(VkDevice, uint32_t, const VkFence *)
    {
        return VK_ERROR_OUT_OF_HOST_MEMORY;
    }
    VkResult VKAPI_PTR UnexpectedSlotFenceReset(VkDevice, uint32_t, const VkFence *)
    {
        ADD_FAILURE() << "Acquiring/discarding a slot must not reset a fence";
        return VK_ERROR_UNKNOWN;
    }
} // namespace

TEST_P(FrameSlots, EmptyLeasesValidateIdentityAndDoNotCreateSubmissionWaits)
{
    auto begin0 = frameContext->BeginSlot();
    ASSERT_TRUE(std::holds_alternative<BackendFrameSlot>(begin0));
    const auto slot0  = std::get<BackendFrameSlot>(begin0);
    auto       begin1 = frameContext->BeginSlot();
    ASSERT_TRUE(std::holds_alternative<BackendFrameSlot>(begin1));
    const auto slot1 = std::get<BackendFrameSlot>(begin1);
    EXPECT_NE(slot0.slot, slot1.slot);
    EXPECT_TRUE(std::holds_alternative<FrameBusy>(frameContext->BeginSlot()));
    for (int field = 0; field < 2; ++field) {
        auto invalid = slot0;
        if (field == 0)
            ++invalid.generation;
        if (field == 1)
            invalid.slot = UINT32_MAX;
        EXPECT_TRUE(std::holds_alternative<FrameError>(frameContext->Discard(invalid)));
        EXPECT_TRUE(std::holds_alternative<FrameError>(frameContext->AllocateFrameUpload(invalid, 64, 16)));
    }
    EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(frameContext->Discard(slot1)));
    EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(frameContext->Discard(slot0)));
    EXPECT_TRUE(std::holds_alternative<FrameError>(frameContext->Discard(slot0)));
    for (int i = 0; i < 32; ++i) {
        auto begin = frameContext->BeginSlot();
        ASSERT_TRUE(std::holds_alternative<BackendFrameSlot>(begin));
        auto next = std::get<BackendFrameSlot>(begin);
        if (next.slot == slot0.slot)
            EXPECT_GT(next.generation, slot0.generation);
        EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(frameContext->Discard(next)));
    }
    EXPECT_TRUE(Collect(0).empty());
}

TEST_P(FrameSlots, DroppedPlanRecordingAllowsDiscardAndSlotReuseWithoutCrash)
{
    auto begun = frameContext->BeginSlot();
    ASSERT_TRUE(std::holds_alternative<BackendFrameSlot>(begun));
    const auto slot = std::get<BackendFrameSlot>(begun);

    auto recorded = RecordMinimal(slot);
    ASSERT_TRUE(recorded);
    // Drop the collected RecordedFrame without submitting; slot can be discarded and cleanly reused.
    recorded.reset();
    EXPECT_TRUE(std::holds_alternative<SubmissionRejected>(frameContext->Submit(recorded)));
    EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(frameContext->Discard(slot)));

    auto nextBegun = frameContext->BeginSlot();
    ASSERT_TRUE(std::holds_alternative<BackendFrameSlot>(nextBegun));
    const auto nextSlot = std::get<BackendFrameSlot>(nextBegun);
    auto       nextRec  = RecordMinimal(nextSlot);
    ASSERT_TRUE(nextRec);
    ASSERT_TRUE(std::holds_alternative<SubmissionAccepted>(frameContext->Submit(nextRec)));
    ASSERT_EQ(Collect(1).size(), 1u);
}

TEST_P(FrameSlots, TwoSlotsKeepCommandsAndOwnedPrepareProductsUntilCompletion)
{
    struct Buffers {
        BufferHandle upload;
        BufferHandle readback;
    };
    std::array<Buffers, 2> buffers;
    for (auto &pair : buffers) {
        pair.upload   = CreateBackendBuffer(*backend, 64, BufferUsageFlagBit::TRANSFER_SRC, MemoryType::CPU_ONLY);
        pair.readback = CreateBackendBuffer(*backend, 64, BufferUsageFlagBit::TRANSFER_DST,
                                            GetParam() == API::VULKAN ? MemoryType::CPU_ONLY : MemoryType::GPU_TO_CPU);
        ASSERT_TRUE(pair.upload.IsValid() && pair.readback.IsValid());
    }
    for (uint32_t round = 1; round <= 3; ++round) {
        std::function<void()> restoreFence;
        Finally               drain{[&] {
            if (restoreFence)
                restoreFence();
            if (frameContext)
                frameContext->WaitIdle();
            backend->WaitIdle();
        }};
        if (GetParam() == API::DX12) {
            auto      &fn    = const_cast<D3D12Functions &>(static_cast<D3D12Device *>(device)->GetFunctions());
            const auto saved = fn.completed;
            restoreFence     = [&fn, saved] { fn.completed = saved; };
            fn.completed     = [](ID3D12Fence *) -> UINT64 { return 0; };
        } else {
            auto      &fn       = const_cast<VulkanDeviceFunctions &>(static_cast<VulkanDevice *>(device)->GetDeviceFn());
            const auto saved    = fn.vkGetFenceStatus;
            restoreFence        = [&fn, saved] { fn.vkGetFenceStatus = saved; };
            fn.vkGetFenceStatus = PendingSlotQuery;
        }
        auto products = PreparePayload(round * 11);
        ASSERT_TRUE(products);
        ASSERT_EQ(products->records.size(), 2u);
        std::weak_ptr<const PrepareProducts>     weak = products;
        std::array<std::array<std::byte, 64>, 2> expected;
        std::array<SubmissionToken, 2>           submitted;
        for (uint32_t slotIdx = 0; slotIdx < 2; ++slotIdx) {
            auto begin = frameContext->BeginSlot();
            ASSERT_TRUE(std::holds_alternative<BackendFrameSlot>(begin));
            const auto slot  = std::get<BackendFrameSlot>(begin);
            auto       bytes = products->Read(products->records[slotIdx]);
            ASSERT_EQ(bytes.size(), 64u);
            std::memcpy(expected[slotIdx].data(), bytes.data(), 64);
            ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(backend->WriteHostBuffer(buffers[slotIdx].upload, 0, bytes)));

            FrameGraphBuilder builder;
            const auto        src = std::get<GraphBufferHandle>(
                ImportBackendBuffer(builder, *backend, buffers[slotIdx].upload, CopyBufferState::HOST_WRITE, CopyBufferState::HOST_WRITE, true));
            const auto dst = std::get<GraphBufferHandle>(
                ImportBackendBuffer(builder, *backend, buffers[slotIdx].readback, CopyBufferState::HOST_READ, CopyBufferState::HOST_READ, false));
            ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(builder.Copy({src, dst, 0, 0, 32})));
            ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(builder.Copy({src, dst, 32, 32, 32})));
            ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(builder.Export({dst, 0, 64})));
            ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(builder.KeepAlive(products)));
            auto graph    = std::get<std::shared_ptr<const FrozenFrameGraph>>(builder.Freeze());
            auto compiled = frameContext->Compile(slot, std::move(graph));
            ASSERT_TRUE(std::holds_alternative<std::unique_ptr<BackendCompiledFrame>>(compiled));
            auto plan       = std::move(std::get<std::unique_ptr<BackendCompiledFrame>>(compiled));
            auto dispatched = frameContext->Dispatch(plan, nullptr);
            ASSERT_TRUE(std::holds_alternative<EncodingTicket>(dispatched));
            auto collected = frameContext->TryCollect(std::get<EncodingTicket>(dispatched));
            ASSERT_TRUE(std::holds_alternative<std::unique_ptr<RecordedFrame>>(collected));
            auto recorded = std::move(std::get<std::unique_ptr<RecordedFrame>>(collected));
            EXPECT_TRUE(std::holds_alternative<FrameError>(frameContext->Discard(slot)));
            ReadbackRequest rbReq  = MakeBufferReadback(buffers[slotIdx].readback, 64, 0, slotIdx + 1);
            const auto      result = frameContext->Submit(recorded, {}, std::span{&rbReq, 1});
            ASSERT_TRUE(std::holds_alternative<SubmissionAccepted>(result));
            EXPECT_FALSE(recorded);
            submitted[slotIdx] = std::get<SubmissionAccepted>(result).token;
            EXPECT_TRUE(std::holds_alternative<FrameError>(frameContext->Discard(slot)));
        }
        products.reset();
        EXPECT_FALSE(weak.expired());
        EXPECT_TRUE(std::holds_alternative<FrameBusy>(frameContext->BeginSlot()));
        std::array<FrameCompletion, 2> pending;
        EXPECT_EQ(frameContext->PollCompleted(pending), 0u);
        EXPECT_EQ(frameContext->PollCompleted({}), 0u);
        restoreFence();
        restoreFence = {};
        frameContext->WaitIdle();
        EXPECT_EQ(frameContext->PollCompleted({}), 0u);
        EXPECT_FALSE(weak.expired());
        EXPECT_TRUE(std::holds_alternative<FrameBusy>(frameContext->BeginSlot()));
        auto completions = Collect(1);
        ASSERT_EQ(completions.size(), 1u);
        EXPECT_FALSE(weak.expired());
        auto remaining = Collect(1);
        completions.insert(completions.end(), remaining.begin(), remaining.end());
        ASSERT_EQ(completions.size(), 2u);
        for (const auto &completion : completions) {
            EXPECT_EQ(completion.status, FrameCompletionStatus::COMPLETE);
            EXPECT_TRUE(completion.token == submitted[0] || completion.token == submitted[1]);
        }
        EXPECT_NE(completions[0].token, completions[1].token);
        EXPECT_EQ(frameContext->PollCompleted(pending), 0u);
        EXPECT_TRUE(weak.expired());
        const auto completedReadbacks = frameContext->ConsumeReadbacks();
        ASSERT_EQ(completedReadbacks.size(), 2u);
        for (size_t slotIdx = 0; slotIdx < buffers.size(); ++slotIdx) {
            const auto it = std::find_if(completedReadbacks.begin(), completedReadbacks.end(),
                                         [&](const CompletedReadback &rb) { return rb.requestId == slotIdx + 1; });
            ASSERT_NE(it, completedReadbacks.end());
            ASSERT_TRUE(it->succeeded);
            ASSERT_EQ(it->payload.size(), 64u);
            EXPECT_EQ(std::memcmp(it->payload.data(), expected[slotIdx].data(), 64), 0);
        }
    }
}

TEST_P(FrameSlots, RejectedRecordingPreservesOwnershipAndDiscardAllowsReuse)
{
    auto begin = frameContext->BeginSlot();
    ASSERT_TRUE(std::holds_alternative<BackendFrameSlot>(begin));
    auto               slot     = std::get<BackendFrameSlot>(begin);
    auto               lifetime = std::make_shared<int>(17);
    std::weak_ptr<int> weak     = lifetime;
    auto               recorded = RecordMinimal(slot, lifetime);
    ASSERT_TRUE(recorded);
    lifetime.reset();
    auto other = CreateTestBackend(*device);
    ASSERT_TRUE(other);
    auto otherCtx = CreateTestFrameContext(*other);
    ASSERT_TRUE(otherCtx);
    auto wrong = otherCtx->Submit(recorded);
    ASSERT_TRUE(std::holds_alternative<SubmissionRejected>(wrong));
    EXPECT_EQ(std::get<SubmissionRejected>(wrong).error.code, FrameErrorCode::WRONG_CONTEXT);
    ResetTestFrameContext(otherCtx);
    const SurfacePresentItem bogusPresent{SurfaceHandle{999, 1}, 1};
    auto                     result = frameContext->Submit(recorded, std::span{&bogusPresent, 1});
    ASSERT_TRUE(std::holds_alternative<SubmissionRejected>(result));
    EXPECT_EQ(std::get<SubmissionRejected>(result).error.code, FrameErrorCode::STALE_LEASE);
    ASSERT_TRUE(recorded);
    EXPECT_FALSE(weak.expired());
    EXPECT_TRUE(std::holds_alternative<FrameError>(frameContext->Discard(slot)));
    recorded.reset();
    EXPECT_TRUE(weak.expired());
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(frameContext->Discard(slot)));
    for (int i = 0; i < 3; ++i) {
        begin = frameContext->BeginSlot();
        ASSERT_TRUE(std::holds_alternative<BackendFrameSlot>(begin));
        slot     = std::get<BackendFrameSlot>(begin);
        recorded = RecordMinimal(slot);
        ASSERT_TRUE(recorded);
        ASSERT_TRUE(std::holds_alternative<SubmissionAccepted>(frameContext->Submit(recorded)));
        auto completed = Collect(1);
        ASSERT_EQ(completed.size(), 1u);
        EXPECT_EQ(completed[0].status, FrameCompletionStatus::COMPLETE);
    }
}

TEST_P(FrameSlots, InvalidCreationAndNullGraphCallsAreExplicit)
{
    RenderBackendInit badContexts{};
    badContexts.maxFrameContexts = 0;
    EXPECT_TRUE(std::holds_alternative<FrameError>(device->CreateRenderBackend(badContexts)));
    RenderBackendInit badAliasing{};
    badAliasing.transientAliasingMode = TransientAliasingMode::END;
    EXPECT_TRUE(std::holds_alternative<FrameError>(device->CreateRenderBackend(badAliasing)));
    FrameContextInit badInflight{};
    badInflight.inflightFrames = 0;
    EXPECT_TRUE(std::holds_alternative<FrameError>(backend->CreateFrameContext(badInflight)));
    FrameContextInit badRecordings{};
    badRecordings.maxRecordingsPerSlot = 0;
    EXPECT_TRUE(std::holds_alternative<FrameError>(backend->CreateFrameContext(badRecordings)));

    auto begin = frameContext->BeginSlot();
    ASSERT_TRUE(std::holds_alternative<BackendFrameSlot>(begin));
    const auto slot    = std::get<BackendFrameSlot>(begin);
    const auto compile = frameContext->Compile(slot, {});
    ASSERT_TRUE(std::holds_alternative<FrameError>(compile));
    EXPECT_EQ(std::get<FrameError>(compile).code, FrameErrorCode::INVALID_ARGUMENT);
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(frameContext->Discard(slot)));
}

TEST_P(VulkanFrameSlots, VulkanResetAndRejectedSubmitCanRetrySameRecording)
{
    auto   &fn     = const_cast<VulkanDeviceFunctions &>(static_cast<VulkanDevice *>(device)->GetDeviceFn());
    auto    reset  = fn.vkResetFences;
    auto    submit = fn.vkQueueSubmit2;
    Finally restore{[&] {
        fn.vkResetFences  = reset;
        fn.vkQueueSubmit2 = submit;
    }};
    fn.vkResetFences = UnexpectedSlotFenceReset;
    for (int i = 0; i < 4; ++i) {
        auto begin = frameContext->BeginSlot();
        ASSERT_TRUE(std::holds_alternative<BackendFrameSlot>(begin));
        ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(frameContext->Discard(std::get<BackendFrameSlot>(begin))));
    }
    auto begin = frameContext->BeginSlot();
    ASSERT_TRUE(std::holds_alternative<BackendFrameSlot>(begin));
    const auto     slot           = std::get<BackendFrameSlot>(begin);
    const uint64_t expectedSerial = frameContext->ExpectedValue(slot);
    EXPECT_EQ(expectedSerial, 5u);
    auto recorded = RecordMinimal(slot);
    ASSERT_TRUE(recorded);
    fn.vkResetFences = FailedSlotReset;
    auto result      = frameContext->Submit(recorded);
    ASSERT_TRUE(std::holds_alternative<SubmissionRejected>(result));
    EXPECT_EQ(std::get<SubmissionRejected>(result).error.cause.nativeCode, VK_ERROR_OUT_OF_HOST_MEMORY);
    EXPECT_TRUE(recorded);
    fn.vkResetFences  = reset;
    fn.vkQueueSubmit2 = RejectSlotSubmit;
    result            = frameContext->Submit(recorded);
    ASSERT_TRUE(std::holds_alternative<SubmissionRejected>(result));
    EXPECT_EQ(std::get<SubmissionRejected>(result).error.cause.code, GpuErrorCode::OUT_OF_MEMORY);
    EXPECT_TRUE(recorded);
    std::array<FrameCompletion, 2> completions;
    EXPECT_EQ(frameContext->PollCompleted(completions), 0u);
    fn.vkQueueSubmit2 = submit;
    result            = frameContext->Submit(recorded);
    ASSERT_TRUE(std::holds_alternative<SubmissionAccepted>(result));
    EXPECT_FALSE(recorded);
    EXPECT_EQ(std::get<SubmissionAccepted>(result).token.serial, expectedSerial);
    EXPECT_EQ(Collect(1).size(), 1u);
}

TEST_P(VulkanFrameSlots, VulkanDeviceLostSubmitRejectsFailFastAndDrainsOnTeardown)
{
    auto   &fn     = const_cast<VulkanDeviceFunctions &>(static_cast<VulkanDevice *>(device)->GetDeviceFn());
    auto    submit = fn.vkQueueSubmit2;
    Finally restore{[&] { fn.vkQueueSubmit2 = submit; }};
    auto    begin = frameContext->BeginSlot();
    ASSERT_TRUE(std::holds_alternative<BackendFrameSlot>(begin));
    const auto         slot     = std::get<BackendFrameSlot>(begin);
    auto               lifetime = std::make_shared<int>(23);
    std::weak_ptr<int> weak     = lifetime;
    auto               recorded = RecordMinimal(slot, lifetime);
    ASSERT_TRUE(recorded);
    lifetime.reset();
    fn.vkQueueSubmit2 = DeviceLostSlotSubmit;
    auto result       = frameContext->Submit(recorded);
    ASSERT_TRUE(std::holds_alternative<SubmissionRejected>(result));
    const auto &err = std::get<SubmissionRejected>(result).error;
    EXPECT_EQ(err.code, FrameErrorCode::DEVICE_LOST);
    EXPECT_EQ(err.cause.nativeCode, VK_ERROR_DEVICE_LOST);
    fn.vkQueueSubmit2 = submit;
    recorded.reset();
    EXPECT_TRUE(weak.expired());
    EXPECT_EQ(std::get<FrameError>(frameContext->BeginSlot()).code, FrameErrorCode::DEVICE_LOST);
    ResetTestFrameContext(frameContext);
    backend.reset();
}

INSTANTIATE_TEST_SUITE_P(WindowsBackends, FrameSlots, testing::Values(API::VULKAN, API::DX12));

INSTANTIATE_TEST_SUITE_P(VulkanNative, VulkanFrameSlots, testing::Values(API::VULKAN));
