//
// Created on 2026/09/22.
//

#include <terrain/TerrainAsset.h>

#include <framework/asset/AssetBulkCodec.h>
#include <framework/asset/AssetManager.h>
#include <framework/serialization/BinaryArchive.h>
#include <framework/serialization/SerializationContext.h>

namespace sky::terrain {

    namespace {
        constexpr uint32_t MAX_TERRAIN_MANIFEST     = 65536;
        constexpr uint32_t MAX_TERRAIN_TILES        = 65536;
        constexpr uint32_t MAX_TERRAIN_LODS         = 16;
        constexpr uint32_t MAX_TERRAIN_SPLATS       = 64;
        constexpr uint64_t MIN_MANIFEST_ENTRY_BYTES = sizeof(int32_t) * 2 + sizeof(float) * 8 + sizeof(uint32_t) + sizeof(uint8_t);
        constexpr uint64_t MIN_TILE_SLICE_BYTES     = sizeof(int32_t) * 2 + sizeof(uint32_t);
        constexpr uint64_t MIN_LOD_SLICE_BYTES      = sizeof(uint64_t) * 2 + sizeof(uint32_t);
        constexpr uint64_t SPLAT_SLICE_BYTES        = sizeof(uint64_t) * 2;
    } // namespace

    bool TerrainAssetData::ValidateBulk(uint64_t bulkSize) const
    {
        if (tileSlices.size() > MAX_TERRAIN_TILES) {
            return false;
        }
        for (const auto &tile : tileSlices) {
            if (tile.lods.size() > MAX_TERRAIN_LODS) {
                return false;
            }
            for (const auto &lod : tile.lods) {
                if (!BulkSliceFits(lod.height.offset, lod.height.size, bulkSize) || lod.splats.size() > MAX_TERRAIN_SPLATS) {
                    return false;
                }
                for (const auto &splat : lod.splats) {
                    if (!BulkSliceFits(splat.offset, splat.size, bulkSize)) {
                        return false;
                    }
                }
            }
        }
        return true;
    }

    bool PackTerrainBulk(TerrainAssetData &data, std::vector<uint8_t> &outBulk)
    {
        outBulk.clear();
        data.tileSlices.clear();
        if (data.tiles.size() > MAX_TERRAIN_TILES) {
            return false;
        }

        auto appendSlice = [&outBulk](const std::vector<uint8_t> &bytes, TerrainBulkSlice &outSlice) -> bool {
            return AppendBulkBytes(outBulk, bytes, outSlice.offset, outSlice.size);
        };

        data.tileSlices.reserve(data.tiles.size());
        for (const auto &tile : data.tiles) {
            if (tile.lods.size() > MAX_TERRAIN_LODS) {
                outBulk.clear();
                data.tileSlices.clear();
                return false;
            }
            TerrainTileBulkDesc tileDesc;
            tileDesc.coord = tile.coord;
            tileDesc.lods.reserve(tile.lods.size());
            for (const auto &lod : tile.lods) {
                if (lod.splat.size() > MAX_TERRAIN_SPLATS) {
                    outBulk.clear();
                    data.tileSlices.clear();
                    return false;
                }
                TerrainLodBulkDesc lodDesc;
                if (!appendSlice(lod.height, lodDesc.height)) {
                    outBulk.clear();
                    data.tileSlices.clear();
                    return false;
                }
                lodDesc.splats.reserve(lod.splat.size());
                for (const auto &splat : lod.splat) {
                    TerrainBulkSlice splatSlice;
                    if (!appendSlice(splat, splatSlice)) {
                        outBulk.clear();
                        data.tileSlices.clear();
                        return false;
                    }
                    lodDesc.splats.push_back(splatSlice);
                }
                tileDesc.lods.push_back(std::move(lodDesc));
            }
            data.tileSlices.push_back(std::move(tileDesc));
        }

        data.tiles.clear();
        data.version = TerrainAssetData::CURRENT_VERSION;
        return data.ValidateBulk(outBulk.size());
    }

    bool ReadTerrainTileLodFromBulk(const AssetBase &asset, const TerrainTileBulkDesc &tileDesc, uint32_t lod, TerrainLodPayload &outPayload)
    {
        const TerrainLodBulkDesc *lodDesc = tileDesc.GetLod(lod);
        if (lodDesc == nullptr) {
            return false;
        }

        TerrainLodPayload decoded;
        if (!ReadBulkExact(asset, lodDesc->height.offset, lodDesc->height.size, decoded.height)) {
            return false;
        }

        decoded.splat.reserve(lodDesc->splats.size());
        for (const auto &splatSlice : lodDesc->splats) {
            std::vector<uint8_t> splatBytes;
            if (!ReadBulkExact(asset, splatSlice.offset, splatSlice.size, splatBytes)) {
                return false;
            }
            decoded.splat.push_back(std::move(splatBytes));
        }

        outPayload = std::move(decoded);
        return true;
    }

