//
// Created on 2026/12/22.
//

#pragma once

#include <core/math/Vector4.h>
#include <core/shapes/AABB.h>
#include <vegetation/VegetationRenderAdaptor.h>
#include <vegetation/adaptor/VegetationGeometry.h>

#include <cstdint>
#include <map>
#include <utility>
#include <vector>

namespace sky::vegetation {

    // GPU-packed vegetation instance (32 bytes = 2 x float4, matching VegetationCull.slang and VegetationFoliage.slang).
    struct alignas(16) GpuVegetationInstance {
        Vector4 inst0; // xyz = worldPos, w = scale
        Vector4 inst1; // x = yawRad, y = speciesIndex, z = densityScale / fadeAlpha, w = seedHash01
    };
    static_assert(sizeof(GpuVegetationInstance) == 32u);

    struct VegetationResidentCell {
        int32_t                            cellX        = 0;
        int32_t                            cellY        = 0;
        AABB                               bounds;
        float                              densityScale = 1.f;
        std::vector<GpuVegetationInstance> instances;
    };

    struct VegetationCellCullResult {
        uint32_t                           totalCells        = 0u;
        uint32_t                           visibleCells      = 0u;
        uint32_t                           culledCells       = 0u;
        uint32_t                           skippedEmptyCells = 0u;
        std::vector<GpuVegetationInstance> candidates;
    };

    // Pure-CPU vegetation cell store, conservative cell frustum+distance culler, and CPU-fallback instance culler.
    class VegetationCellManager {
    public:
        void UpsertCell(const VegetationRenderCell &cell);
        bool RemoveCell(int32_t cellX, int32_t cellY);
        void Clear();

        bool     HasCell(int32_t cellX, int32_t cellY) const;
        uint32_t GetResidentCellCount() const noexcept { return static_cast<uint32_t>(cells.size()); }
        uint32_t GetResidentInstanceCount() const noexcept { return totalInstanceCount; }

        // Cell-level conservative frustum + distance cull (bounds inflated by maxVegetationHeight); skips empty cells.
        void GatherVisibleCellCandidates(const VegetationFrustumPlanes &frustum,
                                         const Vector3                 &cameraPos,
                                         const VegetationRenderConfig  &config,
                                         VegetationCellCullResult      &out) const;

        // Gather near-tier shadow casters by distance only (no camera-frustum cull so off-screen foliage casts shadows).
        void GatherShadowCandidates(const Vector3                &cameraPos,
                                    const VegetationRenderConfig &config,
                                    std::vector<GpuVegetationInstance> &out) const;

        // CPU fallback mirror of VegetationCull.slang: per-instance frustum cull, density LOD thinning, and near/far tier split.
        static void CullInstancesCpu(const std::vector<GpuVegetationInstance> &candidates,
                                     const VegetationFrustumPlanes            &frustum,
                                     const Vector3                            &cameraPos,
                                     const VegetationRenderConfig             &config,
                                     std::vector<GpuVegetationInstance>       &outNear,
                                     std::vector<GpuVegetationInstance>       &outFar);

        static float ComputeInstanceHash01(const VegetationInstance &inst) noexcept;

    private:
        using CellKey = std::pair<int32_t, int32_t>;
        std::map<CellKey, VegetationResidentCell> cells;
        uint32_t                                  totalInstanceCount = 0u;
    };

} // namespace sky::vegetation
