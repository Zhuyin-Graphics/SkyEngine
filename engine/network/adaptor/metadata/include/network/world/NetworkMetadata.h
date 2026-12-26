//
// Created on 2026/12/23.
//

#pragma once

#include <network/ConnectionId.h>

#include <cstdint>
#include <string>
#include <string_view>

namespace sky {
    class Any;
    class SerializationContext;
} // namespace sky

namespace sky::net {

    inline constexpr std::string_view NETWORK_WORLD_SUBSYSTEM_NAME     = "NetworkWorld";
    inline constexpr std::string_view kNetIdentityComponentName        = "NetIdentityComponent";
    inline constexpr std::string_view kDynamicReplicatedComponentName  = "DynamicReplicatedComponent";

    struct NetworkWorldConfig {
        bool        server            = true;
        bool        requireEncryption = false;
        bool        enableCompression = false;
        uint32_t    tickRateHz        = 30;
        uint32_t    maxConnections    = 64;
        float       aoiCellSize       = 32.0f;
        float       aoiEnterRadius    = 100.0f;
        float       aoiExitRadius     = 115.0f;
        std::string transportName;
        std::string bindAddress;
        std::string connectAddress;
    };

    enum class NetAuthorityRole : uint8_t {
        None            = 0,
        Authority       = 1,
        AutonomousProxy = 2,
        SimulatedProxy  = 3,
        Count
    };

    struct NetIdentityData {
        uint64_t ownerSession = 0;
        uint32_t archetypeTag = 0;
        uint8_t  netRole      = static_cast<uint8_t>(NetAuthorityRole::None);
    };

    bool ValidateNetworkWorldConfig(const Any &cfg, std::string &error);
    bool ValidateNetIdentityData(const void *candidate, std::string &error);

    // Sole process-once metadata owner for network world config and persistent component schemas.
    void RegisterNetworkMetadata(SerializationContext *context);

} // namespace sky::net
