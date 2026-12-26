//
// Created on 2026/12/13.
//

#include <content/assets/WorldAsset.h>
#include <core/async/Task.h>
#include <core/environment/Environment.h>
#include <framework/asset/AssetDataBase.h>
#include <framework/asset/AssetManager.h>
#include <framework/compression/Compressor.h>
#include <framework/serialization/SerializationContext.h>
#include <framework/world/TransformComponent.h>
#include <gtest/gtest.h>
#include <navigation/NaviMeshAsset.h>
#include <navigation/NaviMeshSource.h>
#include <navigation/NavigationComponentData.h>
#include <navigation/components/NavigationComponents.h>
#include <recast/NavigationSubSystemConfig.h>

int main(int argc, char **argv)
{
    ::testing::InitGoogleTest(&argc, argv);
    sky::Environment::Get();
    auto *ctx = sky::SerializationContext::Get();
    sky::RegisterWorldAssets(ctx);
    sky::ai::RegisterNavigationMetadata(ctx);
    sky::ai::RegisterNavigationComponents(ctx);
    sky::TaskExecutor::Get();

    const int result = RUN_ALL_TESTS();
    sky::TaskExecutor::Get()->WaitForAll();
    sky::Environment::Destroy();
    return result;
}
