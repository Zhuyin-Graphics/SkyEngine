// Stage 4 blind tests for Particle zero-copy shared_ptr<const vector<Vector4>> mesh vertices,
// mesh-only ResolveMeshGeometry resolution (zero ResolveMesh calls), frame-1 newSession survival,
// and UnsubscribeCpuGeometry cleanup.

#include <aurora/adaptor/renderer/ISceneRenderExtensionSource.h>
#include <aurora/renderer/RenderContributorRegistry.h>
#include <aurora/renderer/RenderResourceHost.h>
#include <aurora/renderer/RenderResourceProxies.h>
#include <aurora/resource/MeshBuilder.h>
#include <aurora/shader/ShaderFileSystem.h>
#include <core/math/Vector3.h>
#include <core/math/Vector4.h>
#include <core/util/Uuid.h>
#include <gtest/gtest.h>
#include <particle/ParticleCompiler.h>
#include <particle/ParticleSystemDesc.h>
#include <particle/render/ParticleRenderFeature.h>
#include <particle/render/ParticleRenderPayload.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <span>
#include <tuple>
#include <type_traits>
#include <vector>

using namespace sky;
using namespace sky::particle;
using namespace sky::aurora;

static_assert(std::is_same_v<decltype(ParticleRenderMesh::vertices), std::shared_ptr<const std::vector<Vector4>>>);
static_assert(std::is_same_v<decltype(ParticleFrameSnapshot::RendererEntry::meshVertices), std::shared_ptr<const std::vector<Vector4>>>);
static_assert(std::is_same_v<decltype(SceneMeshGeometryHandle::mesh), RenderMesh>);
static_assert(std::is_same_v<decltype(SceneMeshGeometryHandle::revision), uint64_t>);

namespace {

    MeshGeometryData BuildTriangleMesh(float xOffset = 0.f)
    {
        const std::array<Vector3, 3> positions = {
            Vector3{0.f + xOffset, 0.f, 0.f},
            Vector3{1.f + xOffset, 0.f, 0.f},
            Vector3{0.f + xOffset, 1.f, 0.f},
        };
        const std::array<uint32_t, 3> indices = {0u, 1u, 2u};
        auto                          built   = MeshBuilder().SetPositions(positions).SetIndices(indices).Build();
        EXPECT_TRUE(std::holds_alternative<MeshGeometryData>(built));
        return std::get<MeshGeometryData>(std::move(built));
    }

    std::shared_ptr<const CpuPickableGeometry> BuildTriangleCpuGeometry(float xOffset = 0.f)
    {
        auto cpu       = std::make_shared<CpuPickableGeometry>();
        cpu->positions = {
            Vector3{0.f + xOffset, 0.f, 0.f},
            Vector3{1.f + xOffset, 0.f, 0.f},
            Vector3{0.f + xOffset, 1.f, 0.f},
        };
        cpu->indices   = {0u, 1u, 2u};
        cpu->subMeshes = {CpuSubMeshRange{0u, 3u, 0u, 0u}};
        cpu->bounds    = AABB{Vector3{0.f + xOffset, 0.f, 0.f}, Vector3{1.f + xOffset, 1.f, 0.f}};
        return cpu;
    }

    class TrackingGeometryResourceSource final : public ISceneResourceSource {
    public:
        std::shared_ptr<RenderResourceHost> host = RenderResourceHost::Create();

        std::shared_ptr<RenderResourceHost> GetResourceHost() const noexcept override
        {
            return host;
        }

        SceneResourceResult ResolveMesh(const Uuid &, const Uuid &, RendererInfo) override
        {
            ++resolveMeshCalls;
            ADD_FAILURE() << "ParticleRenderSource must use ResolveMeshGeometry, never ResolveMesh";
            return RendererError{RendererErrorCode::UNSUPPORTED, "ResolveMesh is forbidden for particle mesh extraction"};
        }

