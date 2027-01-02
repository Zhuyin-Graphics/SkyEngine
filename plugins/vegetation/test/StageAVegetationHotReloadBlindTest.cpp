//
// Blind specification tests for Stage A fail-safe VegetationComponent hot-reload:
// - VegetationComponent::GetLastLoadError() noexcept contract and error clearing
// - Preservation of live v1 instances, palette, and placement config on corrupt/unreadable bulk (instanceCount > 0)
// - Preservation of live v1 state on missing/failed asset resolution
// - Clean update on legitimately empty v3 (instanceCount == 0)
// - Clean recovery on valid v4 and error reset on CancelPreparation / detach
//

#include <core/file/FileSystem.h>
#include <core/math/Vector3.h>
#include <core/name/Name.h>
#include <core/shapes/AABB.h>
#include <core/util/Uuid.h>
#include <framework/asset/AssetExecutor.h>
#include <framework/asset/AssetManager.h>
#include <framework/asset/AssetProduct.h>
#include <framework/asset/AssetProductBundle.h>
#include <framework/asset/BulkIoService.h>
#include <framework/world/Actor.h>
#include <framework/world/TransformComponent.h>
#include <framework/world/World.h>
#include <vegetation/VegetationAsset.h>
#include <vegetation/VegetationComponentData.h>
#include <vegetation/VegetationSurface.h>
#include <vegetation/VegetationSystem.h>
#include <vegetation/VegetationTypes.h>
#include <vegetation/components/VegetationComponent.h>

#include <gtest/gtest.h>

#include <cmath>
#include <cstdint>
#include <filesystem>
#include <span>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

using namespace sky;
using namespace sky::vegetation;

static_assert(noexcept(std::declval<const VegetationComponent &>().GetLastLoadError()));
static_assert(std::is_same_v<decltype(std::declval<const VegetationComponent &>().GetLastLoadError()), const std::string &>);

namespace {

    inline uint64_t MakeTestCellKey(int32_t cellX, int32_t cellY)
    {
        return (static_cast<uint64_t>(static_cast<uint32_t>(cellX)) << 32) | static_cast<uint64_t>(static_cast<uint32_t>(cellY));
    }

    class FlatTestSurface final : public IVegetationSurfaceProvider {
    public:
        float cellSize = 8.f;

        bool SampleSurface(const Vector3 &, VegetationSurfaceSample &out) const override
        {
            out.height          = 0.f;
            out.normal          = VEC3_Y;
            out.layerWeights[0] = 1.f;
            out.valid           = true;
            return true;
        }

        float GetCellSize() const override
        {
            return cellSize;
        }

        void GetCellRange(const AABB &bounds, int32_t &minX, int32_t &minY, int32_t &maxX, int32_t &maxY) const override
        {
            minX = static_cast<int32_t>(std::floor(bounds.min.x / cellSize));
            minY = static_cast<int32_t>(std::floor(bounds.min.z / cellSize));
            maxX = static_cast<int32_t>(std::floor(bounds.max.x / cellSize));
            maxY = static_cast<int32_t>(std::floor(bounds.max.z / cellSize));
        }

        AABB GetCellBounds(int32_t cellX, int32_t cellY) const override
        {
            const float x0 = static_cast<float>(cellX) * cellSize;
            const float z0 = static_cast<float>(cellY) * cellSize;
            return AABB(Vector3(x0, -100.f, z0), Vector3(x0 + cellSize, 100.f, z0 + cellSize));
        }
    };

    VegetationAssetData MakeVegetationData(uint32_t                               biomeId,
                                           uint32_t                               seed,
                                           float                                  pointsPerSqM,
                                           const Uuid                            &speciesMeshId,
                                           const std::vector<VegetationInstance> &instances,
                                           std::vector<uint8_t>                  &outBulk)
    {
        VegetationAssetData data;
        data.version                     = VegetationAssetData::CURRENT_VERSION;
        data.config.seed                 = seed;
        data.config.pointsPerSquareMeter = pointsPerSqM;

        VegetationBiome biome;
        biome.id             = biomeId;
        biome.maxSlopeDeg    = 90.f;
        biome.layerIndex     = -1;
        biome.minLayerWeight = 0.f;
        biome.density        = 1.f;

        VegetationSpecies species;
        species.mesh           = speciesMeshId;
        species.density        = 1.f;
        species.scaleMin       = 0.9f;
        species.scaleMax       = 1.1f;
        species.rotationJitter = 360.f;
        biome.species.push_back(species);
        data.palette.biomes.push_back(biome);

        data.instances = instances;
        EXPECT_TRUE(PackVegetationBulk(data, outBulk));
        return data;
    }

