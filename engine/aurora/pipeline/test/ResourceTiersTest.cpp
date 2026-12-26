//
// Resource binding and shared declaration reflection validation.
//

#include "AuroraTestHelper.h"

#include <aurora/backend/IFrameContext.h>
#include <aurora/backend/IRenderBackend.h>
#include <aurora/rdg/FrameBindings.h>
#include <aurora/rdg/FrozenFrameGraph.h>
#include <aurora/shader/ShaderCompilerSlang.h>
#include <aurora/shader/ShaderFileSystem.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <variant>
#include <vector>

using namespace sky;
using namespace sky::aurora;
using namespace sky::aurora::test;

namespace {

    ShaderHandle MakeDynamicBatchShader(IRenderBackend &backend, uint32_t &set, uint32_t &binding, uint32_t &blockSize)
    {
        const char *src = R"(
#include <aurora/pipeline/MaterialBlock.slangh>
[AuroraResource(1, 0, "test/ResourceTiers")]
RWStructuredBuffer<float4> values : register(u0, space1);
[shader("compute")]
[numthreads(1, 1, 1)]
void mainCS() { values[0] = gMaterial.tint; }
)";

        ShaderFileSystem files;
        files.AddSearchPath(AURORA_SHADER_ASSET_DIR);
        ShaderCompilerSlang compiler;
        ShaderCompileDesc   d{};
        d.fileSystem = &files;
        d.source     = src;
        d.entry      = "mainCS";
        d.stage      = ShaderStageFlagBit::CS;
        d.target     = ShaderTarget::SPIRV;

        ShaderCompileResult r{};
        if (!compiler.Compile(d, r)) {
            return {};
        }

        set       = 0;
        binding   = 0;
        blockSize = 0;
        for (const auto &res : r.reflection.resources) {
            if (res.type == ShaderResourceType::UNIFORM_BUFFER) {
                set     = res.set;
                binding = res.binding;
            }
        }
        for (const auto &block : r.reflection.blocks) {
            if (block.set == set && block.binding == binding) {
                blockSize = block.size;
            }
        }
        if (blockSize == 0) {
            return {};
        }

        BackendShaderDesc shaderDesc{};
        shaderDesc.stages.push_back(std::make_shared<const ShaderStageArtifact>(r));
        shaderDesc.bindingPolicies.push_back({set, binding, ShaderResourceType::UNIFORM_BUFFER_DYNAMIC});
        const auto created = backend.CreateShader(shaderDesc);
        if (!std::holds_alternative<ShaderHandle>(created)) {
            return {};
        }
        return std::get<ShaderHandle>(created);
    }

    std::shared_ptr<const FrozenFrameGraph> BuildDynamicUboComputeGraph(uint64_t        graphId,
                                                                        IRenderBackend &backend,
                                                                        ShaderHandle    shader,
                                                                        BufferHandle    uniformBuf,
                                                                        uint64_t        uniformBufSize,
                                                                        uint32_t        uboSet,
                                                                        uint32_t        uboBinding,
                                                                        uint64_t        uboRangeSize,
                                                                        uint32_t        uboDynamicOffset,
                                                                        BufferHandle    storageBuf,
                                                                        uint64_t        storageBufSize)
    {
        FrameGraphData data{};

        FrameGraphBuffer uboDecl{};
        uboDecl.buffer      = uniformBuf;
        uboDecl.usage       = BufferUsageFlagBit::UNIFORM;
        uboDecl.size        = uniformBufSize;
        uboDecl.initial     = CopyBufferState::COMMON;
        uboDecl.final       = CopyBufferState::COMMON;
        uboDecl.initialized = true;
        data.buffers.push_back(uboDecl);

        FrameGraphBuffer storageDecl{};
        storageDecl.buffer      = storageBuf;
        storageDecl.usage       = BufferUsageFlagBit::STORAGE;
        storageDecl.size        = storageBufSize;
        storageDecl.initial     = CopyBufferState::COMMON;
        storageDecl.final       = CopyBufferState::COMMON;
        storageDecl.initialized = true;
        data.buffers.push_back(storageDecl);

        data.shaders.push_back(GraphShaderMetadata{shader, backend.GetShaderReflection(shader)});

        FrameComputePass pass{};
        pass.shader     = shader;
        pass.dispatch   = CmdDispatch{1u, 1u, 1u};
        pass.sideEffect = true;

        ComputeBindingDraft draft{};
        draft.buffers.push_back(FrameBufferBinding{
            .set           = uboSet,
            .binding       = uboBinding,
            .range         = {GraphBufferHandle{graphId, 0u}, 0u, uboRangeSize},
            .dynamicOffset = uboDynamicOffset,
            .access        = FrameAccessMode::READ,
            .kind          = FrameBufferBindingKind::UNIFORM,
        });
        draft.buffers.push_back(FrameBufferBinding{
            .set            = 1u,
            .binding        = 0u,
            .range          = {GraphBufferHandle{graphId, 1u}, 0u, storageBufSize},
            .dynamicOffset  = 0u,
            .access         = FrameAccessMode::READ_WRITE,
            .kind           = FrameBufferBindingKind::STORAGE,
            .resourceAccess = ShaderResourceAccess::READ_WRITE,
            .bufferKind     = ShaderBufferKind::STRUCTURED,
            .elementStride  = 16u,
        });
        const auto bindRes = SetComputeBindings(pass, std::move(draft));
        EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(bindRes));

        data.passes.emplace_back(std::move(pass));
        data.exports.push_back(GraphBufferExport{GraphBufferHandle{graphId, 1u}, 0u, storageBufSize});
        return std::make_shared<const FrozenFrameGraph>(graphId, std::move(data));
    }

} // namespace

