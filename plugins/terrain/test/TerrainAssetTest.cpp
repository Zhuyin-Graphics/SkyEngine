//
// Created on 2026/09/22.
//

#include <terrain/TerrainAsset.h>

#include <core/archive/MemoryStreamArchive.h>
#include <core/file/FileSystem.h>
#include <framework/serialization/BinaryArchive.h>

#include <gtest/gtest.h>

#include <cstring>
#include <filesystem>
#include <limits>
#include <vector>

using namespace sky;
using namespace sky::terrain;

namespace {

    FileSystemPtr CreateTestFileSystem()
    {
        const auto dir = (std::filesystem::temp_directory_path() / "sky_terrain_asset_test").string();
        return NativeFileSystem::Create(FilePath(dir));
    }

    TerrainAssetData BuildSampleData(std::vector<uint8_t> *outBulk = nullptr)
    {
        TerrainAssetData data;
        data.version              = TerrainAssetData::CURRENT_VERSION;
        data.meta.tileSize        = 4;
        data.meta.resolution      = 1.f;
        data.meta.heightFormat    = TerrainHeightFormat::R32_SFLOAT;
        data.meta.heightScale     = 1.f;
        data.meta.heightOffset    = 0.f;
        data.meta.tileCountX      = 2;
        data.meta.tileCountY      = 1;
        data.meta.layerCount      = 5;
        data.meta.lodCount        = 3;
        data.meta.origin          = Vector3(10.f, 0.f, -20.f);

        TerrainTileInfo info;
        info.coord     = TerrainTileCoord{0, 0};
        info.bounds    = AABB(Vector3(10.f, -1.f, -20.f), Vector3(14.f, 3.f, -16.f));
        info.minHeight = -1.f;
        info.maxHeight = 3.f;
        info.lodCount  = 3;
        info.hasData   = true;
        data.manifest.push_back(info);

        TerrainTileInfo hole;
        hole.coord     = TerrainTileCoord{1, 0};
        hole.bounds    = AABB(Vector3(14.f, 0.f, -20.f), Vector3(18.f, 0.f, -16.f));
        hole.minHeight = 0.f;
        hole.maxHeight = 0.f;
        hole.lodCount  = 0;
        hole.hasData   = false;
        data.manifest.push_back(hole);

        TerrainTilePayload tile;
        tile.coord = TerrainTileCoord{0, 0};
        for (uint32_t lod = 0; lod < data.meta.lodCount; ++lod) {
            TerrainLodPayload lodPayload;
            lodPayload.height.resize(static_cast<size_t>(data.meta.GetLodVertexCount(lod)) * sizeof(float),
                                     static_cast<uint8_t>(lod + 1u));
            if (lod == 0) {
                lodPayload.splat.push_back({1, 2, 3, 4, 5, 6, 7, 8});
                lodPayload.splat.push_back({9, 10});
            }
            tile.lods.push_back(std::move(lodPayload));
        }
        data.tiles.push_back(std::move(tile));

        if (outBulk != nullptr) {
            EXPECT_TRUE(PackTerrainBulk(data, *outBulk));
        }
        return data;
    }

} // namespace

TEST(TerrainAssetTest, SaveLoadRoundTrip)
{
    std::vector<uint8_t> bulk;
    const auto           rawTiles = BuildSampleData().tiles;
    const auto           src      = BuildSampleData(&bulk);
    ASSERT_TRUE(src.tiles.empty());
    ASSERT_EQ(src.tileSlices.size(), 1u);
    EXPECT_TRUE(src.ValidateBulk(bulk.size()));
    EXPECT_FALSE(src.ValidateBulk(bulk.size() - 1u));

    auto fs   = CreateTestFileSystem();
    auto file = fs->CreateOrOpenFile(FilePath("terrain.bin"));
    ASSERT_NE(file, nullptr);

    {
        auto                oa = file->WriteAsArchive();
        BinaryOutputArchive archive(*oa);
        src.Save(archive);
        ASSERT_TRUE(archive.IsValid());
    }

    TerrainAssetData dst;
    {
        auto               ia = file->ReadAsArchive();
        BinaryInputArchive archive(*ia);
        dst.Load(archive);
        ASSERT_TRUE(archive.IsValid());
    }

    EXPECT_EQ(dst.version, TerrainAssetData::CURRENT_VERSION);
    EXPECT_EQ(dst.meta.tileSize, 4u);
    EXPECT_EQ(dst.meta.heightFormat, TerrainHeightFormat::R32_SFLOAT);
    EXPECT_EQ(dst.meta.layerCount, 5u);
    EXPECT_EQ(dst.meta.lodCount, 3u);
    EXPECT_EQ(dst.meta.GetSplatTileCount(), 2u);
    EXPECT_FLOAT_EQ(dst.meta.origin.x, 10.f);
    EXPECT_FLOAT_EQ(dst.meta.origin.z, -20.f);

    ASSERT_EQ(dst.manifest.size(), 2u);
    EXPECT_EQ(dst.manifest[0].coord.x, 0);
    EXPECT_EQ(dst.manifest[0].lodCount, 3u);
    EXPECT_TRUE(dst.manifest[0].hasData);
    EXPECT_FLOAT_EQ(dst.manifest[0].minHeight, -1.f);
    EXPECT_FLOAT_EQ(dst.manifest[0].bounds.max.y, 3.f);
    EXPECT_EQ(dst.manifest[1].coord.x, 1);
    EXPECT_FALSE(dst.manifest[1].hasData);

    EXPECT_TRUE(dst.tiles.empty());
    ASSERT_EQ(dst.tileSlices.size(), 1u);
    EXPECT_EQ(dst.tileSlices[0].coord, rawTiles[0].coord);
    ASSERT_EQ(dst.tileSlices[0].lods.size(), 3u);
    EXPECT_TRUE(dst.ValidateBulk(bulk.size()));

    auto asset = std::make_shared<Asset<TerrainAsset>>();
    asset->Data() = dst;
    asset->AddBulk(bulk.data(), bulk.size());

    for (uint32_t lod = 0; lod < rawTiles[0].lods.size(); ++lod) {
        TerrainLodPayload loadedLod;
        ASSERT_TRUE(ReadTerrainTileLodFromBulk(*asset, dst.tileSlices[0], lod, loadedLod));
        EXPECT_EQ(loadedLod.height, rawTiles[0].lods[lod].height);
        EXPECT_EQ(loadedLod.splat, rawTiles[0].lods[lod].splat);
    }
}

