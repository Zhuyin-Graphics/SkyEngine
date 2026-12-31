//
// Created on 2026/10/30.
//

#include <core/logger/Logger.h>
#include <framework/interface/IModule.h>
#include <framework/serialization/SerializationContext.h>
#include <framework/world/WorldSubSystemRegistry.h>
#include <navigation/NaviMeshFactory.h>
#include <navigation/NavigationSystem.h>
#include <navigation/components/NavigationComponents.h>
#include <recast/NavigationSubSystemConfig.h>
#include <recast/RecastMemory.h>
#include <recast/RecastNavCrowd.h>
#include <recast/RecastNaviMesh.h>
#include <recast/RecastNaviMeshGenerator.h>
#include <recast/RecastQueryFilter.h>

namespace sky::ai {
    namespace {
        class RecastNaviMapFactory final : public NaviMeshFactory::Impl {
        public:
            NaviMesh *CreateNaviMesh() override
            {
                return new RecastNaviMesh();
            }
            NaviMeshGenerator *CreateGenerator() override
            {
                return new RecastNaviMeshGenerator();
            }
            NaviQueryFilter *CreateQueryFilter() override
            {
                return new RecastQueryFilter();
            }
            INavCrowd *CreateCrowd() override
            {
                return new RecastNavCrowd();
            }
        };
    } // namespace

    class RecastModule final : public IModule {
    public:
        void RegisterMeta() override
        {
            RegisterNavigationComponents(SerializationContext::Get());
        }

        void Start() override
        {
            EnsureRecastMemoryHooksInstalled();
            factoryRegistered = NaviMeshFactory::Get()->Register(new RecastNaviMapFactory());
            if (!factoryRegistered) {
                LOG_E("Recast", "Navigation backend is already registered");
                return;
            }
            worldRegistered = WorldSubSystemRegistry::Get().RegisterWithSchema<NavigationSubSystemConfig>(
                Name(INavigationSystem::NAME.data()),
                [](World &, const NavigationSubSystemConfig &config) -> std::unique_ptr<IWorldSubSystem> {
                    auto        system = std::make_unique<NavigationSystem>();
                    std::string error;
                    if (!system->Init(config, error)) {
                        LOG_E("Recast", "%s", error.c_str());
                        return nullptr;
                    }
                    return system;
                },
                [](const NavigationSubSystemConfig &config, std::string &error) { return config.Validate(error); },
                true);
            if (!worldRegistered) {
                LOG_E("Recast", "Navigation subsystem is already registered");
                NaviMeshFactory::Get()->UnRegister();
                factoryRegistered = false;
            }
        }

        void Shutdown() override
        {
            if (worldRegistered) {
                WorldSubSystemRegistry::Get().Unregister(Name(INavigationSystem::NAME.data()));
                worldRegistered = false;
            }
            if (factoryRegistered) {
                NaviMeshFactory::Get()->UnRegister();
                factoryRegistered = false;
            }
        }

    private:
        bool factoryRegistered = false;
        bool worldRegistered   = false;
    };
} // namespace sky::ai
REGISTER_MODULE_TAGGED(sky::ai::RecastModule)
