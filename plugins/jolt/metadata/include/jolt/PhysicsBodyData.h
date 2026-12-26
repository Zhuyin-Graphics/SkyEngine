//
// Created on 2026/12/23.
//

#pragma once

#include <framework/asset/AssetRef.h>
#include <framework/world/Component.h>
#include <physics/PhysicsBody.h>

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace sky::phy {

    inline constexpr std::string_view kPhysicsBodyComponentName = "PhysicsBodyComponent";

    enum class PhysicsShapeSource : uint8_t {
        Inline = 0,
        Asset,
        END
    };

    struct PhysicsBodyData {
        float    mass = 1.f;
        BodyKind kind = BodyKind::Static;

        bool enableCCD      = false;
        bool gravityEnabled = true;
        bool allowSleep     = true;
        bool isTrigger      = false;

        ShapeDesc                          shape;
        CollisionFilter                    filter;
        PhysicsShapeSource                 shapeSource = PhysicsShapeSource::Inline;
        TaggedAssetRef<"PhysicsCollision"> collisionAsset;
        TaggedAssetRef<"PhysicsMaterial">  materialAsset;
        float                              linearDamping  = 0;
        float                              angularDamping = 0;
    };

    bool ValidatePhysicsBodyData(const PhysicsBodyData &candidate, std::string &error);

} // namespace sky::phy
