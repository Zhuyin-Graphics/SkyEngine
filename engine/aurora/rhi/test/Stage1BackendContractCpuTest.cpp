#include <aurora/backend/BackendTypes.h>
#include <aurora/backend/BindlessTypes.h>
#include <aurora/backend/IFrameContext.h>
#include <aurora/backend/IRenderBackend.h>
#include <aurora/backend/RenderWorkerContext.h>
#include <aurora/rdg/FrameBindings.h>
#include <aurora/rdg/FrameExecutionTypes.h>
#include <aurora/rdg/FrozenFrameGraph.h>
#include <aurora/rhi/Core.h>
#include <aurora/rhi/ShaderArtifact.h>
#include <aurora/rhi/ShaderParameters.h>
#include <aurora/rhi/ShaderReflection.h>
#include <aurora/rhi/SwapChain.h>
#include <common/MockRenderBackend.h>
#include <core/async/ThreadPool.h>
#include <core/hash/Fnv1a.h>
#include <core/name/Name.h>
#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <thread>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

using namespace sky;
using namespace sky::aurora;
using namespace std::chrono_literals;

namespace {

    template <class Fn>
    bool InvokeToggle(Fn &&fn)
    {
        using R = std::invoke_result_t<Fn>;
        if constexpr (std::is_void_v<R>) {
            fn();
            return true;
        } else if constexpr (std::is_same_v<R, bool>) {
            return fn();
        } else {
            return std::holds_alternative<FrameOperationComplete>(fn());
        }
    }

    ShaderReflection MakeComputeUniformReflection()
    {
        ShaderReflection reflection;
        reflection.kind               = ShaderReflectionKind::STAGE;
        reflection.bindingModel       = ShaderBindingModel::VULKAN_DESCRIPTORS;
        reflection.stages             = ShaderStageFlagBit::CS;
        reflection.complete           = true;
        reflection.threadGroupSize[0] = 1;
        reflection.threadGroupSize[1] = 1;
        reflection.threadGroupSize[2] = 1;

        ShaderResource ubo;
        ubo.name             = "FrameParams";
        ubo.type             = ShaderResourceType::UNIFORM_BUFFER;
        ubo.set              = 0;
        ubo.binding          = 0;
        ubo.count            = 1;
        ubo.access           = ShaderResourceAccess::READ_ONLY;
        ubo.stages           = ShaderStageFlagBit::CS;
        ubo.declarationOwner = "stage1/contract-test";
        reflection.resources.push_back(ubo);
        reflection.declarations.push_back(ubo);

        ShaderNativeBinding native;
        native.set      = 0;
        native.binding  = 0;
        native.stage    = ShaderStageFlagBit::CS;
        native.index    = 0;
        native.category = ShaderNativeCategory::DESCRIPTOR;
        native.space    = 0;
        native.count    = 1;
        reflection.nativeBindings.push_back(native);

        ShaderBlockLayout block;
        block.name       = "FrameParams";
        block.structName = "FrameParamsData";
        block.set        = 0;
        block.binding    = 0;
        block.size       = 16;
        block.alignment  = 16;

        ShaderBlockMember member;
        member.name        = "albedoScale";
        member.offset      = 0;
        member.size        = 4;
        member.alignment   = 4;
        member.scalarBytes = 4;
        member.scalarType  = ShaderScalarType::FLOAT;
        member.kind        = ShaderTypeKind::SCALAR;
        member.rows        = 1;
        member.cols        = 1;
        block.members.push_back(member);

        reflection.blocks.push_back(block);
        reflection.declaredBlocks.push_back(block);
        return reflection;
    }

    ShaderStageArtifactPtr MakeSealedComputeArtifact(const ShaderReflection &stageRefl, const std::string &sourcePath = "stage1/contract-cs")
    {
        // Minimal valid SPIR-V header magic + version words for CPU artifact sealing.
        const std::array<uint32_t, 5> stubWords = {0x07230203u, 0x00010500u, 0u, 1u, 0u};
        const auto                   *bytes     = reinterpret_cast<const uint8_t *>(stubWords.data());
        const size_t                  byteSize  = sizeof(stubWords);

        ShaderStageArtifact artifact;
        artifact.data.assign(bytes, bytes + byteSize);
        artifact.identity.sourcePath  = sourcePath;
        artifact.identity.sourceEntry = "CSMain";
        artifact.identity.nativeEntry = "CSMain";
        artifact.identity.stage       = ShaderStageFlagBit::CS;
        artifact.identity.sourceHash  = sky::Fnv1a64(std::string_view(reinterpret_cast<const char *>(bytes), byteSize));
        artifact.identity.variantHash = sky::Fnv1a64("");
        artifact.identity.environment = DefaultShaderEnvironment(ShaderTarget::SPIRV, CurrentShaderPlatform());
        artifact.identity.producer    = {"stage1-blind-test", "1", 1, ShaderReflection::kProtocolVersion, 0};
        artifact.reflection           = stageRefl;

        std::string error;
        if (!SealShaderArtifact(artifact, error)) {
            ADD_FAILURE() << "SealShaderArtifact failed: " << error;
            return {};
        }
        return std::make_shared<const ShaderStageArtifact>(std::move(artifact));
    }

    BackendShaderDesc MakeTestShaderDesc()
    {
        const auto        refl     = MakeComputeUniformReflection();
        const auto        artifact = MakeSealedComputeArtifact(refl);
        BackendShaderDesc desc;
        desc.stages.push_back(artifact);
        desc.reflection = refl;
        desc.reflection.kind = ShaderReflectionKind::PROGRAM;
        desc.bindingPolicies.push_back({0, 0, ShaderResourceType::UNIFORM_BUFFER_DYNAMIC});
        desc.parameterAliases.push_back({"TintScale", "FrameParams.albedoScale"});
        ShaderSpecialization spec;
        spec.entries.push_back({0u, 1u, ShaderStageFlagBit::CS, ShaderVariantType::UINT32, "ENABLE_TINT"});
        desc.specialization = std::move(spec);
        desc.debugName      = "Stage1ContractShader";
        return desc;
    }

    std::shared_ptr<const FrozenFrameGraph> MakeCopyGraph(uint64_t       graphId,
                                                          BufferHandle   src,
                                                          uint64_t       srcSize,
                                                          BufferHandle   dst,
                                                          uint64_t       dstSize,
                                                          uint64_t       copySize,
                                                          CopyBufferState srcInitial = CopyBufferState::HOST_WRITE,
                                                          CopyBufferState srcFinal   = CopyBufferState::HOST_WRITE,
                                                          CopyBufferState dstInitial = CopyBufferState::COMMON,
                                                          CopyBufferState dstFinal   = CopyBufferState::COPY_SOURCE)
    {
        FrameGraphData data;

        FrameGraphBuffer srcBuf;
        srcBuf.buffer      = src;
        srcBuf.usage       = BufferUsageFlagBit::TRANSFER_SRC;
        srcBuf.size        = srcSize;
        srcBuf.initial     = srcInitial;
        srcBuf.final       = srcFinal;
        srcBuf.initialized = true;
        data.buffers.push_back(std::move(srcBuf));

        FrameGraphBuffer dstBuf;
        dstBuf.buffer      = dst;
        dstBuf.usage       = BufferUsageFlagBit::TRANSFER_DST | BufferUsageFlagBit::TRANSFER_SRC;
        dstBuf.size        = dstSize;
        dstBuf.initial     = dstInitial;
        dstBuf.final       = dstFinal;
        dstBuf.initialized = false;
        data.buffers.push_back(std::move(dstBuf));

        BufferCopyPass pass;
        pass.source            = {graphId, 0};
        pass.destination       = {graphId, 1};
        pass.sourceOffset      = 0;
        pass.destinationOffset = 0;
        pass.size              = copySize;
        pass.profileLabel      = "stage1.copy";
        data.passes.push_back(std::move(pass));

        data.exports.push_back({{graphId, 1}, 0, copySize});
        return std::make_shared<const FrozenFrameGraph>(graphId, std::move(data));
    }

    struct ScopedWrappedWorkerPool {
        std::vector<RenderWorkerContext *> contexts;
        std::unique_ptr<ThreadPool>        pool;
        std::optional<RenderWorkerPool>    view;

        ScopedWrappedWorkerPool(uint32_t workerCount, uint64_t generation = 1u) : contexts(workerCount, nullptr)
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

        const RenderWorkerPool &View() const
        {
            return *view;
        }
    };

    std::variant<FrameError, SyncPoint> SubmitZeroCopyBufferBytes(IRenderBackend          &backend,
                                                                  BufferHandle             dst,
                                                                  uint64_t                 dstOffset,
                                                                  std::span<const uint8_t> bytes,
                                                                  QueueClass               queue = QueueClass::TRANSFER)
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
        auto                               res = backend.SubmitUploads(cmds, queue);
        if (std::holds_alternative<FrameError>(res)) {
            (void)backend.ReleaseUploadStaging(staging.token);
        }
        return res;
    }

    std::variant<FrameError, SyncPoint> SubmitZeroCopyImageBytes(IRenderBackend          &backend,
                                                                 ImageHandle              dst,
                                                                 uint32_t                 mipLevel,
                                                                 uint32_t                 arrayLayer,
                                                                 Offset3D                 offset,
                                                                 Extent3D                 extent,
                                                                 uint32_t                 rowPitch,
                                                                 std::span<const uint8_t> bytes,
                                                                 QueueClass               queue = QueueClass::TRANSFER)
    {
        auto stgRes = backend.AcquireUploadStaging(bytes.size(), 64u);
        if (auto *err = std::get_if<FrameError>(&stgRes)) {
            return *err;
        }
        const auto staging = std::get<UploadStaging>(stgRes);
        std::memcpy(staging.cpuPtr, bytes.data(), bytes.size());

        UploadCommand cmd{};
        cmd.kind          = UploadCommandKind::IMAGE;
        cmd.stagingToken  = staging.token;
        cmd.stagingOffset = 0u;
        cmd.byteSize      = bytes.size();
        cmd.dstImage      = dst;
        cmd.mipLevel      = mipLevel;
        cmd.arrayLayer    = arrayLayer;
        cmd.imageOffset   = offset;
        cmd.imageExtent   = extent;
        cmd.rowPitch      = rowPitch;
        const std::array<UploadCommand, 1> cmds{cmd};
        auto                               res = backend.SubmitUploads(cmds, queue);
        if (std::holds_alternative<FrameError>(res)) {
            (void)backend.ReleaseUploadStaging(staging.token);
        }
        return res;
    }

    std::unique_ptr<IFrameContext> MakeReadyContext(IRenderBackend &backend, const FrameContextInit &init = {})
    {
        auto res = backend.CreateFrameContext(init);
        EXPECT_TRUE(std::holds_alternative<std::unique_ptr<IFrameContext>>(res));
        if (!std::holds_alternative<std::unique_ptr<IFrameContext>>(res)) {
            return {};
        }
        return std::move(std::get<std::unique_ptr<IFrameContext>>(res));
    }

    FrameCollectResult CollectEncodeBounded(IFrameContext &ctx, const EncodingTicket &ticket)
    {
        const auto deadline = std::chrono::steady_clock::now() + 5s;
        auto       result   = ctx.TryCollect(ticket);
        while (std::holds_alternative<FramePending>(result) && std::chrono::steady_clock::now() < deadline) {
            std::this_thread::yield();
            result = ctx.TryCollect(ticket);
        }
        return result;
    }

    bool IsStaleOrWrongContext(FrameErrorCode code) noexcept
    {
        return code == FrameErrorCode::STALE_LEASE || code == FrameErrorCode::WRONG_CONTEXT || code == FrameErrorCode::INVALID_STATE ||
               code == FrameErrorCode::INVALID_ARGUMENT;
    }

} // namespace