    class StageAVegetationHotReloadBlindTest : public ::testing::Test {
    public:
        static void SetUpTestSuite()
        {
            RegisterVegetationAssetType();
        }

    protected:
        void SetUp() override
        {
            AssetExecutor::Get()->WaitForAll();
            ASSERT_TRUE(AssetManager::Get()->ResetRuntimeState());
            BulkIoService::Get()->EvictAllHandles();

            std::error_code ec;
            tempRoot = std::filesystem::temp_directory_path(ec) / ("sky_stagea_veg_" + Uuid::Create().ToString());
            ASSERT_FALSE(ec);
            bundleDir = tempRoot / "bundle";
            std::filesystem::create_directories(ToNativeFsPath(bundleDir), ec);
            ASSERT_FALSE(ec);

            bundleKey = "stagea-veg-" + Uuid::Create().ToString();
            bundleFs  = NativeFileSystem::Create(FilePath(bundleDir));
            AssetManager::Get()->MountOrReplaceProductBundle(bundleFs, bundleKey);
        }

        void TearDown() override
        {
            AssetExecutor::Get()->WaitForAll();
            EXPECT_TRUE(AssetManager::Get()->ResetRuntimeState());
            BulkIoService::Get()->EvictAllHandles();
            bundleFs.Reset(nullptr);
            if (!tempRoot.empty()) {
                std::error_code ec;
                std::filesystem::remove_all(ToNativeFsPath(tempRoot), ec);
            }
        }

        bool SaveVegetationProduct(const Uuid                            &vegId,
                                   uint32_t                               biomeId,
                                   uint32_t                               seed,
                                   float                                  pointsPerSqM,
                                   const Uuid                            &speciesMeshId,
                                   const std::vector<VegetationInstance> &instances) const
        {
            auto      *mgr   = AssetManager::Get();
            const auto raw   = mgr->CreateBuildAsset(vegId, Name(AssetTraits<VegetationAsset>::ASSET_TYPE.data()));
            const auto build = std::static_pointer_cast<Asset<VegetationAsset>>(raw);
            if (!build) {
                return false;
            }
            std::vector<uint8_t> bulk;
            build->Data() = MakeVegetationData(biomeId, seed, pointsPerSqM, speciesMeshId, instances, bulk);
            if (!bulk.empty()) {
                build->AddBulk(bulk.data(), bulk.size());
            }
            return static_cast<bool>(mgr->SaveAsset(build, bundleKey));
        }

        void PumpWorld(World &world) const
        {
            for (int i = 0; i < 4; ++i) {
                AssetExecutor::Get()->WaitForAll();
                world.Tick(0.016f);
            }
        }

        std::filesystem::path tempRoot;
        std::filesystem::path bundleDir;
        std::string           bundleKey;
        NativeFileSystemPtr   bundleFs;
        FlatTestSurface       surface;
    };

} // namespace

