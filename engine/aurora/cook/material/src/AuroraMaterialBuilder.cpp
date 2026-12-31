//
// Aurora material builder (see AuroraMaterialBuilder.h).
//

#include <aurora/cook/material/AuroraMaterialBuilder.h>

#include <aurora/adaptor/assets/MaterialAsset.h>
#include <aurora/adaptor/assets/MaterialReflection.h>

#include <core/logger/Logger.h>

#include <string>
#include <vector>

static const char *TAG = "AuroraMaterialBuilder";

namespace sky::aurora {

    std::string_view AuroraMaterialBuilder::QueryType(const std::string &) const
    {
        return AssetTraits<Material>::ASSET_TYPE;
    }

    void AuroraMaterialBuilder::Request(const AssetBuildRequest &request, AssetBuildResult &result)
    {
        result.retCode = AssetBuildRetCode::FAILED;
        MaterialAssetData data;
        if (!LoadJsonValueObject(request, result, data)) {
            return;
        }
        if (!ValidateMaterialAssetData(data, result.error)) {
            return;
        }

        const auto asset = CreateProduct<Material>(request, result);
        if (!asset) {
            return;
        }

        asset->ResetDependencies();
        asset->Data() = std::move(data);

        for (const auto &property : asset->Data().properties) {
            if (IsTextureProperty(property.type)) {
                if (const Uuid *texture = std::get_if<Uuid>(&property.value); texture != nullptr) {
                    AddRuntimeDependency(asset, *texture);
                }
            }
        }

        FinishProduct(asset, request, result);
        if (result.retCode != AssetBuildRetCode::SUCCESS) {
            return;
        }
        LOG_I(TAG, "built material '%s' (%u techniques, %u properties)", request.assetInfo->path.GetStr().c_str(),
              static_cast<uint32_t>(asset->Data().techniques.size()), static_cast<uint32_t>(asset->Data().properties.size()));
    }

} // namespace sky::aurora
