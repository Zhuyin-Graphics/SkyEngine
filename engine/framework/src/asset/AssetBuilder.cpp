//
// Created by Zach Lee on 2023/2/20.
//

#include <framework/asset/AssetBuilder.h>

#include <core/logger/Logger.h>
#include <framework/asset/AssetDataBase.h>
#include <framework/asset/AssetManager.h>
#include <framework/asset/CookConfig.h>
#include <framework/asset/CookSettingsCodec.h>
#include <framework/asset/SourceSnapshot.h>
#include <framework/serialization/SerializationContext.h>

#include <algorithm>

static const char *TAG = "AssetBuilder";

namespace sky {

    Any AssetBuilder::MakeDefaultSettings() const
    {
        const TypeInfoRT *typeInfo = GetSettingsType();
        if (typeInfo == nullptr) {
            return {};
        }
        return MakeAny(typeInfo->registeredId);
    }

    bool AssetBuilder::ResolveSettings(const CookConfig  &config,
                                       const std::string &target,
                                       const std::string &assetCookJson,
                                       Any               &outSettings,
                                       std::string       &error) const
    {
        error.clear();
        outSettings = {};
        const TypeInfoRT *typeInfo = GetSettingsType();
        if (typeInfo == nullptr) {
            return true;
        }
        const TypeNode *node = GetTypeNode(typeInfo);
        if (node == nullptr) {
            error = "Reflected cook settings type is not registered";
            return false;
        }
        Any instance = MakeDefaultSettings();
        if (!instance) {
            error = "Failed to default-construct reflected cook settings";
            return false;
        }

        const std::string_view domain = GetSettingsDomain();
        if (!domain.empty()) {
            std::string mergedDomainJson;
            if (!config.ResolveMergedDomainJson(target, domain, mergedDomainJson, &error)) {
                return false;
            }
            if (!mergedDomainJson.empty() && !cook_settings::ApplyJsonObject(node, mergedDomainJson, instance, false, error)) {
                return false;
            }
        }

        std::string assetOverrideJson;
        if (config.GetTargetSettingsJson(assetCookJson, target, assetOverrideJson)) {
            if (!cook_settings::ApplyJsonObject(node, assetOverrideJson, instance, true, error)) {
                return false;
            }
        }

        if (!ValidateSettings(instance, error)) {
            return false;
        }
        outSettings = std::move(instance);
        return true;
    }

    Any AssetBuilder::MakeBaselineSettings(const CookConfig &config, const std::string &target, std::string *error) const
    {
        Any         resolved;
        std::string localError;
        if (!ResolveSettings(config, target, {}, resolved, localError)) {
            if (error != nullptr) {
                *error = std::move(localError);
            }
            return {};
        }
        return resolved;
    }

    Any AssetBuilder::MakeSettings(const CookConfig            &config,
                                   const std::string           &target,
                                   const BuildSettingsOverride &override,
                                   std::string                 *error) const
    {
        std::string localError;
        Any         instance = MakeBaselineSettings(config, target, &localError);
        if (!instance) {
            if (error != nullptr) {
                *error = std::move(localError);
            }
            return {};
        }
        const TypeNode *node = GetTypeNode(GetSettingsType());
        if (node == nullptr) {
            return {};
        }
        if (!override.empty() && !cook_settings::ApplyOverrideMap(node, override, instance, localError)) {
            if (error != nullptr) {
                *error = std::move(localError);
            }
            return {};
        }
        if (!ValidateSettings(instance, localError)) {
            if (error != nullptr) {
                *error = std::move(localError);
            }
            return {};
        }
        return instance;
    }

    BuildSettingsOverride AssetBuilder::DiffSettings(const CookConfig &config, const std::string &target, const Any &edited) const
    {
        const TypeNode *node = GetTypeNode(GetSettingsType());
        if (node == nullptr || !edited) {
            return {};
        }
        const Any baseline = MakeBaselineSettings(config, target);
        if (!baseline) {
            return {};
        }
        return cook_settings::Diff(node, baseline, edited);
    }