TEST_F(StageAVegetationHotReloadBlindTest, CorruptBulkAndMissingAssetPreserveV1StateWhileEmptyAndValidUpdatesSucceed)
{
    const Uuid vegId  = Uuid::Create();
    const Uuid meshV1 = Uuid::CreateWithSeed(7001u);
    const Uuid meshV2 = Uuid::CreateWithSeed(7002u);
    const Uuid meshV3 = Uuid::CreateWithSeed(7003u);
    const Uuid meshV4 = Uuid::CreateWithSeed(7004u);

    // 1. Valid v1: 2 explicit instances in cell (0,0), procedural generation (biome 11, seed 101) in cell (1,0).
    const std::vector<VegetationInstance> v1Explicit = {
        VegetationInstance{.position = Vector3(2.f, 0.f, 2.f), .rotation = 30.f, .scale = 1.75f, .biomeId = 11u, .speciesIndex = 0u},
        VegetationInstance{.position = Vector3(5.f, 0.f, 6.f), .rotation = 120.f, .scale = 1.25f, .biomeId = 11u, .speciesIndex = 0u},
    };
    ASSERT_TRUE(SaveVegetationProduct(vegId, 11u, 101u, 1.f, meshV1, v1Explicit));

    WorldPtr world  = World::CreateWorld();
    auto    *vegSys = new VegetationSystem();
    world->AddSubSystem(Name(VegetationSystem::NAME.data()), vegSys);
    vegSys->SetSurfaceProvider(&surface);
    vegSys->SetTaskSubmitter([](const CounterPtr<Task> &task) {
        ASSERT_NE(task, nullptr);
        task->RunSync();
    });

    Actor *actor = world->CreateActor("VegetationActor");
    ASSERT_NE(actor, nullptr);
    if (auto *tr = actor->GetComponent<TransformComponent>()) {
        tr->SetLocalTranslation(Vector3(4.f, 0.f, 4.f));
    }
    auto *comp = actor->AddComponent<VegetationComponent>();
    ASSERT_NE(comp, nullptr);
    EXPECT_TRUE(comp->GetLastLoadError().empty());

    ASSERT_TRUE(comp->EditData(
        [&](VegetationComponentData &d) {
            d.vegetationAsset = AssetRef<VegetationAsset>(vegId);
            d.loadRadius      = 15.f;
            d.unloadRadius    = 23.f;
            d.loadBudget      = 64u;
        },
        "vegetationAsset"));

    PumpWorld(*world);

    EXPECT_TRUE(comp->GetLastLoadError().empty());
    ASSERT_TRUE(vegSys->IsCellLoaded(0, 0));
    ASSERT_TRUE(vegSys->IsCellLoaded(1, 0));

    const uint64_t cell00Key = MakeTestCellKey(0, 0);
    const uint64_t cell10Key = MakeTestCellKey(1, 0);

    const auto &cellsAfterV1 = vegSys->GetLoadedCells();
    ASSERT_TRUE(cellsAfterV1.contains(cell00Key));
    ASSERT_TRUE(cellsAfterV1.contains(cell10Key));

    const auto &cell00V1 = cellsAfterV1.at(cell00Key).instances;
    ASSERT_EQ(cell00V1.size(), 2u);
    EXPECT_FLOAT_EQ(cell00V1[0].position.x, 2.f);
    EXPECT_FLOAT_EQ(cell00V1[0].scale, 1.75f);
    EXPECT_EQ(cell00V1[0].biomeId, 11u);
    EXPECT_FLOAT_EQ(cell00V1[1].position.z, 6.f);
    EXPECT_EQ(cell00V1[1].biomeId, 11u);

    const std::vector<VegetationInstance> cell10V1Snapshot = cellsAfterV1.at(cell10Key).instances;
    ASSERT_FALSE(cell10V1Snapshot.empty());
    for (const auto &inst : cell10V1Snapshot) {
        EXPECT_EQ(inst.biomeId, 11u);
    }

    // 2. Hot-reload v2 declaring instanceCount > 0 (3 instances) with unreadable/truncated bulk on disk
    //    and empty inline `instances`: MUST set GetLastLoadError() and preserve v1 live instances, palette, and config!
    const std::vector<VegetationInstance> v2Explicit = {
        VegetationInstance{.position = Vector3(1.f, 0.f, 1.f), .rotation = 0.f, .scale = 3.f, .biomeId = 22u, .speciesIndex = 0u},
        VegetationInstance{.position = Vector3(2.f, 0.f, 3.f), .rotation = 0.f, .scale = 3.f, .biomeId = 22u, .speciesIndex = 0u},
        VegetationInstance{.position = Vector3(3.f, 0.f, 2.f), .rotation = 0.f, .scale = 3.f, .biomeId = 22u, .speciesIndex = 0u},
    };
    ASSERT_TRUE(SaveVegetationProduct(vegId, 22u, 202u, 2.f, meshV2, v2Explicit));

    // Preload v2 header into AssetManager cache while lazy bulk points to disk, then truncate bulk tail on disk.
    const auto v2Loaded = AssetManager::Get()->LoadAsset<VegetationAsset>(vegId, AssetLoadPolicy::ProductsOnly);
    ASSERT_NE(v2Loaded, nullptr);
    v2Loaded->BlockUntilLoaded();
    ASSERT_TRUE(v2Loaded->IsLoaded());
    ASSERT_EQ(v2Loaded->Data().instanceCount, 3u);
    ASSERT_TRUE(v2Loaded->Data().instances.empty());

    BulkIoService::Get()->EvictAllHandles();
    const std::filesystem::path v2BinPath = bundleDir / ProductFilePath(vegId).GetStr();
    std::error_code             ec;
    const uint64_t              v2FileSize = std::filesystem::file_size(ToNativeFsPath(v2BinPath), ec);
    ASSERT_FALSE(ec);
    ASSERT_GT(v2FileSize, VegetationAssetData::PACKED_INSTANCE_BYTES);
    std::filesystem::resize_file(ToNativeFsPath(v2BinPath), v2FileSize - VegetationAssetData::PACKED_INSTANCE_BYTES, ec);
    ASSERT_FALSE(ec);

    // Confirm ReadVegetationInstances now fails on the LOADED v2 asset with empty inline instances.
    std::vector<VegetationInstance> probe;
    ASSERT_FALSE(ReadVegetationInstances(*v2Loaded, v2Loaded->Data(), probe));

    PumpWorld(*world);

    EXPECT_FALSE(comp->GetLastLoadError().empty()) << "Corrupt v2 bulk must populate GetLastLoadError()";

    // Live v1 explicit instances in cell (0,0) must remain completely intact (NOT wiped!).
    ASSERT_TRUE(vegSys->IsCellLoaded(0, 0));
    const auto &cell00AfterCorrupt = vegSys->GetLoadedCells().at(cell00Key).instances;
    ASSERT_EQ(cell00AfterCorrupt.size(), 2u);
    EXPECT_FLOAT_EQ(cell00AfterCorrupt[0].position.x, 2.f);
    EXPECT_FLOAT_EQ(cell00AfterCorrupt[0].scale, 1.75f);
    EXPECT_EQ(cell00AfterCorrupt[0].biomeId, 11u);
    EXPECT_FLOAT_EQ(cell00AfterCorrupt[1].position.z, 6.f);
    EXPECT_EQ(cell00AfterCorrupt[1].biomeId, 11u);

    // Regenerate procedural cell (1,0) to prove v1's palette (biome 11) and placement config (seed 101) were NOT clobbered!
    vegSys->NotifyRegionChanged(surface.GetCellBounds(1, 0));
    vegSys->Update();
    vegSys->Update();
    ASSERT_TRUE(vegSys->IsCellLoaded(1, 0));
    const auto &cell10AfterCorrupt = vegSys->GetLoadedCells().at(cell10Key).instances;
    ASSERT_EQ(cell10AfterCorrupt.size(), cell10V1Snapshot.size());
    for (size_t i = 0u; i < cell10V1Snapshot.size(); ++i) {
        EXPECT_EQ(cell10AfterCorrupt[i].biomeId, 11u);
        EXPECT_FLOAT_EQ(cell10AfterCorrupt[i].position.x, cell10V1Snapshot[i].position.x);
        EXPECT_FLOAT_EQ(cell10AfterCorrupt[i].position.z, cell10V1Snapshot[i].position.z);
    }

    // 3. Hot-reload missing/failed asset: removes product, bumps generation -> GetLastLoadError() non-empty and v1 state preserved.
    AssetManager::Get()->RemoveProductsFromWritableBundles(std::span<const Uuid>(&vegId, 1u));
    PumpWorld(*world);

    EXPECT_FALSE(comp->GetLastLoadError().empty()) << "Missing asset product must populate GetLastLoadError()";
    ASSERT_TRUE(vegSys->IsCellLoaded(0, 0));
    const auto &cell00AfterMissing = vegSys->GetLoadedCells().at(cell00Key).instances;
    ASSERT_EQ(cell00AfterMissing.size(), 2u);
    EXPECT_EQ(cell00AfterMissing[0].biomeId, 11u);
    EXPECT_FLOAT_EQ(cell00AfterMissing[0].scale, 1.75f);

    // 4. Hot-reload legitimately empty v3 (instanceCount == 0, biome 33, seed 303):
    //    succeeds, clears GetLastLoadError(), and updates VegetationSystem to v3!
    ASSERT_TRUE(SaveVegetationProduct(vegId, 33u, 303u, 1.f, meshV3, {}));
    PumpWorld(*world);

    EXPECT_TRUE(comp->GetLastLoadError().empty()) << "Legitimately empty v3 should succeed and clear GetLastLoadError()";
    ASSERT_TRUE(vegSys->IsCellLoaded(0, 0));
    const auto &cell00AfterV3 = vegSys->GetLoadedCells().at(cell00Key).instances;
    ASSERT_FALSE(cell00AfterV3.empty());
    for (const auto &inst : cell00AfterV3) {
        EXPECT_EQ(inst.biomeId, 33u);
    }

    // 5. Hot-reload valid v4 (1 explicit instance, biome 44, scale 2.5): recovers cleanly and clears GetLastLoadError().
    const std::vector<VegetationInstance> v4Explicit = {
        VegetationInstance{.position = Vector3(3.f, 0.f, 3.f), .rotation = 90.f, .scale = 2.5f, .biomeId = 44u, .speciesIndex = 0u},
    };
    ASSERT_TRUE(SaveVegetationProduct(vegId, 44u, 404u, 1.f, meshV4, v4Explicit));
    PumpWorld(*world);

    EXPECT_TRUE(comp->GetLastLoadError().empty());
    ASSERT_TRUE(vegSys->IsCellLoaded(0, 0));
    const auto &cell00AfterV4 = vegSys->GetLoadedCells().at(cell00Key).instances;
    ASSERT_EQ(cell00AfterV4.size(), 1u);
    EXPECT_FLOAT_EQ(cell00AfterV4[0].position.x, 3.f);
    EXPECT_FLOAT_EQ(cell00AfterV4[0].position.z, 3.f);
    EXPECT_FLOAT_EQ(cell00AfterV4[0].rotation, 90.f);
    EXPECT_FLOAT_EQ(cell00AfterV4[0].scale, 2.5f);
    EXPECT_EQ(cell00AfterV4[0].biomeId, 44u);
}

