// Blind CPU tests for Stage 3 MaterialParamBuffer pool, Bindless patching, vertex cache, and PreparedDrawItem prepare.

#include "RenderThreadSystem.h"
#include "graph/FrameGraphBuilder.h"
#include "prepare/PreparedScene.h"
#include "prepare/ScenePrepareScheduler.h"
#include "resource/RenderResourceManager.h"
#include "scene/CpuSceneStore.h"

#include <aurora/backend/BackendTypes.h>
#include <aurora/renderer/MaterialBinder.h>
#include <aurora/renderer/PreparedFrameTypes.h>
#include <aurora/renderer/RenderCommands.h>
#include <aurora/renderer/RenderRasterData.h>
#include <aurora/renderer/RenderResourceHandles.h>
#include <aurora/renderer/RenderResourceHost.h>
#include <aurora/renderer/RenderResourceProxies.h>
#include <aurora/resource/MaterialSchema.h>
#include <aurora/resource/MeshBuilder.h>
#include <aurora/rhi/ShaderArtifact.h>
#include <common/MockRenderBackend.h>
#include <core/hash/Fnv1a.h>
#include <core/math/GeometryGenerator.h>
#include <core/math/Vector4.h>
#include <core/name/Name.h>
#include <core/util/Uuid.h>
#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <limits>
#include <memory>
#include <set>
#include <span>
#include <string>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

using namespace sky;
using namespace sky::aurora;

static_assert(sizeof(PreparedDrawItem) == 48u);
static_assert(std::is_trivially_copyable_v<PreparedDrawItem>);
static_assert(std::is_trivially_destructible_v<PreparedDrawItem>);
static_assert(kMaterialParamSliceAlignment == 256u);

namespace {

    void CompletePendingUploads(MockRenderBackend &backend)
    {
        const auto records = backend.GetUploadRecords();
        if (!records.empty()) {
            backend.CompleteUploadUpTo(records.back().timelineValue);
        }
    }

