//
// Created on 2026/12/23.
//

#include <network/world/NetworkMetadata.h>

#include <core/logger/Logger.h>
#include <framework/serialization/Any.h>
#include <framework/serialization/PropertyCommon.h>
#include <framework/serialization/SerializationContext.h>
#include <framework/world/ComponentFactory.h>
#include <framework/world/WorldSubSystemRegistry.h>

#include <cmath>

namespace sky::net {
    bool ValidateNetworkWorldConfig(const Any &cfg, std::string &error)
    {
        if (!cfg) {
            error.clear();
            return true;
        }
        const auto *typed = cfg.GetAsConst<NetworkWorldConfig>();
        if (typed == nullptr) {
            error = "NetworkWorldConfig type mismatch";
            return false;
        }
        if (typed->tickRateHz == 0 || typed->tickRateHz > 240u) {
            error = "tickRateHz must be in [1, 240]";
            return false;
        }
        if (typed->server && typed->maxConnections == 0u) {
            error = "maxConnections must be > 0 in server mode";
            return false;
        }
        if (!std::isfinite(typed->aoiCellSize) || typed->aoiCellSize <= 0.0f) {
            error = "aoiCellSize must be finite and > 0";
            return false;
        }
        if (!std::isfinite(typed->aoiEnterRadius) || typed->aoiEnterRadius < 0.0f) {
            error = "aoiEnterRadius must be finite and >= 0";
            return false;
        }
        if (!std::isfinite(typed->aoiExitRadius) || typed->aoiExitRadius < typed->aoiEnterRadius) {
            error = "aoiExitRadius must be finite and >= aoiEnterRadius";
            return false;
        }
        error.clear();
        return true;
    }

    namespace {
        bool ValidateNetIdentity(const NetIdentityData &data, std::string &error)
        {
            if (data.netRole >= static_cast<uint8_t>(NetAuthorityRole::Count)) {
                error = "NetIdentityData::netRole out of range";
                return false;
            }
            error.clear();
            return true;
        }
    } // namespace

    bool ValidateNetIdentityData(const void *candidate, std::string &error)
    {
        return ComponentFactory::ValidatePersistentData<NetIdentityData, &ValidateNetIdentity>(candidate, error);
    }

