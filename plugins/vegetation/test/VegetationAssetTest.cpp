//
// Created on 2026/09/22.
//

#include <vegetation/VegetationAsset.h>

#include <core/archive/MemoryStreamArchive.h>
#include <core/file/FileSystem.h>
#include <framework/serialization/BinaryArchive.h>

#include <gtest/gtest.h>

#include <cstring>
#include <filesystem>
#include <limits>
#include <vector>

using namespace sky;
using namespace sky::vegetation;

namespace {

    FileSystemPtr CreateTestFileSystem()
    {
        const auto dir = (std::filesystem::temp_directory_path() / "sky_vegetation_asset_test").string();
        return NativeFileSystem::Create(FilePath(dir));
    }

    VegetationAssetData BuildSampleData(std::vector<uint8_t> *outBulk = nullptr)
    {
        VegetationAssetData data;
        data.version                     = VegetationAssetData::CURRENT_VERSION;
        data.config.seed                 = 99;
        data.config.pointsPerSquareMeter = 2.f;

        VegetationExclusionBox box;
        box.min = Vector3(-2.f, 0.f, -3.f);
        box.max = Vector3(4.f, 5.f, 6.f);
        data.config.exclusion.boxes.push_back(box);

        VegetationExclusionCorridor corridor;
        corridor.halfWidth = 3.5f;
        corridor.points    = {Vector3(0.f, 0.f, 0.f), Vector3(10.f, 0.f, 10.f)};
        data.config.exclusion.corridors.push_back(corridor);

        VegetationBiome biome;
        biome.id             = 7;
        biome.maxSlopeDeg    = 35.f;
        biome.layerIndex     = 0;
        biome.minLayerWeight = 0.5f;
        biome.density        = 0.75f;

        VegetationSpecies grass;
        grass.mesh           = Uuid::CreateFromString("11111111-1111-1111-1111-111111111111");
        grass.density        = 3.f;
        grass.scaleMin       = 0.5f;
        grass.scaleMax       = 1.5f;
        grass.rotationJitter = 360.f;
        grass.windResponse   = 0.8f;
        biome.species.push_back(grass);
        biome.species.push_back(grass);
        data.palette.biomes.push_back(biome);

        VegetationDensityMap map;
        map.origin     = Vector3(1.f, 0.f, 2.f);
        map.resolution = 4.f;
        map.sizeX      = 5;
        map.sizeY      = 3;
        map.data       = {1, 2, 3, 4, 5, 6};
        data.densityMaps.push_back(map);

        VegetationInstance instance;
        instance.position     = Vector3(3.f, 0.f, 5.f);
        instance.rotation     = 45.f;
        instance.scale        = 1.2f;
        instance.biomeId      = 7;
        instance.speciesIndex = 1;
        data.instances.push_back(instance);

        if (outBulk != nullptr) {
            EXPECT_TRUE(PackVegetationBulk(data, *outBulk));
        }
        return data;
    }

} // namespace

