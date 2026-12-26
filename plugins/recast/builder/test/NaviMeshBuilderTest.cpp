//
// Created on 2026/12/13.
//

#include <builder/navigation/NaviMeshBuilder.h>

#include <content/assets/WorldAsset.h>
#include <content/assets/WorldSource.h>
#include <content/scene/SceneStage.h>
#include <core/file/FileSystem.h>
#include <framework/asset/AssetDataBase.h>
#include <framework/asset/AssetManager.h>
#include <framework/asset/AssetProductBundle.h>
#include <framework/compression/Compressor.h>
#include <framework/serialization/JsonArchive.h>
#include <framework/world/TransformComponent.h>
#include <framework/world/World.h>
#include <framework/world/WorldSubSystemRegistry.h>
#include <navigation/INavigationSystem.h>
#include <navigation/NaviGeometryProvider.h>
#include <navigation/NaviMeshAsset.h>
#include <navigation/NaviMeshFactory.h>
#include <navigation/NaviMeshSource.h>
#include <navigation/NavigationSystem.h>
#include <recast/NavigationSubSystemConfig.h>
#include <recast/RecastNavCrowd.h>
#include <recast/RecastNaviMesh.h>
#include <recast/RecastNaviMeshGenerator.h>
#include <recast/RecastQueryFilter.h>

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cstring>
#include <filesystem>

using namespace sky;
using namespace sky::ai;
using namespace sky::builder;

namespace {
    class CopyCompressor final : public ICompressor {
    public:
        uint32_t CompressBound(uint32_t size) override { return size; }
        CompressResult Compress(const std::span<const uint8_t> &input, const std::span<uint8_t> &output, uint32_t) override
        {
            if (input.size() > output.size())
                return {false, 0};
            std::memcpy(output.data(), input.data(), input.size());
            return {true, static_cast<uint32_t>(input.size())};
        }
        CompressResult DeCompress(const std::span<const uint8_t> &input, const std::span<uint8_t> &output, uint32_t flags) override
        {
            return Compress(input, output, flags);
        }
    };

    class BuilderRecastFactory final : public NaviMeshFactory::Impl {
    public:
        NaviMesh          *CreateNaviMesh() override { return new RecastNaviMesh(); }
        NaviMeshGenerator *CreateGenerator() override { return new RecastNaviMeshGenerator(); }
        NaviQueryFilter   *CreateQueryFilter() override { return new RecastQueryFilter(); }
        INavCrowd         *CreateCrowd() override { return new RecastNavCrowd(); }
    };

    class NaviMeshBuilderTest : public testing::Test {
    protected:
        void SetUp() override
        {
            root = std::filesystem::temp_directory_path() / ("sky_nav_builder_test_" + Uuid::Create().ToString());
            std::filesystem::create_directories(root / "assets");
            std::filesystem::create_directories(root / "products");

            workspaceFs = new NativeFileSystem(FilePath((root / "assets").string()));
            productsFs  = new NativeFileSystem(FilePath((root / "products").string()));

            AssetDataBase::Get()->SetWorkSpaceFs(workspaceFs);
            AssetManager::Get()->SetWorkFileSystem(new NativeFileSystem(FilePath(root.string())));
            AssetManager::Get()->AddAssetProductBundle(new AssetProductBundle(productsFs, "test"));

            CompressionManager::Get()->SetEnabled(CompressionMethod::LZ4, true);
            CompressionManager::Get()->Register(CompressionMethod::LZ4, new CopyCompressor());
            NaviMeshFactory::Get()->Register(new BuilderRecastFactory());

            // Register a purely headless cook geometry collector (zero Navigation/Physics runtime subsystems).
            upstreamDummyUuid = Uuid::Create();
            const Uuid dummyId = upstreamDummyUuid;
            NaviCookGeometryRegistry::Get().Register(
                MakeComponentTypeId("TransformComponent"),
                [](const Any &, const Transform &worldXf, const AABB &, const ProductBundleKey &, INaviGeometrySink &sink, std::string &) {
                    const std::array<Vector3, 4> localVerts = {
                        Vector3(-20.f, 0.f, -20.f),
                        Vector3(20.f, 0.f, -20.f),
                        Vector3(20.f, 0.f, 20.f),
                        Vector3(-20.f, 0.f, 20.f),
                    };
                    std::array<Vector3, 4> worldVerts;
                    for (size_t i = 0; i < 4; ++i) {
                        worldVerts[i] = worldXf.Translate(localVerts[i]);
                    }
                    const std::array<uint32_t, 6> idx = {0, 2, 1, 0, 3, 2};
                    sink.AddTriangles(worldVerts.data(), 4, idx.data(), 6);
                    return true;
                },
                [dummyId](const Any &, std::vector<Uuid> &outUpstream) { outUpstream.push_back(dummyId); });
        }

