//
// Created by blues on 2024/6/21.
//

#include <framework/asset/AssetBuilderManager.h>

#include "AssetBuildGuard.h"
#include <core/file/FileIO.h>
#include <core/file/FileUtil.h>
#include <core/logger/Logger.h>
#include <core/platform/Platform.h>
#include <core/thread/ThreadDispatcher.h>
#include <core/util/String.h>
#include <framework/asset/AssetDataBase.h>
#include <framework/asset/AssetEvent.h>
#include <framework/asset/AssetExecutor.h>
#include <framework/asset/AssetManager.h>
#include <framework/serialization/SerializationContext.h>

#include <algorithm>
#include <cstdlib>

static const char *TAG = "AssetBuilderManager";

namespace sky {

    namespace {

        void EmitBuildResult(const AssetBuildResult &result, const AssetBuilderManager::BuildCompletion &onFinished)
        {
            ThreadDispatcher::Get()->PostToMain([result]() { AssetEvent::BroadCast(result.uuid, &IAssetEvent::OnAssetBuildFinished, result); });
            if (onFinished) {
                onFinished(result);
            }
        }

        AssetBuildResult MakeBuildFailure(const Uuid &uuid, const std::string &target, const std::string &error)
        {
            AssetBuildResult result = {};
            result.uuid             = uuid;
            result.target           = target;
            result.retCode          = AssetBuildRetCode::FAILED;
            result.error            = error;
            return result;
        }

        struct ExtraInputRef {
            FileSystemPtr filesystem;
            FilePath      logicalPath;
            std::string   key;
        };

        ProductStatus CaptureExtraInputs(const std::vector<ExtraInputRef> &inputs, std::string &out)
        {
            std::string fingerprint;
            for (const auto &entry : inputs) {
                if (!entry.filesystem) {
                    return {ProductError::Stale, "Additional cook input filesystem is unavailable: " + entry.key};
                }
                const auto           file = entry.filesystem->OpenFile(entry.logicalPath);
                std::vector<uint8_t> bytes;
                if (!file || !file->ReadBin(bytes)) {
                    return {ProductError::Stale, "Additional cook input file is missing or unreadable: " + entry.key};
                }
                AppendBuildKey(fingerprint, entry.key);
                AppendBuildKey(fingerprint, std::to_string(BuildInputHash(bytes)));
            }
            out = std::move(fingerprint);
            return {};
        }

    } // namespace

    AssetBuilderManager::~AssetBuilderManager() = default;

    AssetBuilder *AssetBuilderManager::QueryBuilder(const std::string &ext) const
    {
        const std::string                   normalized = ToLowerAscii(ext);
        std::shared_lock<std::shared_mutex> lock(builderMutex);
        const auto                          iter = assetBuilderMap.find(normalized);
        return iter == assetBuilderMap.end() ? nullptr : iter->second;
    }

    std::vector<std::string> AssetBuilderManager::GetExtensions() const
    {
        std::shared_lock<std::shared_mutex> lock(builderMutex);
        std::vector<std::string>            extensions;
        extensions.reserve(assetBuilderMap.size());
        for (const auto &[ext, builder] : assetBuilderMap) {
            (void)builder;
            extensions.push_back(ext);
        }
        return extensions;
    }

    bool AssetBuilderManager::HasBuilder(const std::string &ext) const
    {
        return QueryBuilder(ext) != nullptr;
    }

    std::vector<std::pair<std::string, std::string>>
    AssetBuilderManager::GetBuilderSettings(const std::string &ext, const ProductBundleKey &target, const BuildSettingsOverride &override) const
    {
        const std::string                   normalized = ToLowerAscii(ext);
        std::lock_guard<std::mutex>         cfgLock(*configMutex);
        std::shared_lock<std::shared_mutex> lock(builderMutex);
        const auto                          iter = assetBuilderMap.find(normalized);
        return iter != assetBuilderMap.end() && iter->second != nullptr ? iter->second->DescribeSettings(config, target, override)
                                                                        : std::vector<std::pair<std::string, std::string>>{};
    }

