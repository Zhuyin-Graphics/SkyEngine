//
// Created by Zach Lee on 2026/2/23.
//

#include <pvs/PVSAsset.h>

#include <gtest/gtest.h>

int main(int argc, char *argv[])
{
    testing::InitGoogleTest(&argc, argv);
    sky::RegisterPVSAssetType();
    return RUN_ALL_TESTS();
}