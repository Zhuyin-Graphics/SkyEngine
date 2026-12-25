//
// Created on 2026/10/16.
//

#include "GpuTestSupport.h"

#include "graph/FrameGraphBuilder.h"
#include <D3D12Device.h>
#include <d3d12sdklayers.h>
#include <rdg/D3D12RenderBackend.h>
#include <rdg/VulkanRenderBackend.h>

namespace {
    VkResult           allocationFault = VK_SUCCESS;
    VkResult VKAPI_PTR FailPoolCreate(VkDevice, const VkDescriptorPoolCreateInfo *, const VkAllocationCallbacks *, VkDescriptorPool *)
    {
        return allocationFault;
    }
    VkResult VKAPI_PTR FailSetAllocate(VkDevice, const VkDescriptorSetAllocateInfo *, VkDescriptorSet *)
    {
        return allocationFault;
    }
    VkResult VKAPI_PTR FailPoolReset(VkDevice, VkDescriptorPool, VkDescriptorPoolResetFlags)
    {
        return allocationFault;
    }
    HRESULT FailHeapCreate(ID3D12Device *, const D3D12_DESCRIPTOR_HEAP_DESC *, ID3D12DescriptorHeap **)
    {
        return allocationFault == VK_ERROR_DEVICE_LOST ? DXGI_ERROR_DEVICE_REMOVED : E_OUTOFMEMORY;
    }
    class FrameAllocations : public testing::TestWithParam<uint32_t> {
    protected:
        void SetUp() override
        {
            device = gputest::AcquireSharedDevice(GetParam() == 2 ? API::DX12 : API::VULKAN, GetParam() != 1);
            ASSERT_TRUE(device);
            if (GetParam() == 2) {
                ASSERT_TRUE(SUCCEEDED(static_cast<D3D12Device *>(device)->GetNativeHandle()->QueryInterface(IID_PPV_ARGS(&debug))));
                debug->ClearStoredMessages();
            }
            info.inflightFrames      = 2;
            info.uploadPageBytes     = 4096;
            info.maxUploadBytes      = 4096;
            info.resourceDescriptors = 2;
            info.samplerDescriptors  = 1;
            info.descriptorSets      = 3;
            info.renderTargets       = 2;
            framePool                = std::make_unique<ThreadPool>(2);
            Reset();
        }
        void TearDown() override
        {
            if (context)
                context->WaitIdle();
            context.reset();
            framePool.reset();
            shader.Reset(nullptr);
            debug.Reset();
            gputest::ReleaseSharedDevice(device);
            device = nullptr;
        }
        void Reset()
        {
            context = CreateTestBackend(*device, info);
            ASSERT_TRUE(context);
        }
        BackendFrameSlot Begin()
        {
            auto result = context->BeginFrameSlot();
            if (auto *slot = std::get_if<BackendFrameSlot>(&result))
                return *slot;
            ADD_FAILURE() << "BeginFrameSlot failed";
            return {};
        }
        BackendUploadSlice Write(BackendFrameSlot slot, std::span<const std::byte> data, uint64_t alignment = 1)
        {
            auto result = WriteUploadSlice(*context, slot, data, alignment);
            if (auto *slice = std::get_if<BackendUploadSlice>(&result))
                return *slice;
            ADD_FAILURE() << "AllocateFrameUpload failed";
            return {};
        }
        std::variant<FrameError, uint64_t> Descriptor(BackendFrameSlot slot, bool sampler = false, bool forceRtv = false)
        {
            if (GetParam() == 2) {
                const auto heapType = forceRtv  ? D3D12_DESCRIPTOR_HEAP_TYPE_RTV
                                      : sampler ? D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER
                                                : D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
                auto       result   = static_cast<D3D12RenderBackend *>(context.get())->AllocateDescriptors(slot, heapType, 1);
                if (auto *error = std::get_if<FrameError>(&result))
                    return *error;
                const auto &range = std::get<D3D12FrameDescriptors>(result);
                EXPECT_NE(range.cpu.ptr, 0u);
                if (!forceRtv)
                    EXPECT_NE(range.gpu.ptr, 0u);
                return forceRtv ? static_cast<uint64_t>(range.cpu.ptr) : range.gpu.ptr;
            }
            if (!shader) {
                const auto vs = CompileGpuFunction(*device, kGpuAllocationSource, ShaderStageFlagBit::VS, "VSMain");
                const auto fs = CompileGpuFunction(*device, kGpuAllocationSource, ShaderStageFlagBit::FS, "PSMain");
                if (!vs || !fs)
                    return FrameError{FrameErrorCode::COMPILE_FAILED};
                Shader::Descriptor descriptor{};
                descriptor.vs = vs.Get();
                descriptor.ps = fs.Get();
                shader        = device->CreateShader(descriptor);
                if (!shader)
                    return FrameError{FrameErrorCode::COMPILE_FAILED};
            }
            auto result = static_cast<VulkanRenderBackend *>(context.get())->AllocateDescriptorSet(slot, *shader, sampler ? 1 : 0);
            if (auto *error = std::get_if<FrameError>(&result))
                return *error;
            return reinterpret_cast<uint64_t>(std::get<VkDescriptorSet>(result));
        }
        BufferHandle Readback()
        {
            return CreateBackendBuffer(*context, 64, BufferUsageFlagBit::TRANSFER_DST,
                                       GetParam() == 2 ? MemoryType::GPU_TO_CPU : MemoryType::CPU_ONLY);
        }
        std::shared_ptr<const FrozenFrameGraph> CopyGraph(const BackendUploadSlice &slice, BufferHandle readback, bool exported = true)
        {
            FrameGraphBuilder builder;
            const auto        src = std::get<GraphBufferHandle>(
                ImportBackendBuffer(builder, *context, slice.buffer, CopyBufferState::HOST_WRITE, CopyBufferState::HOST_WRITE, true));
            const auto dst = std::get<GraphBufferHandle>(
                ImportBackendBuffer(builder, *context, readback, CopyBufferState::HOST_READ, CopyBufferState::HOST_READ, false));
            EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(builder.Copy({src, dst, slice.offset, 0, 64})));
            if (exported)
                EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(builder.Export({dst, 0, 64})));
            return std::get<std::shared_ptr<const FrozenFrameGraph>>(builder.Freeze());
        }
        std::unique_ptr<RecordedFrame> RecordCopy(BackendFrameSlot slot, const BackendUploadSlice &slice, BufferHandle readback)
        {
            auto  compiled = context->CompileFrame(slot, CopyGraph(slice, readback));
            auto *plan     = std::get_if<std::unique_ptr<BackendCompiledFrame>>(&compiled);
            if (!plan) {
                ADD_FAILURE() << "CompileFrame failed";
                return {};
            }
            auto  dispatched = context->DispatchEncode(*plan, framePool.get());
            auto *ticket     = std::get_if<EncodingTicket>(&dispatched);
            if (!ticket) {
                ADD_FAILURE() << "DispatchEncode failed";
                return {};
            }
            auto       collected = context->TryCollectEncode(*ticket);
            const auto start     = std::chrono::steady_clock::now();
            const auto deadline  = start + 5s;
            while (std::holds_alternative<FramePending>(collected) && std::chrono::steady_clock::now() < deadline) {
                gputest::PollWait(start);
                collected = context->TryCollectEncode(*ticket);
            }
            auto *recording = std::get_if<std::unique_ptr<RecordedFrame>>(&collected);
            if (!recording) {
                ADD_FAILURE() << "TryCollectEncode failed";
                return {};
            }
            return std::move(*recording);
        }
        void Complete(size_t expected)
        {
            context->WaitIdle();
            std::array<FrameCompletion, 2> results;
            const auto                     count = context->PollCompletedFrames(results);
            ASSERT_EQ(count, expected);
            for (size_t i = 0; i < count; ++i)
                EXPECT_EQ(results[i].status, FrameCompletionStatus::COMPLETE);
        }
        Device                         *device = nullptr;
        RenderBackendInit               info;
        std::unique_ptr<IRenderBackend> context;
        std::unique_ptr<ThreadPool>     framePool;
        ShaderPtr                       shader;
        ComPtr<ID3D12InfoQueue>         debug;
    };
} // namespace