        std::variant<std::monostate, RendererError, SceneMeshGeometryHandle>
        ResolveMeshGeometry(const Uuid &meshId, RendererInfo info) override
        {
            ++resolveMeshGeometryCalls;
            if (failMesh || (failMeshId && meshId == failMeshId)) {
                return RendererError{RendererErrorCode::INVALID_ARGUMENT, "Injected ResolveMeshGeometry failure"};
            }
            if (pendingMesh) {
                return std::monostate{};
            }
            const auto key = std::tuple{meshId, meshRevision, info.deviceEpoch};
            if (const auto it = meshCache.find(key); it != meshCache.end()) {
                return SceneMeshGeometryHandle{it->second, meshRevision};
            }
            const float xOffset = meshXOffset;
            auto        loader  = [xOffset]() -> std::shared_ptr<const CpuPickableGeometry> {
                return BuildTriangleCpuGeometry(xOffset);
            };
            RenderMesh mesh = host->CreateMeshWithMetadata(BuildTriangleMesh(xOffset), meshId, meshRevision, 1u, info.deviceEpoch, {}, loader);
            lastCreatedHandle = mesh.GetHandle();
            meshCache.emplace(key, mesh);
            return SceneMeshGeometryHandle{std::move(mesh), meshRevision};
        }

        SceneImageResult ResolveImage(const Uuid &id, RendererInfo info, SceneImageUsage) override
        {
            DecodedTextureData decoded;
            decoded.desc.imageType   = ImageType::IMAGE_2D;
            decoded.desc.format      = PixelFormat::RGBA8_UNORM;
            decoded.desc.extent      = {1u, 1u, 1u};
            decoded.desc.mipLevels   = 1u;
            decoded.desc.arrayLayers = 1u;
            decoded.desc.usage       = ImageUsageFlagBit::SAMPLED | ImageUsageFlagBit::TRANSFER_DST;
            decoded.mips.push_back(DecodedImageMip{0u, 0u, {1u, 1u, 1u}, 4u, {255u, 255u, 255u, 255u}});
            auto res      = std::make_shared<SceneImageResources>();
            res->resource = {id, 1u, 3u, info.deviceEpoch};
            res->layout   = {1u, 1u, 1u, 1u, PixelFormat::RGBA8_UNORM};
            res->texture  = host->CreateTextureWithMetadata(std::move(decoded), id, 1u, 3u, info.deviceEpoch);
            return std::shared_ptr<const SceneImageResources>(std::move(res));
        }

        uint32_t                                                 resolveMeshCalls         = 0u;
        uint32_t                                                 resolveMeshGeometryCalls = 0u;
        uint64_t                                                 meshRevision             = 1u;
        float                                                    meshXOffset              = 0.f;
        bool                                                     pendingMesh              = false;
        bool                                                     failMesh                 = false;
        Uuid                                                     failMeshId;
        MeshResHandle                                            lastCreatedHandle;
        std::map<std::tuple<Uuid, uint64_t, uint64_t>, RenderMesh> meshCache;
    };

    std::shared_ptr<ParticleRenderFrame> MakeMeshEmitterFrame(const Uuid &world, const Uuid &texId, const Uuid &meshId, uint64_t rev = 1u)
    {
        auto frame      = std::make_shared<ParticleRenderFrame>();
        frame->world    = world;
        frame->revision = rev;

        CpuParticleSimFrame cpu{};
        cpu.instanceId = Uuid::Create();
        ParticleState p{};
        p.position = {1.f, 2.f, 3.f};
        cpu.states.push_back(p);

        CompiledRenderer meshR{};
        meshR.type    = ParticleRendererType::MESH;
        meshR.blend   = ParticleBlendMode::ALPHA;
        meshR.texture = texId;
        meshR.mesh    = meshId;
        GpuMeshRenderParams mp{};
        mp.flags.x = static_cast<float>(ParticleMeshPrimitive::ASSET);
        AppendGpuParamBlock(meshR.paramBlock, mp);
        cpu.renderers.push_back(std::move(meshR));

        frame->cpuFrames.push_back(std::move(cpu));
        return frame;
    }

