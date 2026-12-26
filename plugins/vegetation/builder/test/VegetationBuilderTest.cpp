//
// Created on 2026/12/23.
//

#include <builder/vegetation/VegetationBuilder.h>
#include <builder/vegetation/VegetationSource.h>
#include <vegetation/VegetationAsset.h>

#include <core/file/FileSystem.h>
#include <framework/asset/AssetManager.h>
#include <framework/asset/AssetProductBundle.h>

#include <gtest/gtest.h>

#include <algorithm>
#include <filesystem>

using namespace sky;
using namespace sky::builder;
using namespace sky::vegetation;

TEST(VegetationBuilderTest, CooksVegetationSourceToV2BulkProductWithSpeciesDependencies)
{
    const auto root    = std::filesystem::temp_directory_path() / "sky_vegetation_builder_test";
    const auto srcDir  = root / "src";
    const auto prodDir = root / "products";
    std::error_code ec;
    std::filesystem::remove_all(root, ec);
    std::filesystem::create_directories(srcDir, ec);
    std::filesystem::create_directories(prodDir, ec);

    auto *manager = AssetManager::Get();
    manager->ResetRuntimeState();
    auto prodFs = new NativeFileSystem(FilePath(prodDir.string()));
    auto srcFs  = new NativeFileSystem(FilePath(srcDir.string()));
    manager->AddAssetProductBundle(new AssetProductBundle(prodFs, "TestBundle"));

    const Uuid meshA = Uuid::CreateFromString("11111111-1111-1111-1111-111111111111");
    const Uuid meshB = Uuid::CreateFromString("22222222-2222-2222-2222-222222222222");

    VegetationSourceData src;
    src.config.seed                 = 77;
    src.config.pointsPerSquareMeter = 1.5f;
    src.config.exclusion.boxes.push_back(VegetationExclusionBox{Vector3(-5.f, 0.f, -5.f), Vector3(5.f, 10.f, 5.f)});
    src.config.exclusion.corridors.push_back(VegetationExclusionCorridor{{Vector3(0.f, 0.f, 0.f), Vector3(20.f, 0.f, 0.f)}, 2.5f});

    VegetationBiome biome;
    biome.id = 3;
    VegetationSpecies spA;
    spA.mesh = meshA;
    VegetationSpecies spB;
    spB.mesh = meshB;
    biome.species = {spA, spB, spA};
    src.palette.biomes.push_back(biome);

    VegetationDensityMap map;
    map.origin     = Vector3(2.f, 0.f, 4.f);
    map.resolution = 2.f;
    map.sizeX      = 2;
    map.sizeY      = 2;
    map.data       = {10, 20, 30, 40};
    src.densityMaps.push_back(map);

    VegetationInstance inst;
    inst.position     = Vector3(8.f, 1.f, 9.f);
    inst.rotation     = 90.f;
    inst.scale        = 1.25f;
    inst.biomeId      = 3;
    inst.speciesIndex = 1;
    src.instances.push_back(inst);

    const std::string jsonText = src.ToJson();
    auto srcFile = srcFs->CreateOrOpenFile(FilePath("meadow.vegetation"));
    ASSERT_NE(srcFile, nullptr);
    {
        auto oa = srcFile->WriteAsArchive();
        ASSERT_NE(oa, nullptr);
        oa->SaveRaw(jsonText.data(), jsonText.size());
    }

    const Uuid        vegId = Uuid::Create();
    AssetBuildRequest req;
    req.file            = srcFile;
    req.assetInfo       = new AssetSourceInfo();
    req.assetInfo->uuid = vegId;
    req.target          = "TestBundle";

    VegetationBuilder builder;
    AssetBuildResult  res;
    builder.Request(req, res);
    ASSERT_EQ(res.retCode, AssetBuildRetCode::SUCCESS) << res.error;

    AssetProductInspection insp;
    ASSERT_TRUE(manager->InspectProduct(vegId, "TestBundle", insp));
    EXPECT_EQ(insp.type, "Vegetation");
    EXPECT_EQ(insp.dependencies.size(), 2u);
    EXPECT_NE(std::find(insp.dependencies.begin(), insp.dependencies.end(), meshA), insp.dependencies.end());
    EXPECT_NE(std::find(insp.dependencies.begin(), insp.dependencies.end(), meshB), insp.dependencies.end());
    EXPECT_EQ(insp.bulkSize, 4u + VegetationAssetData::PACKED_INSTANCE_BYTES);

    auto loaded = manager->LoadAsset<VegetationAsset>(vegId);
    ASSERT_NE(loaded, nullptr);
    loaded->BlockUntilLoaded();
    ASSERT_EQ(loaded->GetStatus(), AssetBase::Status::LOADED);

    EXPECT_EQ(loaded->Data().config.seed, 77u);
    ASSERT_EQ(loaded->Data().config.exclusion.boxes.size(), 1u);
    ASSERT_EQ(loaded->Data().config.exclusion.corridors.size(), 1u);
    ASSERT_EQ(loaded->Data().densityMapSlices.size(), 1u);
    EXPECT_EQ(loaded->Data().instanceCount, 1u);

    std::vector<uint8_t> mapBytes;
    ASSERT_TRUE(ReadVegetationDensityMap(*loaded, loaded->Data().densityMapSlices[0], mapBytes));
    EXPECT_EQ(mapBytes, map.data);

    std::vector<VegetationInstance> instances;
    ASSERT_TRUE(ReadVegetationInstances(*loaded, loaded->Data(), instances));
    ASSERT_EQ(instances.size(), 1u);
    EXPECT_FLOAT_EQ(instances[0].position.x, 8.f);
    EXPECT_FLOAT_EQ(instances[0].rotation, 90.f);
    EXPECT_FLOAT_EQ(instances[0].scale, 1.25f);
    EXPECT_EQ(instances[0].biomeId, 3u);
    EXPECT_EQ(instances[0].speciesIndex, 1u);

    manager->ResetRuntimeState();
    std::filesystem::remove_all(root, ec);
}

int main(int argc, char *argv[])
{
    testing::InitGoogleTest(&argc, argv);
    RegisterVegetationAssetType();
    RegisterVegetationSourceTypes();
    return RUN_ALL_TESTS();
}
