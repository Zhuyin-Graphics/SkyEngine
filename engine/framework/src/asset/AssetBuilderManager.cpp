//
// Created by blues on 2024/6/21.
//

#include <framework/asset/AssetBuilderManager.h>

#include <core/file/FileIO.h>
#include <core/logger/Logger.h>
#include <core/platform/Platform.h>
#include <core/thread/ThreadDispatcher.h>
#include <core/util/String.h>
#include <framework/asset/AssetDataBase.h>
#include <framework/asset/AssetEvent.h>
#include <framework/asset/AssetExecutor.h>
#include <framework/asset/AssetManager.h>
#include <framework/asset/CookEngine.h>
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

        std::string ResolveActiveHostTargetLocked(const CookConfig &config)
        {
            if (config.GetActivePlatform().empty()) {
                return {};
            }
            std::string active = config.ResolveCanonicalTarget(config.GetActivePlatform());
            if (active.empty() && config.Empty()) {
                active = config.GetActivePlatform();
            }
            return active;
        }

        FileSystemPtr FindTargetOutputFsLocked(const std::unordered_map<std::string, FileSystemPtr> &targetOutputFsMap,
                                               const std::string                                    &canonicalTarget,
                                               bool                                                  caseInsensitive = true)
        {
            if (const auto it = targetOutputFsMap.find(canonicalTarget); it != targetOutputFsMap.end() && it->second) {
                return it->second;
            }
            if (caseInsensitive) {
                const std::string lower = ToLowerAscii(canonicalTarget);
                for (const auto &[key, fs] : targetOutputFsMap) {
                    if (fs && ToLowerAscii(key) == lower) {
                        return fs;
                    }
                }
            }
            return {};
        }

        FileSystemPtr CreateTargetOutputFsLocked(const NativeFileSystemPtr &workspaceRoot, const std::string &targetName)
        {
            if (!workspaceRoot) {
                return {};
            }
            const auto intermediate = workspaceRoot->CreateSubSystem("Intermediate", true);
            const auto cookedRoot   = intermediate ? intermediate->CreateSubSystem("cooked", true) : FileSystemPtr{};
            return cookedRoot ? cookedRoot->CreateSubSystem(targetName, true) : FileSystemPtr{};
        }

        template <typename TrackedMap>
        std::vector<AssetManager *> CollectLiveManagersLocked(TrackedMap &mountedHostTargets, AssetManager *extraGlobal)
        {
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
            if (extraGlobal != nullptr && std::find(liveManagers.begin(), liveManagers.end(), extraGlobal) == liveManagers.end()) {
                liveManagers.push_back(extraGlobal);
            }
            return liveManagers;
        }

        template <typename TrackedMap>
        void DemoteHostTargetLocked(TrackedMap                                           &mountedHostTargets,
                                    const std::unordered_map<std::string, FileSystemPtr> &targetOutputFsMap,
                                    AssetManager                                         &assetManager,
                                    std::string_view                                      incomingTarget)
        {
            const auto prevIt = mountedHostTargets.find(&assetManager);
            if (prevIt == mountedHostTargets.end() || prevIt->second.target.empty() ||
                ToLowerAscii(prevIt->second.target) == ToLowerAscii(incomingTarget)) {
                return;
            }
            const std::string prevHost = prevIt->second.target;
            FileSystemPtr     prevFs   = assetManager.GetBundleFileSystem(prevHost);
            if (!prevFs) {
                prevFs = FindTargetOutputFsLocked(targetOutputFsMap, prevHost, false);
            }
            assetManager.UnmountProductBundle(prevHost);
            if (prevFs) {
                assetManager.RegisterCookOutputTarget(prevHost, prevFs);
            }
            prevIt->second.target.clear();
        }

        template <typename MutateFn, typename SyncFn>
        void UpdateConfigAndSyncMounts(std::mutex                &mountMutex,
                                       std::mutex                &configMutex,
                                       std::atomic<uint64_t>     &configRevision,
                                       const NativeFileSystemPtr &workSpaceFs,
                                       CookConfig                &config,
                                       MutateFn                 &&mutate,
                                       SyncFn                   &&sync)
        {
            std::lock_guard<std::mutex> mountLock(mountMutex);
            std::string                 activeTarget;
            NativeFileSystemPtr         workspaceRoot;
            {
                std::lock_guard<std::mutex> lock(configMutex);
                mutate(config);
                configRevision.fetch_add(1, std::memory_order_acq_rel);
                workspaceRoot = workSpaceFs;
                activeTarget  = ResolveActiveHostTargetLocked(config);
            }
            sync(workspaceRoot, activeTarget);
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
            DemoteHostTargetLocked(mountedHostTargets, targetOutputFsMap, assetManager, canonicalTarget);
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
            activeHostTarget = ResolveActiveHostTargetLocked(config);
        }

        if (!overrideFs && !canonicalTarget.empty()) {
            const FileSystemPtr explicitFs = assetManager.FindExplicitBundleFs(canonicalTarget);
            const auto          mappedIt   = targetOutputFsMap.find(canonicalTarget);
            if (explicitFs && (mappedIt == targetOutputFsMap.end() || mappedIt->second.Get() != explicitFs.Get())) {
                return explicitFs;
            }
        }

        FileSystemPtr targetFs = overrideFs;
        if (!targetFs) {
            targetFs = FindTargetOutputFsLocked(targetOutputFsMap, canonicalTarget, false);
        }
        if (!targetFs) {
            targetFs = CreateTargetOutputFsLocked(workspaceRoot, canonicalTarget);
            if (!targetFs) {
                return {};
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

        FileSystemPtr newTargetFs = FindTargetOutputFsLocked(targetOutputFsMap, activeTarget, true);
        if (!newTargetFs) {
            newTargetFs = CreateTargetOutputFsLocked(workspaceRoot, activeTarget);
            if (newTargetFs) {
                targetOutputFsMap[activeTarget] = newTargetFs;
            }
        }

        const auto liveManagers = CollectLiveManagersLocked(mountedHostTargets, workspaceRoot ? AssetManager::Get() : nullptr);
        for (AssetManager *am : liveManagers) {
            DemoteHostTargetLocked(mountedHostTargets, targetOutputFsMap, *am, activeTarget);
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
        return FindTargetOutputFsLocked(targetOutputFsMap, canonicalTarget, true);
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

        SetCookConfig(std::move(parsed));
        return true;
    }

    void AssetBuilderManager::SetCookConfig(CookConfig c)
    {
        UpdateConfigAndSyncMounts(
            mountMutex, *configMutex, *configRevision, workSpaceFs, config,
            [&](CookConfig &cfg) { cfg = std::move(c); },
            [this](const NativeFileSystemPtr &ws, const std::string &active) { SyncHostTargetMountsLocked(ws, active); });
    }

    void AssetBuilderManager::SetActivePlatform(std::string platform)
    {
        UpdateConfigAndSyncMounts(
            mountMutex, *configMutex, *configRevision, workSpaceFs, config,
            [&](CookConfig &cfg) { cfg.SetActivePlatform(std::move(platform)); },
            [this](const NativeFileSystemPtr &ws, const std::string &active) { SyncHostTargetMountsLocked(ws, active); });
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
            const auto liveManagers = CollectLiveManagersLocked(mountedHostTargets, AssetManager::TryGet());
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

    void AssetBuilderManager::RequestCook(const Uuid &uuid, const std::string &target, BuildCompletion onFinished)
    {
        RequestCookFor(AssetManager::TryGet(), AssetDataBase::TryGet(), uuid, target, std::move(onFinished));
    }

    void AssetBuilderManager::RequestCookFor(AssetManager      *requesterAssets,
                                             AssetDataBase     *requesterDb,
                                             const Uuid        &uuid,
                                             const std::string &target,
                                             BuildCompletion    onFinished)
    {
        AssetManager  *am = requesterAssets != nullptr ? requesterAssets : AssetManager::TryGet();
        AssetDataBase *db = requesterDb != nullptr ? requesterDb : AssetDataBase::TryGet();
        if (!uuid || db == nullptr || am == nullptr) {
            EmitBuildResult(MakeBuildFailure(uuid, target, "source or generated child is unavailable"), onFinished);
            return;
        }

        const std::weak_ptr<int> amLifetime = am->lifetimeToken;
        Uuid                     ownerUuid  = uuid;
        const bool               hasOwner   = db->GetOwner(uuid, ownerUuid) && static_cast<bool>(ownerUuid);
        const Uuid               cookId     = hasOwner ? ownerUuid : uuid;

        if (hasOwner && cookId != uuid) {
            RequestCookFor(am, db, cookId, target,
                           [am, amLifetime, db, uuid, onFinished = std::move(onFinished)](const AssetBuildResult &ownerResult) {
                               auto result = ownerResult;
                               result.uuid = uuid;
                               if (result.retCode == AssetBuildRetCode::SUCCESS || result.retCode == AssetBuildRetCode::SKIPPED) {
                                   const bool hasChild = !amLifetime.expired() && db->Exists(uuid) &&
                                                         (am->HasProduct(uuid, result.target) ||
                                                          (!result.target.empty() && !am->FindExplicitBundleFs(result.target) &&
                                                           am->HasProduct(uuid, {})));
                                   if (!hasChild) {
                                       result = MakeBuildFailure(uuid, result.target, "owner cook did not produce the requested child");
                                   }
                               }
                               EmitBuildResult(result, onFinished);
                           });
            return;
        }

        std::string canonicalTarget;
        if (target.empty()) {
            (void)db->GetTarget(cookId, canonicalTarget);
        } else {
            const CookConfig cookCfg = GetCookConfig();
            canonicalTarget          = cookCfg.ResolveCanonicalTarget(target);
            if (canonicalTarget.empty()) {
                canonicalTarget = target;
            }
        }

        const auto        srcSnap = db->CaptureSource(cookId);
        const uint64_t    cfgRev  = GetConfigRevision();
        const uint64_t    srcRev  = (srcSnap.source && srcSnap.source->revision) ? srcSnap.source->revision->load(std::memory_order_acquire) : 0;
        const std::string key     = std::to_string(reinterpret_cast<uintptr_t>(am)) + ":" + std::to_string(reinterpret_cast<uintptr_t>(db)) + ":" +
                                cookId.ToString() + ":" + canonicalTarget + ":" + std::to_string(cfgRev) + ":" + std::to_string(srcRev);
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

        const std::string executionKey = "request-cook#" + key + "#" + Uuid::Create().ToString();
        AssetExecutor::Get()->PushCookTask(executionKey, [this, am, amLifetime, db, cookId, canonicalTarget, key]() {
            AssetBuildResult result = {};
            result.uuid             = cookId;
            result.target           = canonicalTarget;

            if (amLifetime.expired()) {
                result = MakeBuildFailure(cookId, canonicalTarget, "asset services unavailable during cook");
            } else {
                if (!canonicalTarget.empty()) {
                    (void)EnsureTargetOutputFs(canonicalTarget, *am);
                }

                CookSessionOptions opts;
                opts.target           = canonicalTarget;
                opts.sourceFilter     = {cookId};
                opts.useSourceFilter  = true;
                opts.forceRecook      = false;
                opts.reconcileOrphans = false;
                opts.pruneDdc         = false;
                opts.emitEvents       = false;

                CookEngine              engine(*db, *this, *am, assetDdc);
                const CookSessionReport report = engine.Run(opts);
                if (!report.target.empty()) {
                    result.target = report.target;
                }

                const auto resIt    = report.sourceResults.find(cookId);
                const bool sourceOk = resIt != report.sourceResults.end() &&
                                      (resIt->second == AssetBuildRetCode::SUCCESS || resIt->second == AssetBuildRetCode::SKIPPED);
                if (sourceOk && report.catalogCommitted && report.failedCount == 0 && !report.hasCycle) {
                    result.retCode = AssetBuildRetCode::SUCCESS;
                } else {
                    result.retCode = AssetBuildRetCode::FAILED;
                    if (const auto errIt = report.sourceErrors.find(cookId); errIt != report.sourceErrors.end() && !errIt->second.empty()) {
                        result.error = errIt->second;
                    } else if (!report.catalogError.empty()) {
                        result.error = report.catalogError;
                    } else if (!report.errors.empty()) {
                        result.error = report.errors.back();
                    } else {
                        result.error = "cook failed";
                    }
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
                    if (subscriber) {
                        subscriber(completed);
                    }
                }
            });
        });
    }

} // namespace sky
