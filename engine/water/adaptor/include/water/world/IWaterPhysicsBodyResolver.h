//
// Created on 2026/12/23.
//

#pragma once

#include <physics/PhysicsObjectId.h>

namespace sky {
    class Actor;
} // namespace sky

namespace sky::water {
    struct WaterPhysicsBodyBinding {
        phy::PhysicsObjectId objectId = phy::INVALID_PHYSICS_OBJECT_ID;
        float                mass     = 0.f;
        bool                 dynamic  = false;
    };

    // Plugin-agnostic hook registered by a physics backend bridge (e.g., JoltWater).
    class IWaterPhysicsBodyResolver {
    public:
        virtual ~IWaterPhysicsBodyResolver()                                                  = default;
        virtual bool ResolveActorBody(const Actor &actor, WaterPhysicsBodyBinding &out) const = 0;
    };
} // namespace sky::water
