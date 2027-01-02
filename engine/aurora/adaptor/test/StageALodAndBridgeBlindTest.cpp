//
// Blind specification tests for Stage A non-blocking LodGroupComponent polling
// and RenderSceneBridge actor evaluation during async initial load, reload, and failure.
//

#include <aurora/adaptor/assets/ImageAsset.h>
#include <aurora/adaptor/assets/LodGroupAsset.h>
#include <aurora/adaptor/assets/MeshAsset.h>
#include <aurora/adaptor/components/LodGroupComponent.h>
#include <aurora/adaptor/renderer/ISceneRenderExtensionSource.h>
#include <aurora/adaptor/renderer/RenderSceneBridge.h>
#include <aurora/renderer/RenderCommands.h>
#include <aurora/renderer/RenderResourceHost.h>
#include <aurora/resource/MeshBuilder.h>
#include <core/file/FileSystem.h>
#include <core/math/Vector3.h>
#include <core/util/Uuid.h>
#include <framework/asset/Asset.h>
#include <framework/asset/AssetExecutor.h>
#include <framework/asset/AssetManager.h>
#include <framework/asset/AssetProductBundle.h>
#include <framework/world/World.h>

#include <gtest/gtest.h>

#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

using namespace sky;
using namespace sky::aurora;

namespace {

    constexpr SceneId kStageALodScene{0u, 1u};

    struct LoadGate {
        std::mutex              mutex;
        std::condition_variable cv;
        std::atomic<bool>       armed{false};
        std::atomic<bool>       timedOut{false};
        uint32_t                enteredCount = 0u;
        bool                    released     = true;

        void Arm()
        {
            std::lock_guard<std::mutex> lock(mutex);
            enteredCount = 0u;
            released     = false;
            timedOut.store(false, std::memory_order_release);
            armed.store(true, std::memory_order_release);
        }

        void Release()
        {
            {
                std::lock_guard<std::mutex> lock(mutex);
                released = true;
                armed.store(false, std::memory_order_release);
            }
            cv.notify_all();
        }

        bool WaitUntilEntered(uint32_t expectedCount = 1u, std::chrono::seconds timeout = std::chrono::seconds(5))
        {
            std::unique_lock<std::mutex> lock(mutex);
            return cv.wait_for(lock, timeout, [&] { return enteredCount >= expectedCount; });
        }

        void EnterAndBlock()
        {
            if (!armed.load(std::memory_order_acquire)) {
                return;
            }
            std::unique_lock<std::mutex> lock(mutex);
            if (!armed.load(std::memory_order_acquire)) {
                return;
            }
            ++enteredCount;
            cv.notify_all();
            // Safety timeout catches blocking regressions without hanging CI indefinitely.
            const bool ok = cv.wait_for(lock, std::chrono::seconds(3), [&] { return released; });
            if (!ok) {
                timedOut.store(true, std::memory_order_release);
            }
        }
    };

    class GatedLodGroupHandler final : public AssetHandler<aurora::LodGroup> {
    public:
        explicit GatedLodGroupHandler(std::shared_ptr<LoadGate> inGate) : gate(std::move(inGate))
        {
        }

        bool Load(IStreamArchive &archive, const AssetPtr &assetBase) override
        {
            if (gate) {
                gate->EnterAndBlock();
            }
            return AssetHandler<aurora::LodGroup>::Load(archive, assetBase);
        }

    private:
        std::shared_ptr<LoadGate> gate;
    };

