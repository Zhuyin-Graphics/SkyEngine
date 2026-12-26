#include <builder/terrain/TerrainBuilder.h>
#include <core/archive/MemoryStreamArchive.h>
#include <core/async/Task.h>
#include <core/file/FileSystem.h>
#include <core/math/Vector3.h>
#include <core/name/Name.h>
#include <core/util/Uuid.h>
#include <framework/asset/Asset.h>
#include <framework/asset/AssetBuilder.h>
#include <framework/asset/AssetCommon.h>
#include <framework/asset/AssetExecutor.h>
#include <framework/asset/AssetManager.h>
#include <framework/asset/AssetProductBundle.h>
#include <framework/asset/BulkIoService.h>
#include <framework/serialization/JsonArchive.h>
#include <framework/serialization/SerializationContext.h>
#include <framework/world/World.h>
#include <terrain/TerrainAsset.h>
#include <terrain/TerrainAssetBuilder.h>
#include <terrain/TerrainGenerator.h>
#include <terrain/TerrainSource.h>
#include <terrain/TerrainSystem.h>
#include <terrain/TerrainTypes.h>

#include <gtest/gtest.h>

#include <cstdint>
#include <filesystem>
#include <fstream>
#include <limits>
#include <memory>
#include <string>
#include <utility>
#include <vector>

using namespace sky;
using namespace sky::terrain;

namespace {

    // Process-once reflection owner for TerrainSourceData inside TerrainPluginTest.
    class TerrainSourceReflectionEnv final : public ::testing::Environment {
    public:
        void SetUp() override
        {
            TerrainSourceData::Reflect(SerializationContext::Get());
        }
    };

    const ::testing::Environment *const gTerrainSourceReflectionEnv =
        ::testing::AddGlobalTestEnvironment(new TerrainSourceReflectionEnv());

    struct TempTerrainDir {
        std::filesystem::path root;
        std::filesystem::path srcDir;
        std::filesystem::path prodDir;

        explicit TempTerrainDir(const char *prefix)
            : root(std::filesystem::temp_directory_path() / (std::string(prefix) + Uuid::Create().ToString()))
            , srcDir(root / "src")
            , prodDir(root / "products")
        {
            std::error_code ec;
            std::filesystem::create_directories(srcDir, ec);
            std::filesystem::create_directories(prodDir, ec);
        }

        ~TempTerrainDir()
        {
            std::error_code ec;
            std::filesystem::remove_all(root, ec);
        }

        TempTerrainDir(const TempTerrainDir &)            = delete;
        TempTerrainDir &operator=(const TempTerrainDir &) = delete;
    };

    void WriteText(const std::filesystem::path &path, const std::string &text)
    {
        std::ofstream out(path, std::ios::binary | std::ios::trunc);
        ASSERT_TRUE(out.is_open()) << path.string();
        out.write(text.data(), static_cast<std::streamsize>(text.size()));
        ASSERT_TRUE(out.good());
    }

    TerrainSourceData MakeValidSource()
    {
        TerrainSourceData src;
        src.tileSize      = 8;
        src.resolution    = 1.f;
        src.heightFormat  = static_cast<uint32_t>(TerrainHeightFormat::R16_UNORM);
        src.decodeScale   = 1.f;
        src.decodeOffset  = 0.f;
        src.tileCountX    = 2;
        src.tileCountY    = 2;
        src.tileStartX    = 0;
        src.tileStartY    = 0;
        src.originX       = 0.f;
        src.originY       = 0.f;
        src.originZ       = 0.f;
        src.seed          = 101;
        src.baseFrequency = 0.05f;
        src.octaves       = 3;
        src.heightScale   = 16.f;
        src.lodCount      = 2;
        src.layerCount    = 0;
        return src;
    }

    std::string SerializeSourceToJson(const TerrainSourceData &source)
    {
        OMemoryArchive    mem;
        JsonOutputArchive out(mem);
        out.SaveValueObject(source);
        return std::string(mem.Data(), mem.Size());
    }

    class TerrainHardeningFixture : public ::testing::Test {
    protected:
        void SetUp() override
        {
            TaskExecutor::Get()->WaitForAll();
            AssetExecutor::Get()->WaitForAll();
            AssetManager::Get()->ResetRuntimeState();
            BulkIoService::Get()->EvictAllHandles();
        }

