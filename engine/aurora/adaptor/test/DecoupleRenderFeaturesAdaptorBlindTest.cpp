#include "SceneAssetFixtures.h"

#include <aurora/adaptor/assets/MeshAsset.h>
#include <aurora/adaptor/renderer/AssetResourceFeeder.h>
#include <aurora/adaptor/renderer/ISceneRenderExtensionSource.h>
#include <aurora/adaptor/renderer/SceneExtensionSessionHelper.h>
#include <aurora/renderer/IRenderStageContributor.h>
#include <aurora/renderer/RenderResourceHost.h>
#include <aurora/renderer/RenderResourceProxies.h>
#include <aurora/renderer/SceneExtensionRetirementQueue.h>
#include <aurora/rhi/VertexSemantic.h>
#include <aurora/shader/ShaderFileSystem.h>
#include <core/file/FileSystem.h>
#include <core/math/Vector2.h>
#include <core/math/Vector3.h>
#include <core/util/Uuid.h>
#include <gtest/gtest.h>

#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <limits>
#include <memory>
#include <optional>
#include <span>
#include <utility>
#include <variant>
#include <vector>

using namespace sky;
using namespace sky::aurora;

namespace {

    class DummySessionContributor final : public IRenderStageContributor {
    public:
        explicit DummySessionContributor(uint32_t tagValue = 0u) : tag(tagValue) {}

        Name GetName() const override
        {
            return Name("blind.session.dummy");
        }
        RenderStageMask GetStageMask() const override
        {
            return StageBit(RenderStage::SKY_AND_MEDIUM);
        }
        std::optional<RendererError> Validate(const FrameExtensionPayload &) const override
        {
            return {};
        }
        FrameOperationResult
        OnBuildStage(RenderStage, FrameGraphBuildContext &, const SceneStageViewContext &, const FrameExtensionPayload &) override
        {
            return FrameOperationComplete{};
        }

        uint32_t tag = 0u;
    };

    // Accepts 0-arg or 1-arg factory invocation styles cleanly.
    struct DummySessionFactory {
        uint32_t *calls = nullptr;

        std::shared_ptr<DummySessionContributor> operator()() const
        {
            return Create();
        }
        std::shared_ptr<DummySessionContributor> operator()(const ShaderResources &) const
        {
            return Create();
        }
        std::shared_ptr<DummySessionContributor> operator()(const SceneExtensionSourceContext &) const
        {
            return Create();
        }

        std::shared_ptr<DummySessionContributor> Create() const
        {
            uint32_t seq = 0u;
            if (calls != nullptr) {
                seq = ++(*calls);
            }
            return std::make_shared<DummySessionContributor>(seq);
        }
    };

    std::vector<SceneExtensionRetirement> DrainRetirements()
    {
        std::vector<SceneExtensionRetirement> out;
        SceneExtensionRetirementQueue::Get()->Drain(out);
        return out;
    }

    FileSystemPtr MakeDummyFileSystem()
    {
        return new NativeFileSystem(FilePath(std::filesystem::temp_directory_path()));
    }

    struct StandardVertex {
        Vector3 pos;
        Vector3 normal;
        Vector2 uv;
    };

    struct ReorderedVertex {
        Vector2 uv;
        Vector3 pos;
        Vector3 normal;
    };

    template <typename VertexT, typename IndexT>
    std::shared_ptr<LoadedSceneTestAsset<Mesh>> MakeCustomMeshAsset(const Uuid                                 &id,
                                                                    std::span<const VertexT>                    vertices,
                                                                    std::span<const IndexT>                     indices,
                                                                    std::vector<MeshVertexAttributeData>        attributes,
                                                                    std::vector<MeshSubMeshData>                subMeshes,
                                                                    const BoundingBoxSphere                    &bounds)
    {
        auto asset = std::make_shared<LoadedSceneTestAsset<Mesh>>();
        asset->SetUuid(id);
        auto &data        = asset->Data();
        data.vertexCount  = static_cast<uint32_t>(vertices.size());
        data.vertexStride = static_cast<uint32_t>(sizeof(VertexT));
        data.vertexSize   = vertices.size() * sizeof(VertexT);
        data.vertexData.resize(data.vertexSize);
        if (data.vertexSize > 0u) {
            std::memcpy(data.vertexData.data(), vertices.data(), data.vertexSize);
        }
        data.indexCount = static_cast<uint32_t>(indices.size());
        data.indexType  = static_cast<uint32_t>(sizeof(IndexT) == 2u ? IndexType::U16 : IndexType::U32);
        data.indexSize  = indices.size() * sizeof(IndexT);
        data.indexData.resize(data.indexSize);
        if (data.indexSize > 0u) {
            std::memcpy(data.indexData.data(), indices.data(), data.indexSize);
        }
        data.attributes = std::move(attributes);
        data.subMeshes  = std::move(subMeshes);
        data.bounds     = bounds;
        return asset;
    }

    std::shared_ptr<AssetResourceFeeder> MakeSingleMeshFeeder(const std::shared_ptr<LoadedSceneTestAsset<Mesh>> &mesh,
                                                              std::shared_ptr<RenderResourceHost>               &outHost)
    {
        outHost = RenderResourceHost::Create();
        return std::make_shared<AssetResourceFeeder>(outHost, ShaderResources{}, [mesh](const Uuid &id) -> AssetPtr {
            if (mesh && id == mesh->GetUuid()) {
                return mesh;
            }
            return {};
        });
    }

} // namespace

