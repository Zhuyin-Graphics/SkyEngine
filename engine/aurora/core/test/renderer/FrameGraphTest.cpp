#include "GpuTestSupport.h"

#include "graph/FrameGraphBuilder.h"
#include <D3D12Device.h>
#include <aurora/backend/IRenderBackend.h>
#include <aurora/rdg/FrameBindingLookup.h>
#include <aurora/rdg/FrameBindings.h>
#include <common/FrameObjectCache.h>

namespace {
    class AnalysisCustomEncoder final : public FrameCustomPassEncoder {
    public:
        FrameOperationResult Encode(FrameCustomPassContext &) const noexcept override
        {
            return FrameOperationComplete{};
        }
    };
    class CopyGraph : public testing::TestWithParam<API> {
    protected:
        void SetUp() override
        {
            ASSERT_TRUE(ResetDevice(true));
        }
        bool ResetDevice(bool dynamicRendering)
        {
            if (context)
                context->WaitIdle();
            context.reset();
            framePool.reset();
            if (device) {
                gputest::ReleaseSharedDevice(device);
                device = nullptr;
            }
            device = gputest::AcquireSharedDevice(GetParam(), dynamicRendering);
            if (!device)
                return false;
            RenderBackendInit init{};
            init.inflightFrames       = 2;
            init.maxRecordingsPerSlot = 2;
            context = CreateTestBackend(*device, init);
            framePool = std::make_unique<ThreadPool>(2);
            return context != nullptr;
        }
        void TearDown() override
        {
            if (context)
                context->WaitIdle();
            context.reset();
            framePool.reset();
            gputest::ReleaseSharedDevice(device);
            device = nullptr;
        }
        BufferHandle BufferOf(MemoryType memory, BufferUsageFlags usage, uint64_t size = 64)
        {
            return CreateBackendBuffer(*context, size, usage, memory);
        }
        GraphBufferHandle Import(FrameGraphBuilder &builder, BufferHandle buffer, CopyBufferState state, bool initialized)
        {
            auto result = ImportBackendBuffer(builder, *context, buffer, state, state, initialized);
            if (auto *handle = std::get_if<GraphBufferHandle>(&result))
                return *handle;
            ADD_FAILURE() << "Import failed";
            return {};
        }
        std::shared_ptr<const FrozenFrameGraph> Freeze(FrameGraphBuilder &builder)
        {
            auto result = builder.Freeze();
            if (auto *graph = std::get_if<std::shared_ptr<const FrozenFrameGraph>>(&result))
                return std::move(*graph);
            ADD_FAILURE() << "Freeze failed";
            return {};
        }
        BackendFrameSlot Begin()
        {
            auto result = context->BeginFrameSlot();
            if (auto *slot = std::get_if<BackendFrameSlot>(&result))
                return *slot;
            ADD_FAILURE() << "BeginFrameSlot failed";
            return {};
        }
        std::shared_ptr<const FrozenFrameGraph> SimpleGraph(bool exported = true)
        {
            FrameGraphBuilder builder;
            auto source      = Import(builder, BufferOf(MemoryType::CPU_ONLY, BufferUsageFlagBit::TRANSFER_SRC), CopyBufferState::HOST_WRITE, true);
            auto destination = Import(builder, BufferOf(MemoryType::GPU_ONLY, BufferUsageFlagBit::TRANSFER_DST), CopyBufferState::COMMON, false);
            EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(builder.Copy({source, destination, 0, 0, 64})));
            if (exported)
                EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(builder.Export({destination, 0, 64})));
            return Freeze(builder);
        }
        std::vector<FrameCompletion> Collect(size_t expected)
        {
            std::vector<FrameCompletion> result;
            const auto                   start    = std::chrono::steady_clock::now();
            const auto                   deadline = start + 5s;
            while (result.size() < expected && std::chrono::steady_clock::now() < deadline) {
                std::array<FrameCompletion, 1> output;
                if (context->PollCompletedFrames(output))
                    result.push_back(std::move(output[0]));
                else
                    gputest::PollWait(start);
            }
            return result;
        }
        Device                         *device = nullptr;
        std::unique_ptr<IRenderBackend> context;
        std::unique_ptr<ThreadPool>     framePool;
    };
    VkResult VKAPI_PTR RejectGraphBegin(VkCommandBuffer, const VkCommandBufferBeginInfo *)
    {
        return VK_ERROR_OUT_OF_HOST_MEMORY;
    }
} // namespace

