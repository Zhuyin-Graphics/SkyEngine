//
// PackageFileSystem and MultiFileSystem read-only container tests.
//

#include <core/file/FileSystem.h>
#include <core/file/MultiFileSystem.h>
#include <core/file/PackageFormat.h>
#include <core/file/PackageWriter.h>

#include "CoreTestHelpers.h"
#include "PackageTestWriter.h"

#include <gtest/gtest.h>

#include <atomic>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <string>
#include <thread>
#include <vector>

using namespace sky;

namespace {

    CounterPtr<PackageFileSystem> OpenPkg(const std::filesystem::path &root, const std::string &file)
    {
        return new PackageFileSystem(FileSystemPtr(new NativeFileSystem(FilePath(root.string()))), file);
    }

} // namespace

TEST(PackageFileSystemTest, ReadsMultipleEntriesAndSubViews)
{
    sky_test::ScopedTempDir tmp("sky_pkg_fs_test");
    sky_test::WritePackageVolume(tmp.root / "resource001.pkg", {
        {.path = "configs/a.txt", .payload = "hello world"},
        {.path = "products/common/empty.bin", .payload = ""},
        {.path = "products/common/data.bin", .payload = std::string("\x01\x02\x03\x04\x05\x06", 6)},
    });

    const auto pkgFs = OpenPkg(tmp.root, "resource001.pkg");
    ASSERT_TRUE(pkgFs->IsValid());
    EXPECT_EQ(pkgFs->PackageId(), 0x1234u);
    EXPECT_EQ(pkgFs->VolumeIndex(), 1u);
    EXPECT_EQ(pkgFs->VolumeCount(), 1u);
    EXPECT_EQ(pkgFs->VolumeSize(), std::filesystem::file_size(tmp.root / "resource001.pkg"));

    EXPECT_TRUE(pkgFs->FileExist(FilePath("configs/a.txt")));
    EXPECT_TRUE(pkgFs->FileExist(FilePath("configs\\a.txt")));
    EXPECT_TRUE(pkgFs->FileExist(FilePath("./configs/./a.txt")));
    EXPECT_FALSE(pkgFs->FileExist(FilePath("configs/missing.txt")));
    EXPECT_FALSE(pkgFs->FileExist(FilePath("../configs/a.txt")));
    EXPECT_EQ(pkgFs->OpenFile(FilePath("configs/missing.txt")), nullptr);
    EXPECT_EQ(pkgFs->OpenFile(FilePath("configs/../configs/a.txt")), nullptr);

    const auto file = pkgFs->OpenFile(FilePath("configs/a.txt"));
    ASSERT_NE(file, nullptr);
    EXPECT_EQ(file->GetPath(), "configs/a.txt");

    std::string text;
    ASSERT_TRUE(file->ReadString(text));
    EXPECT_EQ(text, "hello world");

    // Positional sub-range, tail sub-range, and out-of-range ReadRange checks.
    uint8_t slice[8] = {};
    const auto r1 = file->ReadRange(6, 5, slice);
    EXPECT_EQ(r1.error, FileReadError::None);
    EXPECT_EQ(r1.bytesRead, 5u);
    EXPECT_EQ(std::string(reinterpret_cast<char *>(slice), 5), "world");
    std::memset(slice, 0, sizeof(slice));
    const auto r2 = file->ReadRange(9, 2, slice);
    EXPECT_EQ(r2.error, FileReadError::None);
    EXPECT_EQ(r2.bytesRead, 2u);
    EXPECT_EQ(slice[0], 'l');
    EXPECT_EQ(slice[1], 'd');
    EXPECT_EQ(slice[2], 0);
    EXPECT_EQ(slice[3], 0);
    std::memset(slice, 0xFF, sizeof(slice));
    const auto rPartialOob = file->ReadRange(9, 4, slice);
    EXPECT_EQ(rPartialOob.error, FileReadError::OutOfRange);
    EXPECT_EQ(rPartialOob.bytesRead, 0u);
    EXPECT_EQ(slice[0], 0xFF);
    EXPECT_EQ(slice[3], 0xFF);
    std::memset(slice, 0xFF, sizeof(slice));
    const auto rFullOob = file->ReadRange(99, 4, slice);
    EXPECT_EQ(rFullOob.error, FileReadError::OutOfRange);
    EXPECT_EQ(rFullOob.bytesRead, 0u);
    EXPECT_EQ(slice[0], 0xFF);
    EXPECT_EQ(slice[3], 0xFF);

    // Archive and binary reads.
    const auto archive = file->ReadAsArchive();
    ASSERT_NE(archive, nullptr);
    char buf[11] = {};
    EXPECT_TRUE(archive->LoadRaw(buf, sizeof(buf)));
    EXPECT_EQ(std::string(buf, sizeof(buf)), "hello world");

    const auto bin = pkgFs->OpenFile(FilePath("products/common/data.bin"));
    ASSERT_NE(bin, nullptr);
    std::vector<uint8_t> vec;
    ASSERT_TRUE(bin->ReadBin(vec));
    EXPECT_EQ(vec, (std::vector<uint8_t>{1, 2, 3, 4, 5, 6}));
    const auto raw = bin->ReadBin();
    ASSERT_NE(raw, nullptr);
    EXPECT_EQ(raw->Size(), 6u);

    const auto empty = pkgFs->OpenFile(FilePath("products/common/empty.bin"));
    ASSERT_NE(empty, nullptr);
    ASSERT_TRUE(empty->ReadBin(vec));
    EXPECT_TRUE(vec.empty());

    // Sub-system views and distinct GetPath identities.
    const auto sub1 = pkgFs->CreateSubSystem("products", false);
    ASSERT_NE(sub1, nullptr);
    const auto sub2 = sub1->CreateSubSystem("common", false);
    ASSERT_NE(sub2, nullptr);
    EXPECT_TRUE(sub2->FileExist(FilePath("data.bin")));
    EXPECT_NE(pkgFs->GetPath().GetStr(), sub1->GetPath().GetStr());
    EXPECT_NE(sub1->GetPath().GetStr(), sub2->GetPath().GetStr());
    EXPECT_EQ(pkgFs->CreateSubSystem("products", true), nullptr);
    EXPECT_EQ(pkgFs->CreateSubSystem("../escape", false), nullptr);
}

