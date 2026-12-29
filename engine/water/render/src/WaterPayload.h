//
// Created on 2026/12/17.
//

#pragma once

#include <array>
#include <cstdint>
#include <limits>
#include <water/render/WaterRenderFeature.h>

namespace sky::water {
    struct WaterPayload {
        static constexpr uint32_t VERSION           = 6;
        static constexpr size_t   MAX_PAYLOAD_BYTES = 16u * 1024u * 1024u;

        uint32_t version           = VERSION;
        uint32_t enabled           = 1;
        uint32_t drawCount         = 0;
        uint32_t hasSource         = 0;
        uint32_t synchronizedClock = 0;

        std::array<WaterRenderBodyDraw, WaterStateLimits::MAX_RENDER_WATER_BODIES> draws{};
        std::array<uint32_t, WaterStateLimits::MAX_RENDER_WATER_BODIES>            flowResourceIndices{};
        std::array<uint64_t, WaterStateLimits::MAX_RENDER_WATER_BODIES>            customMeshKeys{};
        std::array<WaterMeshPatch, WaterStateLimits::MAX_RENDER_WATER_BODIES>      customMeshes{};

        WaterShadingSettings compositeShading;
        Vector3              wind{};
        double               wavePhaseSeconds = 0.0;
        WaterStamp           source;

        WaterPayload()
        {
            flowResourceIndices.fill(std::numeric_limits<uint32_t>::max());
        }
    };

    struct WaterPayloadGeometryEntry {
        uint64_t          customMeshKey       = 0;
        bool              hasInlineCustomMesh = false;
        WaterGeometryType type                = WaterGeometryType::SIMPLE_MESH;
        uint32_t          subdivX             = 1;
        uint32_t          subdivZ             = 1;
        bool              followCamera        = false;
        Vector3           centerOffset{};
        float             extentX             = 0.f;
        float             extentZ             = 0.f;
        float             elevation           = 0.f;
    };

    struct WaterPayloadGeometrySummary {
        bool                                                                              enabled   = false;
        uint32_t                                                                          drawCount = 0;
        std::array<WaterPayloadGeometryEntry, WaterStateLimits::MAX_RENDER_WATER_BODIES>  entries{};
    };

    std::variant<aurora::RendererError, WaterPayload>                DecodeWaterPayload(const aurora::FrameExtensionPayload &);
    std::variant<aurora::RendererError, WaterPayloadGeometrySummary> InspectWaterPayloadGeometry(const aurora::FrameExtensionPayload &);
} // namespace sky::water