    void RegisterNetworkMetadata(SerializationContext *context)
    {
        if (context == nullptr) {
            return;
        }
        context->Register<NetworkWorldConfig>("NetworkWorldConfig")
            .Member<&NetworkWorldConfig::server>("server")
            .Property(static_cast<uint32_t>(CommonPropertyKey::LABEL), Any(std::string("Run As Server")))
            .Property(static_cast<uint32_t>(CommonPropertyKey::CATEGORY), Any(std::string("Session")))
            .Property(static_cast<uint32_t>(CommonPropertyKey::ORDER), Any(10))
            .Member<&NetworkWorldConfig::transportName>("transportName")
            .Property(static_cast<uint32_t>(CommonPropertyKey::LABEL), Any(std::string("Transport")))
            .Property(static_cast<uint32_t>(CommonPropertyKey::CATEGORY), Any(std::string("Session")))
            .Property(static_cast<uint32_t>(CommonPropertyKey::ORDER), Any(20))
            .Member<&NetworkWorldConfig::bindAddress>("bindAddress")
            .Property(static_cast<uint32_t>(CommonPropertyKey::LABEL), Any(std::string("Bind Address")))
            .Property(static_cast<uint32_t>(CommonPropertyKey::CATEGORY), Any(std::string("Session")))
            .Property(static_cast<uint32_t>(CommonPropertyKey::ORDER), Any(30))
            .Member<&NetworkWorldConfig::connectAddress>("connectAddress")
            .Property(static_cast<uint32_t>(CommonPropertyKey::LABEL), Any(std::string("Connect Address")))
            .Property(static_cast<uint32_t>(CommonPropertyKey::CATEGORY), Any(std::string("Session")))
            .Property(static_cast<uint32_t>(CommonPropertyKey::ORDER), Any(40))
            .Member<&NetworkWorldConfig::tickRateHz>("tickRateHz")
            .Property(static_cast<uint32_t>(CommonPropertyKey::LABEL), Any(std::string("Tick Rate (Hz)")))
            .Property(static_cast<uint32_t>(CommonPropertyKey::CATEGORY), Any(std::string("Replication")))
            .Property(static_cast<uint32_t>(CommonPropertyKey::ORDER), Any(50))
            .Property(static_cast<uint32_t>(CommonPropertyKey::RANGE_MIN), Any(1.0))
            .Property(static_cast<uint32_t>(CommonPropertyKey::RANGE_MAX), Any(240.0))
            .Member<&NetworkWorldConfig::maxConnections>("maxConnections")
            .Property(static_cast<uint32_t>(CommonPropertyKey::LABEL), Any(std::string("Max Connections")))
            .Property(static_cast<uint32_t>(CommonPropertyKey::CATEGORY), Any(std::string("Session")))
            .Property(static_cast<uint32_t>(CommonPropertyKey::ORDER), Any(60))
            .Member<&NetworkWorldConfig::requireEncryption>("requireEncryption")
            .Property(static_cast<uint32_t>(CommonPropertyKey::LABEL), Any(std::string("Require Encryption")))
            .Property(static_cast<uint32_t>(CommonPropertyKey::CATEGORY), Any(std::string("Security")))
            .Property(static_cast<uint32_t>(CommonPropertyKey::ORDER), Any(70))
            .Member<&NetworkWorldConfig::enableCompression>("enableCompression")
            .Property(static_cast<uint32_t>(CommonPropertyKey::LABEL), Any(std::string("LZ4 Compression")))
            .Property(static_cast<uint32_t>(CommonPropertyKey::CATEGORY), Any(std::string("Replication")))
            .Property(static_cast<uint32_t>(CommonPropertyKey::ORDER), Any(80))
            .Member<&NetworkWorldConfig::aoiCellSize>("aoiCellSize")
            .Property(static_cast<uint32_t>(CommonPropertyKey::LABEL), Any(std::string("AoI Cell Size")))
            .Property(static_cast<uint32_t>(CommonPropertyKey::CATEGORY), Any(std::string("Spatial AoI")))
            .Property(static_cast<uint32_t>(CommonPropertyKey::ORDER), Any(90))
            .Member<&NetworkWorldConfig::aoiEnterRadius>("aoiEnterRadius")
            .Property(static_cast<uint32_t>(CommonPropertyKey::LABEL), Any(std::string("AoI Enter Radius")))
            .Property(static_cast<uint32_t>(CommonPropertyKey::CATEGORY), Any(std::string("Spatial AoI")))
            .Property(static_cast<uint32_t>(CommonPropertyKey::ORDER), Any(100))
            .Member<&NetworkWorldConfig::aoiExitRadius>("aoiExitRadius")
            .Property(static_cast<uint32_t>(CommonPropertyKey::LABEL), Any(std::string("AoI Exit Radius")))
            .Property(static_cast<uint32_t>(CommonPropertyKey::CATEGORY), Any(std::string("Spatial AoI")))
            .Property(static_cast<uint32_t>(CommonPropertyKey::ORDER), Any(110));

        context->Register<NetIdentityData>("NetIdentityData")
            .Member<&NetIdentityData::ownerSession>("ownerSession")
            SET_REPLICATED()
            .Member<&NetIdentityData::archetypeTag>("archetypeTag")
            SET_REPLICATED()
            // netRole is peer-local (Authority vs AutonomousProxy/SimulatedProxy) and never replicated verbatim.
            .Member<&NetIdentityData::netRole>("netRole");

        const bool persistent = ComponentFactory::Get()->RegisterPersistentDataType<NetIdentityData>(
            kNetIdentityComponentName, &ComponentFactory::ValidatePersistentData<NetIdentityData, &ValidateNetIdentity>);
        SKY_ASSERT(persistent);
        (void)persistent;

        const bool schemaRegistered = WorldSubSystemRegistry::Get().RegisterPersistentSchema<NetworkWorldConfig>(
            Name(NETWORK_WORLD_SUBSYSTEM_NAME.data()),
            [](const NetworkWorldConfig &cfg, std::string &error) { return ValidateNetworkWorldConfig(Any(cfg), error); },
            true);
        if (!schemaRegistered) {
            LOG_E("Network", "NetworkWorld persistent schema registration failed");
        }
    }

} // namespace sky::net
