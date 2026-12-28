//
// CreateBundleFileSystem: unified SKYPGK2 package.meta discovery, validation, and mounting.
//

#include <framework/platform/BundleFileSystem.h>

#include <core/file/FileSystem.h>
#include <core/file/PackageFormat.h>
#include <core/file/PackageWriter.h>

#include "CoreTestHelpers.h"
#include "PackageTestWriter.h"

#include <gtest/gtest.h>

#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

using namespace sky;

TEST(BundleFileSystemTest, LooseFallbackWithoutMeta)
{
    sky_test::ScopedTempDir tmp("sky_bundle_fs_test");
    FileSystemPtr           base = new NativeFileSystem(FilePath(tmp.root.string()), true);
    FileSystemPtr           fs   = CreateBundleFileSystem(base);
    ASSERT_NE(fs, nullptr);
    EXPECT_EQ(fs.Get(), base.Get());
    EXPECT_TRUE(fs->IsReadOnly());
}

TEST(BundleFileSystemTest, RejectsLegacyV1Manifests)
{
    sky_test::ScopedTempDir tmp("sky_bundle_fs_test");
    ASSERT_TRUE(sky_test::WriteTextFile(tmp.root / "resource.meta", "{\"formatVersion\":1}"));
    FileSystemPtr base = new NativeFileSystem(FilePath(tmp.root.string()), true);
    EXPECT_EQ(CreateBundleFileSystem(base), nullptr);
}

TEST(BundleFileSystemTest, MountsMultiVolumePackage)
{
    sky_test::ScopedTempDir tmp("sky_bundle_fs_test");
    const uint64_t          s1 = sky_test::WritePackageVolume(tmp.root / "base001.pkg", "configs/a.txt", "AAA", 1, 2);
    const uint64_t          s2 = sky_test::WritePackageVolume(tmp.root / "base002.pkg", "products/b.txt", "BBB", 2, 2);

    ASSERT_TRUE(sky_test::WriteTextFile(
        tmp.root / PKG_META_FILENAME,
        "{\"formatVersion\":2,\"packageId\":\"com.sky.test\",\"groups\":[{\"name\":\"base\","
        "\"packageId\":\"0000000000001234\",\"volumeCount\":2,"
        "\"volumes\":[{\"file\":\"base001.pkg\",\"size\":" + std::to_string(s1) +
        "},{\"file\":\"base002.pkg\",\"size\":" + std::to_string(s2) + "}]}]}"));

    FileSystemPtr base = new NativeFileSystem(FilePath(tmp.root.string()), true);
    FileSystemPtr fs   = CreateBundleFileSystem(base);
    ASSERT_NE(fs, nullptr);
    EXPECT_NE(fs.Get(), base.Get());
    EXPECT_TRUE(fs->IsReadOnly());

    ASSERT_TRUE(fs->FileExist(FilePath("configs/a.txt")));
    ASSERT_TRUE(fs->FileExist(FilePath("products/b.txt")));

    std::string text;
    const auto  first = fs->OpenFile(FilePath("configs/a.txt"));
    ASSERT_NE(first, nullptr);
    ASSERT_TRUE(first->ReadString(text));
    EXPECT_EQ(text, "AAA");

    const auto sub = fs->CreateSubSystem("products", false);
    ASSERT_NE(sub, nullptr);
    const auto second = sub->OpenFile(FilePath("b.txt"));
    ASSERT_NE(second, nullptr);
    ASSERT_TRUE(second->ReadString(text));
    EXPECT_EQ(text, "BBB");
}

