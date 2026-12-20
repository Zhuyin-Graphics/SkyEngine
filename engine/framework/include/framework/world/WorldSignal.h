//
// Created on 2026/12/19.
//

#pragma once

#include <core/event/Event.h>
#include <core/math/Transform.h>
#include <core/math/Vector3.h>
#include <core/name/Name.h>
#include <core/util/Uuid.h>

#include <cstdint>
#include <string>

namespace sky {

    class World;

    inline constexpr uint32_t MAX_WORLD_SIGNAL_DEPTH = 4u;

    enum class WorldSignalPhase : uint8_t {
        Instant = 0,
        StateBegin,
        StateTick,
        StateEnd,
        END
    };

    constexpr bool IsValidWorldSignalPhase(uint32_t raw) noexcept
    {
        return raw < static_cast<uint32_t>(WorldSignalPhase::END);
    }

    enum class WorldSignalEndReason : uint8_t {
        Completed = 0,
        Interrupted,
        Reset,
        Detached,
        END
    };

    constexpr bool IsValidWorldSignalEndReason(uint32_t raw) noexcept
    {
        return raw < static_cast<uint32_t>(WorldSignalEndReason::END);
    }

    // Domain-neutral world-scoped event emitted by any subsystem (Animation, Particle, Physics, Gameplay).
    struct WorldSignal {
        World               *world           = nullptr;
        Uuid                 actor;
        Name                 sourceSystem;
        Name                 tag;
        WorldSignalPhase     phase           = WorldSignalPhase::Instant;
        WorldSignalEndReason endReason       = WorldSignalEndReason::Completed;
        Uuid                 stateInstanceId;
        Transform            worldTransform;
        Vector3              velocity        = VEC3_ZERO;
        float                intensity       = 1.f;
        float                normalizedTime  = 0.f;
        std::string          payloadJson;
        uint32_t             depth           = 0u;
    };

    class IWorldSignalListener {
    public:
        IWorldSignalListener()          = default;
        virtual ~IWorldSignalListener() = default;

        using KeyType   = World *;
        using MutexType = void;

        virtual void OnWorldSignal(const WorldSignal &signal) = 0;
    };

    using WorldSignalEvent = Event<IWorldSignalListener>;

} // namespace sky