TEST(TerrainAssetTest, AddressTileLod)
{
    const auto data = BuildSampleData();

    ASSERT_EQ(data.tiles.size(), 1u);
    const auto &tile = data.tiles[0];
    EXPECT_EQ(tile.GetLodCount(), 3u);
    EXPECT_NE(tile.GetLod(0), nullptr);
    EXPECT_NE(tile.GetLod(2), nullptr);
    EXPECT_EQ(tile.GetLod(3), nullptr);
    EXPECT_LT(tile.GetLod(2)->height.size(), tile.GetLod(0)->height.size());
}

TEST(TerrainAssetTest, SplatTileCountRoundsUp)
{
    TerrainMeta meta;
    meta.layerCount = 4;
    EXPECT_EQ(meta.GetSplatTileCount(), 1u);

    meta.layerCount = 1;
    EXPECT_EQ(meta.GetSplatTileCount(), 1u);

    meta.layerCount = 9;
    EXPECT_EQ(meta.GetSplatTileCount(), 3u);
}

TEST(TerrainAssetTest, RejectsInvalidVersionEnumAndOversizedCountsWithoutClobbering)
{
    const auto encode = [](const TerrainAssetData &data) {
        OMemoryArchive      stream;
        BinaryOutputArchive archive(stream);
        data.Save(archive);
        return std::vector<char>(stream.Data(), stream.Data() + stream.Size());
    };

    const auto expectRejectedPreservesValid = [](const std::vector<char> &bytes) {
        std::vector<uint8_t> bulk;
        auto                 existing = BuildSampleData(&bulk);
        IMemoryArchive       stream(bytes.data(), bytes.size());
        BinaryInputArchive   archive(stream);
        existing.Load(archive);
        EXPECT_FALSE(archive.IsValid());
        EXPECT_EQ(existing.tileSlices.size(), 1u);
        EXPECT_EQ(existing.manifest.size(), 2u);
    };

    std::vector<uint8_t> bulk;
    const auto           validBytes = encode(BuildSampleData(&bulk));

    // Legacy v1 version must be rejected cleanly.
    {
        auto           bad        = validBytes;
        const uint32_t badVersion = 1;
        std::memcpy(bad.data(), &badVersion, sizeof(badVersion));
        expectRejectedPreservesValid(bad);
    }

    // Future invalid version.
    {
        auto           bad        = validBytes;
        const uint32_t badVersion = 99;
        std::memcpy(bad.data(), &badVersion, sizeof(badVersion));
        expectRejectedPreservesValid(bad);
    }

    // Out-of-range TerrainHeightFormat::END (at offset 4 + 4 + 4 = 12).
    {
        auto          bad       = validBytes;
        const uint8_t badFormat = static_cast<uint8_t>(TerrainHeightFormat::END);
        std::memcpy(bad.data() + 12, &badFormat, sizeof(badFormat));
        expectRejectedPreservesValid(bad);
    }

    // Oversized manifest count (at offset 4 + 4 + 4 + 1 + 4 + 4 + 4 + 4 + 4 + 4 + 12 = 49).
    {
        auto           bad  = validBytes;
        const uint32_t huge = std::numeric_limits<uint32_t>::max();
        std::memcpy(bad.data() + 49, &huge, sizeof(huge));
        expectRejectedPreservesValid(bad);
    }

    // Truncated stream.
    {
        std::vector<char> truncated(validBytes.begin(), validBytes.begin() + 20);
        expectRejectedPreservesValid(truncated);
    }
}