TEST_P(CopyGraph, ResourceFreeCustomExecutesAndRetainsCallbackUntilRetirement)
{
    class Callback final : public FrameCustomPassEncoder {
    public:
        mutable uint32_t     calls = 0;
        bool                 fail  = false;
        FrameOperationResult Encode(FrameCustomPassContext &) const noexcept override
        {
            ++calls;
            if (fail)
                return FrameError{FrameErrorCode::ENCODE_FAILED, "Resource-free custom failure"};
            return FrameOperationComplete{};
        }
    };
    for (bool fail : {true, false}) {
        auto first  = std::make_shared<Callback>();
        auto second = std::make_shared<Callback>();
        first->fail = fail;
        FrameGraphData data;
        for (const auto &callback : {first, second}) {
            FrameCustomPass pass;
            pass.encoder    = callback;
            pass.sideEffect = true;
            data.passes.emplace_back(std::move(pass));
        }
        const auto slot     = Begin();
        auto       compiled = context->CompileFrame(slot, std::make_shared<const FrozenFrameGraph>(1, std::move(data)));
        ASSERT_TRUE(std::holds_alternative<std::unique_ptr<BackendCompiledFrame>>(compiled));
        auto plan       = std::move(std::get<std::unique_ptr<BackendCompiledFrame>>(compiled));
        auto dispatched = context->DispatchEncode(plan, nullptr);
        ASSERT_TRUE(std::holds_alternative<EncodingTicket>(dispatched));
        auto collected = context->TryCollectEncode(std::get<EncodingTicket>(dispatched));
        EXPECT_EQ(first->calls, 1u);
        EXPECT_EQ(second->calls, fail ? 0u : 1u);
        if (fail) {
            ASSERT_TRUE(std::holds_alternative<EncodingFailed>(collected));
            plan.reset();
            ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(context->DiscardFrameSlot(slot)));
        } else {
            ASSERT_TRUE(std::holds_alternative<std::unique_ptr<RecordedFrame>>(collected));
            auto recorded = std::move(std::get<std::unique_ptr<RecordedFrame>>(collected));
            ASSERT_TRUE(std::holds_alternative<SubmissionAccepted>(context->SubmitFrame(recorded)));
            std::weak_ptr<const Callback> weak = first;
            first.reset();
            second.reset();
            plan.reset();
            EXPECT_FALSE(weak.expired());
            EXPECT_EQ(Collect(1).size(), 1u);
            EXPECT_TRUE(weak.expired());
        }
    }
}

TEST_P(CopyGraph, CustomImportedBufferMustSupportItsDeclaredKind)
{
    for (const auto kind : {FrameBufferBindingKind::UNIFORM, FrameBufferBindingKind::STORAGE}) {
        FrameGraphData data;
        data.buffers.push_back({BufferOf(MemoryType::GPU_ONLY, BufferUsageFlagBit::TRANSFER_SRC), BufferUsageFlagBit::TRANSFER_SRC, 64,
                                CopyBufferState::COMMON, CopyBufferState::COMMON, true});
        FrameCustomPass pass;
        pass.encoder    = std::make_shared<AnalysisCustomEncoder>();
        pass.sideEffect = true;
        pass.buffers.push_back({0, 0, {{1, 0}, 0, 16}, 0, FrameAccessMode::READ, kind});
        data.passes.emplace_back(std::move(pass));
        const auto slot     = Begin();
        const auto compiled = context->CompileFrame(slot, std::make_shared<const FrozenFrameGraph>(1, std::move(data)));
        ASSERT_TRUE(std::holds_alternative<FrameError>(compiled));
        EXPECT_EQ(std::get<FrameError>(compiled).code, FrameErrorCode::INVALID_ARGUMENT);
        ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(context->DiscardFrameSlot(slot)));
    }
}