        void TearDown() override
        {
            TaskExecutor::Get()->WaitForAll();
            AssetExecutor::Get()->WaitForAll();
            AssetManager::Get()->ResetRuntimeState();
            BulkIoService::Get()->EvictAllHandles();
        }

        AssetBuildResult RunTerrainBuilder(const TempTerrainDir &dir,
                                           const std::string    &bundleKey,
                                           const std::string    &filename,
                                           const std::string    &jsonText,
                                           Uuid                 &outId)
        {
            WriteText(dir.srcDir / filename, jsonText);
            const NativeFileSystemPtr srcFs  = new NativeFileSystem(FilePath(dir.srcDir));
            const NativeFileSystemPtr prodFs = NativeFileSystem::Create(FilePath(dir.prodDir));
            auto                     *mgr    = AssetManager::Get();
            mgr->MountOrReplaceProductBundle(prodFs, bundleKey);

            outId = Uuid::Create();
            AssetBuildRequest req;
            req.file            = srcFs->OpenFile(FilePath(filename));
            req.assetInfo       = new AssetSourceInfo();
            req.assetInfo->uuid = outId;
            req.assetInfo->path = FilePath(filename);
            req.assetInfo->ext  = ".terrain";
            req.target          = bundleKey;

            builder::TerrainBuilder terrainBuilder;
            AssetBuilder           &builder = terrainBuilder;
            AssetBuildResult        res{};
            builder.Request(req, res);
            return res;
        }

        TerrainAssetPtr SaveAndLoadTerrainAsset(const TempTerrainDir &dir,
                                                const std::string    &bundleKey,
                                                const Uuid           &id)
        {
            TerrainAssetData data;
            EXPECT_TRUE(BuildTerrainAsset(MakeValidSource(), data));

            std::vector<uint8_t> bulk;
            EXPECT_TRUE(PackTerrainBulk(data, bulk));
            EXPECT_FALSE(bulk.empty());

            const NativeFileSystemPtr prodFs = NativeFileSystem::Create(FilePath(dir.prodDir));
            auto                     *mgr    = AssetManager::Get();
            mgr->MountOrReplaceProductBundle(prodFs, bundleKey);

            const auto rawBuild = mgr->CreateBuildAsset(id, Name(AssetTraits<TerrainAsset>::ASSET_TYPE.data()));
            EXPECT_NE(rawBuild, nullptr);
            if (!rawBuild) {
                return nullptr;
            }
            const auto buildAsset = std::static_pointer_cast<Asset<TerrainAsset>>(rawBuild);
            buildAsset->Data()    = std::move(data);
            buildAsset->AddBulk(bulk.data(), bulk.size());
            EXPECT_TRUE(mgr->SaveAsset(buildAsset, bundleKey));

            const auto loaded = mgr->LoadAsset<TerrainAsset>(id, AssetLoadPolicy::ProductsOnly);
            EXPECT_NE(loaded, nullptr);
            if (!loaded) {
                return nullptr;
            }
            loaded->BlockUntilLoaded();
            EXPECT_TRUE(loaded->IsLoaded());
            return loaded;
        }
    };

} // namespace

TEST_F(TerrainHardeningFixture, TerrainBuilderCooksValidFormatsIntoBulkBackedProduct)
{
    const TempTerrainDir dir("sky_terrain_valid_");
    const std::string    bundle = "terrain_valid_bundle";

    for (const TerrainHeightFormat fmt : {TerrainHeightFormat::R16_UNORM, TerrainHeightFormat::R32_SFLOAT}) {
        auto src               = MakeValidSource();
        src.heightFormat       = static_cast<uint32_t>(fmt);
        const std::string name = fmt == TerrainHeightFormat::R16_UNORM ? "r16.terrain" : "r32.terrain";

        Uuid       id;
        const auto res = RunTerrainBuilder(dir, bundle, name, SerializeSourceToJson(src), id);
        ASSERT_EQ(res.retCode, AssetBuildRetCode::SUCCESS) << res.error;

        const auto loaded = AssetManager::Get()->LoadAsset<TerrainAsset>(id, AssetLoadPolicy::ProductsOnly);
        ASSERT_NE(loaded, nullptr);
        loaded->BlockUntilLoaded();
        ASSERT_TRUE(loaded->IsLoaded());
        EXPECT_EQ(loaded->Data().meta.heightFormat, fmt);
        EXPECT_TRUE(loaded->Data().ValidateBulk(loaded->GetBulkSize()));
        EXPECT_GT(loaded->GetBulkSize(), 0u);
    }
}

