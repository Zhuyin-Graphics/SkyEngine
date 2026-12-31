//
// Created on 2026/10/26.
//

#include "JoltBackend.h"
#include <core/logger/Logger.h>
#include <framework/interface/IModule.h>
#include <framework/serialization/SerializationContext.h>
#include <framework/world/WorldSubSystemRegistry.h>
#include <jolt/PhysicsSubSystemConfig.h>
#include <jolt/PhysicsSystem.h>
#include <jolt/components/PhysicsBodyComponent.h>
#include <physics/PhysicsBackendRegistry.h>
#ifdef JOLT_HAS_WATER_BRIDGE
    #include <jolt/water/JoltWaterBodyResolver.h>
#endif

namespace sky::phy {
    class JoltPhysicsModule final : public IModule {
    public:
        void RegisterMeta() override
        {
            PhysicsBodyComponent::Reflect(SerializationContext::Get());
        }
        bool Init(const StartArguments &) override
        {
            backend = std::make_unique<JoltBackend>();
            if (!backend->Init()) {
                LOG_E("Jolt", "%s", backend->GetLastStatus().message.c_str());
                backend.reset();
                return false;
            }
            return true;
        }
        void Start() override
        {
            if (!PhysicsBackendRegistry::Get().Register(std::move(backend))) {
                LOG_E("Jolt", "Backend registration failed");
                return;
            }
            started         = true;
            worldRegistered = WorldSubSystemRegistry::Get().RegisterWithSchema<PhysicsSubSystemConfig>(
                Name(PHYSICS_SYSTEM_NAME.data()),
                [](World &, const PhysicsSubSystemConfig &config) -> std::unique_ptr<IWorldSubSystem> {
                    PhysicsWorldDesc  desc;
                    PhysicsStepConfig step;
                    const auto        status = config.MakeSettings(desc, step);
                    if (!status) {
                        LOG_E("Jolt", "%s", status.message.c_str());
                        return nullptr;
                    }
                    auto system = std::make_unique<PhysicsSystem>();
                    if (!system->Init(desc)) {
                        LOG_E("Jolt", "%s", system->GetLastStatus().message.c_str());
                        return nullptr;
                    }
                    system->SetStepConfig(step);
                    return system;
                },
                [](const PhysicsSubSystemConfig &config, std::string &error) {
                    PhysicsWorldDesc  desc;
                    PhysicsStepConfig step;
                    const auto        status = config.MakeSettings(desc, step);
                    error                    = status.message;
                    return static_cast<bool>(status);
                },
                true);
            if (!worldRegistered) {
                LOG_E("Jolt", "Physics subsystem registration failed");
                Shutdown();
                return;
            }
#ifdef JOLT_HAS_WATER_BRIDGE
            waterBridgeRegistered = RegisterJoltWaterBridge();
            if (!waterBridgeRegistered) {
                LOG_W("Jolt", "JoltWaterBodyResolver registration skipped (provider already owned)");
            }
#endif
        }
        void Shutdown() override
        {
            if (started) {
#ifdef JOLT_HAS_WATER_BRIDGE
                if (waterBridgeRegistered) {
                    UnregisterJoltWaterBridge();
                    waterBridgeRegistered = false;
                }
#endif
                if (worldRegistered) {
                    WorldSubSystemRegistry::Get().Unregister(Name(PHYSICS_SYSTEM_NAME.data()));
                    worldRegistered = false;
                }
                PhysicsBackendRegistry::Get().Unregister();
                started = false;
            }
            backend.reset();
        }

    private:
        std::unique_ptr<JoltBackend> backend;
        bool                         started               = false;
        bool                         worldRegistered       = false;
        bool                         waterBridgeRegistered = false;
    };
} // namespace sky::phy
REGISTER_MODULE_TAGGED(sky::phy::JoltPhysicsModule)