// ---------------------------------------------------------------------------
// 1. SceneExtensionSessionHelper<FeatureType>
// ---------------------------------------------------------------------------

TEST(DecoupleSessionHelperBlindTest, RejectsInvalidFeatureIdSceneAndHostEpoch)
{
    (void)DrainRetirements();
    uint32_t            factoryCalls = 0u;
    DummySessionFactory factory{&factoryCalls};
    auto                sfs = std::make_shared<ShaderFileSystem>();

    SceneExtensionSourceContext ctx;
    ctx.scene           = RenderFeatureId{0u, 1u};
    ctx.hostEpoch       = 1u;
    ctx.shaders.mode    = ShaderResourceMode::DEVELOPMENT;
    ctx.shaders.sources = sfs;

    // Invalid featureId -> NOT_READY.
    {
        SceneExtensionSessionHelper<DummySessionContributor> helper(RenderFeatureId{});
        const auto                                           res = helper.BeginAppend(ctx, factory);
        ASSERT_TRUE(std::holds_alternative<RendererError>(res));
        EXPECT_EQ(std::get<RendererError>(res).code, RendererErrorCode::NOT_READY);
        EXPECT_EQ(factoryCalls, 0u);
    }

    // Invalid scene -> NOT_READY.
    {
        SceneExtensionSessionHelper<DummySessionContributor> helper(RenderFeatureId{20u, 1u});
        SceneExtensionSourceContext                          badScene = ctx;
        badScene.scene                                                = RenderFeatureId{};
        const auto                                           res      = helper.BeginAppend(badScene, factory);
        ASSERT_TRUE(std::holds_alternative<RendererError>(res));
        EXPECT_EQ(std::get<RendererError>(res).code, RendererErrorCode::NOT_READY);
        EXPECT_EQ(factoryCalls, 0u);
    }

    // Zero hostEpoch -> NOT_READY.
    {
        SceneExtensionSessionHelper<DummySessionContributor> helper(RenderFeatureId{20u, 1u});
        SceneExtensionSourceContext                          badEpoch = ctx;
        badEpoch.hostEpoch                                            = 0u;
        const auto                                           res      = helper.BeginAppend(badEpoch, factory);
        ASSERT_TRUE(std::holds_alternative<RendererError>(res));
        EXPECT_EQ(std::get<RendererError>(res).code, RendererErrorCode::NOT_READY);
        EXPECT_EQ(factoryCalls, 0u);
    }
}

TEST(DecoupleSessionHelperBlindTest, RejectsInvalidShaderModeAndMissingProviders)
{
    (void)DrainRetirements();
    uint32_t                                             factoryCalls = 0u;
    DummySessionFactory                                  factory{&factoryCalls};
    SceneExtensionSessionHelper<DummySessionContributor> helper(RenderFeatureId{21u, 1u});

    SceneExtensionSourceContext ctx;
    ctx.scene     = RenderFeatureId{0u, 1u};
    ctx.hostEpoch = 1u;

    // ShaderResourceMode::END -> INVALID_ARGUMENT.
    {
        SceneExtensionSourceContext bad = ctx;
        bad.shaders.mode                = ShaderResourceMode::END;
        const auto res                  = helper.BeginAppend(bad, factory);
        ASSERT_TRUE(std::holds_alternative<RendererError>(res));
        EXPECT_EQ(std::get<RendererError>(res).code, RendererErrorCode::INVALID_ARGUMENT);
        EXPECT_EQ(factoryCalls, 0u);
    }

    // DEVELOPMENT with null sources -> NOT_READY.
    {
        SceneExtensionSourceContext bad = ctx;
        bad.shaders.mode                = ShaderResourceMode::DEVELOPMENT;
        bad.shaders.sources             = nullptr;
        const auto res                  = helper.BeginAppend(bad, factory);
        ASSERT_TRUE(std::holds_alternative<RendererError>(res));
        EXPECT_EQ(std::get<RendererError>(res).code, RendererErrorCode::NOT_READY);
        EXPECT_EQ(factoryCalls, 0u);
    }

    // PRODUCTS with null products -> NOT_READY.
    {
        SceneExtensionSourceContext bad = ctx;
        bad.shaders.mode                = ShaderResourceMode::PRODUCTS;
        bad.shaders.products            = nullptr;
        const auto res                  = helper.BeginAppend(bad, factory);
        ASSERT_TRUE(std::holds_alternative<RendererError>(res));
        EXPECT_EQ(std::get<RendererError>(res).code, RendererErrorCode::NOT_READY);
        EXPECT_EQ(factoryCalls, 0u);
    }

    // PRODUCTS with valid products FileSystemPtr -> succeeds.
    {
        SceneExtensionSourceContext ok = ctx;
        ok.shaders.mode                = ShaderResourceMode::PRODUCTS;
        ok.shaders.products            = MakeDummyFileSystem();
        const auto res                 = helper.BeginAppend(ok, factory);
        ASSERT_TRUE(std::holds_alternative<SceneExtensionSessionHelper<DummySessionContributor>::Session>(res));
        const auto &session = std::get<SceneExtensionSessionHelper<DummySessionContributor>::Session>(res);
        EXPECT_TRUE(session.isNewSession);
        ASSERT_NE(session.feature, nullptr);
        EXPECT_EQ(factoryCalls, 1u);
    }
}