TEST_P(FrameAllocations, CheckedRangesAndViewConstantsShareOneLease)
{
    const auto                slot = Begin();
    std::array<std::byte, 96> data;
    data.fill(std::byte{0x35});
    auto first = Write(slot, std::span(data).first(33), 16);
    ASSERT_TRUE(first.buffer.IsValid());
    EXPECT_EQ(first.offset, 0u);
    auto wrong = slot;
    ++wrong.epoch;
    EXPECT_EQ(std::get<FrameError>(context->AllocateFrameUpload(wrong, data.size(), 16)).code, FrameErrorCode::WRONG_CONTEXT);
    wrong = slot;
    ++wrong.generation;
    EXPECT_EQ(std::get<FrameError>(context->AllocateFrameUpload(wrong, data.size(), 16)).code, FrameErrorCode::STALE_LEASE);
    EXPECT_EQ(std::get<FrameError>(context->AllocateFrameUpload(slot, data.size(), 3)).code, FrameErrorCode::INVALID_ARGUMENT);
    EXPECT_EQ(std::get<FrameError>(context->AllocateFrameUpload(slot, 0, 16)).code, FrameErrorCode::INVALID_ARGUMENT);
    EXPECT_EQ(std::get<FrameError>(context->AllocateFrameUpload(slot, data.size(), uint64_t{1} << 63)).code, FrameErrorCode::OUT_OF_MEMORY);
    auto second = Write(slot, std::span(data).first(31), 16);
    EXPECT_EQ(second.buffer, first.buffer);
    EXPECT_EQ(second.offset, 48u);
    const auto alignment = context->GetCapabilities().minUniformBufferOffsetAlignment;
    auto       uniform1  = Write(slot, std::span(data).first(13), alignment);
    auto       uniform2  = Write(slot, std::span(data).first(13), alignment);
    ASSERT_TRUE(uniform1.buffer.IsValid() && uniform2.buffer.IsValid());
    EXPECT_EQ(uniform1.buffer, first.buffer);
    EXPECT_EQ(uniform1.offset % alignment, 0u);
    EXPECT_EQ(uniform2.offset % alignment, 0u);
    EXPECT_EQ(uniform2.offset, uniform1.offset + alignment);
    EXPECT_EQ(std::memcmp(uniform1.cpuPtr, data.data(), 13), 0);
    // Exhaust remaining 4096-byte page budget and verify OUT_OF_MEMORY.
    EXPECT_EQ(std::get<FrameError>(context->AllocateFrameUpload(slot, 4096, 16)).code, FrameErrorCode::OUT_OF_MEMORY);
    EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(context->DiscardFrameSlot(slot)));
}