    std::shared_ptr<ParticleRenderFrame> MakeSpriteEmitterFrame(const Uuid &world, const Uuid &texId, uint64_t rev = 1u)
    {
        auto frame      = std::make_shared<ParticleRenderFrame>();
        frame->world    = world;
        frame->revision = rev;

        CpuParticleSimFrame cpu{};
        cpu.instanceId = Uuid::Create();
        ParticleState p{};
        p.position = {0.f, 1.f, 0.f};
        cpu.states.push_back(p);

        CompiledRenderer spriteR{};
        spriteR.type    = ParticleRendererType::SPRITE;
        spriteR.blend   = ParticleBlendMode::ALPHA;
        spriteR.texture = texId;
        GpuSpriteRenderParams sp{};
        AppendGpuParamBlock(spriteR.paramBlock, sp);
        cpu.renderers.push_back(std::move(spriteR));

        frame->cpuFrames.push_back(std::move(cpu));
        return frame;
    }

} // namespace

TEST(Stage4ParticleZeroCopyAndMeshTest, EncodeParticleRenderSnapshotSharesMeshVerticesPointerWithZeroCopy)
{
    ParticleRenderFeature feature;
    const Uuid            texId  = Uuid::Create();
    const Uuid            meshId = Uuid::Create();

    auto sharedVerts = std::make_shared<std::vector<Vector4>>(std::vector<Vector4>{
        {0.f, 0.f, 0.f, 0.f}, {0.f, 0.f, 1.f, 0.f},
        {1.f, 0.f, 0.f, 1.f}, {0.f, 0.f, 1.f, 0.f},
        {0.f, 1.f, 0.f, 0.f}, {0.f, 0.f, 1.f, 1.f},
    });

    ParticleRenderMesh customMesh{};
    customMesh.id       = meshId;
    customMesh.vertices = sharedVerts;
    const std::array<ParticleRenderMesh, 1>    meshes{customMesh};
    const std::array<ParticleRenderTexture, 1> textures{{{texId, {texId, 1u, 3u, 1u}}}};

    auto frame = MakeMeshEmitterFrame(Uuid::Create(), texId, meshId, 1u);

    // Also include a GPU emitter referencing the same meshId to verify shared_ptr zero-copy on GPU entries.
    GpuParticleSimFrame gpu{};
    gpu.instanceId           = Uuid::Create();
    gpu.worldRevision        = 1u;
    gpu.frameHeader.capacity = 32u;
    gpu.renderers            = frame->cpuFrames.front().renderers;
    frame->gpuFrames.push_back(std::move(gpu));

    const auto encoded = EncodeParticleRenderSnapshot(*frame, {0u, 1u}, textures, {}, meshes);
    ASSERT_TRUE(std::holds_alternative<FrameExtensionPayload>(encoded));
    const auto &payload = std::get<FrameExtensionPayload>(encoded);
    EXPECT_TRUE(payload.bytes.empty());
    ASSERT_NE(payload.snapshot, nullptr);
    EXPECT_FALSE(feature.Validate(payload).has_value());

    const auto *snap = CastExtensionSnapshot<ParticleFrameSnapshot>(payload.snapshot);
    ASSERT_NE(snap, nullptr);
    ASSERT_EQ(snap->cpuEntries.size(), 1u);
    ASSERT_EQ(snap->cpuEntries[0].renderers.size(), 1u);
    EXPECT_EQ(snap->cpuEntries[0].renderers[0].meshVertices.get(), sharedVerts.get());

    ASSERT_EQ(snap->gpuEntries.size(), 1u);
    ASSERT_EQ(snap->gpuEntries[0].renderers.size(), 1u);
    EXPECT_EQ(snap->gpuEntries[0].renderers[0].meshVertices.get(), sharedVerts.get());

    // Reader exposes the exact backing pointer with zero intermediate buffer copy.
    ParticleRenderPayloadReader reader(payload);
    DecodedCpuEmitterRecord     cpuRec;
    ASSERT_TRUE(reader.NextCpu(cpuRec));
    ASSERT_EQ(cpuRec.renderers.size(), 1u);
    EXPECT_EQ(cpuRec.renderers[0].meshVertexBytes.data(), reinterpret_cast<const std::byte *>(sharedVerts->data()));
    EXPECT_EQ(cpuRec.renderers[0].meshVertexBytes.size(), sharedVerts->size() * sizeof(Vector4));
}