TEST(BundleFileSystemTest, MountsBaseShadersAndCustomDlcChunkGroupsFromPackageWriter)
{
    sky_test::ScopedTempDir tmp("sky_bundle_fs_test");
    PackageWriteOptions     opts;
    opts.outputDir = tmp.root;
    opts.packageId = "com.sky.game";
    opts.groups    = {
        {"base", {{.logicalPath = "configs/modules_game.json", .memoryBytes = {'{', '}'}, .useMemory = true}}},
        {"shaders", {{.logicalPath = "products/shaders/distribution.json", .memoryBytes = {'s', 'h'}, .useMemory = true}}},
        {"dlc_city", {{.logicalPath = "products/ab/city.bin", .memoryBytes = {'d', 'l', 'c'}, .useMemory = true}}},
    };
    const auto written = WritePackage(opts);
    ASSERT_TRUE(written.ok) << written.error;

    FileSystemPtr fs = CreateBundleFileSystem(FileSystemPtr(new NativeFileSystem(FilePath(tmp.root.string()), true)));
    ASSERT_NE(fs, nullptr);

    std::string text;
    ASSERT_TRUE(fs->OpenFile("configs/modules_game.json")->ReadString(text));
    EXPECT_EQ(text, "{}");

    const auto shaderRoot = fs->CreateSubSystem("products/shaders", false);
    ASSERT_NE(shaderRoot, nullptr);
    ASSERT_TRUE(shaderRoot->OpenFile("distribution.json")->ReadString(text));
    EXPECT_EQ(text, "sh");

    ASSERT_TRUE(fs->OpenFile("products/ab/city.bin")->ReadString(text));
    EXPECT_EQ(text, "dlc");
}