    SyncPoint SubmitPendingFrame(IFrameContext &ctx)
    {
        auto slotVar = ctx.BeginSlot();
        EXPECT_TRUE(std::holds_alternative<BackendFrameSlot>(slotVar));
        if (!std::holds_alternative<BackendFrameSlot>(slotVar)) {
            return {};
        }
        const auto        slot = std::get<BackendFrameSlot>(slotVar);
        FrameGraphBuilder builder;
        Image::Descriptor imgDesc{};
        imgDesc.format = PixelFormat::RGBA8_UNORM;
        imgDesc.extent = {4u, 4u, 1u};
        imgDesc.usage  = ImageUsageFlagBit::RENDER_TARGET;
        auto imgVar    = builder.CreateTransient(imgDesc);
        EXPECT_TRUE(std::holds_alternative<GraphImageHandle>(imgVar));
        if (!std::holds_alternative<GraphImageHandle>(imgVar)) {
            (void)ctx.Discard(slot);
            return {};
        }
        EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(
            builder.ClearImage(ClearImagePass{.image = std::get<GraphImageHandle>(imgVar), .sideEffect = true})));
        auto frozenVar = builder.Freeze();
        EXPECT_TRUE(std::holds_alternative<std::shared_ptr<const FrozenFrameGraph>>(frozenVar));
        if (!std::holds_alternative<std::shared_ptr<const FrozenFrameGraph>>(frozenVar)) {
            (void)ctx.Discard(slot);
            return {};
        }
        auto compiledVar = ctx.Compile(slot, std::get<std::shared_ptr<const FrozenFrameGraph>>(frozenVar));
        EXPECT_TRUE(std::holds_alternative<std::unique_ptr<BackendCompiledFrame>>(compiledVar));
        if (!std::holds_alternative<std::unique_ptr<BackendCompiledFrame>>(compiledVar)) {
            (void)ctx.Discard(slot);
            return {};
        }
        auto compiled    = std::move(std::get<std::unique_ptr<BackendCompiledFrame>>(compiledVar));
        auto dispatchVar = ctx.Dispatch(compiled, nullptr);
        EXPECT_TRUE(std::holds_alternative<EncodingTicket>(dispatchVar));
        if (!std::holds_alternative<EncodingTicket>(dispatchVar)) {
            (void)ctx.Discard(slot);
            return {};
        }
        auto collectVar = ctx.TryCollect(std::get<EncodingTicket>(dispatchVar));
        EXPECT_TRUE(std::holds_alternative<std::unique_ptr<RecordedFrame>>(collectVar));
        if (!std::holds_alternative<std::unique_ptr<RecordedFrame>>(collectVar)) {
            (void)ctx.Discard(slot);
            return {};
        }
        auto recorded  = std::move(std::get<std::unique_ptr<RecordedFrame>>(collectVar));
        auto submitVar = ctx.Submit(recorded);
        EXPECT_TRUE(std::holds_alternative<SubmissionAccepted>(submitVar));
        if (!std::holds_alternative<SubmissionAccepted>(submitVar)) {
            return {};
        }
        return SyncPoint{ctx.GetTimelineId(), std::get<SubmissionAccepted>(submitVar).token.serial};
    }

    void CompleteFramePoint(MockRenderBackend &backend, IFrameContext &ctx, SyncPoint point)
    {
        backend.CompleteTimeline(point.timeline, point.value);
        std::array<FrameCompletion, 4> done{};
        (void)ctx.PollCompleted(done);
    }

    template <class Pred>
    bool PumpUntil(RenderResourceManager &mgr,
                   MockRenderBackend     &backend,
                   RenderThreadSystem    &threads,
                   Pred                 &&pred,
                   std::chrono::milliseconds timeout = std::chrono::milliseconds(3000))
    {
        (void)threads;
        const auto deadline = std::chrono::steady_clock::now() + timeout;
        while (!pred()) {
            (void)mgr.BeginFrameBoundary();
            CompletePendingUploads(backend);
            (void)mgr.BeginFrameBoundary();
            if (pred()) {
                return true;
            }
            if (std::chrono::steady_clock::now() >= deadline) {
                return false;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        return true;
    }

    ShaderTextureType Float4Tex2D() noexcept
    {
        return ShaderTextureType{
            .dimension    = ShaderTextureDimension::D2,
            .scalarType   = ShaderScalarType::FLOAT,
            .components   = 4u,
            .arrayed      = false,
            .multisampled = false,
        };
    }

    ShaderReflection MakePbrSet2Reflection()
    {
        ShaderReflection refl;
        refl.kind         = ShaderReflectionKind::PROGRAM;
        refl.complete     = true;
        refl.stages       = ShaderStageFlagBit::VS | ShaderStageFlagBit::FS;
        refl.bindingModel = ShaderBindingModel::VULKAN_DESCRIPTORS;

        ShaderResource ubo;
        ubo.name             = "gPbrMaterial";
        ubo.type             = ShaderResourceType::UNIFORM_BUFFER;
        ubo.set              = 2u;
        ubo.binding          = 0u;
        ubo.count            = 1u;
        ubo.stages           = ShaderStageFlagBit::FS;
        ubo.declarationOwner = "stage3/pbr";

        ShaderResource tex;
        tex.name             = "gBaseColorMap";
        tex.type             = ShaderResourceType::SAMPLED_IMAGE;
        tex.set              = 2u;
        tex.binding          = 1u;
        tex.count            = 1u;
        tex.texture          = Float4Tex2D();
        tex.stages           = ShaderStageFlagBit::FS;
        tex.declarationOwner = "stage3/pbr";

        ShaderResource smp;
        smp.name             = "gPbrSampler";
        smp.type             = ShaderResourceType::SAMPLER;
        smp.set              = 2u;
        smp.binding          = 5u;
        smp.count            = 1u;
        smp.sampler          = ShaderSamplerType::REGULAR;
        smp.stages           = ShaderStageFlagBit::FS;
        smp.declarationOwner = "stage3/pbr";

        refl.declarations = {ubo, tex, smp};
        refl.resources    = {ubo, tex, smp};

        ShaderBlockLayout block;
        block.name       = "gPbrMaterial";
        block.structName = "PbrMaterialParams";
        block.set        = 2u;
        block.binding    = 0u;
        block.size       = 64u;
        block.alignment  = 16u;
        block.members    = {
            {.name = "baseColorFactor", .offset = 0u, .size = 16u, .scalarType = ShaderScalarType::FLOAT, .kind = ShaderTypeKind::VECTOR, .cols = 4u, .alignment = 16u},
            {.name = "surfaceFactors", .offset = 16u, .size = 16u, .scalarType = ShaderScalarType::FLOAT, .kind = ShaderTypeKind::VECTOR, .cols = 4u, .alignment = 16u},
            {.name = "emissiveFactor", .offset = 32u, .size = 16u, .scalarType = ShaderScalarType::FLOAT, .kind = ShaderTypeKind::VECTOR, .cols = 4u, .alignment = 16u},
            {.name = "alphaCutoff", .offset = 48u, .size = 4u, .scalarType = ShaderScalarType::FLOAT, .kind = ShaderTypeKind::SCALAR, .cols = 1u, .alignment = 4u},
        };
        refl.declaredBlocks = {block};
        refl.blocks         = {block};
        return refl;
    }

    ShaderStageArtifactPtr MakeSealedMockArtifact(ShaderStageFlagBit stage, ShaderReflection refl, const char *entry)
    {
        static const std::array<uint8_t, 20> kMinimalSpirv = {
            3u, 2u, 35u, 7u, 0u, 0u, 1u, 0u, 0u, 0u, 0u, 0u, 1u, 0u, 0u, 0u, 0u, 0u, 0u, 0u};
        ShaderStageArtifact art;
        art.data.assign(kMinimalSpirv.begin(), kMinimalSpirv.end());
        art.identity.sourcePath  = "stage3/mock.slang";
        art.identity.sourceEntry = entry;
        art.identity.nativeEntry = entry;
        art.identity.stage       = stage;
        art.identity.sourceHash  = Fnv1a64("stage3/mock.slang");
        art.identity.variantHash = Fnv1a64("");
        art.identity.environment = DefaultShaderEnvironment(ShaderTarget::SPIRV, CurrentShaderPlatform());
        art.identity.producer    = {"stage3-mock", "1", 1u, ShaderReflection::kProtocolVersion, 0u};
        refl.kind                = ShaderReflectionKind::STAGE;
        refl.stages              = stage;
        refl.complete            = true;
        refl.bindingModel        = ShaderBindingModel::VULKAN_DESCRIPTORS;
        for (const auto &res : refl.resources) {
            refl.nativeBindings.push_back({res.set, res.binding, stage, res.binding, ShaderNativeCategory::DESCRIPTOR, res.set, res.count});
        }
        art.reflection = std::move(refl);
        std::string err;
        EXPECT_TRUE(SealShaderArtifact(art, err)) << err;
        return std::make_shared<const ShaderStageArtifact>(std::move(art));
    }

    std::shared_ptr<const RenderMaterialData>
    MakeMockPbrRenderMaterialData(bool withSkinnedVariant = false, Vector4 defaultBaseColor = Vector4{0.8f, 0.8f, 0.8f, 1.0f})
    {
        ShaderReflection vsRefl;
        vsRefl.vertexInputs = {{"POSITION", 0u, 0u, ShaderScalarType::FLOAT, 3u}};

        ShaderReflection fsRefl = MakePbrSet2Reflection();
        const auto       vsArt  = MakeSealedMockArtifact(ShaderStageFlagBit::VS, vsRefl, "VSMain");
        const auto       fsArt  = MakeSealedMockArtifact(ShaderStageFlagBit::FS, fsRefl, "FSMain");

        RenderTechniqueData prog;
        prog.backend  = API::VULKAN;
        prog.vertex   = vsArt;
        prog.fragment = fsArt;
        std::string mergeErr;
        EXPECT_TRUE(MergeShaderReflections(vsArt->reflection, prog.reflection, mergeErr)) << mergeErr;
        EXPECT_TRUE(MergeShaderReflections(fsArt->reflection, prog.reflection, mergeErr)) << mergeErr;
        prog.reflection.vertexInputs = vsRefl.vertexInputs;
        prog.depth                   = {true, true, CompareOp::LESS_OR_EQUAL};
        prog.cullMode                = CullModeFlagBits::BACK;

        auto        data = std::make_shared<RenderMaterialData>();
        std::string schemaErr;
        EXPECT_TRUE(BuildMaterialSchema(prog.reflection, prog.variantSchema, data->schema, schemaErr)) << schemaErr;

        RenderMaterialTechnique tech;
        tech.tag = Name("opaque");
        if (withSkinnedVariant) {
            tech.variants.push_back(RenderTechniqueVariantData{.program = prog, .pipeline = {}, .skinned = false, .vertexMask = 0x1u});
            tech.variants.push_back(RenderTechniqueVariantData{.program = prog, .pipeline = {}, .skinned = true, .vertexMask = 0x1u});
        } else {
            tech.program = std::move(prog);
        }
        tech.parameters.set    = 2u;
        tech.parameters.values = {
            {Name("baseColorFactor"), MakeShaderData(defaultBaseColor)},
            {Name("surfaceFactors"), MakeShaderData(Vector4{0.5f, 0.0f, 1.0f, 0.0f})},
            {Name("emissiveFactor"), MakeShaderData(Vector4{0.0f, 0.0f, 0.0f, 0.0f})},
            {Name("alphaCutoff"), MakeShaderData(0.0f)},
        };
        data->techniques.push_back(std::move(tech));
        return data;
    }

    std::shared_ptr<const RenderMaterialData> MakeMockBindlessRenderMaterialData(const RenderResourceKey &texKey)
    {
        ShaderReflection vsRefl;
        vsRefl.vertexInputs = {{"POSITION", 0u, 0u, ShaderScalarType::FLOAT, 3u}};

        ShaderReflection fsRefl;
        ShaderResource   ubo{"gBindlessMat", ShaderResourceType::UNIFORM_BUFFER, 2u, 0u, 1u};
        ubo.stages           = ShaderStageFlagBit::FS;
        ubo.declarationOwner = "stage3/bindless";
        ShaderBlockLayout block;
        block.name       = "gBindlessMat";
        block.structName = "BindlessMatParams";
        block.set        = 2u;
        block.binding    = 0u;
        block.size       = 32u;
        block.alignment  = 16u;
        block.members    = {
            ShaderBlockMember{.name = "baseColorFactor", .offset = 0u, .size = 16u, .scalarType = ShaderScalarType::FLOAT, .kind = ShaderTypeKind::VECTOR, .rows = 1u, .cols = 4u, .alignment = 16u, .scalarBytes = 4u},
            ShaderBlockMember{.name = "baseColorTexIndex", .offset = 16u, .size = 4u, .scalarType = ShaderScalarType::UINT, .kind = ShaderTypeKind::SCALAR, .rows = 1u, .cols = 1u, .alignment = 4u, .scalarBytes = 4u},
        };
        fsRefl.declarations   = {ubo};
        fsRefl.resources      = {ubo};
        fsRefl.blocks         = {block};
        fsRefl.declaredBlocks = {block};

        const auto          vsArt = MakeSealedMockArtifact(ShaderStageFlagBit::VS, vsRefl, "VSMain");
        const auto          fsArt = MakeSealedMockArtifact(ShaderStageFlagBit::FS, fsRefl, "FSMain");
        RenderTechniqueData prog;
        prog.backend  = API::VULKAN;
        prog.vertex   = vsArt;
        prog.fragment = fsArt;
        std::string mergeErr;
        EXPECT_TRUE(MergeShaderReflections(vsArt->reflection, prog.reflection, mergeErr)) << mergeErr;
        EXPECT_TRUE(MergeShaderReflections(fsArt->reflection, prog.reflection, mergeErr)) << mergeErr;
        prog.reflection.vertexInputs = vsRefl.vertexInputs;
        prog.depth                   = {true, true, CompareOp::LESS_OR_EQUAL};
        prog.cullMode                = CullModeFlagBits::BACK;

        auto data = std::make_shared<RenderMaterialData>();
        data->schema.set2Layout.layoutFingerprint = 0xB1DF00D1ull;
        data->schema.set2Layout.uniformBinding    = 0u;
        data->schema.set2Layout.uniformByteSize   = 32u;
        data->schema.set2Layout.fields            = {
            {Name("gBindlessMat.baseColorFactor"), ShaderDataType::FLOAT4, 0u, 16u, 1u},
            {Name("gBindlessMat.baseColorTexIndex"), ShaderDataType::UINT, 16u, 4u, 1u},
        };
        data->schema.set2Layout.textures = {
            {Name("gBaseColorMap"), 1u, Float4Tex2D(), FallbackTextureKind::WHITE, 16u},
        };

        RenderMaterialTechnique tech;
        tech.tag = Name("opaque");
        tech.variants.push_back(RenderTechniqueVariantData{.program = std::move(prog), .pipeline = {}, .skinned = false, .vertexMask = 0x1u});
        tech.parameters.set    = 2u;
        tech.parameters.values = {{Name("gBindlessMat.baseColorFactor"), MakeShaderData(Vector4{1.f, 1.f, 1.f, 1.f})}};
        tech.parameters.images = {{Name("gBaseColorMap"), texKey}};
        data->techniques.push_back(std::move(tech));
        return data;
    }

    ShaderHandle CreateMockShaderWithInputs(MockRenderBackend &backend, std::vector<ShaderVertexInput> inputs, const char *name)
    {
        BackendShaderDesc desc;
        desc.stages.push_back(std::make_shared<ShaderStageArtifact>());
        desc.reflection.kind         = ShaderReflectionKind::PROGRAM;
        desc.reflection.complete     = true;
        desc.reflection.stages       = ShaderStageFlagBit::VS | ShaderStageFlagBit::FS;
        desc.reflection.bindingModel = ShaderBindingModel::VULKAN_DESCRIPTORS;
        desc.reflection.vertexInputs = std::move(inputs);
        desc.debugName               = name;
        const auto created           = backend.CreateShader(desc);
        EXPECT_TRUE(std::holds_alternative<ShaderHandle>(created));
        return std::get<ShaderHandle>(created);
    }

    DecodedTextureData MakeSolidRgba8Texture(uint32_t w, uint32_t h, uint8_t value, bool registerBindless = false)
    {
        DecodedTextureData data;
        data.desc.imageType   = ImageType::IMAGE_2D;
        data.desc.format      = PixelFormat::RGBA8_UNORM;
        data.desc.extent      = {w, h, 1u};
        data.desc.mipLevels   = 1u;
        data.desc.arrayLayers = 1u;
        data.desc.usage       = ImageUsageFlagBit::SAMPLED | ImageUsageFlagBit::TRANSFER_DST | ImageUsageFlagBit::TRANSFER_SRC;
        data.desc.memory      = MemoryType::GPU_ONLY;
        data.registerBindless = registerBindless;

        DecodedImageMip mip;
        mip.mipLevel = 0u;
        mip.extent   = {w, h, 1u};
        mip.rowPitch = w * 4u;
        mip.bytes.assign(static_cast<size_t>(w) * h * 4u, value);
        data.mips.push_back(std::move(mip));
        return data;
    }

    template <class T>
    T ReadBufferAt(const MockRenderBackend &backend, BufferHandle buffer, uint32_t offset)
    {
        T          out{};
        const auto bytesRes = backend.ReadMockBuffer(buffer);
        EXPECT_TRUE(std::holds_alternative<std::vector<uint8_t>>(bytesRes));
        if (const auto *bytes = std::get_if<std::vector<uint8_t>>(&bytesRes)) {
            EXPECT_LE(static_cast<size_t>(offset) + sizeof(T), bytes->size());
            if (static_cast<size_t>(offset) + sizeof(T) <= bytes->size()) {
                std::memcpy(&out, bytes->data() + offset, sizeof(T));
            }
        }
        return out;
    }

    MeshGeometryData BuildRigidTestMesh()
    {
        const std::array<Vector3, 4> pos = {
            Vector3{-1.f, -1.f, 0.f}, Vector3{1.f, -1.f, 0.f}, Vector3{1.f, 1.f, 0.f}, Vector3{-1.f, 1.f, 0.f}};
        const std::array<Vector3, 4> nrm = {
            Vector3{0.f, 0.f, 1.f}, Vector3{0.f, 0.f, 1.f}, Vector3{0.f, 0.f, 1.f}, Vector3{0.f, 0.f, 1.f}};
        const std::array<Vector2, 4> uv0 = {
            Vector2{0.f, 0.f}, Vector2{1.f, 0.f}, Vector2{1.f, 1.f}, Vector2{0.f, 1.f}};
        const std::array<uint16_t, 6> idx = {0u, 1u, 2u, 0u, 2u, 3u};
        auto built = MeshBuilder().SetPositions(pos).SetNormals(nrm).SetUV0(uv0).SetIndices(idx).Build();
        EXPECT_TRUE(std::holds_alternative<MeshGeometryData>(built));
        return std::get<MeshGeometryData>(std::move(built));
    }

    MeshGeometryData BuildSkinnedTestMesh()
    {
        const std::array<Vector3, 4> pos = {
            Vector3{-1.f, -1.f, 0.f}, Vector3{1.f, -1.f, 0.f}, Vector3{1.f, 1.f, 0.f}, Vector3{-1.f, 1.f, 0.f}};
        const std::array<Vector3, 4> nrm = {
            Vector3{0.f, 0.f, 1.f}, Vector3{0.f, 0.f, 1.f}, Vector3{0.f, 0.f, 1.f}, Vector3{0.f, 0.f, 1.f}};
        const std::array<Vector2, 4> uv0 = {
            Vector2{0.f, 0.f}, Vector2{1.f, 0.f}, Vector2{1.f, 1.f}, Vector2{0.f, 1.f}};
        const std::array<std::array<uint8_t, 4>, 4> joints = {
            std::array<uint8_t, 4>{0u, 0u, 0u, 0u}, std::array<uint8_t, 4>{0u, 0u, 0u, 0u},
            std::array<uint8_t, 4>{1u, 0u, 0u, 0u}, std::array<uint8_t, 4>{1u, 0u, 0u, 0u}};
        const std::array<Vector4, 4> weights = {
            Vector4{1.f, 0.f, 0.f, 0.f}, Vector4{1.f, 0.f, 0.f, 0.f},
            Vector4{1.f, 0.f, 0.f, 0.f}, Vector4{1.f, 0.f, 0.f, 0.f}};
        const std::array<uint16_t, 6> idx = {0u, 1u, 2u, 0u, 2u, 3u};
        auto built = MeshBuilder().SetPositions(pos).SetNormals(nrm).SetUV0(uv0).SetSkinWeights(joints, weights).SetIndices(idx).Build();
        EXPECT_TRUE(std::holds_alternative<MeshGeometryData>(built));
        return std::get<MeshGeometryData>(std::move(built));
    }

} // namespace

TEST(Stage3ParamPoolCpuTest, SharedTemplateEightInstancesAlignedSlicesAndZeroSteadyStateUploads)
{
    MockRenderBackend backend;
    auto              threadsRes = RenderThreadSystem::Create({.frameWorkers = 2u});
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<RenderThreadSystem>>(threadsRes));
    auto &threads = *std::get<std::unique_ptr<RenderThreadSystem>>(threadsRes);

    auto mgrRes = RenderResourceManager::Create(backend, threads);
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<RenderResourceManager>>(mgrRes));
    auto &mgr  = *std::get<std::unique_ptr<RenderResourceManager>>(mgrRes);
    auto  host = RenderResourceHost::Create();
    mgr.SetResourceHost(host);

    RenderMaterial mat = host->CreateMaterialWithData(MakeMockPbrRenderMaterialData(/*withSkinnedVariant=*/true), Uuid::Create(), 1u, 1u);
    ASSERT_TRUE(mat.IsValid());
    const MaterialTemplateResHandle tplHandle = mat.GetHandle();
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(mgr.ApplyResourceOps(host->DrainPendingOps())));

    const auto *tplSlot = mgr.FindMaterialTemplateReadOnly(tplHandle);
    ASSERT_NE(tplSlot, nullptr);
    ASSERT_EQ(tplSlot->variants.size(), 2u);
    const ShaderHandle opaqueSh             = tplSlot->variants[0].shader;
    const ShaderHandle skinnedSh            = tplSlot->variants[1].shader;
    const size_t       expectedUniformBytes = tplSlot->defaultBlob.uniformBytes.size();
    ASSERT_TRUE(opaqueSh.IsValid() && skinnedSh.IsValid());
    const uint32_t shadersAfterTemplate = backend.GetLiveResourceCounts().shaders;

    // Create 8 instances sharing ONE template with distinct albedo values.
    std::array<RenderMaterialInstance, 8>    instances{};
    std::array<MaterialInstanceResHandle, 8> instHandles{};
    std::set<std::pair<uint32_t, uint32_t>>  uniqueSliceLocations;
    for (uint32_t i = 0; i < 8u; ++i) {
        instances[i]   = mat.CreateInstance(Uuid::Create(), 1u);
        ASSERT_TRUE(instances[i].IsValid());
        instHandles[i] = instances[i].GetHandle();
        const Vector4 color{0.1f * static_cast<float>(i + 1u), 0.9f - 0.08f * static_cast<float>(i), 0.25f, 1.0f};
        ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(instances[i].SetVector(Name("baseColorFactor"), color)));
    }
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(mgr.ApplyResourceOps(host->DrainPendingOps())));

    CompletePendingUploads(backend);
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(mgr.BeginFrameBoundary()));

    // Zero extra shaders created per instance; all 8 share template shaders and have aligned non-overlapping 256B slices.
    EXPECT_EQ(backend.GetLiveResourceCounts().shaders, shadersAfterTemplate);
    EXPECT_GE(mgr.GetTelemetry().materialParamPages, 1u);
    EXPECT_GT(mgr.GetTelemetry().materialParamBytesUploaded, 0u);

    for (uint32_t i = 0; i < 8u; ++i) {
        EXPECT_EQ(mgr.ResolveMaterialShader(instHandles[i], Name("opaque"), 0x1u, false), opaqueSh);
        EXPECT_EQ(mgr.ResolveMaterialShader(instHandles[i], Name("opaque"), 0x1u, true), skinnedSh);

        const auto *slot = mgr.FindMaterialInstanceReadOnly(instHandles[i]);
        ASSERT_NE(slot, nullptr);
        EXPECT_EQ(slot->templateHandle, tplHandle);
        ASSERT_TRUE(slot->paramSlice.IsValid());
        EXPECT_EQ(slot->paramSlice.offset % kMaterialParamSliceAlignment, 0u);
        EXPECT_GE(slot->paramSlice.size, expectedUniformBytes);
        EXPECT_TRUE(uniqueSliceLocations.emplace(slot->paramSlice.buffer.index, slot->paramSlice.offset).second);

        const auto gpuColor = ReadBufferAt<Vector4>(backend, slot->paramSlice.buffer, slot->paramSlice.offset);
        EXPECT_NEAR(gpuColor.x, 0.1f * static_cast<float>(i + 1u), 1e-5f);
        EXPECT_NEAR(gpuColor.y, 0.9f - 0.08f * static_cast<float>(i), 1e-5f);
        EXPECT_NEAR(gpuColor.z, 0.25f, 1e-5f);
    }

    // Steady-state frames without mutations upload ZERO material param bytes.
    const uint64_t steadyBaseline = mgr.GetTelemetry().materialParamBytesUploaded;
    for (uint32_t frame = 0; frame < 6u; ++frame) {
        ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(mgr.BeginFrameBoundary()));
        CompletePendingUploads(backend);
    }
    EXPECT_EQ(mgr.GetTelemetry().materialParamBytesUploaded, steadyBaseline);

    for (auto &inst : instances) {
        inst = RenderMaterialInstance{};
    }
    mat = RenderMaterial{};
    host->Close();
    mgr.Shutdown();
    backend.CompleteAll();
    (void)backend.ReclaimRetired();
    threads.Shutdown();
    const auto live = backend.GetLiveResourceCounts();
    EXPECT_EQ(live.buffers, 0u);
    EXPECT_EQ(live.images, 0u);
    EXPECT_EQ(live.shaders, 0u);
}

