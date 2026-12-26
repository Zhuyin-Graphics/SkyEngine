//
// Created on 2026/12/23.
//

#include <builder/vegetation/VegetationBuilder.h>

#include <builder/vegetation/VegetationSource.h>
#include <vegetation/VegetationAsset.h>

#include <core/file/FileSystem.h>

namespace sky::builder {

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

        std::string jsonText;
        if (!request.file->ReadString(jsonText)) {
            result.error = "Failed to read .vegetation source file";
            return;
        }

        vegetation::VegetationSourceData source;
        if (!source.ParseJson(jsonText, result.error)) {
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
