//
// Created on 2026/12/23.
//

#pragma once

#include <core/environment/Singleton.h>
#include <water/world/IWaterPhysicsBodyResolver.h>

namespace sky::phy {
    // Exposes PhysicsBodyComponent handles to Water.Adaptor without reversing plugin dependencies.
    class JoltWaterBodyResolver final : public Singleton<JoltWaterBodyResolver>,
                                        public water::IWaterPhysicsBodyResolver {
        friend class Singleton<JoltWaterBodyResolver>;

    public:
        bool ResolveActorBody(const Actor &actor, water::WaterPhysicsBodyBinding &out) const override;
    };

    bool RegisterJoltWaterBridge();
    void UnregisterJoltWaterBridge();
} // namespace sky::phy