TEST(Stage1BackendContractCpuTest, IdentityCapabilitiesAndBackendFrameSlotValueSemantics)
{
    MockRenderBackendConfig cfg;
    cfg.api                               = API::DX12;
    cfg.adapter.name                      = "Stage1MockAdapter";
    cfg.adapter.vendorId                  = 0x10DEu;
    cfg.adapter.deviceId                  = 0x2206u;
    cfg.adapter.type                      = AdapterType::DISCRETE;
    cfg.capabilities.maxBindlessResources = 8192;
    cfg.capabilities.maxBindlessSamplers  = 128;
    cfg.capabilities.bindless             = BindlessCapability::INDEX_HEAP;

    MockRenderBackend       backend(cfg);
    const IRenderBackend   &view = backend;

    EXPECT_EQ(view.GetAPI(), API::DX12);
    EXPECT_EQ(view.GetAdapterInfo().name, "Stage1MockAdapter");
    EXPECT_EQ(view.GetAdapterInfo().vendorId, 0x10DEu);
    EXPECT_EQ(view.GetCapabilities().bindless, BindlessCapability::INDEX_HEAP);
    EXPECT_EQ(view.GetCapabilities().maxBindlessResources, 8192u);
    EXPECT_EQ(view.GetCapabilities().maxBindlessSamplers, 128u);

    const auto rgbaFlags = view.GetFormatFeatureFlags(PixelFormat::RGBA8_UNORM);
    EXPECT_TRUE(rgbaFlags.TestBit(PixelFormatFeatureFlagBit::COLOR) || rgbaFlags.TestBit(PixelFormatFeatureFlagBit::SAMPLE));
    EXPECT_FALSE(view.GetFormatFeatureFlags(PixelFormat::UNDEFINED));
    EXPECT_FALSE(view.GetFormatFeatureFlags(PixelFormat::MAX));

    const BackendFrameSlot invalidDefault{};
    EXPECT_FALSE(invalidDefault.IsValid());
    const BackendFrameSlot noGen{0u, 0u};
    EXPECT_FALSE(noGen.IsValid());
    const BackendFrameSlot noSlot{UINT32_MAX, 1u};
    EXPECT_FALSE(noSlot.IsValid());
    const BackendFrameSlot validA{0u, 1u};
    const BackendFrameSlot validB{0u, 1u};
    const BackendFrameSlot validC{0u, 2u};
    EXPECT_TRUE(validA.IsValid());
    EXPECT_EQ(validA, validB);
    EXPECT_NE(validA, validC);
}

TEST(Stage1BackendContractCpuTest, FrameSlotInflightLimitDiscardReuseAndStaleForeignRejection)
{
    MockRenderBackend             backend;
    auto                          ctx = MakeReadyContext(backend);
    ASSERT_NE(ctx, nullptr);
    const uint32_t                expectedInflight = FrameContextInit{}.inflightFrames;
    std::vector<BackendFrameSlot> acquired;
    acquired.reserve(expectedInflight);

    for (uint32_t i = 0; i < expectedInflight; ++i) {
        const auto res = ctx->BeginSlot();
        ASSERT_TRUE(std::holds_alternative<BackendFrameSlot>(res)) << "slot=" << i;
        const auto slot = std::get<BackendFrameSlot>(res);
        ASSERT_TRUE(slot.IsValid());
        for (const auto &prev : acquired) {
            EXPECT_NE(slot.slot, prev.slot);
        }
        acquired.push_back(slot);
    }

    // Exceeding inflightFrames must return FrameBusy without consuming a slot generation.
    const auto busy1 = ctx->BeginSlot();
    EXPECT_TRUE(std::holds_alternative<FrameBusy>(busy1));
    const auto busy2 = ctx->BeginSlot();
    EXPECT_TRUE(std::holds_alternative<FrameBusy>(busy2));

    // Discard first slot and verify immediate reuse increments generation.
    const auto originalSlot = acquired.front();
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(ctx->Discard(originalSlot)));

    // Double discard of stale slot must fail.
    const auto doubleDiscard = ctx->Discard(originalSlot);
    ASSERT_TRUE(std::holds_alternative<FrameError>(doubleDiscard));
    EXPECT_TRUE(IsStaleOrWrongContext(std::get<FrameError>(doubleDiscard).code));

    const auto reusedRes = ctx->BeginSlot();
    ASSERT_TRUE(std::holds_alternative<BackendFrameSlot>(reusedRes));
    const auto reusedSlot = std::get<BackendFrameSlot>(reusedRes);
    EXPECT_EQ(reusedSlot.slot, originalSlot.slot);
    EXPECT_GT(reusedSlot.generation, originalSlot.generation);

    // Invalid, out-of-range, and stale-generation slots are all rejected.
    const auto invalidDiscard = ctx->Discard(BackendFrameSlot{});
    ASSERT_TRUE(std::holds_alternative<FrameError>(invalidDiscard));

    BackendFrameSlot badIndex = reusedSlot;
    badIndex.slot             = 9999u;
    EXPECT_TRUE(std::holds_alternative<FrameError>(ctx->Discard(badIndex)));

    BackendFrameSlot staleGen = reusedSlot;
    staleGen.generation       = reusedSlot.generation + 42u;
    const auto staleGenRes    = ctx->Discard(staleGen);
    ASSERT_TRUE(std::holds_alternative<FrameError>(staleGenRes));
    EXPECT_TRUE(IsStaleOrWrongContext(std::get<FrameError>(staleGenRes).code));

    // Discard remaining active slots cleanly.
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(ctx->Discard(reusedSlot)));
    for (size_t i = 1; i < acquired.size(); ++i) {
        ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(ctx->Discard(acquired[i])));
    }

    ctx->WaitIdle();
}

TEST(Stage1BackendContractCpuTest, AllocateFrameUploadAlignmentsZeroSizePageExpansionAndOomBoundary)
{
    MockRenderBackend backend;
    FrameContextInit  ctxInit{};
    ctxInit.uploadRingBytes = RenderBackendInit{}.uploadPageBytes;
    ctxInit.maxUploadBytes  = RenderBackendInit{}.maxUploadBytes;
    auto ctx                = MakeReadyContext(backend, ctxInit);
    ASSERT_NE(ctx, nullptr);
    const auto slotRes = ctx->BeginSlot();
    ASSERT_TRUE(std::holds_alternative<BackendFrameSlot>(slotRes));
    const auto slot = std::get<BackendFrameSlot>(slotRes);

    // Zero size must be rejected.
    const auto zeroRes = ctx->AllocateFrameUpload(slot, 0u, 256u);
    ASSERT_TRUE(std::holds_alternative<FrameError>(zeroRes));
    EXPECT_EQ(std::get<FrameError>(zeroRes).code, FrameErrorCode::INVALID_ARGUMENT);

    // Zero and non-power-of-two alignments must be rejected.
    for (const uint64_t badAlign : {0ull, 3ull, 6ull, 12ull, 24ull, 255ull, 300ull}) {
        const auto badAlignRes = ctx->AllocateFrameUpload(slot, 64u, badAlign);
        ASSERT_TRUE(std::holds_alternative<FrameError>(badAlignRes)) << "alignment=" << badAlign;
        EXPECT_EQ(std::get<FrameError>(badAlignRes).code, FrameErrorCode::INVALID_ARGUMENT);
    }

    // Invalid and stale-generation slots must be rejected.
    EXPECT_TRUE(std::holds_alternative<FrameError>(ctx->AllocateFrameUpload(BackendFrameSlot{}, 64u, 16u)));
    BackendFrameSlot staleSlot = slot;
    staleSlot.generation       = slot.generation + 7u;
    const auto staleAlloc      = ctx->AllocateFrameUpload(staleSlot, 64u, 16u);
    ASSERT_TRUE(std::holds_alternative<FrameError>(staleAlloc));
    EXPECT_TRUE(IsStaleOrWrongContext(std::get<FrameError>(staleAlloc).code));

    // Valid alignments: 1, 16, 256, 4096 must produce aligned offsets and distinct writable CPU memory.
    std::vector<BackendUploadSlice> slices;
    for (const uint64_t align : {1ull, 16ull, 256ull, 4096ull}) {
        const auto res = ctx->AllocateFrameUpload(slot, 37u, align);
        ASSERT_TRUE(std::holds_alternative<BackendUploadSlice>(res)) << "align=" << align;
        const auto slice = std::get<BackendUploadSlice>(res);
        EXPECT_TRUE(slice.buffer.IsValid());
        EXPECT_NE(slice.cpuPtr, nullptr);
        EXPECT_EQ(slice.size, 37u);
        EXPECT_EQ(slice.offset % align, 0u);
        EXPECT_NE(slice.pageId, 0u);
        std::memset(slice.cpuPtr, static_cast<int>(0xA0u + slices.size()), static_cast<size_t>(slice.size));
        slices.push_back(slice);
    }
    for (size_t i = 0; i < slices.size(); ++i) {
        const uint8_t expected = static_cast<uint8_t>(0xA0u + i);
        for (uint64_t b = 0; b < slices[i].size; ++b) {
            EXPECT_EQ(slices[i].cpuPtr[b], expected);
        }
    }

    // Auto-expansion across uploadPageBytes (default 4 MiB): two 3 MiB slices must span two pages.
    const uint64_t pageBytes = ctxInit.uploadRingBytes;
    const uint64_t chunkSize = (pageBytes * 3ull) / 4ull;
    const auto     expA      = ctx->AllocateFrameUpload(slot, chunkSize, 256u);
    ASSERT_TRUE(std::holds_alternative<BackendUploadSlice>(expA));
    const auto expB = ctx->AllocateFrameUpload(slot, chunkSize, 256u);
    ASSERT_TRUE(std::holds_alternative<BackendUploadSlice>(expB));
    EXPECT_NE(std::get<BackendUploadSlice>(expA).pageId, std::get<BackendUploadSlice>(expB).pageId);

    // Single allocation exceeding maxUploadBytes must fail with OUT_OF_MEMORY.
    const uint64_t maxBytes     = ctxInit.maxUploadBytes;
    const auto     singleTooBig = ctx->AllocateFrameUpload(slot, maxBytes + 256u, 256u);
    ASSERT_TRUE(std::holds_alternative<FrameError>(singleTooBig));
    EXPECT_EQ(std::get<FrameError>(singleTooBig).code, FrameErrorCode::OUT_OF_MEMORY);

    // Cumulative multi-page allocations must eventually hit maxUploadBytes OOM boundary cleanly.
    bool           hitOom    = false;
    const uint32_t maxRounds = static_cast<uint32_t>(maxBytes / pageBytes) + 4u;
    for (uint32_t i = 0; i < maxRounds; ++i) {
        const auto step = ctx->AllocateFrameUpload(slot, pageBytes, 256u);
        if (std::holds_alternative<FrameError>(step)) {
            EXPECT_EQ(std::get<FrameError>(step).code, FrameErrorCode::OUT_OF_MEMORY);
            hitOom = true;
            break;
        }
    }
    EXPECT_TRUE(hitOom);

    // Discarding slot invalidates the old slot and allows fresh upload allocation on the recycled slot.
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(ctx->Discard(slot)));
    EXPECT_TRUE(std::holds_alternative<FrameError>(ctx->AllocateFrameUpload(slot, 64u, 256u)));

    const auto freshSlot  = std::get<BackendFrameSlot>(ctx->BeginSlot());
    const auto freshSlice = ctx->AllocateFrameUpload(freshSlot, 256u, 256u);
    ASSERT_TRUE(std::holds_alternative<BackendUploadSlice>(freshSlice));
    EXPECT_TRUE(std::get<BackendUploadSlice>(freshSlice).buffer.IsValid());
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(ctx->Discard(freshSlot)));
    ctx->WaitIdle();
}

