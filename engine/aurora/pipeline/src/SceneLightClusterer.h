//
// Created on 2026/12/15.
//

#pragma once

#include "SceneLightingPass.h"
#include <aurora/renderer/PreparedFrameTypes.h>
#include <core/math/Vector4.h>
#include <cstdint>
#include <string>
#include <vector>

namespace sky::aurora {
    struct ClusteredLightGridConfig {
        uint32_t gridX = 16;
        uint32_t gridY = 8;
        uint32_t gridZ = 24;
        float    zNear = 0.25f;
        float    zFar  = 2000.f;
    };

    struct ClusteredLightBuffers {
        // 4 float4s per light: [position+range, direction+kind, color+intensity, cone+physicalScale].
        std::vector<Vector4> lights;
        // First (gridX * gridY * gridZ) entries are (offset, count, 0, 0); followed by packed light index quads.
        std::vector<Vector4> clusters;
        uint32_t             directionalCount = 0;
        uint32_t             totalLights      = 0;
        uint32_t             shadowLightIndex = 0; // 1-based index into lights buffer, 0 = none
        RenderLightDesc      shadowLight{};
    };

    // Reusable flat scratch buffers eliminating per-cluster heap allocations across views and frames.
    struct ClusteredLightScratch {
        struct PackedLight {
            Vector4         position;
            Vector4         direction;
            Vector4         color;
            Vector4         cone;
            bool            isDirectional = false;
            bool            castShadow    = false;
            Vector3         worldPos;
            float           range = 0.f;
            RenderLightDesc sourceDesc{};
        };
        struct LightBinSpan {
            uint32_t lightIndex = 0;
            int32_t  x0         = 0;
            int32_t  x1         = 0;
            int32_t  y0         = 0;
            int32_t  y1         = 0;
            int32_t  z0         = 0;
            int32_t  z1         = 0;
        };

        std::vector<PackedLight>  directional;
        std::vector<PackedLight>  punctual;
        std::vector<PackedLight>  ordered;
        std::vector<LightBinSpan> spans;
        std::vector<uint32_t>     counts;
        std::vector<uint32_t>     offsets;
        std::vector<uint32_t>     cursors;
        std::vector<uint32_t>     flatIndices;
    };

    // Derives near/far cluster depth bounds from a view's projection matrix with safe clamps.
    ClusteredLightGridConfig DeriveClusteredLightGridConfig(const ViewDesc &viewDesc) noexcept;

    // Packs arbitrary scene lights into a clustered forward grid (directional lights first, punctual lights binned by 3D frustum cluster).
    bool BuildLightClusters(const PreparedViewData         &view,
                            const ClusteredLightGridConfig &config,
                            ClusteredLightBuffers          &out,
                            shared::SceneLightingParams    &params,
                            std::string                    &error,
                            ClusteredLightScratch          *scratch                  = nullptr,
                            const Matrix4                  *clipViewProjection       = nullptr,
                            bool                            hasExternalShadowCasters = false);
} // namespace sky::aurora