        void TearDown() override
        {
            TaskExecutor::Get()->WaitForAll();
            NaviCookGeometryRegistry::Get().Unregister(MakeComponentTypeId("TransformComponent"));
            NaviMeshFactory::Get()->UnRegister();
            CompressionManager::Get()->UnRegister(CompressionMethod::LZ4);
            AssetDataBase::Get()->SetWorkSpaceFs(nullptr);
            std::error_code ec;
            std::filesystem::remove_all(root, ec);
        }

        FilePtr WriteNavSource(const std::string &relPath, const NaviMeshSourceData &src)
        {
            auto file = workspaceFs->CreateOrOpenFile(FilePath(relPath));
            EXPECT_NE(file, nullptr);
            auto              oa = file->WriteAsArchive();
            JsonOutputArchive json(*oa);
            json.SaveValueObject(src);
            return file;
        }

        std::filesystem::path root;
        NativeFileSystemPtr   workspaceFs;
        NativeFileSystemPtr   productsFs;
        Uuid                  upstreamDummyUuid;
        NaviMeshBuilder       builder;
    };
} // namespace

TEST_F(NaviMeshBuilderTest, RejectsInvalidExportModeAndPathTraversal)
{
    AssetBuilder  &base = builder;
    AssetSourcePtr info = new AssetSourceInfo();
    info->uuid          = Uuid::Create();

    NaviMeshSourceData badMode;
    badMode.scene      = "level.world";
    badMode.exportMode = static_cast<uint32_t>(NaviMeshExportMode::END);
    AssetBuildRequest req;
    req.file      = WriteNavSource("bad_mode.navmesh", badMode);
    req.assetInfo = info;
    req.target    = "test";
    AssetBuildResult res;
    base.Request(req, res);
    EXPECT_EQ(res.retCode, AssetBuildRetCode::FAILED);
    EXPECT_FALSE(res.error.empty());

    NaviMeshSourceData escape;
    escape.scene      = "../outside.world";
    escape.exportMode = 0;
    req.file          = WriteNavSource("escape.navmesh", escape);
    base.Request(req, res);
    EXPECT_EQ(res.retCode, AssetBuildRetCode::FAILED);
    EXPECT_NE(res.error.find("escapes"), std::string::npos);

    BuildInputManifest escapeManifest;
    SourceReadView     escapeView{workspaceFs, FilePath("escape.navmesh"), "workspace", Uuid::Create(), nullptr};
    EXPECT_FALSE(base.GatherBuildInputs(escapeView, escapeManifest));
}