TEST(Stage1BackendContractCpuTest, WriteHostBufferValidMemoryTypesGpuOnlyRejectionAndOverflowBounds)
{
    MockRenderBackend backend;

    auto makeBuf = [&](MemoryType mem, uint64_t size) {
        BackendBufferDesc desc;
        desc.size   = size;
        desc.usage  = BufferUsageFlagBit::TRANSFER_SRC | BufferUsageFlagBit::TRANSFER_DST | BufferUsageFlagBit::UNIFORM;
        desc.memory = mem;
        return std::get<BufferHandle>(backend.CreateBuffer(desc));
    };

    const auto cpuToGpu = makeBuf(MemoryType::CPU_TO_GPU, 64u);
    const auto cpuOnly  = makeBuf(MemoryType::CPU_ONLY, 64u);
    const auto gpuOnly  = makeBuf(MemoryType::GPU_ONLY, 64u);

    const std::array<std::byte, 8> payload = {std::byte{0x11}, std::byte{0x22}, std::byte{0x33}, std::byte{0x44},
                                              std::byte{0x55}, std::byte{0x66}, std::byte{0x77}, std::byte{0x88}};

    // Valid writes into CPU_TO_GPU and CPU_ONLY at offset 0, mid-offset, and exact tail boundary.
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(backend.WriteHostBuffer(cpuToGpu, 0u, payload)));
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(backend.WriteHostBuffer(cpuToGpu, 56u, payload)));
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(backend.WriteHostBuffer(cpuOnly, 16u, payload)));

    const auto readCpuToGpu = backend.ReadMockBuffer(cpuToGpu);
    ASSERT_TRUE(std::holds_alternative<std::vector<uint8_t>>(readCpuToGpu));
    const auto &bytes = std::get<std::vector<uint8_t>>(readCpuToGpu);
    ASSERT_EQ(bytes.size(), 64u);
    EXPECT_EQ(bytes[0], 0x11u);
    EXPECT_EQ(bytes[7], 0x88u);
    EXPECT_EQ(bytes[56], 0x11u);
    EXPECT_EQ(bytes[63], 0x88u);

    // GPU_ONLY buffer must reject host writes.
    const auto gpuWrite = backend.WriteHostBuffer(gpuOnly, 0u, payload);
    ASSERT_TRUE(std::holds_alternative<FrameError>(gpuWrite));
    EXPECT_TRUE(std::get<FrameError>(gpuWrite).code == FrameErrorCode::INVALID_ARGUMENT ||
                std::get<FrameError>(gpuWrite).code == FrameErrorCode::UNSUPPORTED);

    // Out-of-bounds offset and uint64_t overflow must reject without corrupting prior contents.
    const auto oobEnd = backend.WriteHostBuffer(cpuToGpu, 57u, payload);
    ASSERT_TRUE(std::holds_alternative<FrameError>(oobEnd));
    EXPECT_EQ(std::get<FrameError>(oobEnd).code, FrameErrorCode::INVALID_ARGUMENT);

    const auto oobOffset = backend.WriteHostBuffer(cpuToGpu, 64u, payload);
    ASSERT_TRUE(std::holds_alternative<FrameError>(oobOffset));
    EXPECT_EQ(std::get<FrameError>(oobOffset).code, FrameErrorCode::INVALID_ARGUMENT);

    const auto overflowRes = backend.WriteHostBuffer(cpuToGpu, UINT64_MAX - 4ull, payload);
    ASSERT_TRUE(std::holds_alternative<FrameError>(overflowRes));
    EXPECT_EQ(std::get<FrameError>(overflowRes).code, FrameErrorCode::INVALID_ARGUMENT);

    const auto afterOob = std::get<std::vector<uint8_t>>(backend.ReadMockBuffer(cpuToGpu));
    EXPECT_EQ(afterOob[56], 0x11u);
    EXPECT_EQ(afterOob[63], 0x88u);

    // Default, stale-generation, and destroyed handles must reject.
    EXPECT_TRUE(std::holds_alternative<FrameError>(backend.WriteHostBuffer(BufferHandle{}, 0u, payload)));
    BufferHandle stale = cpuToGpu;
    stale.generation   = cpuToGpu.generation + 9u;
    EXPECT_TRUE(std::holds_alternative<FrameError>(backend.WriteHostBuffer(stale, 0u, payload)));

    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(backend.DestroyBuffer(cpuToGpu)));
    EXPECT_TRUE(std::holds_alternative<FrameError>(backend.WriteHostBuffer(cpuToGpu, 0u, payload)));

    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(backend.DestroyBuffer(cpuOnly)));
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(backend.DestroyBuffer(gpuOnly)));
    EXPECT_EQ(backend.GetLiveResourceCounts().buffers, 0u);
}

TEST(Stage1BackendContractCpuTest, ResourceMetadataQueriesShaderPoliciesAliasesAndStaleLookups)
{
    MockRenderBackend backend;

    // Buffer create/query/destroy/stale.
    BackendBufferDesc badBuf{};
    badBuf.size  = 0u;
    badBuf.usage = BufferUsageFlagBit::STORAGE;
    EXPECT_TRUE(std::holds_alternative<FrameError>(backend.CreateBuffer(badBuf)));

    BackendBufferDesc bufDesc{};
    bufDesc.size   = 512u;
    bufDesc.usage  = BufferUsageFlagBit::UNIFORM | BufferUsageFlagBit::STORAGE;
    bufDesc.memory = MemoryType::CPU_TO_GPU;
    const auto buf = std::get<BufferHandle>(backend.CreateBuffer(bufDesc));
    const auto gotBufDesc = backend.GetBufferDesc(buf);
    ASSERT_TRUE(gotBufDesc.has_value());
    EXPECT_EQ(gotBufDesc->size, 512u);
    EXPECT_EQ(gotBufDesc->usage, bufDesc.usage);
    EXPECT_EQ(gotBufDesc->memory, MemoryType::CPU_TO_GPU);
    EXPECT_FALSE(backend.GetBufferDesc(BufferHandle{}).has_value());

    // Image create/query/destroy/stale.
    BackendImageDesc badImg{};
    badImg.format = PixelFormat::UNDEFINED;
    badImg.extent = {8, 8, 1};
    EXPECT_TRUE(std::holds_alternative<FrameError>(backend.CreateImage(badImg)));

    BackendImageDesc imgDesc{};
    imgDesc.format      = PixelFormat::RGBA16_SFLOAT;
    imgDesc.extent      = {32, 16, 1};
    imgDesc.mipLevels   = 3;
    imgDesc.arrayLayers = 2;
    imgDesc.usage       = ImageUsageFlagBit::SAMPLED | ImageUsageFlagBit::RENDER_TARGET;
    const auto img      = std::get<ImageHandle>(backend.CreateImage(imgDesc));
    const auto gotImgDesc = backend.GetImageDesc(img);
    ASSERT_TRUE(gotImgDesc.has_value());
    EXPECT_EQ(gotImgDesc->format, PixelFormat::RGBA16_SFLOAT);
    EXPECT_EQ(gotImgDesc->extent.width, 32u);
    EXPECT_EQ(gotImgDesc->extent.height, 16u);
    EXPECT_EQ(gotImgDesc->mipLevels, 3u);
    EXPECT_EQ(gotImgDesc->arrayLayers, 2u);
    EXPECT_FALSE(backend.GetImageDesc(ImageHandle{}).has_value());

    // Sampler create/query/destroy/stale.
    BackendSamplerDesc badSmp{};
    badSmp.magFilter = Filter::END;
    EXPECT_TRUE(std::holds_alternative<FrameError>(backend.CreateSampler(badSmp)));

    BackendSamplerDesc smpDesc{};
    smpDesc.magFilter        = Filter::NEAREST;
    smpDesc.minFilter        = Filter::LINEAR;
    smpDesc.mipmapMode       = MipFilter::NEAREST;
    smpDesc.addressModeU     = WrapMode::CLAMP_TO_EDGE;
    smpDesc.maxAnisotropy    = 4.f;
    smpDesc.anisotropyEnable = true;
    const auto smp           = std::get<SamplerHandle>(backend.CreateSampler(smpDesc));
    const auto gotSmpDesc    = backend.GetSamplerDesc(smp);
    ASSERT_TRUE(gotSmpDesc.has_value());
    EXPECT_EQ(gotSmpDesc->magFilter, Filter::NEAREST);
    EXPECT_EQ(gotSmpDesc->minFilter, Filter::LINEAR);
    EXPECT_EQ(gotSmpDesc->addressModeU, WrapMode::CLAMP_TO_EDGE);
    EXPECT_FALSE(backend.GetSamplerDesc(SamplerHandle{}).has_value());

    // Shader with bindingPolicies, parameterAliases, and specialization.
    const auto shaderDesc = MakeTestShaderDesc();
    const auto shaderRes  = backend.CreateShader(shaderDesc);
    ASSERT_TRUE(std::holds_alternative<ShaderHandle>(shaderRes));
    const auto shader = std::get<ShaderHandle>(shaderRes);
    EXPECT_TRUE(shader.IsValid());

    const auto refl = backend.GetShaderReflection(shader);
    ASSERT_NE(refl, nullptr);
    ASSERT_EQ(refl->resources.size(), 1u);
    EXPECT_EQ(refl->resources[0].name, "FrameParams");

    const auto table = backend.GetShaderParameterTable(shader);
    ASSERT_NE(table, nullptr);
    ShaderParameterHandle fieldHandle{};
    EXPECT_EQ(table->Resolve(Name("FrameParams.albedoScale"), 0u, fieldHandle), ShaderParameterLookup::READY);
    ShaderParameterHandle aliasHandle{};
    EXPECT_EQ(table->Resolve(Name("TintScale"), 0u, aliasHandle), ShaderParameterLookup::READY);

    EXPECT_EQ(backend.GetShaderReflection(ShaderHandle{}), nullptr);
    EXPECT_EQ(backend.GetShaderParameterTable(ShaderHandle{}), nullptr);

    // Destroy all and verify metadata queries return nullopt / nullptr for stale handles.
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(backend.DestroyBuffer(buf)));
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(backend.DestroyImage(img)));
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(backend.DestroySampler(smp)));
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(backend.DestroyShader(shader)));

    EXPECT_FALSE(backend.GetBufferDesc(buf).has_value());
    EXPECT_FALSE(backend.GetImageDesc(img).has_value());
    EXPECT_FALSE(backend.GetSamplerDesc(smp).has_value());
    EXPECT_EQ(backend.GetShaderReflection(shader), nullptr);
    EXPECT_EQ(backend.GetShaderParameterTable(shader), nullptr);

    const auto counts = backend.GetLiveResourceCounts();
    EXPECT_EQ(counts.buffers, 0u);
    EXPECT_EQ(counts.images, 0u);
    EXPECT_EQ(counts.samplers, 0u);
    EXPECT_EQ(counts.shaders, 0u);
}