TEST_P(CopyGraph, InvalidDeclarationsFailBeforeAllocationEvenWithoutExports)
{
    for (const bool dynamicRendering : {true, false}) {
        if (GetParam() == API::DX12 && !dynamicRendering)
            continue;
        if (!dynamicRendering)
            ASSERT_TRUE(ResetDevice(false));
        const auto slot = Begin();
        for (bool compute : {false, true}) {
            FrameGraphBuilder builder;
            if (compute)
                ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(builder.Compute({})));
            else
                ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(builder.Custom({"native callback"})));
            auto compiled = context->CompileFrame(slot, Freeze(builder));
            ASSERT_TRUE(std::holds_alternative<FrameError>(compiled));
            EXPECT_EQ(std::get<FrameError>(compiled).code, FrameErrorCode::COMPILE_FAILED);
        }
        EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(context->DiscardFrameSlot(slot)));
    }
}

TEST_P(CopyGraph, SubmissionReleasesCpuGraphBeforeGpuRetirement)
{
    auto                                  graph    = SimpleGraph();
    std::weak_ptr<const FrozenFrameGraph> weak     = graph;
    const auto                            slot     = Begin();
    auto                                  compiled = context->CompileFrame(slot, graph);
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<BackendCompiledFrame>>(compiled));
    auto plan = std::move(std::get<std::unique_ptr<BackendCompiledFrame>>(compiled));
    graph.reset();
    auto dispatched = context->DispatchEncode(plan, nullptr);
    ASSERT_TRUE(std::holds_alternative<EncodingTicket>(dispatched));
    auto collected = context->TryCollectEncode(std::get<EncodingTicket>(dispatched));
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<RecordedFrame>>(collected));
    auto recorded = std::move(std::get<std::unique_ptr<RecordedFrame>>(collected));
    EXPECT_FALSE(weak.expired());
    ASSERT_TRUE(std::holds_alternative<SubmissionAccepted>(context->SubmitFrame(recorded)));
    EXPECT_TRUE(weak.expired());
    EXPECT_EQ(Collect(1).size(), 1u);
}