TEST(PackageFileSystemTest, EnforcesReadOnlyBoundary)
{
    sky_test::ScopedTempDir tmp("sky_pkg_fs_test");
    sky_test::WritePackageVolume(tmp.root / "resource001.pkg", "configs/a.txt", "hello");

    const auto pkgFs = OpenPkg(tmp.root, "resource001.pkg");
    ASSERT_TRUE(pkgFs->IsValid());
    EXPECT_TRUE(pkgFs->IsReadOnly());
    EXPECT_EQ(pkgFs->CreateOrOpenFile(FilePath("configs/new.txt")), nullptr);
    EXPECT_FALSE(pkgFs->Rename(FilePath("configs/a.txt"), FilePath("configs/b.txt")));
    const uint8_t payload[2] = {1, 2};
    EXPECT_EQ(pkgFs->WriteFileExclusive(FilePath("x"), payload).error, FileOperationError::Unsupported);
    EXPECT_EQ(pkgFs->ReplaceFileAtomic(FilePath("x"), FilePath("y")).error, FileOperationError::Unsupported);
    EXPECT_EQ(pkgFs->RemoveFile(FilePath("configs/a.txt")).error, FileOperationError::Unsupported);
    FileLockPtr lock;
    EXPECT_EQ(pkgFs->AcquireFileLock(FilePath("lock"), lock).error, FileOperationError::Unsupported);

    const auto file = pkgFs->OpenFile(FilePath("configs/a.txt"));
    ASSERT_NE(file, nullptr);
    EXPECT_FALSE(file->AppendData("more", 4).has_value());
    EXPECT_EQ(file->WriteAsArchive(), nullptr);
}