TEST(Stage1BackendContractCpuTest, BoundaryStateTrackingAcceptedVsCompletedAndErrorBranches)
{
    MockRenderBackend backend;
    auto              ctx = MakeReadyContext(backend);
    ASSERT_NE(ctx, nullptr);

    BackendBufferDesc srcDesc{64u, BufferUsageFlagBit::TRANSFER_SRC, MemoryType::CPU_TO_GPU};
    BackendBufferDesc dstDesc{64u, BufferUsageFlagBit::TRANSFER_DST | BufferUsageFlagBit::TRANSFER_SRC | BufferUsageFlagBit::UNIFORM,
                              MemoryType::GPU_ONLY};
    const auto        srcBuf = std::get<BufferHandle>(backend.CreateBuffer(srcDesc));
    const auto        dstBuf = std::get<BufferHandle>(backend.CreateBuffer(dstDesc));

    BackendImageDesc imgDesc{};
    imgDesc.format      = PixelFormat::RGBA8_UNORM;
    imgDesc.extent      = {8, 8, 1};
    imgDesc.mipLevels   = 1;
    imgDesc.arrayLayers = 1;
    imgDesc.usage       = ImageUsageFlagBit::TRANSFER_DST | ImageUsageFlagBit::SAMPLED | ImageUsageFlagBit::RENDER_TARGET;
    const auto img      = std::get<ImageHandle>(backend.CreateImage(imgDesc));

    // Untracked queries and untracks must fail.
    EXPECT_TRUE(std::holds_alternative<FrameError>(ctx->GetBufferState(dstBuf)));
    EXPECT_TRUE(std::holds_alternative<FrameError>(ctx->UntrackBuffer(dstBuf)));
    EXPECT_TRUE(std::holds_alternative<FrameError>(ctx->GetImageState(img)));
    EXPECT_TRUE(std::holds_alternative<FrameError>(ctx->UntrackImage(img)));

    // Invalid handles and END enum sentinels must fail tracking.
    EXPECT_TRUE(std::holds_alternative<FrameError>(ctx->TrackBuffer(BufferHandle{}, CopyBufferState::COMMON)));
    EXPECT_TRUE(std::holds_alternative<FrameError>(ctx->TrackBuffer(dstBuf, CopyBufferState::END)));
    EXPECT_TRUE(std::holds_alternative<FrameError>(ctx->TrackImage(ImageHandle{}, ImageLayout::GENERAL)));
    EXPECT_TRUE(std::holds_alternative<FrameError>(ctx->TrackImage(img, ImageLayout::END)));
    EXPECT_TRUE(std::holds_alternative<FrameError>(
        ctx->TrackImage(img, ImageBoundaryState{std::vector<ImageLayout>{ImageLayout::GENERAL, ImageLayout::GENERAL}})));

    // Track initial boundary states and reject duplicate tracking.
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(ctx->TrackBuffer(dstBuf, CopyBufferState::COMMON)));
    EXPECT_TRUE(std::holds_alternative<FrameError>(ctx->TrackBuffer(dstBuf, CopyBufferState::COMMON)));

    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(ctx->TrackImage(img, ImageBoundaryState{ImageLayout::UNDEFINED})));
    EXPECT_TRUE(std::holds_alternative<FrameError>(ctx->TrackImage(img, ImageBoundaryState{ImageLayout::UNDEFINED})));

    const auto initBufState = ctx->GetBufferState(dstBuf);
    ASSERT_TRUE(std::holds_alternative<TrackedBufferStateSnapshot>(initBufState));
    EXPECT_EQ(std::get<TrackedBufferStateSnapshot>(initBufState).accepted, CopyBufferState::COMMON);
    EXPECT_EQ(std::get<TrackedBufferStateSnapshot>(initBufState).completed, CopyBufferState::COMMON);

    const auto initImgState = ctx->GetImageState(img);
    ASSERT_TRUE(std::holds_alternative<TrackedImageStateSnapshot>(initImgState));
    EXPECT_EQ(std::get<TrackedImageStateSnapshot>(initImgState).accepted, ImageBoundaryState{ImageLayout::UNDEFINED});
    EXPECT_EQ(std::get<TrackedImageStateSnapshot>(initImgState).completed, ImageBoundaryState{ImageLayout::UNDEFINED});

    // Submit a frame that transitions dstBuf -> SHADER_READ and img -> SHADER_READ_ONLY.
    FrameGraphData data;
    FrameGraphBuffer gSrc;
    gSrc.buffer      = srcBuf;
    gSrc.usage       = srcDesc.usage;
    gSrc.size        = 64u;
    gSrc.initial     = CopyBufferState::HOST_WRITE;
    gSrc.final       = CopyBufferState::HOST_WRITE;
    gSrc.initialized = true;
    data.buffers.push_back(gSrc);

    FrameGraphBuffer gDst;
    gDst.buffer      = dstBuf;
    gDst.usage       = dstDesc.usage;
    gDst.size        = 64u;
    gDst.initial     = CopyBufferState::COMMON;
    gDst.final       = CopyBufferState::SHADER_READ;
    gDst.initialized = false;
    data.buffers.push_back(gDst);

    FrameGraphImage gImg;
    gImg.image                  = img;
    gImg.descriptor.imageType   = ImageType::IMAGE_2D;
    gImg.descriptor.format      = imgDesc.format;
    gImg.descriptor.extent      = imgDesc.extent;
    gImg.descriptor.mipLevels   = 1;
    gImg.descriptor.arrayLayers = 1;
    gImg.descriptor.usage       = imgDesc.usage;
    gImg.initial                = ImageLayout::UNDEFINED;
    gImg.final                  = ImageLayout::SHADER_READ_ONLY;
    data.images.push_back(gImg);

    data.passes.push_back(BufferCopyPass{{10, 0}, {10, 1}, 0, 0, 64});
    ClearImagePass clearPass;
    clearPass.image = {10, 0};
    clearPass.range = {0, 1, 0, 1, AspectFlagBit::COLOR_BIT};
    clearPass.color = ClearValue(0.25f, 0.5f, 0.75f, 1.f);
    data.passes.push_back(clearPass);
    data.exports.push_back({{10, 1}, 0, 64});
    data.imageExports.push_back({10, 0});

    const auto graph   = std::make_shared<const FrozenFrameGraph>(10, std::move(data));
    const auto slot    = std::get<BackendFrameSlot>(ctx->BeginSlot());
    auto       compRes = ctx->Compile(slot, graph);
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<BackendCompiledFrame>>(compRes));
    auto       compiled = std::move(std::get<std::unique_ptr<BackendCompiledFrame>>(compRes));
    const auto dispRes  = ctx->Dispatch(compiled, nullptr);
    ASSERT_TRUE(std::holds_alternative<EncodingTicket>(dispRes));
    auto collRes = CollectEncodeBounded(*ctx, std::get<EncodingTicket>(dispRes));
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<RecordedFrame>>(collRes));
    auto       recorded  = std::move(std::get<std::unique_ptr<RecordedFrame>>(collRes));
    const auto submitRes = ctx->Submit(recorded);
    ASSERT_TRUE(std::holds_alternative<SubmissionAccepted>(submitRes));
    const uint64_t serial = std::get<SubmissionAccepted>(submitRes).token.serial;

    // Accepted state advances on submit while completed state lags until GPU completion.
    const auto midBuf = std::get<TrackedBufferStateSnapshot>(ctx->GetBufferState(dstBuf));
    EXPECT_EQ(midBuf.accepted, CopyBufferState::SHADER_READ);
    EXPECT_EQ(midBuf.acceptedSerial, serial);
    EXPECT_EQ(midBuf.completed, CopyBufferState::COMMON);
    EXPECT_LT(midBuf.completedSerial, serial);

    const auto midImg = std::get<TrackedImageStateSnapshot>(ctx->GetImageState(img));
    EXPECT_EQ(midImg.accepted, ImageBoundaryState{ImageLayout::SHADER_READ_ONLY});
    EXPECT_EQ(midImg.acceptedSerial, serial);
    EXPECT_EQ(midImg.completed, ImageBoundaryState{ImageLayout::UNDEFINED});
    EXPECT_LT(midImg.completedSerial, serial);

    // Complete GPU work and poll frame completion -> completed boundary states advance.
    backend.CompleteUpTo(serial);
    std::array<FrameCompletion, 2> completions;
    ASSERT_EQ(ctx->PollCompleted(completions), 1u);
    EXPECT_EQ(completions[0].status, FrameCompletionStatus::COMPLETE);

    const auto doneBuf = std::get<TrackedBufferStateSnapshot>(ctx->GetBufferState(dstBuf));
    EXPECT_EQ(doneBuf.completed, CopyBufferState::SHADER_READ);
    EXPECT_GE(doneBuf.completedSerial, serial);

    const auto doneImg = std::get<TrackedImageStateSnapshot>(ctx->GetImageState(img));
    EXPECT_EQ(doneImg.completed, ImageBoundaryState{ImageLayout::SHADER_READ_ONLY});
    EXPECT_GE(doneImg.completedSerial, serial);

    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(ctx->UntrackBuffer(dstBuf)));
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(ctx->UntrackImage(img)));
    EXPECT_TRUE(std::holds_alternative<FrameError>(ctx->GetBufferState(dstBuf)));
    EXPECT_TRUE(std::holds_alternative<FrameError>(ctx->GetImageState(img)));

    ctx->WaitIdle();

    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(backend.DestroyBuffer(srcBuf)));
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(backend.DestroyBuffer(dstBuf)));
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(backend.DestroyImage(img)));
}

TEST(Stage1BackendContractCpuTest, SurfaceProtocolQueryAcquireAbandonResizePresentAndInvalidHandles)
{
    MockRenderBackend backend;

    BackendSurfaceDesc surfDesc{};
    surfDesc.windowHandle    = reinterpret_cast<void *>(static_cast<uintptr_t>(0x1000u));
    surfDesc.width           = 1280u;
    surfDesc.height          = 720u;
    surfDesc.preferredFormat = PixelFormat::BGRA8_UNORM;
    surfDesc.imageCount      = 3u;
    surfDesc.vsync           = true;

    const auto surfRes = backend.CreateSurface(surfDesc);
    ASSERT_TRUE(std::holds_alternative<SurfaceHandle>(surfRes));
    const auto surf = std::get<SurfaceHandle>(surfRes);
    EXPECT_TRUE(surf.IsValid());

    const auto query1 = backend.QuerySurface(surf);
    EXPECT_EQ(query1.status, PresentationStatus::READY);
    EXPECT_EQ(query1.configuration.extent.width, 1280u);
    EXPECT_EQ(query1.configuration.extent.height, 720u);
    EXPECT_EQ(query1.configuration.format, PixelFormat::BGRA8_UNORM);
    const uint64_t rev1 = query1.configuration.revision;

    // Acquire and abandon cleanly; double abandon or wrong serial fails.
    const auto acq1 = backend.AcquireSurface(surf, 1000000ull);
    ASSERT_EQ(acq1.status, PresentationStatus::READY);
    EXPECT_NE(acq1.acquired.acquireSerial, 0u);
    EXPECT_TRUE(acq1.acquired.image.IsValid());
    EXPECT_EQ(acq1.acquired.extent.width, 1280u);
    EXPECT_EQ(acq1.acquired.extent.height, 720u);

    EXPECT_TRUE(std::holds_alternative<FrameError>(backend.AbandonSurface(surf, acq1.acquired.acquireSerial + 999u)));
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(backend.AbandonSurface(surf, acq1.acquired.acquireSerial)));
    EXPECT_TRUE(std::holds_alternative<FrameError>(backend.AbandonSurface(surf, acq1.acquired.acquireSerial)));

    // Resize to new valid extent updates configuration and increments revision.
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(backend.ResizeSurface(surf, 1920u, 1080u)));
    const auto query2 = backend.QuerySurface(surf);
    EXPECT_EQ(query2.status, PresentationStatus::READY);
    EXPECT_EQ(query2.configuration.extent.width, 1920u);
    EXPECT_EQ(query2.configuration.extent.height, 1080u);
    EXPECT_GT(query2.configuration.revision, rev1);

    // 0x0 resize either fails explicitly preserving 1920x1080 or marks surface unacquirable until resized back.
    const auto zeroResize = backend.ResizeSurface(surf, 0u, 0u);
    if (std::holds_alternative<FrameError>(zeroResize)) {
        EXPECT_EQ(std::get<FrameError>(zeroResize).code, FrameErrorCode::INVALID_ARGUMENT);
        const auto afterReject = backend.QuerySurface(surf);
        EXPECT_EQ(afterReject.configuration.extent.width, 1920u);
        EXPECT_EQ(afterReject.configuration.extent.height, 1080u);
    } else {
        const auto zeroAcq = backend.AcquireSurface(surf, 1000000ull);
        EXPECT_NE(zeroAcq.status, PresentationStatus::READY);
        ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(backend.ResizeSurface(surf, 800u, 600u)));
    }

    // Acquire surface image, clear it in a pure-handle graph with PRESENT final layout, and submit with SurfacePresentItem.
    const auto acq2 = backend.AcquireSurface(surf, 1000000ull);
    ASSERT_EQ(acq2.status, PresentationStatus::READY);

    FrameGraphData data;
    FrameGraphImage fgSurfImg;
    fgSurfImg.image                = acq2.acquired.image;
    fgSurfImg.surface              = surf;
    fgSurfImg.surfaceAcquireSerial = acq2.acquired.acquireSerial;
    fgSurfImg.descriptor           = acq2.acquired.descriptor;
    if (fgSurfImg.descriptor.format == PixelFormat::UNDEFINED) {
        fgSurfImg.descriptor.imageType   = ImageType::IMAGE_2D;
        fgSurfImg.descriptor.format      = acq2.acquired.format;
        fgSurfImg.descriptor.extent      = {acq2.acquired.extent.width, acq2.acquired.extent.height, 1u};
        fgSurfImg.descriptor.mipLevels   = 1u;
        fgSurfImg.descriptor.arrayLayers = 1u;
        fgSurfImg.descriptor.usage       = ImageUsageFlagBit::RENDER_TARGET | ImageUsageFlagBit::TRANSFER_DST;
    }
    fgSurfImg.initial = ImageLayout::UNDEFINED;
    fgSurfImg.final   = ImageLayout::PRESENT;
    data.images.push_back(fgSurfImg);

    FrameRasterPass pass;
    pass.color = {21, 0};
    pass.load  = LoadOp::CLEAR;
    pass.store = StoreOp::STORE;
    pass.clear = ClearValue(0.1f, 0.2f, 0.3f, 1.f);
    data.passes.push_back(pass);
    data.imageExports.push_back({21, 0});

    const auto graph    = std::make_shared<const FrozenFrameGraph>(21, std::move(data));
    auto       ctx      = MakeReadyContext(backend);
    ASSERT_NE(ctx, nullptr);
    const auto slot     = std::get<BackendFrameSlot>(ctx->BeginSlot());
    auto       compRes  = ctx->Compile(slot, graph);
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<BackendCompiledFrame>>(compRes));
    auto       compiled = std::move(std::get<std::unique_ptr<BackendCompiledFrame>>(compRes));
    const auto dispRes  = ctx->Dispatch(compiled, nullptr);
    ASSERT_TRUE(std::holds_alternative<EncodingTicket>(dispRes));
    auto collRes = CollectEncodeBounded(*ctx, std::get<EncodingTicket>(dispRes));
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<RecordedFrame>>(collRes));
    auto recorded = std::move(std::get<std::unique_ptr<RecordedFrame>>(collRes));

    // Submitting with bogus acquireSerial must reject and preserve recording.
    const SurfacePresentItem badPresent{surf, acq2.acquired.acquireSerial + 77u};
    const auto               badSubmit = ctx->Submit(recorded, std::span<const SurfacePresentItem>(&badPresent, 1));
    ASSERT_TRUE(std::holds_alternative<SubmissionRejected>(badSubmit));
    ASSERT_NE(recorded, nullptr);

    // Submitting with exact matching SurfacePresentItem succeeds.
    const SurfacePresentItem goodPresent{surf, acq2.acquired.acquireSerial};
    const auto               goodSubmit = ctx->Submit(recorded, std::span<const SurfacePresentItem>(&goodPresent, 1));
    ASSERT_TRUE(std::holds_alternative<SubmissionAccepted>(goodSubmit));
    const uint64_t serial = std::get<SubmissionAccepted>(goodSubmit).token.serial;

    backend.CompleteUpTo(serial);
    std::array<FrameCompletion, 2> done;
    ASSERT_EQ(ctx->PollCompleted(done), 1u);
    EXPECT_EQ(done[0].status, FrameCompletionStatus::COMPLETE);
    ctx->WaitIdle();

    // Destroy surface and reject double-destroy / stale queries.
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(backend.DestroySurface(surf)));
    EXPECT_TRUE(std::holds_alternative<FrameError>(backend.DestroySurface(surf)));
    EXPECT_TRUE(std::holds_alternative<FrameError>(backend.DestroySurface(SurfaceHandle{})));
    EXPECT_NE(backend.QuerySurface(surf).status, PresentationStatus::READY);
    EXPECT_NE(backend.AcquireSurface(surf).status, PresentationStatus::READY);
    EXPECT_TRUE(std::holds_alternative<FrameError>(backend.ResizeSurface(surf, 64u, 64u)));
    EXPECT_EQ(backend.GetLiveResourceCounts().surfaces, 0u);
}