TEST(Stage4ParticleZeroCopyAndMeshTest, RenderResourceHostSubscribeCpuGeometryImmediatelyExposesGeometry)
{
    auto host = RenderResourceHost::Create();
    uint32_t loaderCalls = 0u;
    auto     loader      = [&loaderCalls]() -> std::shared_ptr<const CpuPickableGeometry> {
        ++loaderCalls;
        return BuildTriangleCpuGeometry(3.f);
    };

    RenderMesh mesh = host->CreateMeshWithMetadata(BuildTriangleMesh(3.f), Uuid::Create(), 1u, 1u, 1u, {}, loader);
    ASSERT_TRUE(mesh.IsValid());
    EXPECT_EQ(host->GetCpuGeometrySubscriberCount(mesh.GetHandle()), 0u);
    EXPECT_EQ(mesh.GetCpuGeometry(), nullptr);

    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(mesh.SubscribeCpuGeometry()));
    EXPECT_EQ(host->GetCpuGeometrySubscriberCount(mesh.GetHandle()), 1u);
    const auto cpuGeo = mesh.GetCpuGeometry();
    ASSERT_NE(cpuGeo, nullptr);
    ASSERT_EQ(cpuGeo->positions.size(), 3u);
    EXPECT_FLOAT_EQ(cpuGeo->positions[0].x, 3.f);
    EXPECT_EQ(cpuGeo->indices.size(), 3u);
    EXPECT_GE(loaderCalls, 1u);

    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(mesh.UnsubscribeCpuGeometry()));
    EXPECT_EQ(host->GetCpuGeometrySubscriberCount(mesh.GetHandle()), 0u);
    const auto ops = host->DrainPendingOps();
    EXPECT_GE(std::ranges::count_if(ops, [](const ResourceOp &op) { return op.kind == ResourceOpKind::UNSUBSCRIBE_CPU_GEOMETRY; }), 1);
}

