//
// ProjectDescriptor runtime settings serialization.
//

#include <framework/project/ProjectDescriptor.h>

#include <gtest/gtest.h>

#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>

TEST(ProjectDescriptorTest, SettingsRoundTrip)
{
    const auto root = std::filesystem::temp_directory_path() / "sky_descriptor_test";
    std::filesystem::remove_all(root);
    std::filesystem::create_directories(root);
    const auto path = (root / "Test.skyproj").string();

    sky::ProjectDescriptor source;
    source.id              = "abc";
    source.name            = "Test";
    source.engineVersion   = sky::kEngineVersion;
    source.versionName     = "3.4";
    source.versionCode     = 12;
    source.resourceModules = {"modules/game/resources.json"};
    ASSERT_TRUE(source.Write(path));

    sky::ProjectDescriptor loaded;
    ASSERT_TRUE(loaded.Read(path));
    EXPECT_EQ(loaded.versionName, "3.4");
    EXPECT_EQ(loaded.versionCode, 12);
    EXPECT_EQ(loaded.resourceModules, source.resourceModules);

    std::filesystem::remove_all(root);
}

TEST(ProjectDescriptorTest, LegacyWithoutSettingsStillReads)
{
    const auto root = std::filesystem::temp_directory_path() / "sky_descriptor_legacy_test";
    std::filesystem::remove_all(root);
    std::filesystem::create_directories(root);
    const auto path = (root / "Old.skyproj").string();

    {
        std::ofstream out(path);
        out << "{\n \"id\": \"x\", \"name\": \"Old\", \"engineVersion\": \"0.1.0\",\n"
            << " \"settings\": { \"rhi\": \"metal\" },\n \"modules\": [\"M\"], \"plugins\": []\n}\n";
    }

    sky::ProjectDescriptor loaded;
    ASSERT_TRUE(loaded.Read(path));
    EXPECT_EQ(loaded.name, "Old");
    EXPECT_EQ(loaded.rhi, "metal");

    std::filesystem::remove_all(root);
}

TEST(ProjectDescriptorTest, LegacyInstallIdentityIsNotWrittenBack)
{
    const auto root = std::filesystem::temp_directory_path() / "sky_descriptor_identity_test";
    std::filesystem::create_directories(root);
    const auto path = (root / "Old.skyproj").string();
    {
        std::ofstream out(path);
        out << R"({"name":"Old","settings":{"applicationId":"com.legacy.shared"}})";
    }
    sky::ProjectDescriptor descriptor;
    ASSERT_TRUE(descriptor.Read(path));
    ASSERT_TRUE(descriptor.Write(path));
    std::ifstream     input(path);
    const std::string json((std::istreambuf_iterator<char>(input)), std::istreambuf_iterator<char>());
    EXPECT_EQ(json.find("applicationId"), std::string::npos);
    input.close();
    std::filesystem::remove_all(root);
}

TEST(ProjectDescriptorTest, LosslessEntriesAndStrictTransactionalRead)
{
    const auto root = std::filesystem::temp_directory_path() / "sky_descriptor_roundtrip_test";
    std::filesystem::remove_all(root);
    std::filesystem::create_directories(root);
    const auto path = (root / "RoundTrip.skyproj").string();

    {
        std::ofstream out(path);
        out << R"({
  "id": "proj-1",
  "name": "RoundTrip",
  "engineVersion": "0.1.0",
  "defaultScene": "assets/Main.world",
  "settings": { "rhi": "vulkan", "versionName": "2.0", "versionCode": 7 },
  "modules": [
    "CoreGame",
    { "id": "ExtraMod", "enabled": false, "priority": 3, "tags": ["a", "b"] }
  ],
  "plugins": [
    "terrain",
    { "id": "vegetation", "enabled": false, "custom": { "lod": 2 } },
    { "id": "explicit_on", "enabled": true }
  ],
  "resourceModules": ["modules/ui/resources.json"]
})";
    }

    sky::ProjectDescriptor loaded;
    ASSERT_TRUE(loaded.Read(path));
    EXPECT_EQ(loaded.EnabledModules(), (std::vector<std::string>{"CoreGame"}));
    EXPECT_EQ(loaded.EnabledPlugins(), (std::vector<std::string>{"terrain", "explicit_on"}));
    EXPECT_EQ(loaded.DisabledPlugins(), (std::vector<std::string>{"vegetation"}));
    ASSERT_EQ(loaded.modules.size(), 2u);
    EXPECT_FALSE(loaded.modules[0].fromObject);
    EXPECT_TRUE(loaded.modules[1].fromObject);
    EXPECT_FALSE(loaded.modules[1].enabled);
    EXPECT_FALSE(loaded.modules[1].extraJson.empty());

    const auto outPath = (root / "RoundTripOut.skyproj").string();
    ASSERT_TRUE(loaded.Write(outPath));
    sky::ProjectDescriptor reloaded;
    ASSERT_TRUE(reloaded.Read(outPath));
    EXPECT_EQ(reloaded.modules, loaded.modules);
    EXPECT_EQ(reloaded.plugins, loaded.plugins);
    EXPECT_EQ(reloaded.resourceModules, loaded.resourceModules);

    const auto badPath = (root / "Bad.skyproj").string();
    {
        std::ofstream out(badPath);
        out << R"({"id":"bad","plugins":[{"name":"legacy_only"}]})";
    }
    const auto before = reloaded;
    EXPECT_FALSE(reloaded.Read(badPath));
    EXPECT_EQ(reloaded.id, before.id);
    EXPECT_EQ(reloaded.modules, before.modules);
    EXPECT_EQ(reloaded.plugins, before.plugins);

    std::filesystem::remove_all(root);
}
