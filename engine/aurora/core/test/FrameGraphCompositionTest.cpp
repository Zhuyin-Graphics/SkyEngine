//
// Created on 2026/10/27.
//

#include "AuroraTestHelper.h"
#include "RendererRuntime.h"
#include "graph/FrameComposer.h"
#include "graph/FrameFeatureRegistry.h"
#include "resource/RenderResourceManager.h"
#include "RenderThreadSystem.h"

#include <array>
#include <aurora/backend/IFrameContext.h>
#include <aurora/backend/IRenderBackend.h>
#include <aurora/renderer/MaterialBinder.h>
#include <aurora/renderer/PassResourceBindings.h>
#include <aurora/renderer/RendererProvider.h>
#include <aurora/renderer/RenderResourceHandles.h>
#include <aurora/rhi/ShaderArtifact.h>
#include <common/MockRenderBackend.h>
#include <core/hash/Fnv1a.h>
#include <deque>
#include <type_traits>

using namespace sky;
using namespace sky::aurora;

namespace {
    ShaderHandle CreateMockReflectionShader(MockRenderBackend &backend, ShaderReflection source)
    {
        BackendShaderDesc desc{};
        desc.stages.push_back(std::make_shared<ShaderStageArtifact>());
        desc.reflection = std::move(source);
        auto created    = backend.CreateShader(desc);
        EXPECT_TRUE(std::holds_alternative<ShaderHandle>(created))
            << (std::holds_alternative<FrameError>(created) ? std::get<FrameError>(created).message : "");
        return std::holds_alternative<ShaderHandle>(created) ? std::get<ShaderHandle>(created) : ShaderHandle{};
    }

    ShaderReflection UniformReflection()
    {
        ShaderResource resource;
        resource.name             = "Pass";
        resource.type             = ShaderResourceType::UNIFORM_BUFFER_DYNAMIC;
        resource.set              = 1;
        resource.stages           = ShaderStageFlagBit::FS;
        resource.declarationOwner = "test/framegraph-composition";
        ShaderBlockMember field{
            .name = "gain", .offset = 0, .size = 4, .scalarType = ShaderScalarType::FLOAT, .kind = ShaderTypeKind::SCALAR, .alignment = 4};
        ShaderReflection reflection;
        reflection.resources      = {resource};
        reflection.declarations   = reflection.resources;
        reflection.blocks         = {{"Pass", "PassData", 1, 0, 16, {field}, 16}};
        reflection.declaredBlocks = reflection.blocks;
        reflection.kind           = ShaderReflectionKind::PROGRAM;
        reflection.complete       = true;
        reflection.stages         = ShaderStageFlagBit::FS;
        reflection.bindingModel   = ShaderBindingModel::VULKAN_DESCRIPTORS;
        reflection.nativeBindings = {{1, 0, ShaderStageFlagBit::FS, 0, ShaderNativeCategory::DESCRIPTOR, 1, 1}};
        return reflection;
    }

    class FrameGraphComposition : public testing::Test {
    protected:
        void SetUp() override
        {
#if defined(SKY_PLATFORM_MACOS) || defined(SKY_PLATFORM_IOS)
            constexpr auto api = API::METAL;
#else
            constexpr auto api = API::VULKAN;
#endif
            auto acquired = Instance::Get()->Acquire({"FrameGraphComposition", "SkyEngine", true, api});
            ASSERT_TRUE(std::holds_alternative<std::unique_ptr<Instance::DeviceSession>>(acquired));
            session = std::move(std::get<std::unique_ptr<Instance::DeviceSession>>(acquired));
            device  = session->GetDevice();
            ASSERT_TRUE(device);
            RenderBackendInit info{};
            auto              created = device->CreateRenderBackend(info);
            ASSERT_TRUE(std::holds_alternative<std::unique_ptr<IRenderBackend>>(created));
            backend = std::move(std::get<std::unique_ptr<IRenderBackend>>(created));
            ASSERT_TRUE(backend);
            auto ctxCreated = backend->CreateFrameContext();
            ASSERT_TRUE(std::holds_alternative<std::unique_ptr<IFrameContext>>(ctxCreated));
            frameContext = std::move(std::get<std::unique_ptr<IFrameContext>>(ctxCreated));
            ASSERT_TRUE(frameContext);
            anchor           = std::make_shared<BackendLifetimeAnchor>(backend.get());
            const auto begun = frameContext->BeginSlot();
            ASSERT_TRUE(std::holds_alternative<BackendFrameSlot>(begun));
            inputs.slot = std::get<BackendFrameSlot>(begun);
        }
        void TearDown() override
        {
            if (frameContext) {
                if (inputs.slot.IsValid()) {
                    (void)frameContext->Discard(inputs.slot);
                }
                frameContext->WaitIdle();
                frameContext.reset();
            }
            if (anchor) {
                anchor->Detach();
                anchor.reset();
            }
            backend.reset();
            device = nullptr;
            session.reset();
            Instance::Destroy();
        }
        std::unique_ptr<Instance::DeviceSession> session;
        Device                                  *device = nullptr;
        std::unique_ptr<IRenderBackend>        backend;
        std::unique_ptr<IFrameContext>         frameContext;
        std::shared_ptr<BackendLifetimeAnchor> anchor;
        FrameBuildInputs                       inputs;
    };
} // namespace

TEST_F(FrameGraphComposition, SharedParameterGroupsDoNotExhaustTheUniformBudget)
{
    MockRenderBackendConfig cfg{};
    cfg.capabilities.minUniformBufferOffsetAlignment = 4096u;
    cfg.uploadPageBytes                              = 4096u;
    cfg.maxUploadBytes                               = 4096u;
    MockRenderBackend mockBackend(cfg);
    FrameContextInit  ctxInit{};
    ctxInit.uploadRingBytes = 4096u;
    ctxInit.maxUploadBytes  = 4096u;
    auto mockCtxRes         = mockBackend.CreateFrameContext(ctxInit);
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<IFrameContext>>(mockCtxRes));
    auto mockCtx = std::move(std::get<std::unique_ptr<IFrameContext>>(mockCtxRes));
    FrameBuildInputs mockInputs;
    const auto       begun = mockCtx->BeginSlot();
    ASSERT_TRUE(std::holds_alternative<BackendFrameSlot>(begun));
    mockInputs.slot = std::get<BackendFrameSlot>(begun);

    FrameGraphBuilder builder;
    FrameComposer     composer(mockBackend, builder, mockInputs, nullptr, nullptr, nullptr, nullptr, mockCtx.get());
    const auto        reflection = UniformReflection();
    const auto        shader     = CreateMockReflectionShader(mockBackend, reflection);
    ASSERT_TRUE(shader.IsValid());
    PassResourceBindings pass(reflection);
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(pass.Data(Name("Pass.gain"), MakeShaderData(0.25f))));
    const PassResourceBindings *groups[]{&pass};
    RasterDraw                  first, second;
    first.shader = second.shader = shader;
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(PassResourceBindings::Apply(composer, first, groups)));
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(PassResourceBindings::Apply(composer, second, groups)));
    EXPECT_EQ(first.groups[1].group, second.groups[1].group);
    const auto firstBindings  = ResolveRasterBindings(first);
    const auto secondBindings = ResolveRasterBindings(second);
    ASSERT_EQ(firstBindings.uniforms.size(), 1u);
    ASSERT_EQ(secondBindings.uniforms.size(), 1u);
    EXPECT_EQ(firstBindings.uniforms[0].dynamicOffset, secondBindings.uniforms[0].dynamicOffset);

    PassResourceBindings changed(reflection);
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(changed.Data(Name("Pass.gain"), MakeShaderData(0.75f))));
    const PassResourceBindings *changedGroups[]{&changed};
    const auto                  previous = second.groups[1].group;
    const auto                  failed   = PassResourceBindings::Apply(composer, second, changedGroups);
    ASSERT_TRUE(std::holds_alternative<FrameError>(failed));
    EXPECT_EQ(std::get<FrameError>(failed).code, FrameErrorCode::OUT_OF_MEMORY);
    EXPECT_EQ(second.groups[1].group, previous);

    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(mockCtx->Discard(mockInputs.slot)));
    EXPECT_TRUE(std::holds_alternative<FrameError>(PassResourceBindings::Apply(composer, second, groups)));
    mockCtx->WaitIdle();
}