TEST_P(FrameAllocations, UploadOnlyGraphFreezesAllocationsAndOwnsCopiedPayload)
{
    auto                      slot = Begin();
    std::array<std::byte, 64> data;
    data.fill(std::byte{0x59});
    auto slice    = Write(slot, data);
    auto readback = Readback();
    ASSERT_TRUE(slice.buffer.IsValid() && readback.IsValid());
    data.fill(std::byte{0});
    auto compiled = context->CompileFrame(slot, CopyGraph(slice, readback));
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<BackendCompiledFrame>>(compiled));
    auto plan = std::move(std::get<std::unique_ptr<BackendCompiledFrame>>(compiled));
    EXPECT_EQ(std::get<FrameError>(context->AllocateFrameUpload(slot, data.size(), 16)).code, FrameErrorCode::INVALID_STATE);
    EXPECT_EQ(std::get<FrameError>(Descriptor(slot)).code, FrameErrorCode::INVALID_STATE);
    auto dispatched = context->DispatchEncode(plan, framePool.get());
    ASSERT_TRUE(std::holds_alternative<EncodingTicket>(dispatched));
    auto       ticket    = std::get<EncodingTicket>(dispatched);
    auto       collected = context->TryCollectEncode(ticket);
    const auto start     = std::chrono::steady_clock::now();
    const auto deadline  = start + 5s;
    while (std::holds_alternative<FramePending>(collected) && std::chrono::steady_clock::now() < deadline) {
        gputest::PollWait(start);
        collected = context->TryCollectEncode(ticket);
    }
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<RecordedFrame>>(collected));
    auto            recording = std::move(std::get<std::unique_ptr<RecordedFrame>>(collected));
    ReadbackRequest rbReq     = MakeBufferReadback(readback, 64, 0, 1);
    ASSERT_TRUE(std::holds_alternative<SubmissionAccepted>(context->SubmitFrame(recording, {}, std::span{&rbReq, 1})));
    EXPECT_TRUE(std::holds_alternative<FrameError>(context->AllocateFrameUpload(slot, data.size(), 16)));
    Complete(1);
    data.fill(std::byte{0x59});
    const auto bytes = TakeReadbackBytes(*context, 1);
    ASSERT_EQ(bytes.size(), data.size());
    EXPECT_EQ(std::memcmp(bytes.data(), data.data(), data.size()), 0);
}