TEST(Stage1BackendContractCpuTest, BindlessOffsetRangeUsageValidationAndGenerationalReuse)
{
    MockRenderBackend backend;

    const auto storageBuf = std::get<BufferHandle>(backend.CreateBuffer({256u, BufferUsageFlagBit::STORAGE, MemoryType::GPU_ONLY}));
    const auto uniformBuf = std::get<BufferHandle>(backend.CreateBuffer({256u, BufferUsageFlagBit::UNIFORM, MemoryType::GPU_ONLY}));
    const auto copyBuf    = std::get<BufferHandle>(backend.CreateBuffer({256u, BufferUsageFlagBit::TRANSFER_DST, MemoryType::GPU_ONLY}));

    BackendImageDesc sampledDesc{};
    sampledDesc.format = PixelFormat::RGBA8_UNORM;
    sampledDesc.extent = {8, 8, 1};
    sampledDesc.usage  = ImageUsageFlagBit::SAMPLED;
    const auto sampledImg = std::get<ImageHandle>(backend.CreateImage(sampledDesc));

    BackendImageDesc storageImgDesc = sampledDesc;
    storageImgDesc.usage            = ImageUsageFlagBit::STORAGE;
    const auto storageImg           = std::get<ImageHandle>(backend.CreateImage(storageImgDesc));

    const auto sampler = std::get<SamplerHandle>(backend.CreateSampler(BackendSamplerDesc{}));

    // Valid registrations including buffer offset + range sub-slice.
    const auto hStorageFull  = std::get<BindlessHandle>(backend.RegisterBindlessBuffer(storageBuf, BindlessResourceKind::STORAGE_BUFFER, 0u, 0u));
    const auto hStorageSlice = std::get<BindlessHandle>(backend.RegisterBindlessBuffer(storageBuf, BindlessResourceKind::STORAGE_BUFFER, 64u, 128u));
    const auto hUniform      = std::get<BindlessHandle>(backend.RegisterBindlessBuffer(uniformBuf, BindlessResourceKind::UNIFORM_BUFFER, 0u, 256u));
    const auto hSampled      = std::get<BindlessHandle>(backend.RegisterBindlessImage(sampledImg, BindlessResourceKind::SAMPLED_IMAGE));
    const auto hStorageImg   = std::get<BindlessHandle>(backend.RegisterBindlessImage(storageImg, BindlessResourceKind::STORAGE_IMAGE));
    const auto hSampler      = std::get<BindlessHandle>(backend.RegisterBindlessSampler(sampler));

    EXPECT_EQ(hStorageFull.kind, BindlessResourceKind::STORAGE_BUFFER);
    EXPECT_EQ(hStorageSlice.kind, BindlessResourceKind::STORAGE_BUFFER);
    EXPECT_EQ(hUniform.kind, BindlessResourceKind::UNIFORM_BUFFER);
    EXPECT_EQ(hSampled.kind, BindlessResourceKind::SAMPLED_IMAGE);
    EXPECT_EQ(hStorageImg.kind, BindlessResourceKind::STORAGE_IMAGE);
    EXPECT_EQ(hSampler.kind, BindlessResourceKind::SAMPLER);

    // Mismatched usage and invalid kinds rejected.
    EXPECT_TRUE(std::holds_alternative<FrameError>(backend.RegisterBindlessBuffer(copyBuf, BindlessResourceKind::STORAGE_BUFFER)));
    EXPECT_TRUE(std::holds_alternative<FrameError>(backend.RegisterBindlessBuffer(uniformBuf, BindlessResourceKind::STORAGE_BUFFER)));
    EXPECT_TRUE(std::holds_alternative<FrameError>(backend.RegisterBindlessBuffer(storageBuf, BindlessResourceKind::UNIFORM_BUFFER)));
    EXPECT_TRUE(std::holds_alternative<FrameError>(backend.RegisterBindlessBuffer(storageBuf, BindlessResourceKind::SAMPLED_IMAGE)));
    EXPECT_TRUE(std::holds_alternative<FrameError>(backend.RegisterBindlessBuffer(storageBuf, BindlessResourceKind::END)));

    EXPECT_TRUE(std::holds_alternative<FrameError>(backend.RegisterBindlessImage(sampledImg, BindlessResourceKind::STORAGE_IMAGE)));
    EXPECT_TRUE(std::holds_alternative<FrameError>(backend.RegisterBindlessImage(storageImg, BindlessResourceKind::SAMPLED_IMAGE)));
    EXPECT_TRUE(std::holds_alternative<FrameError>(backend.RegisterBindlessImage(sampledImg, BindlessResourceKind::STORAGE_BUFFER)));
    EXPECT_TRUE(std::holds_alternative<FrameError>(backend.RegisterBindlessImage(sampledImg, BindlessResourceKind::END)));

    // Out-of-range buffer offset/range and overflow rejected.
    EXPECT_TRUE(std::holds_alternative<FrameError>(backend.RegisterBindlessBuffer(storageBuf, BindlessResourceKind::STORAGE_BUFFER, 256u, 0u)));
    EXPECT_TRUE(std::holds_alternative<FrameError>(backend.RegisterBindlessBuffer(storageBuf, BindlessResourceKind::STORAGE_BUFFER, 128u, 129u)));
    EXPECT_TRUE(std::holds_alternative<FrameError>(
        backend.RegisterBindlessBuffer(storageBuf, BindlessResourceKind::STORAGE_BUFFER, UINT64_MAX - 8ull, 16u)));

    // Unregister, reject double-unregister, and confirm generational reuse.
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(backend.UnregisterBindless(hStorageSlice)));
    EXPECT_TRUE(std::holds_alternative<FrameError>(backend.UnregisterBindless(hStorageSlice)));

    const auto reusedRes = backend.RegisterBindlessBuffer(storageBuf, BindlessResourceKind::STORAGE_BUFFER, 0u, 64u);
    ASSERT_TRUE(std::holds_alternative<BindlessHandle>(reusedRes));
    const auto hReused = std::get<BindlessHandle>(reusedRes);
    EXPECT_EQ(hReused.index, hStorageSlice.index);
    EXPECT_EQ(hReused.generation, hStorageSlice.generation + 1u);

    // Cleanup everything and assert zero live resources.
    for (const auto h : {hStorageFull, hReused, hUniform, hSampled, hStorageImg, hSampler}) {
        ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(backend.UnregisterBindless(h)));
    }
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(backend.DestroyBuffer(storageBuf)));
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(backend.DestroyBuffer(uniformBuf)));
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(backend.DestroyBuffer(copyBuf)));
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(backend.DestroyImage(sampledImg)));
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(backend.DestroyImage(storageImg)));
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(backend.DestroySampler(sampler)));

    const auto counts = backend.GetLiveResourceCounts();
    EXPECT_EQ(counts.buffers, 0u);
    EXPECT_EQ(counts.images, 0u);
    EXPECT_EQ(counts.samplers, 0u);
    EXPECT_EQ(counts.bindless, 0u);
}