TEST(Stage3ParamPoolCpuTest, LiveOverridesUploadOnlyMutatedSliceBumpSingleVersionAndUpdateSurfaceFacts)
{
    MockRenderBackend backend;
    auto              threadsRes = RenderThreadSystem::Create({.frameWorkers = 2u});
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<RenderThreadSystem>>(threadsRes));
    auto &threads = *std::get<std::unique_ptr<RenderThreadSystem>>(threadsRes);

    auto mgrRes = RenderResourceManager::Create(backend, threads);
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<RenderResourceManager>>(mgrRes));
    auto &mgr  = *std::get<std::unique_ptr<RenderResourceManager>>(mgrRes);
    auto  host = RenderResourceHost::Create();
    mgr.SetResourceHost(host);

    RenderMaterial mat =
        host->CreateMaterialWithData(MakeMockPbrRenderMaterialData(false, Vector4{0.8f, 0.4f, 0.2f, 1.0f}), Uuid::Create(), 1u, 1u);
    ASSERT_TRUE(mat.IsValid());

    std::array<RenderMaterialInstance, 8>    instances{};
    std::array<MaterialInstanceResHandle, 8> instHandles{};
    for (uint32_t i = 0; i < 8u; ++i) {
        instances[i]   = mat.CreateInstance(Uuid::Create(), 1u);
        ASSERT_TRUE(instances[i].IsValid());
        instHandles[i] = instances[i].GetHandle();
    }
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(mgr.ApplyResourceOps(host->DrainPendingOps())));
    CompletePendingUploads(backend);
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(mgr.BeginFrameBoundary()));

    std::array<uint64_t, 8> versionsBefore{};
    for (uint32_t i = 0; i < 8u; ++i) {
        versionsBefore[i] = mgr.FindMaterialInstanceReadOnly(instHandles[i])->bindingVersion;
    }
    const uint64_t bytesBefore = mgr.GetTelemetry().materialParamBytesUploaded;

    // Mutate ONLY instance 3 via UpdateMaterialInstanceOverride.
    const Vector4 mutatedAlbedo{0.2f, 0.9f, 0.5f, 1.0f};
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(
        mgr.UpdateMaterialInstanceOverride(instHandles[3], Name("baseColorFactor"), MakeShaderData(mutatedAlbedo), TextureResHandle{})));
    CompletePendingUploads(backend);
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(mgr.BeginFrameBoundary()));

    // Only one slice uploaded (NOT all 8 instances).
    const uint64_t bytesDelta = mgr.GetTelemetry().materialParamBytesUploaded - bytesBefore;
    EXPECT_GT(bytesDelta, 0u);
    EXPECT_LE(bytesDelta, kMaterialParamSliceAlignment);

    // Only instance 3 version bumped, GPU slice updated, and surfaceFacts refreshed.
    for (uint32_t i = 0; i < 8u; ++i) {
        const auto *slot = mgr.FindMaterialInstanceReadOnly(instHandles[i]);
        ASSERT_NE(slot, nullptr);
        const auto gpuColor = ReadBufferAt<Vector4>(backend, slot->paramSlice.buffer, slot->paramSlice.offset);
        if (i == 3u) {
            EXPECT_GT(slot->bindingVersion, versionsBefore[i]);
            EXPECT_NEAR(gpuColor.x, 0.2f, 1e-5f);
            EXPECT_NEAR(gpuColor.y, 0.9f, 1e-5f);
            EXPECT_NEAR(gpuColor.z, 0.5f, 1e-5f);
            EXPECT_NEAR(slot->surfaceFacts.giDiffuse.x, 0.2f, 1e-5f);
            EXPECT_NEAR(slot->surfaceFacts.giDiffuse.y, 0.9f, 1e-5f);
            EXPECT_NEAR(slot->surfaceFacts.giDiffuse.z, 0.5f, 1e-5f);
        } else {
            EXPECT_EQ(slot->bindingVersion, versionsBefore[i]);
            EXPECT_NEAR(gpuColor.x, 0.8f, 1e-5f);
            EXPECT_NEAR(gpuColor.y, 0.4f, 1e-5f);
            EXPECT_NEAR(gpuColor.z, 0.2f, 1e-5f);
        }
    }

    // ResetMaterialInstanceOverride restores template default in GPU slice & surfaceFacts.
    const uint64_t verBeforeReset = mgr.FindMaterialInstanceReadOnly(instHandles[3])->bindingVersion;
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(mgr.ResetMaterialInstanceOverride(instHandles[3], Name("baseColorFactor"))));
    CompletePendingUploads(backend);
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(mgr.BeginFrameBoundary()));

    const auto *resetSlot = mgr.FindMaterialInstanceReadOnly(instHandles[3]);
    ASSERT_NE(resetSlot, nullptr);
    EXPECT_GT(resetSlot->bindingVersion, verBeforeReset);
    const auto resetColor = ReadBufferAt<Vector4>(backend, resetSlot->paramSlice.buffer, resetSlot->paramSlice.offset);
    EXPECT_NEAR(resetColor.x, 0.8f, 1e-5f);
    EXPECT_NEAR(resetColor.y, 0.4f, 1e-5f);
    EXPECT_NEAR(resetColor.z, 0.2f, 1e-5f);
    EXPECT_NEAR(resetSlot->surfaceFacts.giDiffuse.x, 0.8f, 1e-5f);

    // Invalid handles, unknown fields, type mismatches, NaN, and Prepare read-scope mutations fail explicitly.
    EXPECT_TRUE(std::holds_alternative<FrameError>(
        mgr.UpdateMaterialInstanceOverride(MaterialInstanceResHandle{}, Name("baseColorFactor"), MakeShaderData(mutatedAlbedo), {})));
    EXPECT_TRUE(std::holds_alternative<FrameError>(
        mgr.UpdateMaterialInstanceOverride(instHandles[3], Name("noSuchField"), MakeShaderData(1.0f), {})));
    EXPECT_TRUE(std::holds_alternative<FrameError>(
        mgr.UpdateMaterialInstanceOverride(instHandles[3], Name("baseColorFactor"), MakeShaderData(int32_t{7}), {})));
    EXPECT_TRUE(std::holds_alternative<FrameError>(mgr.UpdateMaterialInstanceOverride(
        instHandles[3], Name("alphaCutoff"), MakeShaderData(std::numeric_limits<float>::quiet_NaN()), {})));

    mgr.BeginPrepareReadScope();
    EXPECT_TRUE(std::holds_alternative<FrameError>(
        mgr.UpdateMaterialInstanceOverride(instHandles[3], Name("alphaCutoff"), MakeShaderData(0.25f), {})));
    EXPECT_TRUE(std::holds_alternative<FrameError>(mgr.ResetMaterialInstanceOverride(instHandles[3], Name("alphaCutoff"))));
    mgr.EndPrepareReadScope();

    for (auto &inst : instances) {
        inst = RenderMaterialInstance{};
    }
    mat = RenderMaterial{};
    host->Close();
    mgr.Shutdown();
    backend.CompleteAll();
    (void)backend.ReclaimRetired();
    threads.Shutdown();
    EXPECT_EQ(backend.GetLiveResourceCounts().buffers, 0u);
    EXPECT_EQ(backend.GetLiveResourceCounts().shaders, 0u);
}