TEST_P(FrameAllocations, TwoInflightSlotsSurviveEmptyAndSkippedOutputs)
{
    std::array<BufferHandle, 2>       readbacks;
    std::array<BackendUploadSlice, 2> slices;
    std::array<BackendFrameSlot, 2>   slots;
    std::array<uint64_t, 2>           descriptors{};
    std::array<std::byte, 64>         data;
    // Hold fence queries PENDING while verifying two simultaneously in-flight slots.
    std::function<void()> restoreFence;
    Finally               cleanup{[&] {
        if (restoreFence)
            restoreFence();
        if (context)
            context->WaitIdle();
    }};
    if (GetParam() == 2) {
        auto      &fn    = const_cast<D3D12Functions &>(static_cast<D3D12Device *>(device)->GetFunctions());
        const auto saved = fn.completed;
        restoreFence     = [&fn, saved] { fn.completed = saved; };
        fn.completed     = [](ID3D12Fence *) -> UINT64 { return 0; };
    } else {
        auto      &fn       = const_cast<VulkanDeviceFunctions &>(static_cast<VulkanDevice *>(device)->GetDeviceFn());
        const auto saved    = fn.vkGetFenceStatus;
        restoreFence        = [&fn, saved] { fn.vkGetFenceStatus = saved; };
        fn.vkGetFenceStatus = [](VkDevice, VkFence) -> VkResult { return VK_NOT_READY; };
    }
    for (uint32_t frame = 0; frame < 2; ++frame) {
        const auto slot = Begin();
        slots[frame]    = slot;
        data.fill(static_cast<std::byte>(frame + 31));
        slices[frame]    = Write(slot, data);
        readbacks[frame] = Readback();
        ASSERT_TRUE(slices[frame].buffer.IsValid() && readbacks[frame].IsValid());
        auto allocated = Descriptor(slot);
        ASSERT_TRUE(std::holds_alternative<uint64_t>(allocated));
        descriptors[frame] = std::get<uint64_t>(allocated);
        auto recording     = RecordCopy(slot, slices[frame], readbacks[frame]);
        ASSERT_TRUE(recording);
        ReadbackRequest rbReq = MakeBufferReadback(readbacks[frame], 64, 0, frame + 1);
        ASSERT_TRUE(std::holds_alternative<SubmissionAccepted>(context->SubmitFrame(recording, {}, std::span{&rbReq, 1})));
        if (frame == 0) {
            for (uint32_t skip = 0; skip < 5; ++skip) {
                const auto idle = Begin();
                EXPECT_NE(idle.slot, slot.slot);
                if (skip & 1) {
                    const auto unused = Write(idle, data);
                    EXPECT_TRUE(
                        std::holds_alternative<FrameNoWork>(context->CompileFrame(idle, CopyGraph(unused, readbacks[1] = Readback(), false))));
                } else {
                    FrameGraphBuilder empty;
                    EXPECT_TRUE(std::holds_alternative<FrameNoWork>(
                        context->CompileFrame(idle, std::get<std::shared_ptr<const FrozenFrameGraph>>(empty.Freeze()))));
                }
                EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(context->DiscardFrameSlot(idle)));
            }
        }
    }
    EXPECT_NE(slices[0].buffer, slices[1].buffer);
    EXPECT_NE(descriptors[0], descriptors[1]);
    EXPECT_TRUE(std::holds_alternative<FrameBusy>(context->BeginFrameSlot()));
    std::array<FrameCompletion, 2> pending;
    EXPECT_EQ(context->PollCompletedFrames(pending), 0u);
    restoreFence();
    restoreFence = {};
    Complete(2);
    const auto completedReadbacks = context->ConsumeCompletedReadbacks();
    ASSERT_EQ(completedReadbacks.size(), 2u);
    for (uint32_t i = 0; i < 2; ++i) {
        data.fill(static_cast<std::byte>(i + 31));
        const auto it = std::find_if(completedReadbacks.begin(), completedReadbacks.end(),
                                     [&](const CompletedReadback &rb) { return rb.requestId == i + 1; });
        ASSERT_NE(it, completedReadbacks.end());
        ASSERT_TRUE(it->succeeded);
        ASSERT_EQ(it->payload.size(), data.size());
        EXPECT_EQ(std::memcmp(it->payload.data(), data.data(), data.size()), 0);
    }
    auto reused = Begin();
    EXPECT_GT(reused.generation, slots[reused.slot].generation);
    EXPECT_TRUE(std::holds_alternative<FrameError>(context->AllocateFrameUpload(slots[reused.slot], data.size(), 16)));
    EXPECT_EQ(Write(reused, data).offset, 0u);
    EXPECT_TRUE(std::holds_alternative<uint64_t>(Descriptor(reused)));
    EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(context->DiscardFrameSlot(reused)));
}

