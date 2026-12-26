//
// Created by blues on 2024/6/21.
//

#pragma once

#include <core/environment/Singleton.h>
#include <framework/asset/AssetBuilder.h>
#include <framework/asset/AssetCommon.h>
#include <framework/asset/AssetDdc.h>
#include <framework/asset/AssetExecutor.h>
#include <framework/asset/AssetProduct.h>
#include <framework/asset/CookConfig.h>

#include <atomic>
#include <functional>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace sky {

    class AssetDataBase;
    class AssetManager;

    class AssetBuilderManager : public Singleton<AssetBuilderManager> {
        friend class AssetManager;

    public:
        AssetBuilderManager() = default;
        ~AssetBuilderManager() override;

        [[nodiscard]] bool SetWorkSpaceFs(const NativeFileSystemPtr &fs, std::string *error = nullptr);
        void               SetEngineFs(const NativeFileSystemPtr &fs);

        // Reload engine + project `configs/cook_targets.jsonc` and validate all domains against registered builders.
        [[nodiscard]] bool ReloadCookConfig(std::string *error = nullptr);

        // Single atomic mount gate: ensures output FS for `target` exists, mounts only the active host target
        // in `assetManager` (unmounting any prior host target), and keeps foreign targets in `cookOutputTargets`.
        FileSystemPtr EnsureTargetOutputFs(const std::string &target);
        FileSystemPtr EnsureTargetOutputFs(const std::string &target, AssetManager &assetManager, const FileSystemPtr &overrideFs = {});
        FileSystemPtr GetTargetOutputFs(const std::string &target) const;

        const NativeFileSystemPtr &GetEngineFs() const
        {
            return engineFs;
        }
        const NativeFileSystemPtr &GetWorkSpaceFs() const
        {
            return workSpaceFs;
        }

        AssetDdc &GetAssetDdc()
        {
            return assetDdc;
        }
        const AssetDdc &GetAssetDdc() const
        {
            return assetDdc;
        }
        void ConfigureAssetDdc(AssetDdcConfig cfg)
        {
            assetDdc.Configure(std::move(cfg));
        }

        void RegisterBuilder(AssetBuilder *builder);
        void UnRegisterBuilder(AssetBuilder *builder);

        // onFinished (optional) runs on the cook-pool thread after the result is broadcast.
        using BuildCompletion = std::function<void(const AssetBuildResult &result)>;

        ProductStatus PrepareRequest(const Uuid &uuid, const std::string &target, AssetBuildRequest &out, AssetDataBase *database = nullptr);
        void          BuildRequest(const AssetBuildRequest &request, BuildCompletion onFinished = {});
        void          BuildRequest(const Uuid &uuid, const std::string &target, BuildCompletion onFinished = {});

        // Single async entry point for cooking one (uuid, target) on the cook pool.
        void RequestCook(const Uuid &uuid, const std::string &target, BuildCompletion onFinished = {});

        CookConfig GetCookConfig() const
        {
            std::lock_guard<std::mutex> lock(*configMutex);
            return config;
        }
        void SetCookConfig(CookConfig c);
        void SetActivePlatform(std::string platform);
        uint64_t GetConfigRevision() const
        {
            return configRevision->load(std::memory_order_acquire);
        }
        std::shared_ptr<std::atomic<uint64_t>> GetConfigRevisionCounter() const
        {
            return configRevision;
        }

        AssetBuilder            *QueryBuilder(const std::string &ext) const;
        std::vector<std::string> GetExtensions() const;
        bool                     HasBuilder(const std::string &ext) const;

        std::vector<std::pair<std::string, std::string>>
        GetBuilderSettings(const std::string &ext, const ProductBundleKey &target, const BuildSettingsOverride &override = {}) const;

        const TypeInfoRT     *GetBuilderSettingsType(const std::string &ext) const;
        Any                   MakeBuilderBaselineSettings(const std::string &ext, const ProductBundleKey &target) const;
        Any                   MakeBuilderSettings(const std::string &ext, const ProductBundleKey &target, const BuildSettingsOverride &override) const;
        BuildSettingsOverride DiffBuilderSettings(const std::string &ext, const ProductBundleKey &target, const Any &edited) const;

    private:
        struct TrackedHostMount {
            std::weak_ptr<int> lifetime;
            std::string        target;
        };

        void          OnAssetManagerDestroyed(const AssetManager *assetManager);
        FileSystemPtr EnsureTargetOutputFsLocked(const std::string &target, AssetManager &assetManager, const FileSystemPtr &overrideFs);
        void          ApplyTargetMountLocked(AssetManager        &assetManager,
                                             const std::string   &canonicalTarget,
                                             const std::string   &activeHostTarget,
                                             const FileSystemPtr &targetFs);
        void          SyncHostTargetMountsLocked(const NativeFileSystemPtr &workspaceRoot, const std::string &activeTarget);

        mutable std::shared_mutex                       builderMutex;
        std::vector<std::unique_ptr<AssetBuilder>>      assetBuilders;
        std::unordered_map<std::string, AssetBuilder *> assetBuilderMap;

        // Lock order: mountMutex -> configMutex (brief snapshot only) -> AssetManager::bundleMutex.
        mutable std::mutex                                     mountMutex;
        std::unordered_map<std::string, FileSystemPtr>         targetOutputFsMap;
        std::unordered_map<AssetManager *, TrackedHostMount>   mountedHostTargets;

        NativeFileSystemPtr                                           engineFs;
        NativeFileSystemPtr                                           workSpaceFs;
        AssetDdc                                                      assetDdc;
        std::shared_ptr<std::atomic<uint64_t>>                        configRevision = std::make_shared<std::atomic<uint64_t>>(1);
        std::string                                                   loadedConfigFingerprint;
        bool                                                          loadedConfigFilesValid = true;
        CookConfig                                                    config;
        std::shared_ptr<std::mutex>                                   configMutex = std::make_shared<std::mutex>();
        std::mutex                                                    pendingMutex;
        std::unordered_map<std::string, std::vector<BuildCompletion>> pendingBuilds;
    };

} // namespace sky
