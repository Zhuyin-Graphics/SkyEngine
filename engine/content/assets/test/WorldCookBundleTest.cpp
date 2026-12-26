#include <content/assets/WorldAsset.h>
#include <filesystem>
#include <framework/asset/AssetBuilder.h>
#include <framework/asset/AssetBuilderManager.h>
#include <framework/asset/AssetManager.h>
#include <framework/asset/CookConfig.h>
#include <fstream>
#include <gtest/gtest.h>

using namespace sky;

TEST(AssetCookOverrideTest, EngineTargetsDeepMergeWithProjectOverlayAndMountIntermediateCookedTarget)
{
    struct Cleanup {
        std::filesystem::path root;
        ~Cleanup()
        {
            EXPECT_TRUE(AssetManager::Get()->ResetRuntimeState());
            std::error_code error;
            std::filesystem::remove_all(root, error);
            EXPECT_FALSE(error);
        }
    } cleanup{std::filesystem::temp_directory_path() / ("sky-engine-cook-defaults-" + Uuid::Create().ToString())};
    const auto engine  = cleanup.root / "engine";
    const auto project = cleanup.root / "project";
    std::filesystem::create_directories(engine / "configs");
    std::filesystem::create_directories(project);
    std::ofstream(engine / "configs/cook_targets.jsonc") << R"({
      "targets": {
        "base": { "abstract": true, "image": { "encode": "NONE", "maxSize": 2048 } },
        "windows": { "extends": "base", "image": { "encode": "BC7" } },
        "android": { "extends": "base", "image": { "encode": "ASTC", "block": 4, "maxSize": 1024 } }
      }
    })";

    AssetBuilderManager manager;
    manager.SetEngineFs(new NativeFileSystem(FilePath(engine)));
    std::string err;
    ASSERT_TRUE(manager.SetWorkSpaceFs(new NativeFileSystem(FilePath(project)), &err)) << err;
    manager.SetActivePlatform("windows");
    EXPECT_EQ(manager.GetCookConfig().GetConcreteTargets(), (std::vector<std::string>{"android", "windows"}));

    const auto world = AssetManager::Get()->CreateBuildAsset(Uuid::Create(), Name("World"));
    ASSERT_TRUE(world);
    EXPECT_TRUE(AssetManager::Get()->SaveAsset(world, "windows"));
    EXPECT_TRUE(std::filesystem::exists(project / "Intermediate" / "cooked" / "windows"));

    // Project overlay deep-merges on top of engine targets without discarding unmentioned targets or fields.
    std::filesystem::create_directories(project / "configs");
    std::ofstream(project / "configs/cook_targets.jsonc") << R"({
      "targets": {
        "windows": { "image": { "maxSize": 4096 } },
        "custom_pc": { "extends": "windows" }
      }
    })";
    ASSERT_TRUE(manager.ReloadCookConfig(&err)) << err;
    EXPECT_EQ(manager.GetCookConfig().GetConcreteTargets(), (std::vector<std::string>{"android", "custom_pc", "windows"}));
    std::string mergedImg;
    ASSERT_TRUE(manager.GetCookConfig().ResolveMergedDomainJson("windows", "image", mergedImg, &err)) << err;
    EXPECT_NE(mergedImg.find("BC7"), std::string::npos);
    EXPECT_NE(mergedImg.find("4096"), std::string::npos);

    // Invalid project overlay fails transactionally and preserves previous valid config.
    std::ofstream(project / "configs/cook_targets.jsonc") << "invalid json";
    EXPECT_FALSE(manager.ReloadCookConfig(&err));
    EXPECT_EQ(manager.GetCookConfig().GetConcreteTargets(), (std::vector<std::string>{"android", "custom_pc", "windows"}));
}
