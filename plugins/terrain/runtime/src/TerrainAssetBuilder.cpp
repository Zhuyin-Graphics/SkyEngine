//
// Created on 2026/09/22.
//

#include <terrain/TerrainAssetBuilder.h>

#include <terrain/TerrainAddress.h>
#include <terrain/TerrainGenerator.h>

#include <algorithm>
#include <cfloat>
#include <cmath>
#include <cstring>
#include <limits>

namespace sky::terrain {

    namespace {

        void ComputeMinMax(const TerrainMeta &meta, const TerrainLodPayload &lod, float &minHeight, float &maxHeight)
        {
            minHeight = FLT_MAX;
            maxHeight = -FLT_MAX;

            const uint32_t count = meta.GetTileVertexCount();
            if (meta.heightFormat == TerrainHeightFormat::R32_SFLOAT) {
                for (uint32_t i = 0; i < count; ++i) {
                    float sample = 0.f;
                    std::memcpy(&sample, lod.height.data() + static_cast<size_t>(i) * sizeof(float), sizeof(float));
                    minHeight = std::min(minHeight, sample);
                    maxHeight = std::max(maxHeight, sample);
                }
            } else {
                for (uint32_t i = 0; i < count; ++i) {
                    uint16_t raw = 0u;
                    std::memcpy(&raw, lod.height.data() + static_cast<size_t>(i) * sizeof(uint16_t), sizeof(uint16_t));
                    const float h = (static_cast<float>(raw) / 65535.f) * meta.heightScale + meta.heightOffset;
                    minHeight     = std::min(minHeight, h);
                    maxHeight     = std::max(maxHeight, h);
                }
            }
        }

    } // namespace

    bool BuildTerrainAsset(const TerrainSourceData &source, TerrainAssetData &out)
    {
        TerrainMeta           meta;
        TerrainGenerateConfig config;
        if (!ToGenerateConfig(source, meta, config)) {
            return false;
        }

        TerrainAssetData candidate;
        candidate.meta = meta;

        const float tileWorld = meta.GetTileWorldSize();

        for (uint32_t y = 0; y < source.tileCountY; ++y) {
            for (uint32_t x = 0; x < source.tileCountX; ++x) {
                const TerrainTileCoord coord{
                    source.tileStartX + static_cast<int32_t>(x),
                    source.tileStartY + static_cast<int32_t>(y)
                };

                auto payload = GenerateTerrainTile(config, meta, coord);

                float minHeight = 0.f;
                float maxHeight = 0.f;
                ComputeMinMax(meta, payload.lods[0], minHeight, maxHeight);

                TerrainTileInfo info;
                info.coord     = coord;
                info.lodCount  = config.lodCount;
                info.minHeight = minHeight;
                info.maxHeight = maxHeight;

                const Vector3 origin = TileToWorld(meta, coord);
                info.bounds = AABB(
                    Vector3(origin.x, minHeight, origin.z),
                    Vector3(origin.x + tileWorld, maxHeight, origin.z + tileWorld));

                candidate.tiles.push_back(std::move(payload));
                candidate.manifest.push_back(info);
            }
        }

        out = std::move(candidate);
        return true;
    }

} // namespace sky::terrain
