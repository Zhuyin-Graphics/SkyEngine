// Blind tests for Core file I/O, handle lifecycle, AppendData, ListFiles, CopyFileExclusive,
// SKYPGK2 crash-safe commit, RemoveStalePackages, and Task::RunSync.

#include <core/async/Task.h>
#include <core/crypto/crc32/Crc32.h>
#include <core/file/BinaryCodec.h>
#include <core/file/FileSystem.h>
#include <core/file/FileTransaction.h>
#include <core/file/PackageFormat.h>
#include <core/file/PackageWriter.h>
#include <core/util/Uuid.h>

#include "PackageTestWriter.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <barrier>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <limits>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <thread>
#include <type_traits>
#include <vector>

using namespace sky;

namespace {

    struct ScopedTempDir {
        std::filesystem::path root;

        explicit ScopedTempDir(std::string_view prefix)
        {
            std::error_code ec;
            const auto      base = std::filesystem::temp_directory_path(ec);
            EXPECT_FALSE(ec);
            root = base / (std::string(prefix) + "-" + Uuid::Create().ToString());
            std::filesystem::create_directories(ToNativeFsPath(root), ec);
            EXPECT_FALSE(ec);
        }

        ~ScopedTempDir()
        {
            if (root.empty()) {
                return;
            }
            std::error_code       ec;
            std::filesystem::path target = root;
#if defined(_WIN32)
            // Always prefix with \\?\ so recursive remove_all handles >260-char descendants.
            const auto absRoot = std::filesystem::absolute(root, ec);
            if (!ec) {
                auto normalized = absRoot.lexically_normal();
                normalized.make_preferred();
                auto native = normalized.native();
                if (!native.starts_with(L"\\\\?\\")) {
                    if (native.starts_with(L"\\\\")) {
                        native = std::wstring(L"\\\\?\\UNC\\") + native.substr(2u);
                    } else {
                        native = std::wstring(L"\\\\?\\") + native;
                    }
                }
                target = std::filesystem::path(std::move(native));
            }
            ec.clear();
#else
            target = ToNativeFsPath(root);
#endif
            std::filesystem::remove_all(target, ec);
            EXPECT_FALSE(ec);
        }
    };

