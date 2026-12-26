#include <terrain/TerrainAsset.h>

#include <gtest/gtest.h>

int main(int argc, char *argv[])
{
    testing::InitGoogleTest(&argc, argv);
    sky::terrain::RegisterTerrainAssetType();
    return RUN_ALL_TESTS();
}