TEST_F(TerrainHardeningFixture, TerrainBuilderFailsClosedOnSyntacticallyCorruptJson)
{
    const TempTerrainDir dir("sky_terrain_corrupt_json_");
    const std::string    bundle = "terrain_corrupt_json_bundle";

    const std::vector<std::pair<std::string, std::string>> corruptInputs = {
        {"empty.terrain",         ""},
        {"truncated.terrain",     R"({ "tileSize": 8, "tileCountX": )"},
        {"garbage.terrain",       "<<<definitely-not-json>>>"},
        {"unquoted_key.terrain",  "{ tileSize: 8, tileCountX: 1, tileCountY: 1 }"},
        {"trailing_junk.terrain", R"({ "tileSize": 8, "tileCountX": 1, "tileCountY": 1 } garbage)"},
        {"array_root.terrain",    "[1, 2, 3]"},
        {"string_root.terrain",   R"("not an object")"},
    };

    for (const auto &[filename, text] : corruptInputs) {
        Uuid       id;
        const auto res = RunTerrainBuilder(dir, bundle, filename, text, id);
        EXPECT_EQ(res.retCode, AssetBuildRetCode::FAILED) << filename;
        EXPECT_FALSE(res.error.empty()) << filename;
        EXPECT_FALSE(AssetManager::Get()->HasProduct(id, bundle)) << filename;
    }
}

TEST_F(TerrainHardeningFixture, RejectsOutOfRangeHeightFormatPreCastIncludingUint8Wraparound)
{
    const TempTerrainDir dir("sky_terrain_bad_fmt_");
    const std::string    bundle = "terrain_bad_fmt_bundle";

    // 256 wraps to 0 (R16_UNORM) and 257 wraps to 1 (R32_SFLOAT) if narrowed to uint8_t before checking.
    const std::vector<uint32_t> badFormats = {
        static_cast<uint32_t>(TerrainHeightFormat::END),
        3u,
        255u,
        256u,
        257u,
        65536u,
        std::numeric_limits<uint32_t>::max(),
    };

    for (const uint32_t rawFmt : badFormats) {
        auto src         = MakeValidSource();
        src.heightFormat = rawFmt;

        TerrainAssetData directOut;
        EXPECT_FALSE(BuildTerrainAsset(src, directOut)) << "BuildTerrainAsset heightFormat=" << rawFmt;

        Uuid              id;
        const std::string filename = "fmt_" + std::to_string(rawFmt) + ".terrain";
        const auto        res      = RunTerrainBuilder(dir, bundle, filename, SerializeSourceToJson(src), id);
        EXPECT_EQ(res.retCode, AssetBuildRetCode::FAILED) << "TerrainBuilder heightFormat=" << rawFmt;
        EXPECT_FALSE(res.error.empty()) << "TerrainBuilder heightFormat=" << rawFmt;
        EXPECT_FALSE(AssetManager::Get()->HasProduct(id, bundle)) << "TerrainBuilder heightFormat=" << rawFmt;
    }
}

TEST_F(TerrainHardeningFixture, RejectsOverflowingVertexSizeSquaredAndInvalidTileSizes)
{
    const TempTerrainDir dir("sky_terrain_ovf_vtx_");
    const std::string    bundle = "terrain_ovf_vtx_bundle";

    // tileSize=65535 -> vertexSize=65536 (65536^2 == 0 in uint32); UINT32_MAX -> tileSize+1 == 0.
    const std::vector<uint32_t> badTileSizes = {
        0u,
        65535u,
        65536u,
        131071u,
        std::numeric_limits<uint32_t>::max(),
    };

    for (const uint32_t tileSize : badTileSizes) {
        auto src       = MakeValidSource();
        src.tileSize   = tileSize;
        src.tileCountX = 1;
        src.tileCountY = 1;
        src.lodCount   = 1;

        TerrainAssetData directOut;
        EXPECT_FALSE(BuildTerrainAsset(src, directOut)) << "BuildTerrainAsset tileSize=" << tileSize;

        Uuid              id;
        const std::string filename = "tilesize_" + std::to_string(tileSize) + ".terrain";
        const auto        res      = RunTerrainBuilder(dir, bundle, filename, SerializeSourceToJson(src), id);
        EXPECT_EQ(res.retCode, AssetBuildRetCode::FAILED) << "TerrainBuilder tileSize=" << tileSize;
        EXPECT_FALSE(res.error.empty()) << "TerrainBuilder tileSize=" << tileSize;
        EXPECT_FALSE(AssetManager::Get()->HasProduct(id, bundle)) << "TerrainBuilder tileSize=" << tileSize;
    }
}