    void TerrainAssetData::Save(BinaryOutputArchive &archive) const
    {
        if (version != CURRENT_VERSION || !IsValidTerrainHeightFormat(meta.heightFormat) ||
            manifest.size() > MAX_TERRAIN_MANIFEST || tileSlices.size() > MAX_TERRAIN_TILES) {
            archive.Invalidate();
            return;
        }
        archive.SaveValue(version);

        archive.SaveValue(meta.tileSize);
        archive.SaveValue(meta.resolution);
        archive.SaveValue(meta.heightFormat);
        archive.SaveValue(meta.heightScale);
        archive.SaveValue(meta.heightOffset);
        archive.SaveValue(meta.tileCountX);
        archive.SaveValue(meta.tileCountY);
        archive.SaveValue(meta.layerCount);
        archive.SaveValue(meta.lodCount);
        SaveVec3(archive, meta.origin);

        archive.SaveValue(static_cast<uint32_t>(manifest.size()));
        for (const auto &info : manifest) {
            archive.SaveValue(info.coord.x);
            archive.SaveValue(info.coord.y);
            SaveVec3(archive, info.bounds.min);
            SaveVec3(archive, info.bounds.max);
            archive.SaveValue(info.minHeight);
            archive.SaveValue(info.maxHeight);
            archive.SaveValue(info.lodCount);
            archive.SaveValue(static_cast<uint8_t>(info.hasData ? 1u : 0u));
        }

        archive.SaveValue(static_cast<uint32_t>(tileSlices.size()));
        for (const auto &tile : tileSlices) {
            if (tile.lods.size() > MAX_TERRAIN_LODS) {
                archive.Invalidate();
                return;
            }
            archive.SaveValue(tile.coord.x);
            archive.SaveValue(tile.coord.y);
            archive.SaveValue(static_cast<uint32_t>(tile.lods.size()));
            for (const auto &lod : tile.lods) {
                if (lod.splats.size() > MAX_TERRAIN_SPLATS) {
                    archive.Invalidate();
                    return;
                }
                archive.SaveValue(lod.height.offset);
                archive.SaveValue(lod.height.size);
                archive.SaveValue(static_cast<uint32_t>(lod.splats.size()));
                for (const auto &splat : lod.splats) {
                    archive.SaveValue(splat.offset);
                    archive.SaveValue(splat.size);
                }
            }
        }
    }

    void TerrainAssetData::Load(BinaryInputArchive &archive)
    {
        TerrainAssetData candidate;
        archive.LoadValue(candidate.version);
        if (!archive.IsValid() || candidate.version != CURRENT_VERSION) {
            archive.Invalidate();
            return;
        }

        uint8_t heightFormatValue = 0;
        archive.LoadValue(candidate.meta.tileSize);
        archive.LoadValue(candidate.meta.resolution);
        archive.LoadValue(heightFormatValue);
        archive.LoadValue(candidate.meta.heightScale);
        archive.LoadValue(candidate.meta.heightOffset);
        archive.LoadValue(candidate.meta.tileCountX);
        archive.LoadValue(candidate.meta.tileCountY);
        archive.LoadValue(candidate.meta.layerCount);
        archive.LoadValue(candidate.meta.lodCount);
        LoadVec3(archive, candidate.meta.origin);
        if (!archive.IsValid() || !TryParseTerrainHeightFormat(heightFormatValue, candidate.meta.heightFormat)) {
            archive.Invalidate();
            return;
        }

        uint32_t manifestCount = 0;
        if (!archive.LoadCheckedCount(manifestCount, MAX_TERRAIN_MANIFEST, MIN_MANIFEST_ENTRY_BYTES)) {
            return;
        }
        candidate.manifest.resize(manifestCount);
        for (auto &info : candidate.manifest) {
            uint8_t hasDataByte = 0;
            archive.LoadValue(info.coord.x);
            archive.LoadValue(info.coord.y);
            LoadVec3(archive, info.bounds.min);
            LoadVec3(archive, info.bounds.max);
            archive.LoadValue(info.minHeight);
            archive.LoadValue(info.maxHeight);
            archive.LoadValue(info.lodCount);
            archive.LoadValue(hasDataByte);
            if (!archive.IsValid() || hasDataByte > 1u) {
                archive.Invalidate();
                return;
            }
            info.hasData = (hasDataByte != 0u);
        }

        uint32_t tileCount = 0;
        if (!archive.LoadCheckedCount(tileCount, MAX_TERRAIN_TILES, MIN_TILE_SLICE_BYTES)) {
            return;
        }
        candidate.tileSlices.resize(tileCount);
        for (auto &tile : candidate.tileSlices) {
            archive.LoadValue(tile.coord.x);
            archive.LoadValue(tile.coord.y);
            uint32_t lodCount = 0;
            if (!archive.LoadCheckedCount(lodCount, MAX_TERRAIN_LODS, MIN_LOD_SLICE_BYTES)) {
                return;
            }
            tile.lods.resize(lodCount);
            for (auto &lod : tile.lods) {
                archive.LoadValue(lod.height.offset);
                archive.LoadValue(lod.height.size);
                uint32_t splatCount = 0;
                if (!archive.LoadCheckedCount(splatCount, MAX_TERRAIN_SPLATS, SPLAT_SLICE_BYTES)) {
                    return;
                }
                lod.splats.resize(splatCount);
                for (auto &splat : lod.splats) {
                    archive.LoadValue(splat.offset);
                    archive.LoadValue(splat.size);
                    if (!archive.IsValid()) {
                        return;
                    }
                }
            }
        }
        if (!archive.IsValid()) {
            return;
        }
        *this = std::move(candidate);
    }

    void TerrainAssetData::Reflect(SerializationContext *context)
    {
        context->Register<TerrainAssetData>("TerrainAssetData")
            .BinLoad<&TerrainAssetData::Load>()
            .BinSave<&TerrainAssetData::Save>();
    }

    void RegisterTerrainAssetType()
    {
        TerrainAssetData::Reflect(SerializationContext::Get());
        AssetManager::Get()->RegisterAssetHandler<TerrainAsset>();
    }

} // namespace sky::terrain
