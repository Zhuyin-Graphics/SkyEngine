// Stage 4 blind tests for unified LodGroupComponent lodChain bridging, physical SceneMeshConversion LOD thresholds,
// and mesh-only AssetResourceFeeder::ResolveMeshGeometry.

#include "SceneAssetFixtures.h"

#include <aurora/adaptor/assets/LodGroupAsset.h>
#include <aurora/adaptor/assets/MeshAsset.h>
#include <aurora/adaptor/components/LodGroupComponent.h>
#include <aurora/adaptor/renderer/AssetResourceFeeder.h>
#include <aurora/adaptor/renderer/ISceneRenderExtensionSource.h>
#include <aurora/adaptor/renderer/RenderSceneBridge.h>
#include <aurora/renderer/RenderCommands.h>
#include <aurora/renderer/RenderResourceHost.h>
#include <aurora/resource/MeshBuilder.h>
#include <core/math/Vector3.h>
#include <core/util/Uuid.h>
#include <framework/asset/AssetManager.h>
#include <framework/asset/AssetProductBundle.h>
#include <framework/world/TransformComponent.h>
#include <framework/world/World.h>
#include <gtest/gtest.h>

#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <memory>
#include <set>
#include <unordered_map>
#include <vector>

using namespace sky;
using namespace sky::aurora;

namespace {

    constexpr SceneId kLodBridgeScene{0u, 1u};

    struct MultiPartLodSource final : ISceneResourceSource {
        std::shared_ptr<RenderResourceHost>                               host = RenderResourceHost::Create();
        uint32_t                                                          partsPerMesh = 1u;
        std::unordered_map<Uuid, std::shared_ptr<const SceneMeshResources>> cache;

        std::shared_ptr<RenderResourceHost> GetResourceHost() const noexcept override
        {
            return host;
        }

        SceneResourceResult ResolveMesh(const Uuid &id, const Uuid &material, RendererInfo) override
        {
            if (const auto it = cache.find(id); it != cache.end()) {
                return it->second;
            }
            auto data = std::make_shared<SceneMeshResources>();
            const std::array<Vector3, 3>  pos{{{0.f, 0.f, 0.f}, {1.f, 0.f, 0.f}, {0.f, 1.f, 0.f}}};
            const std::array<uint32_t, 3> idx{0u, 1u, 2u};
            auto                          built     = MeshBuilder().SetPositions(pos).SetIndices(idx).Build();
            auto                          meshProxy = host->CreateMeshWithMetadata(
                std::get<MeshGeometryData>(std::move(built)), id, 1u, 1u);
            const RenderResourceKey meshKey{id, 1u, 1u};

            for (uint32_t part = 0u; part < partsPerMesh; ++part) {
                const Uuid matUuid = material ? material : Uuid::CreateWithSeed(9200u + part);
                const RenderResourceKey matKey{matUuid, 1u, 1u};
                auto matProxy  = host->CreateMaterialWithData({}, matUuid, 1u, 1u);
                auto instProxy = matProxy.GetDefaultInstance();
                data->parts.push_back(SceneResourcePart{
                    .part           = part,
                    .mesh           = {meshKey, 1u},
                    .material       = {matKey, 1u},
                    .meshHandle     = meshProxy.GetHandle(),
                    .materialHandle = instProxy.GetHandle(),
                    .surface        = SceneSurfaceFacts::StaticOpaque(),
                });
                data->materials.push_back(std::move(matProxy));
                data->materialInstances.push_back(std::move(instProxy));
            }
            data->meshes.push_back(std::move(meshProxy));
            data->lod0SubMeshCount = partsPerMesh;

            std::shared_ptr<const SceneMeshResources> out = std::move(data);
            cache[id]                                     = out;
            return out;
        }
    };

    template <typename T>
    std::vector<T> ExtractCommands(const FramePacket &packet)
    {
        std::vector<T> out;
        for (const auto &cmd : packet.commands) {
            if (const auto *v = std::get_if<T>(&cmd)) {
                out.push_back(*v);
            }
        }
        return out;
    }

    struct ScopedTempLodBundle {
        std::filesystem::path root;
        std::string           bundleName;

        bool Init(const char *prefix)
        {
            std::error_code err;
            root = std::filesystem::temp_directory_path(err) / (std::string(prefix) + Uuid::Create().ToString());
            if (err) {
                return false;
            }
            bundleName             = std::string(prefix) + Uuid::Create().ToString();
            NativeFileSystemPtr fs = new NativeFileSystem(FilePath(root));
            auto               *mgr = AssetManager::Get();
            if (!mgr->ResetRuntimeState()) {
                return false;
            }
            mgr->AddAssetProductBundle(new AssetProductBundle(fs, bundleName));
            return true;
        }

