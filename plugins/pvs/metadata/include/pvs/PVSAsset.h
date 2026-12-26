//
// Created on 2026/12/23.
//

#pragma once

#include <pvs/PVSLoader.h>

#include <core/template/ReferenceObject.h>
#include <framework/asset/Asset.h>

#include <cstdint>
#include <memory>
#include <utility>
#include <vector>

namespace sky {

    class BinaryInputArchive;
    class BinaryOutputArchive;
    class SerializationContext;

    // Compact header entry locating one serialized PVSSector blob inside the SPRD product bulk section.
    struct PVSSectorBulkEntry {
        PVSSectorCoord coord;
        uint64_t       bulkOffset = 0;
        uint64_t       bulkSize   = 0;
    };

    // SPVS v1 header: grid config + sorted sector table pointing into the SPRD product bulk section.
    struct PVSAssetData {
        static constexpr uint32_t MAGIC           = 0x53565053U; // "SPVS"
        static constexpr uint32_t CURRENT_VERSION = 1;
        static constexpr uint32_t MAX_SECTORS     = 262144;

        uint32_t                        magic        = MAGIC;
        uint32_t                        version      = CURRENT_VERSION;
        PVSConfig                       config;
        uint32_t                        cellDataSize = 0;
        std::vector<PVSSectorBulkEntry> sectors; // sorted ascending by (coord.x, coord.y)

        const PVSSectorBulkEntry *FindSector(const PVSSectorCoord &coord) const;
        bool                      ValidateBulk(uint64_t bulkSize) const;

        void Save(BinaryOutputArchive &archive) const;
        void Load(BinaryInputArchive &archive);

        static void Reflect(SerializationContext *context);
    };

    class PVSAsset : public RefObject {
    public:
        PVSAsset()           = default;
        ~PVSAsset() override = default;
    };

    using PVSAssetPtr = std::shared_ptr<Asset<PVSAsset>>;

    // Encodes sectors into a contiguous bulk buffer and builds the sorted SPVS v1 sector index.
    bool PackPVSSectorsToBulk(const std::vector<std::pair<PVSSectorCoord, PVSSector>> &inputSectors,
                              PVSAssetData                                            &outData,
                              std::vector<uint8_t>                                    &outBulk);

    // Streams individual sectors on demand from a loaded PVSAsset via AssetBase::ReadBulk.
    class AssetPVSSectorProvider final : public IPVSSectorProvider {
    public:
        explicit AssetPVSSectorProvider(PVSAssetPtr inAsset) : asset(std::move(inAsset)) {}
        ~AssetPVSSectorProvider() override = default;

        bool LoadHeader(PVSConfig &outConfig) override;
        bool LoadSector(const PVSSectorCoord &coord, PVSSector &outSector) override;

    private:
        PVSAssetPtr asset;
    };

    void RegisterPVSAssetType();

    template <>
    struct AssetTraits<PVSAsset> {
        using DataType                                = PVSAssetData;
        static constexpr std::string_view ASSET_TYPE  = "PVS";
        static constexpr SerializeType SERIALIZE_TYPE = SerializeType::BIN;
    };

} // namespace sky