TEST(DecoupleSessionHelperBlindTest, AtomicBeginAppendRollbackCommitAndSteadyStateNoOp)
{
    (void)DrainRetirements();
    constexpr RenderFeatureId                            kFeatureId{22u, 1u};
    constexpr RenderFeatureId                            kSceneId{0u, 1u};
    SceneExtensionSessionHelper<DummySessionContributor> helper(kFeatureId);
    uint32_t                                             factoryCalls = 0u;
    DummySessionFactory                                  factory{&factoryCalls};
    auto                                                 sfs = std::make_shared<ShaderFileSystem>();

    SceneExtensionSourceContext ctx;
    ctx.scene           = kSceneId;
    ctx.hostEpoch       = 5u;
    ctx.shaders.mode    = ShaderResourceMode::DEVELOPMENT;
    ctx.shaders.sources = sfs;

    // First BeginAppend without Commit must NOT mutate helper state.
    const auto attempt1 = helper.BeginAppend(ctx, factory);
    ASSERT_TRUE(std::holds_alternative<SceneExtensionSessionHelper<DummySessionContributor>::Session>(attempt1));
    EXPECT_TRUE(std::get<SceneExtensionSessionHelper<DummySessionContributor>::Session>(attempt1).isNewSession);
    EXPECT_EQ(factoryCalls, 1u);
    EXPECT_FALSE(helper.GetRegisteredScene().IsValid());
    EXPECT_EQ(helper.GetHostEpoch(), 0u);
    EXPECT_EQ(helper.GetFeature(), nullptr);

    // Caller aborted before Commit -> retry still sees isNewSession == true.
    const auto attempt2 = helper.BeginAppend(ctx, factory);
    ASSERT_TRUE(std::holds_alternative<SceneExtensionSessionHelper<DummySessionContributor>::Session>(attempt2));
    const auto &session2 = std::get<SceneExtensionSessionHelper<DummySessionContributor>::Session>(attempt2);
    EXPECT_TRUE(session2.isNewSession);
    ASSERT_NE(session2.feature, nullptr);
    EXPECT_EQ(factoryCalls, 2u);

    // Commit emits exactly one RegisterSceneExtension command and updates state.
    FramePacket packet1;
    helper.Commit(packet1, ctx, session2);
    ASSERT_EQ(packet1.featureCommands.size(), 1u);
    ASSERT_TRUE(std::holds_alternative<RegisterSceneExtension>(packet1.featureCommands[0]));
    const auto &reg = std::get<RegisterSceneExtension>(packet1.featureCommands[0]);
    EXPECT_EQ(reg.id, kFeatureId);
    EXPECT_EQ(reg.scene, kSceneId);
    EXPECT_EQ(reg.extension, session2.feature);

    EXPECT_EQ(helper.GetFeatureId(), kFeatureId);
    EXPECT_EQ(helper.GetRegisteredScene(), kSceneId);
    EXPECT_EQ(helper.GetHostEpoch(), 5u);
    EXPECT_EQ(helper.GetFeature(), session2.feature);
    EXPECT_EQ(helper.GetShaders().mode, ShaderResourceMode::DEVELOPMENT);
    EXPECT_EQ(helper.GetShaders().sources, sfs);

    // Steady-state frame reuses existing session without calling factory or emitting commands.
    const auto steady = helper.BeginAppend(ctx, factory);
    ASSERT_TRUE(std::holds_alternative<SceneExtensionSessionHelper<DummySessionContributor>::Session>(steady));
    const auto &steadySession = std::get<SceneExtensionSessionHelper<DummySessionContributor>::Session>(steady);
    EXPECT_FALSE(steadySession.isNewSession);
    EXPECT_EQ(steadySession.feature, session2.feature);
    EXPECT_EQ(factoryCalls, 2u);

    FramePacket packet2;
    helper.Commit(packet2, ctx, steadySession);
    EXPECT_TRUE(packet2.featureCommands.empty());

    helper.RequestRetire();
    (void)DrainRetirements();
}