TEST_F(FrameGraphComposition, ShaderLayoutIdentityPreventsParameterGroupReuse)
{
    MockRenderBackend mockBackend;
    auto              mockCtxRes = mockBackend.CreateFrameContext();
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<IFrameContext>>(mockCtxRes));
    auto mockCtx = std::move(std::get<std::unique_ptr<IFrameContext>>(mockCtxRes));
    FrameBuildInputs mockInputs;
    const auto       begun = mockCtx->BeginSlot();
    ASSERT_TRUE(std::holds_alternative<BackendFrameSlot>(begun));
    mockInputs.slot = std::get<BackendFrameSlot>(begun);

    FrameGraphBuilder builder;
    FrameComposer     composer(mockBackend, builder, mockInputs, nullptr, nullptr, nullptr, nullptr, mockCtx.get());
    const auto        reflection   = UniformReflection();
    const auto        firstShader  = CreateMockReflectionShader(mockBackend, reflection);
    const auto        secondShader = CreateMockReflectionShader(mockBackend, reflection);
    ASSERT_TRUE(firstShader.IsValid() && secondShader.IsValid());
    ShaderParameterTransactionState state;
    state.fields[0]["gain"] = MakeShaderData(0.5f);
    const auto first        = composer.MaterializeParameters(firstShader, 1, state, {});
    const auto second       = composer.MaterializeParameters(secondShader, 1, state, {});
    ASSERT_TRUE(std::holds_alternative<FrameBindingGroupUse>(first));
    ASSERT_TRUE(std::holds_alternative<FrameBindingGroupUse>(second));
    EXPECT_NE(std::get<FrameBindingGroupUse>(first).group, std::get<FrameBindingGroupUse>(second).group);
    EXPECT_EQ(std::get<FrameBindingGroupUse>(first).group->GetData().layoutOwner, firstShader);
    EXPECT_EQ(std::get<FrameBindingGroupUse>(second).group->GetData().layoutOwner, secondShader);
    (void)mockCtx->Discard(mockInputs.slot);
    mockCtx->WaitIdle();
}

TEST_F(FrameGraphComposition, FeatureCanDeclareGpuOnlyComputeStorageWithoutAnUpload)
{
    MockRenderBackend mockBackend;
    auto              mockCtxRes = mockBackend.CreateFrameContext();
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<IFrameContext>>(mockCtxRes));
    auto mockCtx = std::move(std::get<std::unique_ptr<IFrameContext>>(mockCtxRes));
    FrameBuildInputs mockInputs;
    const auto       begun = mockCtx->BeginSlot();
    ASSERT_TRUE(std::holds_alternative<BackendFrameSlot>(begun));
    mockInputs.slot = std::get<BackendFrameSlot>(begun);

    FrameGraphBuilder       builder;
    FrameComposer           composer(mockBackend, builder, mockInputs, nullptr, nullptr, nullptr, nullptr, mockCtx.get());
    FrameGraphDeclarations &graph = composer;
    Buffer::Descriptor      descriptor;
    descriptor.size    = 32;
    descriptor.memory  = MemoryType::GPU_ONLY;
    descriptor.usage   = BufferUsageFlagBit::STORAGE;
    const auto created = graph.CreateBuffer(descriptor);
    ASSERT_TRUE(std::holds_alternative<GraphBufferHandle>(created));
    const auto       buffer = std::get<GraphBufferHandle>(created);
    ShaderReflection reflection;
    ShaderResource   output;
    output.name             = "output";
    output.declarationOwner = "test/compute";
    output.type             = ShaderResourceType::STORAGE_BUFFER;
    output.bufferKind       = ShaderBufferKind::STRUCTURED;
    output.elementStride    = 4;
    output.access           = ShaderResourceAccess::READ_WRITE;
    output.stages           = ShaderStageFlagBit::CS;
    reflection.resources    = {output};
    reflection.declarations = reflection.resources;
    reflection.kind         = ShaderReflectionKind::PROGRAM;
    reflection.complete     = true;
    reflection.stages       = ShaderStageFlagBit::CS;
    reflection.bindingModel = ShaderBindingModel::VULKAN_DESCRIPTORS;
    reflection.nativeBindings = {{0, 0, ShaderStageFlagBit::CS, 0, ShaderNativeCategory::DESCRIPTOR, 0, 1}};
    FrameComputePass compute;
    compute.shader = CreateMockReflectionShader(mockBackend, reflection);
    ASSERT_TRUE(compute.shader.IsValid());
    ComputeBindingDraft bindings;
    bindings.buffers.push_back({0, 0, {buffer, 0, 32}, 0, FrameAccessMode::WRITE});
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(SetComputeBindings(compute, std::move(bindings))));
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(graph.Compute(std::move(compute))));
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(graph.Export(GraphBufferExport{buffer, 0, 32})));
    const auto frozen = builder.Freeze();
    ASSERT_TRUE(std::holds_alternative<std::shared_ptr<const FrozenFrameGraph>>(frozen));
    const auto &data = std::get<std::shared_ptr<const FrozenFrameGraph>>(frozen)->GetData();
    ASSERT_EQ(data.buffers.size(), 1u);
    EXPECT_TRUE(data.buffers[0].transient);
    EXPECT_FALSE(data.buffers[0].buffer.IsValid());
    ASSERT_EQ(data.passes.size(), 1u);
    EXPECT_TRUE(std::holds_alternative<FrameComputePass>(data.passes[0]));
    EXPECT_TRUE(std::holds_alternative<FrameGraphAnalysis>(AnalyzeFrameGraph(*std::get<std::shared_ptr<const FrozenFrameGraph>>(frozen))));
    (void)mockCtx->Discard(mockInputs.slot);
    mockCtx->WaitIdle();
}

TEST_F(FrameGraphComposition, CachedExternalUniformCanReturnToTheDefaultDynamicOffset)
{
    MockRenderBackend mockBackend;
    auto              mockCtxRes = mockBackend.CreateFrameContext();
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<IFrameContext>>(mockCtxRes));
    auto mockCtx = std::move(std::get<std::unique_ptr<IFrameContext>>(mockCtxRes));
    FrameBuildInputs mockInputs;
    const auto       begun = mockCtx->BeginSlot();
    ASSERT_TRUE(std::holds_alternative<BackendFrameSlot>(begun));
    mockInputs.slot = std::get<BackendFrameSlot>(begun);

    FrameGraphBuilder builder;
    FrameComposer     composer(mockBackend, builder, mockInputs, nullptr, nullptr, nullptr, nullptr, mockCtx.get());
    const auto        shader = CreateMockReflectionShader(mockBackend, UniformReflection());
    ASSERT_TRUE(shader.IsValid());
    ShaderParameterTransactionState state;
    state.resources[{0, 0}] = {0, 0, 0, ShaderResourceType::UNIFORM_BUFFER_DYNAMIC};
    RasterBindingDraft resources;
    resources.uniforms = {{1, 0, {{7, 0}, 0, 16}, 256}};
    const auto first   = composer.MaterializeParameters(shader, 1, state, resources);
    ASSERT_TRUE(std::holds_alternative<FrameBindingGroupUse>(first));
    resources.uniforms.front().dynamicOffset = 0;
    const auto second                        = composer.MaterializeParameters(shader, 1, state, resources);
    ASSERT_TRUE(std::holds_alternative<FrameBindingGroupUse>(second));
    EXPECT_EQ(std::get<FrameBindingGroupUse>(first).group, std::get<FrameBindingGroupUse>(second).group);
    EXPECT_TRUE(std::get<FrameBindingGroupUse>(second).bufferUses.empty());
    EXPECT_EQ(std::get<FrameBindingGroupUse>(first).bufferUses.front().dynamicOffset, 256u);
    (void)mockCtx->Discard(mockInputs.slot);
    mockCtx->WaitIdle();
}

TEST_F(FrameGraphComposition, MismatchedParameterResourcesFailBeforeUniformAllocation)
{
    MockRenderBackendConfig cfg{};
    cfg.capabilities.minUniformBufferOffsetAlignment = 4096u;
    cfg.uploadPageBytes                              = 4096u;
    cfg.maxUploadBytes                               = 4096u;
    MockRenderBackend mockBackend(cfg);
    FrameContextInit  ctxInit{};
    ctxInit.uploadRingBytes = 4096u;
    ctxInit.maxUploadBytes  = 4096u;
    auto mockCtxRes         = mockBackend.CreateFrameContext(ctxInit);
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<IFrameContext>>(mockCtxRes));
    auto mockCtx = std::move(std::get<std::unique_ptr<IFrameContext>>(mockCtxRes));
    FrameBuildInputs mockInputs;
    const auto       begun = mockCtx->BeginSlot();
    ASSERT_TRUE(std::holds_alternative<BackendFrameSlot>(begun));
    mockInputs.slot = std::get<BackendFrameSlot>(begun);

    FrameGraphBuilder builder;
    FrameComposer     composer(mockBackend, builder, mockInputs, nullptr, nullptr, nullptr, nullptr, mockCtx.get());
    auto              reflection = UniformReflection();
    ShaderResource    image;
    image.name             = "Input";
    image.set              = 1;
    image.binding          = 1;
    image.type             = ShaderResourceType::SAMPLED_IMAGE;
    image.texture          = {ShaderTextureDimension::D2, ShaderScalarType::FLOAT, 4};
    image.stages           = ShaderStageFlagBit::FS;
    image.declarationOwner = "test/framegraph-composition";
    reflection.resources.push_back(image);
    reflection.declarations.push_back(image);
    reflection.nativeBindings.push_back({1, 1, ShaderStageFlagBit::FS, 1, ShaderNativeCategory::DESCRIPTOR, 1, 1});
    const auto shader = CreateMockReflectionShader(mockBackend, reflection);
    ASSERT_TRUE(shader.IsValid());
    ShaderParameterTransactionState state;
    state.fields[0]["gain"] = MakeShaderData(0.5f);
    state.resources[{1, 0}] = {1, 0, 0, ShaderResourceType::SAMPLED_IMAGE};
    RasterBindingDraft resources;
    resources.images    = {{1, 2, {7, 0}, {}}};
    const auto rejected = composer.MaterializeParameters(shader, 1, state, resources);
    ASSERT_TRUE(std::holds_alternative<FrameError>(rejected));
    EXPECT_EQ(std::get<FrameError>(rejected).code, FrameErrorCode::INVALID_ARGUMENT);

    // Budget holds exactly one aligned uniform slot; succeeding proves the rejected call allocated 0 bytes.
    resources.images.front().binding = 1;
    ASSERT_TRUE(std::holds_alternative<FrameBindingGroupUse>(composer.MaterializeParameters(shader, 1, state, resources)));
    state.fields[31]["unused"] = MakeShaderData(0.5f);
    const auto unused          = composer.MaterializeParameters(shader, 1, state, resources);
    ASSERT_TRUE(std::holds_alternative<FrameError>(unused));
    EXPECT_EQ(std::get<FrameError>(unused).code, FrameErrorCode::INVALID_ARGUMENT);
    (void)mockCtx->Discard(mockInputs.slot);
    mockCtx->WaitIdle();
}

