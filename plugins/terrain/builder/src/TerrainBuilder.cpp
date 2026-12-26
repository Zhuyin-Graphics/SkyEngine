//
// Created on 2026/09/22.
//

#include <builder/terrain/TerrainBuilder.h>

#include <terrain/TerrainAddress.h>
#include <terrain/TerrainAsset.h>
#include <terrain/TerrainAssetBuilder.h>
#include <terrain/TerrainComponentData.h>
#include <terrain/TerrainSource.h>
#include <terrain/TerrainTileKey.h>

#include <core/file/FileSystem.h>
#include <framework/asset/AssetManager.h>
#include <framework/serialization/BinaryArchive.h>
#include <framework/serialization/JsonArchive.h>
#include <framework/world/ComponentFactory.h>
#include <navigation/NaviGeometryProvider.h>

#include <cstring>
#include <unordered_set>
#include <vector>

namespace sky::builder {

    bool RegisterTerrainCookGeometry()
    {
        return ai::NaviCookGeometryRegistry::Get().Register(
            MakeComponentTypeId(terrain::kTerrainComponentName),
            [](const Any              &persistentData,
               const Transform        &,
               const AABB             &bounds,
               const ProductBundleKey &bundle,
               ai::INaviGeometrySink  &sink,
               std::string            &error) {
                const auto *comp = persistentData.GetAsConst<terrain::TerrainComponentData>();
                if (comp == nullptr || !comp->terrainAsset) {
                    return true;
                }

                auto                  *manager = AssetManager::Get();
                AssetProductInspection inspection;
                ProductStatus          status = manager->InspectProduct(comp->terrainAsset.GetId(), bundle, inspection);
                if (!status && !bundle.empty()) {
                    status = manager->InspectProduct(comp->terrainAsset.GetId(), {}, inspection);
                }
                if (!status || inspection.type != AssetTraits<terrain::TerrainAsset>::ASSET_TYPE || !inspection.payload || !inspection.bulkFile) {
                    error = "Failed to inspect cooked Terrain product for navmesh baking: " + status.Describe();
                    return false;
                }

                terrain::TerrainAssetData terrainData;
                {
                    BinaryInputArchive bin(*inspection.payload);
                    terrainData.Load(bin);
                    if (!bin.IsValid() || !terrainData.ValidateBulk(inspection.bulkSize)) {
                        error = "Cooked Terrain product failed v2 header or bulk validation";
                        return false;
                    }
                }

                const terrain::TerrainMeta &meta       = terrainData.meta;
                const uint32_t              vertexSize = meta.GetLodVertexSize(0);
                const uint32_t              sampleSize = meta.GetHeightSampleSize();
                if (!terrain::IsValidTerrainHeightFormat(meta.heightFormat) || vertexSize < 2u || sampleSize == 0u || meta.resolution <= 0.f) {
                    return true;
                }
                const uint32_t expectedVerts = vertexSize * vertexSize;
                const uint64_t expectedBytes = static_cast<uint64_t>(expectedVerts) * sampleSize;

                std::unordered_set<terrain::TerrainTileCoord, terrain::TerrainTileHash> holeTiles;
                for (const auto &info : terrainData.manifest) {
                    if (!info.hasData) {
                        holeTiles.insert(info.coord);
                    }
                }

                terrain::TerrainTileCoord minCoord;
                terrain::TerrainTileCoord maxCoord;
                terrain::TileRangeForBounds(meta, bounds, minCoord, maxCoord);

                std::vector<uint8_t>  rawHeight;
                std::vector<float>    heights;
                std::vector<Vector3>  vertices;
                std::vector<uint32_t> indices;

                for (const auto &tileSlice : terrainData.tileSlices) {
                    const auto &coord = tileSlice.coord;
                    if (coord.x < minCoord.x || coord.x > maxCoord.x || coord.y < minCoord.y || coord.y > maxCoord.y ||
                        holeTiles.count(coord) != 0) {
                        continue;
                    }
                    const auto *lod0 = tileSlice.GetLod(0);
                    if (lod0 == nullptr || lod0->height.size < expectedBytes) {
                        continue;
                    }
                    rawHeight.resize(static_cast<size_t>(lod0->height.size));
                    const auto readRes = inspection.bulkFile->ReadRange(
                        inspection.bulkOffset + lod0->height.offset, lod0->height.size, rawHeight.data());
                    if (!readRes || readRes.bytesRead != lod0->height.size) {
                        error = "Failed to read Terrain LOD0 height slice from product bulk";
                        return false;
                    }

                    heights.resize(expectedVerts);
                    for (uint32_t i = 0; i < expectedVerts; ++i) {
                        if (meta.heightFormat == terrain::TerrainHeightFormat::R16_UNORM) {
                            uint16_t raw = 0;
                            std::memcpy(&raw, rawHeight.data() + static_cast<size_t>(i) * sizeof(uint16_t), sizeof(uint16_t));
                            heights[i] = (static_cast<float>(raw) / 65535.f) * meta.heightScale + meta.heightOffset;
                        } else {
                            float raw = 0.f;
                            std::memcpy(&raw, rawHeight.data() + static_cast<size_t>(i) * sizeof(float), sizeof(float));
                            heights[i] = raw * meta.heightScale + meta.heightOffset;
                        }
                    }

                    const Vector3  origin = terrain::TileToWorld(meta, coord);
                    const float    res    = meta.resolution;
                    const uint32_t quads  = vertexSize - 1;
                    auto           sample = [&](uint32_t x, uint32_t z) { return heights[static_cast<size_t>(z) * vertexSize + x]; };

                    for (uint32_t iz = 0; iz < quads; ++iz) {
                        for (uint32_t ix = 0; ix < quads; ++ix) {
                            const float x0 = origin.x + static_cast<float>(ix) * res;
                            const float x1 = origin.x + static_cast<float>(ix + 1) * res;
                            const float z0 = origin.z + static_cast<float>(iz) * res;
                            const float z1 = origin.z + static_cast<float>(iz + 1) * res;
                            if (x1 < bounds.min.x || x0 > bounds.max.x || z1 < bounds.min.z || z0 > bounds.max.z) {
                                continue;
                            }
                            const uint32_t base = static_cast<uint32_t>(vertices.size());
                            vertices.emplace_back(x0, sample(ix, iz), z0);
                            vertices.emplace_back(x1, sample(ix + 1, iz), z0);
                            vertices.emplace_back(x0, sample(ix, iz + 1), z1);
                            vertices.emplace_back(x1, sample(ix + 1, iz + 1), z1);
                            indices.push_back(base + 0);
                            indices.push_back(base + 2);
                            indices.push_back(base + 1);
                            indices.push_back(base + 1);
                            indices.push_back(base + 2);
                            indices.push_back(base + 3);
                        }
                    }
                }

                if (!vertices.empty() && !indices.empty()) {
                    sink.AddTriangles(vertices.data(), static_cast<uint32_t>(vertices.size()), indices.data(),
                                      static_cast<uint32_t>(indices.size()));
                }
                return true;
            },
            [](const Any &persistentData, std::vector<Uuid> &outUpstreamProducts) {
                const auto *comp = persistentData.GetAsConst<terrain::TerrainComponentData>();
                if (comp != nullptr && comp->terrainAsset) {
                    outUpstreamProducts.push_back(comp->terrainAsset.GetId());
                }
            });
    }