TEST(DecoupleSessionHelperBlindTest, RejectsMidSessionShaderChangesWithoutMutatingSession)
{
    (void)DrainRetirements();
    SceneExtensionSessionHelper<DummySessionContributor> helper(RenderFeatureId{23u, 1u});
    uint32_t                                             factoryCalls = 0u;
    DummySessionFactory                                  factory{&factoryCalls};
    auto                                                 sfsA = std::make_shared<ShaderFileSystem>();
    auto                                                 sfsB = std::make_shared<ShaderFileSystem>();
    FileSystemPtr                                        fsA  = MakeDummyFileSystem();

    SceneExtensionSourceContext ctx;
    ctx.scene           = RenderFeatureId{0u, 1u};
    ctx.hostEpoch       = 10u;
    ctx.shaders.mode    = ShaderResourceMode::DEVELOPMENT;
    ctx.shaders.sources = sfsA;

    const auto initRes = helper.BeginAppend(ctx, factory);
    ASSERT_TRUE(std::holds_alternative<SceneExtensionSessionHelper<DummySessionContributor>::Session>(initRes));
    const auto &initSession = std::get<SceneExtensionSessionHelper<DummySessionContributor>::Session>(initRes);
    FramePacket packet;
    helper.Commit(packet, ctx, initSession);
    const auto originalFeature = helper.GetFeature();

    // Mutating shaders.mode mid-session -> INVALID_ARGUMENT.
    {
        SceneExtensionSourceContext bad = ctx;
        bad.shaders.mode                = ShaderResourceMode::PRODUCTS;
        bad.shaders.products            = fsA;
        const auto res                  = helper.BeginAppend(bad, factory);
        ASSERT_TRUE(std::holds_alternative<RendererError>(res));
        EXPECT_EQ(std::get<RendererError>(res).code, RendererErrorCode::INVALID_ARGUMENT);
    }

    // Mutating shaders.sources pointer mid-session -> INVALID_ARGUMENT.
    {
        SceneExtensionSourceContext bad = ctx;
        bad.shaders.sources             = sfsB;
        const auto res                  = helper.BeginAppend(bad, factory);
        ASSERT_TRUE(std::holds_alternative<RendererError>(res));
        EXPECT_EQ(std::get<RendererError>(res).code, RendererErrorCode::INVALID_ARGUMENT);
    }

    // Mutating shaders.products pointer mid-session -> INVALID_ARGUMENT.
    {
        SceneExtensionSourceContext bad = ctx;
        bad.shaders.products            = fsA;
        const auto res                  = helper.BeginAppend(bad, factory);
        ASSERT_TRUE(std::holds_alternative<RendererError>(res));
        EXPECT_EQ(std::get<RendererError>(res).code, RendererErrorCode::INVALID_ARGUMENT);
    }

    // Active session remains completely intact and usable.
    EXPECT_EQ(helper.GetFeature(), originalFeature);
    EXPECT_EQ(helper.GetShaders().mode, ShaderResourceMode::DEVELOPMENT);
    EXPECT_EQ(helper.GetShaders().sources, sfsA);
    EXPECT_EQ(helper.GetShaders().products.Get(), nullptr);

    const auto okRes = helper.BeginAppend(ctx, factory);
    ASSERT_TRUE(std::holds_alternative<SceneExtensionSessionHelper<DummySessionContributor>::Session>(okRes));
    EXPECT_FALSE(std::get<SceneExtensionSessionHelper<DummySessionContributor>::Session>(okRes).isNewSession);
    EXPECT_EQ(factoryCalls, 1u);

    helper.RequestRetire();
    (void)DrainRetirements();
}

TEST(DecoupleSessionHelperBlindTest, NewEpochOrSceneStartsFreshSessionAndRetireEnqueuesOnce)
{
    (void)DrainRetirements();
    constexpr RenderFeatureId                            kFeatureId{24u, 1u};
    constexpr RenderFeatureId                            kScene1{0u, 1u};
    constexpr RenderFeatureId                            kScene2{1u, 1u};
    SceneExtensionSessionHelper<DummySessionContributor> helper(kFeatureId);
    uint32_t                                             factoryCalls = 0u;
    DummySessionFactory                                  factory{&factoryCalls};
    auto                                                 sfsA = std::make_shared<ShaderFileSystem>();
    auto                                                 sfsB = std::make_shared<ShaderFileSystem>();

    // RequestRetire before registration is a safe no-op.
    helper.RequestRetire();
    EXPECT_TRUE(DrainRetirements().empty());

    SceneExtensionSourceContext ctx;
    ctx.scene           = kScene1;
    ctx.hostEpoch       = 1u;
    ctx.shaders.mode    = ShaderResourceMode::DEVELOPMENT;
    ctx.shaders.sources = sfsA;

    const auto s1 = helper.BeginAppend(ctx, factory);
    ASSERT_TRUE(std::holds_alternative<SceneExtensionSessionHelper<DummySessionContributor>::Session>(s1));
    FramePacket p1;
    helper.Commit(p1, ctx, std::get<SceneExtensionSessionHelper<DummySessionContributor>::Session>(s1));
    const auto feature1 = helper.GetFeature();
    EXPECT_EQ(p1.featureCommands.size(), 1u);

    // New hostEpoch permits new shaders and emits a fresh RegisterSceneExtension.
    ctx.hostEpoch       = 2u;
    ctx.shaders.sources = sfsB;
    const auto s2       = helper.BeginAppend(ctx, factory);
    ASSERT_TRUE(std::holds_alternative<SceneExtensionSessionHelper<DummySessionContributor>::Session>(s2));
    const auto &sess2 = std::get<SceneExtensionSessionHelper<DummySessionContributor>::Session>(s2);
    EXPECT_TRUE(sess2.isNewSession);
    EXPECT_NE(sess2.feature, feature1);
    FramePacket p2;
    helper.Commit(p2, ctx, sess2);
    ASSERT_EQ(p2.featureCommands.size(), 1u);
    EXPECT_EQ(helper.GetHostEpoch(), 2u);
    EXPECT_EQ(helper.GetShaders().sources, sfsB);

    // New scene on same hostEpoch starts a fresh session.
    ctx.scene     = kScene2;
    const auto s3 = helper.BeginAppend(ctx, factory);
    ASSERT_TRUE(std::holds_alternative<SceneExtensionSessionHelper<DummySessionContributor>::Session>(s3));
    const auto &sess3 = std::get<SceneExtensionSessionHelper<DummySessionContributor>::Session>(s3);
    EXPECT_TRUE(sess3.isNewSession);
    EXPECT_NE(sess3.feature, sess2.feature);
    FramePacket p3;
    helper.Commit(p3, ctx, sess3);
    ASSERT_EQ(p3.featureCommands.size(), 1u);
    EXPECT_EQ(std::get<RegisterSceneExtension>(p3.featureCommands[0]).scene, kScene2);

    // RequestRetire enqueues (featureId, kScene2) once and resets helper state.
    helper.RequestRetire();
    const auto drained = DrainRetirements();
    ASSERT_EQ(drained.size(), 1u);
    EXPECT_EQ(drained[0].extension, kFeatureId);
    EXPECT_EQ(drained[0].scene, kScene2);
    EXPECT_FALSE(helper.GetRegisteredScene().IsValid());
    EXPECT_EQ(helper.GetHostEpoch(), 0u);
    EXPECT_EQ(helper.GetFeature(), nullptr);

    // Second RequestRetire is a safe no-op.
    helper.RequestRetire();
    EXPECT_TRUE(DrainRetirements().empty());

    // Subsequent BeginAppend starts fresh cleanly.
    const auto s4 = helper.BeginAppend(ctx, factory);
    ASSERT_TRUE(std::holds_alternative<SceneExtensionSessionHelper<DummySessionContributor>::Session>(s4));
    EXPECT_TRUE(std::get<SceneExtensionSessionHelper<DummySessionContributor>::Session>(s4).isNewSession);
}