    const TypeInfoRT *AssetBuilderManager::GetBuilderSettingsType(const std::string &ext) const
    {
        const std::string                   normalized = ToLowerAscii(ext);
        std::shared_lock<std::shared_mutex> lock(builderMutex);
        const auto                          iter = assetBuilderMap.find(normalized);
        return iter != assetBuilderMap.end() && iter->second != nullptr ? iter->second->GetSettingsType() : nullptr;
    }

    Any AssetBuilderManager::MakeBuilderBaselineSettings(const std::string &ext, const ProductBundleKey &target) const
    {
        const std::string                   normalized = ToLowerAscii(ext);
        std::lock_guard<std::mutex>         cfgLock(*configMutex);
        std::shared_lock<std::shared_mutex> lock(builderMutex);
        const auto                          iter = assetBuilderMap.find(normalized);
        return iter != assetBuilderMap.end() && iter->second != nullptr ? iter->second->MakeBaselineSettings(config, target) : Any{};
    }

    Any AssetBuilderManager::MakeBuilderSettings(const std::string &ext, const ProductBundleKey &target, const BuildSettingsOverride &override) const
    {
        const std::string                   normalized = ToLowerAscii(ext);
        std::lock_guard<std::mutex>         cfgLock(*configMutex);
        std::shared_lock<std::shared_mutex> lock(builderMutex);
        const auto                          iter = assetBuilderMap.find(normalized);
        return iter != assetBuilderMap.end() && iter->second != nullptr ? iter->second->MakeSettings(config, target, override) : Any{};
    }

    BuildSettingsOverride AssetBuilderManager::DiffBuilderSettings(const std::string &ext, const ProductBundleKey &target, const Any &edited) const
    {
        const std::string                   normalized = ToLowerAscii(ext);
        std::lock_guard<std::mutex>         cfgLock(*configMutex);
        std::shared_lock<std::shared_mutex> lock(builderMutex);
        const auto                          iter = assetBuilderMap.find(normalized);
        return iter != assetBuilderMap.end() && iter->second != nullptr ? iter->second->DiffSettings(config, target, edited)
                                                                        : BuildSettingsOverride{};
    }

    void AssetBuilderManager::SetEngineFs(const NativeFileSystemPtr &fs)
    {
        std::lock_guard<std::mutex> lock(*configMutex);
        engineFs = fs;
    }

    void AssetBuilderManager::OnAssetManagerDestroyed(const AssetManager *assetManager)
    {
        if (assetManager == nullptr) {
            return;
        }
        std::lock_guard<std::mutex> mountLock(mountMutex);
        mountedHostTargets.erase(const_cast<AssetManager *>(assetManager));
    }

    void AssetBuilderManager::ApplyTargetMountLocked(AssetManager        &assetManager,
                                                     const std::string   &canonicalTarget,
                                                     const std::string   &activeHostTarget,
                                                     const FileSystemPtr &targetFs)
    {
        const bool isHostTarget = activeHostTarget.empty() || ToLowerAscii(canonicalTarget) == ToLowerAscii(activeHostTarget);
        if (isHostTarget) {
            if (const auto prevIt = mountedHostTargets.find(&assetManager);
                prevIt != mountedHostTargets.end() && !prevIt->second.target.empty() &&
                ToLowerAscii(prevIt->second.target) != ToLowerAscii(canonicalTarget)) {
                const std::string prevHost = prevIt->second.target;
                FileSystemPtr     prevFs   = assetManager.GetBundleFileSystem(prevHost);
                if (!prevFs) {
                    if (const auto fsIt = targetOutputFsMap.find(prevHost); fsIt != targetOutputFsMap.end()) {
                        prevFs = fsIt->second;
                    }
                }
                assetManager.UnmountProductBundle(prevHost);
                if (prevFs) {
                    assetManager.RegisterCookOutputTarget(prevHost, prevFs);
                }
            }
            assetManager.MountOrReplaceProductBundle(targetFs, canonicalTarget);
            mountedHostTargets[&assetManager] = {assetManager.lifetimeToken, canonicalTarget};
            return;
        }

        // Foreign target: never mount into runtime bundles; keep accessible only via explicit-key cookOutputTargets.
        assetManager.UnmountProductBundle(canonicalTarget);
        auto &tracked    = mountedHostTargets[&assetManager];
        tracked.lifetime = assetManager.lifetimeToken;
        if (!tracked.target.empty() && ToLowerAscii(tracked.target) == ToLowerAscii(canonicalTarget)) {
            tracked.target.clear();
        }
        assetManager.RegisterCookOutputTarget(canonicalTarget, targetFs);
    }

