//
// Aurora procedural mesh builder (see AuroraProceduralMeshBuilder.h).
//

#include <aurora/cook/mesh/AuroraProceduralMeshBuilder.h>

#include <aurora/adaptor/assets/MeshAsset.h>
#include <aurora/cook/mesh/MeshAssembler.h>
#include <aurora/cook/mesh/MeshAssetWriter.h>
#include <aurora/cook/mesh/MeshOptimizer.h>
#include <aurora/cook/mesh/MeshProcess.h>
#include <aurora/cook/procedural/ProceduralMeshRecipe.h>
#include <core/logger/Logger.h>
#include <framework/asset/AssetManager.h>

#include <algorithm>
#include <cstdint>
#include <string>
#include <vector>

static const char *TAG = "AuroraProceduralMeshBuilder";

namespace sky::aurora {

    std::string_view AuroraProceduralMeshBuilder::QueryType(const std::string &) const
    {
        return AssetTraits<Mesh>::ASSET_TYPE;
    }

    void AuroraProceduralMeshBuilder::Request(const AssetBuildRequest &request, AssetBuildResult &result)
    {
        result.retCode = AssetBuildRetCode::FAILED;
        result.error.clear();
        if (!request.assetInfo || !request.file) {
            result.error = "procedural mesh cook request lacks source data";
            return;
        }

        cook::MeshBuildConfig config;
        if (!cook::ResolveMeshCookSettingsFromRequest(request, config, result.error)) {
            LOG_E(TAG, "%s", result.error.c_str());
            return;
        }

        std::string recipeText;
        if (!request.file->ReadString(recipeText) || recipeText.empty()) {
            result.error = "procedural mesh source read failed: " + request.assetInfo->path.GetStr();
            LOG_E(TAG, "%s", result.error.c_str());
            return;
        }

        cook::ProceduralMeshResult evaluated;
        if (const auto status = cook::EvaluateProceduralMeshRecipe(recipeText, evaluated); !status) {
            result.error = status.message;
            LOG_E(TAG, "recipe evaluation failed for '%s': %s", request.assetInfo->path.GetStr().c_str(), result.error.c_str());
            return;
        }

        cook::CookMeshSource source;
        std::vector<Uuid>    explicitMaterials;
        if (const auto status = cook::PopulateProceduralMeshSource(evaluated, "procedural", source, explicitMaterials); !status) {
            result.error = status.message;
            return;
        }

        cook::CookedMesh cooked;
        if (const auto status = cook::MeshAssembler({&source, &config, &cooked}).DoWork(); !status) {
            result.error = status.message;
            return;
        }
        if ((config.optimize || config.lodLevels > 1) && evaluated.optimize) {
            if (const auto status = cook::MeshOptimizer({&cooked, &config}).DoWork(); !status) {
                result.error = status.message;
                return;
            }
        }

        uint32_t slotCount = 0;
        if (const auto status = cook::ComputeMaterialSlotCount(source.materialNames.size(), cooked.subMeshes, slotCount); !status) {
            result.error = status.message;
            return;
        }

        std::vector<Uuid> materials;
        if (const auto status = cook::ResolveSparseMeshMaterials(config, slotCount, explicitMaterials, materials); !status) {
            result.error = status.message;
            return;
        }

        auto      *manager = AssetManager::Get();
        const auto product = manager->CreateBuildAsset(request.assetInfo->uuid, Name(AssetTraits<Mesh>::ASSET_TYPE.data()));
        if (!product) {
            result.error = "AuroraMesh handler unavailable";
            return;
        }
        const auto asset = std::static_pointer_cast<Asset<Mesh>>(product);
        cook::WriteMeshAsset(cooked, asset->Data());
        if (const auto status = cook::BindMeshMaterials(*asset, materials); !status) {
            result.error = status.message;
            return;
        }

        std::vector<Uuid> dependencies;
        for (const auto &material : asset->Data().materials) {
            if (std::find(dependencies.begin(), dependencies.end(), material) == dependencies.end()) {
                dependencies.push_back(material);
            }
        }
        cook::CommitMeshBulk(*asset);

        std::vector<AssetPtr> products{product};
        if (const auto status = manager->SaveProducts(products, request.target, request.publication); !status) {
            result.error = status.Describe();
            return;
        }

        request.assetInfo->dependencies = std::move(dependencies);
        result.retCode                  = AssetBuildRetCode::SUCCESS;
    }

} // namespace sky::aurora
