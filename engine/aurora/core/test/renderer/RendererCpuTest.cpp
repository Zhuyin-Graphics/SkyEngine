#include "FrameFeatureTestSupport.h"

#include "RenderThreadSystem.h"
#include "frame/ViewportMapping.h"
#include "graph/FrameFeatureRegistry.h"
#include "resource/RenderResourceManager.h"

#include <aurora/renderer/RenderResourceHost.h>
#include <aurora/rhi/ShaderArtifact.h>
#include <common/MockRenderBackend.h>
#include <core/hash/Fnv1a.h>
#include <core/math/MathUtil.h>
#include <gtest/gtest.h>

#include <array>
#include <memory>
#include <vector>

using namespace sky;
using namespace sky::aurora;
using namespace sky::aurora::test;

TEST(FrameFeatureRegistryTest, DisableStopsBorrowersAndRetirementWaitsForTheFinalLease)
{
    FrameFeatureRegistry              registry;
    auto                              counters = std::make_shared<FeatureCounters>();
    auto                              feature  = std::make_shared<CountingFeature>(counters);
    std::weak_ptr<IFrameGraphFeature> lifetime = feature;
    FramePacket                       packet;
    packet.featureCommands.push_back(RegisterRenderFeature{{0, 1}, Name("count"), std::move(feature)});
    ASSERT_FALSE(registry.Validate(packet));
    registry.Apply(packet);
    auto borrowers = registry.Snapshot();
    packet.featureCommands.push_back(SetRenderFeatureEnabled{{0, 1}, false});
    ASSERT_FALSE(registry.Validate(packet));
    registry.Apply(packet);
    EXPECT_FALSE(borrowers.front().CanBuild());
    EXPECT_TRUE(registry.Snapshot().empty());
    packet.featureCommands.push_back(SetRenderFeatureEnabled{{0, 1}, true});
    ASSERT_FALSE(registry.Validate(packet));
    registry.Apply(packet);
    EXPECT_FALSE(borrowers.front().CanBuild());
    EXPECT_TRUE(registry.Snapshot().front().CanBuild());
    packet.featureCommands.push_back(RetireRenderFeature{{0, 1}});
    ASSERT_FALSE(registry.Validate(packet));
    registry.Apply(packet);
    EXPECT_TRUE(registry.CollectRetired().empty());
    EXPECT_FALSE(lifetime.expired());
    EXPECT_EQ(counters->retired, 0u);
    borrowers.clear();
    EXPECT_EQ(registry.CollectRetired(), (std::vector<RenderFeatureId>{{0, 1}}));
    EXPECT_TRUE(lifetime.expired());
    EXPECT_EQ(counters->retired, 1u);
    packet.featureCommands.push_back(RegisterRenderFeature{{0, 1}, Name("count"), std::make_shared<CountingFeature>(counters)});
    EXPECT_TRUE(registry.Validate(packet));
    std::get<RegisterRenderFeature>(packet.featureCommands.front()).id.generation = 2;
    EXPECT_FALSE(registry.Validate(packet));
}

TEST(FrameFeatureRegistryTest, InvalidSecondCommandDoesNotPartiallyRegisterTheFirst)
{
    FrameFeatureRegistry registry;
    FramePacket          packet;
    auto                 counters = std::make_shared<FeatureCounters>();
    packet.featureCommands.push_back(RegisterRenderFeature{{0, 1}, Name("count"), std::make_shared<CountingFeature>(counters)});
    packet.featureCommands.push_back(SetRenderFeatureEnabled{{1, 1}, false});
    EXPECT_TRUE(registry.Validate(packet));
    EXPECT_TRUE(registry.Snapshot().empty());
    packet.featureCommands.pop_back();
    EXPECT_FALSE(registry.Validate(packet));
    registry.Apply(packet);
    registry.Shutdown();
    EXPECT_EQ(registry.CollectRetired().size(), 1u);
}