TEST(Stage4ParticleZeroCopyAndMeshTest, SourceUsesResolveMeshGeometryOnlyPreservesFrame1MeshSharesPtrAndUnsubscribes)
{
    ParticleRenderSource source({BuiltinRenderFeatureIndex::FIRST_DYNAMIC_CONTRIBUTOR, 1u});
    auto                 resSource = std::make_shared<TrackingGeometryResourceSource>();
    const Uuid           world     = Uuid::Create();
    const Uuid           texId     = Uuid::Create();
    const Uuid           meshId    = Uuid::Create();

    const std::array<SceneExtensionSourceView, 1> views{{{world, {0u, 1u}, {0.f, 0.f, 5.f}}}};
    SceneExtensionSourceContext                   ctx{
        {1u, 1u}, 1u, {API::VULKAN, 1u}, resSource, views, {.sources = std::make_shared<ShaderFileSystem>()}};

    // Frame 1 (newSession == true): meshCache cleared BEFORE BuildAdditions -> frame-1 mesh survives with 0 ResolveMesh calls.
    source.Submit(MakeMeshEmitterFrame(world, texId, meshId, 1u));
    FramePacket pkt1;
    pkt1.sequence = 1u;
    ASSERT_FALSE(source.Append(pkt1, ctx).has_value());
    EXPECT_EQ(resSource->resolveMeshCalls, 0u);
    EXPECT_GE(resSource->resolveMeshGeometryCalls, 1u);
    ASSERT_EQ(pkt1.extensions.size(), 1u);
    EXPECT_TRUE(pkt1.extensions[0].bytes.empty());

    const auto *snap1 = CastExtensionSnapshot<ParticleFrameSnapshot>(pkt1.extensions[0].snapshot);
    ASSERT_NE(snap1, nullptr);
    ASSERT_EQ(snap1->cpuEntries.size(), 1u);
    ASSERT_EQ(snap1->cpuEntries[0].renderers.size(), 1u);
    const auto vertsFrame1 = snap1->cpuEntries[0].renderers[0].meshVertices;
    ASSERT_NE(vertsFrame1, nullptr);
    ASSERT_EQ(vertsFrame1->size(), 6u);
    EXPECT_FLOAT_EQ((*vertsFrame1)[0].x, 0.f);
    EXPECT_FLOAT_EQ((*vertsFrame1)[2].x, 1.f);

    const MeshResHandle meshHandleV1 = resSource->lastCreatedHandle;
    ASSERT_TRUE(meshHandleV1.IsValid());
    EXPECT_GE(resSource->host->GetCpuGeometrySubscriberCount(meshHandleV1), 1u);

    // Frame 2 (steady-state same mesh revision): shares exact std::shared_ptr<const vector<Vector4>> pointer identity.
    source.Submit(MakeMeshEmitterFrame(world, texId, meshId, 2u));
    FramePacket pkt2;
    pkt2.sequence = 2u;
    ASSERT_FALSE(source.Append(pkt2, ctx).has_value());
    EXPECT_EQ(resSource->resolveMeshCalls, 0u);
    ASSERT_EQ(pkt2.extensions.size(), 1u);
    const auto *snap2 = CastExtensionSnapshot<ParticleFrameSnapshot>(pkt2.extensions[0].snapshot);
    ASSERT_NE(snap2, nullptr);
    ASSERT_EQ(snap2->cpuEntries.size(), 1u);
    ASSERT_EQ(snap2->cpuEntries[0].renderers.size(), 1u);
    EXPECT_EQ(snap2->cpuEntries[0].renderers[0].meshVertices.get(), vertsFrame1.get());

    // Frame 3 (mesh revision 1 -> 2): rebuilds shared_ptr with new geometry and unsubscribes v1 handle.
    (void)resSource->host->DrainPendingOps();
    resSource->meshRevision = 2u;
    resSource->meshXOffset  = 10.f;
    source.Submit(MakeMeshEmitterFrame(world, texId, meshId, 3u));
    FramePacket pkt3;
    pkt3.sequence = 3u;
    ASSERT_FALSE(source.Append(pkt3, ctx).has_value());
    EXPECT_EQ(resSource->resolveMeshCalls, 0u);
    ASSERT_EQ(pkt3.extensions.size(), 1u);
    const auto *snap3 = CastExtensionSnapshot<ParticleFrameSnapshot>(pkt3.extensions[0].snapshot);
    ASSERT_NE(snap3, nullptr);
    const auto vertsFrame3 = snap3->cpuEntries[0].renderers[0].meshVertices;
    ASSERT_NE(vertsFrame3, nullptr);
    EXPECT_NE(vertsFrame3.get(), vertsFrame1.get());
    EXPECT_FLOAT_EQ((*vertsFrame3)[0].x, 10.f);
    EXPECT_EQ(resSource->host->GetCpuGeometrySubscriberCount(meshHandleV1), 0u);
    const MeshResHandle meshHandleV2 = resSource->lastCreatedHandle;
    EXPECT_GE(resSource->host->GetCpuGeometrySubscriberCount(meshHandleV2), 1u);

    // Frame 4 (newSession via hostEpoch++): clears old meshCache BEFORE BuildAdditions, preserving frame-1 mesh in new session.
    ++ctx.hostEpoch;
    source.Submit(MakeMeshEmitterFrame(world, texId, meshId, 4u));
    FramePacket pkt4;
    pkt4.sequence = 4u;
    ASSERT_FALSE(source.Append(pkt4, ctx).has_value());
    EXPECT_EQ(resSource->resolveMeshCalls, 0u);
    ASSERT_EQ(pkt4.extensions.size(), 1u);
    const auto *snap4 = CastExtensionSnapshot<ParticleFrameSnapshot>(pkt4.extensions[0].snapshot);
    ASSERT_NE(snap4, nullptr);
    ASSERT_EQ(snap4->cpuEntries.size(), 1u);
    ASSERT_NE(snap4->cpuEntries[0].renderers[0].meshVertices, nullptr);
    EXPECT_FLOAT_EQ((*snap4->cpuEntries[0].renderers[0].meshVertices)[0].x, 10.f);

    // Frame 5 (remove mesh emitter -> sprite-only frame): unsubscribes CPU geometry cleanly.
    (void)resSource->host->DrainPendingOps();
    source.Submit(MakeSpriteEmitterFrame(world, texId, 5u));
    FramePacket pkt5;
    pkt5.sequence = 5u;
    ASSERT_FALSE(source.Append(pkt5, ctx).has_value());
    EXPECT_EQ(resSource->host->GetCpuGeometrySubscriberCount(meshHandleV2), 0u);
    {
        const auto ops = resSource->host->DrainPendingOps();
        EXPECT_GE(std::ranges::count_if(ops, [&](const ResourceOp &op) {
            return op.kind == ResourceOpKind::UNSUBSCRIBE_CPU_GEOMETRY && op.mesh == meshHandleV2;
        }), 1);
    }
}