    bool WriteRawBytes(const std::filesystem::path &path, std::span<const uint8_t> bytes)
    {
        std::error_code ec;
        std::filesystem::create_directories(ToNativeFsPath(path.parent_path()), ec);
        if (ec) {
            return false;
        }
        std::ofstream out(ToNativeFsPath(path), std::ios::binary | std::ios::trunc);
        if (!out.is_open()) {
            return false;
        }
        if (!bytes.empty()) {
            out.write(reinterpret_cast<const char *>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
        }
        return static_cast<bool>(out);
    }

    bool ReadRawBytes(const std::filesystem::path &path, std::vector<uint8_t> &out)
    {
        std::ifstream in(ToNativeFsPath(path), std::ios::binary | std::ios::ate);
        if (!in.is_open()) {
            return false;
        }
        const auto pos = in.tellg();
        if (pos < 0) {
            return false;
        }
        out.resize(static_cast<size_t>(pos));
        in.seekg(0, std::ios::beg);
        if (!out.empty()) {
            in.read(reinterpret_cast<char *>(out.data()), static_cast<std::streamsize>(out.size()));
        }
        return static_cast<bool>(in);
    }

    // Builds a self-verifying versioned payload so torn or mixed reads are detected deterministically.
    std::vector<uint8_t> MakeVersionedPayload(uint32_t version, size_t bodySize)
    {
        constexpr uint32_t   MAGIC = 0x52414345u;
        std::vector<uint8_t> buf(16u + bodySize, 0u);
        WriteU32LE(buf.data() + 0u, MAGIC);
        WriteU32LE(buf.data() + 4u, version);
        WriteU32LE(buf.data() + 8u, static_cast<uint32_t>(bodySize));
        for (size_t i = 0; i < bodySize; ++i) {
            buf[12u + i] = static_cast<uint8_t>((version * 37u + i * 13u + 5u) & 0xFFu);
        }
        const uint32_t crc = CalcCrc32(buf.data(), 12u + bodySize);
        WriteU32LE(buf.data() + 12u + bodySize, crc);
        return buf;
    }

    bool VerifyVersionedPayload(std::span<const uint8_t> bytes, uint32_t &outVersion)
    {
        constexpr uint32_t MAGIC = 0x52414345u;
        if (bytes.size() < 16u) {
            return false;
        }
        if (ReadU32LE(bytes.data() + 0u) != MAGIC) {
            return false;
        }
        const uint32_t version  = ReadU32LE(bytes.data() + 4u);
        const uint32_t bodySize = ReadU32LE(bytes.data() + 8u);
        if (bytes.size() != static_cast<size_t>(16u) + bodySize) {
            return false;
        }
        const uint32_t expectedCrc = ReadU32LE(bytes.data() + 12u + bodySize);
        const uint32_t actualCrc   = CalcCrc32(bytes.data(), 12u + bodySize);
        if (actualCrc != expectedCrc) {
            return false;
        }
        for (size_t i = 0; i < bodySize; ++i) {
            const uint8_t expectedByte = static_cast<uint8_t>((version * 37u + i * 13u + 5u) & 0xFFu);
            if (bytes[12u + i] != expectedByte) {
                return false;
            }
        }
        outVersion = version;
        return true;
    }

    // Intercepts payload ReadRange calls on a package volume to simulate short reads after mount.
    class ShortReadInjectingFile final : public IFile {
    public:
        ShortReadInjectingFile(FilePtr innerFile, std::atomic<bool> *armedFlag, std::atomic<bool> *reportNoneFlag)
            : inner(std::move(innerFile)), armed(armedFlag), reportNoneOnShort(reportNoneFlag)
        {
        }

        bool GetSize(uint64_t &outSize) const override
        {
            return inner && inner->GetSize(outSize);
        }

        FileReadResult ReadRange(uint64_t offset, uint64_t size, uint8_t *out) const override
        {
            if (!inner) {
                return {FileReadError::IOError, 0u};
            }
            if (armed != nullptr && armed->load(std::memory_order_acquire) && size > 1u) {
                const uint64_t truncated = size - 1u;
                const auto     res       = inner->ReadRange(offset, truncated, out);
                if (!res) {
                    return res;
                }
                if (reportNoneOnShort != nullptr && reportNoneOnShort->load(std::memory_order_acquire)) {
                    return {FileReadError::None, truncated};
                }
                return {FileReadError::ShortRead, truncated};
            }
            return inner->ReadRange(offset, size, out);
        }

        IStreamArchivePtr ReadAsArchive() override
        {
            return inner ? inner->ReadAsArchive() : nullptr;
        }
        OStreamArchivePtr WriteAsArchive() override
        {
            return nullptr;
        }
        bool ReadBin(std::vector<uint8_t> &out) override
        {
            return inner && inner->ReadBin(out);
        }
        bool ReadString(std::string &out) override
        {
            return inner && inner->ReadString(out);
        }
        BinaryDataPtr ReadBin() override
        {
            return inner ? inner->ReadBin() : nullptr;
        }
        std::optional<uint64_t> AppendData(const char *, uint64_t) override
        {
            return std::nullopt;
        }
        std::string GetPath() const override
        {
            return inner ? inner->GetPath() : std::string{};
        }

    private:
        FilePtr            inner;
        std::atomic<bool> *armed             = nullptr;
        std::atomic<bool> *reportNoneOnShort = nullptr;
    };

    class ShortReadInjectingFs final : public IFileSystem {
    public:
        explicit ShortReadInjectingFs(FileSystemPtr backingFs) : backing(std::move(backingFs))
        {
        }

        std::atomic<bool> armed{false};
        std::atomic<bool> reportNoneOnShort{false};

        bool FileExist(const FilePath &path) const override
        {
            return backing && backing->FileExist(path);
        }
        FilePtr OpenFile(const FilePath &name) override
        {
            if (!backing) {
                return nullptr;
            }
            auto file = backing->OpenFile(name);
            if (!file) {
                return nullptr;
            }
            return new ShortReadInjectingFile(std::move(file), &armed, &reportNoneOnShort);
        }
        FilePtr CreateOrOpenFile(const FilePath &) override
        {
            return nullptr;
        }
        const FilePath &GetPath() const override
        {
            return backing->GetPath();
        }

    private:
        FileSystemPtr backing;
    };

    std::filesystem::path BuildDeepRootOver260Chars(const std::filesystem::path &baseRoot)
    {
        auto current = baseRoot;
        int  level   = 0;
        while (current.string().size() < 285u) {
            current /= ("nested_dir_segment_0123456789_" + std::to_string(level++));
        }
        return current;
    }

    class RecordingSyncTask final : public Task {
    public:
        explicit RecordingSyncTask(bool returnValue) : resultToReturn(returnValue)
        {
        }

        bool                        resultToReturn = true;
        std::vector<std::string>    events;
        std::thread::id             prepareThread{};
        std::thread::id             workThread{};
        std::thread::id             completeThread{};
        std::optional<bool>         completeResult;

    protected:
        void PrepareWork() override
        {
            prepareThread = std::this_thread::get_id();
            events.emplace_back("prepare");
        }

        bool DoWork() override
        {
            workThread = std::this_thread::get_id();
            events.emplace_back("work");
            return resultToReturn;
        }

        void OnComplete(bool result) override
        {
            completeThread = std::this_thread::get_id();
            completeResult = result;
            events.emplace_back(result ? "complete:true" : "complete:false");
        }
    };

} // namespace

TEST(CoreFileAndPackageHardening, PackageFormatRejectsColonsTraversalsAndNonCanonicalPaths)
{
    const std::vector<std::string> colonRejected = {
        "C:/foo/bar.bin",
        "c:\\foo\\bar.bin",
        "D:relative.bin",
        "Z:/asset.bin",
        "foo.bin:$DATA",
        "products/mesh.bin:$DATA",
        "products/mesh.bin:zone.identifier",
        "dir:alt/file.bin",
        ":leading.bin",
        "trailing.bin:",
        ":",
    };

    for (const auto &bad : colonRejected) {
        SCOPED_TRACE(bad);
        std::string normalized = "stale-value";
        EXPECT_FALSE(NormalizePackageLookupPath(bad, normalized));
        EXPECT_TRUE(normalized.empty());
        EXPECT_FALSE(IsCanonicalPackageTocPath(bad));

        std::string logical = "stale-value";
        EXPECT_FALSE(NormalizeLogicalPath(bad, logical));
        EXPECT_TRUE(logical.empty());
    }

    const std::vector<std::string> traversalOrBad = {
        "../secret.bin",
        "a/../b.bin",
        "a/b/..",
        "..",
        std::string("a\0b.bin", 7u),
        std::string("foo.bin\0", 8u),
    };
    for (const auto &bad : traversalOrBad) {
        std::string normalized = "stale-value";
        EXPECT_FALSE(NormalizePackageLookupPath(bad, normalized));
        EXPECT_TRUE(normalized.empty());
        EXPECT_FALSE(IsCanonicalPackageTocPath(bad));
    }

    std::string out;
    ASSERT_TRUE(NormalizePackageLookupPath("products\\sub/./item.bin", out));
    EXPECT_EQ(out, "products/sub/item.bin");
    EXPECT_FALSE(IsCanonicalPackageTocPath("products\\sub/./item.bin"));
    EXPECT_FALSE(IsCanonicalPackageTocPath("products//item.bin"));
    EXPECT_FALSE(IsCanonicalPackageTocPath("/products/item.bin"));
    EXPECT_FALSE(IsCanonicalPackageTocPath("products/item.bin/"));
    EXPECT_FALSE(IsCanonicalPackageTocPath(""));
    EXPECT_FALSE(IsCanonicalPackageTocPath("."));
    EXPECT_TRUE(IsCanonicalPackageTocPath("products/sub/item.bin"));
    EXPECT_TRUE(IsCanonicalPackageTocPath("a"));

    EXPECT_FALSE(IsPlainPackageFileName("C:pkg.pkg"));
    EXPECT_FALSE(IsPlainPackageFileName("pkg.pkg:$DATA"));
    EXPECT_FALSE(IsPlainPackageFileName("sub/pkg.pkg"));
    EXPECT_FALSE(IsPlainPackageFileName(".."));
    EXPECT_TRUE(IsPlainPackageFileName("base001.pkg"));
}

TEST(CoreFileAndPackageHardening, PackageWriterRejectsColonAndInvalidPathsWithoutPublishingPartialFiles)
{
    ScopedTempDir   tmp("sky-pkg-writer-bad");
    const auto      outDir = tmp.root / "out";
    std::error_code ec;
    std::filesystem::create_directories(outDir, ec);
    ASSERT_FALSE(ec);

    const std::vector<std::string> invalidLogicalPaths = {
        "C:/products/a.bin",
        "products/a.bin:$DATA",
        "dir:stream/a.bin",
        "../escape.bin",
        "/abs/a.bin",
        "products\\a.bin",
        "products//a.bin",
        "",
        std::string("products/a\0b.bin", 16u),
    };

    for (const auto &badPath : invalidLogicalPaths) {
        SCOPED_TRACE(badPath);
        PackageWriteOptions opts;
        opts.outputDir = outDir;
        opts.packageId = "pkg-invalid-path";
        opts.groups    = {
            PackageWriteGroup{
                .name    = "base",
                .entries = {PackageWriteEntry{
                    .logicalPath = badPath,
                    .memoryBytes = {1u, 2u, 3u},
                    .useMemory   = true,
                }},
            },
        };
        const auto res = WritePackage(opts);
        EXPECT_FALSE(res.ok);
        EXPECT_FALSE(res.error.empty());
        EXPECT_FALSE(std::filesystem::exists(outDir / PKG_META_FILENAME));
        EXPECT_TRUE(std::filesystem::is_empty(outDir, ec));
        EXPECT_FALSE(ec);
    }

    const std::vector<std::string> invalidGroups = {"", "Base", "bad/group", "bad:group", std::string(65u, 'a')};
    for (const auto &badGroup : invalidGroups) {
        SCOPED_TRACE(badGroup);
        PackageWriteOptions opts;
        opts.outputDir = outDir;
        opts.packageId = "pkg-invalid-group";
        opts.groups    = {
            PackageWriteGroup{
                .name    = badGroup,
                .entries = {PackageWriteEntry{.logicalPath = "a.bin", .memoryBytes = {1u}, .useMemory = true}},
            },
        };
        const auto res = WritePackage(opts);
        EXPECT_FALSE(res.ok);
        EXPECT_FALSE(res.error.empty());
        EXPECT_TRUE(std::filesystem::is_empty(outDir, ec));
    }

    PackageWriteOptions dupGroupOpts;
    dupGroupOpts.outputDir = outDir;
    dupGroupOpts.packageId = "pkg-dup-group";
    dupGroupOpts.groups    = {
        {.name = "base", .entries = {{.logicalPath = "a.bin", .memoryBytes = {1u}, .useMemory = true}}},
        {.name = "base", .entries = {{.logicalPath = "b.bin", .memoryBytes = {2u}, .useMemory = true}}},
    };
    const auto dupRes = WritePackage(dupGroupOpts);
    EXPECT_FALSE(dupRes.ok);
    EXPECT_FALSE(dupRes.error.empty());
    EXPECT_TRUE(std::filesystem::is_empty(outDir, ec));

    PackageWriteOptions missingSrcOpts;
    missingSrcOpts.outputDir = outDir;
    missingSrcOpts.packageId = "pkg-missing-src";
    missingSrcOpts.groups    = {
        {.name = "base", .entries = {{.logicalPath = "a.bin", .sourcePath = tmp.root / "nonexistent.bin", .useMemory = false}}},
    };
    EXPECT_FALSE(WritePackage(missingSrcOpts).ok);
    EXPECT_TRUE(std::filesystem::is_empty(outDir, ec));

    PackageWriteOptions dirSrcOpts;
    dirSrcOpts.outputDir = outDir;
    dirSrcOpts.packageId = "pkg-dir-src";
    dirSrcOpts.groups    = {
        {.name = "base", .entries = {{.logicalPath = "a.bin", .sourcePath = outDir, .useMemory = false}}},
    };
    EXPECT_FALSE(WritePackage(dirSrcOpts).ok);
    EXPECT_TRUE(std::filesystem::is_empty(outDir, ec));
}

TEST(CoreFileAndPackageHardening, PackageWriterRejectsSymlinksAndCaseCollisionsAndPreservesPriorPackage)
{
    ScopedTempDir   tmp("sky-pkg-writer-collisions");
    const auto      srcDir = tmp.root / "src";
    const auto      outDir = tmp.root / "out";
    std::error_code ec;
    std::filesystem::create_directories(srcDir / "products", ec);
    ASSERT_FALSE(ec);

    const std::vector<uint8_t> goodBytes = {'G', 'O', 'O', 'D', '1', '2', '3', '4'};
    ASSERT_TRUE(WriteRawBytes(srcDir / "products" / "valid.bin", goodBytes));

    PackageWriteOptions initialOpts;
    initialOpts.outputDir = outDir;
    initialOpts.packageId = "initial-pkg";
    initialOpts.groups    = {
        {.name    = "base",
         .entries = {{.logicalPath = "products/valid.bin", .sourcePath = srcDir / "products" / "valid.bin", .useMemory = false}}},
    };
    const auto initialRes = WritePackage(initialOpts);
    ASSERT_TRUE(initialRes.ok) << initialRes.error;
    std::vector<uint8_t> initialMetaBytes;
    ASSERT_TRUE(ReadRawBytes(initialRes.manifestPath, initialMetaBytes));

    PackageWriteOptions intraCollision;
    intraCollision.outputDir = outDir;
    intraCollision.packageId = "intra-collision";
    intraCollision.groups    = {
        {.name    = "base",
         .entries = {
             {.logicalPath = "products/Mesh.bin", .memoryBytes = {1u, 2u}, .useMemory = true},
             {.logicalPath = "products/mesh.bin", .memoryBytes = {3u, 4u}, .useMemory = true},
         }},
    };
    const auto intraRes = WritePackage(intraCollision);
    EXPECT_FALSE(intraRes.ok);
    EXPECT_FALSE(intraRes.error.empty());

    PackageWriteOptions crossCollision;
    crossCollision.outputDir = outDir;
    crossCollision.packageId = "cross-collision";
    crossCollision.groups    = {
        {.name = "base", .entries = {{.logicalPath = "products/Texture.bin", .memoryBytes = {1u}, .useMemory = true}}},
        {.name = "dlc", .entries = {{.logicalPath = "products/texture.bin", .memoryBytes = {2u}, .useMemory = true}}},
    };
    const auto crossRes = WritePackage(crossCollision);
    EXPECT_FALSE(crossRes.ok);
    EXPECT_FALSE(crossRes.error.empty());

    std::vector<uint8_t> afterCollisionMeta;
    ASSERT_TRUE(ReadRawBytes(initialRes.manifestPath, afterCollisionMeta));
    EXPECT_EQ(afterCollisionMeta, initialMetaBytes);

    const auto symFile = srcDir / "products" / "linked.bin";
    std::filesystem::create_symlink(srcDir / "products" / "valid.bin", symFile, ec);
#if defined(_WIN32)
    if (ec) {
        GTEST_SKIP() << "Symlinks unavailable on this Windows host: " << ec.message();
    }
#endif
    ASSERT_FALSE(ec);

    PackageWriteOptions symlinkOpts;
    symlinkOpts.outputDir = tmp.root / "sym_out";
    symlinkOpts.packageId = "sym-pkg";
    symlinkOpts.groups    = {
        {.name = "base", .entries = {{.logicalPath = "products/linked.bin", .sourcePath = symFile, .useMemory = false}}},
    };
    const auto symRes = WritePackage(symlinkOpts);
    EXPECT_FALSE(symRes.ok);
    EXPECT_FALSE(symRes.error.empty());
    EXPECT_FALSE(std::filesystem::exists(symlinkOpts.outputDir / PKG_META_FILENAME));

    std::vector<PackageWriteEntry> collected;
    std::string                    collectErr;
    EXPECT_FALSE(CollectDirectoryPackageEntries(srcDir, {"products"}, collected, collectErr));
    EXPECT_FALSE(collectErr.empty());
}

TEST(CoreFileAndPackageHardening, PackageWriterCrashSafeCommitPreservesPriorValidPackageWhenTargetBlockedByDirectory)
{
    ScopedTempDir   tmp("sky-pkg-crash-safe-commit");
    const auto      outDir = tmp.root / "out";
    std::error_code ec;
    std::filesystem::create_directories(outDir, ec);
    ASSERT_FALSE(ec);

    // 1. Publish a valid v1 package with base001.pkg + package.meta.
    const std::vector<uint8_t> v1Payload = {'V', '1', '_', 'G', 'O', 'O', 'D', '_', 'P', 'K', 'G'};
    PackageWriteOptions        v1Opts;
    v1Opts.outputDir = outDir;
    v1Opts.packageId = "crash-safe-v1";
    v1Opts.groups    = {
        {.name = "base", .entries = {{.logicalPath = "products/item.bin", .memoryBytes = v1Payload, .useMemory = true}}},
    };
    const auto v1Res = WritePackage(v1Opts);
    ASSERT_TRUE(v1Res.ok) << v1Res.error;
    ASSERT_EQ(v1Res.groups.size(), 1u);
    ASSERT_EQ(v1Res.groups[0].volumes.size(), 1u);

    const auto           v1VolPath = outDir / v1Res.groups[0].volumes[0].file;
    std::vector<uint8_t> v1MetaBytes;
    std::vector<uint8_t> v1VolBytes;
    ASSERT_TRUE(ReadRawBytes(v1Res.manifestPath, v1MetaBytes));
    ASSERT_TRUE(ReadRawBytes(v1VolPath, v1VolBytes));

    // 2. Plant a directory blocking a second group's output filename ("dlc001.pkg").
    const auto blockerDir = outDir / "dlc001.pkg";
    ASSERT_TRUE(WriteRawBytes(blockerDir / "pinned.txt", std::vector<uint8_t>{'p', 'i', 'n'}));

    // 3. Attempt v2 commit replacing base001.pkg AND creating dlc001.pkg -> must fail closed and preserve v1.
    const std::vector<uint8_t> v2BasePayload = {'V', '2', '_', 'B', 'A', 'S', 'E'};
    const std::vector<uint8_t> v2DlcPayload  = {'V', '2', '_', 'D', 'L', 'C'};
    PackageWriteOptions        v2Opts;
    v2Opts.outputDir = outDir;
    v2Opts.packageId = "crash-safe-v2";
    v2Opts.groups    = {
        {.name = "base", .entries = {{.logicalPath = "products/item.bin", .memoryBytes = v2BasePayload, .useMemory = true}}},
        {.name = "dlc", .entries = {{.logicalPath = "products/dlc.bin", .memoryBytes = v2DlcPayload, .useMemory = true}}},
    };
    const auto v2Res = WritePackage(v2Opts);
    EXPECT_FALSE(v2Res.ok);
    EXPECT_FALSE(v2Res.error.empty());

    // Existing v1 package.meta and base001.pkg must be byte-for-byte intact and mountable.
    std::vector<uint8_t> afterMetaBytes;
    std::vector<uint8_t> afterVolBytes;
    ASSERT_TRUE(ReadRawBytes(v1Res.manifestPath, afterMetaBytes));
    ASSERT_TRUE(ReadRawBytes(v1VolPath, afterVolBytes));
    EXPECT_EQ(afterMetaBytes, v1MetaBytes);
    EXPECT_EQ(afterVolBytes, v1VolBytes);
    EXPECT_TRUE(std::filesystem::is_directory(blockerDir, ec));
    EXPECT_TRUE(std::filesystem::exists(blockerDir / "pinned.txt", ec));

    // Verify no leftover staging/backup files remain in outDir.
    for (const auto &entry : std::filesystem::directory_iterator(outDir, ec)) {
        ASSERT_FALSE(ec);
        const auto name = entry.path().filename().string();
        EXPECT_FALSE(name.ends_with(".tmp")) << "Stray temp file: " << name;
        EXPECT_FALSE(name.ends_with(".bak")) << "Stray backup file: " << name;
    }

    const FileSystemPtr roFs = new NativeFileSystem(FilePath(outDir), true);
    const auto          pkg  = PackageFileSystem::Create(
        roFs, {{.name              = "base",
                .expectedPackageId = v1Res.groups[0].packageId,
                .checkPackageId    = true,
                .volumes           = {{v1Res.groups[0].volumes[0].file, v1Res.groups[0].volumes[0].size}}}});
    ASSERT_NE(pkg, nullptr);
    std::vector<uint8_t> readBack;
    ASSERT_TRUE(pkg->OpenFile("products/item.bin")->ReadBin(readBack));
    EXPECT_EQ(readBack, v1Payload);

    // 4. Remove the blocker and upgrade to v2 cleanly, then downgrade back to base-only and confirm stale dlc001.pkg is swept.
    std::filesystem::remove_all(blockerDir, ec);
    ASSERT_FALSE(ec);
    const auto v2Ok = WritePackage(v2Opts);
    ASSERT_TRUE(v2Ok.ok) << v2Ok.error;
    EXPECT_TRUE(std::filesystem::is_regular_file(outDir / "dlc001.pkg"));

    const auto v3Ok = WritePackage(v1Opts);
    ASSERT_TRUE(v3Ok.ok) << v3Ok.error;
    EXPECT_FALSE(std::filesystem::exists(outDir / "dlc001.pkg"));
    EXPECT_TRUE(std::filesystem::is_regular_file(outDir / "base001.pkg"));
    EXPECT_TRUE(std::filesystem::is_regular_file(outDir / PKG_META_FILENAME));
}

TEST(CoreFileAndPackageHardening, RemoveStalePackagesScansFullDirectoryAndRefusesToDeletePkgDirectories)
{
    ScopedTempDir   tmp("sky-pkg-remove-stale-full");
    const auto      dir = tmp.root / "mixed";
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    ASSERT_FALSE(ec);

    const std::vector<uint8_t> dummy = {'x'};
    ASSERT_TRUE(WriteRawBytes(dir / "aaa_stale001.pkg", dummy));
    ASSERT_TRUE(WriteRawBytes(dir / "zzz_stale002.pkg", dummy));
    ASSERT_TRUE(WriteRawBytes(dir / "package.meta", dummy));
    ASSERT_TRUE(WriteRawBytes(dir / "resource.meta", dummy));
    ASSERT_TRUE(WriteRawBytes(dir / "shader.meta", dummy));
    ASSERT_TRUE(WriteRawBytes(dir / "keep_me.txt", dummy));

    // Plant both an EMPTY directory and a non-empty directory named *.pkg to verify non-regular refusal.
    std::filesystem::create_directories(dir / "stale.pkg", ec);
    ASSERT_FALSE(ec);
    ASSERT_TRUE(WriteRawBytes(dir / "nested_stale.pkg" / "pin.txt", dummy));

    std::string errMsg;
    EXPECT_FALSE(RemoveStalePackages(dir, &errMsg));
    EXPECT_FALSE(errMsg.empty());

    // Directories named *.pkg must NEVER be deleted (not even the empty one).
    EXPECT_TRUE(std::filesystem::is_directory(dir / "stale.pkg"));
    EXPECT_TRUE(std::filesystem::is_directory(dir / "nested_stale.pkg"));
    EXPECT_TRUE(std::filesystem::is_regular_file(dir / "nested_stale.pkg" / "pin.txt"));

    // Full directory scan must still have removed EVERY valid stale package/manifest file without early abort.
    EXPECT_FALSE(std::filesystem::exists(dir / "aaa_stale001.pkg"));
    EXPECT_FALSE(std::filesystem::exists(dir / "zzz_stale002.pkg"));
    EXPECT_FALSE(std::filesystem::exists(dir / "package.meta"));
    EXPECT_FALSE(std::filesystem::exists(dir / "resource.meta"));
    EXPECT_FALSE(std::filesystem::exists(dir / "shader.meta"));
    EXPECT_TRUE(std::filesystem::is_regular_file(dir / "keep_me.txt"));

    // Repeating with nullptr outError must report failure cleanly without crashing.
    EXPECT_FALSE(RemoveStalePackages(dir, nullptr));
    EXPECT_TRUE(std::filesystem::is_directory(dir / "stale.pkg"));

    // Regular file passed as outputDir must fail cleanly with both nullptr and non-null outError.
    const auto fileAsDir = tmp.root / "regular_file";
    ASSERT_TRUE(WriteRawBytes(fileAsDir, dummy));
    EXPECT_FALSE(RemoveStalePackages(fileAsDir, nullptr));
    errMsg.clear();
    EXPECT_FALSE(RemoveStalePackages(fileAsDir, &errMsg));
    EXPECT_FALSE(errMsg.empty());

    // Non-empty directory named package.meta also fails cleanly without removing directory contents.
    const auto blockedMetaDir = tmp.root / "blocked_meta";
    ASSERT_TRUE(WriteRawBytes(blockedMetaDir / "package.meta" / "pin.txt", dummy));
    ASSERT_TRUE(WriteRawBytes(blockedMetaDir / "other001.pkg", dummy));
    errMsg.clear();
    EXPECT_FALSE(RemoveStalePackages(blockedMetaDir, &errMsg));
    EXPECT_FALSE(errMsg.empty());
    EXPECT_TRUE(std::filesystem::is_directory(blockedMetaDir / "package.meta"));
    EXPECT_FALSE(std::filesystem::exists(blockedMetaDir / "other001.pkg"));
}

TEST(CoreFileAndPackageHardening, PackageWriterMultiGroupMultiVolumeAtomicRoundTripAndDeterminism)
{
    ScopedTempDir tmp("sky-pkg-writer-roundtrip");
    const auto    srcDir = tmp.root / "src";
    const auto    outA   = tmp.root / "out_a";
    const auto    outB   = tmp.root / "out_b";

    std::vector<uint8_t> diskLarge(5003u);
    for (size_t i = 0; i < diskLarge.size(); ++i) {
        diskLarge[i] = static_cast<uint8_t>((i * 29u + 7u) & 0xFFu);
    }
    const std::vector<uint8_t> diskSmall = {'s', 'm', 'a', 'l', 'l', '!'};
    ASSERT_TRUE(WriteRawBytes(srcDir / "large.bin", diskLarge));
    ASSERT_TRUE(WriteRawBytes(srcDir / "small.bin", diskSmall));

    std::vector<uint8_t> memLarge(4111u);
    for (size_t i = 0; i < memLarge.size(); ++i) {
        memLarge[i] = static_cast<uint8_t>((i * 53u + 11u) & 0xFFu);
    }
    const std::vector<uint8_t> memOne   = {0x7Fu};
    const std::vector<uint8_t> memAlign = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15};