// ---------------------------------------------------------------------------
// 2. AssetResourceFeeder CpuPickableGeometry normals and UVs
// ---------------------------------------------------------------------------

TEST(DecoupleCpuGeometryBlindTest, FullPositionNormalUvU16PopulatesExactChannels)
{
    const Uuid                           meshId = Uuid::Create();
    const std::array<StandardVertex, 4>  verts  = {{
        {{0.f, 0.f, 0.f}, {0.f, 1.f, 0.f}, {0.f, 0.f}},
        {{4.f, 0.f, 0.f}, {0.f, 0.8f, 0.6f}, {1.f, 0.f}},
        {{4.f, 2.f, 3.f}, {0.6f, 0.8f, 0.f}, {1.f, 0.5f}},
        {{0.f, 2.f, 3.f}, {0.f, 0.f, 1.f}, {0.25f, 0.75f}},
    }};
    const std::array<uint16_t, 6>        indices = {{0u, 1u, 2u, 0u, 2u, 3u}};
    std::vector<MeshVertexAttributeData> attrs   = {
        {.semantic = static_cast<uint8_t>(VertexSemantic::POSITION), .semanticIndex = 0u, .reserved = 0u, .format = static_cast<uint32_t>(Format::F_RGB32), .offset = 0u},
        {.semantic = static_cast<uint8_t>(VertexSemantic::NORMAL),   .semanticIndex = 0u, .reserved = 0u, .format = static_cast<uint32_t>(Format::F_RGB32), .offset = 12u},
        {.semantic = static_cast<uint8_t>(VertexSemantic::UV1),      .semanticIndex = 0u, .reserved = 0u, .format = static_cast<uint32_t>(Format::F_RG32),  .offset = 24u},
    };
    std::vector<MeshSubMeshData> subMeshes = {
        {.indexOffset = 0u, .indexCount = 3u, .materialIndex = 0u},
        {.indexOffset = 3u, .indexCount = 3u, .materialIndex = 1u},
    };
    const BoundingBoxSphere bounds{{2.f, 1.f, 1.5f}, {2.f, 1.f, 1.5f}};

    auto mesh = MakeCustomMeshAsset<StandardVertex, uint16_t>(meshId, verts, indices, std::move(attrs), std::move(subMeshes), bounds);
    std::shared_ptr<RenderResourceHost> host;
    auto                                feeder = MakeSingleMeshFeeder(mesh, host);

    ISceneResourceSource &source = *feeder;
    const auto            res    = source.ResolveMeshGeometry(meshId, RendererInfo{.backend = API::VULKAN});
    ASSERT_TRUE(std::holds_alternative<SceneMeshGeometryHandle>(res));
    auto handle = std::get<SceneMeshGeometryHandle>(res);
    ASSERT_TRUE(handle.mesh.IsValid());

    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(handle.mesh.SubscribeCpuGeometry()));
    const auto cpu = handle.mesh.GetCpuGeometry();
    ASSERT_NE(cpu, nullptr);

    ASSERT_EQ(cpu->positions.size(), 4u);
    ASSERT_EQ(cpu->normals.size(), 4u);
    ASSERT_EQ(cpu->uvs.size(), 4u);
    ASSERT_EQ(cpu->indices.size(), 6u);
    ASSERT_EQ(cpu->subMeshes.size(), 2u);

    for (size_t i = 0u; i < verts.size(); ++i) {
        EXPECT_FLOAT_EQ(cpu->positions[i].x, verts[i].pos.x);
        EXPECT_FLOAT_EQ(cpu->positions[i].y, verts[i].pos.y);
        EXPECT_FLOAT_EQ(cpu->positions[i].z, verts[i].pos.z);
        EXPECT_FLOAT_EQ(cpu->normals[i].x, verts[i].normal.x);
        EXPECT_FLOAT_EQ(cpu->normals[i].y, verts[i].normal.y);
        EXPECT_FLOAT_EQ(cpu->normals[i].z, verts[i].normal.z);
        EXPECT_FLOAT_EQ(cpu->uvs[i].x, verts[i].uv.x);
        EXPECT_FLOAT_EQ(cpu->uvs[i].y, verts[i].uv.y);
    }
    for (size_t i = 0u; i < indices.size(); ++i) {
        EXPECT_EQ(cpu->indices[i], static_cast<uint32_t>(indices[i]));
    }
    EXPECT_EQ(cpu->subMeshes[0].firstIndex, 0u);
    EXPECT_EQ(cpu->subMeshes[0].indexCount, 3u);
    EXPECT_EQ(cpu->subMeshes[1].firstIndex, 3u);
    EXPECT_EQ(cpu->subMeshes[1].indexCount, 3u);
    EXPECT_FLOAT_EQ(cpu->bounds.min.x, 0.f);
    EXPECT_FLOAT_EQ(cpu->bounds.max.x, 4.f);
    EXPECT_FLOAT_EQ(cpu->bounds.max.z, 3.f);

    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(handle.mesh.UnsubscribeCpuGeometry()));
    EXPECT_EQ(host->GetCpuGeometrySubscriberCount(handle.mesh.GetHandle()), 0u);
}