TEST(Stage4ParticleZeroCopyAndMeshTest, SessionTeardownUnsubscribesCpuGeometryAndPendingFailureIsolatesCleanly)
{
    auto       resSource = std::make_shared<TrackingGeometryResourceSource>();
    const Uuid world     = Uuid::Create();
    const Uuid texId     = Uuid::Create();
    const Uuid meshId    = Uuid::Create();

    const std::array<SceneExtensionSourceView, 1> views{{{world, {0u, 1u}, {}}}};
    SceneExtensionSourceContext                   ctx{
        {1u, 1u}, 1u, {API::VULKAN, 1u}, resSource, views, {.sources = std::make_shared<ShaderFileSystem>()}};

    // 1. Destroying ParticleRenderSource unsubscribes all cached meshes cleanly.
    MeshResHandle trackedHandle;
    {
        ParticleRenderSource scopedSource({BuiltinRenderFeatureIndex::FIRST_DYNAMIC_CONTRIBUTOR, 2u});
        scopedSource.Submit(MakeMeshEmitterFrame(world, texId, meshId, 1u));
        FramePacket pkt;
        pkt.sequence = 1u;
        ASSERT_FALSE(scopedSource.Append(pkt, ctx).has_value());
        trackedHandle = resSource->lastCreatedHandle;
        ASSERT_TRUE(trackedHandle.IsValid());
        EXPECT_GE(resSource->host->GetCpuGeometrySubscriberCount(trackedHandle), 1u);
        (void)resSource->host->DrainPendingOps();
    }
    EXPECT_EQ(resSource->host->GetCpuGeometrySubscriberCount(trackedHandle), 0u);
    {
        const auto ops = resSource->host->DrainPendingOps();
        EXPECT_GE(std::ranges::count_if(ops, [&](const ResourceOp &op) {
            return op.kind == ResourceOpKind::UNSUBSCRIBE_CPU_GEOMETRY && op.mesh == trackedHandle;
        }), 1);
    }

    // 2. Pending and failing ResolveMeshGeometry isolate cleanly with zero ResolveMesh fallback calls.
    ParticleRenderSource source({BuiltinRenderFeatureIndex::FIRST_DYNAMIC_CONTRIBUTOR, 3u});
    resSource->pendingMesh = true;
    source.Submit(MakeMeshEmitterFrame(world, texId, Uuid::Create(), 2u));
    FramePacket pendingPkt;
    pendingPkt.sequence = 2u;
    ASSERT_FALSE(source.Append(pendingPkt, ctx).has_value());
    EXPECT_EQ(resSource->resolveMeshCalls, 0u);

    resSource->pendingMesh = false;
    const Uuid brokenMesh  = Uuid::Create();
    resSource->failMeshId  = brokenMesh;
    auto mixed             = MakeMeshEmitterFrame(world, texId, brokenMesh, 3u);
    auto healthySprite     = MakeSpriteEmitterFrame(world, texId, 3u);
    mixed->cpuFrames.push_back(healthySprite->cpuFrames.front());
    source.Submit(mixed);

    FramePacket isoPkt;
    isoPkt.sequence = 3u;
    ASSERT_FALSE(source.Append(isoPkt, ctx).has_value());
    EXPECT_EQ(resSource->resolveMeshCalls, 0u);
    ASSERT_EQ(isoPkt.extensions.size(), 1u);
    const auto *isoSnap = CastExtensionSnapshot<ParticleFrameSnapshot>(isoPkt.extensions[0].snapshot);
    ASSERT_NE(isoSnap, nullptr);
    EXPECT_EQ(isoSnap->cpuEntries.size(), 1u);
    EXPECT_EQ(isoSnap->cpuEntries[0].renderers[0].type, ParticleRendererType::SPRITE);
}