    const auto makeOptions = [&](const std::filesystem::path &outDir) {
        PackageWriteOptions opts;
        opts.outputDir        = outDir;
        opts.packageId        = "deterministic-pkg-v2";
        opts.volumeLimitBytes = 6000u;
        opts.groups           = {
            PackageWriteGroup{
                .name    = "base",
                .entries = {
                    {.logicalPath = "products/empty.bin", .memoryBytes = {}, .useMemory = true},
                    {.logicalPath = "products/one.bin", .memoryBytes = memOne, .useMemory = true},
                    {.logicalPath = "products/fifteen.bin", .memoryBytes = memAlign, .useMemory = true},
                    {.logicalPath = "products/large_disk.bin", .sourcePath = srcDir / "large.bin", .useMemory = false},
                    {.logicalPath = "products/large_mem.bin", .memoryBytes = memLarge, .useMemory = true},
                },
            },
            PackageWriteGroup{
                .name    = "shaders",
                .entries = {
                    {.logicalPath = "shaders/small.bin", .sourcePath = srcDir / "small.bin", .useMemory = false},
                },
            },
        };
        return opts;
    };

    const auto resA = WritePackage(makeOptions(outA));
    const auto resB = WritePackage(makeOptions(outB));
    ASSERT_TRUE(resA.ok) << resA.error;
    ASSERT_TRUE(resB.ok) << resB.error;
    ASSERT_EQ(resA.groups.size(), 2u);
    ASSERT_GE(resA.groups[0].volumes.size(), 2u);

