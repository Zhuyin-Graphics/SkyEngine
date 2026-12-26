//
// Created on 2026/09/21.
//

#include <navigation/NaviMeshAsset.h>

#include <core/archive/MemoryStreamArchive.h>
#include <core/file/FileSystem.h>
#include <framework/serialization/BinaryArchive.h>

#include <gtest/gtest.h>

#include <cstring>
#include <filesystem>
#include <limits>
#include <vector>

using namespace sky;
using namespace sky::ai;

namespace {

    FileSystemPtr CreateTestFileSystem()
    {
        const auto dir = (std::filesystem::temp_directory_path() / "sky_navmesh_asset_test").string();
        return NativeFileSystem::Create(FilePath(dir));
    }

    std::vector<char> Encode(const NaviMeshData &data)
    {
        OMemoryArchive      stream;
        BinaryOutputArchive archive(stream);
        data.Save(archive);
        EXPECT_TRUE(archive.IsValid());
        return {stream.Data(), stream.Data() + stream.Size()};
    }

    void PatchUInt32(std::vector<char> &bytes, size_t offset, uint32_t value)
    {
        ASSERT_LE(offset + sizeof(value), bytes.size());
        std::memcpy(bytes.data() + offset, &value, sizeof(value));
    }

    void ExpectRejectedPreservingOutput(const std::vector<char> &bytes)
    {
        IMemoryArchive     stream(bytes.data(), bytes.size());
        BinaryInputArchive archive(stream);
        NaviMeshData       data;
        data.tileTable.push_back({1, 2, 3, 0, 2});
        data.fullDataOffset = 0;
        data.fullDataSize   = 2;
        data.Load(archive);
        EXPECT_FALSE(archive.IsValid());
        ASSERT_EQ(data.tileTable.size(), 1u);
        EXPECT_EQ(data.tileTable.front().bulkSize, 2u);
        EXPECT_EQ(data.fullDataSize, 2u);
    }

} // namespace

TEST(NaviMeshAssetTest, SaveLoadRoundTripTiledV3AndBulkRead)
{
    NaviMeshData src;
    src.mode              = NaviMeshExportMode::Tiled;
    src.params.version    = NaviMeshBuildParams::CURRENT_VERSION;
    src.params.agent      = NaviAgentConfig{1.8f, 0.4f, 45.f, 0.3f};
    src.params.resolution = NaviMeshResolution{0.3f, 0.2f, 9.9f};
    src.params.tileVoxels = 33;
    src.params.maxTiles   = 512;
    src.params.bounds.min = Vector3(-50.f, -10.f, -50.f);
    src.params.bounds.max = Vector3(50.f, 10.f, 50.f);
    src.tiles.push_back(NaviMeshTilePayload{1, 2, 0, {1, 2, 3, 4}});
    src.tiles.push_back(NaviMeshTilePayload{3, 4, 1, {5, 6}});
    src.offMeshLinks.push_back(
        NaviOffMeshLink{{0.f, 0.f, 0.f}, {5.f, 1.f, 0.f}, 0.6f, true, NaviAreaType::Jump, NAVI_FLAG_JUMP, 42u});

    const auto           expectedTiles = src.tiles;
    std::vector<uint8_t> bulk;
    ASSERT_TRUE(PackNaviMeshBulk(src, bulk));
    EXPECT_TRUE(src.tiles.empty());
    ASSERT_EQ(src.tileTable.size(), 2u);
    EXPECT_TRUE(src.ValidateBulk(bulk.size()));
    EXPECT_FALSE(src.ValidateBulk(bulk.size() - 1u));

    auto fs   = CreateTestFileSystem();
    auto file = fs->CreateOrOpenFile(FilePath("nav.bin"));
    ASSERT_NE(file, nullptr);

    {
        auto                oa = file->WriteAsArchive();
        BinaryOutputArchive archive(*oa);
        src.Save(archive);
        EXPECT_TRUE(archive.IsValid());
    }

    NaviMeshData dst;
    {
        auto               ia = file->ReadAsArchive();
        BinaryInputArchive archive(*ia);
        dst.Load(archive);
        EXPECT_TRUE(archive.IsValid());
    }

    EXPECT_EQ(dst.mode, NaviMeshExportMode::Tiled);
    EXPECT_EQ(dst.params.version, NaviMeshBuildParams::CURRENT_VERSION);
    EXPECT_EQ(dst.params.tileVoxels, 33);
    EXPECT_EQ(dst.params.maxTiles, 512u);
    EXPECT_FLOAT_EQ(dst.params.agent.radius, 0.4f);
    EXPECT_FLOAT_EQ(dst.params.resolution.cellSize, 0.3f);
    EXPECT_FLOAT_EQ(dst.params.bounds.max.x, 50.f);

    EXPECT_TRUE(dst.tiles.empty());
    ASSERT_EQ(dst.tileTable.size(), 2u);
    EXPECT_EQ(dst.tileTable[0].tx, 1);
    EXPECT_EQ(dst.tileTable[0].ty, 2);
    EXPECT_EQ(dst.tileTable[0].layer, 0u);
    EXPECT_EQ(dst.tileTable[1].layer, 1u);

    auto asset    = std::make_shared<Asset<NaviMesh>>();
    asset->Data() = dst;
    asset->AddBulk(bulk.data(), bulk.size());

    NaviMeshData materialized;
    ASSERT_TRUE(MaterializeNaviMeshDataFromBulk(*asset, dst, materialized));
    ASSERT_EQ(materialized.tiles.size(), 2u);
    EXPECT_EQ(materialized.tiles[0].data, expectedTiles[0].data);
    EXPECT_EQ(materialized.tiles[1].data, expectedTiles[1].data);

    ASSERT_EQ(dst.offMeshLinks.size(), 1u);
    EXPECT_FLOAT_EQ(dst.offMeshLinks[0].end.x, 5.f);
    EXPECT_EQ(dst.offMeshLinks[0].area, NaviAreaType::Jump);
    EXPECT_EQ(dst.offMeshLinks[0].userId, 42u);
}