TEST_F(TerrainHardeningFixture, TerrainTileLoadTaskMarksFinishedAndSucceededFalseOnFailure)
{
    const TempTerrainDir dir("sky_terrain_task_fail_");
    const std::string    bundle = "terrain_task_fail_bundle";

    // 1. Null in-memory payload (both RunSync and StartAsync).
    {
        CounterPtr<TerrainTileLoadTask> syncTask = new TerrainTileLoadTask();
        syncTask->Setup(nullptr, 0u);
        EXPECT_FALSE(syncTask->RunSync());
        EXPECT_TRUE(syncTask->IsFinished());
        EXPECT_FALSE(syncTask->Succeeded());
        EXPECT_TRUE(syncTask->GetCopy().height.empty());

        CounterPtr<TerrainTileLoadTask> asyncTask = new TerrainTileLoadTask();
        asyncTask->Setup(nullptr, 0u);
        asyncTask->StartAsync();
        asyncTask->Wait();
        EXPECT_TRUE(asyncTask->IsFinished());
        EXPECT_FALSE(asyncTask->Succeeded());
    }

    // 2. Out-of-range LOD on an in-memory payload.
    {
        TerrainTilePayload              payload;
        payload.coord = TerrainTileCoord{0, 0};
        CounterPtr<TerrainTileLoadTask> task = new TerrainTileLoadTask();
        task->Setup(&payload, 5u);
        EXPECT_FALSE(task->RunSync());
        EXPECT_TRUE(task->IsFinished());
        EXPECT_FALSE(task->Succeeded());
        EXPECT_TRUE(task->GetCopy().height.empty());
    }

    // 3. Null bulk asset.
    {
        TerrainTileBulkDesc desc;
        desc.coord = TerrainTileCoord{0, 0};
        desc.lods.push_back(TerrainLodBulkDesc{TerrainBulkSlice{0u, 162u}, {}});
        CounterPtr<TerrainTileLoadTask> task = new TerrainTileLoadTask();
        task->SetupBulk(nullptr, desc, 0u);
        EXPECT_FALSE(task->RunSync());
        EXPECT_TRUE(task->IsFinished());
        EXPECT_FALSE(task->Succeeded());
        EXPECT_TRUE(task->GetCopy().height.empty());
    }

    // 4. Loaded asset with out-of-range slice descriptor and with released bulk backing.
    {
        const Uuid id     = Uuid::Create();
        const auto loaded = SaveAndLoadTerrainAsset(dir, bundle, id);
        ASSERT_NE(loaded, nullptr);
        ASSERT_FALSE(loaded->Data().tileSlices.empty());

        TerrainTileBulkDesc badSliceDesc   = loaded->Data().tileSlices[0];
        badSliceDesc.lods[0].height.offset = loaded->GetBulkSize() + 1024u;
        badSliceDesc.lods[0].height.size   = 162u;
        {
            CounterPtr<TerrainTileLoadTask> task = new TerrainTileLoadTask();
            task->SetupBulk(loaded, badSliceDesc, 0u);
            EXPECT_FALSE(task->RunSync());
            EXPECT_TRUE(task->IsFinished());
            EXPECT_FALSE(task->Succeeded());
            EXPECT_TRUE(task->GetCopy().height.empty());
        }

        const TerrainTileBulkDesc validSliceDesc = loaded->Data().tileSlices[0];
        loaded->ReleaseBulk();
        {
            CounterPtr<TerrainTileLoadTask> task = new TerrainTileLoadTask();
            task->SetupBulk(loaded, validSliceDesc, 0u);
            EXPECT_FALSE(task->RunSync());
            EXPECT_TRUE(task->IsFinished());
            EXPECT_FALSE(task->Succeeded());
            EXPECT_TRUE(task->GetCopy().height.empty());
        }
    }
}