    struct SimpleMeshResourceSource final : ISceneResourceSource {
        std::shared_ptr<RenderResourceHost>                                 host = RenderResourceHost::Create();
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
            auto                          data = std::make_shared<SceneMeshResources>();
            const std::array<Vector3, 3>  pos{{{0.f, 0.f, 0.f}, {1.f, 0.f, 0.f}, {0.f, 1.f, 0.f}}};
            const std::array<uint32_t, 3> idx{0u, 1u, 2u};
            auto                          built     = MeshBuilder().SetPositions(pos).SetIndices(idx).Build();
            auto                          meshProxy = host->CreateMeshWithMetadata(std::get<MeshGeometryData>(std::move(built)), id, 1u, 1u);
            const Uuid                    matUuid   = material ? material : Uuid::CreateWithSeed(9600u);
            auto                          matProxy  = host->CreateMaterialWithData({}, matUuid, 1u, 1u);
            auto                          instProxy = matProxy.GetDefaultInstance();
            const RenderResourceKey       meshKey{id, 1u, 1u};
            const RenderResourceKey       matKey{matUuid, 1u, 1u};
            data->parts.push_back(SceneResourcePart{
                .part           = 0u,
                .mesh           = {meshKey, 1u},
                .material       = {matKey, 1u},
                .meshHandle     = meshProxy.GetHandle(),
                .materialHandle = instProxy.GetHandle(),
                .surface        = SceneSurfaceFacts::StaticOpaque(),
            });
            data->meshes.push_back(std::move(meshProxy));
            data->materials.push_back(std::move(matProxy));
            data->materialInstances.push_back(std::move(instProxy));
            data->lod0SubMeshCount = 1u;

            std::shared_ptr<const SceneMeshResources> out = std::move(data);
            cache[id]                                     = out;
            return out;
        }
    };

    template <typename T>
    std::vector<T> ExtractPacketCommands(const FramePacket &packet)
    {
        std::vector<T> out;
        for (const auto &cmd : packet.commands) {
            if (const auto *typed = std::get_if<T>(&cmd)) {
                out.push_back(*typed);
            }
        }
        return out;
    }

    class StageALodAndBridgeBlindTest : public ::testing::Test {
    protected:
        void SetUp() override
        {
            gate = std::make_shared<LoadGate>();
            AssetExecutor::Get()->WaitForAll();
            ASSERT_TRUE(AssetManager::Get()->ResetRuntimeState());

            std::error_code ec;
            tempRoot = std::filesystem::temp_directory_path(ec) / ("sky_stagea_lod_" + Uuid::Create().ToString());
            ASSERT_FALSE(ec);
            std::filesystem::create_directories(tempRoot, ec);
            ASSERT_FALSE(ec);

            bundleKey           = "stagea-lod-" + Uuid::Create().ToString();
            const auto bundleFs = NativeFileSystem::Create(FilePath(tempRoot / "bundle"));
            AssetManager::Get()->MountOrReplaceProductBundle(bundleFs, bundleKey);
            AssetManager::Get()->RegisterAssetHandler(AssetTraits<aurora::LodGroup>::ASSET_TYPE, new GatedLodGroupHandler(gate));
        }

        void TearDown() override
        {
            if (gate) {
                gate->Release();
            }
            AssetExecutor::Get()->WaitForAll();
            AssetManager::Get()->RegisterAssetHandler<aurora::LodGroup>();
            EXPECT_TRUE(AssetManager::Get()->ResetRuntimeState());
            if (!tempRoot.empty()) {
                std::error_code ec;
                std::filesystem::remove_all(tempRoot, ec);
            }
        }

        bool SaveLodGroup(const Uuid &lodId, const std::vector<LodGroupLevelData> &levels) const
        {
            auto      *mgr   = AssetManager::Get();
            const auto raw   = mgr->CreateBuildAsset(lodId, Name(AssetTraits<aurora::LodGroup>::ASSET_TYPE.data()));
            const auto build = std::static_pointer_cast<Asset<aurora::LodGroup>>(raw);
            if (!build) {
                return false;
            }
            build->Data().version = LodGroupAssetData::CURRENT_VERSION;
            build->Data().levels  = levels;
            return static_cast<bool>(mgr->SaveAsset(build, bundleKey));
        }

        bool SaveValidTextureProduct(const Uuid &texId) const
        {
            auto      *mgr   = AssetManager::Get();
            const auto raw   = mgr->CreateBuildAsset(texId, Name(AssetTraits<aurora::Texture>::ASSET_TYPE.data()));
            const auto build = std::static_pointer_cast<Asset<aurora::Texture>>(raw);
            if (!build) {
                return false;
            }
            auto &img       = build->Data();
            img.version     = ImageAssetData::CURRENT_VERSION;
            img.format      = PixelFormat::RGBA8_UNORM;
            img.type        = ImageAssetType::TEXTURE_2D;
            img.width       = 4u;
            img.height      = 4u;
            img.depth       = 1u;
            img.mipLevels   = 1u;
            img.arrayLayers = 1u;
            img.dataSize    = 64u;
            img.slices      = {{.offset = 0u, .size = 64u, .mipLevel = 0u, .layer = 0u, .depth = 0u}};
            const std::vector<uint8_t> pixels(64u, 0x33u);
            build->AddBulk(pixels.data(), pixels.size());
            return static_cast<bool>(mgr->SaveAsset(build, bundleKey));
        }

        std::shared_ptr<LoadGate> gate;
        std::filesystem::path     tempRoot;
        std::string               bundleKey;
    };

} // namespace