TEST_P(CopyGraph, NamedCopiesProfileOnlyLiveWorkAndPreserveContents)
{
    for (bool dynamicRendering : {true, false}) {
        if (!dynamicRendering && GetParam() != API::VULKAN)
            continue;
        ASSERT_TRUE(ResetDevice(dynamicRendering));
        for (bool profiling : {false, true}) {
            context.reset();
            RenderBackendInit info{};
            info.inflightFrames = 2;
            info.gpuProfiling   = profiling;
            context = CreateTestBackend(*device, info);
            ASSERT_TRUE(context);
            auto upload       = BufferOf(MemoryType::CPU_TO_GPU, BufferUsageFlagBit::TRANSFER_SRC);
            auto deviceBuffer = BufferOf(MemoryType::GPU_ONLY, BufferUsageFlagBit::TRANSFER_SRC | BufferUsageFlagBit::TRANSFER_DST);
            auto readback     = BufferOf(MemoryType::GPU_TO_CPU, BufferUsageFlagBit::TRANSFER_DST);
            ASSERT_TRUE(upload.IsValid() && deviceBuffer.IsValid() && readback.IsValid());
            std::array<uint32_t, 16> expected;
            for (uint32_t i = 0; i < expected.size(); ++i)
                expected[i] = i * 17 + 3;
            ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(context->WriteHostBuffer(upload, 0, std::as_bytes(std::span{expected}))));
            FrameGraphBuilder builder;
            const auto        src    = Import(builder, upload, CopyBufferState::HOST_WRITE, true);
            const auto        mid    = Import(builder, deviceBuffer, CopyBufferState::COMMON, false);
            const auto        dst    = Import(builder, readback, CopyBufferState::HOST_READ, false);
            const auto        unused = Import(builder, BufferOf(MemoryType::GPU_ONLY, BufferUsageFlagBit::TRANSFER_DST), CopyBufferState::COMMON, false);
            ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(builder.Copy({src, mid, 0, 0, 64, false, "test.transfer"})));
            ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(builder.Copy({mid, dst, 0, 0, 64})));
            ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(builder.Copy({src, unused, 0, 0, 64, false, "test.dead"})));
            ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(builder.Export({dst, 0, 64})));
            const auto graph    = Freeze(builder);
            const auto slot     = Begin();
            auto       compiled = context->CompileFrame(slot, graph);
            ASSERT_TRUE(std::holds_alternative<std::unique_ptr<BackendCompiledFrame>>(compiled));
            auto       plan       = std::move(std::get<std::unique_ptr<BackendCompiledFrame>>(compiled));
            const auto dispatched = context->DispatchEncode(plan, framePool.get());
            ASSERT_TRUE(std::holds_alternative<EncodingTicket>(dispatched));
            auto       collected = context->TryCollectEncode(std::get<EncodingTicket>(dispatched));
            const auto deadline  = std::chrono::steady_clock::now() + 5s;
            while (std::holds_alternative<FramePending>(collected) && std::chrono::steady_clock::now() < deadline) {
                std::this_thread::yield();
                collected = context->TryCollectEncode(std::get<EncodingTicket>(dispatched));
            }
            ASSERT_TRUE(std::holds_alternative<std::unique_ptr<RecordedFrame>>(collected));
            auto            recording = std::move(std::get<std::unique_ptr<RecordedFrame>>(collected));
            ReadbackRequest rbReq     = MakeBufferReadback(readback, sizeof(expected), 0, 1);
            ASSERT_TRUE(std::holds_alternative<SubmissionAccepted>(context->SubmitFrame(recording, {}, std::span{&rbReq, 1})));
            const auto complete = Collect(1);
            ASSERT_EQ(complete.size(), 1u);
            ASSERT_EQ(complete[0].status, FrameCompletionStatus::COMPLETE);
            if (profiling) {
                const auto *profile = std::get_if<FrameGpuProfile>(&complete[0].gpuProfile);
                ASSERT_TRUE(profile);
                ASSERT_EQ(profile->intervals.size(), 1u);
                EXPECT_EQ(profile->intervals[0].label, "test.transfer");
                EXPECT_EQ(profile->intervals[0].pass, 0u);
                EXPECT_GE(profile->intervals[0].milliseconds, 0);
                EXPECT_LE(profile->intervals[0].milliseconds, profile->totalMilliseconds + .000001);
            } else
                EXPECT_TRUE(std::holds_alternative<std::monostate>(complete[0].gpuProfile));
            const auto rbBytes = TakeReadbackBytes(*context, 1);
            ASSERT_EQ(rbBytes.size(), sizeof(expected));
            EXPECT_EQ(std::memcmp(rbBytes.data(), expected.data(), sizeof(expected)), 0);
        }
    }
}