TEST_F(FrameGraphComposition, PersistentBufferImportKeepsOwnershipAndRejectsConflicts)
{
    FrameGraphBuilder builder;
    FrameComposer     composer(*backend, builder, inputs, nullptr, anchor, nullptr, nullptr, frameContext.get());
    BackendBufferDesc descriptor{};
    descriptor.size   = 64;
    descriptor.memory = MemoryType::GPU_ONLY;
    descriptor.usage  = BufferUsageFlagBit::STORAGE | BufferUsageFlagBit::TRANSFER_DST;
    auto created      = backend->CreateBuffer(descriptor);
    ASSERT_TRUE(std::holds_alternative<BufferHandle>(created));
    const auto persistent = std::get<BufferHandle>(created);
    const auto alias      = persistent;

    const auto imported = composer.ImportBuffer(persistent, CopyBufferState::COMMON, CopyBufferState::COMMON, false);
    ASSERT_TRUE(std::holds_alternative<GraphBufferHandle>(imported));
    const auto handle = std::get<GraphBufferHandle>(imported);

    const auto duplicate = composer.ImportBuffer(alias, CopyBufferState::COMMON, CopyBufferState::COMMON, false);
    ASSERT_TRUE(std::holds_alternative<GraphBufferHandle>(duplicate));
    EXPECT_EQ(std::get<GraphBufferHandle>(duplicate).index, handle.index);

    const auto conflict = composer.ImportBuffer(alias, CopyBufferState::COMMON, CopyBufferState::COMMON, true);
    ASSERT_TRUE(std::holds_alternative<FrameError>(conflict));
    EXPECT_EQ(std::get<FrameError>(conflict).code, FrameErrorCode::INVALID_ARGUMENT);

    const auto frozen = builder.Freeze();
    ASSERT_TRUE(std::holds_alternative<std::shared_ptr<const FrozenFrameGraph>>(frozen));
    const auto &data = std::get<std::shared_ptr<const FrozenFrameGraph>>(frozen)->GetData();
    ASSERT_EQ(data.buffers.size(), 1u);
    EXPECT_TRUE(data.buffers[0].buffer.IsValid());
    EXPECT_FALSE(data.buffers[0].transient);
    (void)backend->DestroyBuffer(persistent);
}

TEST_F(FrameGraphComposition, OutputExportsAreExplicitAndRepeatedPublicationKeepsTheFinalContents)
{
    FrameGraphBuilder builder;
    FrameComposer     composer(*backend, builder, inputs, nullptr, anchor, nullptr, nullptr, frameContext.get());
    Image::Descriptor descriptor;
    descriptor.extent  = {1, 1, 1};
    descriptor.format  = PixelFormat::RGBA8_UNORM;
    descriptor.usage   = ImageUsageFlagBit::RENDER_TARGET | ImageUsageFlagBit::SAMPLED;
    const auto created = composer.CreateImage(descriptor);
    ASSERT_TRUE(std::holds_alternative<GraphImageHandle>(created));
    const auto       image = std::get<GraphImageHandle>(created);
    const ViewportId viewport{1, 1};
    composer.AddOutput({{viewport, 0, {1, 1}, descriptor.format}, image, 7}, true);
    FrameRasterPass first;
    first.color = image;
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(composer.Raster(first)));
    EXPECT_FALSE(composer.GetOutput(viewport)->exportRequested);
    EXPECT_FALSE(composer.ResolveViewOutput({viewport, 7}));
    for (uint32_t i = 0; i < 300; ++i)
        ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(composer.Export(image)));
    EXPECT_TRUE(composer.GetOutput(viewport)->exportRequested);
    EXPECT_EQ(composer.ResolveViewOutput({viewport, 7}), image);
    EXPECT_FALSE(composer.ResolveViewOutput({viewport, 8}));
    EXPECT_FALSE(composer.ResolveViewOutput({{1, 2}, 7}));
    FrameRasterPass second;
    second.color = image;
    second.load  = composer.GetOutput(viewport)->exportRequested ? LoadOp::LOAD : LoadOp::CLEAR;
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(composer.Raster(second)));
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(composer.Export(image)));
    const auto frozen = builder.Freeze();
    ASSERT_TRUE(std::holds_alternative<std::shared_ptr<const FrozenFrameGraph>>(frozen));
    const auto graph = std::get<std::shared_ptr<const FrozenFrameGraph>>(frozen);
    EXPECT_EQ(graph->GetData().imageExports.size(), 1u);
    const auto analyzed = AnalyzeFrameGraph(*graph);
    ASSERT_TRUE(std::holds_alternative<FrameGraphAnalysis>(analyzed));
    EXPECT_EQ(std::get<FrameGraphAnalysis>(analyzed).livePasses, (std::vector<uint32_t>{0, 1}));
    EXPECT_TRUE(std::holds_alternative<FrameError>(composer.Export(image)));
}

TEST_F(FrameGraphComposition, CopyAndMultisampleResolveCanPublishOutputWithoutADirectRasterWrite)
{
    for (const bool resolve : {false, true}) {
        SCOPED_TRACE(resolve);
        FrameGraphBuilder builder;
        FrameComposer     composer(*backend, builder, inputs, nullptr, anchor, nullptr, nullptr, frameContext.get());
        Image::Descriptor descriptor;
        descriptor.extent = {1, 1, 1};
        descriptor.format = PixelFormat::RGBA8_UNORM;
        descriptor.usage  = ImageUsageFlagBit::RENDER_TARGET | ImageUsageFlagBit::TRANSFER_DST;
        const auto target = composer.CreateImage(descriptor);
        ASSERT_TRUE(std::holds_alternative<GraphImageHandle>(target));
        const auto       image = std::get<GraphImageHandle>(target);
        const ViewportId viewport{1, 1};
        composer.AddOutput({{viewport, 0, {1, 1}, descriptor.format}, image}, false);
        if (resolve) {
            descriptor.samples = SampleCount::X4;
            descriptor.usage   = ImageUsageFlagBit::RENDER_TARGET;
            const auto source  = composer.CreateImage(descriptor);
            ASSERT_TRUE(std::holds_alternative<GraphImageHandle>(source));
            FrameRasterPass pass;
            pass.color        = std::get<GraphImageHandle>(source);
            pass.store        = StoreOp::DONT_CARE;
            pass.colorResolve = RasterColorResolve{image};
            ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(composer.Raster(std::move(pass))));
        } else {
            const std::array<std::byte, 4> bytes{};
            const auto                     upload = composer.Upload(bytes, BufferUsageFlagBit::VERTEX | BufferUsageFlagBit::TRANSFER_SRC);
            ASSERT_TRUE(std::holds_alternative<RasterBufferRange>(upload));
            const auto          source = std::get<RasterBufferRange>(upload);
            BufferImageCopyPass copy;
            copy.buffer              = source.buffer;
            copy.image               = image;
            copy.region.bufferOffset = source.offset;
            copy.region.subRange     = {0, 0, 1, AspectFlagBit::COLOR_BIT};
            copy.region.imageExtent  = {1, 1, 1};
            ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(composer.Copy(copy)));
        }
        EXPECT_FALSE(composer.GetOutput(viewport)->exportRequested);
        ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(composer.Export(image)));
        EXPECT_TRUE(composer.GetOutput(viewport)->exportRequested);
        const auto frozen = builder.Freeze();
        ASSERT_TRUE(std::holds_alternative<std::shared_ptr<const FrozenFrameGraph>>(frozen));
        const auto graph    = std::get<std::shared_ptr<const FrozenFrameGraph>>(frozen);
        const auto analyzed = AnalyzeFrameGraph(*graph);
        ASSERT_TRUE(std::holds_alternative<FrameGraphAnalysis>(analyzed));
        EXPECT_EQ(std::get<FrameGraphAnalysis>(analyzed).livePasses.size(), resolve ? 1u : 2u);
        const auto compiled = frameContext->Compile(inputs.slot, graph);
        ASSERT_TRUE(std::holds_alternative<std::unique_ptr<BackendCompiledFrame>>(compiled))
            << (std::holds_alternative<FrameError>(compiled) ? std::get<FrameError>(compiled).message : "No compiled output");
    }
}