    std::vector<uint8_t> metaA, metaB;
    ASSERT_TRUE(ReadRawBytes(resA.manifestPath, metaA));
    ASSERT_TRUE(ReadRawBytes(resB.manifestPath, metaB));
    EXPECT_EQ(metaA, metaB);
    for (size_t g = 0; g < resA.groups.size(); ++g) {
        ASSERT_EQ(resA.groups[g].volumes.size(), resB.groups[g].volumes.size());
        for (size_t v = 0; v < resA.groups[g].volumes.size(); ++v) {
            std::vector<uint8_t> volA, volB;
            ASSERT_TRUE(ReadRawBytes(outA / resA.groups[g].volumes[v].file, volA));
            ASSERT_TRUE(ReadRawBytes(outB / resB.groups[g].volumes[v].file, volB));
            EXPECT_EQ(volA, volB);
        }
    }

    std::vector<PackageGroupSpec> mountGroups;
    for (const auto &g : resA.groups) {
        PackageGroupSpec spec;
        spec.name              = g.name;
        spec.expectedPackageId = g.packageId;
        spec.checkPackageId    = true;
        for (const auto &v : g.volumes) {
            spec.volumes.push_back({v.file, v.size});
        }
        mountGroups.push_back(std::move(spec));
    }

    const FileSystemPtr srcFs = new NativeFileSystem(FilePath(outA), true);
    const auto          pkgFs = PackageFileSystem::Create(srcFs, mountGroups);
    ASSERT_NE(pkgFs, nullptr);
    ASSERT_TRUE(pkgFs->IsValid());
    EXPECT_TRUE(pkgFs->IsReadOnly());

    std::vector<uint8_t> actual;
    ASSERT_TRUE(pkgFs->OpenFile("products/empty.bin")->ReadBin(actual));
    EXPECT_TRUE(actual.empty());
    ASSERT_TRUE(pkgFs->OpenFile("products/one.bin")->ReadBin(actual));
    EXPECT_EQ(actual, memOne);
    ASSERT_TRUE(pkgFs->OpenFile("products/fifteen.bin")->ReadBin(actual));
    EXPECT_EQ(actual, memAlign);
    ASSERT_TRUE(pkgFs->OpenFile("products/large_disk.bin")->ReadBin(actual));
    EXPECT_EQ(actual, diskLarge);
    ASSERT_TRUE(pkgFs->OpenFile("products/large_mem.bin")->ReadBin(actual));
    EXPECT_EQ(actual, memLarge);
    ASSERT_TRUE(pkgFs->OpenFile("shaders/small.bin")->ReadBin(actual));
    EXPECT_EQ(actual, diskSmall);

    const auto subView = pkgFs->CreateSubSystem("products", false);
    ASSERT_NE(subView, nullptr);
    EXPECT_TRUE(subView->IsReadOnly());
    EXPECT_TRUE(subView->FileExist("large_mem.bin"));
    EXPECT_FALSE(subView->FileExist("shaders/small.bin"));
    EXPECT_EQ(pkgFs->CreateSubSystem("products", true), nullptr);
}

TEST(CoreFileAndPackageHardening, NativeFileScopedReadBinSeesNewInodeAllowsDirDeleteAndSupportsCloseReadHandle)
{
    ScopedTempDir       tmp("sky-native-hybrid-handles");
    NativeFileSystemPtr fs = new NativeFileSystem(FilePath(tmp.root));

    // 1. Mutable NativeFile::ReadBin and GetSize must NOT cache a stale handle across ReplaceFileAtomic.
    const FilePath target("live.bin");
    const auto     v1 = MakeVersionedPayload(1u, 128u);
    const auto     v2 = MakeVersionedPayload(2u, 512u);
    ASSERT_TRUE(fs->WriteFileExclusive("v1.tmp", v1));
    ASSERT_TRUE(fs->ReplaceFileAtomic("v1.tmp", target));

    CounterPtr<NativeFile> liveFile = new NativeFile(FilePath(tmp.root / "live.bin"));
    uint64_t               sz       = 0u;
    ASSERT_TRUE(liveFile->GetSize(sz));
    EXPECT_EQ(sz, v1.size());

    std::vector<uint8_t> vec1;
    ASSERT_TRUE(liveFile->ReadBin(vec1));
    EXPECT_EQ(vec1, v1);

    const auto bin1 = liveFile->ReadBin();
    ASSERT_NE(bin1, nullptr);
    EXPECT_EQ(bin1->Size(), v1.size());

    ASSERT_TRUE(fs->WriteFileExclusive("v2.tmp", v2));
    ASSERT_TRUE(fs->ReplaceFileAtomic("v2.tmp", target));

    // Same NativeFile instance must immediately observe NEW inode size and bytes.
    ASSERT_TRUE(liveFile->GetSize(sz));
    EXPECT_EQ(sz, v2.size());

    std::vector<uint8_t> vec2;
    ASSERT_TRUE(liveFile->ReadBin(vec2));
    EXPECT_EQ(vec2, v2);

    const auto bin2 = liveFile->ReadBin();
    ASSERT_NE(bin2, nullptr);
    ASSERT_EQ(bin2->Size(), v2.size());
    EXPECT_EQ(std::memcmp(bin2->Data(), v2.data(), v2.size()), 0);

    // 2. Deleting parent directory while NativeFile remains alive after GetSize + ReadBin must succeed cleanly.
    const auto subDir = tmp.root / "removable_dir";
    ASSERT_TRUE(WriteRawBytes(subDir / "payload.bin", v1));
    const FilePtr keepAliveFile = new NativeFile(FilePath(subDir / "payload.bin"));
    uint64_t      subSize       = 0u;
    ASSERT_TRUE(keepAliveFile->GetSize(subSize));
    EXPECT_EQ(subSize, v1.size());
    std::vector<uint8_t> subBytes;
    ASSERT_TRUE(keepAliveFile->ReadBin(subBytes));
    EXPECT_EQ(subBytes, v1);
    const auto subBin = keepAliveFile->ReadBin();
    ASSERT_NE(subBin, nullptr);

    std::error_code ec;
    std::filesystem::remove_all(ToNativeFsPath(subDir), ec);
    EXPECT_FALSE(ec) << ec.message();
    EXPECT_FALSE(std::filesystem::exists(ToNativeFsPath(subDir)));

    // 3. Mutable ReadRange pins handle until CloseReadHandle(), then observes newly replaced inode and unlocks dir delete.
    const auto pinnedDir = tmp.root / "pinned_dir";
    ASSERT_TRUE(WriteRawBytes(pinnedDir / "pin.bin", v1));
    NativeFileSystemPtr    pinFs   = new NativeFileSystem(FilePath(pinnedDir));
    CounterPtr<NativeFile> pinFile = new NativeFile(FilePath(pinnedDir / "pin.bin"));

    std::vector<uint8_t> rangeBuf(v1.size(), 0u);
    const auto           r1 = pinFile->ReadRange(0u, v1.size(), rangeBuf.data());
    ASSERT_TRUE(static_cast<bool>(r1));
    EXPECT_EQ(rangeBuf, v1);

    ASSERT_TRUE(pinFs->WriteFileExclusive("v2.tmp", v2));
    ASSERT_TRUE(pinFs->ReplaceFileAtomic("v2.tmp", FilePath("pin.bin")));

    // Scoped ReadBin observes v2 even while ReadRange handle is pinned to v1.
    std::vector<uint8_t> freshReadBin;
    ASSERT_TRUE(pinFile->ReadBin(freshReadBin));
    EXPECT_EQ(freshReadBin, v2);

    // Explicit CloseReadHandle releases the mutable cached read handle (idempotent on repeat).
    pinFile->CloseReadHandle();
    pinFile->CloseReadHandle();

    std::vector<uint8_t> rangeBuf2(v2.size(), 0u);
    const auto           r2 = pinFile->ReadRange(0u, v2.size(), rangeBuf2.data());
    ASSERT_TRUE(static_cast<bool>(r2));
    EXPECT_EQ(rangeBuf2, v2);

    pinFile->CloseReadHandle();
    std::filesystem::remove_all(ToNativeFsPath(pinnedDir), ec);
    EXPECT_FALSE(ec) << ec.message();
    EXPECT_FALSE(std::filesystem::exists(ToNativeFsPath(pinnedDir)));

    // 4. MarkImmutable preserves lock-free ReadRange across concurrent readers.
    const auto immPath = tmp.root / "immutable.bin";
    const auto immData = MakeVersionedPayload(77u, 8192u);
    ASSERT_TRUE(WriteRawBytes(immPath, immData));
    CounterPtr<NativeFile> immFile = new NativeFile(FilePath(immPath));
    immFile->MarkImmutable(immData.size());

    uint64_t immSize = 0u;
    ASSERT_TRUE(immFile->GetSize(immSize));
    EXPECT_EQ(immSize, immData.size());

    constexpr int            THREADS = 6;
    std::barrier             gate(THREADS);
    std::atomic<uint32_t>    mismatches{0u};
    std::vector<std::thread> readers;
    for (int t = 0; t < THREADS; ++t) {
        readers.emplace_back([&, t]() {
            gate.arrive_and_wait();
            std::vector<uint8_t> slice(256u, 0u);
            for (int iter = 0; iter < 60; ++iter) {
                const uint64_t off = static_cast<uint64_t>((t * 173 + iter * 59) % static_cast<int>(immData.size() - slice.size()));
                const auto     res = immFile->ReadRange(off, slice.size(), slice.data());
                if (!res || res.bytesRead != slice.size() || std::memcmp(slice.data(), immData.data() + off, slice.size()) != 0) {
                    mismatches.fetch_add(1u, std::memory_order_relaxed);
                }
            }
        });
    }
    for (auto &th : readers) {
        th.join();
    }
    EXPECT_EQ(mismatches.load(), 0u);
}