TEST_P(CopyGraph, FrozenGraphSurvivesBuilderAndInputsAcrossTwoSlots)
{
    for (uint32_t round = 0; round < 3; ++round) {
        auto products = PreparePayload(round + 13);
        ASSERT_TRUE(products);
        std::weak_ptr<const PrepareProducts>     weak = products;
        std::array<BufferHandle, 2>              readbacks;
        std::array<std::array<std::byte, 64>, 2> expected;
        for (uint32_t slotIdx = 0; slotIdx < 2; ++slotIdx) {
            std::shared_ptr<const FrozenFrameGraph> graph;
            {
                FrameGraphBuilder builder;
                auto              upload  = BufferOf(MemoryType::CPU_ONLY, BufferUsageFlagBit::TRANSFER_SRC);
                auto              scratch = BufferOf(MemoryType::GPU_ONLY, BufferUsageFlagBit::TRANSFER_SRC | BufferUsageFlagBit::TRANSFER_DST);
                auto              dead    = BufferOf(MemoryType::GPU_ONLY, BufferUsageFlagBit::TRANSFER_DST);
                readbacks[slotIdx] =
                    BufferOf(GetParam() == API::VULKAN ? MemoryType::CPU_ONLY : MemoryType::GPU_TO_CPU, BufferUsageFlagBit::TRANSFER_DST);
                ASSERT_TRUE(upload.IsValid() && scratch.IsValid() && dead.IsValid() && readbacks[slotIdx].IsValid());
                const auto bytes = products->Read(products->records[slotIdx]);
                ASSERT_EQ(bytes.size(), 64u);
                std::memcpy(expected[slotIdx].data(), bytes.data(), 64);
                ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(context->WriteHostBuffer(upload, 0, bytes)));
                auto src    = Import(builder, upload, CopyBufferState::HOST_WRITE, true);
                auto mid    = Import(builder, scratch, CopyBufferState::COMMON, false);
                auto dst    = Import(builder, readbacks[slotIdx], CopyBufferState::HOST_READ, false);
                auto unused = Import(builder, dead, CopyBufferState::COMMON, false);
                EXPECT_EQ(Import(builder, upload, CopyBufferState::HOST_WRITE, true), src);
                EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(builder.Copy({src, mid, 0, 0, 32})));
                EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(builder.Copy({mid, dst, 0, 0, 32})));
                EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(builder.Copy({src, mid, 32, 0, 32})));
                EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(builder.Copy({mid, dst, 0, 32, 32})));
                EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(builder.Copy({src, unused, 0, 0, 64})));
                EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(builder.Export({dst, 0, 64})));
                EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(builder.KeepAlive(products)));
                graph = Freeze(builder);
                EXPECT_TRUE(std::holds_alternative<FrameError>(builder.Copy({src, mid, 0, 0, 32})));
                EXPECT_TRUE(std::holds_alternative<FrameError>(builder.Export({dst, 0, 64})));
                EXPECT_TRUE(std::holds_alternative<FrameError>(
                    ImportBackendBuffer(builder, *context, upload, CopyBufferState::HOST_WRITE, CopyBufferState::HOST_WRITE, true)));
                EXPECT_TRUE(std::holds_alternative<FrameError>(builder.KeepAlive({})));
                EXPECT_TRUE(std::holds_alternative<FrameError>(builder.Freeze()));
            }
            ASSERT_TRUE(graph);
            const auto analysis = AnalyzeFrameGraph(*graph);
            ASSERT_TRUE(std::holds_alternative<FrameGraphAnalysis>(analysis));
            EXPECT_EQ(std::get<FrameGraphAnalysis>(analysis).livePasses, (std::vector<uint32_t>{0, 1, 2, 3}));
            auto slot     = Begin();
            auto compiled = context->CompileFrame(slot, graph);
            ASSERT_TRUE(std::holds_alternative<std::unique_ptr<BackendCompiledFrame>>(compiled));
            auto       plan     = std::move(std::get<std::unique_ptr<BackendCompiledFrame>>(compiled));
            const auto identity = plan->GetIdentity();
            EXPECT_EQ(identity.graphId, graph->GetId());
            EXPECT_EQ(identity.slot, slot);
            EXPECT_TRUE(std::holds_alternative<FrameError>(context->DiscardFrameSlot(slot)));
            EXPECT_TRUE(std::holds_alternative<FrameError>(context->CompileFrame(slot, graph)));
            graph.reset();
            auto dispatched = context->DispatchEncode(plan, nullptr);
            ASSERT_TRUE(std::holds_alternative<EncodingTicket>(dispatched));
            EXPECT_FALSE(plan);
            const auto ticket = std::get<EncodingTicket>(dispatched);
            auto       wrong  = ticket;
            ++wrong.sessionId;
            EXPECT_TRUE(std::holds_alternative<FrameError>(context->TryCollectEncode(wrong)));
            auto collected = context->TryCollectEncode(ticket);
            ASSERT_TRUE(std::holds_alternative<std::unique_ptr<RecordedFrame>>(collected));
            auto recording = std::move(std::get<std::unique_ptr<RecordedFrame>>(collected));
            EXPECT_EQ(recording->GetIdentity(), identity);
            EXPECT_TRUE(std::holds_alternative<FrameError>(context->TryCollectEncode(ticket)));
            ReadbackRequest rbReq = MakeBufferReadback(readbacks[slotIdx], 64, 0, slotIdx + 1);
            ASSERT_TRUE(std::holds_alternative<SubmissionAccepted>(context->SubmitFrame(recording, {}, std::span{&rbReq, 1})));
        }
        products.reset();
        EXPECT_FALSE(weak.expired());
        EXPECT_TRUE(std::holds_alternative<FrameBusy>(context->BeginFrameSlot()));
        const auto complete = Collect(2);
        ASSERT_EQ(complete.size(), 2u);
        for (const auto &item : complete)
            EXPECT_EQ(item.status, FrameCompletionStatus::COMPLETE);
        EXPECT_TRUE(weak.expired());
        const auto completedReadbacks = context->ConsumeCompletedReadbacks();
        ASSERT_EQ(completedReadbacks.size(), 2u);
        for (size_t i = 0; i < readbacks.size(); ++i) {
            const auto it = std::find_if(completedReadbacks.begin(), completedReadbacks.end(),
                                         [&](const CompletedReadback &rb) { return rb.requestId == i + 1; });
            ASSERT_NE(it, completedReadbacks.end());
            ASSERT_TRUE(it->succeeded);
            ASSERT_EQ(it->payload.size(), 64u);
            EXPECT_EQ(std::memcmp(it->payload.data(), expected[i].data(), 64), 0);
        }
    }
}