TEST(Stage3ParamPoolCpuTest, RenderResourceHostProxyOverridesApplyThroughApplyResourceOps)
{
    MockRenderBackend backend;
    auto              threadsRes = RenderThreadSystem::Create({.frameWorkers = 2u});
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<RenderThreadSystem>>(threadsRes));
    auto &threads = *std::get<std::unique_ptr<RenderThreadSystem>>(threadsRes);

    auto mgrRes = RenderResourceManager::Create(backend, threads);
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<RenderResourceManager>>(mgrRes));
    auto &mgr = *std::get<std::unique_ptr<RenderResourceManager>>(mgrRes);

    auto host = RenderResourceHost::Create();
    mgr.SetResourceHost(host);

    const auto             matData = MakeMockPbrRenderMaterialData();
    RenderTexture          tex     = host->CreateTexture(MakeSolidRgba8Texture(4u, 4u, 0xCCu), Uuid::Create(), 1u);
    RenderMaterial         mat     = host->CreateMaterialWithData(matData, Uuid::Create(), 1u, 1u);
    RenderMaterialInstance defInst = mat.GetDefaultInstance();
    RenderMaterialInstance instA   = mat.CreateInstance(Uuid::Create(), 1u);
    RenderMaterialInstance instB   = mat.CreateInstance(Uuid::Create(), 1u);
    ASSERT_TRUE(tex.IsValid() && mat.IsValid() && defInst.IsValid() && instA.IsValid() && instB.IsValid());

    {
        const auto ops = host->DrainPendingOps();
        ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(mgr.ApplyResourceOps(ops)));
    }
    ASSERT_TRUE(PumpUntil(mgr, backend, threads, [&]() {
        const auto *ts = mgr.FindTextureReadOnly(tex.GetHandle());
        const auto *a  = mgr.FindMaterialInstanceReadOnly(instA.GetHandle());
        const auto *b  = mgr.FindMaterialInstanceReadOnly(instB.GetHandle());
        return ts && ts->state == ResidencyState::RESIDENT && a && a->paramSlice.IsValid() && b && b->paramSlice.IsValid();
    }));

    const uint64_t verABefore     = mgr.FindMaterialInstanceReadOnly(instA.GetHandle())->bindingVersion;
    const uint64_t verBBefore     = mgr.FindMaterialInstanceReadOnly(instB.GetHandle())->bindingVersion;
    const uint64_t verDefBefore   = mgr.FindMaterialInstanceReadOnly(defInst.GetHandle())->bindingVersion;
    const uint64_t bytesBeforeMut = mgr.GetTelemetry().materialParamBytesUploaded;

    // Issue SetVector, SetFloat, and SetTexture on instA through RenderMaterialInstance proxy.
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(instA.SetVector(Name("baseColorFactor"), Vector4{0.3f, 0.7f, 0.9f, 1.0f})));
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(instA.SetFloat(Name("alphaCutoff"), 0.5f)));
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(instA.SetTexture(Name("gBaseColorMap"), tex)));

    {
        const auto ops = host->DrainPendingOps();
        ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(mgr.ApplyResourceOps(ops)));
    }
    CompletePendingUploads(backend);
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(mgr.BeginFrameBoundary()));

    const auto *slotA   = mgr.FindMaterialInstanceReadOnly(instA.GetHandle());
    const auto *slotB   = mgr.FindMaterialInstanceReadOnly(instB.GetHandle());
    const auto *slotDef = mgr.FindMaterialInstanceReadOnly(defInst.GetHandle());
    ASSERT_TRUE(slotA && slotB && slotDef);
    EXPECT_GT(slotA->bindingVersion, verABefore);
    EXPECT_EQ(slotB->bindingVersion, verBBefore);
    EXPECT_EQ(slotDef->bindingVersion, verDefBefore);
    EXPECT_GT(mgr.GetTelemetry().materialParamBytesUploaded, bytesBeforeMut);

    const auto gpuA = ReadBufferAt<Vector4>(backend, slotA->paramSlice.buffer, slotA->paramSlice.offset);
    EXPECT_NEAR(gpuA.x, 0.3f, 1e-5f);
    EXPECT_NEAR(gpuA.y, 0.7f, 1e-5f);
    EXPECT_NEAR(gpuA.z, 0.9f, 1e-5f);
    EXPECT_EQ(slotA->surfaceFacts.coverage, SceneSurfaceCoverage::MASKED);
    EXPECT_NEAR(slotA->surfaceFacts.giDiffuse.x, 0.3f, 1e-5f);
    ASSERT_FALSE(slotA->params.textures.empty());
    EXPECT_EQ(slotA->params.textures[0].texture, tex.GetHandle());

    // ResetOverride reverts instA cleanly back to OPAQUE default.
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(instA.ResetOverride(Name("alphaCutoff"))));
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(instA.ResetOverride(Name("baseColorFactor"))));
    {
        const auto ops = host->DrainPendingOps();
        ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(mgr.ApplyResourceOps(ops)));
    }
    CompletePendingUploads(backend);
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(mgr.BeginFrameBoundary()));

    const auto *slotAAfterReset = mgr.FindMaterialInstanceReadOnly(instA.GetHandle());
    ASSERT_NE(slotAAfterReset, nullptr);
    EXPECT_EQ(slotAAfterReset->surfaceFacts.coverage, SceneSurfaceCoverage::OPAQUE);
    EXPECT_NEAR(slotAAfterReset->surfaceFacts.giDiffuse.x, 0.8f, 1e-5f);

    instA   = RenderMaterialInstance{};
    instB   = RenderMaterialInstance{};
    defInst = RenderMaterialInstance{};
    mat     = RenderMaterial{};
    tex     = RenderTexture{};
    mgr.Shutdown();
    backend.CompleteAll();
    (void)backend.ReclaimRetired();
    threads.Shutdown();
    const auto live = backend.GetLiveResourceCounts();
    EXPECT_EQ(live.buffers, 0u);
    EXPECT_EQ(live.images, 0u);
    EXPECT_EQ(live.shaders, 0u);
}

