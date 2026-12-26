//
// Created on 2026/12/23.
//

#pragma once

#include <core/util/Uuid.h>
#include <framework/asset/AssetRef.h>
#include <terrain/TerrainAsset.h>
#include <terrain/TerrainTypes.h>

#include <cstdint>
#include <string_view>

namespace sky {
    class SerializationContext;
} // namespace sky

namespace sky::terrain {

    inline constexpr std::string_view kTerrainComponentName = "TerrainComponent";

    // Logic-only terrain component data: layout metadata, asset/source references, streaming and generation parameters.
    struct TerrainComponentData {
        uint32_t tileSize     = 64;
        float    resolution   = 1.f;
        uint32_t heightFormat = 0;
        float    heightScale  = 256.f;
        float    heightOffset = 0.f;
        uint32_t tileCountX   = 0;
        uint32_t tileCountY   = 0;
        uint32_t layerCount   = 0;
        uint32_t lodCount     = 1;
        float    originX      = 0.f;
        float    originY      = 0.f;
        float    originZ      = 0.f;

        AssetRef<TerrainAsset>           terrainAsset;
        TaggedAssetRef<"AuroraMaterial"> material;

        float    loadRadius   = 128.f;
        float    unloadRadius = 192.f;
        uint32_t loadBudget   = 8;

        uint32_t generateSeed      = 0;
        uint32_t generationEnabled = 0;

        TerrainMeta ToMeta() const;

        static void Reflect(SerializationContext *context);
    };

    void RegisterTerrainMetadata(SerializationContext *context);

} // namespace sky::terrain
