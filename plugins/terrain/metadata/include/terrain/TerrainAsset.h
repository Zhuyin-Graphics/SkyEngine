//
// Created on 2026/09/22.
//

#pragma once

#include <terrain/TerrainTypes.h>

#include <core/template/ReferenceObject.h>
#include <framework/asset/Asset.h>

#include <cstdint>
#include <memory>
#include <vector>

namespace sky {
    class BinaryInputArchive;
    class BinaryOutputArchive;
    class SerializationContext;
} // namespace sky

namespace sky::terrain {

    // One LOD of a tile: height samples in the declared format plus RGBA8 splat tiles (near LODs only).
    struct TerrainLodPayload {
        std::vector<uint8_t>              height;
        std::vector<std::vector<uint8_t>> splat;
    };

    // Per-tile payload holding the LOD chain; lods[0] is the highest detail.
    struct TerrainTilePayload {
        TerrainTileCoord               coord;
        std::vector<TerrainLodPayload> lods;

        const TerrainLodPayload *GetLod(uint32_t lod) const
        {
            return lod < lods.size() ? &lods[lod] : nullptr;
        }
        uint32_t GetLodCount() const { return static_cast<uint32_t>(lods.size()); }
    };

    // Byte range inside the SPRD product bulk section for a single height or splat plane.
    struct TerrainBulkSlice {
        uint64_t offset = 0;
        uint64_t size   = 0;
    };

    // Per-LOD bulk slice descriptors stored in the compact v2 header.
    struct TerrainLodBulkDesc {
        TerrainBulkSlice              height;
        std::vector<TerrainBulkSlice> splats;
    };

    // Per-tile bulk slice descriptors; lods[0] is the highest detail.
    struct TerrainTileBulkDesc {
        TerrainTileCoord                coord;
        std::vector<TerrainLodBulkDesc> lods;

        const TerrainLodBulkDesc *GetLod(uint32_t lod) const
        {
            return lod < lods.size() ? &lods[lod] : nullptr;
        }
        uint32_t GetLodCount() const { return static_cast<uint32_t>(lods.size()); }
    };

    // Backend-agnostic terrain asset header: layout metadata, tile manifest, and per-tile LOD bulk slices.
    struct TerrainAssetData {
        static constexpr uint32_t CURRENT_VERSION = 2;

        uint32_t                         version = CURRENT_VERSION;
        TerrainMeta                      meta;
        TerrainTileManifest              manifest;
        std::vector<TerrainTileBulkDesc> tileSlices;
        // Transient in-memory tile payloads used during offline/procedural generation; not serialized in v2 headers.
        std::vector<TerrainTilePayload>  tiles;

        bool ValidateBulk(uint64_t bulkSize) const;

        void Save(BinaryOutputArchive &archive) const;
        void Load(BinaryInputArchive &archive);

        static void Reflect(SerializationContext *context);
    };

    // Packs in-memory tile payloads into a contiguous bulk buffer, populates tileSlices, and clears tiles.
    bool PackTerrainBulk(TerrainAssetData &data, std::vector<uint8_t> &outBulk);

    // Reads a single tile-LOD payload on demand from an asset's SPRD bulk section.
    bool ReadTerrainTileLodFromBulk(const AssetBase &asset, const TerrainTileBulkDesc &tileDesc, uint32_t lod, TerrainLodPayload &outPayload);

    // Asset resource key type; the payload lives in TerrainAssetData.
    class TerrainAsset : public RefObject {
    public:
        TerrainAsset()           = default;
        ~TerrainAsset() override = default;
    };

    using TerrainAssetPtr = std::shared_ptr<Asset<TerrainAsset>>;

    // Reflects TerrainAssetData and registers the terrain asset handler.
    void RegisterTerrainAssetType();

} // namespace sky::terrain

namespace sky {

    template <>
    struct AssetTraits<terrain::TerrainAsset> {
        using DataType                                = terrain::TerrainAssetData;
        static constexpr std::string_view ASSET_TYPE  = "Terrain";
        static constexpr SerializeType SERIALIZE_TYPE = SerializeType::BIN;
    };

} // namespace sky