TEST_F(FrameGraphComposition, ExportIntentDoesNotValidateUndefinedDiscardedOrPrematurelyReadContents)
{
    for (uint32_t fault = 0; fault < 4; ++fault) {
        SCOPED_TRACE(fault);
        FrameGraphBuilder builder;
        FrameComposer     composer(*backend, builder, inputs, nullptr, anchor, nullptr, nullptr, frameContext.get());
        Image::Descriptor descriptor;
        descriptor.extent  = {2, 2, 1};
        descriptor.format  = PixelFormat::RGBA8_UNORM;
        descriptor.usage   = ImageUsageFlagBit::RENDER_TARGET | ImageUsageFlagBit::TRANSFER_DST;
        const auto created = composer.CreateImage(descriptor);
        ASSERT_TRUE(std::holds_alternative<GraphImageHandle>(created));
        const auto       image = std::get<GraphImageHandle>(created);
        const ViewportId viewport{1, 1};
        composer.AddOutput({{viewport, 0, {2, 2}, descriptor.format}, image}, true);
        ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(composer.Export(image)));
        EXPECT_TRUE(composer.GetOutput(viewport)->exportRequested);
        if (fault == 1 || fault == 2) {
            FrameRasterPass pass;
            pass.color = image;
            if (fault == 1)
                pass.store = StoreOp::DONT_CARE;
            else {
                pass.load       = LoadOp::LOAD;
                pass.sideEffect = true;
            }
            ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(composer.Raster(pass)));
            if (fault == 2) {
                pass.load       = LoadOp::CLEAR;
                pass.sideEffect = false;
                ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(composer.Raster(pass)));
            }
        } else if (fault == 3) {
            const std::array<std::byte, 4> bytes{};
            const auto                     upload = composer.Upload(bytes, BufferUsageFlagBit::VERTEX | BufferUsageFlagBit::TRANSFER_SRC);
            ASSERT_TRUE(std::holds_alternative<RasterBufferRange>(upload));
            const auto          source = std::get<RasterBufferRange>(upload);
            BufferImageCopyPass copy;
            copy.buffer              = source.buffer;
            copy.image               = image;
            copy.region.bufferOffset = source.offset;
            copy.region.subRange     = {0, 0, 1, AspectFlagBit::COLOR_BIT};
            copy.region.imageExtent  = {1, 1, 1};
            ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(composer.Copy(copy)));
        }
        const auto frozen = builder.Freeze();
        ASSERT_TRUE(std::holds_alternative<std::shared_ptr<const FrozenFrameGraph>>(frozen));
        const auto graph = std::get<std::shared_ptr<const FrozenFrameGraph>>(frozen);
        EXPECT_TRUE(std::holds_alternative<FrameError>(AnalyzeFrameGraph(*graph)));
        EXPECT_TRUE(std::holds_alternative<FrameError>(frameContext->Compile(inputs.slot, graph)));
    }
}

TEST_F(FrameGraphComposition, ImportedPreviousContentsDoNotPublishTheCurrentOutput)
{
    FrameGraphBuilder builder;
    FrameComposer     composer(*backend, builder, inputs, nullptr, anchor, nullptr, nullptr, frameContext.get());
    FrameGraphImage   imported;
    imported.descriptor.extent = {1, 1, 1};
    imported.descriptor.format = PixelFormat::RGBA8_UNORM;
    imported.descriptor.usage  = ImageUsageFlagBit::RENDER_TARGET | ImageUsageFlagBit::SAMPLED;
    BackendImageDesc bDesc{};
    bDesc.extent = imported.descriptor.extent;
    bDesc.format = imported.descriptor.format;
    bDesc.usage  = imported.descriptor.usage;
    auto imgRes  = backend->CreateImage(bDesc);
    ASSERT_TRUE(std::holds_alternative<ImageHandle>(imgRes));
    imported.image = std::get<ImageHandle>(imgRes);
    ASSERT_TRUE(imported.image.IsValid());
    imported.initial = imported.final = ImageLayout::GENERAL;
    imported.initialized              = true;
    const auto created                = builder.Import(std::move(imported));
    ASSERT_TRUE(std::holds_alternative<GraphImageHandle>(created));
    const auto       image = std::get<GraphImageHandle>(created);
    const ViewportId viewport{1, 1};
    composer.AddOutput({{viewport, 0, {1, 1}, PixelFormat::RGBA8_UNORM}, image, 1}, true);
    EXPECT_FALSE(composer.GetOutput(viewport)->exportRequested);
    EXPECT_FALSE(composer.ResolveViewOutput({viewport, 1}));
    const auto frozen = builder.Freeze();
    ASSERT_TRUE(std::holds_alternative<std::shared_ptr<const FrozenFrameGraph>>(frozen));
    const auto graph = std::get<std::shared_ptr<const FrozenFrameGraph>>(frozen);
    EXPECT_TRUE(graph->GetData().images.front().initialized);
    EXPECT_TRUE(graph->GetData().imageExports.empty());
    (void)backend->DestroyImage(graph->GetData().images.front().image);
}

namespace {
    class ResourceBackedResolution : public testing::Test {
    protected:
        void SetUp() override
        {
            auto ctxRes = mockBackend.CreateFrameContext();
            ASSERT_TRUE(std::holds_alternative<std::unique_ptr<IFrameContext>>(ctxRes));
            mockContext = std::move(std::get<std::unique_ptr<IFrameContext>>(ctxRes));
            const auto begun = mockContext->BeginSlot();
            ASSERT_TRUE(std::holds_alternative<BackendFrameSlot>(begun));
            slot           = std::get<BackendFrameSlot>(begun);
            auto threadRes = RenderThreadSystem::Create({.frameWorkers = 1});
            ASSERT_TRUE(std::holds_alternative<std::unique_ptr<RenderThreadSystem>>(threadRes));
            threads     = std::move(std::get<std::unique_ptr<RenderThreadSystem>>(threadRes));
            auto mgrRes = RenderResourceManager::Create(mockBackend, *threads);
            ASSERT_TRUE(std::holds_alternative<std::unique_ptr<RenderResourceManager>>(mgrRes));
            resources = std::move(std::get<std::unique_ptr<RenderResourceManager>>(mgrRes));
            host      = RenderResourceHost::Create();
            resources->SetResourceHost(host);

            meshHandle = RegisterTestMesh(Format::F_RGB32, false);
            ASSERT_TRUE(meshHandle.IsValid());
            inputs.slot     = slot;
            inputs.prepared = std::make_shared<PreparedFrame>();
        }

        void TearDown() override
        {
            builder.Reset();
            instanceProxies.clear();
            materialProxies.clear();
            meshProxies.clear();
            if (mockContext) {
                if (slot.IsValid()) {
                    (void)mockContext->Discard(slot);
                }
                mockContext->WaitIdle();
                mockContext.reset();
            }
            if (host) {
                host->Close();
            }
            if (resources) {
                resources->Shutdown();
                resources.reset();
            }
            threads.reset();
        }

        MeshResHandle RegisterTestMesh(Format posFormat, bool duplicatePos)
        {
            MeshGeometryData geom;
            geom.vertexStride = (posFormat == Format::F_RGB32 ? 12u : 8u);
            geom.vertexCount  = 3u;
            geom.vertexBytes.resize(geom.vertexStride * geom.vertexCount, 0u);
            geom.attributes.push_back(RasterVertexAttribute{0u, 0u, 0u, posFormat, "POSITION", 0u});
            if (duplicatePos) {
                geom.attributes.push_back(RasterVertexAttribute{1u, 0u, 0u, posFormat, "POSITION", 0u});
            }
            geom.semanticMask.Set(VertexSemantic::POSITION);
            geom.indexType = IndexType::U16;
            geom.indexBytes.resize(3u * sizeof(uint16_t), 0u);
            MeshLodDesc lod;
            lod.indexType  = IndexType::U16;
            lod.indexCount = 3u;
            lod.subMeshes.push_back(MeshSubMeshRange{.firstIndex = 0u, .indexCount = 3u, .vertexOffset = 0, .materialSlot = 0u});
            geom.lods.push_back(std::move(lod));
            geom.bounds = {{-1.f, -1.f, -1.f}, {1.f, 1.f, 1.f}};

            auto proxy = host->CreateMesh(std::move(geom), Uuid::CreateWithSeed(nextSeed++), 1u);
            if (!proxy.IsValid()) {
                return {};
            }
            meshProxies.push_back(proxy);
            auto ops = host->DrainPendingOps();
            EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(resources->ApplyResourceOps(ops)));
            return proxy.GetHandle();
        }