TEST_P(CopyGraph, RejectsUndefinedRangesOverflowAndForeignHandlesWithoutBorrowingSlot)
{
    for (uint32_t fault = 0; fault < 7; ++fault) {
        FrameGraphBuilder builder;
        auto              source =
            Import(builder, BufferOf(MemoryType::CPU_ONLY, fault == 5 ? BufferUsageFlagBit::TRANSFER_DST : BufferUsageFlagBit::TRANSFER_SRC),
                   CopyBufferState::HOST_WRITE, fault != 0);
        auto destination = Import(builder, BufferOf(MemoryType::GPU_ONLY, BufferUsageFlagBit::TRANSFER_DST), CopyBufferState::COMMON, false);
        BufferCopyPass pass{source, destination, 0, 0, 64};
        if (fault == 1)
            pass.size = 32;
        if (fault == 2)
            pass.sourceOffset = UINT64_MAX;
        if (fault == 3)
            ++pass.source.graph;
        if (fault == 4)
            pass.destination = source;
        ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(builder.Copy(pass)));
        ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(builder.Export({destination, 0, 64})));
        auto slot  = Begin();
        auto graph = Freeze(builder);
        if (fault == 6) {
            auto data            = graph->GetData();
            data.buffers[0].size = 128;
            graph                = std::make_shared<const FrozenFrameGraph>(graph->GetId(), std::move(data));
        }
        auto compiled = context->CompileFrame(slot, graph);
        ASSERT_TRUE(std::holds_alternative<FrameError>(compiled));
        EXPECT_EQ(std::get<FrameError>(compiled).code, fault < 5 ? FrameErrorCode::COMPILE_FAILED : FrameErrorCode::INVALID_ARGUMENT);
        EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(context->DiscardFrameSlot(slot)));
    }
}