    FileSystemPtr AssetBuilderManager::EnsureTargetOutputFsLocked(const std::string   &target,
                                                                  AssetManager        &assetManager,
                                                                  const FileSystemPtr &overrideFs)
    {
        if (target.empty()) {
            return {};
        }
        NativeFileSystemPtr workspaceRoot;
        std::string         canonicalTarget;
        std::string         activeHostTarget;
        {
            std::lock_guard<std::mutex> cfgLock(*configMutex);
            workspaceRoot   = workSpaceFs;
            canonicalTarget = config.ResolveCanonicalTarget(target);
            if (canonicalTarget.empty()) {
                canonicalTarget = target;
            }
            if (!config.GetActivePlatform().empty()) {
                activeHostTarget = config.ResolveCanonicalTarget(config.GetActivePlatform());
                if (activeHostTarget.empty() && config.Empty()) {
                    activeHostTarget = config.GetActivePlatform();
                }
            }
        }

        FileSystemPtr targetFs = overrideFs;
        if (!targetFs) {
            if (const auto it = targetOutputFsMap.find(canonicalTarget); it != targetOutputFsMap.end() && it->second) {
                targetFs = it->second;
            } else {
                if (!workspaceRoot) {
                    return {};
                }
                const auto intermediate = workspaceRoot->CreateSubSystem("Intermediate", true);
                if (!intermediate) {
                    return {};
                }
                const auto cookedRoot = intermediate->CreateSubSystem("cooked", true);
                if (!cookedRoot) {
                    return {};
                }
                targetFs = cookedRoot->CreateSubSystem(canonicalTarget, true);
                if (!targetFs) {
                    return {};
                }
            }
        }

        targetOutputFsMap[canonicalTarget] = targetFs;
        ApplyTargetMountLocked(assetManager, canonicalTarget, activeHostTarget, targetFs);
        return targetFs;
    }

    void AssetBuilderManager::SyncHostTargetMountsLocked(const NativeFileSystemPtr &workspaceRoot, const std::string &activeTarget)
    {
        if (activeTarget.empty()) {
            return;
        }

        FileSystemPtr newTargetFs;
        if (const auto it = targetOutputFsMap.find(activeTarget); it != targetOutputFsMap.end() && it->second) {
            newTargetFs = it->second;
        } else {
            const std::string lowerActive = ToLowerAscii(activeTarget);
            for (const auto &[key, fs] : targetOutputFsMap) {
                if (fs && ToLowerAscii(key) == lowerActive) {
                    newTargetFs = fs;
                    break;
                }
            }
        }
        if (!newTargetFs && workspaceRoot) {
            const auto intermediate = workspaceRoot->CreateSubSystem("Intermediate", true);
            const auto cookedRoot   = intermediate ? intermediate->CreateSubSystem("cooked", true) : FileSystemPtr{};
            newTargetFs             = cookedRoot ? cookedRoot->CreateSubSystem(activeTarget, true) : FileSystemPtr{};
            if (newTargetFs) {
                targetOutputFsMap[activeTarget] = newTargetFs;
            }
        }

        std::vector<AssetManager *> liveManagers;
        liveManagers.reserve(mountedHostTargets.size() + 1);
        for (auto it = mountedHostTargets.begin(); it != mountedHostTargets.end();) {
            if (it->first == nullptr || it->second.lifetime.expired()) {
                it = mountedHostTargets.erase(it);
                continue;
            }
            liveManagers.push_back(it->first);
            ++it;
        }

        if (workspaceRoot) {
            if (auto *globalAm = AssetManager::Get(); globalAm != nullptr) {
                if (std::find(liveManagers.begin(), liveManagers.end(), globalAm) == liveManagers.end()) {
                    liveManagers.push_back(globalAm);
                }
            }
        }

        for (AssetManager *am : liveManagers) {
            const auto prevIt = mountedHostTargets.find(am);
            if (prevIt != mountedHostTargets.end() && !prevIt->second.target.empty() &&
                ToLowerAscii(prevIt->second.target) != ToLowerAscii(activeTarget)) {
                const std::string prevHost = prevIt->second.target;
                FileSystemPtr     prevFs   = am->GetBundleFileSystem(prevHost);
                if (!prevFs) {
                    if (const auto fsIt = targetOutputFsMap.find(prevHost); fsIt != targetOutputFsMap.end()) {
                        prevFs = fsIt->second;
                    }
                }
                am->UnmountProductBundle(prevHost);
                if (prevFs) {
                    am->RegisterCookOutputTarget(prevHost, prevFs);
                }
                prevIt->second.target.clear();
            }
            FileSystemPtr amTargetFs = am->GetBundleFileSystem(activeTarget);
            if (!amTargetFs) {
                amTargetFs = newTargetFs;
            }
            if (amTargetFs) {
                am->MountOrReplaceProductBundle(amTargetFs, activeTarget);
                mountedHostTargets[am] = {am->lifetimeToken, activeTarget};
            }
        }
    }

