//
// Created on 2026/12/21.
//

#include <aurora/adaptor/assets/AuroraAssetReflection.h>
#include <content/assets/ContentReflection.h>
#include <framework/serialization/SerializationContext.h>
#include <gtest/gtest.h>
#include <water/assets/WaterArchive.h>
#include <water/world/WaterBodyComponents.h>

int main(int argc, char **argv)
{
    ::testing::InitGoogleTest(&argc, argv);
    auto *ctx = sky::SerializationContext::Get();
    sky::content::RegisterContentAssets(ctx);
    sky::aurora::RegisterAuroraAssetTypes(ctx);
    sky::water::RegisterWaterMetadata(ctx);
    sky::water::ReflectWaterBodyComponents(ctx);
    return RUN_ALL_TESTS();
}