TEST(NaviMeshAssetTest, SaveLoadRoundTripFullV3)
{
    NaviMeshData src;
    src.mode     = NaviMeshExportMode::Full;
    src.fullData = {9, 8, 7, 6, 5};
    const auto expectedFull = src.fullData;

    std::vector<uint8_t> bulk;
    ASSERT_TRUE(PackNaviMeshBulk(src, bulk));
    EXPECT_TRUE(src.fullData.empty());
    EXPECT_EQ(src.fullDataSize, expectedFull.size());

    auto fs   = CreateTestFileSystem();
    auto file = fs->CreateOrOpenFile(FilePath("nav_full.bin"));
    ASSERT_NE(file, nullptr);

    {
        auto                oa = file->WriteAsArchive();
        BinaryOutputArchive archive(*oa);
        src.Save(archive);
        EXPECT_TRUE(archive.IsValid());
    }

    NaviMeshData dst;
    {
        auto               ia = file->ReadAsArchive();
        BinaryInputArchive archive(*ia);
        dst.Load(archive);
        EXPECT_TRUE(archive.IsValid());
    }

    EXPECT_EQ(dst.mode, NaviMeshExportMode::Full);
    EXPECT_TRUE(dst.tileTable.empty());
    EXPECT_EQ(dst.fullDataSize, expectedFull.size());
    EXPECT_TRUE(dst.ValidateBulk(bulk.size()));

    auto asset    = std::make_shared<Asset<NaviMesh>>();
    asset->Data() = dst;
    asset->AddBulk(bulk.data(), bulk.size());

    NaviMeshData materialized;
    ASSERT_TRUE(MaterializeNaviMeshDataFromBulk(*asset, dst, materialized));
    EXPECT_EQ(materialized.fullData, expectedFull);
}

TEST(NaviMeshAssetTest, RejectsDeclaredTileCountBeforeAllocation)
{
    auto bytes = Encode({});
    // V3 trailer after tileCount: fullDataOffset (u64) + fullDataSize (u64) + offMeshLinks count (u32) = 20 bytes
    const size_t tileCountOffset = bytes.size() - (sizeof(uint64_t) * 2 + sizeof(uint32_t) * 2);
    PatchUInt32(bytes, tileCountOffset, std::numeric_limits<uint32_t>::max());
    ExpectRejectedPreservingOutput(bytes);

    PatchUInt32(bytes, tileCountOffset, 1);
    ExpectRejectedPreservingOutput(bytes);
}

TEST(NaviMeshAssetTest, RejectsDuplicateTileLayers)
{
    NaviMeshData data;
    data.tileTable.push_back({1, 2, 3, 0, 3});
    data.tileTable.push_back({1, 2, 4, 3, 2});
    auto         bytes            = Encode(data);
    const size_t firstTileOffset  = Encode({}).size() - (sizeof(uint64_t) * 2 + sizeof(uint32_t));
    const size_t secondTileOffset = firstTileOffset + sizeof(int32_t) * 2 + sizeof(uint32_t) + sizeof(uint64_t) * 2;
    PatchUInt32(bytes, secondTileOffset + sizeof(int32_t) * 2, data.tileTable.front().layer);
    ExpectRejectedPreservingOutput(bytes);
}

TEST(NaviMeshAssetTest, RejectsTruncationWithoutLeavingPartialData)
{
    NaviMeshData data;
    data.tileTable.push_back({1, 2, 3, 0, 3});
    auto bytes = Encode(data);
    bytes.pop_back();
    ExpectRejectedPreservingOutput(bytes);

    bytes.resize(sizeof(uint32_t));
    ExpectRejectedPreservingOutput(bytes);
}

TEST(NaviMeshAssetTest, RejectsEndAndOutOfRangeModeAndLegacyVersions)
{
    auto bytes = Encode({});
    PatchUInt32(bytes, 0, static_cast<uint32_t>(NaviMeshExportMode::END));
    ExpectRejectedPreservingOutput(bytes);

    PatchUInt32(bytes, 0, 99u);
    ExpectRejectedPreservingOutput(bytes);

    // Retire v1 and v2 cleanly.
    bytes = Encode({});
    PatchUInt32(bytes, sizeof(uint32_t), 1u);
    ExpectRejectedPreservingOutput(bytes);

    bytes = Encode({});
    PatchUInt32(bytes, sizeof(uint32_t), 2u);
    ExpectRejectedPreservingOutput(bytes);

    bytes = Encode({});
    PatchUInt32(bytes, sizeof(uint32_t), 4u);
    ExpectRejectedPreservingOutput(bytes);
}

TEST(NaviMeshAssetTest, SaveRejectsInvalidModeAndDuplicateTileLayers)
{
    NaviMeshData        data;
    OMemoryArchive      stream;
    BinaryOutputArchive archive(stream);
    data.mode = NaviMeshExportMode::END;
    data.Save(archive);
    EXPECT_FALSE(archive.IsValid());
    EXPECT_EQ(stream.Size(), 0u);

    data.mode = NaviMeshExportMode::Tiled;
    data.tileTable.push_back({1, 2, 3, 0, 1});
    data.tileTable.push_back({1, 2, 3, 1, 1});
    OMemoryArchive      duplicateStream;
    BinaryOutputArchive duplicateArchive(duplicateStream);
    data.Save(duplicateArchive);
    EXPECT_FALSE(duplicateArchive.IsValid());
    EXPECT_EQ(duplicateStream.Size(), 0u);
}