TEST_P(FrameAllocations, DescriptorBudgetsResetOnlyWithANewLease)
{
    info.inflightFrames = 1;
    Reset();
    BackendFrameSlot previous;
    for (uint32_t round = 0; round < 3; ++round) {
        auto slot = Begin();
        EXPECT_GT(slot.generation, previous.generation);
        if (previous.generation)
            EXPECT_EQ(std::get<FrameError>(Descriptor(previous)).code, FrameErrorCode::STALE_LEASE);
        auto first = Descriptor(slot), second = Descriptor(slot);
        ASSERT_TRUE(std::holds_alternative<uint64_t>(first) && std::holds_alternative<uint64_t>(second));
        EXPECT_NE(std::get<uint64_t>(first), std::get<uint64_t>(second));
        EXPECT_EQ(std::get<FrameError>(Descriptor(slot)).code, FrameErrorCode::OUT_OF_MEMORY);
        EXPECT_TRUE(std::holds_alternative<uint64_t>(Descriptor(slot, true)));
        EXPECT_EQ(std::get<FrameError>(Descriptor(slot, true)).code, FrameErrorCode::OUT_OF_MEMORY);
        EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(context->DiscardFrameSlot(slot)));
        previous = slot;
    }
}

INSTANTIATE_TEST_SUITE_P(NativeModes, FrameAllocations, testing::Values(0u, 2u));