    FileSystemPtr AssetBuilderManager::EnsureTargetOutputFs(const std::string &target)
    {
        auto *assetManager = AssetManager::Get();
        if (assetManager == nullptr) {
            return {};
        }
        return EnsureTargetOutputFs(target, *assetManager, {});
    }

    FileSystemPtr AssetBuilderManager::EnsureTargetOutputFs(const std::string   &target,
                                                            AssetManager        &assetManager,
                                                            const FileSystemPtr &overrideFs)
    {
        std::lock_guard<std::mutex> mountLock(mountMutex);
        return EnsureTargetOutputFsLocked(target, assetManager, overrideFs);
    }

    FileSystemPtr AssetBuilderManager::GetTargetOutputFs(const std::string &target) const
    {
        if (target.empty()) {
            return {};
        }
        std::lock_guard<std::mutex> mountLock(mountMutex);
        std::string                 canonicalTarget;
        {
            std::lock_guard<std::mutex> cfgLock(*configMutex);
            canonicalTarget = config.ResolveCanonicalTarget(target);
        }
        if (canonicalTarget.empty()) {
            canonicalTarget = target;
        }
        if (const auto it = targetOutputFsMap.find(canonicalTarget); it != targetOutputFsMap.end()) {
            return it->second;
        }
        const std::string lower = ToLowerAscii(canonicalTarget);
        for (const auto &[key, fs] : targetOutputFsMap) {
            if (ToLowerAscii(key) == lower) {
                return fs;
            }
        }
        return {};
    }

    bool AssetBuilderManager::ReloadCookConfig(std::string *error)
    {
        NativeFileSystemPtr engineRoot;
        NativeFileSystemPtr workspaceRoot;
        std::string         previousPlatform;
        {
            std::lock_guard<std::mutex> lock(*configMutex);
            engineRoot       = engineFs;
            workspaceRoot    = workSpaceFs;
            previousPlatform = config.GetActivePlatform();
        }
        const auto engineConfigs  = engineRoot ? engineRoot->CreateSubSystem("configs", false) : FileSystemPtr{};
        const auto projectConfigs = workspaceRoot ? workspaceRoot->CreateSubSystem("configs", false) : FileSystemPtr{};

        CookConfig  parsed;
        parsed.SetActivePlatform(previousPlatform);
        std::string localError;
        if (!parsed.LoadLayered(engineConfigs, projectConfigs, &localError)) {
            if (error != nullptr) {
                *error = localError;
            }
            LOG_E(TAG, "Failed to load cook_targets.jsonc: %s", localError.c_str());
            return false;
        }

        {
            std::shared_lock<std::shared_mutex> bLock(builderMutex);
            if (!parsed.ValidateDomains(assetBuilders, localError)) {
                if (error != nullptr) {
                    *error = localError;
                }
                LOG_E(TAG, "Invalid cook_targets.jsonc domain settings: %s", localError.c_str());
                return false;
            }
        }

        const std::vector<NativeFileSystemPtr> roots{engineRoot, workspaceRoot};
        const std::vector<FilePath>            configFiles{FilePath(CookConfig::CONFIG_FILENAME)};
        std::string                            fingerprint;
        const bool                             captured = static_cast<bool>(CaptureCookConfiguration(roots, configFiles, fingerprint));
        {
            std::lock_guard<std::mutex> lock(*configMutex);
            loadedConfigFilesValid  = captured;
            loadedConfigFingerprint = std::move(fingerprint);
        }
        SetCookConfig(std::move(parsed));
        return true;
    }