TEST_F(StageALodAndBridgeBlindTest, NonBlockingAccessorsHandleEmptyMissingTypeMismatchLoadingAndReadyWithoutBlocking)
{
    WorldPtr world = World::CreateWorld();
    Actor   *actor = world->CreateActor("LodPollActor");
    auto    *lod   = actor->AddComponent<LodGroupComponent>();
    ASSERT_NE(lod, nullptr);
    lod->SetLoadPolicy(AssetLoadPolicy::ProductsOnly);

    // 1. Empty ref is Ready immediately with null asset and no error.
    std::string err = "stale_error";
    EXPECT_EQ(lod->PollLodGroupNonBlocking(&err), ComponentPreparation::Ready);
    EXPECT_TRUE(err.empty());
    EXPECT_EQ(lod->PollLodGroupNonBlocking(), ComponentPreparation::Ready);
    EXPECT_EQ(lod->TryGetLodGroupAssetNonBlocking(), nullptr);
    EXPECT_EQ(lod->GetLodGroupLoadErrorNonBlocking(), AssetLoadError::None);

    // 2. Missing product transitions asynchronously to Failed with MissingProduct error.
    const Uuid missingId = Uuid::Create();
    lod->SetLodGroupUuid(missingId);
    AssetExecutor::Get()->WaitForAll();

    err.clear();
    EXPECT_EQ(lod->PollLodGroupNonBlocking(&err), ComponentPreparation::Failed);
    EXPECT_FALSE(err.empty());
    EXPECT_EQ(lod->TryGetLodGroupAssetNonBlocking(), nullptr);
    EXPECT_EQ(lod->GetLodGroupLoadErrorNonBlocking(), AssetLoadError::MissingProduct);

    // 3. Type mismatch product reports Failed + TypeMismatch non-blockingly.
    const Uuid wrongTypeId = Uuid::Create();
    ASSERT_TRUE(SaveValidTextureProduct(wrongTypeId));
    lod->SetLodGroupUuid(wrongTypeId);
    AssetExecutor::Get()->WaitForAll();

    err.clear();
    EXPECT_EQ(lod->PollLodGroupNonBlocking(&err), ComponentPreparation::Failed);
    EXPECT_FALSE(err.empty());
    EXPECT_EQ(lod->TryGetLodGroupAssetNonBlocking(), nullptr);
    EXPECT_EQ(lod->GetLodGroupLoadErrorNonBlocking(), AssetLoadError::TypeMismatch);

    // 4. Valid product held actively in LOADING on ioPool: non-blocking accessors MUST return immediately without blocking/deadlocking.
    const Uuid mesh0Id = Uuid::CreateWithSeed(9610u);
    const Uuid lodId   = Uuid::Create();
    ASSERT_TRUE(SaveLodGroup(lodId, {{0.6f, mesh0Id}}));

    gate->Arm();
    lod->SetLodGroupUuid(lodId);
    ASSERT_TRUE(gate->WaitUntilEntered(1u));

    const auto start = std::chrono::steady_clock::now();
    err              = "stale_before_preparing";
    EXPECT_EQ(lod->PollLodGroupNonBlocking(&err), ComponentPreparation::Preparing);
    EXPECT_TRUE(err.empty());
    EXPECT_EQ(lod->TryGetLodGroupAssetNonBlocking(), nullptr);
    EXPECT_EQ(lod->GetLodGroupLoadErrorNonBlocking(), AssetLoadError::None);
    const auto elapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start).count();

    EXPECT_FALSE(gate->timedOut.load(std::memory_order_acquire)) << "Non-blocking accessor blocked until gate timeout";
    EXPECT_LT(elapsedMs, 500) << "Non-blocking accessor stalled for " << elapsedMs << " ms";

    // 5. Release gate -> Ready with valid loaded asset and backward-compatible synchronous accessors intact.
    gate->Release();
    AssetExecutor::Get()->WaitForAll();

    err = "stale_before_ready";
    EXPECT_EQ(lod->PollLodGroupNonBlocking(&err), ComponentPreparation::Ready);
    EXPECT_TRUE(err.empty());
    const auto *nonBlockingAsset = lod->TryGetLodGroupAssetNonBlocking();
    ASSERT_NE(nonBlockingAsset, nullptr);
    ASSERT_EQ(nonBlockingAsset->Data().levels.size(), 1u);
    EXPECT_FLOAT_EQ(nonBlockingAsset->Data().levels[0].screenSize, 0.6f);
    EXPECT_EQ(nonBlockingAsset->Data().levels[0].mesh, mesh0Id);
    EXPECT_EQ(lod->GetLodGroupLoadErrorNonBlocking(), AssetLoadError::None);

    // Backward-compatible synchronous accessors remain consistent.
    EXPECT_TRUE(lod->IsLodGroupLoaded());
    EXPECT_FALSE(lod->HasLodGroupFailed());
    EXPECT_EQ(lod->GetLodGroupLoadError(), AssetLoadError::None);
    EXPECT_EQ(lod->GetLodGroupAsset(), nonBlockingAsset);
}