TEST(CoreFileAndPackageHardening, AppendDataReturnsOptionalOffsetAndRejectsNullImmutableAndReadOnly)
{
    ScopedTempDir       tmp("sky-append-optional");
    NativeFileSystemPtr fs = new NativeFileSystem(FilePath(tmp.root));

    // 1. Appending to empty file returns optional{0}, clearly distinct from nullopt failure.
    const auto logPath = tmp.root / "append.bin";
    ASSERT_TRUE(WriteRawBytes(logPath, {}));
    CounterPtr<NativeFile> file = new NativeFile(FilePath(logPath));

    static_assert(std::is_same_v<decltype(file->AppendData("a", 1u)), std::optional<uint64_t>>);

    const std::optional<uint64_t> off0 = file->AppendData("hello", 5u);
    ASSERT_TRUE(off0.has_value());
    EXPECT_EQ(*off0, 0u);

    const std::optional<uint64_t> off1 = file->AppendData(" world", 6u);
    ASSERT_TRUE(off1.has_value());
    EXPECT_EQ(*off1, 5u);

    // Embedded NUL bytes append cleanly at exact prior byte offset.
    const char                    binChunk[4] = {'\0', '\x7F', 'A', '\0'};
    const std::optional<uint64_t> off2        = file->AppendData(binChunk, 4u);
    ASSERT_TRUE(off2.has_value());
    EXPECT_EQ(*off2, 11u);

    // size > 0 && data == nullptr must return nullopt without modifying the file.
    const std::optional<uint64_t> badNull = file->AppendData(nullptr, 4u);
    EXPECT_FALSE(badNull.has_value());

    std::vector<uint8_t> content;
    ASSERT_TRUE(file->ReadBin(content));
    ASSERT_EQ(content.size(), 15u);
    EXPECT_EQ(std::memcmp(content.data(), "hello world", 11u), 0);
    EXPECT_EQ(std::memcmp(content.data() + 11u, binChunk, 4u), 0);

    // AppendData must auto-close any cached mutable ReadRange handle so subsequent ReadRange sees new bytes.
    std::vector<uint8_t> headBuf(5u, 0u);
    ASSERT_TRUE(static_cast<bool>(file->ReadRange(0u, 5u, headBuf.data())));
    const std::optional<uint64_t> off3 = file->AppendData("!", 1u);
    ASSERT_TRUE(off3.has_value());
    EXPECT_EQ(*off3, 15u);

    uint8_t    tailByte = 0u;
    const auto tailRead = file->ReadRange(15u, 1u, &tailByte);
    ASSERT_TRUE(static_cast<bool>(tailRead));
    EXPECT_EQ(tailByte, static_cast<uint8_t>('!'));

    // 2. Immutable NativeFile rejects AppendData with nullopt and leaves bytes untouched.
    file->MarkImmutable(16u);
    EXPECT_FALSE(file->AppendData("nope", 4u).has_value());
    uint64_t immSize = 0u;
    ASSERT_TRUE(file->GetSize(immSize));
    EXPECT_EQ(immSize, 16u);

    // 3. Invalid path (existing directory) rejects AppendData with nullopt.
    CounterPtr<NativeFile> dirFile = new NativeFile(FilePath(tmp.root));
    EXPECT_FALSE(dirFile->AppendData("dir", 3u).has_value());

    // 4. Read-only PackageFile rejects AppendData with nullopt.
    const uint64_t pkgSize = sky_test::WritePackageVolume(tmp.root / "ro.pkg", {{.path = "a.bin", .payload = "abc"}});
    const auto     pkgFs   = PackageFileSystem::Create(new NativeFileSystem(FilePath(tmp.root), true),
                                                       {{.name = "base", .volumes = {{"ro.pkg", pkgSize}}}});
    ASSERT_NE(pkgFs, nullptr);
    const auto pkgFile = pkgFs->OpenFile("a.bin");
    ASSERT_NE(pkgFile, nullptr);
    EXPECT_FALSE(pkgFile->AppendData("more", 4u).has_value());
    EXPECT_FALSE(pkgFile->AppendData(nullptr, 1u).has_value());
}

TEST(CoreFileAndPackageHardening, NativeFileSystemListFilesReturnsSortedPosixRelativePathsAndFailsClosed)
{
    ScopedTempDir   tmp("sky-native-listfiles");
    const auto      treeRoot = tmp.root / "tree";
    std::error_code ec;
    std::filesystem::create_directories(treeRoot / "empty_sub", ec);
    ASSERT_FALSE(ec);

    // Empty directory returns true with empty vector (clearing stale entries).
    NativeFileSystemPtr      fs  = new NativeFileSystem(FilePath(treeRoot));
    std::vector<std::string> out = {"stale/entry.bin"};
    ASSERT_TRUE(fs->ListFiles(out));
    EXPECT_TRUE(out.empty());

    // Populate nested files across multiple directories and verify sorted POSIX relative paths.
    ASSERT_TRUE(WriteRawBytes(treeRoot / "z.bin", std::vector<uint8_t>{1u}));
    ASSERT_TRUE(WriteRawBytes(treeRoot / "a" / "b" / "c.txt", std::vector<uint8_t>{2u}));
    ASSERT_TRUE(WriteRawBytes(treeRoot / "a" / "a.txt", std::vector<uint8_t>{3u}));
    ASSERT_TRUE(WriteRawBytes(treeRoot / "M" / "file.dat", std::vector<uint8_t>{4u}));

    out = {"should-be-cleared"};
    ASSERT_TRUE(fs->ListFiles(out));
    const std::vector<std::string> expected = {
        "M/file.dat",
        "a/a.txt",
        "a/b/c.txt",
        "z.bin",
    };
    EXPECT_EQ(out, expected);
    for (const auto &rel : out) {
        EXPECT_EQ(rel.find('\\'), std::string::npos);
        EXPECT_FALSE(rel.starts_with('/'));
    }

    // Read-only NativeFileSystem and SubSystem also list relative sorted files cleanly.
    NativeFileSystemPtr roFs = new NativeFileSystem(FilePath(treeRoot), true);
    ASSERT_TRUE(roFs->ListFiles(out));
    EXPECT_EQ(out, expected);

    const auto subFs = roFs->CreateSubSystem("a", false);
    ASSERT_NE(subFs, nullptr);
    ASSERT_TRUE(subFs->ListFiles(out));
    EXPECT_EQ(out, (std::vector<std::string>{"a.txt", "b/c.txt"}));

    // Missing root directory (NativeFileSystem constructor must not create it) fails closed.
    const auto          missingRoot = tmp.root / "missing_dir";
    NativeFileSystemPtr missingFs   = new NativeFileSystem(FilePath(missingRoot), false);
    EXPECT_FALSE(std::filesystem::exists(missingRoot));
    out = {"stale"};
    EXPECT_FALSE(missingFs->ListFiles(out));

    // Regular file passed as root directory fails closed.
    const auto regularRoot = tmp.root / "not_a_dir.bin";
    ASSERT_TRUE(WriteRawBytes(regularRoot, std::vector<uint8_t>{9u}));
    NativeFileSystemPtr badFs = new NativeFileSystem(FilePath(regularRoot), true);
    EXPECT_FALSE(badFs->ListFiles(out));

    // Deep nested path (>260 chars) succeeds cleanly.
    const auto deepDir = BuildDeepRootOver260Chars(tmp.root) / "list_deep";
    ASSERT_TRUE(WriteRawBytes(deepDir / "sub" / "item.bin", std::vector<uint8_t>{7u}));
    NativeFileSystemPtr deepFs = new NativeFileSystem(FilePath(deepDir), true);
    ASSERT_TRUE(deepFs->ListFiles(out));
    EXPECT_EQ(out, (std::vector<std::string>{"sub/item.bin"}));
}

TEST(CoreFileAndPackageHardening, CopyFileExclusiveCopiesNewFileAndFailsClosedOnExistingDestination)
{
    ScopedTempDir tmp("sky-copy-exclusive");

    const std::vector<uint8_t> srcBytes      = MakeVersionedPayload(10u, 2048u);
    const std::vector<uint8_t> existingBytes = MakeVersionedPayload(99u, 512u);

    const auto srcPath      = tmp.root / "source.bin";
    const auto freshDstPath = tmp.root / "fresh_dest.bin";
    const auto takenDstPath = tmp.root / "taken_dest.bin";
    ASSERT_TRUE(WriteRawBytes(srcPath, srcBytes));
    ASSERT_TRUE(WriteRawBytes(takenDstPath, existingBytes));

    const auto okStatus = CopyFileExclusive(srcPath, freshDstPath);
    ASSERT_TRUE(static_cast<bool>(okStatus)) << okStatus.message;

    std::vector<uint8_t> copied;
    ASSERT_TRUE(ReadRawBytes(freshDstPath, copied));
    EXPECT_EQ(copied, srcBytes);

    // Copying onto an already-existing destination MUST fail with AlreadyExists without overwriting bytes.
    const auto dupStatus = CopyFileExclusive(srcPath, takenDstPath);
    EXPECT_FALSE(static_cast<bool>(dupStatus));
    EXPECT_EQ(dupStatus.error, FileOperationError::AlreadyExists);

    std::vector<uint8_t> preserved;
    ASSERT_TRUE(ReadRawBytes(takenDstPath, preserved));
    EXPECT_EQ(preserved, existingBytes);

    // Copying from a missing source fails cleanly without creating destination.
    const auto missingSrc = tmp.root / "does_not_exist.bin";
    const auto orphanDst  = tmp.root / "never_created.bin";
    const auto missStatus = CopyFileExclusive(missingSrc, orphanDst);
    EXPECT_FALSE(static_cast<bool>(missStatus));
    EXPECT_FALSE(std::filesystem::exists(orphanDst));

    // Empty 0-byte file copies cleanly and still rejects duplicate overwrite.
    const auto emptySrc = tmp.root / "empty_src.bin";
    const auto emptyDst = tmp.root / "empty_dst.bin";
    ASSERT_TRUE(WriteRawBytes(emptySrc, {}));
    ASSERT_TRUE(static_cast<bool>(CopyFileExclusive(emptySrc, emptyDst)));
    EXPECT_EQ(CopyFileExclusive(srcPath, emptyDst).error, FileOperationError::AlreadyExists);
    std::vector<uint8_t> stillEmpty;
    ASSERT_TRUE(ReadRawBytes(emptyDst, stillEmpty));
    EXPECT_TRUE(stillEmpty.empty());

    // Deep >260-char path CopyFileExclusive succeeds cleanly.
    const auto deepDir = BuildDeepRootOver260Chars(tmp.root) / "copy_deep";
    const auto deepSrc = deepDir / "src.bin";
    const auto deepDst = deepDir / "dst.bin";
    ASSERT_TRUE(WriteRawBytes(deepSrc, srcBytes));
    ASSERT_TRUE(static_cast<bool>(CopyFileExclusive(deepSrc, deepDst)));
    EXPECT_EQ(CopyFileExclusive(deepSrc, deepDst).error, FileOperationError::AlreadyExists);
    std::vector<uint8_t> deepCopied;
    ASSERT_TRUE(ReadRawBytes(deepDst, deepCopied));
    EXPECT_EQ(deepCopied, srcBytes);
}

TEST(CoreFileAndPackageHardening, TaskRunSyncExecutesDeterministicallyOnCallingThread)
{
    const auto callerThread = std::this_thread::get_id();

    CounterPtr<RecordingSyncTask> okTask = new RecordingSyncTask(true);
    EXPECT_FALSE(okTask->IsWorking());
    EXPECT_TRUE(okTask->RunSync());
    EXPECT_FALSE(okTask->IsWorking());
    okTask->Wait();
    EXPECT_EQ(okTask->events, (std::vector<std::string>{"prepare", "work", "complete:true"}));
    EXPECT_EQ(okTask->prepareThread, callerThread);
    EXPECT_EQ(okTask->workThread, callerThread);
    EXPECT_EQ(okTask->completeThread, callerThread);
    ASSERT_TRUE(okTask->completeResult.has_value());
    EXPECT_TRUE(*okTask->completeResult);

    CounterPtr<RecordingSyncTask> failTask = new RecordingSyncTask(false);
    EXPECT_FALSE(failTask->RunSync());
    EXPECT_FALSE(failTask->IsWorking());
    failTask->Wait();
    EXPECT_EQ(failTask->events, (std::vector<std::string>{"prepare", "work", "complete:false"}));
    EXPECT_EQ(failTask->prepareThread, callerThread);
    EXPECT_EQ(failTask->workThread, callerThread);
    EXPECT_EQ(failTask->completeThread, callerThread);
    ASSERT_TRUE(failTask->completeResult.has_value());
    EXPECT_FALSE(*failTask->completeResult);

    // ResetTask + repeated RunSync cycles execute cleanly without races or stale completion state.
    failTask->ResetTask();
    failTask->events.clear();
    failTask->resultToReturn = true;
    EXPECT_TRUE(failTask->RunSync());
    EXPECT_EQ(failTask->events, (std::vector<std::string>{"prepare", "work", "complete:true"}));
    EXPECT_FALSE(failTask->IsWorking());
}