TEST(PackageFileSystemTest, RejectsCorruptAndTruncatedContainers)
{
    sky_test::ScopedTempDir tmp("sky_pkg_fs_test");

    // Invalid magic.
    sky_test::WritePackageVolume(tmp.root / "bad_magic.pkg", "a.txt", "x", 1, 1, 0x1234, false);
    EXPECT_FALSE(OpenPkg(tmp.root, "bad_magic.pkg")->IsValid());

    // Unsupported version.
    sky_test::PackageVolumeOptions opts;
    opts.version = 1;
    sky_test::WritePackageVolume(tmp.root / "bad_ver.pkg", {{.path = "a.txt", .payload = "x"}}, opts);
    EXPECT_FALSE(OpenPkg(tmp.root, "bad_ver.pkg")->IsValid());

    // Case-colliding entries rejected within a single volume.
    sky_test::WritePackageVolume(tmp.root / "case_dup.pkg", {
        {.path = "products/Foo.bin", .payload = "1"},
        {.path = "products/foo.bin", .payload = "2"},
    });
    EXPECT_FALSE(OpenPkg(tmp.root, "case_dup.pkg")->IsValid());

    // Corrupt TOC CRC.
    opts             = {};
    opts.corruptTocCrc = true;
    sky_test::WritePackageVolume(tmp.root / "bad_toc_crc.pkg", {{.path = "a.txt", .payload = "x"}}, opts);
    EXPECT_FALSE(OpenPkg(tmp.root, "bad_toc_crc.pkg")->IsValid());

    // Truncated TOC tail.
    opts                   = {};
    opts.truncateTailBytes = 5;
    sky_test::WritePackageVolume(tmp.root / "truncated.pkg", {{.path = "a.txt", .payload = "hello"}}, opts);
    EXPECT_FALSE(OpenPkg(tmp.root, "truncated.pkg")->IsValid());

    // volumeIndex > volumeCount.
    opts             = {};
    opts.volumeIndex = 2;
    opts.volumeCount = 1;
    sky_test::WritePackageVolume(tmp.root / "bad_idx.pkg", {{.path = "a.txt", .payload = "x"}}, opts);
    EXPECT_FALSE(OpenPkg(tmp.root, "bad_idx.pkg")->IsValid());

    // Non-canonical TOC paths (traversal / dot segment / duplicate).
    sky_test::WritePackageVolume(tmp.root / "dotdot.pkg", {{.path = "../evil.txt", .payload = "x"}});
    EXPECT_FALSE(OpenPkg(tmp.root, "dotdot.pkg")->IsValid());
    sky_test::WritePackageVolume(tmp.root / "dot.pkg", {{.path = "./a.txt", .payload = "x"}});
    EXPECT_FALSE(OpenPkg(tmp.root, "dot.pkg")->IsValid());
    sky_test::WritePackageVolume(tmp.root / "dup.pkg", {
        {.path = "a.txt", .payload = "1"},
        {.path = "a.txt", .payload = "2"},
    });
    EXPECT_FALSE(OpenPkg(tmp.root, "dup.pkg")->IsValid());

    // Unsupported compression method.
    sky_test::WritePackageVolume(tmp.root / "compressed.pkg", {{.path = "a.txt", .payload = "x", .compression = 1}});
    EXPECT_FALSE(OpenPkg(tmp.root, "compressed.pkg")->IsValid());

    // PackageFileSystem::Create always validates volumeCount even for a single-volume group without checkPackageId.
    sky_test::WritePackageVolume(tmp.root / "partial_one.pkg", "a.txt", "x", 1, 2);
    PackageGroupSpec partialGroup;
    partialGroup.name = "partial";
    partialGroup.volumes.push_back({"partial_one.pkg", 0});
    EXPECT_EQ(PackageFileSystem::Create(FileSystemPtr(new NativeFileSystem(FilePath(tmp.root.string()))), {partialGroup}), nullptr);

    // Entry payload CRC mismatch clears outputs and rejects archive/binary reads.
    sky_test::WritePackageVolume(tmp.root / "bad_payload_crc.pkg", {
        {.path = "a.txt", .payload = "hello", .overrideCrc = true, .crc = 0xDEADBEEFu},
    });
    const auto badPayload = OpenPkg(tmp.root, "bad_payload_crc.pkg");
    ASSERT_TRUE(badPayload->IsValid());
    const auto file = badPayload->OpenFile(FilePath("a.txt"));
    ASSERT_NE(file, nullptr);
    std::vector<uint8_t> vec = {9, 9};
    EXPECT_FALSE(file->ReadBin(vec));
    EXPECT_TRUE(vec.empty());
    std::string text = "stale";
    EXPECT_FALSE(file->ReadString(text));
    EXPECT_TRUE(text.empty());
    EXPECT_EQ(file->ReadBin(), nullptr);
    EXPECT_EQ(file->ReadAsArchive(), nullptr);
}