        ShaderStageArtifactPtr MakeSealedArtifact(ShaderStageFlagBit stage, const std::string &entry, ShaderReflection reflection) const
        {
            static constexpr std::array<uint8_t, 20> kDummySpirv = {
                0x03u, 0x02u, 0x23u, 0x07u, 0x00u, 0x00u, 0x01u, 0x00u, 0x00u, 0x00u,
                0x00u, 0x00u, 0x01u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u,
            };
            ShaderStageArtifact artifact;
            artifact.data.assign(kDummySpirv.begin(), kDummySpirv.end());
            artifact.identity.sourcePath  = "test/resource-resolution.slang";
            artifact.identity.sourceEntry = entry;
            artifact.identity.nativeEntry = entry;
            artifact.identity.stage       = stage;
            artifact.identity.sourceHash  = Fnv1a64("test/resource-resolution.slang");
            artifact.identity.variantHash = Fnv1a64(entry.c_str());
            artifact.identity.environment = DefaultShaderEnvironment(ShaderTarget::SPIRV, CurrentShaderPlatform());
            artifact.identity.producer    = {"composition-test", "1", 1u, ShaderReflection::kProtocolVersion, 0u};

            reflection.kind         = ShaderReflectionKind::STAGE;
            reflection.stages       = stage;
            reflection.complete     = true;
            reflection.bindingModel = ShaderBindingModel::VULKAN_DESCRIPTORS;
            reflection.nativeBindings.clear();
            for (const auto &res : reflection.resources) {
                reflection.nativeBindings.push_back({res.set, res.binding, stage, res.binding, ShaderNativeCategory::DESCRIPTOR, res.set, res.count});
            }
            artifact.reflection = std::move(reflection);

            std::string error;
            EXPECT_TRUE(SealShaderArtifact(artifact, error)) << error;
            return std::make_shared<const ShaderStageArtifact>(std::move(artifact));
        }

        RenderTechniqueData MakeTechniqueProgram(bool declaresImage, bool activeImage, bool requiresPosition = false) const
        {
            ShaderReflection vsRefl;
            if (requiresPosition) {
                vsRefl.vertexInputs = {{"POSITION", 0, 0, ShaderScalarType::FLOAT, 3}};
            }
            ShaderReflection fsRefl;
            if (declaresImage) {
                ShaderResource image{"opacity", ShaderResourceType::SAMPLED_IMAGE, 2, 1, 1};
                image.texture           = {ShaderTextureDimension::D2, ShaderScalarType::FLOAT, 4, false, false};
                image.stages            = ShaderStageFlagBit::FS;
                image.declarationOwner  = "test/resource-resolution";
                fsRefl.declarations     = {image};
                if (activeImage) {
                    fsRefl.resources = {image};
                }
            }
            RenderTechniqueData program;
            program.backend  = mockBackend.GetAPI();
            program.vertex   = MakeSealedArtifact(ShaderStageFlagBit::VS, "VSMain", std::move(vsRefl));
            program.fragment = MakeSealedArtifact(ShaderStageFlagBit::FS, "FSMain", std::move(fsRefl));
            std::string err;
            EXPECT_TRUE(MergeShaderReflections(program.vertex->reflection, program.reflection, err)) << err;
            EXPECT_TRUE(MergeShaderReflections(program.fragment->reflection, program.reflection, err)) << err;
            return program;
        }

        std::pair<MaterialTemplateResHandle, MaterialInstanceResHandle> RegisterMaterialViaHost(std::shared_ptr<const RenderMaterialData> data,
                                                                                                uint32_t                                  tplSeed,
                                                                                                uint32_t                                  instSeed)
        {
            RenderMaterial mat = host->CreateMaterialWithData(std::move(data), Uuid::CreateWithSeed(tplSeed), 1u, 1u);
            EXPECT_TRUE(mat.IsValid());
            RenderMaterialInstance inst = mat.CreateInstance(Uuid::CreateWithSeed(instSeed), 1u);
            EXPECT_TRUE(inst.IsValid());
            materialProxies.push_back(mat);
            instanceProxies.push_back(inst);
            const auto ops = host->DrainPendingOps();
            EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(resources->ApplyResourceOps(ops)));
            return {mat.GetHandle(), inst.GetHandle()};
        }

        ShaderHandle MakeReflectionShader(bool declaresImage, bool activeImage, bool requiresPosition = false)
        {
            ShaderReflection reflection;
            reflection.kind         = ShaderReflectionKind::PROGRAM;
            reflection.complete     = true;
            reflection.stages       = ShaderStageFlagBit::FS;
            reflection.bindingModel = ShaderBindingModel::VULKAN_DESCRIPTORS;
            if (requiresPosition) {
                reflection.stages |= ShaderStageFlagBit::VS;
                reflection.vertexInputs = {{"POSITION", 0, 0, ShaderScalarType::FLOAT, 3}};
            }
            if (declaresImage) {
                ShaderResource image{"opacity", ShaderResourceType::SAMPLED_IMAGE, 2, 1, 1};
                image.texture           = {ShaderTextureDimension::D2, ShaderScalarType::FLOAT, 4, false, false};
                image.stages            = ShaderStageFlagBit::FS;
                image.declarationOwner  = "test/resource-resolution";
                reflection.declarations = {image};
                if (activeImage) {
                    reflection.resources      = {image};
                    reflection.nativeBindings = {{2, 1, ShaderStageFlagBit::FS, 1, ShaderNativeCategory::DESCRIPTOR, 2, 1}};
                }
            }
            return CreateMockReflectionShader(mockBackend, std::move(reflection));
        }

        MockRenderBackend                      mockBackend;
        std::unique_ptr<IFrameContext>         mockContext;
        BackendFrameSlot                       slot;
        std::unique_ptr<RenderThreadSystem>    threads;
        std::unique_ptr<RenderResourceManager> resources;
        std::shared_ptr<RenderResourceHost>    host;
        std::vector<RenderMesh>                meshProxies;
        std::vector<RenderMaterial>            materialProxies;
        std::vector<RenderMaterialInstance>    instanceProxies;
        MeshResHandle                          meshHandle;
        FrameBuildInputs                       inputs;
        FrameGraphBuilder                      builder;
        uint32_t                               nextSeed = 4201u;
    };
} // namespace

TEST_F(ResourceBackedResolution, UnselectedTechniqueResourcesDoNotSuppressTheSelectedQueue)
{
    const auto opaqueProgram = MakeTechniqueProgram(false, false);
    const auto shadowProgram = MakeTechniqueProgram(true, true);

    FrameComposer composer(mockBackend, builder, inputs, nullptr, nullptr, resources.get(), nullptr, mockContext.get());
    const auto    vmask = composer.ResolveMeshVertexMask(meshHandle, false);
    ASSERT_TRUE(vmask.has_value());

    auto        matData = std::make_shared<RenderMaterialData>();
    std::string err;
    ASSERT_TRUE(BuildMaterialSchema(shadowProgram.reflection, {}, matData->schema, err)) << err;
    RenderMaterialTechnique opaqueTech;
    opaqueTech.tag = Name("opaque");
    opaqueTech.variants.push_back(RenderTechniqueVariantData{.program = opaqueProgram, .pipeline = {}, .skinned = false, .vertexMask = *vmask});
    matData->techniques.push_back(std::move(opaqueTech));

    const auto [tpl, inst] = RegisterMaterialViaHost(matData, 4301u, 4302u);
    const auto *tplSlot    = resources->FindMaterialTemplateReadOnly(tpl);
    ASSERT_NE(tplSlot, nullptr);
    ASSERT_EQ(tplSlot->variants.size(), 1u);
    const ShaderHandle opaqueShader = tplSlot->variants.front().shader;
    ASSERT_TRUE(opaqueShader.IsValid());

    auto opaque = composer.ResolveMaterialBinding(inst, Name("opaque"), *vmask, false);
    ASSERT_TRUE(std::holds_alternative<ResolvedMaterialBinding>(opaque));
    EXPECT_EQ(std::get<ResolvedMaterialBinding>(opaque).shader, opaqueShader);

    for (const auto tag : {Name("shadow"), Name("other")}) {
        const auto omitted = composer.ResolveMaterialBinding(inst, tag, *vmask, false);
        ASSERT_TRUE(std::holds_alternative<ResolvedMaterialBinding>(omitted));
        EXPECT_FALSE(std::get<ResolvedMaterialBinding>(omitted).shader.IsValid());
    }
}

TEST_F(ResourceBackedResolution, InactiveImageParametersResolveToFallbackAndPassMeshDraw)
{
    const auto    opaqueProgram = MakeTechniqueProgram(true, false);
    FrameComposer composer(mockBackend, builder, inputs, nullptr, nullptr, resources.get(), nullptr, mockContext.get());
    const auto    vmask = composer.ResolveMeshVertexMask(meshHandle, false);
    ASSERT_TRUE(vmask.has_value());

    auto matData = std::make_shared<RenderMaterialData>();
    RenderMaterialTechnique opaqueTech;
    opaqueTech.tag = Name("opaque");
    opaqueTech.variants.push_back(RenderTechniqueVariantData{.program = opaqueProgram, .pipeline = {}, .skinned = false, .vertexMask = *vmask});
    matData->techniques.push_back(std::move(opaqueTech));

    const auto [tpl, inst] = RegisterMaterialViaHost(matData, 4310u, 4311u);
    const auto *tplSlot    = resources->FindMaterialTemplateReadOnly(tpl);
    ASSERT_NE(tplSlot, nullptr);
    ASSERT_EQ(tplSlot->variants.size(), 1u);
    const ShaderHandle opaqueShader = tplSlot->variants.front().shader;
    ASSERT_TRUE(opaqueShader.IsValid());

    auto mat = composer.ResolveMaterialBinding(inst, Name("opaque"), *vmask, false);
    ASSERT_TRUE(std::holds_alternative<ResolvedMaterialBinding>(mat));
    EXPECT_EQ(std::get<ResolvedMaterialBinding>(mat).shader, opaqueShader);
    auto meshDraw = composer.ResolveMeshDraw(meshHandle, 0u, 0u, opaqueShader);
    ASSERT_TRUE(std::holds_alternative<ResolvedMeshDraw>(meshDraw));
    EXPECT_EQ(std::get<ResolvedMeshDraw>(meshDraw).vertices.size(), 1u);
}