TEST(DecoupleCpuGeometryBlindTest, ReorderedOffsetsAndU32IndicesPopulateExactChannels)
{
    const Uuid                           meshId = Uuid::Create();
    const std::array<ReorderedVertex, 4> verts  = {{
        {{0.1f, 0.2f}, {-1.f, 0.f, -2.f}, {1.f, 0.f, 0.f}},
        {{0.3f, 0.4f}, { 1.f, 0.f, -2.f}, {0.f, 1.f, 0.f}},
        {{0.5f, 0.6f}, { 1.f, 5.f,  2.f}, {0.f, 0.f, 1.f}},
        {{0.7f, 0.8f}, {-1.f, 5.f,  2.f}, {0.f, -1.f, 0.f}},
    }};
    const std::array<uint32_t, 6>        indices = {{0u, 1u, 2u, 2u, 3u, 0u}};
    std::vector<MeshVertexAttributeData> attrs   = {
        {.semantic = static_cast<uint8_t>(VertexSemantic::UV1),      .semanticIndex = 0u, .reserved = 0u, .format = static_cast<uint32_t>(Format::F_RG32),  .offset = 0u},
        {.semantic = static_cast<uint8_t>(VertexSemantic::POSITION), .semanticIndex = 0u, .reserved = 0u, .format = static_cast<uint32_t>(Format::F_RGB32), .offset = 8u},
        {.semantic = static_cast<uint8_t>(VertexSemantic::NORMAL),   .semanticIndex = 0u, .reserved = 0u, .format = static_cast<uint32_t>(Format::F_RGB32), .offset = 20u},
    };
    std::vector<MeshSubMeshData> subMeshes = {{.indexOffset = 0u, .indexCount = 6u, .materialIndex = 0u}};
    const BoundingBoxSphere      bounds{{0.f, 2.5f, 0.f}, {1.f, 2.5f, 2.f}};

    auto mesh = MakeCustomMeshAsset<ReorderedVertex, uint32_t>(meshId, verts, indices, std::move(attrs), std::move(subMeshes), bounds);
    std::shared_ptr<RenderResourceHost> host;
    auto                                feeder = MakeSingleMeshFeeder(mesh, host);

    const auto res = feeder->ResolveMeshGeometry(meshId, RendererInfo{.backend = API::VULKAN});
    ASSERT_TRUE(std::holds_alternative<SceneMeshGeometryHandle>(res));
    auto handle = std::get<SceneMeshGeometryHandle>(res);
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(handle.mesh.SubscribeCpuGeometry()));
    const auto cpu = handle.mesh.GetCpuGeometry();
    ASSERT_NE(cpu, nullptr);

    ASSERT_EQ(cpu->positions.size(), 4u);
    ASSERT_EQ(cpu->normals.size(), 4u);
    ASSERT_EQ(cpu->uvs.size(), 4u);
    ASSERT_EQ(cpu->indices.size(), 6u);
    for (size_t i = 0u; i < verts.size(); ++i) {
        EXPECT_FLOAT_EQ(cpu->positions[i].x, verts[i].pos.x);
        EXPECT_FLOAT_EQ(cpu->positions[i].y, verts[i].pos.y);
        EXPECT_FLOAT_EQ(cpu->positions[i].z, verts[i].pos.z);
        EXPECT_FLOAT_EQ(cpu->normals[i].x, verts[i].normal.x);
        EXPECT_FLOAT_EQ(cpu->normals[i].y, verts[i].normal.y);
        EXPECT_FLOAT_EQ(cpu->normals[i].z, verts[i].normal.z);
        EXPECT_FLOAT_EQ(cpu->uvs[i].x, verts[i].uv.x);
        EXPECT_FLOAT_EQ(cpu->uvs[i].y, verts[i].uv.y);
    }
    for (size_t i = 0u; i < indices.size(); ++i) {
        EXPECT_EQ(cpu->indices[i], indices[i]);
    }
}

