//
// Created on 2026/12/23.
//

#include <builder/vegetation/VegetationBuilder.h>

#include <builder/vegetation/VegetationSource.h>
#include <vegetation/VegetationAsset.h>

#include <core/file/FileSystem.h>

namespace sky::builder {

    namespace {
        bool ValidateVegetationSource(const vegetation::VegetationSourceData &data, std::string &error)
        {
            if (data.config.exclusion.boxes.size() > vegetation::MAX_VEGETATION_EXCLUSION_BOXES) {
                error = "Vegetation exclusion boxes exceed limit";
                return false;
            }
            if (data.config.exclusion.corridors.size() > vegetation::MAX_VEGETATION_EXCLUSION_CORRIDORS) {
                error = "Vegetation exclusion corridors exceed limit";
                return false;
            }
            for (const auto &corridor : data.config.exclusion.corridors) {
                if (corridor.points.size() > vegetation::MAX_VEGETATION_CORRIDOR_POINTS) {
                    error = "Vegetation exclusion corridor point count exceeds limit";
                    return false;
                }
            }
            if (data.palette.biomes.size() > vegetation::MAX_VEGETATION_BIOMES) {
                error = "Vegetation biomes exceed limit";
                return false;
            }
            for (const auto &biome : data.palette.biomes) {
                if (biome.species.size() > vegetation::MAX_VEGETATION_SPECIES) {
                    error = "Vegetation biome species exceed limit";
                    return false;
                }
            }
            if (data.densityMaps.size() > vegetation::MAX_VEGETATION_DENSITY_MAPS) {
                error = "Vegetation densityMaps exceed limit";
                return false;
            }
            if (data.instances.size() > vegetation::MAX_VEGETATION_INSTANCES) {
                error = "Vegetation instances exceed limit";
                return false;
            }
            return true;
        }
    } // namespace

    std::string_view VegetationBuilder::QueryType(const std::string &) const
    {
        return AssetTraits<vegetation::VegetationAsset>::ASSET_TYPE;
    }

    void VegetationBuilder::Request(const AssetBuildRequest &request, AssetBuildResult &result)
    {
        result.retCode = AssetBuildRetCode::FAILED;
        result.error.clear();
        if (!request.assetInfo || !request.file) {
            result.error = "Vegetation cook requires an identified source file";
            return;
        }

        vegetation::VegetationSourceData source;
        if (!LoadJsonValueObject(request, result, source)) {
            return;
        }
        if (!ValidateVegetationSource(source, result.error)) {
            return;
        }

        vegetation::VegetationAssetData data;
        data.version     = vegetation::VegetationAssetData::CURRENT_VERSION;
        data.config      = std::move(source.config);
        data.palette     = std::move(source.palette);
        data.densityMaps = std::move(source.densityMaps);
        data.instances   = std::move(source.instances);

        std::vector<uint8_t> bulk;
        if (!vegetation::PackVegetationBulk(data, bulk)) {
            result.error = "Failed to pack vegetation bulk payloads";
            return;
        }

        const auto asset = CreateProduct<vegetation::VegetationAsset>(request, result);
        if (!asset) {
            return;
        }

        for (const auto &biome : data.palette.biomes) {
            for (const auto &species : biome.species) {
                if (species.mesh) {
                    AddRuntimeDependency(asset, species.mesh, false);
                }
            }
        }

        asset->Data() = std::move(data);
        if (!bulk.empty()) {
            asset->AddBulk(bulk.data(), bulk.size());
        }

        FinishProduct(asset, request, result);
    }

} // namespace sky::builder