TEST(BundleFileSystemTest, RejectsMissingOrInconsistentVolumesWithoutFallback)
{
    // Missing second volume.
    {
        sky_test::ScopedTempDir tmp("sky_bundle_fs_test");
        const uint64_t          s1 = sky_test::WritePackageVolume(tmp.root / "base001.pkg", "configs/a.txt", "AAA", 1, 2);
        ASSERT_TRUE(sky_test::WriteTextFile(
            tmp.root / PKG_META_FILENAME,
            "{\"formatVersion\":2,\"packageId\":\"p\",\"groups\":[{\"name\":\"base\","
            "\"packageId\":\"0000000000001234\",\"volumeCount\":2,"
            "\"volumes\":[{\"file\":\"base001.pkg\",\"size\":" + std::to_string(s1) +
            "},{\"file\":\"base002.pkg\",\"size\":100}]}]}"));
        EXPECT_EQ(CreateBundleFileSystem(FileSystemPtr(new NativeFileSystem(FilePath(tmp.root.string()), true))), nullptr);
    }

    // volumeCount mismatch.
    {
        sky_test::ScopedTempDir tmp("sky_bundle_fs_test");
        const uint64_t          s1 = sky_test::WritePackageVolume(tmp.root / "base001.pkg", "configs/a.txt", "AAA", 1, 2);
        ASSERT_TRUE(sky_test::WriteTextFile(
            tmp.root / PKG_META_FILENAME,
            "{\"formatVersion\":2,\"packageId\":\"p\",\"groups\":[{\"name\":\"base\","
            "\"packageId\":\"0000000000001234\",\"volumeCount\":2,"
            "\"volumes\":[{\"file\":\"base001.pkg\",\"size\":" + std::to_string(s1) + "}]}]}"));
        EXPECT_EQ(CreateBundleFileSystem(FileSystemPtr(new NativeFileSystem(FilePath(tmp.root.string()), true))), nullptr);
    }

    // Mismatched packageId between manifest and volume.
    {
        sky_test::ScopedTempDir tmp("sky_bundle_fs_test");
        const uint64_t          s1 = sky_test::WritePackageVolume(tmp.root / "base001.pkg", "configs/a.txt", "AAA", 1, 1, 0x1234);
        ASSERT_TRUE(sky_test::WriteTextFile(
            tmp.root / PKG_META_FILENAME,
            "{\"formatVersion\":2,\"packageId\":\"p\",\"groups\":[{\"name\":\"base\","
            "\"packageId\":\"0000000000009999\",\"volumeCount\":1,"
            "\"volumes\":[{\"file\":\"base001.pkg\",\"size\":" + std::to_string(s1) + "}]}]}"));
        EXPECT_EQ(CreateBundleFileSystem(FileSystemPtr(new NativeFileSystem(FilePath(tmp.root.string()), true))), nullptr);
    }

    // Wrong formatVersion or declared volume size.
    {
        sky_test::ScopedTempDir tmp("sky_bundle_fs_test");
        const uint64_t          s1 = sky_test::WritePackageVolume(tmp.root / "base001.pkg", "configs/a.txt", "AAA", 1, 1);
        ASSERT_TRUE(sky_test::WriteTextFile(
            tmp.root / PKG_META_FILENAME,
            "{\"formatVersion\":1,\"packageId\":\"p\",\"groups\":[{\"name\":\"base\","
            "\"packageId\":\"0000000000001234\",\"volumeCount\":1,"
            "\"volumes\":[{\"file\":\"base001.pkg\",\"size\":" + std::to_string(s1) + "}]}]}"));
        EXPECT_EQ(CreateBundleFileSystem(FileSystemPtr(new NativeFileSystem(FilePath(tmp.root.string()), true))), nullptr);

        ASSERT_TRUE(sky_test::WriteTextFile(
            tmp.root / PKG_META_FILENAME,
            "{\"formatVersion\":2,\"packageId\":\"p\",\"groups\":[{\"name\":\"base\","
            "\"packageId\":\"0000000000001234\",\"volumeCount\":1,"
            "\"volumes\":[{\"file\":\"base001.pkg\",\"size\":" + std::to_string(s1 + 1) + "}]}]}"));
        EXPECT_EQ(CreateBundleFileSystem(FileSystemPtr(new NativeFileSystem(FilePath(tmp.root.string()), true))), nullptr);
    }

    // Duplicate or case-colliding logical path across groups.
    {
        sky_test::ScopedTempDir tmp("sky_bundle_fs_test");
        const uint64_t          r1 = sky_test::WritePackageVolume(tmp.root / "base001.pkg", "configs/Dup.txt", "1", 1, 1, 0x1111);
        const uint64_t          s1 = sky_test::WritePackageVolume(tmp.root / "shaders001.pkg", "configs/dup.txt", "2", 1, 1, 0x2222);
        ASSERT_TRUE(sky_test::WriteTextFile(
            tmp.root / PKG_META_FILENAME,
            "{\"formatVersion\":2,\"packageId\":\"p\",\"groups\":["
            "{\"name\":\"base\",\"packageId\":\"0000000000001111\",\"volumeCount\":1,\"volumes\":[{\"file\":\"base001.pkg\",\"size\":" +
            std::to_string(r1) + "}]},"
            "{\"name\":\"shaders\",\"packageId\":\"0000000000002222\",\"volumeCount\":1,\"volumes\":[{\"file\":\"shaders001.pkg\",\"size\":" +
            std::to_string(s1) + "}]}]}"));
        EXPECT_EQ(CreateBundleFileSystem(FileSystemPtr(new NativeFileSystem(FilePath(tmp.root.string()), true))), nullptr);
    }

    // Path traversal in manifest volume filename.
    {
        sky_test::ScopedTempDir tmp("sky_bundle_fs_test");
        ASSERT_TRUE(sky_test::WriteTextFile(
            tmp.root / PKG_META_FILENAME,
            "{\"formatVersion\":2,\"packageId\":\"p\",\"groups\":[{\"name\":\"base\","
            "\"packageId\":\"0000000000001234\",\"volumeCount\":1,"
            "\"volumes\":[{\"file\":\"../escape.pkg\",\"size\":100}]}]}"));
        EXPECT_EQ(CreateBundleFileSystem(FileSystemPtr(new NativeFileSystem(FilePath(tmp.root.string()), true))), nullptr);
    }
}