TEST(Stage3ParamPoolCpuTest, BindlessInPlaceTexturePatchingOnResidencyHotReloadAndDestroy)
{
    MockRenderBackend backend;
    auto              threadsRes = RenderThreadSystem::Create({.frameWorkers = 2u});
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<RenderThreadSystem>>(threadsRes));
    auto &threads = *std::get<std::unique_ptr<RenderThreadSystem>>(threadsRes);

    auto mgrRes = RenderResourceManager::Create(backend, threads);
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<RenderResourceManager>>(mgrRes));
    auto &mgr  = *std::get<std::unique_ptr<RenderResourceManager>>(mgrRes);
    auto  host = RenderResourceHost::Create();
    mgr.SetResourceHost(host);

    const Uuid              texUuid = Uuid::Create();
    const RenderResourceKey texKey{texUuid, 1u, 1u};

    // Create template and instance referencing texKey BEFORE the texture is created/uploaded.
    RenderMaterial         mat  = host->CreateMaterialWithData(MakeMockBindlessRenderMaterialData(texKey), Uuid::Create(), 1u, 1u);
    RenderMaterialInstance inst = mat.CreateInstance(Uuid::Create(), 1u);
    ASSERT_TRUE(mat.IsValid() && inst.IsValid());
    const MaterialInstanceResHandle instHandle = inst.GetHandle();
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(mgr.ApplyResourceOps(host->DrainPendingOps())));
    CompletePendingUploads(backend);
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(mgr.BeginFrameBoundary()));

    const uint64_t verBeforeTexLoad = mgr.FindMaterialInstanceReadOnly(instHandle)->bindingVersion;

    // 1. Create texture with registerBindless = true; instance uniformBytes and GPU slice receive BindlessHandle.index.
    RenderTexture tex = host->CreateTextureWithMetadata(MakeSolidRgba8Texture(8u, 8u, 0x44u, /*registerBindless=*/true), texUuid, 1u, 1u);
    ASSERT_TRUE(tex.IsValid());
    const TextureResHandle texHandle = tex.GetHandle();
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(mgr.ApplyResourceOps(host->DrainPendingOps())));
    ASSERT_TRUE(PumpUntil(mgr, backend, threads, [&]() {
        const auto *ts = mgr.FindTextureReadOnly(texHandle);
        return ts != nullptr && ts->state == ResidencyState::RESIDENT && ts->bindless.IsValid();
    }));
    CompletePendingUploads(backend);
    (void)mgr.BeginFrameBoundary();

    const uint32_t v1BindlessIndex = mgr.FindTextureReadOnly(texHandle)->bindless.index;
    const auto    *instV1          = mgr.FindMaterialInstanceReadOnly(instHandle);
    ASSERT_NE(instV1, nullptr);
    EXPECT_GT(instV1->bindingVersion, verBeforeTexLoad);
    uint32_t cpuIdxV1 = UINT32_MAX;
    std::memcpy(&cpuIdxV1, instV1->params.uniformBytes.data() + 16u, sizeof(uint32_t));
    EXPECT_EQ(cpuIdxV1, v1BindlessIndex);
    EXPECT_EQ(ReadBufferAt<uint32_t>(backend, instV1->paramSlice.buffer, instV1->paramSlice.offset + 16u), v1BindlessIndex);

    // 2. Hot-reload texture to revision 2 with a new Bindless handle; verify in-place re-patch + bindingVersion bump.
    const uint64_t verBeforeHotReload = instV1->bindingVersion;
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(
        host->HotReloadTexture(tex, MakeSolidRgba8Texture(8u, 8u, 0x99u, /*registerBindless=*/true), 2u)));
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(mgr.ApplyResourceOps(host->DrainPendingOps())));
    ASSERT_TRUE(PumpUntil(mgr, backend, threads, [&]() {
        const auto *ts = mgr.FindTextureReadOnly(texHandle);
        return ts != nullptr && ts->revision == 2u && ts->state == ResidencyState::RESIDENT && ts->bindless.IsValid();
    }));
    CompletePendingUploads(backend);
    (void)mgr.BeginFrameBoundary();

    const uint32_t v2BindlessIndex = mgr.FindTextureReadOnly(texHandle)->bindless.index;
    EXPECT_NE(v2BindlessIndex, v1BindlessIndex);
    const auto *instV2 = mgr.FindMaterialInstanceReadOnly(instHandle);
    ASSERT_NE(instV2, nullptr);
    EXPECT_GT(instV2->bindingVersion, verBeforeHotReload);
    uint32_t cpuIdxV2 = UINT32_MAX;
    std::memcpy(&cpuIdxV2, instV2->params.uniformBytes.data() + 16u, sizeof(uint32_t));
    EXPECT_EQ(cpuIdxV2, v2BindlessIndex);
    EXPECT_EQ(ReadBufferAt<uint32_t>(backend, instV2->paramSlice.buffer, instV2->paramSlice.offset + 16u), v2BindlessIndex);

    // 3. Release texture; verify in-place patch-back to fallback texture's Bindless handle.
    const uint64_t verBeforeDestroy = instV2->bindingVersion;
    tex                             = RenderTexture{};
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(mgr.ApplyResourceOps(host->DrainPendingOps())));
    CompletePendingUploads(backend);
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(mgr.BeginFrameBoundary()));

    const auto *instAfterDestroy = mgr.FindMaterialInstanceReadOnly(instHandle);
    ASSERT_NE(instAfterDestroy, nullptr);
    EXPECT_GT(instAfterDestroy->bindingVersion, verBeforeDestroy);
    uint32_t cpuIdxFallback = UINT32_MAX;
    std::memcpy(&cpuIdxFallback, instAfterDestroy->params.uniformBytes.data() + 16u, sizeof(uint32_t));
    EXPECT_NE(cpuIdxFallback, UINT32_MAX);
    EXPECT_NE(cpuIdxFallback, v2BindlessIndex);
    EXPECT_EQ(ReadBufferAt<uint32_t>(backend, instAfterDestroy->paramSlice.buffer, instAfterDestroy->paramSlice.offset + 16u), cpuIdxFallback);

    inst = RenderMaterialInstance{};
    mat  = RenderMaterial{};
    host->Close();
    mgr.Shutdown();
    backend.CompleteAll();
    (void)backend.ReclaimRetired();
    threads.Shutdown();
    const auto live = backend.GetLiveResourceCounts();
    EXPECT_EQ(live.buffers, 0u);
    EXPECT_EQ(live.images, 0u);
    EXPECT_EQ(live.shaders, 0u);
    EXPECT_EQ(live.bindless, 0u);
}