TEST_F(AuroraVulkanTest, BatchDynamicUboStableBinding)
{
    auto *device = GetDevice();
    ASSERT_NE(device, nullptr);

    auto backendRes = device->CreateRenderBackend({});
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<IRenderBackend>>(backendRes))
        << std::get<FrameError>(backendRes).message;
    auto backend = std::move(std::get<std::unique_ptr<IRenderBackend>>(backendRes));

    uint32_t           set = 0, binding = 0, blockSize = 0;
    const ShaderHandle batchShader = MakeDynamicBatchShader(*backend, set, binding, blockSize);
    ASSERT_TRUE(batchShader.IsValid());
    ASSERT_GT(blockSize, 0u);

    const auto refl = backend->GetShaderReflection(batchShader);
    ASSERT_NE(refl, nullptr);
    const bool hasDynamicUbo = std::ranges::any_of(refl->resources, [&](const ShaderResource &r) {
        return r.set == set && r.binding == binding && r.type == ShaderResourceType::UNIFORM_BUFFER_DYNAMIC;
    });
    EXPECT_TRUE(hasDynamicUbo);

    const uint32_t minAlign = std::max<uint32_t>(256u, backend->GetCapabilities().minUniformBufferOffsetAlignment);
    const uint64_t uboSize  = std::max<uint64_t>(static_cast<uint64_t>(blockSize), minAlign) * 4u;

    BackendBufferDesc uboDesc{};
    uboDesc.size   = uboSize;
    uboDesc.usage  = BufferUsageFlagBit::UNIFORM;
    uboDesc.memory = MemoryType::CPU_TO_GPU;
    const auto uboRes = backend->CreateBuffer(uboDesc);
    ASSERT_TRUE(std::holds_alternative<BufferHandle>(uboRes));
    const BufferHandle uboBuf = std::get<BufferHandle>(uboRes);

    std::vector<std::byte> initBytes(static_cast<size_t>(uboSize), std::byte{0});
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(backend->WriteHostBuffer(uboBuf, 0u, initBytes)));

    constexpr uint64_t kStorageSize = 64u;
    BackendBufferDesc  storageDesc{};
    storageDesc.size   = kStorageSize;
    storageDesc.usage  = BufferUsageFlagBit::STORAGE;
    storageDesc.memory = MemoryType::GPU_ONLY;
    const auto storageRes = backend->CreateBuffer(storageDesc);
    ASSERT_TRUE(std::holds_alternative<BufferHandle>(storageRes));
    const BufferHandle storageBuf = std::get<BufferHandle>(storageRes);

    auto ctxRes = backend->CreateFrameContext({});
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<IFrameContext>>(ctxRes));
    auto ctx = std::move(std::get<std::unique_ptr<IFrameContext>>(ctxRes));

    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(ctx->TrackBuffer(uboBuf, CopyBufferState::COMMON)));
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(ctx->TrackBuffer(storageBuf, CopyBufferState::COMMON)));

    // Two frames binding the same dynamic UBO with explicit range blockSize and distinct aligned dynamic offsets.
    for (uint32_t frame = 0u; frame < 2u; ++frame) {
        const auto slotRes = ctx->BeginSlot();
        ASSERT_TRUE(std::holds_alternative<BackendFrameSlot>(slotRes));
        const auto slot = std::get<BackendFrameSlot>(slotRes);

        const auto graph = BuildDynamicUboComputeGraph(
            frame + 1u, *backend, batchShader, uboBuf, uboSize, set, binding, blockSize, frame * minAlign, storageBuf, kStorageSize);
        auto compileRes = ctx->Compile(slot, graph);
        ASSERT_TRUE(std::holds_alternative<std::unique_ptr<BackendCompiledFrame>>(compileRes))
            << (std::holds_alternative<FrameError>(compileRes) ? std::get<FrameError>(compileRes).message : "");
        auto compiled = std::move(std::get<std::unique_ptr<BackendCompiledFrame>>(compileRes));

        const auto dispatchRes = ctx->Dispatch(compiled, nullptr);
        ASSERT_TRUE(std::holds_alternative<EncodingTicket>(dispatchRes));
        auto collectRes = ctx->TryCollect(std::get<EncodingTicket>(dispatchRes));
        ASSERT_TRUE(std::holds_alternative<std::unique_ptr<RecordedFrame>>(collectRes));
        auto recorded = std::move(std::get<std::unique_ptr<RecordedFrame>>(collectRes));

        const auto submitRes = ctx->Submit(recorded);
        ASSERT_TRUE(std::holds_alternative<SubmissionAccepted>(submitRes)) << std::get<SubmissionRejected>(submitRes).error.message;
        ctx->WaitIdle();
        std::array<FrameCompletion, 2> completed{};
        (void)ctx->PollCompleted(completed);
    }

    ctx.reset();
    backend->WaitIdle();
    EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(backend->DestroyBuffer(storageBuf)));
    EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(backend->DestroyBuffer(uboBuf)));
    EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(backend->DestroyShader(batchShader)));
}