        Uuid SaveLodGroup(const std::vector<LodGroupLevelData> &levels) const
        {
            const Uuid lodUuid = Uuid::Create();
            auto      *mgr     = AssetManager::Get();
            auto       asset   = std::static_pointer_cast<Asset<aurora::LodGroup>>(
                mgr->CreateBuildAsset(lodUuid, Name(AssetTraits<aurora::LodGroup>::ASSET_TYPE.data())));
            EXPECT_NE(asset, nullptr);
            if (!asset) {
                return {};
            }
            asset->Data().levels = levels;
            EXPECT_TRUE(mgr->SaveAsset(asset, bundleName));
            return lodUuid;
        }

        ~ScopedTempLodBundle()
        {
            AssetExecutor::Get()->WaitForAll();
            EXPECT_TRUE(AssetManager::Get()->ResetRuntimeState());
            if (!root.empty()) {
                std::error_code err;
                std::filesystem::remove_all(root, err);
            }
        }
    };

    std::shared_ptr<LoadedSceneTestAsset<Mesh>>
    MakeMeshAssetWithExtraLods(float halfExtentScale, const std::vector<float> &lodDistances)
    {
        auto asset = std::make_shared<LoadedSceneTestAsset<Mesh>>();
        asset->SetUuid(Uuid::Create());
        auto &data = asset->Data();
        data       = ScenePrimitiveMesh(ScenePrimitive::CUBE);

        // Scale cube vertices and bounds uniformly by halfExtentScale.
        std::vector<Vector3> verts(data.vertexCount);
        std::memcpy(verts.data(), data.vertexData.data(), data.vertexSize);
        for (auto &v : verts) {
            v.x *= halfExtentScale;
            v.y *= halfExtentScale;
            v.z *= halfExtentScale;
        }
        std::memcpy(data.vertexData.data(), verts.data(), data.vertexSize);
        const float h = 0.5f * halfExtentScale;
        data.bounds   = BoundingBoxSphere(Vector3{0.f, 0.f, 0.f}, Vector3{h, h, h});

        const uint32_t idxStride = data.indexType == static_cast<uint32_t>(IndexType::U32) ? 4u : 2u;
        const std::array<uint32_t, 3> counts{18u, 9u, 3u};
        for (size_t i = 0u; i < lodDistances.size(); ++i) {
            const uint32_t count = counts[std::min(i, counts.size() - 1u)];
            MeshLodData    lod{};
            lod.distance   = lodDistances[i];
            lod.indexCount = count;
            lod.indexSize  = static_cast<uint64_t>(count) * idxStride;
            lod.subMeshes  = {{0u, count, 0u}};
            data.extraLods.push_back(std::move(lod));
            data.extraLodIndexData.emplace_back(data.indexData.begin(), data.indexData.begin() + static_cast<ptrdiff_t>(count * idxStride));
        }
        return asset;
    }

} // namespace