    void AssetBuilderManager::SetCookConfig(CookConfig c)
    {
        std::lock_guard<std::mutex> mountLock(mountMutex);
        std::string                 activeTarget;
        NativeFileSystemPtr         workspaceRoot;
        {
            std::lock_guard<std::mutex> lock(*configMutex);
            config = std::move(c);
            configRevision->fetch_add(1, std::memory_order_acq_rel);
            workspaceRoot = workSpaceFs;
            if (!config.GetActivePlatform().empty()) {
                activeTarget = config.ResolveCanonicalTarget(config.GetActivePlatform());
                if (activeTarget.empty() && config.Empty()) {
                    activeTarget = config.GetActivePlatform();
                }
            }
        }
        SyncHostTargetMountsLocked(workspaceRoot, activeTarget);
    }

    void AssetBuilderManager::SetActivePlatform(std::string platform)
    {
        std::lock_guard<std::mutex> mountLock(mountMutex);
        std::string                 activeTarget;
        NativeFileSystemPtr         workspaceRoot;
        {
            std::lock_guard<std::mutex> lock(*configMutex);
            config.SetActivePlatform(std::move(platform));
            configRevision->fetch_add(1, std::memory_order_acq_rel);
            workspaceRoot = workSpaceFs;
            if (!config.GetActivePlatform().empty()) {
                activeTarget = config.ResolveCanonicalTarget(config.GetActivePlatform());
                if (activeTarget.empty() && config.Empty()) {
                    activeTarget = config.GetActivePlatform();
                }
            }
        }
        SyncHostTargetMountsLocked(workspaceRoot, activeTarget);
    }

    bool AssetBuilderManager::SetWorkSpaceFs(const NativeFileSystemPtr &fs, std::string *error)
    {
        if (!fs) {
            if (error != nullptr) {
                *error = "Workspace filesystem is null";
            }
            return false;
        }
        {
            std::lock_guard<std::mutex>                    mountLock(mountMutex);
            std::unordered_map<std::string, FileSystemPtr> oldTargets;
            oldTargets.swap(targetOutputFsMap);
            {
                std::lock_guard<std::mutex> lock(*configMutex);
                workSpaceFs = fs;
            }
            std::vector<AssetManager *> liveManagers;
            liveManagers.reserve(mountedHostTargets.size() + 1);
            for (auto it = mountedHostTargets.begin(); it != mountedHostTargets.end();) {
                if (it->first == nullptr || it->second.lifetime.expired()) {
                    it = mountedHostTargets.erase(it);
                    continue;
                }
                liveManagers.push_back(it->first);
                ++it;
            }
            if (auto *globalAm = AssetManager::TryGet(); globalAm != nullptr) {
                if (std::find(liveManagers.begin(), liveManagers.end(), globalAm) == liveManagers.end()) {
                    liveManagers.push_back(globalAm);
                }
            }
            for (AssetManager *am : liveManagers) {
                if (const auto prevIt = mountedHostTargets.find(am); prevIt != mountedHostTargets.end() && !prevIt->second.target.empty()) {
                    am->UnmountProductBundle(prevIt->second.target);
                    prevIt->second.target.clear();
                }
                for (const auto &[oldKey, oldFs] : oldTargets) {
                    (void)oldFs;
                    am->UnregisterCookOutputTarget(oldKey);
                }
            }
        }

        AssetDdcConfig ddcCfg = assetDdc.GetConfig();
        if (const char *envDdc = std::getenv("SKY_ASSET_DDC_DIR"); envDdc != nullptr && envDdc[0] != '\0') {
            ddcCfg.rootDir = FilePath(envDdc);
        } else {
            ddcCfg.rootDir = fs->GetPath() / FilePath("cache/ddc");
        }
        assetDdc.Configure(std::move(ddcCfg));

        return ReloadCookConfig(error);
    }

    void AssetBuilderManager::RegisterBuilder(AssetBuilder *builder)
    {
        if (builder == nullptr) {
            return;
        }
        std::unique_lock<std::shared_mutex> lock(builderMutex);
        assetBuilders.emplace_back(builder);
        const auto &extensions = builder->GetExtensions();
        for (const auto &ext : extensions) {
            assetBuilderMap[ToLowerAscii(ext)] = assetBuilders.back().get();
        }
    }