TEST(PackageFileSystemTest, MultiFileSystemSubSystemAndIdentity)
{
    sky_test::ScopedTempDir tmp("sky_pkg_fs_test");
    sky_test::WritePackageVolume(tmp.root / "v1.pkg", "configs/a.txt", "from-v1", 1, 2);
    sky_test::WritePackageVolume(tmp.root / "v2.pkg", "configs/b.txt", "from-v2", 2, 2);

    CounterPtr<MultiFileSystem> multi = new MultiFileSystem();
    multi->AddFileSystem(nullptr);
    multi->AddFileSystem(OpenPkg(tmp.root, "v1.pkg"));
    multi->AddFileSystem(OpenPkg(tmp.root, "v2.pkg"));

    EXPECT_TRUE(multi->IsReadOnly());
    const auto sub = multi->CreateSubSystem("configs", false);
    ASSERT_NE(sub, nullptr);
    EXPECT_NE(multi->GetPath().GetStr(), sub->GetPath().GetStr());
    EXPECT_TRUE(sub->FileExist(FilePath("a.txt")));
    EXPECT_TRUE(sub->FileExist(FilePath("b.txt")));

    std::string text;
    ASSERT_TRUE(sub->OpenFile(FilePath("b.txt"))->ReadString(text));
    EXPECT_EQ(text, "from-v2");
}

// Optional cross-language check: generate a fixture with `AssetTool pack`
// and run with SKY_PKG_FIXTURE=<bundle-root>.
TEST(PackageFileSystemTest, ReadsPythonFixture)
{
    const char *root = std::getenv("SKY_PKG_FIXTURE");
    if (root == nullptr) {
        GTEST_SKIP() << "SKY_PKG_FIXTURE not set";
    }

    const char *volumeName = std::getenv("SKY_PKG_VOLUME");
    const auto  pkgFs      = OpenPkg(root, volumeName != nullptr ? volumeName : "base001.pkg");
    ASSERT_TRUE(pkgFs->IsValid());
    const char *entry = std::getenv("SKY_PKG_ENTRY");
    const auto  file  = pkgFs->OpenFile(FilePath(entry != nullptr ? entry : "configs/probe.txt"));
    ASSERT_NE(file, nullptr);
    std::string text;
    ASSERT_TRUE(file->ReadString(text));
    if (entry == nullptr || std::string(entry) == "configs/probe.txt") {
        EXPECT_EQ(text, "pkg probe\n");
    } else {
        EXPECT_FALSE(text.empty());
    }
}