TEST_F(TerrainHardeningFixture, TerrainTileGenerateTaskFinalizesAtomicallyOnNullAndValidInputs)
{
    TerrainMeta           validMeta;
    TerrainGenerateConfig validCfg;
    ASSERT_TRUE(ToGenerateConfig(MakeValidSource(), validMeta, validCfg));

    // Null config, null meta, and both null must finalize with Succeeded() == false.
    const std::vector<std::pair<const TerrainGenerateConfig *, const TerrainMeta *>> nullCases = {
        {nullptr,   &validMeta},
        {&validCfg, nullptr},
        {nullptr,   nullptr},
    };
    for (const auto &[cfgPtr, metaPtr] : nullCases) {
        CounterPtr<TerrainTileGenerateTask> syncTask = new TerrainTileGenerateTask();
        syncTask->Setup(cfgPtr, metaPtr, TerrainTileCoord{0, 0});
        EXPECT_FALSE(syncTask->RunSync());
        EXPECT_TRUE(syncTask->IsFinished());
        EXPECT_FALSE(syncTask->Succeeded());

        CounterPtr<TerrainTileGenerateTask> asyncTask = new TerrainTileGenerateTask();
        asyncTask->Setup(cfgPtr, metaPtr, TerrainTileCoord{1, 1});
        asyncTask->StartAsync();
        asyncTask->Wait();
        EXPECT_TRUE(asyncTask->IsFinished());
        EXPECT_FALSE(asyncTask->Succeeded());
    }

    // Valid inputs succeed via RunSync and produce populated LODs.
    CounterPtr<TerrainTileGenerateTask> okTask = new TerrainTileGenerateTask();
    okTask->Setup(&validCfg, &validMeta, TerrainTileCoord{0, 0});
    EXPECT_TRUE(okTask->RunSync());
    EXPECT_TRUE(okTask->IsFinished());
    EXPECT_TRUE(okTask->Succeeded());
    EXPECT_EQ(okTask->GetPayload().GetLodCount(), validMeta.lodCount);
}

TEST_F(TerrainHardeningFixture, DeterministicTaskInjectionVerifiesPendingCountAndFailureMemoPreventsReenqueue)
{
    const TempTerrainDir dir("sky_terrain_det_fail_");
    const std::string    bundle = "terrain_det_fail_bundle";

    {
        const Uuid id     = Uuid::Create();
        const auto loaded = SaveAndLoadTerrainAsset(dir, bundle, id);
        ASSERT_NE(loaded, nullptr);

        TerrainSystem system;
        ASSERT_TRUE(system.Setup(loaded));

        std::vector<CounterPtr<Task>> queuedTasks;
        uint32_t                      readCalls = 0u;

        system.SetTaskSubmitter([&queuedTasks](const CounterPtr<Task> &task) {
            queuedTasks.push_back(task);
        });
        system.SetTileLodReader(
            [&readCalls](const TerrainAssetPtr &, const TerrainTileBulkDesc &, uint32_t, TerrainLodPayload &) -> bool {
                ++readCalls;
                return false;
            });

        system.SetStreamingEnabled(true);
        system.SetStreamingFocus(Vector3(4.f, 0.f, 4.f));
        system.SetStreamingRadii(12.f, 20.f);
        system.SetLoadBudget(64u);

        // First UpdateStreaming enqueues tasks into our manual queue without running them yet.
        system.UpdateStreaming();
        ASSERT_GT(system.GetPendingLoadCount(), 0u);
        ASSERT_EQ(queuedTasks.size(), static_cast<size_t>(system.GetPendingLoadCount()));
        EXPECT_EQ(system.GetFailedLoadCount(), 0u);
        EXPECT_EQ(system.GetLoadedTileCount(), 0u);

        // Deterministically execute every captured task on-thread.
        for (const auto &task : queuedTasks) {
            ASSERT_NE(task, nullptr);
            task->RunSync();
        }
        EXPECT_GT(readCalls, 0u);
        const uint32_t callsAfterFirstRun = readCalls;
        queuedTasks.clear();

        // Next UpdateStreaming reaps all failed tasks and memoizes (coord, lod) without re-enqueuing.
        system.UpdateStreaming();
        EXPECT_EQ(system.GetPendingLoadCount(), 0u);
        EXPECT_EQ(system.GetLoadedTileCount(), 0u);
        EXPECT_GE(system.GetFailedLoadCount(), 1u);
        EXPECT_TRUE(system.IsTileLoadFailed(TerrainTileCoord{0, 0}, 0u));
        EXPECT_TRUE(queuedTasks.empty());

        // Repeated UpdateStreaming ticks with unchanged focus must submit zero new tasks.
        for (int tick = 0; tick < 6; ++tick) {
            system.UpdateStreaming();
        }
        EXPECT_TRUE(queuedTasks.empty());
        EXPECT_EQ(system.GetPendingLoadCount(), 0u);
        EXPECT_EQ(readCalls, callsAfterFirstRun);
    }
}

