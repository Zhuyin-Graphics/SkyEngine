//
// Created on 2026/09/22.
//

#pragma once

#include <vegetation/VegetationTypes.h>

#include <core/template/ReferenceObject.h>
#include <framework/asset/Asset.h>

#include <cstdint>
#include <memory>
#include <string_view>
#include <vector>

namespace sky {
    class BinaryInputArchive;
    class BinaryOutputArchive;
    class SerializationContext;
} // namespace sky

namespace sky::vegetation {

    inline constexpr uint32_t MAX_VEGETATION_EXCLUSION_BOXES     = 65536;
    inline constexpr uint32_t MAX_VEGETATION_EXCLUSION_CORRIDORS = 16384;
    inline constexpr uint32_t MAX_VEGETATION_CORRIDOR_POINTS     = 65536;
    inline constexpr uint32_t MAX_VEGETATION_BIOMES              = 1024;
    inline constexpr uint32_t MAX_VEGETATION_SPECIES             = 1024;
    inline constexpr uint32_t MAX_VEGETATION_DENSITY_MAPS        = 4096;
    inline constexpr uint32_t MAX_VEGETATION_INSTANCES           = 4U * 1024U * 1024U;

    // World-space density (distribution) map payload (transient authoring/in-memory form).
    struct VegetationDensityMap {
        Vector3              origin;
        float                resolution = 1.f;
        uint32_t             sizeX      = 0;
        uint32_t             sizeY      = 0;
        std::vector<uint8_t> data;
    };

    // Compact header descriptor for a density map stored in the SPRD product bulk section.
    struct VegetationDensityMapBulkDesc {
        Vector3  origin;
        float    resolution = 1.f;
        uint32_t sizeX      = 0;
        uint32_t sizeY      = 0;
        uint64_t bulkOffset = 0;
        uint64_t bulkSize   = 0;
    };

    // Backend-agnostic vegetation asset v2 header: placement config, palette, and bulk slice descriptors.
    struct VegetationAssetData {
        static constexpr uint32_t CURRENT_VERSION       = 2;
        static constexpr uint64_t PACKED_INSTANCE_BYTES = sizeof(float) * 5 + sizeof(uint32_t) * 2;

        uint32_t                                  version = CURRENT_VERSION;
        VegetationPalette                         palette;
        VegetationPlacementConfig                 config;
        std::vector<VegetationDensityMapBulkDesc> densityMapSlices;
        uint32_t                                  instanceCount       = 0;
        uint64_t                                  instancesBulkOffset = 0;
        uint64_t                                  instancesBulkSize   = 0;
        // Transient authoring buffers packed into product bulk by PackVegetationBulk; not serialized in v2 headers.
        std::vector<VegetationDensityMap>         densityMaps;
        std::vector<VegetationInstance>           instances;

        bool ValidateBulk(uint64_t bulkSize) const;

        void Save(BinaryOutputArchive &archive) const;
        void Load(BinaryInputArchive &archive);

        static void Reflect(SerializationContext *context);
    };

    // Packs transient densityMaps and instances into bulk, populates header descriptors, and clears transient buffers.
    bool PackVegetationBulk(VegetationAssetData &data, std::vector<uint8_t> &outBulk);

    // Reads one density map payload from an asset's SPRD bulk section.
    bool ReadVegetationDensityMap(const AssetBase &asset, const VegetationDensityMapBulkDesc &desc, std::vector<uint8_t> &outData);

    // Reads packed vegetation instances from an asset's SPRD bulk section.
    bool ReadVegetationInstances(const AssetBase &asset, const VegetationAssetData &data, std::vector<VegetationInstance> &outInstances);

    // Asset resource key type; payload lives in VegetationAssetData.
    class VegetationAsset : public RefObject {
    public:
        VegetationAsset()           = default;
        ~VegetationAsset() override = default;
    };

    using VegetationAssetPtr = std::shared_ptr<Asset<VegetationAsset>>;

    // Reflects the asset payload and registers the vegetation asset handler.
    void RegisterVegetationAssetType();

} // namespace sky::vegetation

namespace sky {

    template <>
    struct AssetTraits<vegetation::VegetationAsset> {
        using DataType                                = vegetation::VegetationAssetData;
        static constexpr std::string_view ASSET_TYPE  = "Vegetation";
        static constexpr SerializeType SERIALIZE_TYPE = SerializeType::BIN;
    };

} // namespace sky