TEST(DecoupleCpuGeometryBlindTest, PositionOnlyAndSingleOptionalChannelKeepMissingChannelsEmpty)
{
    // Position-only mesh leaves both normals and uvs empty.
    {
        auto mesh = std::make_shared<LoadedSceneTestAsset<Mesh>>();
        mesh->SetUuid(Uuid::Create());
        mesh->Data() = ScenePrimitiveMesh(ScenePrimitive::PLANE);

        std::shared_ptr<RenderResourceHost> host;
        auto                                feeder = MakeSingleMeshFeeder(mesh, host);
        const auto                          res    = feeder->ResolveMeshGeometry(mesh->GetUuid(), RendererInfo{.backend = API::VULKAN});
        ASSERT_TRUE(std::holds_alternative<SceneMeshGeometryHandle>(res));
        auto handle = std::get<SceneMeshGeometryHandle>(res);
        ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(handle.mesh.SubscribeCpuGeometry()));
        const auto cpu = handle.mesh.GetCpuGeometry();
        ASSERT_NE(cpu, nullptr);
        EXPECT_EQ(cpu->positions.size(), 4u);
        EXPECT_EQ(cpu->indices.size(), 6u);
        EXPECT_TRUE(cpu->normals.empty());
        EXPECT_TRUE(cpu->uvs.empty());
    }

    // Position + Normal only -> normals populated, uvs empty.
    {
        struct PosNorm {
            Vector3 pos;
            Vector3 normal;
        };
        const std::array<PosNorm, 3>         verts   = {{{{0.f, 0.f, 0.f}, {0.f, 1.f, 0.f}}, {{1.f, 0.f, 0.f}, {0.f, 1.f, 0.f}}, {{0.f, 0.f, 1.f}, {0.f, 1.f, 0.f}}}};
        const std::array<uint16_t, 3>        indices = {{0u, 1u, 2u}};
        std::vector<MeshVertexAttributeData> attrs   = {
            {.semantic = static_cast<uint8_t>(VertexSemantic::POSITION), .semanticIndex = 0u, .reserved = 0u, .format = static_cast<uint32_t>(Format::F_RGB32), .offset = 0u},
            {.semantic = static_cast<uint8_t>(VertexSemantic::NORMAL),   .semanticIndex = 0u, .reserved = 0u, .format = static_cast<uint32_t>(Format::F_RGB32), .offset = 12u},
        };
        auto mesh = MakeCustomMeshAsset<PosNorm, uint16_t>(
            Uuid::Create(), verts, indices, std::move(attrs), {{.indexOffset = 0u, .indexCount = 3u, .materialIndex = 0u}}, {{0.5f, 0.f, 0.5f}, {0.5f, 0.f, 0.5f}});
        std::shared_ptr<RenderResourceHost> host;
        auto                                feeder = MakeSingleMeshFeeder(mesh, host);
        const auto                          res    = feeder->ResolveMeshGeometry(mesh->GetUuid(), RendererInfo{.backend = API::VULKAN});
        ASSERT_TRUE(std::holds_alternative<SceneMeshGeometryHandle>(res));
        auto handle = std::get<SceneMeshGeometryHandle>(res);
        ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(handle.mesh.SubscribeCpuGeometry()));
        const auto cpu = handle.mesh.GetCpuGeometry();
        ASSERT_NE(cpu, nullptr);
        EXPECT_EQ(cpu->positions.size(), 3u);
        EXPECT_EQ(cpu->normals.size(), 3u);
        EXPECT_TRUE(cpu->uvs.empty());
    }

    // Position + UV1 only -> uvs populated, normals empty.
    {
        struct PosUv {
            Vector3 pos;
            Vector2 uv;
        };
        const std::array<PosUv, 3>           verts   = {{{{0.f, 0.f, 0.f}, {0.f, 0.f}}, {{1.f, 0.f, 0.f}, {1.f, 0.f}}, {{0.f, 0.f, 1.f}, {0.f, 1.f}}}};
        const std::array<uint16_t, 3>        indices = {{0u, 1u, 2u}};
        std::vector<MeshVertexAttributeData> attrs   = {
            {.semantic = static_cast<uint8_t>(VertexSemantic::POSITION), .semanticIndex = 0u, .reserved = 0u, .format = static_cast<uint32_t>(Format::F_RGB32), .offset = 0u},
            {.semantic = static_cast<uint8_t>(VertexSemantic::UV1),      .semanticIndex = 0u, .reserved = 0u, .format = static_cast<uint32_t>(Format::F_RG32),  .offset = 12u},
        };
        auto mesh = MakeCustomMeshAsset<PosUv, uint16_t>(
            Uuid::Create(), verts, indices, std::move(attrs), {{.indexOffset = 0u, .indexCount = 3u, .materialIndex = 0u}}, {{0.5f, 0.f, 0.5f}, {0.5f, 0.f, 0.5f}});
        std::shared_ptr<RenderResourceHost> host;
        auto                                feeder = MakeSingleMeshFeeder(mesh, host);
        const auto                          res    = feeder->ResolveMeshGeometry(mesh->GetUuid(), RendererInfo{.backend = API::VULKAN});
        ASSERT_TRUE(std::holds_alternative<SceneMeshGeometryHandle>(res));
        auto handle = std::get<SceneMeshGeometryHandle>(res);
        ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(handle.mesh.SubscribeCpuGeometry()));
        const auto cpu = handle.mesh.GetCpuGeometry();
        ASSERT_NE(cpu, nullptr);
        EXPECT_EQ(cpu->positions.size(), 3u);
        EXPECT_TRUE(cpu->normals.empty());
        EXPECT_EQ(cpu->uvs.size(), 3u);
    }
}

