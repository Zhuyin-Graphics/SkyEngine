//
// Created on 2026/12/21.
//

#pragma once

#include <core/math/Matrix4.h>
#include <core/math/Vector3.h>
#include <core/math/Vector4.h>
#include <terrain/TerrainTypes.h>

#include <array>
#include <cstdint>
#include <vector>

namespace sky::terrain {

    struct TerrainClipmapVertex {
        float gx        = 0.f;
        float gz        = 0.f;
        float skirtFlag = 0.f;
    };
    static_assert(sizeof(TerrainClipmapVertex) == 12u);

    struct TerrainClipmapMesh {
        uint32_t                          blockQuads = 16u;
        bool                              hasSkirts  = true;
        std::vector<TerrainClipmapVertex> vertices;
        std::vector<uint32_t>             indices;
    };

    // Matches 2 x float4 layout in gCandidateBlocks / gVisibleBlocks (32 bytes).
    struct alignas(16) GpuTerrainBlockInstance {
        Vector4 b0; // blockOriginX, blockOriginZ, blockStep, ringLevel
        Vector4 b1; // ringCenterX, ringCenterZ, ringHalfExtent, preferredLod
    };
    static_assert(sizeof(GpuTerrainBlockInstance) == 32u);

    struct TerrainFrustumPlanes {
        std::array<Vector4, 6> planes{};
    };

    // Builds the shared unit clipmap block mesh (blockQuads x blockQuads grid + optional 4-side skirts).
    TerrainClipmapMesh BuildTerrainClipmapBlockMesh(uint32_t blockQuads, bool includeSkirts);

    // Generates camera-centered snap-to-grid nested clipmap rings (8x8 blocks per level; L>0 cuts out inner L-1 footprint).
    std::vector<GpuTerrainBlockInstance>
    BuildTerrainClipmapBlocks(const TerrainMeta &meta, const Vector3 &cameraPos, uint32_t numLevels, uint32_t blockQuads);

    // Extracts 6 inward-facing normalized frustum planes for [0, 1] clip depth (standard or reverse depth).
    TerrainFrustumPlanes ExtractTerrainFrustumPlanes(const Matrix4 &viewProj);

    bool AabbIntersectsTerrainFrustum(const TerrainFrustumPlanes &frustum, const Vector3 &bMin, const Vector3 &bMax) noexcept;

} // namespace sky::terrain
