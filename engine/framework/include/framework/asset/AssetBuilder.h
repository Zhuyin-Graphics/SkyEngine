//
// Created by Zach Lee on 2023/2/20.
//

#pragma once

#include <core/archive/MemoryStreamArchive.h>
#include <core/file/FileSystem.h>
#include <core/platform/Platform.h>
#include <core/util/String.h>
#include <core/util/Uuid.h>
#include <framework/asset/Asset.h>
#include <framework/asset/AssetCommon.h>
#include <framework/asset/AssetProduct.h>
#include <framework/serialization/JsonArchive.h>

#include <cstdint>
#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace sky {

    class AssetDataBase;
    class CookConfig;

    // Sparse per-target override: only keys the author changed relative to the target baseline.
    using BuildSettingsOverride = std::map<std::string, std::string>;

    struct SourceReadView {
        FileSystemPtr  filesystem;
        FilePath       logicalPath;
        std::string    mount;
        Uuid           uuid;
        AssetDataBase *database = nullptr;
        // Optional single-read in-memory primary source file captured by SourceSnapshot.
        FilePtr        primaryFile;
    };

    struct BuildInputManifest {
        // Mount-local auxiliary source files relative to view.filesystem (e.g. .layer.world, .prefab.world, .payload.world).
        std::vector<FilePath> auxiliaryFiles;
        // Registered source or generated UUIDs whose cooked products must finish in an earlier wave.
        std::vector<Uuid> upstreamProducts;
        // Registered source UUIDs read as raw source files at cook time (participate in CookKey, never runtime deps).
        std::vector<Uuid> upstreamSources;
    };

    class AssetBuilder {
    public:
        AssetBuilder()          = default;
        virtual ~AssetBuilder() = default;

        virtual const std::vector<std::string> &GetExtensions() const = 0;

        // Monotonic builder algorithm version; bumping invalidates AssetDdc entries.
        virtual uint32_t GetVersion() const
        {
            return 1;
        }

        // Settings-scoped builder version; overrides may scope DDC invalidation to active settings.
        virtual uint32_t GetVersionForSettings(const Any &resolvedSettings) const
        {
            (void)resolvedSettings;
            return GetVersion();
        }

        // Appends cross-domain cook config inputs to the DDC CookKey; returning false fails the source.
        virtual bool
        AppendExtraCookKeyBytes(const CookConfig &config, const std::string &target, const Any &resolvedSettings, std::vector<uint8_t> &out) const
        {
            (void)config;
            (void)target;
            (void)resolvedSettings;
            (void)out;
            return true;
        }

        // Whether outputs vary by target platform beyond reflected settings (e.g. target-specific encoding).
        // Platform-independent builders share `<portable>` CookKey scope across targets.
        virtual bool IsPlatformDependent() const
        {
            return false;
        }

        virtual void Request(const AssetBuildRequest &request, AssetBuildResult &result)
        {
        }

        // Called after a successful cook with that exact captured request; the producer owns its report schema.
        virtual ProductStatus InspectProductStatistics(const AssetBuildRequest &, std::string &) const
        {
            return {ProductError::Unsupported, "This builder does not export product statistics"};
        }

        virtual std::string_view QueryType(const std::string &ext) const
        {
            return "";
        }

        // Returns false for auxiliary files that share an extension (e.g. scene sublayers/prefabs) and are not standalone assets.
        virtual bool IsPrimarySource(const FileSystemPtr &fs, const FilePath &path) const
        {
            return true;
        }

        // Declares build-time inputs without conflating them with runtime product references.
        virtual ProductStatus GatherBuildInputs(const SourceReadView &view, BuildInputManifest &out) const
        {
            (void)view;
            (void)out;
            return {};
        }

        // Lowercase domain key matching `configs/cook_targets.jsonc` (e.g. "image", "mesh", "audio").
        virtual std::string_view GetSettingsDomain() const
        {
            return {};
        }

        // Reflected type describing this builder's per-target cook settings, or nullptr when none.
        virtual const TypeInfoRT *GetSettingsType() const
        {
            return nullptr;
        }

        // Default-constructed reflected settings instance of GetSettingsType().
        virtual Any MakeDefaultSettings() const;

        // Domain-specific invariants checked after deserializing target + per-asset settings.
        virtual bool ValidateSettings(const Any &settings, std::string &error) const
        {
            (void)settings;
            (void)error;
            return true;
        }

        // Resolve strongly typed settings for `target` from `cook_targets.jsonc` + optional per-asset `cook.settings[target]`.
        bool ResolveSettings(const CookConfig  &config,
                             const std::string &target,
                             const std::string &assetCookJson,
                             Any               &outSettings,
                             std::string       &error) const;

        // Materialize target baseline (no per-asset override) or target baseline overlaid with sparse override map.
        virtual Any MakeBaselineSettings(const CookConfig &config, const std::string &target, std::string *error = nullptr) const;
        virtual Any MakeSettings(const CookConfig            &config,
                                 const std::string           &target,
                                 const BuildSettingsOverride &override,
                                 std::string                 *error = nullptr) const;

        // Sparse override map reproducing `edited` relative to the target baseline in `config`.
        virtual BuildSettingsOverride DiffSettings(const CookConfig &config, const std::string &target, const Any &edited) const;

        // Canonical ordered key/value description of effective settings for `target` (+ optional override).
        virtual std::vector<std::pair<std::string, std::string>>
        DescribeSettings(const CookConfig &config, const std::string &target, const BuildSettingsOverride &override = {}) const;

        // Deterministic byte representation of resolved settings for `SKY_COOK_V3` CookKey hashing.
        bool SerializeCanonicalSettings(const Any &settings, std::vector<uint8_t> &outBytes) const;

    protected:
        bool ResolveRequestSettingsAny(const AssetBuildRequest &request, Any &outSettings, std::string &error) const;

        template <typename T>
        bool ResolveRequestSettings(const AssetBuildRequest &request, T &out, std::string &error) const
        {
            T candidate{};
            if (const auto *resolved = request.resolvedSettings.GetAsConst<T>()) {
                candidate = *resolved;
            } else {
                Any resolvedAny;
                if (!ResolveRequestSettingsAny(request, resolvedAny, error)) {
                    return false;
                }
                if (resolvedAny) {
                    const auto *typed = resolvedAny.GetAsConst<T>();
                    if (typed == nullptr) {
                        error = "Cook settings type mismatch";
                        return false;
                    }
                    candidate = *typed;
                }
            }
            if (!ValidateSettings(Any(candidate), error)) {
                return false;
            }
            out = std::move(candidate);
            return true;
        }

        bool LoadJsonDocument(const AssetBuildRequest &request, AssetBuildResult &result, rapidjson::Document &document);

        FilePtr OpenUpstreamSource(const AssetBuildRequest &request, const Uuid &sourceUuid) const;

        template <typename T>
        bool LoadJsonValueObject(const AssetBuildRequest &request, AssetBuildResult &result, T &out) const
        {
            if (!request.file) {
                result.retCode = AssetBuildRetCode::FAILED;
                result.error   = "no source file";
                return false;
            }
            std::string json;
            if (!request.file->ReadString(json)) {
                result.retCode = AssetBuildRetCode::FAILED;
                result.error   = "failed to read source file";
                return false;
            }
            IMemoryArchive   memory(json.data(), json.size());
            JsonInputArchive archive(memory);
            T                candidate{};
            archive.LoadValueObject(candidate);
            if (!archive.GetError().empty()) {
                result.retCode = AssetBuildRetCode::FAILED;
                result.error   = archive.GetError();
                return false;
            }
            out = std::move(candidate);
            return true;
        }

        std::shared_ptr<AssetBase> FindOrCreateProduct(const Uuid &uuid, const Name &type, AssetBuildResult &result);

        template <typename T>
        std::shared_ptr<Asset<T>> CreateProduct(const AssetBuildRequest &request, AssetBuildResult &result)
        {
            return std::static_pointer_cast<Asset<T>>(FindOrCreateProduct(request.assetInfo->uuid, Name(AssetTraits<T>::ASSET_TYPE.data()), result));
        }

        void AddRuntimeDependency(const std::shared_ptr<AssetBase> &asset, const Uuid &id, bool isSoft = false);

        void FinishProduct(const std::shared_ptr<AssetBase> &asset, const AssetBuildRequest &request, AssetBuildResult &result);
    };
} // namespace sky