TEST(Stage4BridgeUnifiedLodTest, LodGroupComponentEmitsSingleEntityWithSortedLodChainAndZeroDistanceBands)
{
    ScopedTempLodBundle bundle;
    ASSERT_TRUE(bundle.Init("sky-stage4-lod-"));

    const Uuid mesh0Uuid = Uuid::CreateWithSeed(9100u);
    const Uuid mesh1Uuid = Uuid::CreateWithSeed(9101u);
    const Uuid mesh2Uuid = Uuid::CreateWithSeed(9102u);
    const Uuid lodUuid   = bundle.SaveLodGroup({{1.0f, mesh0Uuid}, {0.25f, mesh1Uuid}, {0.10f, mesh2Uuid}});
    ASSERT_TRUE(static_cast<bool>(lodUuid));

    WorldPtr world = World::CreateWorld();
    auto    *actor = world->CreateActor();
    auto    *lod   = actor->AddComponent<LodGroupComponent>();
    lod->SetCastShadow(true);
    lod->SetReceiveShadow(true);
    lod->SetLodGroupUuid(lodUuid);
    ASSERT_NE(lod->GetLodGroupAsset(), nullptr);
    lod->GetLodGroupAsset()->BlockUntilLoaded();
    ASSERT_TRUE(lod->IsLodGroupLoaded());

    auto              source = std::make_shared<MultiPartLodSource>();
    RenderSceneBridge bridge{RendererInfo{.backend = API::VULKAN}, source};
    bridge.SetWorld(world.Get());

    uint64_t seq = 0u;
    auto sync    = [&]() {
        FramePacket pkt;
        pkt.sequence = ++seq;
        EXPECT_FALSE(bridge.Append(pkt, kLodBridgeScene).has_value());
        return pkt;
    };

    const auto createPkt = sync();
    const auto created   = ExtractCommands<CreateRenderEntity>(createPkt);
    ASSERT_EQ(created.size(), 1u);

    const auto &ent = created.front();
    ASSERT_TRUE(ent.mesh.has_value());
    EXPECT_TRUE(ent.mesh->castShadow);
    EXPECT_TRUE(ent.mesh->receiveShadow);
    EXPECT_FLOAT_EQ(ent.visibility.minDrawDistance, 0.f);
    EXPECT_FLOAT_EQ(ent.visibility.maxDrawDistance, 0.f);

    const auto &chain = ent.mesh->lodChain;
    ASSERT_EQ(chain.size(), 3u);
    EXPECT_FLOAT_EQ(chain[0].screenSizeThreshold, 1.0f);
    EXPECT_FLOAT_EQ(chain[1].screenSizeThreshold, 0.25f);
    EXPECT_FLOAT_EQ(chain[2].screenSizeThreshold, 0.10f);
    EXPECT_EQ(chain[0].mesh.resource.product, mesh0Uuid);
    EXPECT_EQ(chain[1].mesh.resource.product, mesh1Uuid);
    EXPECT_EQ(chain[2].mesh.resource.product, mesh2Uuid);

    for (size_t i = 0u; i < chain.size(); ++i) {
        EXPECT_TRUE(chain[i].meshHandle.IsValid()) << "level=" << i;
        EXPECT_TRUE(chain[i].materialHandle.IsValid()) << "level=" << i;
        EXPECT_EQ(chain[i].subMesh, 0u) << "level=" << i;
    }
    EXPECT_NE(chain[0].meshHandle, chain[1].meshHandle);
    EXPECT_NE(chain[1].meshHandle, chain[2].meshHandle);
    EXPECT_NE(chain[0].meshHandle, chain[2].meshHandle);
    EXPECT_EQ(ent.mesh->mesh.resource.product, mesh0Uuid);
    EXPECT_EQ(ent.mesh->meshHandle, chain[0].meshHandle);

    // Steady-state emits zero commands; moving emits exactly one SetRenderTransform; detaching emits one DestroyRenderEntity.
    EXPECT_TRUE(sync().commands.empty());

    actor->GetComponent<TransformComponent>()->SetWorldTranslation({5.f, -2.f, 8.f});
    const auto movePkt = sync();
    EXPECT_TRUE(ExtractCommands<CreateRenderEntity>(movePkt).empty());
    EXPECT_TRUE(ExtractCommands<SetRenderMesh>(movePkt).empty());
    const auto moved = ExtractCommands<SetRenderTransform>(movePkt);
    ASSERT_EQ(moved.size(), 1u);
    EXPECT_EQ(moved.front().id, ent.id);
    EXPECT_FLOAT_EQ(moved.front().world.v[12], 5.f);

    auto detached = world->DetachFromWorld(actor);
    ASSERT_NE(detached, nullptr);
    const auto destroyPkt = sync();
    const auto destroyed  = ExtractCommands<DestroyRenderEntity>(destroyPkt);
    ASSERT_EQ(destroyed.size(), 1u);
    EXPECT_EQ(destroyed.front().id, ent.id);
}