TEST_F(NaviMeshBuilderTest, CollectsReferencedSceneInputAndCooksTiledAndFullProductsHeadlessly)
{
    // Verify Navigation runtime subsystem is NOT required for offline headless baking.
    ASSERT_FALSE(WorldSubSystemRegistry::Get().IsRegistered(Name(INavigationSystem::NAME.data())));

    AssetBuilder &base       = builder;
    WorldPtr      sceneWorld = World::CreateWorld();
    auto         *floorActor = sceneWorld->CreateActor("Floor");
    ASSERT_NE(floorActor, nullptr);
    floorActor->AddComponent<TransformComponent>();
    {
        auto worldFile = workspaceFs->CreateOrOpenFile(FilePath("level.world"));
        ASSERT_NE(worldFile, nullptr);
        auto              oa = worldFile->WriteAsArchive();
        JsonOutputArchive json(*oa);
        SaveWorldJson(*sceneWorld, json);
    }

    NaviMeshSourceData src;
    src.scene      = "level.world";
    src.cellSize   = 0.3f;
    src.cellHeight = 0.25f;
    src.tileSize   = 10.f; // Exercises 10.0 / 0.3 exact tileVoxels rounding!
    src.boundsMinX = -20.f;
    src.boundsMinY = -2.f;
    src.boundsMinZ = -20.f;
    src.boundsMaxX = 20.f;
    src.boundsMaxY = 4.f;
    src.boundsMaxZ = 20.f;
    src.exportMode = static_cast<uint32_t>(NaviMeshExportMode::Tiled);

    auto file = WriteNavSource("level.navmesh", src);

    BuildInputManifest additionalManifest;
    SourceReadView     levelView{workspaceFs, FilePath("level.navmesh"), "workspace", Uuid::Create(), nullptr};
    ASSERT_TRUE(base.GatherBuildInputs(levelView, additionalManifest));
    ASSERT_EQ(additionalManifest.auxiliaryFiles.size(), 1u);
    EXPECT_EQ(additionalManifest.auxiliaryFiles[0].GetStr(), "level.world");
    EXPECT_NE(std::find(additionalManifest.upstreamProducts.begin(), additionalManifest.upstreamProducts.end(), upstreamDummyUuid),
              additionalManifest.upstreamProducts.end());

    AssetSourcePtr info = new AssetSourceInfo();
    info->uuid          = Uuid::Create();
    AssetBuildRequest req;
    req.file      = file;
    req.assetInfo = info;
    req.target    = "test";
    AssetBuildResult res;
    base.Request(req, res);
    ASSERT_EQ(res.retCode, AssetBuildRetCode::SUCCESS) << res.error;

    // Reload cooked tiled v3 Bulk product and verify pathfinding works.
    AssetManager::Get()->RefreshProductIndex();
    auto cooked = AssetManager::Get()->LoadAsset<NaviMesh>(info->uuid, AssetLoadPolicy::ProductsOnly);
    ASSERT_NE(cooked, nullptr);
    cooked->BlockUntilLoaded();
    ASSERT_TRUE(cooked->IsLoaded());
    EXPECT_EQ(cooked->Data().params.version, NaviMeshBuildParams::CURRENT_VERSION);
    EXPECT_EQ(cooked->Data().params.tileVoxels, 33);
    EXPECT_TRUE(cooked->Data().tiles.empty());
    EXPECT_GT(cooked->Data().tileTable.size(), 0u);
    auto mesh = CreateNaviMeshFromAsset(cooked);
    ASSERT_NE(mesh, nullptr);
    auto     filter = NaviMeshFactory::Get()->CreateQueryFilter();
    NaviPath path;
    EXPECT_EQ(mesh->QueryPath({-12.f, 0.f, 0.f}, {12.f, 0.f, 0.f}, filter, {}, path), NaviQueryResult::SUCCESS);

    // Verify Bulk streaming mode in NavigationSystem::Init loads only nearby tiles on demand.
    NavigationSubSystemConfig streamCfg;
    streamCfg.navMeshAsset        = TaggedAssetRef<"NaviMesh">(info->uuid);
    streamCfg.streaming           = true;
    streamCfg.streamingLoadRadius = 40.f;
    streamCfg.streamingUnloadRadius = 60.f;
    streamCfg.loadBudgetPerTick   = 64;
    NavigationSystem streamSys;
    std::string      streamErr;
    ASSERT_TRUE(streamSys.Init(streamCfg, streamErr)) << streamErr;
    WorldPtr streamWorld = World::CreateWorld();
    static_cast<IWorldSubSystem &>(streamSys).OnAttachToWorld(*streamWorld);
    streamSys.SetStreamingFocus({0.f, 0.f, 0.f});
    static_cast<IWorldSubSystem &>(streamSys).Tick(0.f);
    EXPECT_GT(streamSys.GetLoadedTileCount(), 0u);
    NaviPath streamedPath;
    EXPECT_EQ(streamSys.GetNaviMesh()->QueryPath({-12.f, 0.f, 0.f}, {12.f, 0.f, 0.f}, filter, {}, streamedPath), NaviQueryResult::SUCCESS);
    static_cast<IWorldSubSystem &>(streamSys).OnDetachFromWorld(*streamWorld);

    // Full export mode also cooks cleanly into v3 Bulk.
    src.exportMode          = static_cast<uint32_t>(NaviMeshExportMode::Full);
    auto           fullFile = WriteNavSource("level_full.navmesh", src);
    AssetSourcePtr fullInfo = new AssetSourceInfo();
    fullInfo->uuid          = Uuid::Create();
    req.file                = fullFile;
    req.assetInfo           = fullInfo;
    base.Request(req, res);
    ASSERT_EQ(res.retCode, AssetBuildRetCode::SUCCESS) << res.error;

    AssetManager::Get()->RefreshProductIndex();
    auto cookedFull = AssetManager::Get()->LoadAsset<NaviMesh>(fullInfo->uuid, AssetLoadPolicy::ProductsOnly);
    ASSERT_NE(cookedFull, nullptr);
    cookedFull->BlockUntilLoaded();
    ASSERT_TRUE(cookedFull->IsLoaded());
    EXPECT_TRUE(cookedFull->Data().fullData.empty());
    EXPECT_GT(cookedFull->Data().fullDataSize, 0u);
    auto fullMesh = CreateNaviMeshFromAsset(cookedFull);
    ASSERT_NE(fullMesh, nullptr);
    NaviPath fullPath;
    EXPECT_EQ(fullMesh->QueryPath({-12.f, 0.f, 0.f}, {12.f, 0.f, 0.f}, filter, {}, fullPath), NaviQueryResult::SUCCESS);
}