TEST(VegetationAssetTest, SaveLoadRoundTrip)
{
    std::vector<uint8_t> bulk;
    const auto           raw = BuildSampleData();
    const auto           src = BuildSampleData(&bulk);
    ASSERT_TRUE(src.densityMaps.empty());
    ASSERT_TRUE(src.instances.empty());
    EXPECT_TRUE(src.ValidateBulk(bulk.size()));
    EXPECT_FALSE(src.ValidateBulk(bulk.size() - 1u));

    auto fs   = CreateTestFileSystem();
    auto file = fs->CreateOrOpenFile(FilePath("vegetation.bin"));
    ASSERT_NE(file, nullptr);

    {
        auto                oa = file->WriteAsArchive();
        BinaryOutputArchive archive(*oa);
        src.Save(archive);
        ASSERT_TRUE(archive.IsValid());
    }

    VegetationAssetData dst;
    {
        auto               ia = file->ReadAsArchive();
        BinaryInputArchive archive(*ia);
        dst.Load(archive);
        ASSERT_TRUE(archive.IsValid());
    }

    EXPECT_EQ(dst.version, VegetationAssetData::CURRENT_VERSION);
    EXPECT_EQ(dst.config.seed, 99u);
    EXPECT_FLOAT_EQ(dst.config.pointsPerSquareMeter, 2.f);
    ASSERT_EQ(dst.config.exclusion.boxes.size(), 1u);
    EXPECT_FLOAT_EQ(dst.config.exclusion.boxes[0].min.x, -2.f);
    EXPECT_FLOAT_EQ(dst.config.exclusion.boxes[0].max.z, 6.f);
    ASSERT_EQ(dst.config.exclusion.corridors.size(), 1u);
    EXPECT_FLOAT_EQ(dst.config.exclusion.corridors[0].halfWidth, 3.5f);
    ASSERT_EQ(dst.config.exclusion.corridors[0].points.size(), 2u);
    EXPECT_FLOAT_EQ(dst.config.exclusion.corridors[0].points[1].x, 10.f);

    ASSERT_EQ(dst.palette.biomes.size(), 1u);
    const auto &biome = dst.palette.biomes[0];
    EXPECT_EQ(biome.id, 7u);
    EXPECT_FLOAT_EQ(biome.maxSlopeDeg, 35.f);
    EXPECT_FLOAT_EQ(biome.density, 0.75f);
    ASSERT_EQ(biome.species.size(), 2u);
    EXPECT_EQ(biome.species[0].mesh.ToString(), src.palette.biomes[0].species[0].mesh.ToString());
    EXPECT_FLOAT_EQ(biome.species[0].windResponse, 0.8f);

    ASSERT_EQ(dst.densityMapSlices.size(), 1u);
    EXPECT_FLOAT_EQ(dst.densityMapSlices[0].origin.z, 2.f);
    EXPECT_EQ(dst.densityMapSlices[0].sizeX, 5u);
    EXPECT_EQ(dst.instanceCount, 1u);
    EXPECT_TRUE(dst.ValidateBulk(bulk.size()));

    auto asset    = std::make_shared<Asset<VegetationAsset>>();
    asset->Data() = dst;
    asset->AddBulk(bulk.data(), bulk.size());

    std::vector<uint8_t> mapBytes;
    ASSERT_TRUE(ReadVegetationDensityMap(*asset, dst.densityMapSlices[0], mapBytes));
    EXPECT_EQ(mapBytes, raw.densityMaps[0].data);

    std::vector<VegetationInstance> instances;
    ASSERT_TRUE(ReadVegetationInstances(*asset, dst, instances));
    ASSERT_EQ(instances.size(), 1u);
    EXPECT_FLOAT_EQ(instances[0].position.z, 5.f);
    EXPECT_FLOAT_EQ(instances[0].rotation, 45.f);
    EXPECT_FLOAT_EQ(instances[0].scale, 1.2f);
    EXPECT_EQ(instances[0].biomeId, 7u);
    EXPECT_EQ(instances[0].speciesIndex, 1u);
}

TEST(VegetationAssetTest, RejectsInvalidVersionAndOversizedCountsWithoutClobbering)
{
    std::vector<uint8_t> bulk;
    OMemoryArchive       stream;
    BinaryOutputArchive  writer(stream);
    BuildSampleData(&bulk).Save(writer);
    ASSERT_TRUE(writer.IsValid());
    const std::vector<char> validBytes(stream.Data(), stream.Data() + stream.Size());

    const auto expectRejectedPreservesValid = [](const std::vector<char> &bytes) {
        std::vector<uint8_t> existingBulk;
        auto                 existing = BuildSampleData(&existingBulk);
        IMemoryArchive       inStream(bytes.data(), bytes.size());
        BinaryInputArchive   reader(inStream);
        existing.Load(reader);
        EXPECT_FALSE(reader.IsValid());
        EXPECT_EQ(existing.palette.biomes.size(), 1u);
        EXPECT_EQ(existing.instanceCount, 1u);
    };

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
        const uint32_t badVersion = 7;
        std::memcpy(bad.data(), &badVersion, sizeof(badVersion));
        expectRejectedPreservesValid(bad);
    }

    // Oversized exclusion box count (offset 12).
    {
        auto           bad  = validBytes;
        const uint32_t huge = std::numeric_limits<uint32_t>::max();
        std::memcpy(bad.data() + 12, &huge, sizeof(huge));
        expectRejectedPreservesValid(bad);
    }

    // Truncated stream.
    {
        std::vector<char> truncated(validBytes.begin(), validBytes.begin() + 16);
        expectRejectedPreservesValid(truncated);
    }
}