TEST(Stage1BackendContractCpuTest, SplitCompileParallelDispatchCancelRetryTelemetryProfilingAndAliasingToggles)
{
    MockRenderBackend       backend;
    auto                    ctx = MakeReadyContext(backend);
    ASSERT_NE(ctx, nullptr);
    ScopedWrappedWorkerPool pool(4u, 1u);
    const RenderWorkerPool &workerPool = pool.View();

    // Toggle GPU profiling and transient aliasing modes including END sentinel rejection.
    EXPECT_TRUE(InvokeToggle([&] { return ctx->SetGpuProfilingEnabled(true); }));
    EXPECT_TRUE(ctx->IsGpuProfilingEnabled());
    EXPECT_TRUE(InvokeToggle([&] { return backend.SetTransientAliasingMode(TransientAliasingMode::OBJECT); }));
    EXPECT_EQ(backend.GetTransientAliasingMode(), TransientAliasingMode::OBJECT);
    EXPECT_TRUE(InvokeToggle([&] { return backend.SetTransientAliasingMode(TransientAliasingMode::HEAP); }));
    EXPECT_EQ(backend.GetTransientAliasingMode(), TransientAliasingMode::HEAP);

    using AliasRet = decltype(backend.SetTransientAliasingMode(TransientAliasingMode::END));
    if constexpr (!std::is_void_v<AliasRet>) {
        EXPECT_FALSE(InvokeToggle([&] { return backend.SetTransientAliasingMode(TransientAliasingMode::END); }));
        EXPECT_FALSE(InvokeToggle([&] { return backend.SetTransientAliasingMode(static_cast<TransientAliasingMode>(UINT8_MAX)); }));
    } else {
        backend.SetTransientAliasingMode(TransientAliasingMode::END);
        backend.SetTransientAliasingMode(static_cast<TransientAliasingMode>(UINT8_MAX));
    }
    EXPECT_EQ(backend.GetTransientAliasingMode(), TransientAliasingMode::HEAP);

    const auto srcBuf = std::get<BufferHandle>(backend.CreateBuffer({64u, BufferUsageFlagBit::TRANSFER_SRC, MemoryType::CPU_TO_GPU}));
    const auto dstBuf =
        std::get<BufferHandle>(backend.CreateBuffer({64u, BufferUsageFlagBit::TRANSFER_DST | BufferUsageFlagBit::TRANSFER_SRC, MemoryType::GPU_ONLY}));

    std::array<uint8_t, 16> pattern{};
    for (uint8_t i = 0; i < 16u; ++i) {
        pattern[i] = static_cast<uint8_t>(0x30u + i);
    }
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(backend.WriteHostBuffer(srcBuf, 0u, std::as_bytes(std::span{pattern}))));

    // Empty graph compiles to FrameNoWork.
    const auto emptyGraph = std::make_shared<const FrozenFrameGraph>(1, FrameGraphData{});
    const auto slot0      = std::get<BackendFrameSlot>(ctx->BeginSlot());
    EXPECT_TRUE(std::holds_alternative<FrameNoWork>(ctx->Compile(slot0, emptyGraph)));

    // Null graph, null compiled frame, null recorded frame, and bogus ticket fail cleanly.
    EXPECT_TRUE(std::holds_alternative<FrameError>(ctx->Compile(slot0, nullptr)));
    std::unique_ptr<BackendCompiledFrame> nullCompiled;
    EXPECT_TRUE(std::holds_alternative<FrameError>(ctx->Dispatch(nullCompiled, nullptr)));
    EXPECT_TRUE(std::holds_alternative<FrameError>(ctx->TryCollect(EncodingTicket{})));
    EXPECT_TRUE(std::holds_alternative<FrameError>(ctx->Cancel(EncodingTicket{})));
    std::unique_ptr<RecordedFrame> nullRecorded;
    EXPECT_TRUE(std::holds_alternative<SubmissionRejected>(ctx->Submit(nullRecorded)));

    // Cancel and re-compile on the exact same BackendFrameSlot.
    const auto graph1 = MakeCopyGraph(100, srcBuf, 64u, dstBuf, 64u, 16u);
    auto       comp1  = ctx->Compile(slot0, graph1);
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<BackendCompiledFrame>>(comp1));
    auto compiled1 = std::move(std::get<std::unique_ptr<BackendCompiledFrame>>(comp1));
    EXPECT_EQ(compiled1->GetIdentity().slot, slot0);
    EXPECT_EQ(compiled1->GetIdentity().graphId, 100u);
    EXPECT_NE(compiled1->GetIdentity().planId, 0u);

    const auto disp1 = ctx->Dispatch(compiled1, &workerPool);
    ASSERT_TRUE(std::holds_alternative<EncodingTicket>(disp1));
    EXPECT_EQ(compiled1, nullptr);
    const auto ticket1 = std::get<EncodingTicket>(disp1);
    EXPECT_EQ(ticket1.frame.slot, slot0);
    EXPECT_NE(ticket1.sessionId, 0u);

    const auto cancelRes = ctx->Cancel(ticket1);
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(cancelRes) || std::holds_alternative<FrameError>(cancelRes));
    (void)CollectEncodeBounded(*ctx, ticket1);

    // Retry on the same slot0 with parallel pool encoding, then submit with a ReadbackRequest.
    const auto graph2 = MakeCopyGraph(101, srcBuf, 64u, dstBuf, 64u, 16u);
    auto       comp2  = ctx->Compile(slot0, graph2);
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<BackendCompiledFrame>>(comp2));
    auto       compiled2 = std::move(std::get<std::unique_ptr<BackendCompiledFrame>>(comp2));
    const auto disp2     = ctx->Dispatch(compiled2, &workerPool);
    ASSERT_TRUE(std::holds_alternative<EncodingTicket>(disp2));
    auto coll2 = CollectEncodeBounded(*ctx, std::get<EncodingTicket>(disp2));
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<RecordedFrame>>(coll2));
    auto recorded2 = std::move(std::get<std::unique_ptr<RecordedFrame>>(coll2));
    EXPECT_EQ(recorded2->GetIdentity().slot, slot0);

    ReadbackRequest rb{};
    rb.requestId = 505u;
    rb.kind      = ReadbackKind::BUFFER;
    rb.buffer    = dstBuf;
    rb.offset    = 0u;
    rb.size      = 16u;

    const auto sub2 = ctx->Submit(recorded2, {}, std::span<const ReadbackRequest>(&rb, 1));
    ASSERT_TRUE(std::holds_alternative<SubmissionAccepted>(sub2));
    const auto token2 = std::get<SubmissionAccepted>(sub2).token;
    EXPECT_EQ(token2.slot, slot0);
    EXPECT_GT(token2.serial, 0u);

    backend.CompleteUpTo(token2.serial);
    std::array<FrameCompletion, 4> done;
    ASSERT_EQ(ctx->PollCompleted(done), 1u);
    EXPECT_EQ(done[0].token, token2);
    EXPECT_EQ(done[0].status, FrameCompletionStatus::COMPLETE);
    EXPECT_GE(done[0].telemetry.totalPasses, 1u);
    EXPECT_GE(done[0].telemetry.livePasses, 1u);
    EXPECT_FALSE(std::holds_alternative<FrameError>(done[0].gpuProfile));
    EXPECT_EQ(ctx->PollCompleted(done), 0u);

    const auto readbacks = ctx->ConsumeReadbacks();
    ASSERT_EQ(readbacks.size(), 1u);
    EXPECT_TRUE(readbacks[0].succeeded);
    EXPECT_EQ(readbacks[0].requestId, 505u);
    EXPECT_EQ(readbacks[0].payload.size(), 16u);
    EXPECT_TRUE(ctx->ConsumeReadbacks().empty());

    // Disable profiling and run a serial (workerPool == nullptr) frame.
    EXPECT_TRUE(InvokeToggle([&] { return ctx->SetGpuProfilingEnabled(false); }));
    EXPECT_FALSE(ctx->IsGpuProfilingEnabled());
    const auto slot1 = std::get<BackendFrameSlot>(ctx->BeginSlot());
    auto       comp3 = ctx->Compile(slot1, graph2);
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<BackendCompiledFrame>>(comp3));
    auto       compiled3 = std::move(std::get<std::unique_ptr<BackendCompiledFrame>>(comp3));
    const auto disp3     = ctx->Dispatch(compiled3, nullptr);
    ASSERT_TRUE(std::holds_alternative<EncodingTicket>(disp3));
    auto coll3 = CollectEncodeBounded(*ctx, std::get<EncodingTicket>(disp3));
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<RecordedFrame>>(coll3));
    auto       recorded3 = std::move(std::get<std::unique_ptr<RecordedFrame>>(coll3));
    const auto sub3      = ctx->Submit(recorded3);
    ASSERT_TRUE(std::holds_alternative<SubmissionAccepted>(sub3));
    backend.CompleteUpTo(std::get<SubmissionAccepted>(sub3).token.serial);
    ASSERT_EQ(ctx->PollCompleted(done), 1u);
    EXPECT_EQ(done[0].status, FrameCompletionStatus::COMPLETE);
    EXPECT_TRUE(std::holds_alternative<std::monostate>(done[0].gpuProfile));

    ctx->WaitIdle();
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(backend.DestroyBuffer(srcBuf)));
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(backend.DestroyBuffer(dstBuf)));
}

TEST(Stage1BackendContractCpuTest, ZeroCopyUploadValidationAndListenerLifecycle)
{
    MockRenderBackend     backend;
    std::atomic<uint32_t> wakeupA{0};
    std::atomic<uint32_t> wakeupB{0};
    const uint64_t        listenerA = backend.AddUploadCompletionListener([&]() { ++wakeupA; });
    EXPECT_NE(listenerA, 0u);

    const auto buf =
        std::get<BufferHandle>(backend.CreateBuffer({64u, BufferUsageFlagBit::TRANSFER_DST | BufferUsageFlagBit::TRANSFER_SRC, MemoryType::GPU_ONLY}));
    const auto noDstBuf = std::get<BufferHandle>(backend.CreateBuffer({64u, BufferUsageFlagBit::STORAGE, MemoryType::GPU_ONLY}));

    BackendImageDesc imgDesc{};
    imgDesc.format = PixelFormat::RGBA8_UNORM;
    imgDesc.extent = {4, 4, 1};
    imgDesc.usage  = ImageUsageFlagBit::TRANSFER_DST | ImageUsageFlagBit::SAMPLED;
    const auto img = std::get<ImageHandle>(backend.CreateImage(imgDesc));

    // Combined valid buffer + image upload succeeds and triggers listener on completion.
    {
        const auto stgBufRes = backend.AcquireUploadStaging(4u, 64u);
        const auto stgImgRes = backend.AcquireUploadStaging(64u, 64u);
        ASSERT_TRUE(std::holds_alternative<UploadStaging>(stgBufRes));
        ASSERT_TRUE(std::holds_alternative<UploadStaging>(stgImgRes));
        const auto                    stgBuf = std::get<UploadStaging>(stgBufRes);
        const auto                    stgImg = std::get<UploadStaging>(stgImgRes);
        const std::array<uint8_t, 4>  bufData{10, 20, 30, 40};
        std::memcpy(stgBuf.cpuPtr, bufData.data(), bufData.size());
        std::memset(stgImg.cpuPtr, 0xAB, 64u);

        UploadCommand bufCmd{};
        bufCmd.kind         = UploadCommandKind::BUFFER;
        bufCmd.stagingToken = stgBuf.token;
        bufCmd.byteSize     = 4u;
        bufCmd.dstBuffer    = buf;
        bufCmd.dstOffset    = 4u;

        UploadCommand imgCmd{};
        imgCmd.kind         = UploadCommandKind::IMAGE;
        imgCmd.stagingToken = stgImg.token;
        imgCmd.byteSize     = 64u;
        imgCmd.dstImage     = img;
        imgCmd.imageOffset  = {0, 0, 0};
        imgCmd.imageExtent  = {4, 4, 1};
        imgCmd.rowPitch     = 16u;

        const std::array<UploadCommand, 2> cmds{bufCmd, imgCmd};
        const auto                         uploadRes = backend.SubmitUploads(cmds, QueueClass::TRANSFER);
        ASSERT_TRUE(std::holds_alternative<SyncPoint>(uploadRes));
        const SyncPoint point1 = std::get<SyncPoint>(uploadRes);
        EXPECT_TRUE(point1.IsValid());
        backend.CompleteUpTo(point1.value);
        EXPECT_EQ(backend.QueryUpload(point1), UploadStatus::COMPLETE);
        EXPECT_GE(wakeupA.load(), 1u);
    }

    const auto mockBuf = std::get<std::vector<uint8_t>>(backend.ReadMockBuffer(buf));
    EXPECT_EQ(mockBuf[4], 10u);
    EXPECT_EQ(mockBuf[7], 40u);
    const auto mockImg = std::get<std::vector<uint8_t>>(backend.ReadMockImage(img));
    ASSERT_GE(mockImg.size(), 64u);
    EXPECT_EQ(mockImg[0], 0xABu);
    EXPECT_EQ(mockImg[63], 0xABu);

    // Swap listener A for listener B; only B fires. Removing B stops notifications cleanly.
    backend.RemoveUploadCompletionListener(listenerA);
    const uint64_t listenerB = backend.AddUploadCompletionListener([&]() { ++wakeupB; });
    EXPECT_NE(listenerB, 0u);
    const uint32_t               aBefore = wakeupA.load();
    const std::array<uint8_t, 4> secondBytes{1, 2, 3, 4};
    const auto                   point2Res = SubmitZeroCopyBufferBytes(backend, buf, 0u, secondBytes);
    ASSERT_TRUE(std::holds_alternative<SyncPoint>(point2Res));
    const SyncPoint point2 = std::get<SyncPoint>(point2Res);
    backend.CompleteUpTo(point2.value);
    EXPECT_EQ(wakeupA.load(), aBefore);
    EXPECT_GE(wakeupB.load(), 1u);

    backend.RemoveUploadCompletionListener(listenerB);
    const uint32_t bBefore   = wakeupB.load();
    const auto     point3Res = SubmitZeroCopyBufferBytes(backend, buf, 0u, secondBytes);
    ASSERT_TRUE(std::holds_alternative<SyncPoint>(point3Res));
    const SyncPoint point3 = std::get<SyncPoint>(point3Res);
    backend.WaitIdle();
    EXPECT_EQ(backend.QueryUpload(point3), UploadStatus::COMPLETE);
    EXPECT_TRUE(backend.IsPointCompleted(point3));
    EXPECT_EQ(wakeupB.load(), bBefore);

    // Invalid upload commands fail cleanly.
    const std::array<uint8_t, 2> twoBytes{1, 2};
    const std::vector<uint8_t>   imgZeros(64u, 0u);
    const std::vector<uint8_t>   smallImgZeros(4u, 0u);
    EXPECT_TRUE(std::holds_alternative<FrameError>(SubmitZeroCopyBufferBytes(backend, BufferHandle{}, 0u, twoBytes)));
    EXPECT_TRUE(std::holds_alternative<FrameError>(SubmitZeroCopyBufferBytes(backend, noDstBuf, 0u, twoBytes)));
    EXPECT_TRUE(std::holds_alternative<FrameError>(SubmitZeroCopyBufferBytes(backend, buf, 62u, secondBytes)));
    EXPECT_TRUE(std::holds_alternative<FrameError>(SubmitZeroCopyImageBytes(backend, img, 0u, 0u, {2, 0, 0}, {4, 4, 1}, 16u, imgZeros)));
    EXPECT_TRUE(std::holds_alternative<FrameError>(SubmitZeroCopyImageBytes(backend, img, 2u, 0u, {0, 0, 0}, {1, 1, 1}, 4u, smallImgZeros)));
    EXPECT_TRUE(std::holds_alternative<FrameError>(SubmitZeroCopyBufferBytes(backend, buf, 0u, twoBytes, QueueClass::END)));

    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(backend.DestroyBuffer(buf)));
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(backend.DestroyBuffer(noDstBuf)));
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(backend.DestroyImage(img)));
}

