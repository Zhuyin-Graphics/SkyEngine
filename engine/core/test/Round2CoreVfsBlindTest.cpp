//
// Created on 2026/12/29.
//

#include "CoreTestHelpers.h"

#include <core/file/FileIO.h>
#include <core/file/FileSystem.h>

#include <gtest/gtest.h>

#include <array>
#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

using namespace sky;

namespace {

    using sky_test::ScopedTempDir;
    using sky_test::WriteRawBytes;

} // namespace

TEST(Round2CoreVfsBlindTest, NativeFileAndReadBinRejectEmptyAndPopulatedDirectories)
{
    ScopedTempDir dir("r2_core_vfs_dir_reject");

    const auto emptySubdir     = dir.root / "subdir";
    const auto populatedSubdir = dir.root / "populated_subdir";
    std::error_code ec;
    std::filesystem::create_directories(ToNativeFsPath(emptySubdir), ec);
    ASSERT_FALSE(ec);
    std::filesystem::create_directories(ToNativeFsPath(populatedSubdir), ec);
    ASSERT_FALSE(ec);

    const std::array<uint8_t, 11> nestedBytes{1u, 2u, 3u, 4u, 5u, 6u, 7u, 8u, 9u, 10u, 11u};
    ASSERT_TRUE(WriteRawBytes(populatedSubdir / "child_a.bin", nestedBytes));
    ASSERT_TRUE(WriteRawBytes(populatedSubdir / "child_b.bin", nestedBytes));

    for (const auto &dirTarget : {emptySubdir, populatedSubdir}) {
        SCOPED_TRACE(dirTarget.filename().string());

        NativeFile dirFile{FilePath(dirTarget)};

        uint64_t outSize = 0xDEADBEEFu;
        EXPECT_FALSE(dirFile.GetSize(outSize));

        std::array<uint8_t, 8> rangeBuf{0xAAu, 0xBBu, 0xCCu, 0xDDu, 0xEEu, 0xFFu, 0x11u, 0x22u};
        const auto             rangeRes = dirFile.ReadRange(0u, 4u, rangeBuf.data());
        EXPECT_FALSE(static_cast<bool>(rangeRes));
        EXPECT_NE(rangeRes.error, FileReadError::None);
        EXPECT_EQ(rangeRes.bytesRead, 0u);
        EXPECT_EQ(rangeBuf[0], 0xAAu);

        const auto zeroRangeRes = dirFile.ReadRange(0u, 0u, rangeBuf.data());
        EXPECT_FALSE(static_cast<bool>(zeroRangeRes));
        EXPECT_NE(zeroRangeRes.error, FileReadError::None);

        // Even after MarkImmutable, EnsureReadHandle must verify regular-file status and reject directories.
        NativeFile immutableDirFile{FilePath(dirTarget)};
        immutableDirFile.MarkImmutable(16u);
        const auto immRangeRes = immutableDirFile.ReadRange(0u, 4u, rangeBuf.data());
        EXPECT_FALSE(static_cast<bool>(immRangeRes));
        EXPECT_NE(immRangeRes.error, FileReadError::None);
        EXPECT_EQ(immRangeRes.bytesRead, 0u);

        std::vector<uint8_t> binVec;
        EXPECT_FALSE(dirFile.ReadBin(binVec));
        EXPECT_LE(binVec.capacity(), 1024u);

        EXPECT_EQ(dirFile.ReadBin(), nullptr);

        std::string strOut;
        EXPECT_FALSE(dirFile.ReadString(strOut));

        std::vector<uint8_t> fileIoVec;
        EXPECT_FALSE(sky::ReadBin(FilePath(dirTarget), fileIoVec));
        EXPECT_LE(fileIoVec.capacity(), 1024u);
    }

    // Read-only NativeFileSystem opening a subdirectory relative path must also fail directory reads cleanly.
    NativeFileSystem roFs{FilePath(dir.root), true};
    const auto       openedDir = roFs.OpenFile(FilePath("subdir"));
    if (openedDir != nullptr) {
        uint64_t sz = 0u;
        EXPECT_FALSE(openedDir->GetSize(sz));
        std::array<uint8_t, 4> buf{0u, 0u, 0u, 0u};
        EXPECT_FALSE(static_cast<bool>(openedDir->ReadRange(0u, 4u, buf.data())));
        std::vector<uint8_t> vec;
        EXPECT_FALSE(openedDir->ReadBin(vec));
    }
}