TEST_F(AuroraVulkanTest, BatchDynamicUboRangeZeroRejected)
{
    auto *device = GetDevice();
    ASSERT_NE(device, nullptr);

    auto backendRes = device->CreateRenderBackend({});
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<IRenderBackend>>(backendRes))
        << std::get<FrameError>(backendRes).message;
    auto backend = std::move(std::get<std::unique_ptr<IRenderBackend>>(backendRes));

    uint32_t           set = 0, binding = 0, blockSize = 0;
    const ShaderHandle batchShader = MakeDynamicBatchShader(*backend, set, binding, blockSize);
    ASSERT_TRUE(batchShader.IsValid());

    constexpr uint64_t kUboSize = 1024u;
    BackendBufferDesc  uboDesc{};
    uboDesc.size   = kUboSize;
    uboDesc.usage  = BufferUsageFlagBit::UNIFORM;
    uboDesc.memory = MemoryType::CPU_TO_GPU;
    const auto uboRes = backend->CreateBuffer(uboDesc);
    ASSERT_TRUE(std::holds_alternative<BufferHandle>(uboRes));
    const BufferHandle uboBuf = std::get<BufferHandle>(uboRes);

    constexpr uint64_t kStorageSize = 64u;
    BackendBufferDesc  storageDesc{};
    storageDesc.size   = kStorageSize;
    storageDesc.usage  = BufferUsageFlagBit::STORAGE;
    storageDesc.memory = MemoryType::GPU_ONLY;
    const auto storageRes = backend->CreateBuffer(storageDesc);
    ASSERT_TRUE(std::holds_alternative<BufferHandle>(storageRes));
    const BufferHandle storageBuf = std::get<BufferHandle>(storageRes);

    auto ctxRes = backend->CreateFrameContext({});
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<IFrameContext>>(ctxRes));
    auto ctx = std::move(std::get<std::unique_ptr<IFrameContext>>(ctxRes));

    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(ctx->TrackBuffer(uboBuf, CopyBufferState::COMMON)));
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(ctx->TrackBuffer(storageBuf, CopyBufferState::COMMON)));

    const auto slotRes = ctx->BeginSlot();
    ASSERT_TRUE(std::holds_alternative<BackendFrameSlot>(slotRes));
    const auto slot = std::get<BackendFrameSlot>(slotRes);

    // Dynamic UBO requires an explicit nonzero range covering the reflected block.
    const auto graph      = BuildDynamicUboComputeGraph(1u, *backend, batchShader, uboBuf, kUboSize, set, binding, 0u, 0u, storageBuf, kStorageSize);
    const auto compileRes = ctx->Compile(slot, graph);
    EXPECT_TRUE(std::holds_alternative<FrameError>(compileRes));
    EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(ctx->Discard(slot)));

    ctx.reset();
    backend->WaitIdle();
    EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(backend->DestroyBuffer(storageBuf)));
    EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(backend->DestroyBuffer(uboBuf)));
    EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(backend->DestroyShader(batchShader)));
}