TEST(PackageFileSystemTest, ConcurrentReadRangeAndLogicalPathNormalization)
{
    sky_test::ScopedTempDir tmp("sky_pkg_fs_test");
    std::string   payload(32768, '\0');
    for (size_t i = 0; i < payload.size(); ++i) {
        payload[i] = static_cast<char>((i * 17u + 3u) & 0x7Fu);
    }
    sky_test::WritePackageVolume(tmp.root / "resource001.pkg", {
        {.path = "products/common/blob.bin", .payload = payload},
    });
    const auto pkgFs = OpenPkg(tmp.root, "resource001.pkg");
    ASSERT_TRUE(pkgFs->IsValid());
    const auto file = pkgFs->OpenFile(FilePath("products/common/blob.bin"));
    ASSERT_NE(file, nullptr);
    uint64_t fileSize = 0;
    ASSERT_TRUE(file->GetSize(fileSize));
    EXPECT_EQ(fileSize, payload.size());

    // Out-of-range ReadRange must fail explicitly.
    uint8_t oob[4] = {};
    EXPECT_EQ(file->ReadRange(payload.size(), 1, oob).error, FileReadError::OutOfRange);

    // Concurrent positional ReadRange across threads must return exact slices.
    std::vector<std::thread> threads;
    std::atomic<uint32_t>    failures{0};
    for (size_t t = 0; t < 8; ++t) {
        threads.emplace_back([&, t]() {
            std::vector<uint8_t> buf(2048);
            for (size_t iter = 0; iter < 16; ++iter) {
                const uint64_t offset = ((t * 1024u) + (iter * 257u)) % (payload.size() - buf.size());
                const auto     res    = file->ReadRange(offset, buf.size(), buf.data());
                if (!res || res.bytesRead != buf.size() || std::memcmp(buf.data(), payload.data() + offset, buf.size()) != 0) {
                    failures.fetch_add(1);
                }
            }
        });
    }
    for (auto &th : threads) {
        th.join();
    }
    EXPECT_EQ(failures.load(), 0u);

    // Unified NormalizeLogicalPath & FilePath hash consistency.
    std::string norm;
    EXPECT_TRUE(NormalizeLogicalPath("./a\\b//c.bin", norm));
    EXPECT_EQ(norm, "a/b/c.bin");
    EXPECT_FALSE(NormalizeLogicalPath("../escape.bin", norm));
    EXPECT_FALSE(NormalizeLogicalPath("/abs/path.bin", norm));
    EXPECT_FALSE(NormalizeLogicalPath("C:/win/path.bin", norm));

    const FilePath p1("a/b/c.bin");
    const FilePath p2(std::filesystem::path("a/b/c.bin"));
    EXPECT_EQ(p1, p2);
    EXPECT_EQ(std::hash<FilePath>{}(p1), std::hash<FilePath>{}(p2));
}