TEST_F(StageALodAndBridgeBlindTest, RenderSceneBridgeEvaluatesLodGroupNonBlockinglyPreservesV1DuringReloadAndTransitionsToV2)
{
    const Uuid mesh0Id = Uuid::CreateWithSeed(9620u);
    const Uuid mesh1Id = Uuid::CreateWithSeed(9621u);
    const Uuid lodId   = Uuid::Create();
    ASSERT_TRUE(SaveLodGroup(lodId, {{0.5f, mesh0Id}}));

    WorldPtr world = World::CreateWorld();
    Actor   *actor = world->CreateActor("BridgeLodActor");
    auto    *lod   = actor->AddComponent<LodGroupComponent>();
    ASSERT_NE(lod, nullptr);
    lod->SetLoadPolicy(AssetLoadPolicy::ProductsOnly);

    const auto        source = std::make_shared<SimpleMeshResourceSource>();
    RenderSceneBridge bridge{RendererInfo{.backend = API::VULKAN}, source};
    bridge.SetWorld(world.Get());

    uint64_t                  seq = 0u;
    const std::array<Uuid, 1> actorIds{actor->GetUuid()};

    // 1. Initial load held in LOADING: RenderSceneBridge::Append must return promptly without blocking and keep actor dirty.
    gate->Arm();
    lod->SetLodGroupUuid(lodId);
    ASSERT_TRUE(gate->WaitUntilEntered(1u));

    {
        const auto  t0 = std::chrono::steady_clock::now();
        FramePacket pktInitLoading;
        pktInitLoading.sequence = ++seq;
        ASSERT_FALSE(bridge.Append(pktInitLoading, kStageALodScene).has_value());
        const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();

        EXPECT_FALSE(gate->timedOut.load(std::memory_order_acquire)) << "RenderSceneBridge blocked during initial LodGroup load";
        EXPECT_LT(ms, 500);
        EXPECT_TRUE(ExtractPacketCommands<CreateRenderEntity>(pktInitLoading).empty());
        EXPECT_TRUE(ExtractPacketCommands<DestroyRenderEntity>(pktInitLoading).empty());
        EXPECT_TRUE(bridge.LiveEntities(actorIds).empty());
        EXPECT_TRUE(bridge.GetIssues().empty());
        EXPECT_GE(bridge.LastAppendEvaluatedActorCount(), 1u);
    }

    // Subsequent Append while still LOADING must re-evaluate the actor (out.keepDirty == true) without blocking.
    {
        FramePacket pktStillLoading;
        pktStillLoading.sequence = ++seq;
        ASSERT_FALSE(bridge.Append(pktStillLoading, kStageALodScene).has_value());
        EXPECT_FALSE(gate->timedOut.load(std::memory_order_acquire));
        EXPECT_GE(bridge.LastAppendEvaluatedActorCount(), 1u);
        EXPECT_TRUE(bridge.LiveEntities(actorIds).empty());
    }

    // 2. Finish v1 load -> RenderSceneBridge creates v1 entity with 1-level lodChain.
    gate->Release();
    AssetExecutor::Get()->WaitForAll();
    world->Tick(0.016f);

    FramePacket pktV1;
    pktV1.sequence = ++seq;
    ASSERT_FALSE(bridge.Append(pktV1, kStageALodScene).has_value());
    const auto createdV1 = ExtractPacketCommands<CreateRenderEntity>(pktV1);
    ASSERT_EQ(createdV1.size(), 1u);
    const RenderEntityRef liveV1Entity = createdV1.front().id;
    ASSERT_TRUE(liveV1Entity.entity.IsValid());
    ASSERT_TRUE(createdV1.front().mesh.has_value());
    ASSERT_EQ(createdV1.front().mesh->lodChain.size(), 1u);
    EXPECT_FLOAT_EQ(createdV1.front().mesh->lodChain[0].screenSizeThreshold, 0.5f);
    EXPECT_EQ(createdV1.front().mesh->lodChain[0].mesh.resource.product, mesh0Id);
    ASSERT_EQ(bridge.LiveEntities(actorIds).size(), 1u);
    EXPECT_EQ(bridge.LiveEntities(actorIds).front().id, liveV1Entity);

    // Steady-state frame evaluates 0 actors and emits 0 commands.
    {
        FramePacket pktSteady;
        pktSteady.sequence = ++seq;
        ASSERT_FALSE(bridge.Append(pktSteady, kStageALodScene).has_value());
        EXPECT_TRUE(pktSteady.commands.empty());
        EXPECT_EQ(bridge.LastAppendEvaluatedActorCount(), 0u);
    }

    // 3. Republish v2 under the SAME lodId, then gate v2's async reload in LOADING:
    // bridge MUST NOT block, MUST keep actor dirty, MUST NOT destroy liveV1Entity (PreservePendingComponent).
    ASSERT_TRUE(SaveLodGroup(lodId, {{0.85f, mesh0Id}, {0.20f, mesh1Id}}));
    gate->Arm();

    // Trigger async reload kick-off on ioPool and confirm worker is paused inside Load().
    EXPECT_EQ(lod->PollLodGroupNonBlocking(), ComponentPreparation::Preparing);
    ASSERT_TRUE(gate->WaitUntilEntered(1u));

    {
        const auto  t0 = std::chrono::steady_clock::now();
        FramePacket pktReloadPending1;
        pktReloadPending1.sequence = ++seq;
        ASSERT_FALSE(bridge.Append(pktReloadPending1, kStageALodScene).has_value());
        const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();

        EXPECT_FALSE(gate->timedOut.load(std::memory_order_acquire)) << "RenderSceneBridge blocked during LodGroup async hot-reload";
        EXPECT_LT(ms, 500);
        EXPECT_TRUE(ExtractPacketCommands<DestroyRenderEntity>(pktReloadPending1).empty());
        ASSERT_EQ(bridge.LiveEntities(actorIds).size(), 1u);
        EXPECT_EQ(bridge.LiveEntities(actorIds).front().id, liveV1Entity);
        EXPECT_TRUE(bridge.GetIssues().empty());
    }

    // Force an actor re-evaluation while v2 is still paused in LOADING: v1 entity remains preserved and actor stays dirty.
    lod->SetReceiveShadow(false);
    {
        const auto  t0 = std::chrono::steady_clock::now();
        FramePacket pktReloadPending2;
        pktReloadPending2.sequence = ++seq;
        ASSERT_FALSE(bridge.Append(pktReloadPending2, kStageALodScene).has_value());
        const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();

        EXPECT_FALSE(gate->timedOut.load(std::memory_order_acquire));
        EXPECT_LT(ms, 500);
        EXPECT_GE(bridge.LastAppendEvaluatedActorCount(), 1u);
        EXPECT_TRUE(ExtractPacketCommands<DestroyRenderEntity>(pktReloadPending2).empty());
        ASSERT_EQ(bridge.LiveEntities(actorIds).size(), 1u);
        EXPECT_EQ(bridge.LiveEntities(actorIds).front().id, liveV1Entity);
    }

    // Confirm out.keepDirty causes the next Append (with no external component mutations) to still evaluate the actor.
    {
        FramePacket pktReloadPending3;
        pktReloadPending3.sequence = ++seq;
        ASSERT_FALSE(bridge.Append(pktReloadPending3, kStageALodScene).has_value());
        EXPECT_FALSE(gate->timedOut.load(std::memory_order_acquire));
        EXPECT_GE(bridge.LastAppendEvaluatedActorCount(), 1u);
        EXPECT_TRUE(ExtractPacketCommands<DestroyRenderEntity>(pktReloadPending3).empty());
        ASSERT_EQ(bridge.LiveEntities(actorIds).size(), 1u);
        EXPECT_EQ(bridge.LiveEntities(actorIds).front().id, liveV1Entity);
    }

    // 4. Release gate -> async load finishes -> bridge cleanly updates liveV1Entity to v2's 2-level lodChain without blink.
    gate->Release();
    AssetExecutor::Get()->WaitForAll();
    world->Tick(0.016f);

    FramePacket pktV2;
    pktV2.sequence = ++seq;
    ASSERT_FALSE(bridge.Append(pktV2, kStageALodScene).has_value());
    EXPECT_TRUE(ExtractPacketCommands<DestroyRenderEntity>(pktV2).empty());
    ASSERT_EQ(bridge.LiveEntities(actorIds).size(), 1u);
    EXPECT_EQ(bridge.LiveEntities(actorIds).front().id, liveV1Entity);

    const auto meshUpdates = ExtractPacketCommands<SetRenderMesh>(pktV2);
    ASSERT_EQ(meshUpdates.size(), 1u);
    EXPECT_EQ(meshUpdates.front().id, liveV1Entity);
    const auto &chainV2 = meshUpdates.front().mesh.lodChain;
    ASSERT_EQ(chainV2.size(), 2u);
    EXPECT_FLOAT_EQ(chainV2[0].screenSizeThreshold, 0.85f);
    EXPECT_EQ(chainV2[0].mesh.resource.product, mesh0Id);
    EXPECT_FLOAT_EQ(chainV2[1].screenSizeThreshold, 0.20f);
    EXPECT_EQ(chainV2[1].mesh.resource.product, mesh1Id);
    EXPECT_FALSE(meshUpdates.front().mesh.receiveShadow);
    EXPECT_TRUE(bridge.GetIssues().empty());

    // After v2 settles, steady-state Append evaluates 0 actors.
    FramePacket pktV2Steady;
    pktV2Steady.sequence = ++seq;
    ASSERT_FALSE(bridge.Append(pktV2Steady, kStageALodScene).has_value());
    EXPECT_TRUE(pktV2Steady.commands.empty());
    EXPECT_EQ(bridge.LastAppendEvaluatedActorCount(), 0u);
}

