//
// Created on 2026/12/22.
//

#pragma once

#include <core/math/Matrix4.h>
#include <core/math/Vector3.h>
#include <core/math/Vector4.h>

#include <array>
#include <cstdint>
#include <vector>

namespace sky::vegetation {

    struct VegetationVertex {
        Vector3 position;
        Vector3 normal;
        Vector4 uvMeta; // x = u [0..1], y = tipWeight [0..1], z = bladeVar [0..1], w = isBillboard (0/1)
    };

    struct VegetationMeshData {
        std::vector<VegetationVertex> vertices;
        std::vector<uint32_t>         indices;
    };

    struct VegetationFrustumPlanes {
        std::array<Vector4, 6> planes{};
    };

    // Builds a 5-blade curved 3D foliage tuft mesh for the near instanced tier (root at y=0, tip at y=1).
    VegetationMeshData BuildNearFoliageTuftMesh();

    // Builds a lightweight 2-quad crossed billboard patch mesh for the far merged/billboard tier.
    VegetationMeshData BuildFarBillboardPatchMesh();

    // Extracts 6 normalized clip-space frustum planes (Vulkan/DX12/Metal [0, 1] clip Z, forward and reverse depth).
    VegetationFrustumPlanes ExtractVegetationFrustumPlanes(const Matrix4 &viewProj) noexcept;

    bool AabbIntersectsVegetationFrustum(const VegetationFrustumPlanes &frustum, const Vector3 &bMin, const Vector3 &bMax) noexcept;

} // namespace sky::vegetation