    void AssetBuilderManager::UnRegisterBuilder(AssetBuilder *builder)
    {
        if (builder == nullptr) {
            return;
        }
        {
            std::unique_lock<std::shared_mutex> lock(builderMutex);
            for (auto iter = assetBuilderMap.begin(); iter != assetBuilderMap.end();) {
                if (iter->second == builder) {
                    iter = assetBuilderMap.erase(iter);
                } else {
                    ++iter;
                }
            }
        }
        AssetExecutor::Get()->WaitForAll();
        std::unique_lock<std::shared_mutex> lock(builderMutex);
        const auto iter = std::find_if(assetBuilders.begin(), assetBuilders.end(), [builder](const auto &val) { return builder == val.get(); });
        if (iter != assetBuilders.end()) {
            assetBuilders.erase(iter);
        }
    }

    ProductStatus AssetBuilderManager::PrepareRequest(const Uuid &uuid, const std::string &target, AssetBuildRequest &out, AssetDataBase *database)
    {
        auto             *db = database ? database : AssetDataBase::Get();
        AssetBuildRequest request;
        if (const auto status = db->PrepareBuildInput(uuid, request); !status) {
            return status;
        }
        struct ConfigGuard final : AssetPublicationGuard {
            std::shared_ptr<const AssetPublicationGuard> source;
            std::shared_ptr<std::atomic<uint64_t>>       revision;
            uint64_t                                     expected = 0;
            std::shared_ptr<std::mutex>                  mutex;
            std::vector<NativeFileSystemPtr>             roots;
            std::vector<FilePath>                        inputs;
            std::string                                  fingerprint;
            std::vector<ExtraInputRef>                   extraInputs;
            std::string                                  extraFingerprint;
            ProductStatus                                CheckConfiguration() const
            {
                if (revision->load(std::memory_order_acquire) != expected) {
                    return {ProductError::Stale, "Cook configuration changed"};
                }
                std::string current;
                if (const auto status = CaptureCookConfiguration(roots, inputs, current); !status) {
                    return status;
                }
                if (current != fingerprint) {
                    return {ProductError::Stale, "Cook configuration files changed; reload cook_targets.jsonc"};
                }
                if (!extraInputs.empty()) {
                    std::string currentExtra;
                    if (const auto status = CaptureExtraInputs(extraInputs, currentExtra); !status) {
                        return status;
                    }
                    if (currentExtra != extraFingerprint) {
                        return {ProductError::Stale, "Additional cook input files changed"};
                    }
                }
                return {};
            }
            ProductStatus CheckSource(const Uuid &id, const FileSystemPtr &fs, const FilePath &path) const override
            {
                if (const auto status = CheckConfiguration(); !status) {
                    return status;
                }
                return source->CheckSource(id, fs, path);
            }
            ProductStatus Acquire(std::unique_ptr<AssetPublicationScope> &scope) const override
            {
                struct Scope final : AssetPublicationScope {
                    std::unique_lock<std::mutex>           lock;
                    std::unique_ptr<AssetPublicationScope> source;
                    explicit Scope(std::mutex &m) : lock(m)
                    {
                    }
                };
                auto held = std::make_unique<Scope>(*mutex);
                if (const auto status = CheckConfiguration(); !status) {
                    return status;
                }
                auto result = source->Acquire(held->source);
                if (result && revision->load(std::memory_order_acquire) != expected) {
                    scope.reset();
                    return {ProductError::Stale, "Cook configuration changed"};
                }
                if (result) {
                    scope = std::move(held);
                }
                return result;
            }
        };
        const auto guard = std::make_shared<ConfigGuard>();
        guard->source    = request.publication;
        guard->revision  = configRevision;
        guard->mutex     = configMutex;

        std::vector<uint8_t> canonicalSettingsBytes;
        {
            std::lock_guard<std::mutex>         cfgLock(*configMutex);
            std::shared_lock<std::shared_mutex> bLock(builderMutex);
            if (!loadedConfigFilesValid) {
                return {ProductError::Stale, "Cook configuration changed while loading; reload cook_targets.jsonc"};
            }
            guard->expected    = configRevision->load(std::memory_order_acquire);
            guard->roots       = {engineFs, workSpaceFs};
            guard->inputs      = {FilePath(CookConfig::CONFIG_FILENAME)};
            guard->fingerprint = loadedConfigFingerprint;

            const std::string resolvedTarget = target.empty() ? config.ResolveTarget(request.cookJson) : config.ResolveCanonicalTarget(target);
            request.target                   = resolvedTarget.empty() ? target : resolvedTarget;
            request.settings                  = config.GetTargetSettings(request.cookJson, request.target);

            const auto bIter = assetBuilderMap.find(request.assetInfo->ext);
            if (bIter != assetBuilderMap.end() && bIter->second != nullptr) {
                std::string settingsErr;
                if (!bIter->second->ResolveSettings(config, request.target, request.cookJson, request.resolvedSettings, settingsErr)) {
                    return {ProductError::InvalidData, settingsErr};
                }
                (void)bIter->second->SerializeCanonicalSettings(request.resolvedSettings, canonicalSettingsBytes);
            }
        }
        {
            std::shared_lock<std::shared_mutex> bLock(builderMutex);
            const auto                          bIter = assetBuilderMap.find(request.assetInfo->ext);
            if (bIter != assetBuilderMap.end() && bIter->second != nullptr) {
                const auto snapshot = db->CaptureSource(uuid);
                if (!snapshot.filesystem || !snapshot.source || snapshot.source->path != request.assetInfo->path) {
                    return {ProductError::Stale, "Cook source changed before build inputs were gathered"};
                }
                SourceReadView     view{snapshot.filesystem, request.assetInfo->path, request.assetInfo->mount, uuid, db, request.file};
                BuildInputManifest manifest;
                if (const auto status = bIter->second->GatherBuildInputs(view, manifest); !status) {
                    return status;
                }
                std::vector<ExtraInputRef> extra;
                extra.reserve(manifest.auxiliaryFiles.size() + manifest.upstreamSources.size());
                for (const auto &aux : manifest.auxiliaryFiles) {
                    std::string norm;
                    if (!NormalizeLogicalPath(aux.GetStr(), norm)) {
                        return {ProductError::InvalidData, "Invalid auxiliary build input path: " + aux.GetStr()};
                    }
                    extra.push_back({snapshot.filesystem, FilePath(norm), "aux:" + norm});
                }
                for (const auto &srcUuid : manifest.upstreamSources) {
                    if (!srcUuid || srcUuid == uuid) {
                        continue;
                    }
                    const auto upSnap = db->CaptureSource(srcUuid);
                    if (!upSnap.filesystem || !upSnap.source) {
                        continue;
                    }
                    extra.push_back({upSnap.filesystem, upSnap.source->path, "src:" + srcUuid.ToString()});
                }
                std::sort(extra.begin(), extra.end(), [](const ExtraInputRef &a, const ExtraInputRef &b) { return a.key < b.key; });
                extra.erase(std::unique(extra.begin(), extra.end(), [](const ExtraInputRef &a, const ExtraInputRef &b) { return a.key == b.key; }),
                            extra.end());
                if (!extra.empty()) {
                    if (const auto status = CaptureExtraInputs(extra, guard->extraFingerprint); !status) {
                        return status;
                    }
                    guard->extraInputs = std::move(extra);
                }
                for (const auto &depId : manifest.upstreamProducts) {
                    if (depId && depId != uuid &&
                        std::find(request.assetInfo->dependencies.begin(), request.assetInfo->dependencies.end(), depId) ==
                            request.assetInfo->dependencies.end()) {
                        request.assetInfo->dependencies.push_back(depId);
                    }
                }
                for (const auto &depId : manifest.upstreamSources) {
                    if (depId && depId != uuid &&
                        std::find(request.assetInfo->dependencies.begin(), request.assetInfo->dependencies.end(), depId) ==
                            request.assetInfo->dependencies.end()) {
                        request.assetInfo->dependencies.push_back(depId);
                    }
                }
            }
        }
        AppendBuildKey(request.inputFingerprint, guard->fingerprint);
        if (!guard->extraFingerprint.empty()) {
            AppendBuildKey(request.inputFingerprint, guard->extraFingerprint);
        }
        AppendBuildKey(request.inputFingerprint, request.target);
        if (!canonicalSettingsBytes.empty()) {
            AppendBuildKey(request.inputFingerprint, AssetDdc::Sha256Hex(canonicalSettingsBytes));
        }
        for (const auto &[key, value] : request.settings) {
            AppendBuildKey(request.inputFingerprint, key);
            AppendBuildKey(request.inputFingerprint, value);
        }
        request.publication   = guard;
        request.localRevision = std::to_string(guard->expected) + ":" + std::to_string(request.sourceRevision);
        out                   = std::move(request);
        return {};
    }