TEST_F(StageAVegetationHotReloadBlindTest, DirectRecoveryFromFailedStateAndErrorClearingOnResetAndDetach)
{
    const Uuid vegId  = Uuid::Create();
    const Uuid meshOk = Uuid::CreateWithSeed(7010u);

    WorldPtr world  = World::CreateWorld();
    auto    *vegSys = new VegetationSystem();
    world->AddSubSystem(Name(VegetationSystem::NAME.data()), vegSys);
    vegSys->SetSurfaceProvider(&surface);
    vegSys->SetTaskSubmitter([](const CounterPtr<Task> &task) {
        ASSERT_NE(task, nullptr);
        task->RunSync();
    });

    Actor *actor = world->CreateActor("VegRecoveryActor");
    ASSERT_NE(actor, nullptr);
    auto *comp = actor->AddComponent<VegetationComponent>();
    ASSERT_NE(comp, nullptr);

    // 1. Point directly at a missing product -> GetLastLoadError() becomes non-empty.
    ASSERT_TRUE(comp->EditData(
        [&](VegetationComponentData &d) {
            d.vegetationAsset = AssetRef<VegetationAsset>(vegId);
            d.loadRadius      = 15.f;
            d.unloadRadius    = 23.f;
            d.loadBudget      = 64u;
        },
        "vegetationAsset"));
    PumpWorld(*world);
    EXPECT_FALSE(comp->GetLastLoadError().empty());

    // 2. CancelPreparation() clears GetLastLoadError().
    comp->CancelPreparation();
    EXPECT_TRUE(comp->GetLastLoadError().empty());

    // 3. Re-trigger missing load failure, then publish valid product -> automatic recovery clears GetLastLoadError().
    ASSERT_TRUE(comp->EditData([&](VegetationComponentData &d) { d.vegetationAsset = AssetRef<VegetationAsset>(vegId); }, "vegetationAsset"));
    PumpWorld(*world);
    EXPECT_FALSE(comp->GetLastLoadError().empty());

    const std::vector<VegetationInstance> recoveredInstances = {
        VegetationInstance{.position = Vector3(1.f, 0.f, 1.f), .rotation = 15.f, .scale = 1.5f, .biomeId = 55u, .speciesIndex = 0u},
    };
    ASSERT_TRUE(SaveVegetationProduct(vegId, 55u, 505u, 1.f, meshOk, recoveredInstances));
    PumpWorld(*world);

    EXPECT_TRUE(comp->GetLastLoadError().empty());
    ASSERT_TRUE(vegSys->IsCellLoaded(0, 0));
    const auto &cell00 = vegSys->GetLoadedCells().at(MakeTestCellKey(0, 0)).instances;
    ASSERT_EQ(cell00.size(), 1u);
    EXPECT_EQ(cell00[0].biomeId, 55u);
    EXPECT_FLOAT_EQ(cell00[0].scale, 1.5f);

    // 4. Fail again via missing UUID and verify detaching from world clears GetLastLoadError().
    const Uuid missingOther = Uuid::Create();
    ASSERT_TRUE(comp->EditData([&](VegetationComponentData &d) { d.vegetationAsset = AssetRef<VegetationAsset>(missingOther); }, "vegetationAsset"));
    PumpWorld(*world);
    EXPECT_FALSE(comp->GetLastLoadError().empty());

    const auto detached = world->DetachFromWorld(actor);
    ASSERT_NE(detached, nullptr);
    EXPECT_TRUE(comp->GetLastLoadError().empty());
}

