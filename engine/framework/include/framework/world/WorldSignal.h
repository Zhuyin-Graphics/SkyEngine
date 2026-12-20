//
// Created on 2026/12/19.
//

#pragma once

#include <core/event/Event.h>
#include <core/math/Quaternion.h>
#include <core/math/Transform.h>
#include <core/math/Vector3.h>
#include <core/name/Name.h>
#include <core/util/Uuid.h>
#include <framework/serialization/Any.h>

#include <cstdint>
#include <string>
#include <utility>
#include <variant>
#include <vector>

namespace sky {

    class World;

    inline constexpr uint32_t MAX_WORLD_SIGNAL_DEPTH = 4u;

    // Cross-DLL value-type attribute carried by WorldSignal without requiring reflection setup.
    using WorldSignalValue = std::variant<bool, int64_t, float, Vector3, Quaternion, Transform, Uuid, Name, std::string>;

    struct WorldSignalParam {
        Name             key;
        WorldSignalValue value;
    };

    // Minimal, domain-neutral world-scoped event envelope.
    // Subsystems attach open-ended Name-keyed params and/or a typed Any payload without specializing Framework.
    struct WorldSignal {
        World                        *world = nullptr;
        Uuid                          actor;
        Name                          source;
        Name                          name;
        uint32_t                      depth = 0u;
        std::vector<WorldSignalParam> params;
        Any                           payload;

        WorldSignal &Set(Name key, WorldSignalValue value)
        {
            for (auto &entry : params) {
                if (entry.key == key) {
                    entry.value = std::move(value);
                    return *this;
                }
            }
            params.push_back(WorldSignalParam{key, std::move(value)});
            return *this;
        }

        template <typename T>
        const T *Find(Name key) const noexcept
        {
            for (const auto &entry : params) {
                if (entry.key == key) {
                    return std::get_if<T>(&entry.value);
                }
            }
            return nullptr;
        }

        template <typename T>
        T Get(Name key, T fallback = {}) const
        {
            const T *found = Find<T>(key);
            return found ? *found : fallback;
        }

        bool Has(Name key) const noexcept
        {
            for (const auto &entry : params) {
                if (entry.key == key) {
                    return true;
                }
            }
            return false;
        }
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