    std::vector<std::pair<std::string, std::string>>
    AssetBuilder::DescribeSettings(const CookConfig &config, const std::string &target, const BuildSettingsOverride &override) const
    {
        const TypeNode *node = GetTypeNode(GetSettingsType());
        if (node == nullptr) {
            return {};
        }
        const Any instance = MakeSettings(config, target, override);
        if (!instance) {
            return {};
        }
        return cook_settings::Describe(node, instance);
    }

    bool AssetBuilder::SerializeCanonicalSettings(const Any &settings, std::vector<uint8_t> &outBytes) const
    {
        outBytes.clear();
        const TypeNode *node = GetTypeNode(GetSettingsType());
        if (node == nullptr) {
            return true;
        }
        return cook_settings::SerializeCanonicalBytes(node, settings, outBytes);
    }

    bool AssetBuilder::ResolveRequestSettingsAny(const AssetBuildRequest &request, Any &outSettings, std::string &error) const
    {
        error.clear();
        outSettings = {};
        if (request.resolvedSettings) {
            outSettings = request.resolvedSettings;
            return true;
        }
        if (!request.settings.empty()) {
            outSettings = MakeSettings(CookConfig{}, request.target, request.settings, &error);
            if (!outSettings) {
                if (error.empty()) {
                    error = "Failed to apply sparse cook settings override";
                }
                return false;
            }
        }
        return true;
    }

    bool AssetBuilder::LoadJsonDocument(const AssetBuildRequest &request, AssetBuildResult &result, rapidjson::Document &document)
    {
        if (request.file == nullptr) {
            result.retCode = AssetBuildRetCode::FAILED;
            result.error   = "no source file";
            LOG_E(TAG, "no source file for %s", request.assetInfo->path.GetStr().c_str());
            return false;
        }

        std::string json;
        if (!request.file->ReadString(json)) {
            result.retCode = AssetBuildRetCode::FAILED;
            result.error   = "failed to read source file";
            LOG_E(TAG, "failed to read source file: %s", request.assetInfo->path.GetStr().c_str());
            return false;
        }
        document.Parse(json.c_str(), json.size());
        if (document.HasParseError()) {
            result.retCode = AssetBuildRetCode::FAILED;
            result.error   = "json parse error";
            LOG_E(TAG, "json parse error: %s", request.assetInfo->path.GetStr().c_str());
            return false;
        }
        return true;
    }

    FilePtr AssetBuilder::OpenUpstreamSource(const AssetBuildRequest &request, const Uuid &sourceUuid) const
    {
        if (!sourceUuid) {
            return {};
        }
        if (request.snapshot) {
            if (const auto f = request.snapshot->FindUpstreamSourceFile(sourceUuid)) {
                return f;
            }
        }
        auto *db = AssetDataBase::Get();
        if (db == nullptr) {
            return {};
        }
        const auto src = db->FindAsset(sourceUuid);
        return src ? db->OpenFile(src) : FilePtr{};
    }

    std::shared_ptr<AssetBase> AssetBuilder::FindOrCreateProduct(const Uuid &uuid, const Name &type, AssetBuildResult &result)
    {
        auto asset = AssetManager::Get()->CreateBuildAsset(uuid, type);
        if (asset == nullptr) {
            result.retCode = AssetBuildRetCode::FAILED;
            result.error   = "failed to create product asset";
            LOG_E(TAG, "failed to create product asset %s", uuid.ToString().c_str());
        }
        return asset;
    }

    void AssetBuilder::AddRuntimeDependency(const std::shared_ptr<AssetBase> &asset, const Uuid &id, bool isSoft)
    {
        if (!asset || !id || asset->GetUuid() == id) {
            return;
        }
        const auto existing = asset->GetDependencies();
        if (std::find(existing.begin(), existing.end(), id) == existing.end()) {
            asset->AddDependencies(id, isSoft);
        }
    }

    void AssetBuilder::FinishProduct(const std::shared_ptr<AssetBase> &asset, const AssetBuildRequest &request, AssetBuildResult &result)
    {
        const auto status = AssetManager::Get()->SaveAsset(asset, request.target, request.publication);
        result.retCode    = status ? AssetBuildRetCode::SUCCESS : AssetBuildRetCode::FAILED;
        result.error      = status.Describe();
    }

} // namespace sky