TEST_P(CopyGraph, SideEffectKeepsPartialWritersButNotOverwrittenUndefinedProducer)
{
    FrameGraphBuilder builder;
    auto              upload = BufferOf(MemoryType::CPU_ONLY, BufferUsageFlagBit::TRANSFER_SRC);
    auto readback            = BufferOf(GetParam() == API::VULKAN ? MemoryType::CPU_ONLY : MemoryType::GPU_TO_CPU, BufferUsageFlagBit::TRANSFER_DST);
    ASSERT_TRUE(upload.IsValid() && readback.IsValid());
    std::array<uint8_t, 64> expected;
    for (uint32_t i = 0; i < expected.size(); ++i)
        expected[i] = static_cast<uint8_t>(i * 3 + 1);
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(context->WriteHostBuffer(upload, 0, std::as_bytes(std::span{expected}))));
    auto undefined    = Import(builder, BufferOf(MemoryType::GPU_ONLY, BufferUsageFlagBit::TRANSFER_SRC), CopyBufferState::COMMON, false);
    auto source       = Import(builder, upload, CopyBufferState::HOST_WRITE, true);
    auto intermediate = Import(builder, BufferOf(MemoryType::GPU_ONLY, BufferUsageFlagBit::TRANSFER_SRC | BufferUsageFlagBit::TRANSFER_DST),
                               CopyBufferState::COMMON, false);
    auto destination  = Import(builder, readback, CopyBufferState::HOST_READ, false);
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(builder.Copy({undefined, intermediate, 0, 0, 64})));
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(builder.Copy({source, intermediate, 0, 0, 32})));
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(builder.Copy({source, intermediate, 32, 32, 32})));
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(builder.Copy({intermediate, destination, 0, 0, 64, true})));
    auto graph    = Freeze(builder);
    auto analysis = AnalyzeFrameGraph(*graph);
    ASSERT_TRUE(std::holds_alternative<FrameGraphAnalysis>(analysis));
    EXPECT_EQ(std::get<FrameGraphAnalysis>(analysis).livePasses, (std::vector<uint32_t>{1, 2, 3}));
    auto compiled = context->CompileFrame(Begin(), graph);
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<BackendCompiledFrame>>(compiled));
    auto plan       = std::move(std::get<std::unique_ptr<BackendCompiledFrame>>(compiled));
    auto dispatched = context->DispatchEncode(plan, nullptr);
    ASSERT_TRUE(std::holds_alternative<EncodingTicket>(dispatched));
    auto collected = context->TryCollectEncode(std::get<EncodingTicket>(dispatched));
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<RecordedFrame>>(collected));
    auto            recording = std::move(std::get<std::unique_ptr<RecordedFrame>>(collected));
    ReadbackRequest rbReq     = MakeBufferReadback(readback, expected.size(), 0, 1);
    ASSERT_TRUE(std::holds_alternative<SubmissionAccepted>(context->SubmitFrame(recording, {}, std::span{&rbReq, 1})));
    auto completed = Collect(1);
    ASSERT_EQ(completed.size(), 1u);
    ASSERT_EQ(completed[0].status, FrameCompletionStatus::COMPLETE);
    const auto rbBytes = TakeReadbackBytes(*context, 1);
    ASSERT_EQ(rbBytes.size(), expected.size());
    EXPECT_EQ(std::memcmp(rbBytes.data(), expected.data(), expected.size()), 0);
}

TEST_P(CopyGraph, ImportsAreNotRootsAndEmptyGraphNeverNeedsSubmission)
{
    auto slot  = Begin();
    auto graph = SimpleGraph(false);
    ASSERT_TRUE(graph);
    auto result = context->CompileFrame(slot, graph);
    EXPECT_TRUE(std::holds_alternative<FrameNoWork>(result));
    std::array<FrameCompletion, 1> completion;
    EXPECT_EQ(context->PollCompletedFrames(completion), 0u);
    EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(context->DiscardFrameSlot(slot)));
    EXPECT_TRUE(std::holds_alternative<FrameError>(context->CompileFrame(slot, graph)));
}

TEST_P(CopyGraph, CompiledPlanKeepsLeaseAndWrongContextCannotConsumeIt)
{
    auto slot   = Begin();
    auto graph  = SimpleGraph();
    auto result = context->CompileFrame(slot, graph);
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<BackendCompiledFrame>>(result));
    auto                            plan = std::move(std::get<std::unique_ptr<BackendCompiledFrame>>(result));
    auto other = CreateTestBackend(*device);
    ASSERT_TRUE(other);
    EXPECT_TRUE(std::holds_alternative<FrameError>(other->DispatchEncode(plan, nullptr)));
    EXPECT_TRUE(plan);
    EXPECT_TRUE(std::holds_alternative<FrameError>(context->DiscardFrameSlot(slot)));
    plan.reset();
    EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(context->DiscardFrameSlot(slot)));
    EXPECT_TRUE(std::holds_alternative<FrameError>(context->CompileFrame(slot, graph)));
    auto next = Begin();
    result    = context->CompileFrame(next, graph);
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<BackendCompiledFrame>>(result));
    std::get<std::unique_ptr<BackendCompiledFrame>>(result).reset();
    EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(context->DiscardFrameSlot(next)));
}