TEST_F(TerrainHardeningFixture, NotifyTilesChangedOnTerrainChangedAndSetupClearFailureMemoForRetry)
{
    const TempTerrainDir dir("sky_terrain_memo_clear_");
    const std::string    bundle = "terrain_memo_clear_bundle";

    {
        const Uuid id     = Uuid::Create();
        const auto loaded = SaveAndLoadTerrainAsset(dir, bundle, id);
        ASSERT_NE(loaded, nullptr);

        TerrainSystem                 system;
        std::vector<CounterPtr<Task>> queuedTasks;
        bool                          failReads = true;

        ASSERT_TRUE(system.Setup(loaded));
        system.SetTaskSubmitter([&queuedTasks](const CounterPtr<Task> &task) {
            queuedTasks.push_back(task);
        });
        system.SetTileLodReader(
            [&failReads](const TerrainAssetPtr &asset, const TerrainTileBulkDesc &desc, uint32_t lod, TerrainLodPayload &out) -> bool {
                if (failReads) {
                    return false;
                }
                return asset != nullptr && ReadTerrainTileLodFromBulk(*asset, desc, lod, out);
            });

        system.SetStreamingEnabled(true);
        system.SetStreamingFocus(Vector3(4.f, 0.f, 4.f));
        system.SetStreamingRadii(16.f, 24.f);
        system.SetLoadBudget(64u);

        const auto drainQueued = [&]() {
            const auto batch = std::move(queuedTasks);
            queuedTasks.clear();
            for (const auto &task : batch) {
                task->RunSync();
            }
        };

        // Fail initial loads for both (0, 0) and (1, 0) at LOD 0.
        system.UpdateStreaming();
        ASSERT_GT(system.GetPendingLoadCount(), 0u);
        drainQueued();
        system.UpdateStreaming();
        ASSERT_TRUE(system.IsTileLoadFailed(TerrainTileCoord{0, 0}, 0u));
        ASSERT_TRUE(system.IsTileLoadFailed(TerrainTileCoord{1, 0}, 0u));
        EXPECT_TRUE(queuedTasks.empty());

        // NotifyTilesChanged({0, 0}) clears only (0, 0), leaving (1, 0) memoized.
        failReads = false;
        system.NotifyTilesChanged({TerrainTileCoord{0, 0}});
        EXPECT_FALSE(system.IsTileLoadFailed(TerrainTileCoord{0, 0}, 0u));
        EXPECT_TRUE(system.IsTileLoadFailed(TerrainTileCoord{1, 0}, 0u));

        system.UpdateStreaming();
        ASSERT_GT(system.GetPendingLoadCount(), 0u);
        drainQueued();
        system.UpdateStreaming();
        EXPECT_TRUE(system.IsTileLoaded(TerrainTileCoord{0, 0}, 0u));
        EXPECT_FALSE(system.IsTileLoaded(TerrainTileCoord{1, 0}, 0u));
        EXPECT_TRUE(system.IsTileLoadFailed(TerrainTileCoord{1, 0}, 0u));

        // OnTerrainChanged() clears all remaining failure memos and allows full reload.
        system.OnTerrainChanged();
        EXPECT_EQ(system.GetFailedLoadCount(), 0u);
        EXPECT_FALSE(system.IsTileLoadFailed(TerrainTileCoord{1, 0}, 0u));

        system.UpdateStreaming();
        ASSERT_GT(system.GetPendingLoadCount(), 0u);
        drainQueued();
        system.UpdateStreaming();
        EXPECT_TRUE(system.IsTileLoaded(TerrainTileCoord{0, 0}, 0u));
        EXPECT_TRUE(system.IsTileLoaded(TerrainTileCoord{1, 0}, 0u));

        // Re-fail via Setup() and verify Setup() resets failure memos cleanly.
        failReads = true;
        ASSERT_TRUE(system.Setup(loaded));
        system.UpdateStreaming();
        ASSERT_GT(system.GetPendingLoadCount(), 0u);
        drainQueued();
        system.UpdateStreaming();
        ASSERT_GE(system.GetFailedLoadCount(), 1u);

        ASSERT_TRUE(system.Setup(loaded));
        EXPECT_EQ(system.GetFailedLoadCount(), 0u);
        EXPECT_FALSE(system.IsTileLoadFailed(TerrainTileCoord{0, 0}, 0u));

        // OnDetachFromWorld also clears failure memos cleanly.
        system.UpdateStreaming();
        ASSERT_GT(system.GetPendingLoadCount(), 0u);
        drainQueued();
        system.UpdateStreaming();
        ASSERT_GE(system.GetFailedLoadCount(), 1u);

        const WorldPtr   world = World::CreateWorld();
        IWorldSubSystem &sub   = system;
        sub.OnAttachToWorld(*world);
        sub.OnDetachFromWorld(*world);
        EXPECT_EQ(system.GetFailedLoadCount(), 0u);
        EXPECT_FALSE(system.IsTileLoadFailed(TerrainTileCoord{0, 0}, 0u));
    }
}

