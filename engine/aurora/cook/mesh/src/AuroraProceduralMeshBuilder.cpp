//
// Aurora procedural mesh builder (see AuroraProceduralMeshBuilder.h).
//

#include <aurora/cook/mesh/AuroraProceduralMeshBuilder.h>

#include <aurora/adaptor/assets/MeshAsset.h>
#include <aurora/cook/mesh/MeshAssetWriter.h>
#include <aurora/cook/mesh/MeshProcess.h>
#include <aurora/cook/procedural/ProceduralMeshRecipe.h>
#include <core/logger/Logger.h>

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
        if (const auto status = cook::AssembleAndOptimizeMesh(source, config, cooked, evaluated.optimize); !status) {
            result.error = status.message;
            return;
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

        const auto asset = CreateProduct<Mesh>(request, result);
        if (!asset) {
            return;
        }

        std::vector<Uuid> dependencies;
        if (const auto status = cook::PopulateMeshBuildProduct(*asset, cooked, materials, &dependencies); !status) {
            result.error = status.message;
            return;
        }

        FinishProduct(asset, request, result);
        if (result.retCode != AssetBuildRetCode::SUCCESS) {
            return;
        }

        request.assetInfo->dependencies = std::move(dependencies);
    }

} // namespace sky::aurora