TEST(CoreFileAndPackageHardening, NativeFileMissingEmptyAndReadRangeBoundaryContracts)
{
    ScopedTempDir       tmp("sky-native-empty-missing");
    NativeFileSystemPtr fs = new NativeFileSystem(FilePath(tmp.root));

    const FilePtr missingFile = new NativeFile(FilePath(tmp.root / "missing.bin"));
    uint64_t      size        = 12345u;
    EXPECT_FALSE(missingFile->GetSize(size));

    uint8_t    scratch[16] = {};
    const auto missingRes  = missingFile->ReadRange(0u, 8u, scratch);
    EXPECT_FALSE(static_cast<bool>(missingRes));
    EXPECT_EQ(missingRes.error, FileReadError::NotFound);
    EXPECT_EQ(missingRes.bytesRead, 0u);

    std::vector<uint8_t> binVec = {9u, 8u, 7u};
    EXPECT_FALSE(missingFile->ReadBin(binVec));
    EXPECT_EQ(missingFile->ReadBin(), nullptr);
    std::string text = "untouched";
    EXPECT_FALSE(missingFile->ReadString(text));

    ASSERT_TRUE(WriteRawBytes(tmp.root / "empty.bin", {}));
    const auto emptyFile = fs->OpenFile("empty.bin");
    ASSERT_NE(emptyFile, nullptr);
    size = 999u;
    ASSERT_TRUE(emptyFile->GetSize(size));
    EXPECT_EQ(size, 0u);

    const auto zeroRead = emptyFile->ReadRange(0u, 0u, nullptr);
    EXPECT_TRUE(static_cast<bool>(zeroRead));
    EXPECT_EQ(zeroRead.bytesRead, 0u);

    const auto oobRead1 = emptyFile->ReadRange(0u, 1u, scratch);
    EXPECT_FALSE(static_cast<bool>(oobRead1));
    EXPECT_EQ(oobRead1.error, FileReadError::OutOfRange);

    const auto oobRead2 = emptyFile->ReadRange(1u, 0u, nullptr);
    EXPECT_FALSE(static_cast<bool>(oobRead2));
    EXPECT_EQ(oobRead2.error, FileReadError::OutOfRange);

    binVec = {1u, 2u, 3u};
    ASSERT_TRUE(emptyFile->ReadBin(binVec));
    EXPECT_TRUE(binVec.empty());

    const auto emptyData = emptyFile->ReadBin();
    ASSERT_NE(emptyData, nullptr);
    EXPECT_EQ(emptyData->Size(), 0u);

    text = "prior";
    ASSERT_TRUE(emptyFile->ReadString(text));
    EXPECT_TRUE(text.empty());

    const std::vector<uint8_t> payload = {10u, 20u, 30u, 40u, 50u, 60u};
    ASSERT_TRUE(WriteRawBytes(tmp.root / "six.bin", payload));
    const auto sixFile = fs->OpenFile("six.bin");
    ASSERT_NE(sixFile, nullptr);

    const auto eofZero = sixFile->ReadRange(6u, 0u, nullptr);
    EXPECT_TRUE(static_cast<bool>(eofZero));
    EXPECT_EQ(eofZero.bytesRead, 0u);

    const auto pastEof = sixFile->ReadRange(5u, 2u, scratch);
    EXPECT_FALSE(static_cast<bool>(pastEof));
    EXPECT_EQ(pastEof.error, FileReadError::OutOfRange);

    const auto overflow = sixFile->ReadRange(std::numeric_limits<uint64_t>::max() - 2u, 8u, scratch);
    EXPECT_FALSE(static_cast<bool>(overflow));
    EXPECT_EQ(overflow.error, FileReadError::OutOfRange);
}

TEST(CoreFileAndPackageHardening, NativeFileReadBinConcurrentReadsRacingReplaceFileAtomicStress)
{
    ScopedTempDir       tmp("sky-native-readbin-race");
    NativeFileSystemPtr fs = new NativeFileSystem(FilePath(tmp.root));

    const FilePath target("live.bin");
    const auto     v0 = MakeVersionedPayload(0u, 128u);
    ASSERT_TRUE(fs->WriteFileExclusive("seed.tmp", v0));
    ASSERT_TRUE(fs->ReplaceFileAtomic("seed.tmp", target));

    constexpr int         READER_THREADS = 6;
    constexpr uint32_t    WRITE_ITERS    = 120u;
    std::barrier          startGate(READER_THREADS + 1);
    std::atomic<bool>     writerDone{false};
    std::atomic<uint32_t> writeErrors{0u};
    std::atomic<uint32_t> corruptReads{0u};
    std::atomic<uint64_t> validReads{0u};
    std::atomic<uint32_t> maxVersionSeen{0u};

    std::vector<std::thread> readers;
    readers.reserve(READER_THREADS);
    for (int t = 0; t < READER_THREADS; ++t) {
        readers.emplace_back([&, t]() {
            startGate.arrive_and_wait();
            std::vector<uint8_t> vec;
            uint32_t             iter = 0u;
            while (!writerDone.load(std::memory_order_acquire) || iter < 16u) {
                ++iter;
                const auto file = fs->OpenFile(target);
                if (!file) {
                    continue;
                }
                if (((t + iter) & 1u) == 0u) {
                    if (file->ReadBin(vec)) {
                        uint32_t ver = 0u;
                        if (!VerifyVersionedPayload(vec, ver)) {
                            corruptReads.fetch_add(1u, std::memory_order_relaxed);
                        } else {
                            validReads.fetch_add(1u, std::memory_order_relaxed);
                            uint32_t prev = maxVersionSeen.load(std::memory_order_relaxed);
                            while (ver > prev && !maxVersionSeen.compare_exchange_weak(prev, ver, std::memory_order_relaxed)) {
                            }
                        }
                    }
                } else {
                    const auto bin = file->ReadBin();
                    if (bin) {
                        uint32_t ver = 0u;
                        if (!VerifyVersionedPayload({bin->Data(), bin->Size()}, ver)) {
                            corruptReads.fetch_add(1u, std::memory_order_relaxed);
                        } else {
                            validReads.fetch_add(1u, std::memory_order_relaxed);
                            uint32_t prev = maxVersionSeen.load(std::memory_order_relaxed);
                            while (ver > prev && !maxVersionSeen.compare_exchange_weak(prev, ver, std::memory_order_relaxed)) {
                            }
                        }
                    }
                }
            }
        });
    }

    std::thread writer([&]() {
        startGate.arrive_and_wait();
        for (uint32_t v = 1u; v <= WRITE_ITERS; ++v) {
            const size_t   bodySize = (v % 2u == 0u) ? 49152u : 96u;
            const auto     payload  = MakeVersionedPayload(v, bodySize);
            const FilePath staging("stage_" + std::to_string(v) + ".tmp");
            if (!fs->WriteFileExclusive(staging, payload) || !fs->ReplaceFileAtomic(staging, target)) {
                writeErrors.fetch_add(1u, std::memory_order_relaxed);
            }
        }
        writerDone.store(true, std::memory_order_release);
    });

    writer.join();
    for (auto &reader : readers) {
        reader.join();
    }

    EXPECT_EQ(writeErrors.load(), 0u);
    EXPECT_EQ(corruptReads.load(), 0u);
    EXPECT_GT(validReads.load(), 0u);
    EXPECT_GT(maxVersionSeen.load(), 0u);

    std::vector<uint8_t> finalBytes;
    const auto           finalFile = fs->OpenFile(target);
    ASSERT_NE(finalFile, nullptr);
    ASSERT_TRUE(finalFile->ReadBin(finalBytes));
    uint32_t finalVersion = 0u;
    ASSERT_TRUE(VerifyVersionedPayload(finalBytes, finalVersion));
    EXPECT_EQ(finalVersion, WRITE_ITERS);
}