TEST(DecoupleCpuGeometryBlindTest, NonFiniteNormalUvAndOutOfStrideAttributeHandledSafely)
{
    const float nan = std::numeric_limits<float>::quiet_NaN();
    const float inf = std::numeric_limits<float>::infinity();

    // Non-finite normal and UV values must never leak NaN/Inf into populated channels.
    {
        const std::array<StandardVertex, 3> verts = {{
            {{0.f, 0.f, 0.f}, {0.f, 1.f, 0.f}, {0.f, 0.f}},
            {{2.f, 0.f, 0.f}, {nan, 1.f, 0.f}, {1.f, inf}},
            {{0.f, 0.f, 2.f}, {0.f, 1.f, 0.f}, {0.f, 1.f}},
        }};
        const std::array<uint16_t, 3>        indices = {{0u, 1u, 2u}};
        std::vector<MeshVertexAttributeData> attrs   = {
            {.semantic = static_cast<uint8_t>(VertexSemantic::POSITION), .semanticIndex = 0u, .reserved = 0u, .format = static_cast<uint32_t>(Format::F_RGB32), .offset = 0u},
            {.semantic = static_cast<uint8_t>(VertexSemantic::NORMAL),   .semanticIndex = 0u, .reserved = 0u, .format = static_cast<uint32_t>(Format::F_RGB32), .offset = 12u},
            {.semantic = static_cast<uint8_t>(VertexSemantic::UV1),      .semanticIndex = 0u, .reserved = 0u, .format = static_cast<uint32_t>(Format::F_RG32),  .offset = 24u},
        };
        auto mesh = MakeCustomMeshAsset<StandardVertex, uint16_t>(
            Uuid::Create(), verts, indices, std::move(attrs), {{.indexOffset = 0u, .indexCount = 3u, .materialIndex = 0u}}, {{1.f, 0.f, 1.f}, {1.f, 0.f, 1.f}});
        std::shared_ptr<RenderResourceHost> host;
        auto                                feeder = MakeSingleMeshFeeder(mesh, host);
        const auto                          res    = feeder->ResolveMeshGeometry(mesh->GetUuid(), RendererInfo{.backend = API::VULKAN});
        if (const auto *ready = std::get_if<SceneMeshGeometryHandle>(&res)) {
            auto handle = *ready;
            ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(handle.mesh.SubscribeCpuGeometry()));
            if (const auto cpu = handle.mesh.GetCpuGeometry()) {
                EXPECT_EQ(cpu->positions.size(), 3u);
                for (const auto &n : cpu->normals) {
                    EXPECT_TRUE(std::isfinite(n.x) && std::isfinite(n.y) && std::isfinite(n.z));
                }
                for (const auto &uv : cpu->uvs) {
                    EXPECT_TRUE(std::isfinite(uv.x) && std::isfinite(uv.y));
                }
            }
        }
    }

    // Out-of-stride NORMAL attribute must not read out-of-bounds or crash.
    {
        const std::array<Vector3, 3>         verts   = {{{0.f, 0.f, 0.f}, {1.f, 0.f, 0.f}, {0.f, 0.f, 1.f}}};
        const std::array<uint16_t, 3>        indices = {{0u, 1u, 2u}};
        std::vector<MeshVertexAttributeData> attrs   = {
            {.semantic = static_cast<uint8_t>(VertexSemantic::POSITION), .semanticIndex = 0u, .reserved = 0u, .format = static_cast<uint32_t>(Format::F_RGB32), .offset = 0u},
            {.semantic = static_cast<uint8_t>(VertexSemantic::NORMAL),   .semanticIndex = 0u, .reserved = 0u, .format = static_cast<uint32_t>(Format::F_RGB32), .offset = 8u},
        };
        auto mesh = MakeCustomMeshAsset<Vector3, uint16_t>(
            Uuid::Create(), verts, indices, std::move(attrs), {{.indexOffset = 0u, .indexCount = 3u, .materialIndex = 0u}}, {{0.5f, 0.f, 0.5f}, {0.5f, 0.f, 0.5f}});
        std::shared_ptr<RenderResourceHost> host;
        auto                                feeder = MakeSingleMeshFeeder(mesh, host);
        const auto                          res    = feeder->ResolveMeshGeometry(mesh->GetUuid(), RendererInfo{.backend = API::VULKAN});
        if (const auto *ready = std::get_if<SceneMeshGeometryHandle>(&res)) {
            auto handle = *ready;
            ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(handle.mesh.SubscribeCpuGeometry()));
            if (const auto cpu = handle.mesh.GetCpuGeometry()) {
                EXPECT_TRUE(cpu->normals.empty());
            }
        }
    }
}