TEST(Stage4BridgeUnifiedLodTest, LodGroupComponentSortsUnsortedLevelsAndEmitsOneEntityPerSubMeshPart)
{
    ScopedTempLodBundle bundle;
    ASSERT_TRUE(bundle.Init("sky-stage4-lod-parts-"));

    const Uuid mesh0Uuid = Uuid::CreateWithSeed(9110u);
    const Uuid mesh1Uuid = Uuid::CreateWithSeed(9111u);
    const Uuid mesh2Uuid = Uuid::CreateWithSeed(9112u);
    // Intentionally out-of-order thresholds to verify descending sort in RenderMeshDesc::lodChain.
    const Uuid lodUuid = bundle.SaveLodGroup({{0.10f, mesh2Uuid}, {1.0f, mesh0Uuid}, {0.30f, mesh1Uuid}});
    ASSERT_TRUE(static_cast<bool>(lodUuid));

    WorldPtr world = World::CreateWorld();
    auto    *actor = world->CreateActor();
    auto    *lod   = actor->AddComponent<LodGroupComponent>();
    lod->SetLodGroupUuid(lodUuid);
    ASSERT_NE(lod->GetLodGroupAsset(), nullptr);
    lod->GetLodGroupAsset()->BlockUntilLoaded();
    ASSERT_TRUE(lod->IsLodGroupLoaded());

    auto source          = std::make_shared<MultiPartLodSource>();
    source->partsPerMesh = 2u;
    RenderSceneBridge bridge{RendererInfo{.backend = API::VULKAN}, source};
    bridge.SetWorld(world.Get());

    FramePacket pkt;
    pkt.sequence = 1u;
    ASSERT_FALSE(bridge.Append(pkt, kLodBridgeScene).has_value());

    // 2 submesh parts => 2 entities total (NOT 2 * 3 = 6 entities).
    const auto created = ExtractCommands<CreateRenderEntity>(pkt);
    ASSERT_EQ(created.size(), 2u);
    std::set<uint32_t> seenParts;
    for (const auto &ent : created) {
        ASSERT_TRUE(ent.mesh.has_value());
        EXPECT_FLOAT_EQ(ent.visibility.minDrawDistance, 0.f);
        EXPECT_FLOAT_EQ(ent.visibility.maxDrawDistance, 0.f);
        seenParts.insert(ent.mesh->subMesh);

        const auto &chain = ent.mesh->lodChain;
        ASSERT_EQ(chain.size(), 3u);
        EXPECT_GT(chain[0].screenSizeThreshold, chain[1].screenSizeThreshold);
        EXPECT_GT(chain[1].screenSizeThreshold, chain[2].screenSizeThreshold);
        EXPECT_FLOAT_EQ(chain[0].screenSizeThreshold, 1.0f);
        EXPECT_FLOAT_EQ(chain[1].screenSizeThreshold, 0.30f);
        EXPECT_FLOAT_EQ(chain[2].screenSizeThreshold, 0.10f);
        EXPECT_EQ(chain[0].mesh.resource.product, mesh0Uuid);
        EXPECT_EQ(chain[1].mesh.resource.product, mesh1Uuid);
        EXPECT_EQ(chain[2].mesh.resource.product, mesh2Uuid);
        for (const auto &entry : chain) {
            EXPECT_EQ(entry.subMesh, ent.mesh->subMesh);
            EXPECT_TRUE(entry.meshHandle.IsValid());
            EXPECT_TRUE(entry.materialHandle.IsValid());
        }
    }
    EXPECT_EQ(seenParts, (std::set<uint32_t>{0u, 1u}));
}