TEST(CoreFileAndPackageHardening, DeepNestedPathsOver260CharsFilePathAndTransactionsSucceed)
{
    ScopedTempDir tmp("sky-deep-path-io");
    const auto    deepRoot = BuildDeepRootOver260Chars(tmp.root);
    ASSERT_GT(deepRoot.string().size(), 260u);

    const FilePath deepDirPath(deepRoot / "dir_via_filepath");
    deepDirPath.MakeDirectory();
    EXPECT_TRUE(deepDirPath.Exist());

    const FilePath streamFile = deepDirPath / "stream_check.bin";
    {
        auto out = streamFile.OpenFStream(std::ios::out | std::ios::binary | std::ios::trunc);
        ASSERT_TRUE(out.is_open());
        const char msg[] = "deep-stream-ok";
        out.write(msg, sizeof(msg) - 1u);
    }
    EXPECT_TRUE(streamFile.Exist());
    {
        auto in = streamFile.OpenIFStream(std::ios::in | std::ios::binary);
        ASSERT_TRUE(in.is_open());
        std::string content((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        EXPECT_EQ(content, "deep-stream-ok");
    }

    const auto          txRoot = deepRoot / "tx_root";
    NativeFileSystemPtr fs     = NativeFileSystem::Create(FilePath(txRoot));
    ASSERT_NE(fs, nullptr);
    EXPECT_FALSE(fs->IsReadOnly());

    fs->MakeDir(FilePath("sub_a/sub_b"));
    const std::vector<uint8_t> v1 = {'v', '1', '-', 'd', 'e', 'e', 'p'};
    const std::vector<uint8_t> v2 = {'v', '2', '-', 'r', 'e', 'p', 'l', 'a', 'c', 'e', 'd'};

    const FilePath stage1("sub_a/sub_b/stage1.tmp");
    const FilePath finalFile("sub_a/sub_b/target.dat");
    ASSERT_TRUE(fs->WriteFileExclusive(stage1, v1));
    ASSERT_TRUE(fs->FlushFile(stage1));
    ASSERT_TRUE(fs->InstallFileNoReplace(stage1, finalFile));
#if defined(__unix__) || defined(__APPLE__)
    ASSERT_TRUE(fs->FlushDirectory(FilePath("sub_a/sub_b")));
#else
    EXPECT_EQ(fs->FlushDirectory(FilePath("sub_a/sub_b")).error, FileOperationError::Unsupported);
#endif
    EXPECT_TRUE(fs->FileExist(finalFile));
    EXPECT_FALSE(fs->FileExist(stage1));

    const FilePath stageDup("sub_a/sub_b/stage_dup.tmp");
    ASSERT_TRUE(fs->WriteFileExclusive(stageDup, v2));
    EXPECT_EQ(fs->InstallFileNoReplace(stageDup, finalFile).error, FileOperationError::AlreadyExists);

    ASSERT_TRUE(fs->ReplaceFileAtomic(stageDup, finalFile));
    EXPECT_FALSE(fs->FileExist(stageDup));

    const auto opened = fs->OpenFile(finalFile);
    ASSERT_NE(opened, nullptr);
    uint64_t fileSize = 0u;
    ASSERT_TRUE(opened->GetSize(fileSize));
    EXPECT_EQ(fileSize, v2.size());
    std::vector<uint8_t> readBack;
    ASSERT_TRUE(opened->ReadBin(readBack));
    EXPECT_EQ(readBack, v2);

    FileLockPtr lock;
    ASSERT_TRUE(fs->AcquireFileLock(FilePath("sub_a/sub_b/dir.lock"), lock));
    ASSERT_NE(lock, nullptr);
    lock.reset();

    const auto scan = NativeFileSystem::FilterFiles(FilePath(txRoot), std::string(".dat"));
    ASSERT_TRUE(std::holds_alternative<std::vector<FilePath>>(scan));
    ASSERT_EQ(std::get<std::vector<FilePath>>(scan).size(), 1u);

    NativeFileSystemPtr roFs = new NativeFileSystem(FilePath(txRoot), true);
    EXPECT_TRUE(roFs->IsReadOnly());
    EXPECT_TRUE(roFs->FileExist(finalFile));
    EXPECT_EQ(roFs->CreateOrOpenFile(FilePath("sub_a/new.bin")), nullptr);
    EXPECT_EQ(roFs->CreateSubSystem("sub_a", true), nullptr);
    EXPECT_FALSE(roFs->WriteFileExclusive(FilePath("sub_a/nope.bin"), v1));
    EXPECT_FALSE(roFs->RemoveFile(finalFile));

    ASSERT_TRUE(fs->RemoveFile(finalFile));
    EXPECT_FALSE(fs->FileExist(finalFile));
}

TEST(CoreFileAndPackageHardening, DeepNestedPathsOver260CharsPackageWriterAndMountRoundTrip)
{
    ScopedTempDir tmp("sky-deep-path-pkg");
    const auto    deepBase = BuildDeepRootOver260Chars(tmp.root);
    const auto    srcDir   = deepBase / "pkg_src";
    const auto    outDir   = deepBase / "pkg_out";
    ASSERT_GT(outDir.string().size(), 270u);

    const std::vector<uint8_t> payload = {'D', 'E', 'E', 'P', '_', 'P', 'K', 'G', '_', 'O', 'K'};
    ASSERT_TRUE(WriteRawBytes(srcDir / "deep_item.bin", payload));

    PackageWriteOptions opts;
    opts.outputDir = outDir;
    opts.packageId = "deep-path-pkg";
    opts.groups    = {
        {.name    = "base",
         .entries = {
             {.logicalPath = "assets/deep_item.bin", .sourcePath = srcDir / "deep_item.bin", .useMemory = false},
             {.logicalPath = "assets/mem_item.bin", .memoryBytes = {9u, 8u, 7u, 6u}, .useMemory = true},
         }},
    };

    const auto res = WritePackage(opts);
    ASSERT_TRUE(res.ok) << res.error;
    ASSERT_EQ(res.groups.size(), 1u);
    ASSERT_EQ(res.groups[0].volumes.size(), 1u);

    const FileSystemPtr roFs = new NativeFileSystem(FilePath(outDir), true);
    const auto          pkg  = PackageFileSystem::Create(roFs, {PackageGroupSpec{
                                                                   .name              = "base",
                                                                   .expectedPackageId = res.groups[0].packageId,
                                                                   .checkPackageId    = true,
                                                                   .volumes           = {{res.groups[0].volumes[0].file, res.groups[0].volumes[0].size}},
                                                               }});
    ASSERT_NE(pkg, nullptr);
    ASSERT_TRUE(pkg->IsValid());

    std::vector<uint8_t> got;
    ASSERT_TRUE(pkg->OpenFile("assets/deep_item.bin")->ReadBin(got));
    EXPECT_EQ(got, payload);
    ASSERT_TRUE(pkg->OpenFile("assets/mem_item.bin")->ReadBin(got));
    EXPECT_EQ(got, (std::vector<uint8_t>{9u, 8u, 7u, 6u}));

    EXPECT_TRUE(RemoveStalePackages(outDir, nullptr));
    EXPECT_FALSE(std::filesystem::exists(ToNativeFsPath(outDir / PKG_META_FILENAME)));
}

TEST(CoreFileAndPackageHardening, PackageFileSystemRejectsLegacyV1BadHeadersTruncationsAndCorruptToc)
{
    ScopedTempDir       tmp("sky-pkg-corrupt-headers");
    const FileSystemPtr srcFs = new NativeFileSystem(FilePath(tmp.root), true);

    const auto expectRejected = [&](const std::string &fileName) {
        SCOPED_TRACE(fileName);
        CounterPtr<PackageFileSystem> single = new PackageFileSystem(srcFs, fileName);
        EXPECT_FALSE(single->IsValid());
        const auto size  = std::filesystem::file_size(tmp.root / fileName);
        const auto multi = PackageFileSystem::Create(srcFs, {PackageGroupSpec{
                                                                .name    = "base",
                                                                .volumes = {{fileName, size}},
                                                            }});
        EXPECT_EQ(multi, nullptr);
    };

    {
        sky_test::PackageVolumeOptions opts;
        opts.legacyV1Magic = true;
        opts.version       = 1u;
        sky_test::WritePackageVolume(tmp.root / "legacy_v1.pkg", {{.path = "a.bin", .payload = "abc"}}, opts);
        expectRejected("legacy_v1.pkg");

        opts.version = 2u;
        sky_test::WritePackageVolume(tmp.root / "legacy_v1_ver2.pkg", {{.path = "a.bin", .payload = "abc"}}, opts);
        expectRejected("legacy_v1_ver2.pkg");
    }

    {
        sky_test::PackageVolumeOptions opts;
        opts.validMagic = false;
        sky_test::WritePackageVolume(tmp.root / "bad_magic.pkg", {{.path = "a.bin", .payload = "abc"}}, opts);
        expectRejected("bad_magic.pkg");

        for (const uint32_t badVer : {0u, 1u, 3u, 99u}) {
            sky_test::PackageVolumeOptions verOpts;
            verOpts.version = badVer;
            const auto name = "bad_ver_" + std::to_string(badVer) + ".pkg";
            sky_test::WritePackageVolume(tmp.root / name, {{.path = "a.bin", .payload = "abc"}}, verOpts);
            expectRejected(name);
        }
    }

    ASSERT_TRUE(WriteRawBytes(tmp.root / "empty.pkg", {}));
    expectRejected("empty.pkg");
    ASSERT_TRUE(WriteRawBytes(tmp.root / "short47.pkg", std::vector<uint8_t>(47u, 0u)));
    expectRejected("short47.pkg");

    {
        sky_test::PackageVolumeOptions opts;
        opts.truncateTailBytes = 1u;
        sky_test::WritePackageVolume(tmp.root / "trunc_toc1.pkg", {{.path = "a.bin", .payload = "payload-bytes"}}, opts);
        expectRejected("trunc_toc1.pkg");

        opts.truncateTailBytes = 20u;
        sky_test::WritePackageVolume(tmp.root / "trunc_toc20.pkg", {{.path = "a.bin", .payload = "payload-bytes"}}, opts);
        expectRejected("trunc_toc20.pkg");
    }

    {
        sky_test::PackageVolumeOptions opts;
        opts.corruptTocCrc = true;
        sky_test::WritePackageVolume(tmp.root / "bad_toc_crc.pkg", {{.path = "a.bin", .payload = "payload"}}, opts);
        expectRejected("bad_toc_crc.pkg");

        sky_test::PackageVolumeOptions offOpts;
        offOpts.extraTocOffset = 16u;
        sky_test::WritePackageVolume(tmp.root / "oob_toc_off.pkg", {{.path = "a.bin", .payload = "payload"}}, offOpts);
        expectRejected("oob_toc_off.pkg");
    }

    {
        sky_test::WritePackageVolume(tmp.root / "overflow_toc.pkg", {{.path = "a.bin", .payload = "payload"}});
        std::vector<uint8_t> raw;
        ASSERT_TRUE(ReadRawBytes(tmp.root / "overflow_toc.pkg", raw));
        WriteU64LE(raw.data() + 32u, std::numeric_limits<uint64_t>::max() - 4u);
        WriteU32LE(raw.data() + 40u, 32u);
        ASSERT_TRUE(WriteRawBytes(tmp.root / "overflow_toc.pkg", raw));
        expectRejected("overflow_toc.pkg");
    }
}

TEST(CoreFileAndPackageHardening, PackageFileSystemValidatesExpectedSizeSequencesIdsAndCaseCollisions)
{
    ScopedTempDir       tmp("sky-pkg-multi-checks");
    const FileSystemPtr srcFs = new NativeFileSystem(FilePath(tmp.root), true);

    const uint64_t s1 = sky_test::WritePackageVolume(tmp.root / "g1_v1.pkg", {{.path = "dir/Item.bin", .payload = "one"}},
                                                     {.packageId = 0xAAA1u, .volumeIndex = 1u, .volumeCount = 2u});
    const uint64_t s2 = sky_test::WritePackageVolume(tmp.root / "g1_v2.pkg", {{.path = "dir/Other.bin", .payload = "two"}},
                                                     {.packageId = 0xAAA1u, .volumeIndex = 2u, .volumeCount = 2u});

    const auto valid = PackageFileSystem::Create(
        srcFs, {{.name = "base", .expectedPackageId = 0xAAA1u, .checkPackageId = true, .volumes = {{"g1_v1.pkg", s1}, {"g1_v2.pkg", s2}}}});
    ASSERT_NE(valid, nullptr);
    EXPECT_TRUE(valid->IsValid());

    EXPECT_EQ(PackageFileSystem::Create(srcFs, {{.name = "base", .volumes = {{"g1_v1.pkg", s1 - 1u}, {"g1_v2.pkg", s2}}}}), nullptr);
    EXPECT_EQ(PackageFileSystem::Create(srcFs, {{.name = "base", .volumes = {{"g1_v1.pkg", s1 + 1u}, {"g1_v2.pkg", s2}}}}), nullptr);

    EXPECT_EQ(PackageFileSystem::Create(
                  srcFs, {{.name = "base", .expectedPackageId = 0xBBB2u, .checkPackageId = true, .volumes = {{"g1_v1.pkg", s1}, {"g1_v2.pkg", s2}}}}),
              nullptr);

    EXPECT_EQ(PackageFileSystem::Create(srcFs, {{.name = "base", .volumes = {{"g1_v1.pkg", s1}}}}), nullptr);
    EXPECT_EQ(PackageFileSystem::Create(srcFs, {{.name = "base", .volumes = {{"g1_v1.pkg", s1}, {"g1_v1.pkg", s1}}}}), nullptr);

    const uint64_t s2Coll = sky_test::WritePackageVolume(tmp.root / "g1_v2_coll.pkg", {{.path = "dir/item.bin", .payload = "clash"}},
                                                         {.packageId = 0xAAA1u, .volumeIndex = 2u, .volumeCount = 2u});
    EXPECT_EQ(PackageFileSystem::Create(srcFs, {{.name = "base", .volumes = {{"g1_v1.pkg", s1}, {"g1_v2_coll.pkg", s2Coll}}}}), nullptr);

    const uint64_t gA = sky_test::WritePackageVolume(tmp.root / "ga.pkg", {{.path = "assets/Hero.bin", .payload = "A"}},
                                                     {.packageId = 0x1001u, .volumeIndex = 1u, .volumeCount = 1u});
    const uint64_t gB = sky_test::WritePackageVolume(tmp.root / "gb.pkg", {{.path = "assets/hero.bin", .payload = "B"}},
                                                     {.packageId = 0x1002u, .volumeIndex = 1u, .volumeCount = 1u});
    EXPECT_EQ(PackageFileSystem::Create(srcFs,
                                        {
                                            {.name = "base", .volumes = {{"ga.pkg", gA}}},
                                            {.name = "dlc", .volumes = {{"gb.pkg", gB}}},
                                        }),
              nullptr);
}

TEST(CoreFileAndPackageHardening, PackageFileSystemRejectsColonTocPathsAndColonLookups)
{
    ScopedTempDir       tmp("sky-pkg-colon-toc");
    const FileSystemPtr srcFs = new NativeFileSystem(FilePath(tmp.root), true);

    const std::vector<std::string> badTocPaths = {
        "C:/evil.bin",
        "asset.bin:$DATA",
        "sub/asset.bin:alt",
        "../escape.bin",
        "/leading.bin",
        "a//b.bin",
        "a\\b.bin",
    };

    for (size_t i = 0; i < badTocPaths.size(); ++i) {
        SCOPED_TRACE(badTocPaths[i]);
        const auto                    name   = "bad_toc_" + std::to_string(i) + ".pkg";
        const uint64_t                sz     = sky_test::WritePackageVolume(tmp.root / name, {{.path = badTocPaths[i], .payload = "x"}});
        CounterPtr<PackageFileSystem> single = new PackageFileSystem(srcFs, name);
        EXPECT_FALSE(single->IsValid());
        EXPECT_EQ(PackageFileSystem::Create(srcFs, {{.name = "base", .volumes = {{name, sz}}}}), nullptr);
    }

    const uint64_t okSz = sky_test::WritePackageVolume(tmp.root / "ok.pkg", {{.path = "dir/good.bin", .payload = "hello"}});
    const auto     pkg  = PackageFileSystem::Create(srcFs, {{.name = "base", .volumes = {{"ok.pkg", okSz}}}});
    ASSERT_NE(pkg, nullptr);
    EXPECT_TRUE(pkg->FileExist("dir/good.bin"));
    EXPECT_FALSE(pkg->FileExist("C:/dir/good.bin"));
    EXPECT_FALSE(pkg->FileExist("dir/good.bin:$DATA"));
    EXPECT_EQ(pkg->OpenFile("C:/dir/good.bin"), nullptr);
    EXPECT_EQ(pkg->OpenFile("dir/good.bin:$DATA"), nullptr);
}

TEST(CoreFileAndPackageHardening, PackageFileSystemRejectsBadEntryCrcCompressionAndShortReads)
{
    ScopedTempDir       tmp("sky-pkg-exact-reads");
    const FileSystemPtr rawFs = new NativeFileSystem(FilePath(tmp.root), true);

    {
        const uint64_t sComp = sky_test::WritePackageVolume(tmp.root / "bad_comp.pkg",
                                                            {{.path = "a.bin", .payload = "abcd", .compression = 1u}});
        EXPECT_EQ(PackageFileSystem::Create(rawFs, {{.name = "base", .volumes = {{"bad_comp.pkg", sComp}}}}), nullptr);

        const uint64_t sSize = sky_test::WritePackageVolume(
            tmp.root / "bad_uncomp.pkg", {{.path = "a.bin", .payload = "abcd", .overrideSize = true, .uncompressedSize = 8u}});
        EXPECT_EQ(PackageFileSystem::Create(rawFs, {{.name = "base", .volumes = {{"bad_uncomp.pkg", sSize}}}}), nullptr);
    }

    {
        const uint64_t sCrc = sky_test::WritePackageVolume(
            tmp.root / "bad_crc.pkg", {{.path = "a.bin", .payload = "integrity-test", .overrideCrc = true, .crc = 0xDEADBEEFu}});
        const auto pkg = PackageFileSystem::Create(rawFs, {{.name = "base", .volumes = {{"bad_crc.pkg", sCrc}}}});
        if (pkg != nullptr && pkg->IsValid()) {
            const auto file = pkg->OpenFile("a.bin");
            ASSERT_NE(file, nullptr);
            std::vector<uint8_t> out;
            EXPECT_FALSE(file->ReadBin(out));
            EXPECT_EQ(file->ReadBin(), nullptr);
        }
    }

    std::string body(1024u, '\0');
    for (size_t i = 0; i < body.size(); ++i) {
        body[i] = static_cast<char>((i * 19u + 3u) & 0x7Fu);
    }
    const uint64_t goodSize = sky_test::WritePackageVolume(tmp.root / "good.pkg", {{.path = "data/blob.bin", .payload = body}});

    CounterPtr<ShortReadInjectingFs> mockFs = new ShortReadInjectingFs(rawFs);
    const auto                       pkg    = PackageFileSystem::Create(mockFs, {{.name = "base", .volumes = {{"good.pkg", goodSize}}}});
    ASSERT_NE(pkg, nullptr);
    ASSERT_TRUE(pkg->IsValid());

    const auto file = pkg->OpenFile("data/blob.bin");
    ASSERT_NE(file, nullptr);
    uint64_t entrySize = 0u;
    ASSERT_TRUE(file->GetSize(entrySize));
    EXPECT_EQ(entrySize, body.size());

    std::vector<uint8_t> buf(256u, 0u);
    const auto           subRes = file->ReadRange(128u, 256u, buf.data());
    ASSERT_TRUE(static_cast<bool>(subRes));
    EXPECT_EQ(subRes.bytesRead, 256u);
    EXPECT_EQ(std::memcmp(buf.data(), body.data() + 128u, 256u), 0);

    EXPECT_EQ(file->ReadRange(1024u, 1u, buf.data()).error, FileReadError::OutOfRange);
    EXPECT_EQ(file->ReadRange(std::numeric_limits<uint64_t>::max() - 4u, 16u, buf.data()).error, FileReadError::OutOfRange);

    mockFs->reportNoneOnShort.store(false, std::memory_order_release);
    mockFs->armed.store(true, std::memory_order_release);
    const auto shortErrRes = file->ReadRange(0u, 256u, buf.data());
    EXPECT_FALSE(static_cast<bool>(shortErrRes));
    std::vector<uint8_t> failedVec;
    EXPECT_FALSE(file->ReadBin(failedVec));
    EXPECT_EQ(file->ReadBin(), nullptr);

    mockFs->reportNoneOnShort.store(true, std::memory_order_release);
    const auto silentShortRes = file->ReadRange(0u, 256u, buf.data());
    EXPECT_FALSE(static_cast<bool>(silentShortRes));
    EXPECT_EQ(silentShortRes.error, FileReadError::ShortRead);
    EXPECT_FALSE(file->ReadBin(failedVec));
    EXPECT_EQ(file->ReadBin(), nullptr);

    mockFs->armed.store(false, std::memory_order_release);
    constexpr int            THREADS = 6;
    std::barrier             gate(THREADS);
    std::atomic<uint32_t>    mismatches{0u};
    std::vector<std::thread> workers;
    workers.reserve(THREADS);
    for (int t = 0; t < THREADS; ++t) {
        workers.emplace_back([&, t]() {
            gate.arrive_and_wait();
            std::vector<uint8_t> local(128u, 0u);
            for (int iter = 0; iter < 50; ++iter) {
                const uint64_t off = static_cast<uint64_t>(((t * 73 + iter * 31) % 896));
                const auto     r   = file->ReadRange(off, 128u, local.data());
                if (!r || r.bytesRead != 128u || std::memcmp(local.data(), body.data() + off, 128u) != 0) {
                    mismatches.fetch_add(1u, std::memory_order_relaxed);
                }
            }
        });
    }
    for (auto &w : workers) {
        w.join();
    }
    EXPECT_EQ(mismatches.load(), 0u);
}

TEST(CoreFileAndPackageHardening, NativeFileOpenHandleAllowsConcurrentReplaceFileAtomicAndRetainsPriorBytes)
{
    ScopedTempDir       tmp("sky-native-share-delete");
    NativeFileSystemPtr fs = new NativeFileSystem(FilePath(tmp.root));

    const FilePath target("shared.bin");
    const auto     v1 = MakeVersionedPayload(1u, 4096u);
    const auto     v2 = MakeVersionedPayload(2u, 8192u);
    ASSERT_TRUE(fs->WriteFileExclusive("v1.tmp", v1));
    ASSERT_TRUE(fs->ReplaceFileAtomic("v1.tmp", target));

    const auto heldHandle = fs->OpenFile(target);
    ASSERT_NE(heldHandle, nullptr);
    std::vector<uint8_t> probe(16u, 0u);
    const auto           preRead = heldHandle->ReadRange(0u, probe.size(), probe.data());
    ASSERT_TRUE(static_cast<bool>(preRead));
    EXPECT_EQ(preRead.bytesRead, probe.size());

    ASSERT_TRUE(fs->WriteFileExclusive("v2.tmp", v2));
    const auto replaceStatus = fs->ReplaceFileAtomic("v2.tmp", target);
    ASSERT_TRUE(static_cast<bool>(replaceStatus)) << replaceStatus.message;

    std::vector<uint8_t> newBytes;
    const auto           freshHandle = fs->OpenFile(target);
    ASSERT_NE(freshHandle, nullptr);
    ASSERT_TRUE(freshHandle->ReadBin(newBytes));
    uint32_t freshVer = 0u;
    ASSERT_TRUE(VerifyVersionedPayload(newBytes, freshVer));
    EXPECT_EQ(freshVer, 2u);

    std::vector<uint8_t> oldBytes(v1.size(), 0u);
    const auto           oldRead = heldHandle->ReadRange(0u, v1.size(), oldBytes.data());
    ASSERT_TRUE(static_cast<bool>(oldRead));
    EXPECT_EQ(oldRead.bytesRead, v1.size());
    uint32_t oldVer = 0u;
    ASSERT_TRUE(VerifyVersionedPayload(oldBytes, oldVer));
    EXPECT_EQ(oldVer, 1u);
}
