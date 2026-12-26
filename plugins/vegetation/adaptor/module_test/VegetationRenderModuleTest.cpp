//
// Created on 2026/12/22.
//

#include <aurora/adaptor/renderer/SceneRenderExtensionSourceRegistry.h>
#include <framework/application/ModuleManager.h>
#include <framework/platform/PlatformBase.h>
#include <gtest/gtest.h>
#include <vegetation/VegetationRenderAdaptor.h>

#include <memory>

using namespace sky;
using namespace sky::vegetation;

TEST(VegetationRenderModuleTest, LoadsRegistersFactoryAndExtensionSourceAcrossMultipleCycles)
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
        ASSERT_TRUE(manager.RegisterModule({"Vegetation.AuroraRender", {}}));
        ASSERT_TRUE(manager.TopoSort());

        StartArguments args;
        args.args = {"Vegetation.ModuleTest"};
        ASSERT_TRUE(manager.LoadModules(args));
        ASSERT_TRUE(manager.IsModuleInitialized("Vegetation.AuroraRender"));
        EXPECT_FALSE(aurora::SceneRenderExtensionSourceRegistry::Get()->Empty());

        // Core factory seam must produce a live adaptor while Vegetation.AuroraRender is loaded.
        std::shared_ptr<IVegetationRenderAdaptor> adaptor = VegetationRenderFactory::Get()->CreateAdaptor();
        EXPECT_NE(adaptor, nullptr);
        adaptor.reset();

        ASSERT_TRUE(manager.StartModules());
        ASSERT_TRUE(manager.UnLoadModules());

        EXPECT_TRUE(aurora::SceneRenderExtensionSourceRegistry::Get()->Empty());
        EXPECT_EQ(VegetationRenderFactory::Get()->CreateAdaptor(), nullptr);
    }
}

int main(int argc, char *argv[])
{
    testing::InitGoogleTest(&argc, argv);
    return RUN_ALL_TESTS();
}
