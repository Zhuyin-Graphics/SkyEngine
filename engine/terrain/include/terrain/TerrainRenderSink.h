//
// Created on 2026/12/21.
//

#pragma once

#include <core/math/Vector4.h>
#include <core/util/Uuid.h>
#include <terrain/TerrainTypes.h>

#include <array>
#include <cstdint>
#include <memory>
#include <vector>

namespace sky::terrain {

    // Plain-data terrain surface & clipmap parameters consumed by render adaptors (no GPU types).
    struct TerrainMaterialConfig {
        // RGB = linear albedo tint, A = roughness.
        std::array<Vector4, 4> layerColors = {
            Vector4(0.20f, 0.38f, 0.14f, 0.85f), // Layer 0: lush valley grass
            Vector4(0.42f, 0.33f, 0.21f, 0.90f), // Layer 1: dirt / soil
            Vector4(0.38f, 0.36f, 0.34f, 0.92f), // Layer 2: granite cliff rock
            Vector4(0.90f, 0.93f, 0.96f, 0.65f), // Layer 3: alpine snow
        };
        float    skirtDepth         = 6.f;
        float    geomorphStart      = 0.65f;
        uint32_t clipmapLevels      = 6u;
        uint32_t clipmapBlockQuads  = 16u;
        uint32_t atlasSize          = 1024u;
        uint32_t maxUploadsPerFrame = 64u;
        bool     enableSkirts       = true;
        bool     enableGeomorph     = true;
        bool     preferGpuDriven    = true;
    };

    // Decoded plain-data height & optional RGBA8 splat payload for one resident (tile, LOD) entry.
    struct TerrainRenderTileLodData {
        TerrainTileCoord     coord;
        uint32_t             lod        = 0u;
        uint32_t             vertexSize = 0u;
        float                minHeight  = 0.f;
        float                maxHeight  = 0.f;
        std::vector<float>   heights;
        std::vector<uint8_t> splatRgba;
    };

    // Incremental render handoff snapshot published from TerrainSystem to a registered render sink.
    struct TerrainRenderSnapshot {
        Uuid                                  worldId;
        uint64_t                              revision = 0u;
        bool                                  resetAll = false;
        TerrainMeta                           meta;
        TerrainMaterialConfig                 material;
        std::vector<TerrainRenderTileLodData> addedOrUpdated;
        std::vector<TerrainTileLodRef>        removed;
    };

    // Render-agnostic cross-DLL sink interface registered by render modules via Interface<ITerrainRenderSink>.
    class ITerrainRenderSink {
    public:
        virtual ~ITerrainRenderSink() = default;

        virtual void Submit(std::shared_ptr<const TerrainRenderSnapshot> snapshot) = 0;
        virtual void RemoveWorld(const Uuid &worldId)                            = 0;
    };

} // namespace sky::terrain