TEST(Stage1BackendContractCpuTest, DeviceLostFailsClosedAcrossAllOperationsAndLeavesZeroLeaks)
{
    MockRenderBackend backend;
    auto              ctx = MakeReadyContext(backend);
    ASSERT_NE(ctx, nullptr);

    const auto buf = std::get<BufferHandle>(
        backend.CreateBuffer({64u, BufferUsageFlagBit::TRANSFER_SRC | BufferUsageFlagBit::STORAGE, MemoryType::CPU_TO_GPU}));
    BackendImageDesc imgDesc{};
    imgDesc.format = PixelFormat::RGBA8_UNORM;
    imgDesc.extent = {4, 4, 1};
    imgDesc.usage  = ImageUsageFlagBit::SAMPLED | ImageUsageFlagBit::TRANSFER_DST;
    const auto img = std::get<ImageHandle>(backend.CreateImage(imgDesc));
    const auto smp = std::get<SamplerHandle>(backend.CreateSampler(BackendSamplerDesc{}));
    const auto sh  = std::get<ShaderHandle>(backend.CreateShader(MakeTestShaderDesc()));
    BackendSurfaceDesc surfDesc{};
    surfDesc.windowHandle    = reinterpret_cast<void *>(static_cast<uintptr_t>(0x2000u));
    surfDesc.width           = 640u;
    surfDesc.height          = 480u;
    surfDesc.preferredFormat = PixelFormat::BGRA8_UNORM;
    const auto surf          = std::get<SurfaceHandle>(backend.CreateSurface(surfDesc));
    const auto bl            = std::get<BindlessHandle>(backend.RegisterBindlessBuffer(buf, BindlessResourceKind::STORAGE_BUFFER));

    // Queue an in-flight readback via the non-blocking frame API before acquiring an extra open slot and injecting DEVICE_LOST.
    ReadbackRequest rb{};
    rb.requestId = 808u;
    rb.kind      = ReadbackKind::BUFFER;
    rb.buffer    = buf;
    rb.offset    = 0u;
    rb.size      = 16u;
    {
        const auto rbSlotRes = ctx->BeginSlot();
        ASSERT_TRUE(std::holds_alternative<BackendFrameSlot>(rbSlotRes));
        const auto      rbSlot = std::get<BackendFrameSlot>(rbSlotRes);
        FrameGraphData  graphData;
        FrameGraphImage transientImg;
        transientImg.transient         = true;
        transientImg.descriptor.format = PixelFormat::RGBA8_UNORM;
        transientImg.descriptor.extent = {4u, 4u, 1u};
        transientImg.descriptor.usage  = ImageUsageFlagBit::RENDER_TARGET;
        transientImg.final             = ImageLayout::GENERAL;
        graphData.images.push_back(std::move(transientImg));
        FrameRasterPass rasterPass;
        rasterPass.color      = {910u, 0u};
        rasterPass.sideEffect = true;
        graphData.passes.push_back(std::move(rasterPass));
        auto compiledRes = ctx->Compile(rbSlot, std::make_shared<const FrozenFrameGraph>(910u, std::move(graphData)));
        ASSERT_TRUE(std::holds_alternative<std::unique_ptr<BackendCompiledFrame>>(compiledRes));
        auto compiled    = std::move(std::get<std::unique_ptr<BackendCompiledFrame>>(compiledRes));
        auto dispatchRes = ctx->Dispatch(compiled, nullptr);
        ASSERT_TRUE(std::holds_alternative<EncodingTicket>(dispatchRes));
        auto collectRes  = CollectEncodeBounded(*ctx, std::get<EncodingTicket>(dispatchRes));
        ASSERT_TRUE(std::holds_alternative<std::unique_ptr<RecordedFrame>>(collectRes));
        auto recorded = std::move(std::get<std::unique_ptr<RecordedFrame>>(collectRes));
        ASSERT_TRUE(std::holds_alternative<SubmissionAccepted>(ctx->Submit(recorded, {}, std::span<const ReadbackRequest>(&rb, 1))));
    }
    const auto slotRes = ctx->BeginSlot();
    ASSERT_TRUE(std::holds_alternative<BackendFrameSlot>(slotRes));
    const auto slot = std::get<BackendFrameSlot>(slotRes);

    backend.InjectDeviceLost("Stage1 simulated device removal");
    EXPECT_TRUE(backend.IsDeviceLost());

    // Pending readbacks resolve with DEVICE_LOST.
    const auto failedRb = ctx->ConsumeReadbacks();
    ASSERT_EQ(failedRb.size(), 1u);
    EXPECT_FALSE(failedRb[0].succeeded);
    EXPECT_EQ(failedRb[0].error.code, FrameErrorCode::DEVICE_LOST);

    // Every mutating / GPU-facing entry point fails closed with DEVICE_LOST.
    auto expectDeviceLost = [](const auto &variantResult, const char *op) {
        ASSERT_TRUE(std::holds_alternative<FrameError>(variantResult)) << op;
        EXPECT_EQ(std::get<FrameError>(variantResult).code, FrameErrorCode::DEVICE_LOST) << op;
    };

    expectDeviceLost(backend.CreateBuffer({64u, BufferUsageFlagBit::STORAGE, MemoryType::GPU_ONLY}), "CreateBuffer");
    expectDeviceLost(backend.CreateImage(imgDesc), "CreateImage");
    expectDeviceLost(backend.CreateSampler(BackendSamplerDesc{}), "CreateSampler");
    expectDeviceLost(backend.CreateShader(MakeTestShaderDesc()), "CreateShader");
    expectDeviceLost(backend.CreateSurface(surfDesc), "CreateSurface");

    const std::array<std::byte, 4> bytes{};
    expectDeviceLost(backend.WriteHostBuffer(buf, 0u, bytes), "WriteHostBuffer");
    expectDeviceLost(backend.RegisterBindlessBuffer(buf, BindlessResourceKind::STORAGE_BUFFER), "RegisterBindlessBuffer");
    expectDeviceLost(backend.RegisterBindlessImage(img, BindlessResourceKind::SAMPLED_IMAGE), "RegisterBindlessImage");
    expectDeviceLost(backend.RegisterBindlessSampler(smp), "RegisterBindlessSampler");
    expectDeviceLost(ctx->TrackBuffer(buf, CopyBufferState::COMMON), "TrackBuffer");
    expectDeviceLost(ctx->TrackImage(img, ImageBoundaryState{ImageLayout::UNDEFINED}), "TrackImage");
    expectDeviceLost(ctx->BeginSlot(), "BeginSlot");
    expectDeviceLost(ctx->AllocateFrameUpload(slot, 64u, 256u), "AllocateFrameUpload");
    expectDeviceLost(ctx->Compile(slot, std::make_shared<const FrozenFrameGraph>(7, FrameGraphData{})), "Compile");
    expectDeviceLost(backend.AcquireUploadStaging(64u, 64u), "AcquireUploadStaging");
    {
        UploadCommand dummyCmd{};
        dummyCmd.kind         = UploadCommandKind::BUFFER;
        dummyCmd.stagingToken = 1u;
        dummyCmd.byteSize     = 16u;
        dummyCmd.dstBuffer    = buf;
        const std::array<UploadCommand, 1> cmds{dummyCmd};
        expectDeviceLost(backend.SubmitUploads(cmds, QueueClass::TRANSFER), "SubmitUploads");
    }
    expectDeviceLost(backend.ResizeSurface(surf, 320u, 240u), "ResizeSurface");
    EXPECT_NE(backend.AcquireSurface(surf).status, PresentationStatus::READY);

    // Destroying handles and WaitIdle after loss must clean up safely without leaking.
    ctx->WaitIdle();
    ctx.reset();
    (void)backend.UnregisterBindless(bl);
    (void)backend.DestroySurface(surf);
    (void)backend.DestroyShader(sh);
    (void)backend.DestroySampler(smp);
    (void)backend.DestroyImage(img);
    (void)backend.DestroyBuffer(buf);
    backend.WaitIdle();

    const auto counts = backend.GetLiveResourceCounts();
    EXPECT_EQ(counts.buffers, 0u);
    EXPECT_EQ(counts.images, 0u);
    EXPECT_EQ(counts.samplers, 0u);
    EXPECT_EQ(counts.shaders, 0u);
    EXPECT_EQ(counts.surfaces, 0u);
    EXPECT_EQ(counts.bindless, 0u);
}