TEST_P(FrameAllocations, NativeDescriptorFailuresPreserveBudgetsAndCloseLostContexts)
{
    info.inflightFrames = 1;
    // On SM6.6+ DX12, CBV_SRV_UAV uses the pre-allocated unified bindless heap while RTV heaps are created lazily.
    const bool dxUseRtv = GetParam() == 2 && device->GetCapability().bindlessCapability == BindlessCapability::INDEX_HEAP;
    for (bool lost : {false, true}) {
        Reset();
        const auto slot = Begin();
        allocationFault = lost ? VK_ERROR_DEVICE_LOST : VK_ERROR_OUT_OF_HOST_MEMORY;
        if (GetParam() == 2) {
            auto      &fn    = const_cast<D3D12Functions &>(static_cast<D3D12Device *>(device)->GetFunctions());
            const auto saved = fn.createDescriptorHeap;
            Finally    restore{[&] { fn.createDescriptorHeap = saved; }};
            fn.createDescriptorHeap = FailHeapCreate;
            const auto result       = Descriptor(slot, false, dxUseRtv);
            ASSERT_TRUE(std::holds_alternative<FrameError>(result));
            const auto &error = std::get<FrameError>(result);
            EXPECT_EQ(error.cause.code, lost ? GpuErrorCode::DEVICE_LOST : GpuErrorCode::OUT_OF_MEMORY);
            EXPECT_EQ(error.cause.nativeCode, lost ? DXGI_ERROR_DEVICE_REMOVED : E_OUTOFMEMORY);
        } else {
            auto      &fn    = const_cast<VulkanDeviceFunctions &>(static_cast<VulkanDevice *>(device)->GetDeviceFn());
            const auto saved = fn.vkCreateDescriptorPool;
            Finally    restore{[&] { fn.vkCreateDescriptorPool = saved; }};
            fn.vkCreateDescriptorPool = FailPoolCreate;
            const auto result         = Descriptor(slot);
            ASSERT_TRUE(std::holds_alternative<FrameError>(result));
            EXPECT_EQ(std::get<FrameError>(result).cause.nativeCode, allocationFault);
        }
        if (!lost) {
            EXPECT_TRUE(std::holds_alternative<uint64_t>(Descriptor(slot, false, dxUseRtv)));
            if (GetParam() != 2) {
                auto      &fn    = const_cast<VulkanDeviceFunctions &>(static_cast<VulkanDevice *>(device)->GetDeviceFn());
                const auto saved = fn.vkAllocateDescriptorSets;
                Finally    restore{[&] { fn.vkAllocateDescriptorSets = saved; }};
                fn.vkAllocateDescriptorSets = FailSetAllocate;
                EXPECT_EQ(std::get<FrameError>(Descriptor(slot)).cause.nativeCode, allocationFault);
            }
            EXPECT_TRUE(std::holds_alternative<uint64_t>(Descriptor(slot, false, dxUseRtv)));
            EXPECT_EQ(std::get<FrameError>(Descriptor(slot, false, dxUseRtv)).code, FrameErrorCode::OUT_OF_MEMORY);
            EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(context->DiscardFrameSlot(slot)));
        } else {
            EXPECT_EQ(std::get<FrameError>(Descriptor(slot, false, dxUseRtv)).code, FrameErrorCode::DEVICE_LOST);
            EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(context->DiscardFrameSlot(slot)));
            EXPECT_EQ(std::get<FrameError>(context->BeginFrameSlot()).code, FrameErrorCode::DEVICE_LOST);
            continue;
        }
        if (GetParam() != 2) {
            auto      &fn    = const_cast<VulkanDeviceFunctions &>(static_cast<VulkanDevice *>(device)->GetDeviceFn());
            const auto saved = fn.vkResetDescriptorPool;
            {
                Finally restore{[&] { fn.vkResetDescriptorPool = saved; }};
                fn.vkResetDescriptorPool = FailPoolReset;
                EXPECT_EQ(std::get<FrameError>(context->BeginFrameSlot()).cause.nativeCode, allocationFault);
            }
            const auto next = Begin();
            EXPECT_EQ(next.generation, slot.generation + 1);
            EXPECT_TRUE(std::holds_alternative<uint64_t>(Descriptor(next)));
            EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(context->DiscardFrameSlot(next)));
            allocationFault = VK_ERROR_DEVICE_LOST;
            Finally restore{[&] { fn.vkResetDescriptorPool = saved; }};
            fn.vkResetDescriptorPool = FailPoolReset;
            EXPECT_EQ(std::get<FrameError>(context->BeginFrameSlot()).cause.nativeCode, allocationFault);
            EXPECT_EQ(std::get<FrameError>(context->BeginFrameSlot()).code, FrameErrorCode::DEVICE_LOST);
        }
    }
}
