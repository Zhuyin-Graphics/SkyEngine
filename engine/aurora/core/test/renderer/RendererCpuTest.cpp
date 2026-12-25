#include "FrameFeatureTestSupport.h"

#include "RenderThreadSystem.h"
#include "frame/ViewportMapping.h"
#include "graph/FrameFeatureRegistry.h"
#include "resource/RenderResourceManager.h"

#include <aurora/renderer/RenderResourceHost.h>
#include <common/MockRenderBackend.h>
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
    auto              threadsVar = RenderThreadSystem::Create({.frameWorkers = 1, .backgroundWorkers = 1});
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<RenderThreadSystem>>(threadsVar));
    auto                 &threads = *std::get<std::unique_ptr<RenderThreadSystem>>(threadsVar);
    SerialRetirementQueue retire;
    auto                  mgrVar = RenderResourceManager::Create(backend, threads, retire);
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

    uint64_t   serial   = 1u;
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
        EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(mgr.ApplyResourceOps(host->DrainPendingOps(), serial++)));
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
    auto              threadsVar = RenderThreadSystem::Create({.frameWorkers = 1, .backgroundWorkers = 1});
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<RenderThreadSystem>>(threadsVar));
    auto                 &threads = *std::get<std::unique_ptr<RenderThreadSystem>>(threadsVar);
    SerialRetirementQueue retire;
    auto                  mgrVar = RenderResourceManager::Create(backend, threads, retire);
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<RenderResourceManager>>(mgrVar));
    auto &mgr = *std::get<std::unique_ptr<RenderResourceManager>>(mgrVar);

    const auto makeShader = [&]() -> ShaderHandle {
        BackendShaderDesc desc{};
        desc.stages.push_back(std::make_shared<ShaderStageArtifact>());
        desc.reflection.complete = true;
        auto res                 = backend.CreateShader(desc);
        EXPECT_TRUE(std::holds_alternative<ShaderHandle>(res));
        return std::get<ShaderHandle>(res);
    };
    const ShaderHandle sh0 = makeShader();
    const ShaderHandle sh1 = makeShader();
    const ShaderHandle sh2 = makeShader();
    const ShaderHandle sh3 = makeShader();

    ShaderVariant shadow;
    shadow.entries.push_back({Name("SHADOWS"), 1});
    ShaderVariant environment;
    environment.entries.push_back({Name("IBL"), 1});

    RenderResourceHandlePool pool;
    const auto         tpl  = pool.AllocateMaterialTemplate();
    const auto         inst = pool.AllocateMaterialInstance();

    MaterialSchema schema;
    std::string    err;
    ASSERT_TRUE(BuildMaterialSchema(ShaderReflection{}, {}, schema, err)) << err;
    MaterialParamBlob emptyBlob;
    emptyBlob.layoutFingerprint = schema.set2Layout.layoutFingerprint;

    std::vector<MaterialVariantShaderEntry> variants;
    variants.push_back(MaterialVariantShaderEntry{.tag = Name("opaque"), .vertexMask = 1u, .skinned = false, .shader = sh0});
    variants.push_back(MaterialVariantShaderEntry{.tag = Name("opaque"), .vertexMask = 1u, .skinned = false, .shader = sh1, .pipeline = shadow});
    variants.push_back(MaterialVariantShaderEntry{.tag = Name("opaque"), .vertexMask = 1u, .skinned = true, .shader = sh2});

    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(mgr.RegisterMaterialTemplateLayout(
        tpl, Uuid::CreateWithSeed(9901), 1u, schema, emptyBlob, MaterialRenderState{}, {}, std::move(variants), false, true)));
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(
        mgr.ApplyMaterialInstanceBlob(inst, Uuid::CreateWithSeed(9901), 1u, tpl, emptyBlob, SceneSurfaceFacts::StaticOpaque(1u), 1u)));

    const auto *v0 = mgr.ResolveMaterialVariant(inst, Name("opaque"), 1u, false, {});
    const auto *v1 = mgr.ResolveMaterialVariant(inst, Name("opaque"), 1u, false, shadow);
    const auto *v2 = mgr.ResolveMaterialVariant(inst, Name("opaque"), 1u, true, {});
    ASSERT_NE(v0, nullptr);
    ASSERT_NE(v1, nullptr);
    ASSERT_NE(v2, nullptr);
    EXPECT_EQ(v0->shader, sh0);
    EXPECT_EQ(v1->shader, sh1);
    EXPECT_EQ(v2->shader, sh2);
    EXPECT_EQ(mgr.ResolveMaterialVariant(inst, Name("opaque"), 1u, false, environment), nullptr);
    EXPECT_EQ(mgr.ResolveMaterialVariant(inst, Name("opaque"), 1u, true, shadow), nullptr);

    const auto                 agnosticTpl  = pool.AllocateMaterialTemplate();
    const auto                 agnosticInst = pool.AllocateMaterialInstance();
    MaterialVariantShaderEntry agnosticEntry;
    agnosticEntry.tag              = Name("opaque");
    agnosticEntry.vertexMask       = 0u;
    agnosticEntry.skinned          = false;
    agnosticEntry.shader           = sh3;
    agnosticEntry.pipelineAgnostic = true;
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(mgr.RegisterMaterialTemplateLayout(
        agnosticTpl, Uuid::CreateWithSeed(9902), 1u, schema, emptyBlob, MaterialRenderState{}, {}, {agnosticEntry}, false, true)));
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(
        mgr.ApplyMaterialInstanceBlob(agnosticInst, Uuid::CreateWithSeed(9902), 1u, agnosticTpl, emptyBlob, SceneSurfaceFacts::StaticOpaque(1u), 1u)));

    const auto *vAgnostic = mgr.ResolveMaterialVariant(agnosticInst, Name("opaque"), 1u, false, environment);
    ASSERT_NE(vAgnostic, nullptr);
    EXPECT_EQ(vAgnostic->shader, sh3);
    EXPECT_EQ(mgr.ResolveMaterialVariant(MaterialInstanceResHandle{}, Name("opaque"), 1u, false, {}), nullptr);

    mgr.Shutdown();
}