TEST(PackageWriterTest, CollectsDirectoryEntriesPacksOversizedSoloVolumeAndRejectsOver999Volumes)
{
    sky_test::ScopedTempDir tmp("sky_pkg_fs_test");
    const auto              stage = tmp.root / "stage";
    const auto              out   = tmp.root / "out";
    ASSERT_TRUE(sky_test::WriteTextFile(stage / "configs/modules_game.json", "{\"modules\":[]}"));
    ASSERT_TRUE(sky_test::WriteTextFile(stage / "products/a.bin", std::string(120, 'A')));
    ASSERT_TRUE(sky_test::WriteTextFile(stage / "products/big.bin", std::string(512, 'B')));
    ASSERT_TRUE(sky_test::WriteTextFile(stage / "products/shaders/distribution.json", "{\"formatVersion\":2}"));

    // Collect entries cleanly and pack with volume cap forcing multi-volume + oversized solo volume for big.bin.
    std::vector<PackageWriteEntry> allEntries;
    std::string                    err;
    ASSERT_TRUE(CollectDirectoryPackageEntries(stage, {"configs", "products"}, allEntries, err)) << err;
    ASSERT_EQ(allEntries.size(), 4u);

    PackageWriteOptions opts;
    opts.outputDir        = out;
    opts.packageId        = "com.skyengine.test";
    opts.volumeLimitBytes = 256u;
    opts.groups           = {PackageWriteGroup{"base", allEntries}};

    const auto written = WritePackage(opts);
    ASSERT_TRUE(written.ok) << written.error;
    ASSERT_TRUE(std::filesystem::is_regular_file(out / PKG_META_FILENAME));
    ASSERT_EQ(written.groups.size(), 1u);
    EXPECT_GT(written.groups[0].volumes.size(), 1u);

    PackageGroupSpec gs;
    gs.name              = written.groups[0].name;
    gs.expectedPackageId = written.groups[0].packageId;
    gs.checkPackageId    = true;
    for (const auto &v : written.groups[0].volumes) {
        gs.volumes.push_back({v.file, v.size});
    }
    const auto pkgFs = PackageFileSystem::Create(FileSystemPtr(new NativeFileSystem(FilePath(out.string()), true)), {gs});
    ASSERT_NE(pkgFs, nullptr);
    std::string text;
    ASSERT_TRUE(pkgFs->OpenFile("configs/modules_game.json")->ReadString(text));
    EXPECT_EQ(text, "{\"modules\":[]}");
    ASSERT_TRUE(pkgFs->OpenFile("products/big.bin")->ReadString(text));
    EXPECT_EQ(text, std::string(512, 'B'));
    ASSERT_TRUE(pkgFs->OpenFile("products/shaders/distribution.json")->ReadString(text));
    EXPECT_EQ(text, "{\"formatVersion\":2}");

    // >999 volumes fails cleanly without leaving package.meta.
    const auto          manyOut = tmp.root / "too_many";
    PackageWriteOptions manyOpts;
    manyOpts.outputDir        = manyOut;
    manyOpts.packageId        = "com.skyengine.test";
    manyOpts.volumeLimitBytes = 64u;
    PackageWriteGroup manyGroup{"base", {}};
    for (int i = 0; i < 1005; ++i) {
        manyGroup.entries.push_back({.logicalPath = "products/f_" + std::to_string(i) + ".bin",
                                     .memoryBytes = std::vector<uint8_t>(32u, 0x5Au),
                                     .useMemory   = true});
    }
    manyOpts.groups    = {std::move(manyGroup)};
    const auto manyRes = WritePackage(manyOpts);
    EXPECT_FALSE(manyRes.ok);
    EXPECT_FALSE(std::filesystem::exists(manyOut / PKG_META_FILENAME));
}

TEST(NativeFileSystemTest, ReadOnlyModeRejectsMutationsAndPropagatesToSubSystems)
{
    sky_test::ScopedTempDir tmp("sky_pkg_fs_test");
    ASSERT_TRUE(sky_test::WriteTextFile(tmp.root / "sub/hello.txt", "read-only-ok"));

    FileSystemPtr ro = new NativeFileSystem(FilePath(tmp.root.string()), true);
    EXPECT_TRUE(ro->IsReadOnly());
    EXPECT_EQ(ro->CreateOrOpenFile("new.txt"), nullptr);
    EXPECT_EQ(ro->CreateSubSystem("missing_dir", true), nullptr);
    EXPECT_FALSE(std::filesystem::exists(tmp.root / "missing_dir"));
    const uint8_t bytes[2] = {1, 2};
    EXPECT_EQ(ro->WriteFileExclusive("x.bin", bytes).error, FileOperationError::Unsupported);
    EXPECT_EQ(ro->ReplaceFileAtomic("a", "b").error, FileOperationError::Unsupported);
    EXPECT_EQ(ro->InstallFileNoReplace("a", "b").error, FileOperationError::Unsupported);
    EXPECT_EQ(ro->RemoveFile("sub/hello.txt").error, FileOperationError::Unsupported);
    FileLockPtr lock;
    EXPECT_EQ(ro->AcquireFileLock("lock", lock).error, FileOperationError::Unsupported);

    const auto sub = ro->CreateSubSystem("sub", false);
    ASSERT_NE(sub, nullptr);
    EXPECT_TRUE(sub->IsReadOnly());
    std::string text;
    ASSERT_TRUE(sub->OpenFile("hello.txt")->ReadString(text));
    EXPECT_EQ(text, "read-only-ok");
    EXPECT_EQ(sub->CreateOrOpenFile("nope.txt"), nullptr);
}