TEST(ViewportMappingTest, AllTransformsUseTheSameCornersForClipAndUiCoordinates)
{
    const std::array<Vector2, 8> expected{
        {{0.2f, 0.3f}, {0.7f, 0.2f}, {0.8f, 0.7f}, {0.3f, 0.8f}, {0.8f, 0.3f}, {0.7f, 0.8f}, {0.2f, 0.7f}, {0.3f, 0.2f}}};
    for (uint32_t i = 0; i < expected.size(); ++i) {
        const ViewportMapping mapping{{80, 40}, static_cast<SurfaceTransform>(i)};
        const auto            point = mapping.ToImage({0.2f, 0.3f});
        const auto            clip  = mapping.ClipTransform() * Vector4{-0.6f, -0.4f, 0.2f, 1};
        EXPECT_NEAR(point.x, expected[i].x, 1e-6f);
        EXPECT_NEAR(point.y, expected[i].y, 1e-6f);
        EXPECT_NEAR(clip.x, point.x * 2 - 1, 1e-6f);
        EXPECT_NEAR(clip.y, point.y * 2 - 1, 1e-6f);
        EXPECT_FLOAT_EQ(clip.z, 0.2f);
        EXPECT_EQ(mapping.LogicalExtent().width, i % 2 ? 40u : 80u);
        EXPECT_EQ(mapping.LogicalExtent().height, i % 2 ? 80u : 40u);
    }
}

TEST(VertexInputResolution, ReordersBySemanticAndRejectsMissingDuplicateOrWrongNumericType)
{
    MockRenderBackend backend;
    auto              threadsVar = RenderThreadSystem::Create({.frameWorkers = 1});
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<RenderThreadSystem>>(threadsVar));
    auto &threads = *std::get<std::unique_ptr<RenderThreadSystem>>(threadsVar);
    auto  mgrVar  = RenderResourceManager::Create(backend, threads);
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<RenderResourceManager>>(mgrVar));
    auto &mgr  = *std::get<std::unique_ptr<RenderResourceManager>>(mgrVar);
    auto  host = RenderResourceHost::Create();
    mgr.SetResourceHost(host);

    BackendShaderDesc shaderDesc{};
    shaderDesc.stages.push_back(std::make_shared<ShaderStageArtifact>());
    shaderDesc.reflection.kind         = ShaderReflectionKind::PROGRAM;
    shaderDesc.reflection.complete     = true;
    shaderDesc.reflection.stages       = ShaderStageFlagBit::VS | ShaderStageFlagBit::FS;
    shaderDesc.reflection.bindingModel = ShaderBindingModel::VULKAN_DESCRIPTORS;
    shaderDesc.reflection.vertexInputs = {
        {"POSITION", 0, 0, ShaderScalarType::FLOAT, 3}, {"JOINTS", 0, 1, ShaderScalarType::UINT, 4}, {"WEIGHTS", 0, 2, ShaderScalarType::FLOAT, 4}};
    auto shRes = backend.CreateShader(shaderDesc);
    ASSERT_TRUE(std::holds_alternative<ShaderHandle>(shRes));
    const ShaderHandle shader = std::get<ShaderHandle>(shRes);

    uint32_t   seed     = 9800u;
    const auto makeMesh = [&](std::vector<RasterVertexAttribute> attrs) -> RenderMesh {
        MeshGeometryData geom;
        geom.vertexStride = 44u;
        geom.vertexCount  = 3u;
        geom.semanticMask.Set(VertexSemantic::POSITION);
        geom.bounds = AABB{Vector3{-1.f, -1.f, -1.f}, Vector3{1.f, 1.f, 1.f}};
        geom.vertexBytes.resize(geom.vertexStride * geom.vertexCount, 0u);
        geom.attributes = std::move(attrs);
        geom.indexType  = IndexType::U16;
        geom.indexBytes.resize(6u, 0u);
        MeshLodDesc lod;
        lod.indexType  = IndexType::U16;
        lod.indexCount = 3u;
        lod.subMeshes.push_back(MeshSubMeshRange{.firstIndex = 0u, .indexCount = 3u, .vertexOffset = 0, .materialSlot = 0u});
        geom.lods.push_back(std::move(lod));
        auto proxy = host->CreateMesh(std::move(geom), Uuid::CreateWithSeed(seed++), 1u);
        EXPECT_TRUE(proxy.IsValid());
        EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(mgr.ApplyResourceOps(host->DrainPendingOps())));
        return proxy;
    };

    std::vector<RasterVertexAttribute> attributes{{0, 0, 0, Format::F_RGB32, "POSITION", 0},
                                                  {1, 0, 12, Format::F_RGB32, "NORMAL", 0},
                                                  {2, 0, 24, Format::U_RGBA8, "JOINTS", 0},
                                                  {3, 0, 28, Format::F_RGBA32, "WEIGHTS", 0}};
    auto                               validMesh = makeMesh(attributes);
    const auto                         resolved  = mgr.ResolveCachedVertexInputs(validMesh.GetHandle(), shader);
    ASSERT_TRUE(std::holds_alternative<std::span<const RasterVertexAttribute>>(resolved));
    const auto inputs = std::get<std::span<const RasterVertexAttribute>>(resolved);
    ASSERT_EQ(inputs.size(), 3u);
    EXPECT_EQ(inputs[1].location, 1u);
    EXPECT_EQ(inputs[1].offset, 24u);
    EXPECT_EQ(inputs[1].format, Format::U_RGBA8);

    attributes[2].format = Format::F_RGBA32;
    auto badTypeMesh     = makeMesh(attributes);
    EXPECT_TRUE(std::holds_alternative<FrameError>(mgr.ResolveCachedVertexInputs(badTypeMesh.GetHandle(), shader)));

    attributes[2].format = Format::U_RGBA8;
    attributes.push_back(attributes[2]);
    auto dupMesh = makeMesh(attributes);
    EXPECT_TRUE(std::holds_alternative<FrameError>(mgr.ResolveCachedVertexInputs(dupMesh.GetHandle(), shader)));

    attributes.pop_back();
    attributes.pop_back();
    auto missingMesh = makeMesh(attributes);
    EXPECT_TRUE(std::holds_alternative<FrameError>(mgr.ResolveCachedVertexInputs(missingMesh.GetHandle(), shader)));

    host->Close();
    mgr.Shutdown();
    (void)backend.DestroyShader(shader);
}