TEST(Stage3ParamPoolCpuTest, DeferredParamSliceRetirementHoldsUntilSerialAndReclaimsCleanly)
{
    MockRenderBackend backend;
    auto              threadsRes = RenderThreadSystem::Create({.frameWorkers = 1u});
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<RenderThreadSystem>>(threadsRes));
    auto &threads = *std::get<std::unique_ptr<RenderThreadSystem>>(threadsRes);

    auto mgrRes = RenderResourceManager::Create(backend, threads);
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<RenderResourceManager>>(mgrRes));
    auto &mgr  = *std::get<std::unique_ptr<RenderResourceManager>>(mgrRes);
    auto  host = RenderResourceHost::Create();
    mgr.SetResourceHost(host);

    RenderMaterial mat = host->CreateMaterialWithData(MakeMockPbrRenderMaterialData(), Uuid::Create(), 1u, 1u);
    ASSERT_TRUE(mat.IsValid());

    auto ctxVar = backend.CreateFrameContext();
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<IFrameContext>>(ctxVar));
    auto frameCtx = std::move(std::get<std::unique_ptr<IFrameContext>>(ctxVar));

    RenderMaterialInstance          instA       = mat.CreateInstance(Uuid::Create(), 1u);
    const MaterialInstanceResHandle instAHandle = instA.GetHandle();
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(mgr.ApplyResourceOps(host->DrainPendingOps())));
    CompletePendingUploads(backend);
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(mgr.BeginFrameBoundary()));
    const MaterialParamSlice sliceA = mgr.FindMaterialInstanceReadOnly(instAHandle)->paramSlice;
    ASSERT_TRUE(sliceA.IsValid());
    EXPECT_EQ(sliceA.offset % kMaterialParamSliceAlignment, 0u);

    // Retire instA after sp2; while only sp1 has completed, sliceA must remain reserved.
    const SyncPoint sp1 = SubmitPendingFrame(*frameCtx);
    const SyncPoint sp2 = SubmitPendingFrame(*frameCtx);
    ASSERT_TRUE(sp1.IsValid() && sp2.IsValid());
    mgr.RecordMaterialInstanceUse(instAHandle, sp2);
    instA = RenderMaterialInstance{};
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(mgr.ApplyResourceOps(host->DrainPendingOps())));
    CompleteFramePoint(backend, *frameCtx, sp1);
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(mgr.BeginFrameBoundary()));

    RenderMaterialInstance instB = mat.CreateInstance(Uuid::Create(), 1u);
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(mgr.ApplyResourceOps(host->DrainPendingOps())));
    const MaterialParamSlice sliceB = mgr.FindMaterialInstanceReadOnly(instB.GetHandle())->paramSlice;
    ASSERT_TRUE(sliceB.IsValid());
    EXPECT_TRUE(sliceB.buffer != sliceA.buffer || sliceB.offset != sliceA.offset);

    // Complete sp2 so retirement reclaims sliceA back into the param pool free list.
    CompleteFramePoint(backend, *frameCtx, sp2);
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(mgr.BeginFrameBoundary()));

    RenderMaterialInstance instC = mat.CreateInstance(Uuid::Create(), 1u);
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(mgr.ApplyResourceOps(host->DrainPendingOps())));
    const MaterialParamSlice sliceC = mgr.FindMaterialInstanceReadOnly(instC.GetHandle())->paramSlice;
    ASSERT_TRUE(sliceC.IsValid());
    EXPECT_EQ(sliceC.offset % kMaterialParamSliceAlignment, 0u);
    EXPECT_EQ(sliceC.buffer, sliceA.buffer);
    EXPECT_EQ(sliceC.offset, sliceA.offset);

    instC = RenderMaterialInstance{};
    instB = RenderMaterialInstance{};
    mat   = RenderMaterial{};
    frameCtx.reset();
    host->Close();

    mgr.Shutdown();
    backend.CompleteAll();
    (void)backend.ReclaimRetired();
    threads.Shutdown();
    const auto live = backend.GetLiveResourceCounts();
    EXPECT_EQ(live.buffers, 0u);
    EXPECT_EQ(live.images, 0u);
    EXPECT_EQ(live.samplers, 0u);
    EXPECT_EQ(live.shaders, 0u);
}