TEST(TerrainFormatAndSourceValidationBlindTest, HeightFormatHelpersRejectEndAndWraparoundWithoutMutatingOut)
{
    EXPECT_TRUE(IsValidTerrainHeightFormat(TerrainHeightFormat::R16_UNORM));
    EXPECT_TRUE(IsValidTerrainHeightFormat(TerrainHeightFormat::R32_SFLOAT));
    EXPECT_FALSE(IsValidTerrainHeightFormat(TerrainHeightFormat::END));
    EXPECT_FALSE(IsValidTerrainHeightFormat(static_cast<TerrainHeightFormat>(3u)));
    EXPECT_FALSE(IsValidTerrainHeightFormat(static_cast<TerrainHeightFormat>(255u)));

    EXPECT_TRUE(IsValidTerrainHeightFormat(0u));
    EXPECT_TRUE(IsValidTerrainHeightFormat(1u));
    EXPECT_FALSE(IsValidTerrainHeightFormat(static_cast<uint32_t>(TerrainHeightFormat::END)));
    EXPECT_FALSE(IsValidTerrainHeightFormat(256u));
    EXPECT_FALSE(IsValidTerrainHeightFormat(257u));
    EXPECT_FALSE(IsValidTerrainHeightFormat(std::numeric_limits<uint32_t>::max()));

    // TryParseTerrainHeightFormat accepts valid formats.
    TerrainHeightFormat parsed = TerrainHeightFormat::END;
    EXPECT_TRUE(TryParseTerrainHeightFormat(0u, parsed));
    EXPECT_EQ(parsed, TerrainHeightFormat::R16_UNORM);
    EXPECT_TRUE(TryParseTerrainHeightFormat(1u, parsed));
    EXPECT_EQ(parsed, TerrainHeightFormat::R32_SFLOAT);

    // Invalid raw values (including END, 256/257 uint8 wraparound, UINT32_MAX) must preserve output.
    for (const uint32_t raw : {static_cast<uint32_t>(TerrainHeightFormat::END), 3u, 255u, 256u, 257u,
                               std::numeric_limits<uint32_t>::max()}) {
        for (const TerrainHeightFormat sentinel : {TerrainHeightFormat::R16_UNORM, TerrainHeightFormat::R32_SFLOAT}) {
            TerrainHeightFormat out = sentinel;
            EXPECT_FALSE(TryParseTerrainHeightFormat(raw, out)) << "raw=" << raw;
            EXPECT_EQ(out, sentinel) << "raw=" << raw;
        }
    }

    // TerrainMeta::GetHeightSampleSize returns 2/4 for valid formats and 0 for END/invalid.
    TerrainMeta meta;
    meta.heightFormat = TerrainHeightFormat::R16_UNORM;
    EXPECT_EQ(meta.GetHeightSampleSize(), 2u);
    meta.heightFormat = TerrainHeightFormat::R32_SFLOAT;
    EXPECT_EQ(meta.GetHeightSampleSize(), 4u);
    meta.heightFormat = TerrainHeightFormat::END;
    EXPECT_EQ(meta.GetHeightSampleSize(), 0u);
    meta.heightFormat = static_cast<TerrainHeightFormat>(99u);
    EXPECT_EQ(meta.GetHeightSampleSize(), 0u);
    meta.heightFormat = static_cast<TerrainHeightFormat>(255u);
    EXPECT_EQ(meta.GetHeightSampleSize(), 0u);
}