TEST(Round2CoreVfsBlindTest, RegularNonMultipleOfFourFileSucceedsAcrossGetSizeReadRangeAndReadBin)
{
    ScopedTempDir dir("r2_core_vfs_reg_file");

    std::error_code ec;
    std::filesystem::create_directories(ToNativeFsPath(dir.root / "subdir"), ec);
    ASSERT_FALSE(ec);

    const std::vector<uint8_t> expected7 = {0x13u, 0x37u, 0x5Au, 0xA5u, 0x7Eu, 0xE7u, 0x9Cu};
    ASSERT_EQ(expected7.size(), 7u);
    const auto file7Path = dir.root / "file.bin";
    ASSERT_TRUE(WriteRawBytes(file7Path, expected7));

    NativeFile regFile{FilePath(file7Path)};

    uint64_t fileSize = 0u;
    ASSERT_TRUE(regFile.GetSize(fileSize));
    EXPECT_EQ(fileSize, 7u);

    std::array<uint8_t, 7> fullBuf{};
    const auto             fullRead = regFile.ReadRange(0u, 7u, fullBuf.data());
    ASSERT_TRUE(static_cast<bool>(fullRead));
    EXPECT_EQ(fullRead.error, FileReadError::None);
    EXPECT_EQ(fullRead.bytesRead, 7u);
    EXPECT_EQ(std::vector<uint8_t>(fullBuf.begin(), fullBuf.end()), expected7);

    std::array<uint8_t, 5> tailBuf{};
    const auto             tailRead = regFile.ReadRange(2u, 5u, tailBuf.data());
    ASSERT_TRUE(static_cast<bool>(tailRead));
    EXPECT_EQ(tailRead.bytesRead, 5u);
    const std::vector<uint8_t> expectedTail(expected7.begin() + 2, expected7.end());
    EXPECT_EQ(std::vector<uint8_t>(tailBuf.begin(), tailBuf.end()), expectedTail);

    const auto oobRead = regFile.ReadRange(3u, 5u, tailBuf.data());
    EXPECT_FALSE(static_cast<bool>(oobRead));
    EXPECT_EQ(oobRead.error, FileReadError::OutOfRange);

    std::vector<uint8_t> nativeVec(19u, 0xFFu);
    ASSERT_TRUE(regFile.ReadBin(nativeVec));
    EXPECT_EQ(nativeVec, expected7);

    const auto binPtr = regFile.ReadBin();
    ASSERT_NE(binPtr, nullptr);
    ASSERT_EQ(binPtr->Size(), 7u);
    EXPECT_EQ(std::vector<uint8_t>(binPtr->Data(), binPtr->Data() + binPtr->Size()), expected7);

    // Pre-populate output buffer to verify sky::ReadBin resizes to exact 7-byte content without 4-byte rounding.
    std::vector<uint8_t> fileIoVec(32u, 0xEEu);
    ASSERT_TRUE(sky::ReadBin(FilePath(file7Path), fileIoVec));
    EXPECT_EQ(fileIoVec, expected7);

    // Verify 0-byte and 1-byte regular files also round-trip accurately.
    const auto emptyFilePath = dir.root / "empty.bin";
    ASSERT_TRUE(WriteRawBytes(emptyFilePath, {}));
    std::vector<uint8_t> emptyVec = {0x99u};
    ASSERT_TRUE(sky::ReadBin(FilePath(emptyFilePath), emptyVec));
    EXPECT_TRUE(emptyVec.empty());

    const std::vector<uint8_t> expected1   = {0x7Fu};
    const auto                 oneFilePath = dir.root / "one.bin";
    ASSERT_TRUE(WriteRawBytes(oneFilePath, expected1));
    std::vector<uint8_t> oneVec;
    ASSERT_TRUE(sky::ReadBin(FilePath(oneFilePath), oneVec));
    EXPECT_EQ(oneVec, expected1);

    // Missing path fails GetSize, ReadRange, and sky::ReadBin cleanly.
    const auto missingPath = FilePath(dir.root / "missing.bin");
    NativeFile missingFile{missingPath};
    uint64_t   missingSize = 123u;
    EXPECT_FALSE(missingFile.GetSize(missingSize));
    EXPECT_FALSE(static_cast<bool>(missingFile.ReadRange(0u, 1u, fullBuf.data())));
    std::vector<uint8_t> missingVec;
    EXPECT_FALSE(sky::ReadBin(missingPath, missingVec));
}
