//
// Created on 2026/12/13.
//

#include <network/world/NetworkWorldSubSystem.h>

#include <framework/serialization/PropertyCommon.h>
#include <framework/serialization/SerializationContext.h>
#include <framework/world/WorldSubSystemRegistry.h>
#include <network/world/DynamicReplicatedComponent.h>
#include <network/world/NetIdentityComponent.h>

#include <cmath>
#include <memory>

namespace sky::net {

    void RegisterNetworkWorldRuntimeComponents(SerializationContext *context)
    {
        if (context == nullptr) {
            return;
        }
        NetIdentityComponent::Reflect(context);
        DynamicReplicatedComponent::Reflect(context);
    }

    void RegisterNetworkWorldMeta(SerializationContext *context)
    {
        if (context == nullptr) {
            return;
        }
        RegisterNetworkMetadata(context);
        RegisterNetworkWorldRuntimeComponents(context);
    }

    bool RegisterNetworkWorldSubSystem()
    {
        return WorldSubSystemRegistry::Get().RegisterWithSchema<NetworkWorldConfig>(
            Name(NETWORK_WORLD_SUBSYSTEM_NAME.data()),
            [](World &, const NetworkWorldConfig &cfg) -> std::unique_ptr<IWorldSubSystem> {
                return std::make_unique<NetworkWorldSubSystem>(cfg);
            },
            [](const NetworkWorldConfig &cfg, std::string &error) { return ValidateNetworkWorldConfig(Any(cfg), error); });
    }

    void UnregisterNetworkWorldSubSystem()
    {
        WorldSubSystemRegistry::Get().Unregister(Name(NETWORK_WORLD_SUBSYSTEM_NAME.data()));
    }

    NetworkWorldSubSystem::NetworkWorldSubSystem(const NetworkWorldConfig &config) : config(config) {}

    NetworkWorldSubSystem::~NetworkWorldSubSystem() { session.Stop(); }

    void NetworkWorldSubSystem::OnAttachToWorld(World &world)
    {
        ownerWorld = &world;
        if (world.IsSimulating()) {
            StartSimulation();
        }
    }

    void NetworkWorldSubSystem::OnDetachFromWorld(World & /*world*/)
    {
        session.Stop();
        ownerWorld = nullptr;
    }

    void NetworkWorldSubSystem::OnWorldReset(World & /*world*/)
    {
        session.OnWorldReset();
        session.Stop();
    }

    void NetworkWorldSubSystem::StartSimulation()
    {
        if (ownerWorld == nullptr || session.GetHost() != nullptr) {
            return;
        }
        NetworkWorldSessionConfig sessionCfg;
        sessionCfg.server            = config.server;
        sessionCfg.requireEncryption = config.requireEncryption;
        sessionCfg.enableCompression = config.enableCompression;
        sessionCfg.tickRateHz        = config.tickRateHz;
        sessionCfg.maxConnections    = config.maxConnections;
        sessionCfg.aoiCellSize       = config.aoiCellSize;
        sessionCfg.aoiEnterRadius    = config.aoiEnterRadius;
        sessionCfg.aoiExitRadius     = config.aoiExitRadius;
        sessionCfg.transportName     = config.transportName;
        sessionCfg.bindAddress       = config.bindAddress;
        sessionCfg.connectAddress    = config.connectAddress;
        (void)session.Start(*ownerWorld, sessionCfg, nullptr, false);
    }

    void NetworkWorldSubSystem::StopSimulation() { session.Stop(); }

    void NetworkWorldSubSystem::PreTick(float /*time*/)
    {
        if (session.GetHost() == nullptr) {
            return;
        }
        session.PreWorldTick();
        session.PostTickApply();
    }

    void NetworkWorldSubSystem::Tick(float time)
    {
        if (session.GetHost() == nullptr) {
            return;
        }
        session.PostWorldTick(static_cast<double>(time), true);
    }

} // namespace sky::net