    void AssetBuilderManager::BuildRequest(const Uuid &uuid, const std::string &target, BuildCompletion onFinished)
    {
        Uuid owner;
        if (!AssetDataBase::Get()->GetOwner(uuid, owner)) {
            EmitBuildResult(MakeBuildFailure(uuid, target, "source or generated child is unavailable"), onFinished);
            return;
        }
        if (owner != uuid) {
            BuildRequest(owner, target, [uuid, target, onFinished = std::move(onFinished)](const AssetBuildResult &ownerResult) {
                auto result = ownerResult;
                result.uuid = uuid;
                if (result.retCode == AssetBuildRetCode::SUCCESS &&
                    (!AssetDataBase::Get()->Exists(uuid) || !AssetManager::Get()->HasProduct(uuid, target))) {
                    result = MakeBuildFailure(uuid, target, "owner cook did not produce the requested child");
                }
                EmitBuildResult(result, onFinished);
            });
            return;
        }
        AssetBuildRequest request;
        if (const auto status = PrepareRequest(uuid, target, request); !status) {
            EmitBuildResult(MakeBuildFailure(uuid, target, status.Describe()), onFinished);
            return;
        }
        BuildRequest(request, std::move(onFinished));
    }

    void AssetBuilderManager::BuildRequest(const AssetBuildRequest &request, BuildCompletion onFinished)
    {
        if (!request.assetInfo) {
            EmitBuildResult(MakeBuildFailure({}, request.target, "cook request has no source"), onFinished);
            return;
        }

        const auto key = request.assetInfo->uuid.ToString() + "#" + request.target + "#" + request.inputFingerprint + "#" + request.localRevision;
        {
            std::lock_guard<std::mutex> lock(pendingMutex);
            const auto [entry, inserted] = pendingBuilds.try_emplace(key);
            if (onFinished) {
                entry->second.emplace_back(std::move(onFinished));
            }
            if (!inserted) {
                return;
            }
        }
        const auto executionKey = key + "#" + Uuid::Create().ToString();
        auto       build        = request;
        build.assetInfo         = request.assetInfo->Clone();
        AssetExecutor::Get()->PushCookTask(executionKey, [this, request = std::move(build), key]() {
            AssetBuildResult result = {};
            result.uuid             = request.assetInfo->uuid;
            result.target           = request.target;
            AssetBuilder *builder   = QueryBuilder(request.assetInfo->ext);
            if (builder == nullptr) {
                result = MakeBuildFailure(request.assetInfo->uuid, request.target, "no builder for extension '" + request.assetInfo->ext + "'");
            } else {
                builder->Request(request, result);
            }
            if (result.retCode == AssetBuildRetCode::SUCCESS) {
                if (const bool published = AssetDataBase::Get()->SetBuildDependencies(request); request.publication && !published) {
                    result = MakeBuildFailure(result.uuid, result.target, "Cook source changed before dependency publication");
                }
            }
            std::vector<BuildCompletion> subscribers;
            {
                std::lock_guard<std::mutex> lock(pendingMutex);
                const auto                  found = pendingBuilds.find(key);
                if (found != pendingBuilds.end()) {
                    subscribers = std::move(found->second);
                    pendingBuilds.erase(found);
                }
            }
            EmitBuildResult(result, [&subscribers](const AssetBuildResult &completed) {
                for (const auto &subscriber : subscribers) {
                    subscriber(completed);
                }
            });
        });
    }

    void AssetBuilderManager::RequestCook(const Uuid &uuid, const std::string &target, BuildCompletion onFinished)
    {
        BuildRequest(uuid, target, std::move(onFinished));
    }

} // namespace sky