TEST(Stage3ParamPoolCpuTest, PersistentVertexInputCacheHitsRejectsMissingSemanticsAndRefreshesOnHotReload)
{
    MockRenderBackend backend;
    auto              threadsRes = RenderThreadSystem::Create({.frameWorkers = 2u});
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<RenderThreadSystem>>(threadsRes));
    auto &threads = *std::get<std::unique_ptr<RenderThreadSystem>>(threadsRes);

    auto mgrRes = RenderResourceManager::Create(backend, threads);
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<RenderResourceManager>>(mgrRes));
    auto &mgr = *std::get<std::unique_ptr<RenderResourceManager>>(mgrRes);

    auto host = RenderResourceHost::Create();
    mgr.SetResourceHost(host);

    RenderMesh mesh = host->CreateMesh(BuildRigidTestMesh(), Uuid::Create(), 1u);
    ASSERT_TRUE(mesh.IsValid());
    const MeshResHandle meshHandle = mesh.GetHandle();

    {
        const auto ops = host->DrainPendingOps();
        ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(mgr.ApplyResourceOps(ops)));
    }
    ASSERT_TRUE(PumpUntil(mgr, backend, threads, [&]() {
        const auto *ms = mgr.FindMeshReadOnly(meshHandle);
        return ms != nullptr && ms->state == ResidencyState::RESIDENT;
    }));

    const ShaderHandle rigidShader = CreateMockShaderWithInputs(
        backend,
        {
            {"POSITION", 0u, 0u, ShaderScalarType::FLOAT, 3u},
            {"NORMAL", 0u, 1u, ShaderScalarType::FLOAT, 3u},
            {"TEXCOORD", 0u, 2u, ShaderScalarType::FLOAT, 2u},
        },
        "RigidMeshShader");
    const ShaderHandle skinnedShader = CreateMockShaderWithInputs(
        backend,
        {
            {"POSITION", 0u, 0u, ShaderScalarType::FLOAT, 3u},
            {"JOINTS", 0u, 1u, ShaderScalarType::UINT, 4u},
            {"WEIGHTS", 0u, 2u, ShaderScalarType::FLOAT, 4u},
        },
        "SkinnedMeshShader");

    // Repeated calls hit the persistent (mesh, shader) cache and return the exact same span pointer.
    const auto match1 = mgr.ResolveCachedVertexInputs(meshHandle, rigidShader);
    ASSERT_TRUE(std::holds_alternative<std::span<const RasterVertexAttribute>>(match1)) << std::get<FrameError>(match1).message;
    const auto span1 = std::get<std::span<const RasterVertexAttribute>>(match1);
    ASSERT_EQ(span1.size(), 3u);
    EXPECT_EQ(span1[0].location, 0u);
    EXPECT_EQ(span1[1].location, 1u);
    EXPECT_EQ(span1[2].location, 2u);

    const auto match2 = mgr.ResolveCachedVertexInputs(meshHandle, rigidShader);
    ASSERT_TRUE(std::holds_alternative<std::span<const RasterVertexAttribute>>(match2));
    const auto span2 = std::get<std::span<const RasterVertexAttribute>>(match2);
    EXPECT_EQ(span2.data(), span1.data());
    EXPECT_EQ(span2.size(), span1.size());

    // Missing required semantics (JOINTS/WEIGHTS) and invalid handles fail with FrameError.
    EXPECT_TRUE(std::holds_alternative<FrameError>(mgr.ResolveCachedVertexInputs(meshHandle, skinnedShader)));
    EXPECT_TRUE(std::holds_alternative<FrameError>(mgr.ResolveCachedVertexInputs(MeshResHandle{}, rigidShader)));
    EXPECT_TRUE(std::holds_alternative<FrameError>(mgr.ResolveCachedVertexInputs(meshHandle, ShaderHandle{})));

    // Hot-reload mesh to revision 2 adding JOINTS and WEIGHTS; cache refreshes cleanly.
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(host->HotReloadMesh(mesh, BuildSkinnedTestMesh(), 2u)));
    {
        const auto ops = host->DrainPendingOps();
        ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(mgr.ApplyResourceOps(ops)));
    }
    ASSERT_TRUE(PumpUntil(mgr, backend, threads, [&]() {
        const auto *ms = mgr.FindMeshReadOnly(meshHandle);
        return ms != nullptr && ms->revision == 2u && ms->state == ResidencyState::RESIDENT;
    }));

    const auto skinnedMatch = mgr.ResolveCachedVertexInputs(meshHandle, skinnedShader);
    ASSERT_TRUE(std::holds_alternative<std::span<const RasterVertexAttribute>>(skinnedMatch))
        << std::get<FrameError>(skinnedMatch).message;
    const auto skinnedSpan = std::get<std::span<const RasterVertexAttribute>>(skinnedMatch);
    ASSERT_EQ(skinnedSpan.size(), 3u);
    EXPECT_EQ(skinnedSpan[0].location, 0u);
    EXPECT_EQ(skinnedSpan[1].location, 1u);
    EXPECT_EQ(skinnedSpan[2].location, 2u);

    const auto rigidMatchAfterReload = mgr.ResolveCachedVertexInputs(meshHandle, rigidShader);
    ASSERT_TRUE(std::holds_alternative<std::span<const RasterVertexAttribute>>(rigidMatchAfterReload));
    EXPECT_EQ(std::get<std::span<const RasterVertexAttribute>>(rigidMatchAfterReload).size(), 3u);

    (void)backend.DestroyShader(rigidShader);
    (void)backend.DestroyShader(skinnedShader);
    mesh = RenderMesh{};
    mgr.Shutdown();
    backend.CompleteAll();
    (void)backend.ReclaimRetired();
    threads.Shutdown();
    EXPECT_EQ(backend.GetLiveResourceCounts().buffers, 0u);
    EXPECT_EQ(backend.GetLiveResourceCounts().shaders, 0u);
}

