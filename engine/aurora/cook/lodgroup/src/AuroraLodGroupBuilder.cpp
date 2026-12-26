//
// Aurora lod group builder (see AuroraLodGroupBuilder.h).
//

#include <aurora/cook/lodgroup/AuroraLodGroupBuilder.h>

#include <aurora/adaptor/assets/LodGroupAsset.h>

#include <core/logger/Logger.h>

#include <cmath>
#include <string>

static const char *TAG = "AuroraLodGroupBuilder";

namespace sky::aurora {

    std::string_view AuroraLodGroupBuilder::QueryType(const std::string &) const
    {
        return AssetTraits<LodGroup>::ASSET_TYPE;
    }

    void AuroraLodGroupBuilder::Request(const AssetBuildRequest &request, AssetBuildResult &result)
    {
        result.retCode = AssetBuildRetCode::FAILED;
        rapidjson::Document document;
        if (!LoadJsonDocument(request, result, document)) {
            return;
        }

        auto asset = CreateProduct<LodGroup>(request, result);
        if (!asset) {
            return;
        }

        asset->ResetDependencies();
        auto &data   = asset->Data();
        data.version = LodGroupAssetData::CURRENT_VERSION;

        if (!document.IsObject() || !document.HasMember("levels") || !document["levels"].IsArray() || document["levels"].Empty()) {
            result.error = "lodgroup requires a non-empty 'levels' array";
            return;
        }
        for (const auto &element : document["levels"].GetArray()) {
            if (!element.IsObject()) {
                result.error = "lodgroup level entry must be a JSON object";
                return;
            }
            LodGroupLevelData level;
            if (element.HasMember("screenSize")) {
                if (!element["screenSize"].IsNumber()) {
                    result.error = "lodgroup level 'screenSize' must be a number";
                    return;
                }
                const double rawScreenSize = element["screenSize"].GetDouble();
                if (!std::isfinite(rawScreenSize) || rawScreenSize < 0.0 || rawScreenSize > 1.0) {
                    result.error = "lodgroup level 'screenSize' must be finite and in [0, 1]";
                    return;
                }
                level.screenSize = static_cast<float>(rawScreenSize);
            }
            if (element.HasMember("mesh")) {
                if (!element["mesh"].IsString()) {
                    result.error = "lodgroup level 'mesh' must be a UUID string";
                    return;
                }
                const std::string_view meshStr(element["mesh"].GetString(), element["mesh"].GetStringLength());
                Uuid                   mesh;
                if (meshStr.empty() || !Uuid::TryParseCanonical(meshStr, mesh) || !mesh) {
                    result.error = "lodgroup level has empty or non-canonical mesh UUID";
                    return;
                }
                level.mesh = mesh;
                AddRuntimeDependency(asset, mesh);
            }
            data.levels.push_back(level);
        }

        FinishProduct(asset, request, result);
        if (result.retCode != AssetBuildRetCode::SUCCESS)
            return;
        LOG_I(TAG, "built lod group '%s' (%u levels)", request.assetInfo->path.GetStr().c_str(), static_cast<uint32_t>(data.levels.size()));
    }

} // namespace sky::aurora