TEST(TerrainFormatAndSourceValidationBlindTest, ValidateTerrainSourceAndToGenerateConfigFailClosedAndPreserveOutput)
{
    const auto            valid = MakeValidSource();
    std::string           err;
    TerrainMeta           meta;
    TerrainGenerateConfig cfg;
    ASSERT_TRUE(ValidateTerrainSource(valid, &err)) << err;
    ASSERT_TRUE(ToGenerateConfig(valid, meta, cfg, &err)) << err;
    EXPECT_EQ(meta.heightFormat, TerrainHeightFormat::R16_UNORM);
    EXPECT_EQ(meta.tileSize, valid.tileSize);
    EXPECT_EQ(meta.lodCount, valid.lodCount);
    EXPECT_EQ(cfg.seed, valid.seed);

    TerrainMeta sentinelMeta;
    sentinelMeta.tileSize     = 32u;
    sentinelMeta.resolution   = 2.5f;
    sentinelMeta.heightFormat = TerrainHeightFormat::R32_SFLOAT;
    sentinelMeta.lodCount     = 4u;
    sentinelMeta.heightScale  = 99.f;

    TerrainGenerateConfig sentinelCfg;
    sentinelCfg.seed        = 777u;
    sentinelCfg.lodCount    = 4u;
    sentinelCfg.heightScale = 42.f;

    const auto verifyRejected = [&](const TerrainSourceData &badSource, const char *label) {
        std::string valErr;
        EXPECT_FALSE(ValidateTerrainSource(badSource, &valErr)) << label;
        EXPECT_FALSE(valErr.empty()) << label;

        TerrainMeta           outMeta = sentinelMeta;
        TerrainGenerateConfig outCfg  = sentinelCfg;
        std::string           convErr;
        EXPECT_FALSE(ToGenerateConfig(badSource, outMeta, outCfg, &convErr)) << label;
        EXPECT_FALSE(convErr.empty()) << label;
        EXPECT_NE(outMeta.heightFormat, TerrainHeightFormat::END) << label;
        EXPECT_EQ(outMeta.heightFormat, sentinelMeta.heightFormat) << label;
        EXPECT_EQ(outMeta.tileSize, sentinelMeta.tileSize) << label;
        EXPECT_FLOAT_EQ(outMeta.resolution, sentinelMeta.resolution) << label;
        EXPECT_EQ(outMeta.lodCount, sentinelMeta.lodCount) << label;
        EXPECT_FLOAT_EQ(outMeta.heightScale, sentinelMeta.heightScale) << label;
        EXPECT_EQ(outCfg.seed, sentinelCfg.seed) << label;
        EXPECT_EQ(outCfg.lodCount, sentinelCfg.lodCount) << label;
        EXPECT_FLOAT_EQ(outCfg.heightScale, sentinelCfg.heightScale) << label;
    };

    for (const uint32_t badFmt : {static_cast<uint32_t>(TerrainHeightFormat::END), 3u, 256u, 257u,
                                  std::numeric_limits<uint32_t>::max()}) {
        auto src         = valid;
        src.heightFormat = badFmt;
        verifyRejected(src, "bad_heightFormat");
    }

    for (const uint32_t badTileSize : {0u, 65535u, 65536u, 131071u, std::numeric_limits<uint32_t>::max()}) {
        auto src     = valid;
        src.tileSize = badTileSize;
        verifyRejected(src, "bad_tileSize_or_vertex_overflow");
    }

    {
        auto src     = valid;
        src.lodCount = 0u;
        verifyRejected(src, "zero_lodCount");
    }

    for (const float badRes : {0.f, -1.f, std::numeric_limits<float>::quiet_NaN(), std::numeric_limits<float>::infinity()}) {
        auto src       = valid;
        src.resolution = badRes;
        verifyRejected(src, "bad_resolution");
    }
}