TEST(MaterialVariantSelection, SelectsExactPipelineAndVertexVariant)
{
    MockRenderBackend backend;
    auto              threadsVar = RenderThreadSystem::Create({.frameWorkers = 1});
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<RenderThreadSystem>>(threadsVar));
    auto &threads = *std::get<std::unique_ptr<RenderThreadSystem>>(threadsVar);
    auto  mgrVar  = RenderResourceManager::Create(backend, threads);
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<RenderResourceManager>>(mgrVar));
    auto &mgr  = *std::get<std::unique_ptr<RenderResourceManager>>(mgrVar);
    auto  host = RenderResourceHost::Create();
    mgr.SetResourceHost(host);

    const auto makeSealedStage = [](ShaderStageFlagBit stage, const std::string &entry, const std::string &tag) -> ShaderStageArtifactPtr {
        static constexpr std::array<uint8_t, 20> kDummySpirv = {
            0x03u, 0x02u, 0x23u, 0x07u, 0x00u, 0x00u, 0x01u, 0x00u, 0x00u, 0x00u,
            0x00u, 0x00u, 0x01u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u,
        };
        ShaderStageArtifact artifact;
        artifact.data.assign(kDummySpirv.begin(), kDummySpirv.end());
        artifact.identity.sourcePath     = "test/variant-selection.slang";
        artifact.identity.sourceEntry    = entry;
        artifact.identity.nativeEntry    = entry;
        artifact.identity.stage          = stage;
        artifact.identity.sourceHash     = Fnv1a64("test/variant-selection.slang");
        artifact.identity.variantHash    = Fnv1a64(tag.c_str());
        artifact.identity.environment    = DefaultShaderEnvironment(ShaderTarget::SPIRV, CurrentShaderPlatform());
        artifact.identity.producer       = {"variant-test", "1", 1u, ShaderReflection::kProtocolVersion, 0u};
        artifact.reflection.kind         = ShaderReflectionKind::STAGE;
        artifact.reflection.stages       = stage;
        artifact.reflection.complete     = true;
        artifact.reflection.bindingModel = ShaderBindingModel::VULKAN_DESCRIPTORS;
        std::string err;
        EXPECT_TRUE(SealShaderArtifact(artifact, err)) << err;
        return std::make_shared<const ShaderStageArtifact>(std::move(artifact));
    };

    const auto makeProgram = [&](const std::string &tag) -> RenderTechniqueData {
        RenderTechniqueData program;
        program.backend  = backend.GetAPI();
        program.vertex   = makeSealedStage(ShaderStageFlagBit::VS, "VSMain", tag);
        program.fragment = makeSealedStage(ShaderStageFlagBit::FS, "FSMain", tag);
        std::string err;
        EXPECT_TRUE(MergeShaderReflections(program.vertex->reflection, program.reflection, err)) << err;
        EXPECT_TRUE(MergeShaderReflections(program.fragment->reflection, program.reflection, err)) << err;
        return program;
    };

    ShaderVariant shadow;
    shadow.entries.push_back({Name("SHADOWS"), 1});
    ShaderVariant environment;
    environment.entries.push_back({Name("IBL"), 1});

    auto matData = std::make_shared<RenderMaterialData>();
    {
        RenderMaterialTechnique tech;
        tech.tag = Name("opaque");
        tech.variants.push_back(RenderTechniqueVariantData{.program = makeProgram("v0"), .pipeline = {}, .skinned = false, .vertexMask = 1u});
        tech.variants.push_back(RenderTechniqueVariantData{.program = makeProgram("v1"), .pipeline = shadow, .skinned = false, .vertexMask = 1u});
        tech.variants.push_back(RenderTechniqueVariantData{.program = makeProgram("v2"), .pipeline = {}, .skinned = true, .vertexMask = 1u});
        matData->techniques.push_back(std::move(tech));
    }

    auto mat  = host->CreateMaterialWithData(matData, Uuid::CreateWithSeed(9901), 1u, 1u);
    auto inst = mat.CreateInstance(Uuid::CreateWithSeed(9911), 1u);
    ASSERT_TRUE(mat.IsValid() && inst.IsValid());
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(mgr.ApplyResourceOps(host->DrainPendingOps())));

    const auto *tplSlot = mgr.FindMaterialTemplateReadOnly(mat.GetHandle());
    ASSERT_NE(tplSlot, nullptr);
    ASSERT_EQ(tplSlot->variants.size(), 3u);
    const ShaderHandle sh0 = tplSlot->variants[0].shader;
    const ShaderHandle sh1 = tplSlot->variants[1].shader;
    const ShaderHandle sh2 = tplSlot->variants[2].shader;
    ASSERT_TRUE(sh0.IsValid() && sh1.IsValid() && sh2.IsValid());
    EXPECT_NE(sh0, sh1);
    EXPECT_NE(sh1, sh2);
    EXPECT_NE(sh0, sh2);

    const auto *v0 = mgr.ResolveMaterialVariant(inst.GetHandle(), Name("opaque"), 1u, false, {});
    const auto *v1 = mgr.ResolveMaterialVariant(inst.GetHandle(), Name("opaque"), 1u, false, shadow);
    const auto *v2 = mgr.ResolveMaterialVariant(inst.GetHandle(), Name("opaque"), 1u, true, {});
    ASSERT_NE(v0, nullptr);
    ASSERT_NE(v1, nullptr);
    ASSERT_NE(v2, nullptr);
    EXPECT_EQ(v0->shader, sh0);
    EXPECT_EQ(v1->shader, sh1);
    EXPECT_EQ(v2->shader, sh2);
    EXPECT_EQ(mgr.ResolveMaterialVariant(inst.GetHandle(), Name("opaque"), 1u, false, environment), nullptr);
    EXPECT_EQ(mgr.ResolveMaterialVariant(inst.GetHandle(), Name("opaque"), 1u, true, shadow), nullptr);

    auto agnosticData = std::make_shared<RenderMaterialData>();
    {
        RenderMaterialTechnique tech;
        tech.tag     = Name("opaque");
        tech.program = makeProgram("agnostic");
        agnosticData->techniques.push_back(std::move(tech));
    }
    auto agnosticMat  = host->CreateMaterialWithData(agnosticData, Uuid::CreateWithSeed(9902), 1u, 1u);
    auto agnosticInst = agnosticMat.CreateInstance(Uuid::CreateWithSeed(9912), 1u);
    ASSERT_TRUE(agnosticMat.IsValid() && agnosticInst.IsValid());
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(mgr.ApplyResourceOps(host->DrainPendingOps())));

    const auto *agnosticSlot = mgr.FindMaterialTemplateReadOnly(agnosticMat.GetHandle());
    ASSERT_NE(agnosticSlot, nullptr);
    ASSERT_EQ(agnosticSlot->variants.size(), 1u);
    const ShaderHandle sh3 = agnosticSlot->variants[0].shader;
    ASSERT_TRUE(sh3.IsValid());

    const auto *vAgnostic = mgr.ResolveMaterialVariant(agnosticInst.GetHandle(), Name("opaque"), 1u, false, environment);
    ASSERT_NE(vAgnostic, nullptr);
    EXPECT_EQ(vAgnostic->shader, sh3);
    EXPECT_EQ(mgr.ResolveMaterialVariant(MaterialInstanceResHandle{}, Name("opaque"), 1u, false, {}), nullptr);

    agnosticInst = RenderMaterialInstance{};
    agnosticMat  = RenderMaterial{};
    inst         = RenderMaterialInstance{};
    mat          = RenderMaterial{};
    host->Close();
    mgr.Shutdown();
    threads.Shutdown();
    EXPECT_EQ(backend.GetLiveResourceCounts().shaders, 0u);
    EXPECT_EQ(backend.GetLiveResourceCounts().buffers, 0u);
}
