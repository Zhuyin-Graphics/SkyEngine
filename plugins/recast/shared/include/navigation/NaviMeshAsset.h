//
// Created on 2026/10/30.
//

#pragma once

#include <framework/asset/Asset.h>
#include <navigation/NaviMeshTypes.h>

namespace sky::ai {
    using NaviMeshAssetPtr = std::shared_ptr<Asset<NaviMesh>>;

    // Packs transient Detour tile/full blobs into SPRD product bulk, builds tileTable/fullData descriptors, and clears transient vectors.
    bool PackNaviMeshBulk(NaviMeshData &data, std::vector<uint8_t> &outBulk);

    // Reads one tile payload on demand from an asset's SPRD product bulk section.
    bool ReadNaviMeshTileFromBulk(const AssetBase &asset, const NaviMeshTileBulkEntry &entry, NaviMeshTilePayload &outTile);

    // Materializes all Detour blobs from bulk into an in-memory NaviMeshData for non-streaming initialization.
    bool MaterializeNaviMeshDataFromBulk(const AssetBase &asset, const NaviMeshData &header, NaviMeshData &outData);

    CounterPtr<NaviMesh> CreateNaviMeshFromAsset(const NaviMeshAssetPtr &asset);
} // namespace sky::ai

namespace sky {

    template <>
    struct AssetTraits<ai::NaviMesh> {
        using DataType                                   = ai::NaviMeshData;
        static constexpr std::string_view ASSET_TYPE     = "NaviMesh";
        static constexpr SerializeType    SERIALIZE_TYPE = SerializeType::BIN;
    };

} // namespace sky