TEST_F(NaviMeshBuilderTest, CooksStreamingCellActorsAndNonWorldSceneWithoutDependencyCycle)
{
    AssetBuilder &base = builder;

    // Register a non-.world scene whose floor actor lives inside a streaming cell (decoded.cells[0].actors).
    const Uuid navUuid = Uuid::Create();
    {
        auto sceneFile = workspaceFs->CreateOrOpenFile(FilePath("usd_level.usda"));
        ASSERT_NE(sceneFile, nullptr);
        auto oa = sceneFile->WriteAsArchive();
        oa->SaveRaw("#usda 1.0\n", 10);
    }
    const auto sceneSource = AssetDataBase::Get()->RegisterAsset(FilePath("usd_level.usda"), false);
    ASSERT_NE(sceneSource, nullptr);

    NavigationSubSystemConfig navCfg;
    navCfg.navMeshAsset = TaggedAssetRef<"NaviMesh">(navUuid);

    WorldCookInput cookInput;
    cookInput.subSystems.push_back({std::string(INavigationSystem::NAME), true, Any(std::in_place_type<NavigationSubSystemConfig>, navCfg)});
    cookInput.roots.push_back({navUuid, std::string(AssetTraits<NaviMesh>::ASSET_TYPE)});

    WorldCookActor cellFloor;
    cellFloor.uuid = Uuid::Create();
    cellFloor.name = "CellFloor";
    cellFloor.components.push_back({MakeComponentTypeId("TransformComponent"), Any(std::in_place_type<TransformData>)});

    WorldCookCell cell;
    cell.id = Uuid::Create();
    cell.actors.push_back(std::move(cellFloor));
    cookInput.cells.push_back(std::move(cell));

    WorldAssetData cookedWorldData;
    std::string    worldErr;
    ASSERT_TRUE(CookWorldData(cookInput, cookedWorldData, worldErr)) << worldErr;

    auto cookedWorldAsset = std::static_pointer_cast<Asset<World>>(
        AssetManager::Get()->CreateBuildAsset(sceneSource->uuid, Name(AssetTraits<World>::ASSET_TYPE.data())));
    ASSERT_NE(cookedWorldAsset, nullptr);
    cookedWorldAsset->Data() = cookedWorldData;
    const auto savedWorld    = AssetManager::Get()->SaveAsset(cookedWorldAsset, "test");
    ASSERT_TRUE(static_cast<bool>(savedWorld)) << savedWorld.Describe();

    NaviMeshSourceData src;
    src.scene      = "usd_level.usda";
    src.cellSize   = 0.3f;
    src.cellHeight = 0.25f;
    src.tileSize   = 10.f;
    src.boundsMinX = -20.f;
    src.boundsMinY = -2.f;
    src.boundsMinZ = -20.f;
    src.boundsMaxX = 20.f;
    src.boundsMaxY = 4.f;
    src.boundsMaxZ = 20.f;
    src.exportMode = static_cast<uint32_t>(NaviMeshExportMode::Tiled);

    AssetSourcePtr navInfo = new AssetSourceInfo();
    navInfo->uuid          = navUuid;
    AssetBuildRequest req;
    req.file      = WriteNavSource("usd_level.navmesh", src);
    req.assetInfo = navInfo;
    req.target    = "test";
    AssetBuildResult res;
    base.Request(req, res);
    ASSERT_EQ(res.retCode, AssetBuildRetCode::SUCCESS) << res.error;

    // Runtime NavigationSystem::Init loads the cooked v3 Bulk navMeshAsset and finds a path across the cell floor.
    AssetManager::Get()->RefreshProductIndex();
    NavigationSystem runtimeNav;
    std::string      initErr;
    ASSERT_TRUE(runtimeNav.Init(navCfg, initErr)) << initErr;
    ASSERT_NE(runtimeNav.GetNaviMesh(), nullptr);
    auto     filter = NaviMeshFactory::Get()->CreateQueryFilter();
    NaviPath path;
    EXPECT_EQ(runtimeNav.GetNaviMesh()->QueryPath({-10.f, 0.f, 0.f}, {10.f, 0.f, 0.f}, filter, {}, path), NaviQueryResult::SUCCESS);

    // SaveWorldJson persists subsystem navMeshAsset references in assetRoots.
    WorldPtr jsonWorld = World::CreateWorld();
    jsonWorld->GetMutableWorldDesc()->subSystems.push_back(
        {Name(INavigationSystem::NAME.data()), Any(std::in_place_type<NavigationSubSystemConfig>, navCfg), true});
    {
        auto wf = workspaceFs->CreateOrOpenFile(FilePath("refs_check.world"));
        ASSERT_NE(wf, nullptr);
        auto              oa = wf->WriteAsArchive();
        JsonOutputArchive json(*oa);
        SaveWorldJson(*jsonWorld, json);
    }
    auto        rf = workspaceFs->OpenFile(FilePath("refs_check.world"));
    std::string rawJson;
    ASSERT_TRUE(rf->ReadString(rawJson));
    EXPECT_NE(rawJson.find(navUuid.ToString()), std::string::npos);
    EXPECT_NE(rawJson.find("\"NaviMesh\""), std::string::npos);
}

