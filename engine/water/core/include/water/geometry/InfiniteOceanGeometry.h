//
// Created on 2026/12/17.
//

#pragma once

#include <algorithm>
#include <cmath>
#include <core/math/Matrix4.h>
#include <core/math/Vector2.h>
#include <cstdint>
#include <vector>
#include <water/geometry/IWaterGeometry.h>

namespace sky::water {
    struct InfiniteOceanMeshSettings {
        float    worldExtent       = 4096.f;
        uint32_t lodLevels         = 6;
        uint32_t patchSubdivisions = 16;
        float    lodSplitRatio     = 2.0f;
        bool     followCameraXZ    = true;
    };

    struct OceanQuadtreeNode {
        Vector2  centerXZ{};
        float    size              = 0.f;
        uint32_t depth             = 0;
        uint32_t lodLevel          = 0;
        uint8_t  edgeStitchMask    = 0; // bit 0: -X, bit 1: +X, bit 2: -Z, bit 3: +Z coarser neighbor
        uint8_t  finerNeighborMask = 0; // bit 0: -X, bit 1: +X, bit 2: -Z, bit 3: +Z finer neighbor
    };

    struct OceanOctreeNode {
        Vector3  center{};
        float    size              = 0.f;
        float    boundsMinY        = 0.f;
        float    boundsMaxY        = 0.f;
        uint32_t depth             = 0;
        uint32_t lodLevel          = 0;
        uint8_t  octantY           = 0; // 0: lower wave band, 1: upper wave band
        uint8_t  edgeStitchMask    = 0; // bit 0: -X, bit 1: +X, bit 2: -Z, bit 3: +Z coarser neighbor
        uint8_t  finerNeighborMask = 0; // bit 0: -X, bit 1: +X, bit 2: -Z, bit 3: +Z finer neighbor
    };

    struct OceanScreenSpaceLod {
        float    projScaleY       = 0.f;   // |projection[1][1]| * refHeight * 0.5f; <= 0 falls back to lodSplitRatio
        float    targetEdgePixels = 6.0f;  // desired triangle edge span in screen pixels
        uint32_t effectiveSubdiv  = 32u;   // total cells along a seed patch edge (e.g., 2x2 * 16x16 meshlets)
        float    minNodeSize      = 0.25f; // finest seed patch span in meters (0.25m -> 0.125m meshlets -> 0.78cm verts)
        float    maxSplitRatio    = 3.5f;  // upper cap prevents HiDPI viewports from blowing quadtree budgets
        float    splitExponent    = 0.76f; // power-law curve (<1 boosts near detail and coarsens far LOD faster)
        uint32_t maxActiveLeaves  = 256u;  // hard cap on active visible leaves emitted by the 3D octree
    };

    inline float ResolveOceanScreenSpaceSplitRatio(const OceanScreenSpaceLod &lod, float fallbackSplitRatio) noexcept
    {
        const float safeFallback = std::clamp(std::isfinite(fallbackSplitRatio) ? fallbackSplitRatio : 2.0f, 0.5f, 16.f);
        if (!std::isfinite(lod.projScaleY) || lod.projScaleY <= 1.f || !std::isfinite(lod.targetEdgePixels) ||
            lod.targetEdgePixels <= 0.25f || lod.effectiveSubdiv < 2u) {
            return safeFallback;
        }
        const float maxRatio = std::clamp(std::isfinite(lod.maxSplitRatio) ? lod.maxSplitRatio : 3.5f, 1.5f, 8.f);
        return std::clamp(lod.projScaleY / (static_cast<float>(lod.effectiveSubdiv) * lod.targetEdgePixels), 1.5f, maxRatio);
    }

    inline float ResolveOceanSplitScale(const OceanScreenSpaceLod &lod, float fallbackSplitRatio) noexcept
    {
        return ResolveOceanScreenSpaceSplitRatio(lod, fallbackSplitRatio) * 1.65f;
    }

    inline float ResolveOceanSplitDistance(float nodeSize, const OceanScreenSpaceLod &lod, float fallbackSplitRatio) noexcept
    {
        if (!std::isfinite(lod.projScaleY) || lod.projScaleY <= 1.f || !std::isfinite(lod.targetEdgePixels) ||
            lod.targetEdgePixels <= 0.25f || lod.effectiveSubdiv < 2u) {
            return nodeSize * ResolveOceanScreenSpaceSplitRatio(lod, fallbackSplitRatio);
        }
        const float exp = std::clamp(std::isfinite(lod.splitExponent) ? lod.splitExponent : 0.76f, 0.5f, 1.0f);
        return ResolveOceanSplitScale(lod, fallbackSplitRatio) * std::pow(std::max(nodeSize, 0.0625f), exp);
    }

    struct WaterUnitGridMesh {
        std::vector<WaterMeshVertex> vertices;
        std::vector<uint16_t>        indices;
    };

    // Builds a single reusable normalized [0,1]^2 grid (with integer cell coords in positionAndU.zw)
    // suitable for GPU instanced quadtree & planar water patches.
    WaterUnitGridMesh BuildWaterUnitGrid(uint32_t subdivX, uint32_t subdivZ);

    WaterStatus ValidateInfiniteOceanMeshSettings(const InfiniteOceanMeshSettings &value);

    class InfiniteOceanGeometry final : public IWaterGeometry {
    public:
        explicit InfiniteOceanGeometry(InfiniteOceanMeshSettings settings = {});
        WaterGeometryType GetType() const override
        {
            return WaterGeometryType::INFINITE_OCEAN_MESH;
        }
        WaterStatus                     Validate() const override;
        WaterMeshPatch                  GeneratePatch(const Vector3 &cameraPos,
                                                      const Vector3 &boundsMin,
                                                      const Vector3 &boundsMax) const override;
        WaterMeshPatch                  GeneratePatchForView(const Vector3 &cameraPos,
                                                             const Vector3 &boundsMin,
                                                             const Vector3 &boundsMax,
                                                             const Matrix4 *viewProj,
                                                             float          verticalPadding = 32.f) const;
        std::vector<OceanQuadtreeNode>  BuildQuadtreeNodes(const Vector3             &cameraPos,
                                                           const Vector3             &boundsMin,
                                                           const Vector3             &boundsMax,
                                                           const Matrix4             *viewProj        = nullptr,
                                                           float                      verticalPadding = 32.f) const;
        std::vector<OceanQuadtreeNode>  BuildQuadtreeNodes(const Vector3             &cameraPos,
                                                           const Vector3             &boundsMin,
                                                           const Vector3             &boundsMax,
                                                           const Matrix4             *viewProj,
                                                           float                      verticalPadding,
                                                           const OceanScreenSpaceLod *screenSpace) const;
        std::vector<OceanOctreeNode>    BuildOctreeNodes(const Vector3             &cameraPos,
                                                         const Vector3             &boundsMin,
                                                         const Vector3             &boundsMax,
                                                         const Matrix4             *viewProj        = nullptr,
                                                         float                      verticalPadding = 32.f,
                                                         const OceanScreenSpaceLod *screenSpace     = nullptr) const;
        WaterGeometryRenderDesc         DescribeRender(const Vector3 &boundsMin,
                                                       const Vector3 &boundsMax,
                                                       float          elevation) const override;
        std::unique_ptr<IWaterGeometry> Clone() const override;
        const InfiniteOceanMeshSettings &GetSettings() const
        {
            return settings;
        }
        void SetSettings(const InfiniteOceanMeshSettings &value)
        {
            settings = value;
        }

    private:
        InfiniteOceanMeshSettings settings;
    };
} // namespace sky::water