TEST_F(ResourceBackedResolution, InvalidVertexInputsAndMismatchedPipelineVariantsFailExplicitly)
{
    const auto shader = MakeReflectionShader(true, true, true);
    ASSERT_TRUE(shader.IsValid());
    const auto badFormatMesh = RegisterTestMesh(Format::F_RG32, false);
    const auto dupSemMesh    = RegisterTestMesh(Format::F_RGB32, true);
    ASSERT_TRUE(badFormatMesh.IsValid() && dupSemMesh.IsValid());

    FrameComposer composer(mockBackend, builder, inputs, nullptr, nullptr, resources.get(), nullptr, mockContext.get());
    {
        const auto badFmt = composer.ResolveMeshDraw(badFormatMesh, 0u, 0u, shader);
        ASSERT_TRUE(std::holds_alternative<FrameError>(badFmt));
        EXPECT_EQ(std::get<FrameError>(badFmt).code, FrameErrorCode::INVALID_ARGUMENT);
        EXPECT_EQ(std::get<FrameError>(badFmt).message, "Mesh vertex format does not match the shader input type");
    }
    {
        const auto dupSem = composer.ResolveMeshDraw(dupSemMesh, 0u, 0u, shader);
        ASSERT_TRUE(std::holds_alternative<FrameError>(dupSem));
        EXPECT_EQ(std::get<FrameError>(dupSem).code, FrameErrorCode::INVALID_ARGUMENT);
        EXPECT_EQ(std::get<FrameError>(dupSem).message, "Mesh has duplicate shader input semantics");
    }

    const auto vmask = composer.ResolveMeshVertexMask(meshHandle, false);
    ASSERT_TRUE(vmask.has_value());

    auto matData = std::make_shared<RenderMaterialData>();
    RenderMaterialTechnique opaqueTech;
    opaqueTech.tag = Name("opaque");
    RenderTechniqueVariantData variant;
    variant.program    = MakeTechniqueProgram(true, true, true);
    variant.vertexMask = *vmask;
    variant.pipeline.entries.push_back({Name("SHADOWS"), 1u});
    opaqueTech.variants.push_back(std::move(variant));
    matData->techniques.push_back(std::move(opaqueTech));

    const auto [tpl, inst] = RegisterMaterialViaHost(matData, 4320u, 4321u);
    ASSERT_TRUE(tpl.IsValid() && inst.IsValid());

    const ShaderVariant emptyPipeline;
    const auto          mismatch = composer.ResolveMaterialBinding(inst, Name("opaque"), *vmask, false, &emptyPipeline);
    EXPECT_TRUE(std::holds_alternative<FrameError>(mismatch));

    ShaderVariant matchedPipeline;
    matchedPipeline.entries.push_back({Name("SHADOWS"), 1u});
    const auto matched = composer.ResolveMaterialBinding(inst, Name("opaque"), *vmask, false, &matchedPipeline);
    ASSERT_TRUE(std::holds_alternative<ResolvedMaterialBinding>(matched));
    EXPECT_TRUE(std::get<ResolvedMaterialBinding>(matched).shader.IsValid());
}

TEST_F(ResourceBackedResolution, RepeatedMeshResolutionCachesImportsAndVertexInputs)
{
    const auto shader = MakeReflectionShader(false, false, true);
    ASSERT_TRUE(shader.IsValid());
    FrameComposer composer(mockBackend, builder, inputs, nullptr, nullptr, resources.get(), nullptr, mockContext.get());
    auto          first  = composer.ResolveMeshDraw(meshHandle, 0u, 0u, shader);
    auto          second = composer.ResolveMeshDraw(meshHandle, 0u, 0u, shader);
    ASSERT_TRUE(std::holds_alternative<ResolvedMeshDraw>(first));
    ASSERT_TRUE(std::holds_alternative<ResolvedMeshDraw>(second));
    EXPECT_EQ(std::get<ResolvedMeshDraw>(first).vertices.front().range.buffer, std::get<ResolvedMeshDraw>(second).vertices.front().range.buffer);
    EXPECT_EQ(std::get<ResolvedMeshDraw>(first).attributes, std::get<ResolvedMeshDraw>(second).attributes);
}

TEST_F(FrameGraphComposition, PersistentImageImportRetainsTrackingAlongsideOtherGraphOwners)
{
    FrameGraphBuilder builder;
    FrameComposer     composer(*backend, builder, inputs, nullptr, anchor, nullptr, nullptr, frameContext.get());
    Image::Descriptor descriptor;
    descriptor.format = PixelFormat::RGBA8_UNORM;
    descriptor.extent = {4, 4, 1};
    descriptor.usage  = ImageUsageFlagBit::RENDER_TARGET | ImageUsageFlagBit::SAMPLED;
    auto created      = composer.CreatePersistentImage(descriptor);
    ASSERT_TRUE(std::holds_alternative<FramePersistentImage>(created));
    auto       persistent = std::move(std::get<FramePersistentImage>(created));
    const auto imported   = composer.ImportPersistentImage(persistent);
    ASSERT_TRUE(std::holds_alternative<FrameImportedImage>(imported));
    EXPECT_FALSE(std::get<FrameImportedImage>(imported).initialized);
    const auto duplicate = composer.ImportPersistentImage(persistent);
    ASSERT_TRUE(std::holds_alternative<FrameImportedImage>(duplicate));
    EXPECT_EQ(std::get<FrameImportedImage>(duplicate).image, std::get<FrameImportedImage>(imported).image);

    auto                                owner         = std::make_shared<const uint32_t>(42u);
    const std::weak_ptr<const uint32_t> retainedOwner = owner;
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(builder.KeepAlive(owner)));
    auto frozen = builder.Freeze();
    ASSERT_TRUE(std::holds_alternative<std::shared_ptr<const FrozenFrameGraph>>(frozen));
    auto       graph       = std::move(std::get<std::shared_ptr<const FrozenFrameGraph>>(frozen));
    const auto imageHandle = graph->GetData().images.front().image;
    persistent             = {};
    owner.reset();
    EXPECT_FALSE(retainedOwner.expired());
    EXPECT_EQ(frameContext->PollCompleted({}), 0u);
    EXPECT_TRUE(std::holds_alternative<TrackedImageStateSnapshot>(frameContext->GetImageState(imageHandle)));
    EXPECT_FALSE(graph->GetData().images.front().initialized);
    EXPECT_EQ(graph->GetData().images.front().initial, ImageBoundaryState{ImageLayout::UNDEFINED});
    EXPECT_EQ(graph->GetData().images.front().final, ImageBoundaryState{ImageLayout::SHADER_READ_ONLY});
    graph.reset();
    EXPECT_TRUE(retainedOwner.expired());
    EXPECT_EQ(frameContext->PollCompleted({}), 0u);
    EXPECT_TRUE(std::holds_alternative<FrameError>(frameContext->GetImageState(imageHandle)));
}

TEST_F(FrameGraphComposition, PersistentImageCreationAndImportRejectInvalidStorageAndOwners)
{
    FrameGraphBuilder builder;
    FrameComposer     composer(*backend, builder, inputs, nullptr, anchor, nullptr, nullptr, frameContext.get());
    Image::Descriptor descriptor;
    descriptor.format = PixelFormat::RGBA8_UNORM;
    descriptor.extent = {4, 4, 1};
    descriptor.usage  = ImageUsageFlagBit::RENDER_TARGET;
    EXPECT_TRUE(std::holds_alternative<FrameError>(composer.CreatePersistentImage(descriptor)));
    descriptor.usage |= ImageUsageFlagBit::SAMPLED;
    descriptor.extent.depth = 0;
    EXPECT_TRUE(std::holds_alternative<FrameError>(composer.CreatePersistentImage(descriptor)));
    descriptor.extent.depth = 1;
    auto created            = composer.CreatePersistentImage(descriptor);
    ASSERT_TRUE(std::holds_alternative<FramePersistentImage>(created));
    auto persistent   = std::move(std::get<FramePersistentImage>(created));
    auto otherCreated = device->CreateRenderBackend({});
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<IRenderBackend>>(otherCreated));
    auto otherBackend    = std::move(std::get<std::unique_ptr<IRenderBackend>>(otherCreated));
    auto otherCtxCreated = otherBackend->CreateFrameContext();
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<IFrameContext>>(otherCtxCreated));
    auto otherCtx = std::move(std::get<std::unique_ptr<IFrameContext>>(otherCtxCreated));
    const auto begun = otherCtx->BeginSlot();
    ASSERT_TRUE(std::holds_alternative<BackendFrameSlot>(begun));
    FrameBuildInputs otherInputs;
    otherInputs.slot = std::get<BackendFrameSlot>(begun);
    FrameGraphBuilder otherBuilder;
    FrameComposer     other(*otherBackend, otherBuilder, otherInputs, nullptr, nullptr, nullptr, nullptr, otherCtx.get());
    const auto        wrongContext = other.ImportPersistentImage(persistent);
    ASSERT_TRUE(std::holds_alternative<FrameError>(wrongContext));
    EXPECT_EQ(std::get<FrameError>(wrongContext).code, FrameErrorCode::WRONG_CONTEXT);
    const auto moved = std::move(persistent);
    EXPECT_TRUE(std::holds_alternative<FrameError>(composer.ImportPersistentImage(persistent)));
    EXPECT_TRUE(std::holds_alternative<FrameImportedImage>(composer.ImportPersistentImage(moved)));
    EXPECT_TRUE(std::holds_alternative<FrameError>(composer.ImportPersistentImage({})));
    (void)otherCtx->Discard(otherInputs.slot);
    otherCtx->WaitIdle();
}