TEST_F(NaviMeshBuilderTest, CooksNavMeshFromNativeLayeredWorldAssembly)
{
    AssetBuilder &base = builder;

    std::unique_ptr<scene::SceneStage> stage;
    const std::string                  layeredPath = (workspaceFs->GetPath() / FilePath("layered.world")).GetStr();
    ASSERT_TRUE(scene::SceneStage::Create(layeredPath, stage));
    ASSERT_TRUE(stage->SetWorldConfigPresent(std::string(INavigationSystem::NAME), true));
    ASSERT_TRUE(stage->SetWorldConfigEnabled(std::string(INavigationSystem::NAME), true));
    std::string floorPath;
    ASSERT_TRUE(stage->CreatePrim(scene::SceneStage::WORLD_ROOT_PATH, "LayeredFloor", "Actor", Uuid::Create(), floorPath));
    ASSERT_TRUE(stage->Save());
    stage.reset();

    NaviMeshSourceData src;
    src.scene      = "layered.world";
    src.cellSize   = 0.3f;
    src.cellHeight = 0.25f;
    src.tileSize   = 10.f;
    src.boundsMinX = -20.f;
    src.boundsMinY = -2.f;
    src.boundsMinZ = -20.f;
    src.boundsMaxX = 20.f;
    src.boundsMaxY = 4.f;
    src.boundsMaxZ = 20.f;
    src.exportMode = static_cast<uint32_t>(NaviMeshExportMode::Tiled);

    auto file = WriteNavSource("layered.navmesh", src);

    BuildInputManifest layeredManifest;
    SourceReadView     layeredView{workspaceFs, FilePath("layered.navmesh"), "workspace", Uuid::Create(), nullptr};
    ASSERT_TRUE(base.GatherBuildInputs(layeredView, layeredManifest));
    ASSERT_GE(layeredManifest.auxiliaryFiles.size(), 2u);
    const bool hasSublayer = std::any_of(layeredManifest.auxiliaryFiles.begin(), layeredManifest.auxiliaryFiles.end(),
                                         [](const FilePath &p) { return p.GetStr().find("base.layer.world") != std::string::npos; });
    EXPECT_TRUE(hasSublayer);

    AssetSourcePtr info = new AssetSourceInfo();
    info->uuid          = Uuid::Create();
    AssetBuildRequest req;
    req.file      = file;
    req.assetInfo = info;
    req.target    = "test";
    AssetBuildResult res;
    base.Request(req, res);
    ASSERT_EQ(res.retCode, AssetBuildRetCode::SUCCESS) << res.error;
}
