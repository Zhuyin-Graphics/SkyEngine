//
// Created on 2026/12/23.
//

#pragma once

#include <physics/IPhysicsSystem.h>
#include <physics/PhysicsShapes.h>

#include <vector>

namespace sky::phy {

    // Pure geometry tessellation from ShapeDesc to world-referenced CollisionMeshInstance entries.
    void CollectShapeCollisionMeshes(const ShapeDesc &shape, const Transform &actorTransform, std::vector<CollisionMeshInstance> &out);

} // namespace sky::phy