TEST_F(FrameGraphComposition, ImageStatisticsValidateIdentityFormatExtentAndFreezeMetadata)
{
    FrameGraphBuilder builder;
    FrameComposer     composer(*backend, builder, inputs, nullptr, anchor, nullptr, nullptr, frameContext.get());
    Image::Descriptor descriptor;
    descriptor.extent  = {8, 4, 1};
    descriptor.format  = PixelFormat::RGBA8_UNORM;
    descriptor.usage   = ImageUsageFlagBit::RENDER_TARGET | ImageUsageFlagBit::TRANSFER_SRC;
    const auto created = composer.CreateImage(descriptor);
    ASSERT_TRUE(std::holds_alternative<GraphImageHandle>(created));
    FrameImageStatisticsRequest request{std::get<GraphImageHandle>(created), Name("test.statistics"), {0, 1}, {8, 4}, {{Name("phase"), 2}}};
    auto                        wrong = request;
    ++wrong.image.graph;
    EXPECT_TRUE(std::holds_alternative<FrameError>(composer.CollectImageStatistics(wrong)));
    wrong = request;
    ++wrong.extent.width;
    EXPECT_TRUE(std::holds_alternative<FrameError>(composer.CollectImageStatistics(wrong)));
    wrong = request;
    wrong.values.resize(17);
    EXPECT_TRUE(std::holds_alternative<FrameError>(composer.CollectImageStatistics(wrong)));
    descriptor.format = PixelFormat::RGBA8_SRGB;
    const auto srgb   = composer.CreateImage(descriptor);
    ASSERT_TRUE(std::holds_alternative<GraphImageHandle>(srgb));
    wrong       = request;
    wrong.image = std::get<GraphImageHandle>(srgb);
    EXPECT_TRUE(std::holds_alternative<FrameError>(composer.CollectImageStatistics(wrong)));
    FrameRasterPass clear;
    clear.color = request.image;
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(composer.Raster(std::move(clear))));
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(composer.CollectImageStatistics(request)));
    EXPECT_TRUE(std::holds_alternative<FrameError>(composer.CollectImageStatistics(request)));
    request.values.front().value = 7;
    auto pending                 = composer.TakeImageStatistics();
    ASSERT_EQ(pending.size(), 1u);
    EXPECT_EQ(pending[0].statistics.values.front().value, 2u);
    EXPECT_EQ(pending[0].bytes, 8u * 4u * 4u);
    EXPECT_TRUE(pending[0].buffer.IsValid());
    EXPECT_TRUE(composer.TakeImageStatistics().empty());
    const auto frozen = builder.Freeze();
    ASSERT_TRUE(std::holds_alternative<std::shared_ptr<const FrozenFrameGraph>>(frozen));
    const auto &graph = std::get<std::shared_ptr<const FrozenFrameGraph>>(frozen);
    ASSERT_EQ(graph->GetData().passes.size(), 2u);
    EXPECT_TRUE(std::get<BufferImageCopyPass>(graph->GetData().passes.back()).sideEffect);
    EXPECT_TRUE(std::holds_alternative<FrameGraphAnalysis>(AnalyzeFrameGraph(*graph)));
}

TEST_F(FrameGraphComposition, ImageStatisticsBudgetRejectsOverflowBeforeAllocation)
{
    FrameGraphBuilder           builder;
    FrameComposer               composer(*backend, builder, inputs, nullptr, anchor, nullptr, nullptr, frameContext.get());
    FrameImageStatisticsRequest request{{}, Name("test.statistics"), {0, 1}, {UINT32_MAX, UINT32_MAX}};
    const auto                  result = composer.CollectImageStatistics(request);
    ASSERT_TRUE(std::holds_alternative<FrameError>(result));
    EXPECT_EQ(std::get<FrameError>(result).code, FrameErrorCode::OUT_OF_MEMORY);
    EXPECT_EQ(builder.GetPassCount(), 0u);
    EXPECT_TRUE(composer.TakeImageStatistics().empty());
}

TEST_F(FrameGraphComposition, ImageStatisticsPassCapacityFailureLeavesNoImportedReadback)
{
    FrameGraphBuilder builder;
    FrameComposer     composer(*backend, builder, inputs, nullptr, anchor, nullptr, nullptr, frameContext.get());
    Image::Descriptor descriptor;
    descriptor.extent = {8, 4, 1};
    descriptor.format = PixelFormat::RGBA8_UNORM;
    descriptor.usage  = ImageUsageFlagBit::RENDER_TARGET | ImageUsageFlagBit::TRANSFER_SRC;
    auto created      = composer.CreateImage(descriptor);
    ASSERT_TRUE(std::holds_alternative<GraphImageHandle>(created));
    FrameImageStatisticsRequest request{std::get<GraphImageHandle>(created), Name("test.statistics"), {0, 1}, {8, 4}, {{Name("phase"), 3}}};
    FrameRasterPass             clear;
    clear.color = request.image;
    while (!builder.CheckPassCapacity())
        ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(composer.Raster(clear)));
    const auto passCount = builder.GetPassCount();
    ASSERT_GT(passCount, 0u);
    for (uint32_t retry = 0; retry < 4; ++retry) {
        const auto result = composer.CollectImageStatistics(request);
        ASSERT_TRUE(std::holds_alternative<FrameError>(result));
        EXPECT_EQ(std::get<FrameError>(result).code, FrameErrorCode::OUT_OF_MEMORY);
    }
    EXPECT_EQ(builder.GetPassCount(), passCount);
    EXPECT_TRUE(composer.TakeImageStatistics().empty());
    {
        const auto frozen = builder.Freeze();
        ASSERT_TRUE(std::holds_alternative<std::shared_ptr<const FrozenFrameGraph>>(frozen));
        const auto &graph = std::get<std::shared_ptr<const FrozenFrameGraph>>(frozen);
        EXPECT_TRUE(graph->GetData().buffers.empty());
        EXPECT_EQ(graph->GetData().passes.size(), passCount);
        const auto sealed = composer.CollectImageStatistics(request);
        ASSERT_TRUE(std::holds_alternative<FrameError>(sealed));
        EXPECT_EQ(std::get<FrameError>(sealed).code, FrameErrorCode::INVALID_STATE);
        EXPECT_TRUE(graph->GetData().buffers.empty());
    }
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(builder.Reset()));
    created = composer.CreateImage(descriptor);
    ASSERT_TRUE(std::holds_alternative<GraphImageHandle>(created));
    request.image = std::get<GraphImageHandle>(created);
    clear.color   = request.image;
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(composer.Raster(clear)));
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(composer.CollectImageStatistics(request)));
    const auto pending = composer.TakeImageStatistics();
    ASSERT_EQ(pending.size(), 1u);
    EXPECT_EQ(pending.front().statistics.values.front().value, 3u);
    const auto frozen = builder.Freeze();
    ASSERT_TRUE(std::holds_alternative<std::shared_ptr<const FrozenFrameGraph>>(frozen));
    const auto &graph = std::get<std::shared_ptr<const FrozenFrameGraph>>(frozen);
    EXPECT_EQ(graph->GetData().buffers.size(), 1u);
    EXPECT_EQ(graph->GetData().passes.size(), 2u);
    EXPECT_TRUE(std::holds_alternative<FrameGraphAnalysis>(AnalyzeFrameGraph(*graph)));
}