TEST(Stage4BridgeUnifiedLodTest, SceneMeshConversionComputesStrictlyDescendingPhysicalThresholdsFromBoundsAndDistance)
{
    const auto smallMesh   = MakeMeshAssetWithExtraLods(1.0f, {10.f, 30.f, 150.f});
    const auto farMidMesh  = MakeMeshAssetWithExtraLods(1.0f, {10.f, 90.f, 150.f});
    const auto largerMesh  = MakeMeshAssetWithExtraLods(4.0f, {20.f, 60.f, 180.f});
    const auto baselineRef = MakeMeshAssetWithExtraLods(1.0f, {20.f, 60.f, 180.f});

    std::vector<float> outDists;
    const auto         resSmall = ConvertSceneMeshGeometry(*smallMesh, RendererInfo{.backend = API::VULKAN}, &outDists);
    ASSERT_TRUE(std::holds_alternative<MeshGeometryData>(resSmall));
    const auto &geoSmall = std::get<MeshGeometryData>(resSmall);
    EXPECT_TRUE(geoSmall.IsValid());
    ASSERT_EQ(geoSmall.lods.size(), 4u);

    const float t0 = geoSmall.lods[0].screenSizeThreshold;
    const float t1 = geoSmall.lods[1].screenSizeThreshold;
    const float t2 = geoSmall.lods[2].screenSizeThreshold;
    const float t3 = geoSmall.lods[3].screenSizeThreshold;
    EXPECT_FLOAT_EQ(t0, 1.0f);
    EXPECT_GT(t0, t1);
    EXPECT_GT(t1, t2);
    EXPECT_GT(t2, t3);
    EXPECT_GT(t3, 0.f);

    // Non-uniform distances (10, 30, 150 -> ratios 3x vs 5x) must NOT produce uniform linear or geometric spacing.
    EXPECT_GT(std::fabs((t1 - t2) - (t2 - t3)), 1e-4f);
    EXPECT_GT(std::fabs((t1 / t2) - (t2 / t3)), 0.1f);

    for (size_t i = 0u; i < geoSmall.lods.size(); ++i) {
        EXPECT_EQ(geoSmall.lods[i].indexOffset % 4u, 0u) << "lod=" << i;
    }

    // Moving extraLods[1].distance farther (30m -> 90m) strictly decreases LOD 2's screenSizeThreshold.
    const auto resFarMid = ConvertSceneMeshGeometry(*farMidMesh, RendererInfo{.backend = API::VULKAN});
    ASSERT_TRUE(std::holds_alternative<MeshGeometryData>(resFarMid));
    const auto &geoFarMid = std::get<MeshGeometryData>(resFarMid);
    ASSERT_EQ(geoFarMid.lods.size(), 4u);
    EXPECT_LT(geoFarMid.lods[2].screenSizeThreshold, geoSmall.lods[2].screenSizeThreshold);

    // Larger physical bounds at identical switch distances (20, 60, 180) yield strictly larger screenSizeThresholds.
    const auto resLarger = ConvertSceneMeshGeometry(*largerMesh, RendererInfo{.backend = API::VULKAN});
    const auto resBase   = ConvertSceneMeshGeometry(*baselineRef, RendererInfo{.backend = API::VULKAN});
    ASSERT_TRUE(std::holds_alternative<MeshGeometryData>(resLarger));
    ASSERT_TRUE(std::holds_alternative<MeshGeometryData>(resBase));
    const auto &geoLarger = std::get<MeshGeometryData>(resLarger);
    const auto &geoBase   = std::get<MeshGeometryData>(resBase);
    ASSERT_EQ(geoLarger.lods.size(), 4u);
    ASSERT_EQ(geoBase.lods.size(), 4u);
    EXPECT_GT(geoLarger.lods[1].screenSizeThreshold, geoBase.lods[1].screenSizeThreshold);
    EXPECT_GT(geoLarger.lods[2].screenSizeThreshold, geoBase.lods[2].screenSizeThreshold);
    EXPECT_GT(geoLarger.lods[3].screenSizeThreshold, geoBase.lods[3].screenSizeThreshold);
}

TEST(Stage4BridgeUnifiedLodTest, AssetResourceFeederResolveMeshGeometryAvoidsMaterialLoadAndSupportsImmediateCpuGeometry)
{
    auto mesh = std::make_shared<LoadedSceneTestAsset<Mesh>>();
    mesh->SetUuid(Uuid::Create());
    mesh->Data()           = ScenePrimitiveMesh(ScenePrimitive::CUBE);
    mesh->Data().materials = {Uuid::CreateWithSeed(9999u)}; // Unloadable material ID: must NEVER be requested.

    uint32_t meshLoads     = 0u;
    uint32_t materialLoads = 0u;
    auto     host          = RenderResourceHost::Create();
    auto     feeder        = std::make_shared<AssetResourceFeeder>(host, ShaderResources{}, [&](const Uuid &id) -> AssetPtr {
        if (id == mesh->GetUuid()) {
            ++meshLoads;
            return mesh;
        }
        ++materialLoads;
        ADD_FAILURE() << "ResolveMeshGeometry must not request material assets";
        return {};
    });

    ISceneResourceSource &iface = *feeder;
    const auto            res   = iface.ResolveMeshGeometry(mesh->GetUuid(), RendererInfo{.backend = API::VULKAN});
    ASSERT_TRUE(std::holds_alternative<SceneMeshGeometryHandle>(res));
    EXPECT_EQ(meshLoads, 1u);
    EXPECT_EQ(materialLoads, 0u);

    auto handle = std::get<SceneMeshGeometryHandle>(res);
    ASSERT_TRUE(handle.mesh.IsValid());
    EXPECT_GE(handle.revision, 1u);

    // SubscribeCpuGeometry must make CPU geometry immediately available for frame-1 consumers (e.g., Particle).
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(handle.mesh.SubscribeCpuGeometry()));
    const auto cpuGeo = handle.mesh.GetCpuGeometry();
    ASSERT_NE(cpuGeo, nullptr);
    EXPECT_EQ(cpuGeo->positions.size(), mesh->Data().vertexCount);
    EXPECT_EQ(cpuGeo->indices.size(), mesh->Data().indexCount);

    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(handle.mesh.UnsubscribeCpuGeometry()));
    EXPECT_EQ(host->GetCpuGeometrySubscriberCount(handle.mesh.GetHandle()), 0u);
}