TEST(Stage3ScenePrepareCpuTest, EmitsDeterministic48BytePreparedDrawItemsAcrossWorkerCounts)
{
    constexpr SceneId    kScene{0u, 1u};
    constexpr ViewportId kViewport{0u, 1u};
    constexpr ViewId     kView{0u, 1u};

    MockRenderBackend backend;
    auto              threadsRes = RenderThreadSystem::Create({.frameWorkers = 2u});
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<RenderThreadSystem>>(threadsRes));
    auto &threads = *std::get<std::unique_ptr<RenderThreadSystem>>(threadsRes);

    auto mgrRes = RenderResourceManager::Create(backend, threads);
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<RenderResourceManager>>(mgrRes));
    auto &mgr  = *std::get<std::unique_ptr<RenderResourceManager>>(mgrRes);
    auto  host = RenderResourceHost::Create();
    mgr.SetResourceHost(host);

    const auto makeSmallBoxMesh = []() -> MeshGeometryData {
        const std::array<Vector3, 3> pos = {Vector3{-0.1f, -0.1f, -0.1f}, Vector3{0.1f, -0.1f, 0.1f}, Vector3{0.0f, 0.1f, 0.0f}};
        const std::array<uint16_t, 3> idx = {0u, 1u, 2u};
        auto built = MeshBuilder().SetPositions(pos).SetIndices(idx).Build();
        EXPECT_TRUE(std::holds_alternative<MeshGeometryData>(built));
        return std::get<MeshGeometryData>(std::move(built));
    };

    const Uuid     meshUuid = Uuid::CreateWithSeed(301u);
    const Uuid     matUuid  = Uuid::CreateWithSeed(302u);
    RenderMaterial mat      = host->CreateMaterialWithData(MakeMockPbrRenderMaterialData(), matUuid, 1u, 1u);
    ASSERT_TRUE(mat.IsValid());

    CpuSceneStore store;
    uint64_t      seq = 0u;

    const auto applyCmds = [&](std::vector<RenderCommand> cmds) {
        FramePacket pkt;
        pkt.sequence   = ++seq;
        pkt.commands   = std::move(cmds);
        const auto res = store.Apply(pkt);
        ASSERT_TRUE(res.Succeeded()) << res.error->message;
    };

    ViewDesc viewDesc;
    viewDesc.scene  = kScene;
    viewDesc.output = kViewport;
    applyCmds({CreateScene{kScene, {}}, CreateViewport{kViewport, {ViewportKind::OFFSCREEN, {64u, 64u}, PixelFormat::RGBA8_UNORM, 0u}},
               CreateView{kView, viewDesc}});

    struct EntityRecord {
        RenderEntityId            id;
        MeshResHandle             meshHandle;
        MaterialInstanceResHandle matHandle;
        uint32_t                  subMesh       = 0u;
        bool                      castShadow    = false;
        bool                      receiveShadow = false;
        bool                      skinned       = false;
        bool                      instanced     = false;
        bool                      offFrustum    = false;
    };

    std::vector<RenderMesh>             meshProxies;
    std::vector<RenderMaterialInstance> instProxies;
    std::vector<EntityRecord>           expectedEntities;
    std::vector<RenderCommand>          createCmds;

    // Create 20 entities covering static, shadow-casting (on & off frustum), skinned, and instanced combinations.
    for (uint32_t i = 0; i < 20u; ++i) {
        meshProxies.push_back(host->CreateMeshWithMetadata(makeSmallBoxMesh(), Uuid::CreateWithSeed(3100u + i), 1u, 1u, {2.0f}));
        instProxies.push_back(mat.CreateInstance(Uuid::CreateWithSeed(3200u + i), 1u));
        ASSERT_TRUE(meshProxies.back().IsValid() && instProxies.back().IsValid());

        EntityRecord rec;
        rec.id            = RenderEntityId{i, 1u + (i % 3u)};
        rec.meshHandle    = meshProxies.back().GetHandle();
        rec.matHandle     = instProxies.back().GetHandle();
        rec.subMesh       = i % 2u;
        rec.castShadow    = (i % 2u == 0u);
        rec.receiveShadow = (i % 3u == 0u);
        rec.skinned       = (i == 4u || i == 12u);
        rec.instanced     = (i == 5u || i == 13u);
        rec.offFrustum    = (i == 18u); // Off-frustum shadow caster: culled from preparedDraws, kept in preparedShadowCasters.

        CreateRenderEntity cmd;
        cmd.id          = {kScene, rec.id};
        cmd.world       = RenderIdentityMatrix();
        cmd.world.v[12] = rec.offFrustum ? 12.0f : (-0.5f + 0.05f * static_cast<float>(i));
        cmd.world.v[14] = 0.5f;
        cmd.mesh        = RenderMeshDesc{
            .mesh           = {{meshUuid, 1u, 1u}, 1u},
            .material       = {{matUuid, 1u, 1u}, 1u},
            .subMesh        = rec.subMesh,
            .castShadow     = rec.castShadow,
            .receiveShadow  = rec.receiveShadow,
            .meshHandle     = rec.meshHandle,
            .materialHandle = rec.matHandle,
        };

        if (rec.skinned) {
            auto skin                = std::make_shared<RenderSkinningData>();
            skin->binding            = {meshUuid, Uuid::Create(), Uuid::Create(), 1u, 1u, 1u, 1u,
                                        Uuid::Create(), Uuid::Create(), Uuid::Create()};
            skin->worldEpoch         = Uuid::Create();
            skin->instanceGeneration = Uuid::Create();
            skin->poseRevision       = 1u;
            skin->matrices           = {RenderIdentityMatrix(), RenderIdentityMatrix()};
            skin->bounds             = AABB{Vector3{-0.1f, -0.1f, -0.1f}, Vector3{0.1f, 0.1f, 0.1f}};
            cmd.skinning             = std::move(skin);
        } else if (rec.instanced) {
            auto inst        = std::make_shared<RenderInstanceData>();
            inst->revision   = 1u;
            Matrix4 t0       = RenderIdentityMatrix();
            Matrix4 t1       = RenderIdentityMatrix();
            t1.v[12]         = 0.1f;
            inst->transforms = {t0, t1};
            cmd.instances    = std::move(inst);
        }

        createCmds.emplace_back(std::move(cmd));
        expectedEntities.push_back(rec);
    }

    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(mgr.ApplyResourceOps(host->DrainPendingOps())));
    ASSERT_TRUE(PumpUntil(mgr, backend, threads, [&]() { return mgr.GetTelemetry().residentMeshes == 20u; }));

    applyCmds(std::move(createCmds));

    const auto runPrepare = [&](uint32_t workers, bool forceSerial) -> std::shared_ptr<const PreparedFrame> {
        auto frame = store.Freeze();
        EXPECT_TRUE(frame);
        auto built = BuildPreparedSceneProgram(*frame, /*rowsPerChunk=*/3u, {}, {}, {}, &mgr);
        if (const auto *err = std::get_if<RendererError>(&built)) {
            ADD_FAILURE() << err->message;
            return {};
        }
        auto             program = std::move(std::get<PreparedSceneProgram>(built));
        ScenePrepareInit init;
        init.workers          = workers;
        init.maxParallelNodes = forceSerial ? 0u : 256u;
        auto schedRes         = ScenePrepareScheduler::Create(init);
        EXPECT_TRUE(schedRes.scheduler != nullptr);
        mgr.BeginPrepareReadScope();
        auto sub = schedRes.scheduler->Submit(*frame, program.work.systems, program.work.kernel, program.work.partitions, program.work.outputs);
        EXPECT_TRUE(sub.Accepted());
        const auto &res = sub.group->Wait();
        mgr.EndPrepareReadScope();
        EXPECT_TRUE(res.Succeeded()) << res.error;
        auto collected = CollectPreparedScene(program, res);
        EXPECT_TRUE(std::holds_alternative<std::unique_ptr<PreparedFrame>>(collected));
        return std::holds_alternative<std::unique_ptr<PreparedFrame>>(collected)
                   ? std::shared_ptr<const PreparedFrame>(std::move(std::get<std::unique_ptr<PreparedFrame>>(collected)))
                   : nullptr;
    };

    const auto singleWorker = runPrepare(1u, true);
    const auto fourWorkers  = runPrepare(4u, false);
    ASSERT_TRUE(singleWorker && fourWorkers);
    ASSERT_EQ(singleWorker->views.size(), 1u);
    ASSERT_EQ(fourWorkers->views.size(), 1u);

    const auto &v1 = singleWorker->views[0];
    const auto &v4 = fourWorkers->views[0];

    // 19 visible entities in preparedDraws; all 10 shadow-casting entities (including off-frustum #18) in preparedShadowCasters.
    ASSERT_EQ(v1.preparedDraws.size(), 19u);
    ASSERT_EQ(v4.preparedDraws.size(), v1.preparedDraws.size());
    ASSERT_EQ(v1.preparedShadowCasters.size(), 10u);
    ASSERT_EQ(v4.preparedShadowCasters.size(), v1.preparedShadowCasters.size());

    // Exact deterministic order and bit-exact POD fields across 1-worker vs 4-worker execution.
    const auto expectSameItems = [](const std::vector<PreparedDrawItem> &a, const std::vector<PreparedDrawItem> &b, const char *label) {
        ASSERT_EQ(a.size(), b.size()) << label;
        for (size_t i = 0; i < a.size(); ++i) {
            EXPECT_EQ(a[i].entityIndex, b[i].entityIndex) << label << "[" << i << "]";
            EXPECT_EQ(a[i].entityGeneration, b[i].entityGeneration) << label << "[" << i << "]";
            EXPECT_EQ(a[i].mesh, b[i].mesh) << label << "[" << i << "]";
            EXPECT_EQ(a[i].material, b[i].material) << label << "[" << i << "]";
            EXPECT_EQ(a[i].subMeshIndex, b[i].subMeshIndex) << label << "[" << i << "]";
            EXPECT_EQ(a[i].lodIndex, b[i].lodIndex) << label << "[" << i << "]";
            EXPECT_EQ(a[i].objectIndex, b[i].objectIndex) << label << "[" << i << "]";
            EXPECT_EQ(a[i].auxIndex, b[i].auxIndex) << label << "[" << i << "]";
            EXPECT_EQ(a[i].drawFlags, b[i].drawFlags) << label << "[" << i << "]";
            EXPECT_FLOAT_EQ(a[i].sortDepth, b[i].sortDepth) << label << "[" << i << "]";
        }
    };
    expectSameItems(v1.preparedDraws, v4.preparedDraws, "preparedDraws");
    expectSameItems(v1.preparedShadowCasters, v4.preparedShadowCasters, "preparedShadowCasters");

    // Verify handles, subMeshIndex, auxIndex, and drawFlags for static, skinned, instanced, and shadow entities.
    for (const auto &item : v4.preparedDraws) {
        ASSERT_LT(item.entityIndex, expectedEntities.size());
        const auto &exp = expectedEntities[item.entityIndex];
        EXPECT_FALSE(exp.offFrustum);
        EXPECT_EQ(item.entityGeneration, exp.id.generation);
        EXPECT_EQ(item.mesh, exp.meshHandle);
        EXPECT_EQ(item.material, exp.matHandle);
        EXPECT_EQ(item.subMeshIndex, exp.subMesh);
        EXPECT_EQ((item.drawFlags & PREPARED_DRAW_SKINNED) != 0u, exp.skinned);
        EXPECT_EQ((item.drawFlags & PREPARED_DRAW_INSTANCED) != 0u, exp.instanced);
        EXPECT_EQ((item.drawFlags & PREPARED_DRAW_CAST_SHADOW) != 0u, exp.castShadow);
        EXPECT_EQ((item.drawFlags & PREPARED_DRAW_RECEIVE_SHADOW) != 0u, exp.receiveShadow);
        if (exp.skinned || exp.instanced) {
            EXPECT_NE(item.auxIndex, UINT32_MAX);
        } else {
            EXPECT_EQ(item.auxIndex, UINT32_MAX);
        }
    }

    // Confirm off-frustum shadow caster #18 survived into preparedShadowCasters with matching handles and flags.
    const auto offFrustumCaster = std::ranges::find_if(v4.preparedShadowCasters, [](const PreparedDrawItem &item) {
        return item.entityIndex == 18u;
    });
    ASSERT_NE(offFrustumCaster, v4.preparedShadowCasters.end());
    EXPECT_EQ(offFrustumCaster->mesh, expectedEntities[18].meshHandle);
    EXPECT_EQ(offFrustumCaster->material, expectedEntities[18].matHandle);
    EXPECT_NE(offFrustumCaster->drawFlags & PREPARED_DRAW_CAST_SHADOW, 0u);

    instProxies.clear();
    meshProxies.clear();
    mat = RenderMaterial{};
    host->Close();
    mgr.Shutdown();
    backend.CompleteAll();
    (void)backend.ReclaimRetired();
    threads.Shutdown();
}