TEST_F(StageALodAndBridgeBlindTest, RenderSceneBridgeReportsIssueImmediatelyWhenLodGroupFailsNonBlockingly)
{
    WorldPtr world = World::CreateWorld();
    Actor   *actor = world->CreateActor("BrokenLodActor");
    auto    *lod   = actor->AddComponent<LodGroupComponent>();
    ASSERT_NE(lod, nullptr);
    lod->SetLoadPolicy(AssetLoadPolicy::ProductsOnly);

    const Uuid missingId = Uuid::Create();
    lod->SetLodGroupUuid(missingId);
    AssetExecutor::Get()->WaitForAll();

    const auto        source = std::make_shared<SimpleMeshResourceSource>();
    RenderSceneBridge bridge{RendererInfo{.backend = API::VULKAN}, source};
    bridge.SetWorld(world.Get());

    FramePacket pkt;
    pkt.sequence = 1u;
    ASSERT_FALSE(bridge.Append(pkt, kStageALodScene).has_value());
    EXPECT_TRUE(ExtractPacketCommands<CreateRenderEntity>(pkt).empty());
    EXPECT_TRUE(bridge.LiveEntities(std::array<Uuid, 1>{actor->GetUuid()}).empty());
    ASSERT_FALSE(bridge.GetIssues().empty());
    EXPECT_EQ(bridge.GetIssues().front().code, RendererErrorCode::INVALID_ARGUMENT);
    EXPECT_NE(bridge.GetIssues().front().message.find("LodGroup"), std::string::npos) << bridge.GetIssues().front().message;
}