TEST_F(FrameGraphComposition, SamplerCacheDeduplicatesAndInvalidatesAcrossBackends)
{
    auto nextCreated = device->CreateRenderBackend({});
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<IRenderBackend>>(nextCreated));
    auto              nextBackend = std::move(std::get<std::unique_ptr<IRenderBackend>>(nextCreated));
    FrameSamplerCache cache;
    FrameGraphBuilder builder;
    FrameComposer     composer(*backend, builder, inputs, &cache, anchor, nullptr, nullptr, frameContext.get());
    Sampler::Descriptor linear;
    linear.minFilter = Filter::LINEAR;
    linear.magFilter = Filter::LINEAR;
    Sampler::Descriptor nearest;
    nearest.minFilter = Filter::NEAREST;
    nearest.magFilter = Filter::NEAREST;

    auto s1 = composer.CreateSampler(linear);
    auto s2 = composer.CreateSampler(linear);
    auto s3 = composer.CreateSampler(nearest);
    ASSERT_TRUE(std::holds_alternative<SamplerHandle>(s1));
    ASSERT_TRUE(std::holds_alternative<SamplerHandle>(s2));
    ASSERT_TRUE(std::holds_alternative<SamplerHandle>(s3));
    EXPECT_EQ(std::get<SamplerHandle>(s1), std::get<SamplerHandle>(s2));
    EXPECT_NE(std::get<SamplerHandle>(s1), std::get<SamplerHandle>(s3));

    auto nextCtxCreated = nextBackend->CreateFrameContext();
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<IFrameContext>>(nextCtxCreated));
    auto nextCtx = std::move(std::get<std::unique_ptr<IFrameContext>>(nextCtxCreated));
    const auto nextBegun = nextCtx->BeginSlot();
    ASSERT_TRUE(std::holds_alternative<BackendFrameSlot>(nextBegun));
    FrameBuildInputs nextInputs;
    nextInputs.slot = std::get<BackendFrameSlot>(nextBegun);
    FrameComposer nextComposer(*nextBackend, builder, nextInputs, &cache, nullptr, nullptr, nullptr, nextCtx.get());
    // Request nearest first on nextBackend so linear gets a distinct handle index proving invalidation.
    auto          sNextNearest = nextComposer.CreateSampler(nearest);
    auto          s4           = nextComposer.CreateSampler(linear);
    auto          s4Repeat     = nextComposer.CreateSampler(linear);
    ASSERT_TRUE(std::holds_alternative<SamplerHandle>(sNextNearest));
    ASSERT_TRUE(std::holds_alternative<SamplerHandle>(s4));
    ASSERT_TRUE(std::holds_alternative<SamplerHandle>(s4Repeat));
    EXPECT_EQ(std::get<SamplerHandle>(s4), std::get<SamplerHandle>(s4Repeat));
    EXPECT_NE(std::get<SamplerHandle>(s4), std::get<SamplerHandle>(s1));

    // Fill past the 1024-entry LRU cap and verify newly inserted descriptors still cache instead of freezing.
    for (uint32_t i = 0; i < 1030; ++i) {
        Sampler::Descriptor varied = linear;
        varied.minLod              = static_cast<float>(i);
        varied.maxLod              = varied.minLod + 10.f;
        ASSERT_TRUE(std::holds_alternative<SamplerHandle>(nextComposer.CreateSampler(varied)));
    }
    Sampler::Descriptor fresh = linear;
    fresh.minLod              = 5000.f;
    fresh.maxLod              = 5010.f;
    auto fresh1               = nextComposer.CreateSampler(fresh);
    auto fresh2               = nextComposer.CreateSampler(fresh);
    ASSERT_TRUE(std::holds_alternative<SamplerHandle>(fresh1));
    ASSERT_TRUE(std::holds_alternative<SamplerHandle>(fresh2));
    EXPECT_EQ(std::get<SamplerHandle>(fresh1), std::get<SamplerHandle>(fresh2));
    cache.Clear();
    (void)nextCtx->Discard(nextInputs.slot);
    nextCtx->WaitIdle();
}

TEST_F(FrameGraphComposition, SharedLinearUploadCoalescesOver300UploadsAndPreservesStorageAlignment)
{
    FrameGraphBuilder builder;
    FrameComposer     composer(*backend, builder, inputs, nullptr, anchor, nullptr, nullptr, frameContext.get());
    const uint64_t    storageAlign = std::max<uint64_t>(64u, backend->GetCapabilities().minStorageBufferOffsetAlignment);
    std::array<std::byte, 48> smallPayload{};
    std::vector<RasterBufferRange> ranges;
    ranges.reserve(320);
    for (uint32_t i = 0; i < 320; ++i) {
        const BufferUsageFlags usage = (i % 4 == 0)   ? BufferUsageFlagBit::STORAGE
                                       : (i % 4 == 1) ? BufferUsageFlagBit::VERTEX
                                       : (i % 4 == 2) ? BufferUsageFlagBit::INDEX
                                                      : (BufferUsageFlagBit::STORAGE | BufferUsageFlagBit::TRANSFER_SRC);
        const uint64_t         reqAlign = (i % 8 == 0) ? 128u : 0u;
        auto                   uploaded = composer.Upload(smallPayload, usage, reqAlign);
        ASSERT_TRUE(std::holds_alternative<RasterBufferRange>(uploaded)) << i;
        const auto range = std::get<RasterBufferRange>(uploaded);
        EXPECT_EQ(range.size, smallPayload.size());
        if (usage.TestBit(BufferUsageFlagBit::STORAGE))
            EXPECT_EQ(range.offset % storageAlign, 0u) << i;
        else
            EXPECT_EQ(range.offset % 16u, 0u) << i;
        if (reqAlign)
            EXPECT_EQ(range.offset % reqAlign, 0u) << i;
        ranges.push_back(range);
        if (i == 160) {
            // Interleaved non-copy pass breaks tail copy coalescing cleanly without corrupting subsequent slices.
            Image::Descriptor desc;
            desc.format = PixelFormat::RGBA8_UNORM;
            desc.extent = {4, 4, 1};
            desc.usage  = ImageUsageFlagBit::RENDER_TARGET;
            auto img    = composer.CreateImage(desc);
            ASSERT_TRUE(std::holds_alternative<GraphImageHandle>(img));
            ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(
                composer.ClearImage(ClearImagePass{.image = std::get<GraphImageHandle>(img), .sideEffect = true})));
        }
    }
    // Verify copy-from-upload (TRANSFER_SRC) works and exports cleanly.
    Buffer::Descriptor dstDesc{smallPayload.size(), BufferUsageFlagBit::TRANSFER_DST | BufferUsageFlagBit::TRANSFER_SRC, MemoryType::GPU_ONLY};
    auto               dst = composer.CreateBuffer(dstDesc);
    ASSERT_TRUE(std::holds_alternative<GraphBufferHandle>(dst));
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(
        composer.Copy(BufferCopyPass{ranges.back().buffer, std::get<GraphBufferHandle>(dst), ranges.back().offset, 0, smallPayload.size()})));
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(composer.Export(GraphBufferExport{std::get<GraphBufferHandle>(dst), 0, smallPayload.size()})));

    const auto frozen = builder.Freeze();
    ASSERT_TRUE(std::holds_alternative<std::shared_ptr<const FrozenFrameGraph>>(frozen));
    const auto &graph = *std::get<std::shared_ptr<const FrozenFrameGraph>>(frozen);
    // 320 uploads must share very few transient buffers and coalesced copies instead of 320 buffers / 320 copies.
    EXPECT_LE(graph.GetData().buffers.size(), 8u);
    EXPECT_LE(graph.GetData().passes.size(), 16u);
    EXPECT_TRUE(std::holds_alternative<FrameGraphAnalysis>(AnalyzeFrameGraph(graph)));
}

TEST_F(FrameGraphComposition, ImportPersistentImageHonorsCustomFinalLayoutAndRejectsInvalid)
{
    FrameGraphBuilder builder;
    FrameComposer     composer(*backend, builder, inputs, nullptr, anchor, nullptr, nullptr, frameContext.get());
    Image::Descriptor desc;
    desc.format = PixelFormat::RGBA8_UNORM;
    desc.extent = {4, 4, 1};
    desc.usage  = ImageUsageFlagBit::RENDER_TARGET | ImageUsageFlagBit::SAMPLED | ImageUsageFlagBit::TRANSFER_SRC;
    auto created = composer.CreatePersistentImage(desc);
    ASSERT_TRUE(std::holds_alternative<FramePersistentImage>(created));
    const auto &persistent = std::get<FramePersistentImage>(created);
    auto        rejected   = composer.ImportPersistentImage(persistent, ImageLayout::END);
    ASSERT_TRUE(std::holds_alternative<FrameError>(rejected));
    EXPECT_EQ(std::get<FrameError>(rejected).code, FrameErrorCode::INVALID_ARGUMENT);
    auto imported = composer.ImportPersistentImage(persistent, ImageLayout::TRANSFER_SRC);
    ASSERT_TRUE(std::holds_alternative<FrameImportedImage>(imported));
    const auto handle = std::get<FrameImportedImage>(imported).image;
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(composer.ClearImage(ClearImagePass{.image = handle})));
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(composer.Export(handle)));
    const auto frozen = builder.Freeze();
    ASSERT_TRUE(std::holds_alternative<std::shared_ptr<const FrozenFrameGraph>>(frozen));
    const auto &graph = *std::get<std::shared_ptr<const FrozenFrameGraph>>(frozen);
    ASSERT_EQ(graph.GetData().images.size(), 1u);
    EXPECT_EQ(graph.GetData().images[0].final.At(0), ImageLayout::TRANSFER_SRC);
    EXPECT_TRUE(std::holds_alternative<FrameGraphAnalysis>(AnalyzeFrameGraph(graph)));
}