    void UnregisterTerrainCookGeometry()
    {
        ai::NaviCookGeometryRegistry::Get().Unregister(MakeComponentTypeId(terrain::kTerrainComponentName));
    }

    std::string_view TerrainBuilder::QueryType(const std::string &ext) const
    {
        return AssetTraits<terrain::TerrainAsset>::ASSET_TYPE;
    }

    void TerrainBuilder::Request(const AssetBuildRequest &request, AssetBuildResult &result)
    {
        result.retCode = AssetBuildRetCode::FAILED;
        result.error.clear();
        if (!request.assetInfo || !request.file) {
            result.error = "Terrain cook requires an identified source file";
            return;
        }
        terrain::TerrainSourceData source;
        {
            auto archive = request.file->ReadAsArchive();
            if (!archive || !archive->IsOpen()) {
                result.error = "Failed to open terrain source archive";
                return;
            }
            JsonInputArchive json(*archive);
            if (!json.GetError().empty()) {
                result.error = "Malformed terrain JSON: " + json.GetError();
                return;
            }
            json.LoadValueObject(source);
            if (!json.GetError().empty()) {
                result.error = "Invalid terrain source data: " + json.GetError();
                return;
            }
        }

        std::string validationError;
        if (!terrain::ValidateTerrainSource(source, &validationError)) {
            result.error = validationError.empty() ? "Invalid terrain source parameters" : std::move(validationError);
            return;
        }

        terrain::TerrainAssetData data;
        if (!terrain::BuildTerrainAsset(source, data)) {
            result.error = "Failed to generate terrain tiles from source";
            return;
        }

        std::vector<uint8_t> bulk;
        if (!terrain::PackTerrainBulk(data, bulk)) {
            result.error = "Failed to pack terrain bulk slices";
            return;
        }

        const auto asset = CreateProduct<terrain::TerrainAsset>(request, result);
        if (!asset) {
            return;
        }
        asset->Data() = std::move(data);
        if (!bulk.empty()) {
            asset->AddBulk(bulk.data(), bulk.size());
        }
        FinishProduct(asset, request, result);
    }

} // namespace sky::builder