TEST_P(CopyGraph, CancelDrainsSerialRecordingBeforeDiscard)
{
    auto                                  slot   = Begin();
    auto                                  graph  = SimpleGraph();
    std::weak_ptr<const FrozenFrameGraph> weak   = graph;
    auto                                  result = context->CompileFrame(slot, graph);
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<BackendCompiledFrame>>(result));
    auto plan = std::move(std::get<std::unique_ptr<BackendCompiledFrame>>(result));
    graph.reset();
    auto dispatched = context->DispatchEncode(plan, nullptr);
    ASSERT_TRUE(std::holds_alternative<EncodingTicket>(dispatched));
    EXPECT_FALSE(weak.expired());
    const auto ticket = std::get<EncodingTicket>(dispatched);
    EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(context->CancelEncode(ticket)));
    EXPECT_TRUE(weak.expired());
    EXPECT_TRUE(std::holds_alternative<FrameError>(context->DiscardFrameSlot(slot)));
    EXPECT_TRUE(std::holds_alternative<EncodingCancelled>(context->TryCollectEncode(ticket)));
    EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(context->DiscardFrameSlot(slot)));
    EXPECT_TRUE(Collect(0).empty());
}

TEST_P(CopyGraph, NativeBeginFailureProducesFailedEncodingWithoutSubmission)
{
    auto slot   = Begin();
    auto result = context->CompileFrame(slot, SimpleGraph());
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<BackendCompiledFrame>>(result));
    auto                  plan = std::move(std::get<std::unique_ptr<BackendCompiledFrame>>(result));
    std::function<void()> restoreFunction;
    Finally               restore{[&] { restoreFunction(); }};
    if (GetParam() == API::VULKAN) {
        auto      &fn           = const_cast<VulkanDeviceFunctions &>(static_cast<VulkanDevice *>(device)->GetDeviceFn());
        const auto saved        = fn.vkBeginCommandBuffer;
        restoreFunction         = [&fn, saved] { fn.vkBeginCommandBuffer = saved; };
        fn.vkBeginCommandBuffer = RejectGraphBegin;
    } else {
        auto      &fn    = const_cast<D3D12Functions &>(static_cast<D3D12Device *>(device)->GetFunctions());
        const auto saved = fn.resetList;
        restoreFunction  = [&fn, saved] { fn.resetList = saved; };
        fn.resetList     = [](ID3D12GraphicsCommandList *, ID3D12CommandAllocator *) -> HRESULT { return E_OUTOFMEMORY; };
    }
    auto dispatched = context->DispatchEncode(plan, nullptr);
    ASSERT_TRUE(std::holds_alternative<EncodingTicket>(dispatched));
    EXPECT_FALSE(plan);
    EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(context->CancelEncode(std::get<EncodingTicket>(dispatched))));
    auto collected = context->TryCollectEncode(std::get<EncodingTicket>(dispatched));
    ASSERT_TRUE(std::holds_alternative<EncodingFailed>(collected));
    EXPECT_EQ(std::get<EncodingFailed>(collected).error.cause.nativeCode,
              GetParam() == API::VULKAN ? static_cast<int64_t>(VK_ERROR_OUT_OF_HOST_MEMORY) : static_cast<int64_t>(E_OUTOFMEMORY));
    EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(context->DiscardFrameSlot(slot)));
    std::array<FrameCompletion, 1> completion;
    EXPECT_EQ(context->PollCompletedFrames(completion), 0u);
}

TEST_P(CopyGraph, InvalidContextLimitsAndImageGraphAreRejected)
{
    RenderBackendInit info{};
    info.inflightFrames = 0;
    EXPECT_TRUE(std::holds_alternative<FrameError>(device->CreateRenderBackend(info)));
    if (GetParam() == API::DX12) {
        FrameGraphData data;
        data.images.emplace_back();
        const auto slot   = Begin();
        auto       result = context->CompileFrame(slot, std::make_shared<const FrozenFrameGraph>(1, std::move(data)));
        ASSERT_TRUE(std::holds_alternative<FrameError>(result));
        EXPECT_EQ(std::get<FrameError>(result).code, FrameErrorCode::COMPILE_FAILED);
        EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(context->DiscardFrameSlot(slot)));
    }
}

INSTANTIATE_TEST_SUITE_P(WindowsBackends, CopyGraph, testing::Values(API::VULKAN, API::DX12));

