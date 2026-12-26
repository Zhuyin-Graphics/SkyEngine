//
// Created on 2026/12/15.
//

#pragma once

#include <framework/world/Component.h>
#include <network/ConnectionId.h>
#include <network/world/NetworkMetadata.h>

#include <cstdint>
#include <string>

namespace sky::net {

    // Persists network ownership and authority role on replicated Actors.
    class NetIdentityComponent final : public ComponentAdaptor<NetIdentityData> {
    public:
        NetIdentityComponent()           = default;
        ~NetIdentityComponent() override = default;

        static void Reflect(SerializationContext *context);

        COMPONENT_RUNTIME_INFO(NetIdentityComponent)

        bool ValidatePersistentData(const void *candidate, std::string &error) const override
        {
            return ValidateNetIdentityData(candidate, error);
        }

        SessionId GetOwnerSession() const { return SessionId{data.ownerSession}; }
        void      SetOwnerSession(SessionId session) { data.ownerSession = session.value; }

        uint32_t GetArchetypeTag() const { return data.archetypeTag; }
        void     SetArchetypeTag(uint32_t tag) { data.archetypeTag = tag; }

        NetAuthorityRole GetNetRole() const
        {
            return data.netRole < static_cast<uint8_t>(NetAuthorityRole::Count)
                       ? static_cast<NetAuthorityRole>(data.netRole)
                       : NetAuthorityRole::None;
        }

        void SetNetRole(NetAuthorityRole role)
        {
            if (static_cast<uint8_t>(role) < static_cast<uint8_t>(NetAuthorityRole::Count)) {
                data.netRole = static_cast<uint8_t>(role);
            }
        }

        bool HasAuthority() const { return GetNetRole() == NetAuthorityRole::Authority; }
        bool IsAutonomousProxy() const { return GetNetRole() == NetAuthorityRole::AutonomousProxy; }
        bool IsSimulatedProxy() const { return GetNetRole() == NetAuthorityRole::SimulatedProxy; }
        bool IsLocallyOwned(SessionId localSession) const
        {
            return IsValid(localSession) && data.ownerSession == localSession.value;
        }
    };

} // namespace sky::net