TEST(Stage1BackendContractCpuTest, MultiThreadedResourceBindlessAndParallelEncodeStress)
{
    MockRenderBackend backend;
    constexpr uint32_t kThreads    = 6;
    constexpr uint32_t kIterations = 80;

    std::atomic<uint32_t> failures{0};
    std::vector<std::thread> workers;
    workers.reserve(kThreads);

    for (uint32_t t = 0; t < kThreads; ++t) {
        workers.emplace_back([&, t]() {
            for (uint32_t i = 0; i < kIterations; ++i) {
                const auto bRes = backend.CreateBuffer({128u, BufferUsageFlagBit::STORAGE | BufferUsageFlagBit::TRANSFER_SRC, MemoryType::CPU_TO_GPU});
                if (!std::holds_alternative<BufferHandle>(bRes)) {
                    ++failures;
                    continue;
                }
                const auto b = std::get<BufferHandle>(bRes);

                const std::array<uint32_t, 4> data{t, i, t ^ i, 0x55AAu};
                if (!std::holds_alternative<FrameOperationComplete>(backend.WriteHostBuffer(b, 0u, std::as_bytes(std::span{data})))) {
                    ++failures;
                }
                const auto descOpt = backend.GetBufferDesc(b);
                if (!descOpt.has_value() || descOpt->size != 128u) {
                    ++failures;
                }
                const auto blBuf = backend.RegisterBindlessBuffer(b, BindlessResourceKind::STORAGE_BUFFER, 0u, 128u);
                if (!std::holds_alternative<BindlessHandle>(blBuf)) {
                    ++failures;
                } else if (!std::holds_alternative<FrameOperationComplete>(backend.UnregisterBindless(std::get<BindlessHandle>(blBuf)))) {
                    ++failures;
                }
                if (!std::holds_alternative<FrameOperationComplete>(backend.DestroyBuffer(b))) {
                    ++failures;
                }

                BackendImageDesc idesc{};
                idesc.format = PixelFormat::RGBA8_UNORM;
                idesc.extent = {4, 4, 1};
                idesc.usage  = ImageUsageFlagBit::SAMPLED;
                const auto iRes = backend.CreateImage(idesc);
                if (!std::holds_alternative<ImageHandle>(iRes)) {
                    ++failures;
                    continue;
                }
                const auto im    = std::get<ImageHandle>(iRes);
                const auto blImg = backend.RegisterBindlessImage(im, BindlessResourceKind::SAMPLED_IMAGE);
                if (!std::holds_alternative<BindlessHandle>(blImg)) {
                    ++failures;
                } else if (!std::holds_alternative<FrameOperationComplete>(backend.UnregisterBindless(std::get<BindlessHandle>(blImg)))) {
                    ++failures;
                }
                if (!std::holds_alternative<FrameOperationComplete>(backend.DestroyImage(im))) {
                    ++failures;
                }

                const auto sRes = backend.CreateSampler(BackendSamplerDesc{});
                if (!std::holds_alternative<SamplerHandle>(sRes)) {
                    ++failures;
                    continue;
                }
                const auto sm    = std::get<SamplerHandle>(sRes);
                const auto blSmp = backend.RegisterBindlessSampler(sm);
                if (!std::holds_alternative<BindlessHandle>(blSmp)) {
                    ++failures;
                } else if (!std::holds_alternative<FrameOperationComplete>(backend.UnregisterBindless(std::get<BindlessHandle>(blSmp)))) {
                    ++failures;
                }
                if (!std::holds_alternative<FrameOperationComplete>(backend.DestroySampler(sm))) {
                    ++failures;
                }
            }
        });
    }
    for (auto &w : workers) {
        w.join();
    }
    EXPECT_EQ(failures.load(), 0u);
    {
        const auto afterWorkers = backend.GetLiveResourceCounts();
        EXPECT_EQ(afterWorkers.buffers, 0u);
        EXPECT_EQ(afterWorkers.images, 0u);
        EXPECT_EQ(afterWorkers.samplers, 0u);
        EXPECT_EQ(afterWorkers.shaders, 0u);
        EXPECT_EQ(afterWorkers.surfaces, 0u);
        EXPECT_EQ(afterWorkers.bindless, 0u);
    }

    // Stress parallel Dispatch on a verified RenderWorkerPool across 20 consecutive frames.
    auto ctx = MakeReadyContext(backend);
    ASSERT_NE(ctx, nullptr);
    ScopedWrappedWorkerPool pool(4u, 1u);
    const RenderWorkerPool &workerPool = pool.View();
    const auto              dstBuf =
        std::get<BufferHandle>(backend.CreateBuffer({64u, BufferUsageFlagBit::TRANSFER_DST | BufferUsageFlagBit::TRANSFER_SRC, MemoryType::GPU_ONLY}));

    uint64_t prevSerial = 0u;
    for (uint32_t f = 0; f < 20u; ++f) {
        const auto slot     = std::get<BackendFrameSlot>(ctx->BeginSlot());
        const auto sliceRes = ctx->AllocateFrameUpload(slot, 16u, 256u);
        ASSERT_TRUE(std::holds_alternative<BackendUploadSlice>(sliceRes));
        const auto slice = std::get<BackendUploadSlice>(sliceRes);
        const std::array<uint32_t, 4> frameVals{f, f + 1u, f + 2u, f + 3u};
        std::memcpy(slice.cpuPtr, frameVals.data(), sizeof(frameVals));

        const auto uploadDesc = backend.GetBufferDesc(slice.buffer);
        ASSERT_TRUE(uploadDesc.has_value());

        FrameGraphData data;
        FrameGraphBuffer gUp;
        gUp.buffer            = slice.buffer;
        gUp.usage             = uploadDesc->usage;
        gUp.size              = uploadDesc->size;
        gUp.initial           = CopyBufferState::HOST_WRITE;
        gUp.final             = CopyBufferState::HOST_WRITE;
        gUp.initializedRanges = {{slice.offset, slice.size}};
        data.buffers.push_back(gUp);

        FrameGraphBuffer gDst;
        gDst.buffer  = dstBuf;
        gDst.usage   = BufferUsageFlagBit::TRANSFER_DST | BufferUsageFlagBit::TRANSFER_SRC;
        gDst.size    = 64u;
        gDst.initial = CopyBufferState::COMMON;
        gDst.final   = CopyBufferState::COPY_SOURCE;
        data.buffers.push_back(gDst);

        const uint64_t gid = 1000u + f;
        data.passes.push_back(BufferCopyPass{{gid, 0}, {gid, 1}, slice.offset, 0u, 16u});
        data.exports.push_back({{gid, 1}, 0u, 16u});

        const auto graph = std::make_shared<const FrozenFrameGraph>(gid, std::move(data));
        auto       comp  = ctx->Compile(slot, graph);
        ASSERT_TRUE(std::holds_alternative<std::unique_ptr<BackendCompiledFrame>>(comp));
        auto       compiled = std::move(std::get<std::unique_ptr<BackendCompiledFrame>>(comp));
        const auto disp     = ctx->Dispatch(compiled, &workerPool);
        ASSERT_TRUE(std::holds_alternative<EncodingTicket>(disp));
        auto coll = CollectEncodeBounded(*ctx, std::get<EncodingTicket>(disp));
        ASSERT_TRUE(std::holds_alternative<std::unique_ptr<RecordedFrame>>(coll));
        auto recorded = std::move(std::get<std::unique_ptr<RecordedFrame>>(coll));

        ReadbackRequest rb{};
        rb.requestId = 2000u + f;
        rb.kind      = ReadbackKind::BUFFER;
        rb.buffer    = dstBuf;
        rb.offset    = 0u;
        rb.size      = 16u;

        const auto sub = ctx->Submit(recorded, {}, std::span<const ReadbackRequest>(&rb, 1));
        ASSERT_TRUE(std::holds_alternative<SubmissionAccepted>(sub));
        const uint64_t serial = std::get<SubmissionAccepted>(sub).token.serial;
        EXPECT_GT(serial, prevSerial);
        prevSerial = serial;

        backend.CompleteUpTo(serial);
        std::array<FrameCompletion, 2> done;
        ASSERT_EQ(ctx->PollCompleted(done), 1u);
        EXPECT_EQ(done[0].status, FrameCompletionStatus::COMPLETE);

        const auto rbs = ctx->ConsumeReadbacks();
        ASSERT_EQ(rbs.size(), 1u);
        EXPECT_TRUE(rbs[0].succeeded);
        EXPECT_EQ(rbs[0].requestId, 2000u + f);
    }

    ctx->WaitIdle();
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(backend.DestroyBuffer(dstBuf)));
    const auto finalCounts = backend.GetLiveResourceCounts();
    // Pooled FrameUploadArena pages may remain resident inside the backend; user buffers must not leak.
    EXPECT_LE(finalCounts.buffers, FrameContextInit{}.inflightFrames * 2u);
    EXPECT_EQ(finalCounts.images, 0u);
    EXPECT_EQ(finalCounts.samplers, 0u);
    EXPECT_EQ(finalCounts.shaders, 0u);
    EXPECT_EQ(finalCounts.surfaces, 0u);
    EXPECT_EQ(finalCounts.bindless, 0u);
}

TEST(Stage1BackendContractCpuTest, MultiSubresourceImageTrackingStaleGenerationAndImageReadback)
{
    MockRenderBackend backend;
    auto              ctx = MakeReadyContext(backend);
    ASSERT_NE(ctx, nullptr);

    BackendImageDesc mippedDesc{};
    mippedDesc.format      = PixelFormat::RGBA8_UNORM;
    mippedDesc.extent      = {8, 8, 1};
    mippedDesc.mipLevels   = 2;
    mippedDesc.arrayLayers = 2;
    mippedDesc.usage       = ImageUsageFlagBit::TRANSFER_DST | ImageUsageFlagBit::TRANSFER_SRC | ImageUsageFlagBit::SAMPLED;
    const auto mippedImg   = std::get<ImageHandle>(backend.CreateImage(mippedDesc));

    // Exact 4-subresource table succeeds; mismatched count or END element fails.
    const std::vector<ImageLayout> validLayouts = {ImageLayout::GENERAL, ImageLayout::TRANSFER_DST, ImageLayout::SHADER_READ_ONLY,
                                                   ImageLayout::TRANSFER_SRC};
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(ctx->TrackImage(mippedImg, ImageBoundaryState{validLayouts})));

    const auto snapRes = ctx->GetImageState(mippedImg);
    ASSERT_TRUE(std::holds_alternative<TrackedImageStateSnapshot>(snapRes));
    const auto &snap = std::get<TrackedImageStateSnapshot>(snapRes);
    EXPECT_EQ(snap.accepted.At(0), ImageLayout::GENERAL);
    EXPECT_EQ(snap.accepted.At(1), ImageLayout::TRANSFER_DST);
    EXPECT_EQ(snap.accepted.At(2), ImageLayout::SHADER_READ_ONLY);
    EXPECT_EQ(snap.accepted.At(3), ImageLayout::TRANSFER_SRC);

    // Stale-generation handle rejected by tracking queries and untrack.
    ImageHandle stale = mippedImg;
    stale.generation  = mippedImg.generation + 11u;
    EXPECT_TRUE(std::holds_alternative<FrameError>(ctx->GetImageState(stale)));
    EXPECT_TRUE(std::holds_alternative<FrameError>(ctx->UntrackImage(stale)));

    // Upload mip 0 layer 0 via zero-copy staging and read it back via split frame submit + IMAGE ReadbackRequest.
    const std::vector<uint8_t> imgPayload(256u, 0x5Au);
    const auto                 imgUploadRes = SubmitZeroCopyImageBytes(backend, mippedImg, 0u, 0u, {0, 0, 0}, {8, 8, 1}, 32u, imgPayload);
    ASSERT_TRUE(std::holds_alternative<SyncPoint>(imgUploadRes));
    backend.CompleteUpTo(std::get<SyncPoint>(imgUploadRes).value);

    ReadbackRequest imgRb{};
    imgRb.requestId = 909u;
    imgRb.kind      = ReadbackKind::IMAGE;
    imgRb.image     = mippedImg;
    imgRb.subRange  = {0u, 1u, 0u, 1u, AspectFlagBit::COLOR_BIT};
    imgRb.extent    = {8u, 8u, 1u};

    FrameGraphData  rbGraphData;
    FrameGraphImage transientImg;
    transientImg.transient         = true;
    transientImg.descriptor.format = PixelFormat::RGBA8_UNORM;
    transientImg.descriptor.extent = {4u, 4u, 1u};
    transientImg.descriptor.usage  = ImageUsageFlagBit::RENDER_TARGET;
    transientImg.final             = ImageLayout::GENERAL;
    rbGraphData.images.push_back(std::move(transientImg));
    FrameRasterPass rasterPass;
    rasterPass.color      = {911u, 0u};
    rasterPass.sideEffect = true;
    rbGraphData.passes.push_back(std::move(rasterPass));

    const auto slotRes = ctx->BeginSlot();
    ASSERT_TRUE(std::holds_alternative<BackendFrameSlot>(slotRes));
    auto compRes = ctx->Compile(std::get<BackendFrameSlot>(slotRes), std::make_shared<const FrozenFrameGraph>(911u, std::move(rbGraphData)));
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<BackendCompiledFrame>>(compRes));
    auto compiled = std::move(std::get<std::unique_ptr<BackendCompiledFrame>>(compRes));
    auto dispRes  = ctx->Dispatch(compiled, nullptr);
    ASSERT_TRUE(std::holds_alternative<EncodingTicket>(dispRes));
    auto collRes = CollectEncodeBounded(*ctx, std::get<EncodingTicket>(dispRes));
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<RecordedFrame>>(collRes));
    auto       recorded  = std::move(std::get<std::unique_ptr<RecordedFrame>>(collRes));
    const auto submitRes = ctx->Submit(recorded, {}, std::span<const ReadbackRequest>(&imgRb, 1));
    ASSERT_TRUE(std::holds_alternative<SubmissionAccepted>(submitRes));
    backend.CompleteTimeline(ctx->GetTimelineId(), std::get<SubmissionAccepted>(submitRes).token.serial);

    const auto completed = ctx->ConsumeReadbacks();
    ASSERT_EQ(completed.size(), 1u);
    EXPECT_TRUE(completed[0].succeeded);
    EXPECT_EQ(completed[0].requestId, 909u);
    ASSERT_EQ(completed[0].payload.size(), 256u);
    EXPECT_EQ(completed[0].payload[0], 0x5Au);
    EXPECT_EQ(completed[0].payload[255], 0x5Au);

    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(ctx->UntrackImage(mippedImg)));
    ctx->WaitIdle();
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(backend.DestroyImage(mippedImg)));
    EXPECT_EQ(backend.GetLiveResourceCounts().images, 0u);
}