TEST_F(StageAVegetationHotReloadBlindTest, MissingAssetHotReloadFromHealthyV1ReportsErrorAndPreservesLiveState)
{
    const Uuid vegId  = Uuid::Create();
    const Uuid meshV1 = Uuid::CreateWithSeed(7020u);
    const Uuid meshV2 = Uuid::CreateWithSeed(7021u);

    const std::vector<VegetationInstance> v1Explicit = {
        VegetationInstance{.position = Vector3(2.f, 0.f, 3.f), .rotation = 45.f, .scale = 1.6f, .biomeId = 71u, .speciesIndex = 0u},
    };
    ASSERT_TRUE(SaveVegetationProduct(vegId, 71u, 701u, 1.f, meshV1, v1Explicit));

    WorldPtr world  = World::CreateWorld();
    auto    *vegSys = new VegetationSystem();
    world->AddSubSystem(Name(VegetationSystem::NAME.data()), vegSys);
    vegSys->SetSurfaceProvider(&surface);
    vegSys->SetTaskSubmitter([](const CounterPtr<Task> &task) {
        ASSERT_NE(task, nullptr);
        task->RunSync();
    });

    Actor *actor = world->CreateActor("VegMissingReloadActor");
    ASSERT_NE(actor, nullptr);
    if (auto *tr = actor->GetComponent<TransformComponent>()) {
        tr->SetLocalTranslation(Vector3(4.f, 0.f, 4.f));
    }
    auto *comp = actor->AddComponent<VegetationComponent>();
    ASSERT_NE(comp, nullptr);

    ASSERT_TRUE(comp->EditData(
        [&](VegetationComponentData &d) {
            d.vegetationAsset = AssetRef<VegetationAsset>(vegId);
            d.loadRadius      = 15.f;
            d.unloadRadius    = 23.f;
            d.loadBudget      = 64u;
        },
        "vegetationAsset"));
    PumpWorld(*world);

    ASSERT_TRUE(comp->GetLastLoadError().empty());
    ASSERT_TRUE(vegSys->IsCellLoaded(0, 0));
    const auto &cell00V1 = vegSys->GetLoadedCells().at(MakeTestCellKey(0, 0)).instances;
    ASSERT_EQ(cell00V1.size(), 1u);
    EXPECT_EQ(cell00V1[0].biomeId, 71u);
    EXPECT_FLOAT_EQ(cell00V1[0].scale, 1.6f);

    // Delete the product to trigger an asset-resolution failure during hot-reload from healthy v1.
    AssetManager::Get()->RemoveProductsFromWritableBundles(std::span<const Uuid>(&vegId, 1u));
    PumpWorld(*world);

    EXPECT_FALSE(comp->GetLastLoadError().empty()) << "Missing product hot-reload must set GetLastLoadError()";
    ASSERT_TRUE(vegSys->IsCellLoaded(0, 0));
    const auto &cell00Preserved = vegSys->GetLoadedCells().at(MakeTestCellKey(0, 0)).instances;
    ASSERT_EQ(cell00Preserved.size(), 1u);
    EXPECT_EQ(cell00Preserved[0].biomeId, 71u);
    EXPECT_FLOAT_EQ(cell00Preserved[0].scale, 1.6f);

    // Republish a valid v2 asset -> recovers and clears GetLastLoadError().
    const std::vector<VegetationInstance> v2Explicit = {
        VegetationInstance{.position = Vector3(4.f, 0.f, 4.f), .rotation = 15.f, .scale = 2.2f, .biomeId = 72u, .speciesIndex = 0u},
    };
    ASSERT_TRUE(SaveVegetationProduct(vegId, 72u, 702u, 1.f, meshV2, v2Explicit));
    PumpWorld(*world);

    EXPECT_TRUE(comp->GetLastLoadError().empty());
    ASSERT_TRUE(vegSys->IsCellLoaded(0, 0));
    const auto &cell00V2 = vegSys->GetLoadedCells().at(MakeTestCellKey(0, 0)).instances;
    ASSERT_EQ(cell00V2.size(), 1u);
    EXPECT_EQ(cell00V2[0].biomeId, 72u);
    EXPECT_FLOAT_EQ(cell00V2[0].scale, 2.2f);
}
