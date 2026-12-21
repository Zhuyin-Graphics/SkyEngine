//
// Created on 2026/12/21.
//

#include <aurora/adaptor/renderer/SceneRenderExtensionSourceRegistry.h>
#include <framework/application/ModuleManager.h>
#include <framework/interface/Interface.h>
#include <framework/platform/PlatformBase.h>
#include <gtest/gtest.h>
#include <terrain/TerrainRenderSink.h>

using namespace sky;
using namespace sky::terrain;

TEST(TerrainRenderModuleTest, LoadsRegistersAndUnloadsCleanlyAcrossMultipleCycles)
{
    struct PlatformScope {
        ~PlatformScope()
        {
            Platform::Get()->Shutdown();
        }
    } platform;
    ASSERT_TRUE(Platform::Get()->Init({}));

    for (uint32_t cycle = 0u; cycle < 2u; ++cycle) {
        ModuleManager manager;
        ASSERT_TRUE(manager.RegisterModule({"Terrain.AuroraRender", {}}));
        ASSERT_TRUE(manager.TopoSort());

        StartArguments args;
        args.args = {"Terrain.ModuleTest"};
        ASSERT_TRUE(manager.LoadModules(args));
        ASSERT_TRUE(manager.IsModuleInitialized("Terrain.AuroraRender"));
        EXPECT_FALSE(aurora::SceneRenderExtensionSourceRegistry::Get()->Empty());
        EXPECT_NE(Interface<ITerrainRenderSink>::Get()->GetApi(), nullptr);

        ASSERT_TRUE(manager.StartModules());
        ASSERT_TRUE(manager.UnLoadModules());

        EXPECT_TRUE(aurora::SceneRenderExtensionSourceRegistry::Get()->Empty());
        EXPECT_EQ(Interface<ITerrainRenderSink>::Get()->GetApi(), nullptr);
    }
}

int main(int argc, char *argv[])
{
    testing::InitGoogleTest(&argc, argv);
    return RUN_ALL_TESTS();
}
