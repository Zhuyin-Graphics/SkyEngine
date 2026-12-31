//
// Per-asset cook override -> build request plumbing (see per-asset-cook-settings).
//

#include <core/file/FileSystem.h>
#include <framework/asset/AssetBuilder.h>
#include <framework/asset/AssetBuilderManager.h>
#include <framework/asset/AssetCommon.h>
#include <framework/asset/AssetDataBase.h>
#include <framework/asset/AssetDdc.h>
#include <framework/asset/AssetManager.h>
#include <framework/asset/CookEngine.h>

#include <gtest/gtest.h>

#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

using namespace sky;

namespace {

    class CapturingBuilder : public AssetBuilder {
    public:
        const std::vector<std::string> &GetExtensions() const override
        {
            static const std::vector<std::string> exts{".txt"};
            return exts;
        }
        std::string_view QueryType(const std::string &ext) const override
        {
            return ext == ".txt" ? std::string_view("Text") : std::string_view{};
        }
        void Request(const AssetBuildRequest &request, AssetBuildResult &result) override
        {
            lastSettings   = request.settings;
            lastTarget     = request.target;
            result.retCode = AssetBuildRetCode::SUCCESS;
        }

        BuildSettingsOverride lastSettings;
        std::string           lastTarget;
    };

} // namespace

TEST(AssetCookOverrideTest, BuildRequestCarriesManifestOverride)
{
    namespace fs = std::filesystem;

    const fs::path root = fs::path("asset_cook_override_tmp");
    fs::remove_all(root);
    fs::create_directories(root);
    {
        std::ofstream out(root / "a.txt");
        out << "x";
    }

    auto *manager = AssetBuilderManager::Get();
    auto *builder = new CapturingBuilder();
    manager->RegisterBuilder(builder);

    FileSystemPtr workSpace = new NativeFileSystem(FilePath(root.string()));
    auto         *db        = AssetDataBase::Get();
    db->Reset();
    db->SetWorkSpaceFs(workSpace);
    EXPECT_TRUE(db->RebuildCacheFromScan().Succeeded());

    auto src = db->FindAsset(FilePath("a.txt"));
    ASSERT_TRUE(src != nullptr);

    ASSERT_TRUE(db->SetCookJson(src->uuid, R"({"settings":{"common":{"maxSize":"321","generateMip":"false"}}})"));

    manager->RequestCook(src->uuid, "common");
    AssetExecutor::Get()->WaitForAll();
    EXPECT_EQ(builder->lastTarget, "common");
    ASSERT_EQ(builder->lastSettings.count("maxSize"), 1u);
    EXPECT_EQ(builder->lastSettings.at("maxSize"), "321");
    EXPECT_EQ(builder->lastSettings.at("generateMip"), "false");

    manager->UnRegisterBuilder(builder);
    db->Reset();
    fs::remove_all(root);
}

TEST(AssetCookOverrideTest, WorkerFingerprintUsesResolvedTargetWhileLocalConfigChangesInvalidateRequests)
{
    const auto root = std::filesystem::temp_directory_path() / ("sky-cook-platform-" + Uuid::Create().ToString());
    std::filesystem::create_directories(root);
    std::ofstream(root / "a.txt") << "source";
    NativeFileSystemPtr workFs = new NativeFileSystem(FilePath(root));
    AssetDataBase       database;
    database.SetLockFileSystem(workFs->CreateSubSystem(".sky/locks", true));
    database.SetWorkSpaceFs(workFs);
    const auto source = database.RegisterAsset("a.txt", false);
    ASSERT_TRUE(source);
    AssetManager assets;
    assets.SetSourceCatalog(&database);
    AssetBuilderManager manager;
    manager.RegisterBuilder(new CapturingBuilder);
    AssetDdc           ddc;
    CookEngine         engine(database, manager, assets, ddc);
    CookSessionOptions opts;
    opts.target          = "common";
    opts.sourceFilter    = {source->uuid};
    opts.useSourceFilter = true;
    opts.forceRecook     = true;
    opts.outputFs        = workFs->CreateSubSystem("cooked", true);

    AssetBuildRequest worker, editor;
    bool              hasWorker = false;
    opts.onRequestReady         = [&](const AssetBuildRequest &req, bool) {
        worker    = req;
        hasWorker = true;
    };
    ASSERT_TRUE(engine.Run(opts).Succeeded());
    ASSERT_TRUE(hasWorker);

    auto config = manager.GetCookConfig();
    config.SetActivePlatform("macos");
    manager.SetCookConfig(config);

    bool hasEditor      = false;
    opts.onRequestReady = [&](const AssetBuildRequest &req, bool) {
        editor    = req;
        hasEditor = true;
    };
    ASSERT_TRUE(engine.Run(opts).Succeeded());
    ASSERT_TRUE(hasEditor);

    EXPECT_EQ(worker.inputFingerprint, editor.inputFingerprint);
    EXPECT_NE(worker.localRevision, editor.localRevision);
    ASSERT_NE(worker.publication, nullptr);
    ASSERT_NE(editor.publication, nullptr);
    std::unique_ptr<AssetPublicationScope> scope;
    EXPECT_EQ(worker.publication->Acquire(scope).error, ProductError::Stale);
    EXPECT_TRUE(editor.publication->Acquire(scope));
    scope.reset();
    assets.SetSourceCatalog(nullptr);
    database.Reset();
    std::filesystem::remove_all(root);
}
