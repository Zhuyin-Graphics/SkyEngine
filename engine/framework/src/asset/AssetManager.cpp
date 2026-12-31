//
// Created by blues on 2024/6/16.
//

#include <framework/asset/AssetManager.h>

#include <algorithm>
#include <core/archive/MemoryStreamArchive.h>
#include <core/logger/Logger.h>
#include <core/profile/Profiler.h>
#include <core/thread/ThreadDispatcher.h>
#include <framework/asset/AssetBuilderManager.h>
#include <framework/asset/AssetDependencyProvider.h>
#include <framework/asset/AssetEvent.h>
#include <framework/asset/ISourceCatalog.h>
#include <framework/platform/PlatformBase.h>
#include <framework/serialization/SerializationContext.h>
#include <limits>
#include <queue>

static const char *TAG = "AssetManager";

namespace sky {

    namespace {
        std::string NormalizeLogicalProductPath(std::string_view input)
        {
            if (input.empty() || input.find(':') != std::string_view::npos || input.find('\0') != std::string_view::npos) {
                return {};
            }
            if (input.front() == '/' || input.front() == '\\') {
                return {};
            }
            std::vector<std::string_view> segments;
            size_t                        position = 0;
            while (position < input.size()) {
                const size_t           separator = input.find_first_of("/\\", position);
                const size_t           end       = separator == std::string_view::npos ? input.size() : separator;
                const std::string_view segment   = input.substr(position, end - position);
                if (segment == "..") {
                    if (segments.empty()) {
                        return {};
                    }
                    segments.pop_back();
                } else if (!segment.empty() && segment != ".") {
                    segments.push_back(segment);
                }
                if (separator == std::string_view::npos) {
                    break;
                }
                position = separator + 1;
            }
            std::string normalized;
            for (const auto segment : segments) {
                if (!normalized.empty()) {
                    normalized.push_back('/');
                }
                normalized.append(segment);
            }
            return normalized;
        }
        bool DefaultProductCompression() noexcept
        {
#if defined(SKY_FRAMEWORK_BUILTIN_LZ4)
            return true;
#else
            return false;
#endif
        }
    } // namespace

    AssetManager::AssetManager() : compressProducts(DefaultProductCompression())
    {
    }

    AssetManager::~AssetManager()
    {
        if (auto *builders = AssetBuilderManager::TryGet()) {
            builders->OnAssetManagerDestroyed(this);
        }
    }

    bool AssetManager::ResetRuntimeState()
    {
        std::vector<FilePath> writableRoots;
        {
            std::lock_guard<std::mutex> lock(slotMutex);
            if (!pendingJobs.empty() || !pendingOwners.empty()) {
                return false;
            }
            assets.clear();
            inflightSlots.clear();
            registeredForwardDeps.clear();
            reverseDeps.clear();
            changeFeed.clear();
            assetGenerations.clear();
            resetEpoch = nextAssetGeneration.fetch_add(1, std::memory_order_acq_rel) + 1;
        }
        {
            std::unique_lock<std::shared_mutex> bLock(bundleMutex);
            for (const auto &bundle : bundles) {
                if (bundle && !bundle->IsReadOnly() && bundle->GetFileSystem()) {
                    writableRoots.push_back(bundle->GetFileSystem()->GetPath());
                }
            }
            for (const auto &[key, targetFs] : cookOutputTargets) {
                (void)key;
                if (targetFs && !targetFs->IsReadOnly()) {
                    writableRoots.push_back(targetFs->GetPath());
                }
            }
            bundles.clear();
            cookOutputTargets.clear();
        }
        productCatalogs.Clear();
        if (auto *bulkIo = BulkIoService::TryGet()) {
            bulkIo->EvictAllHandles();
            for (const auto &root : writableRoots) {
                bulkIo->SweepStaleGenerations(root);
            }
        }
        sourceCatalog     = nullptr;
        compressProducts  = DefaultProductCompression();
        compressionMethod = CompressionMethod::LZ4;
        productChangeSerial.fetch_add(1, std::memory_order_release);
        return true;
    }

    uint64_t AssetManager::GetAssetGenerationLocked(const Uuid &uuid) const
    {
        if (!uuid) {
            return 0;
        }
        const auto it = assetGenerations.find(uuid);
        return it != assetGenerations.end() ? it->second : resetEpoch;
    }

    uint64_t AssetManager::GetAssetGeneration(const Uuid &uuid) const
    {
        if (!uuid) {
            return 0;
        }
        std::lock_guard<std::mutex> lock(slotMutex);
        return GetAssetGenerationLocked(uuid);
    }

    void AssetManager::MarkProductsReplacing(std::span<const Uuid> products)
    {
        if (products.empty()) {
            return;
        }
        std::lock_guard<std::mutex> lock(slotMutex);
        for (const auto &id : products) {
            if (id) {
                assetGenerations[id] = nextAssetGeneration.fetch_add(1, std::memory_order_acq_rel) + 1;
            }
        }
    }

    bool AssetManager::ConsumeProductChanges(uint64_t &lastSerial, std::vector<Uuid> &outChanged, std::vector<Uuid> *outDirectChanged) const
    {
        outChanged.clear();
        if (outDirectChanged != nullptr) {
            outDirectChanged->clear();
        }
        if (lastSerial == productChangeSerial.load(std::memory_order_acquire)) {
            return true;
        }
        std::lock_guard<std::mutex> lock(slotMutex);
        const uint64_t              current = productChangeSerial.load(std::memory_order_acquire);
        if (lastSerial == current) {
            return true;
        }
        if (changeFeed.empty() || lastSerial + 1 < changeFeed.front().serial) {
            lastSerial = current;
            return false;
        }
        std::unordered_set<Uuid> unique;
        std::unordered_set<Uuid> uniqueDirect;
        for (const auto &entry : changeFeed) {
            if (entry.serial > lastSerial) {
                for (const auto &id : entry.uuids) {
                    if (unique.insert(id).second) {
                        outChanged.push_back(id);
                    }
                }
                if (outDirectChanged != nullptr) {
                    for (const auto &id : entry.directUuids) {
                        if (uniqueDirect.insert(id).second) {
                            outDirectChanged->push_back(id);
                        }
                    }
                }
            }
        }
        lastSerial = current;
        return true;
    }

    std::vector<FileSystemPtr> AssetManager::SnapshotBundleFileSystems(bool writableOnly) const
    {
        std::vector<FileSystemPtr> result;
        std::shared_lock<std::shared_mutex> bLock(bundleMutex);
        result.reserve(bundles.size());
        for (const auto &bundle : bundles) {
            if (!bundle || !bundle->GetFileSystem()) {
                continue;
            }
            if (writableOnly && bundle->IsReadOnly()) {
                continue;
            }
            result.push_back(bundle->GetFileSystem());
        }
        return result;
    }

    std::vector<FileSystemPtr> AssetManager::SnapshotWritableBundleAndCookFileSystems() const
    {
        std::vector<FileSystemPtr>          result;
        std::unordered_set<const IFileSystem *> seenPtrs;
        std::shared_lock<std::shared_mutex> bLock(bundleMutex);
        result.reserve(bundles.size() + cookOutputTargets.size());
        for (const auto &bundle : bundles) {
            if (!bundle || bundle->IsReadOnly() || !bundle->GetFileSystem()) {
                continue;
            }
            if (seenPtrs.insert(bundle->GetFileSystem().Get()).second) {
                result.push_back(bundle->GetFileSystem());
            }
        }
        for (const auto &[key, targetFs] : cookOutputTargets) {
            (void)key;
            if (!targetFs || targetFs->IsReadOnly()) {
                continue;
            }
            if (seenPtrs.insert(targetFs.Get()).second) {
                result.push_back(targetFs);
            }
        }
        return result;
    }

    bool AssetManager::ReadHeaderAndBindBulk(const Uuid             &uuid,
                                             uint64_t                observedGen,
                                             AssetProductInspection &outHeader,
                                             BulkSliceRef           &outSlice,
                                             BulkBackingTokenPtr    &outToken,
                                             AssetLoadError         &outError,
                                             bool                   &outRetry) const
    {
        outHeader = {};
        outSlice  = {};
        outToken.reset();
        outError = AssetLoadError::None;
        outRetry = false;

        FileSystemPtr       openedBundleFs;
        BulkBackingTokenPtr snapshotToken;
        FilePtr             file = OpenProductForRead(uuid, openedBundleFs, snapshotToken);
        if (!file) {
            snapshotToken.reset();
            outRetry = GetAssetGeneration(uuid) != observedGen;
            outError = AssetLoadError::MissingProduct;
            return false;
        }

        AssetProductInspection header;
        if (!ProductCodec::ReadPrefixAndHeader(file, uuid, header) || !header.payload) {
            file.Reset(nullptr);
            snapshotToken.reset();
            outRetry = GetAssetGeneration(uuid) != observedGen;
            outError = AssetLoadError::CorruptProduct;
            return false;
        }

        if (header.bulkSize != 0) {
            bool bound = false;
            if (snapshotToken) {
                file.Reset(nullptr);
                bound = BulkIoService::Get()->FinalizeLooseSnapshot(snapshotToken, header.bulkOffset, header.bulkSize, header.bulkChecksum,
                                                                    observedGen, outSlice);
                if (bound) {
                    outToken = std::move(snapshotToken);
                } else {
                    snapshotToken.reset();
                }
            } else {
                bound = BulkIoService::Get()->BindProductBulk(openedBundleFs, std::move(file), uuid, header.bulkOffset, header.bulkSize,
                                                              header.bulkChecksum, observedGen, outSlice, outToken);
            }
            if (!bound) {
                outRetry = GetAssetGeneration(uuid) != observedGen;
                outError = AssetLoadError::CorruptProduct;
                return false;
            }
        } else {
            file.Reset(nullptr);
            snapshotToken.reset();
        }

        outHeader = std::move(header);
        return true;
    }

    void AssetManager::RefreshProductIndex()
    {
        for (const auto &bundleFs : SnapshotBundleFileSystems()) {
            productCatalogs.Invalidate(bundleFs);
            (void)productCatalogs.Get(bundleFs);
        }
    }

    void AssetManager::OnCookFinished(const AssetBuildResult &result)
    {
        const bool        cookSucceeded = (result.retCode == AssetBuildRetCode::SUCCESS || result.retCode == AssetBuildRetCode::SKIPPED);
        std::vector<Uuid> members;
        std::vector<Uuid> unnotified;
        {
            std::lock_guard<std::mutex> lock(slotMutex);
            const auto                  pending = pendingOwners.find(result.uuid.ToString() + "#" + result.target);
            if (pending == pendingOwners.end() || pending->second != result.requestId) {
                return;
            }
            pendingOwners.erase(pending);
            bool ownerChecked = false;
            for (const auto &[id, job] : pendingJobs) {
                if (job.owner == result.uuid && job.targets.contains(result.target)) {
                    members.push_back(id);
                    if (cookSucceeded) {
                        if (GetAssetGenerationLocked(id) == job.dispatchGeneration) {
                            unnotified.push_back(id);
                        }
                        if (!ownerChecked) {
                            ownerChecked = true;
                            if (id != result.uuid && GetAssetGenerationLocked(result.uuid) == job.ownerDispatchGeneration) {
                                unnotified.push_back(result.uuid);
                            }
                        }
                    }
                }
            }
        }
        if (sourceCatalog) {
            sourceCatalog->RefreshOwner(result.uuid);
        }
        if (cookSucceeded && !unnotified.empty()) {
            RefreshProductIndex();
            NotifyProductsChanged(unnotified);
        }
        for (const auto &member : members) {
            auto completed = result;
            completed.uuid = member;
            CompleteCookMember(completed);
        }
    }

    void AssetManager::CompleteCookMember(const AssetBuildResult &result)
    {
        constexpr int  MAX_GENERATION_RETRIES = 4;
        const bool     cookSucceeded          = (result.retCode == AssetBuildRetCode::SUCCESS || result.retCode == AssetBuildRetCode::SKIPPED);
        const bool     sourceExists           = !sourceCatalog || sourceCatalog->Exists(result.uuid);
        AssetLoadError failError              = cookSucceeded ? AssetLoadError::MissingProduct : AssetLoadError::CookFailed;

        AssetLoadBarrierPtr completion;
        AssetPtr            placeholder;
        Uuid                owner;
        IStreamArchivePtr   payload;
        BulkSliceRef        bulkSlice;
        BulkBackingTokenPtr bulkToken;
        bool                scheduled = false;

        if (cookSucceeded && sourceExists) {
            for (int attempt = 0; attempt < MAX_GENERATION_RETRIES; ++attempt) {
                const uint64_t         observedGen = GetAssetGeneration(result.uuid);
                AssetProductInspection header;
                BulkSliceRef           candidateSlice;
                BulkBackingTokenPtr    candidateToken;
                AssetLoadError         readErr = AssetLoadError::None;
                bool                   retry   = false;
                if (!ReadHeaderAndBindBulk(result.uuid, observedGen, header, candidateSlice, candidateToken, readErr, retry)) {
                    if (retry) {
                        continue;
                    }
                    if (readErr == AssetLoadError::CorruptProduct) {
                        failError = AssetLoadError::CorruptProduct;
                    }
                    break;
                }

                bool generationMismatch = false;
                bool missingPendingJob  = false;
                {
                    std::lock_guard<std::mutex> lock(slotMutex);
                    const auto                  iter = pendingJobs.find(result.uuid);
                    if (iter == pendingJobs.end() || iter->second.requestId != result.requestId ||
                        !iter->second.targets.contains(result.target)) {
                        missingPendingJob = true;
                    } else if (GetAssetGenerationLocked(result.uuid) != observedGen) {
                        generationMismatch = true;
                    } else {
                        iter->second.targets.erase(result.target);
                        owner       = iter->second.owner;
                        completion  = std::move(iter->second.completion);
                        placeholder = std::move(iter->second.placeholder);
                        pendingJobs.erase(iter);

                        if (!placeholder || placeholder->GetStatus() != AssetBase::Status::LOADING) {
                            break;
                        }
                        if (placeholder->GetType() != Name(header.type.c_str())) {
                            failError = AssetLoadError::TypeMismatch;
                            if (const auto aIt = assets.find(result.uuid); aIt != assets.end() && aIt->second.lock() == placeholder) {
                                assets.erase(aIt);
                            }
                        } else {
                            placeholder->revision        = GetProductChangeSerial() + 1;
                            placeholder->generation      = observedGen;
                            placeholder->dependencies    = header.dependencies;
                            placeholder->dependencyFlags = header.dependencyFlags;
                            UpdateRegisteredDepsLocked(result.uuid, header.dependencies);
                            assets[result.uuid] = placeholder;
                            payload             = std::move(header.payload);
                            bulkSlice           = candidateSlice;
                            bulkToken           = std::move(candidateToken);
                            scheduled           = true;
                        }
                    }
                }
                if (missingPendingJob) {
                    candidateToken.reset();
                    return;
                }
                if (generationMismatch) {
                    candidateToken.reset();
                    continue;
                }
                break;
            }
        }

        if (!scheduled && !placeholder && !completion) {
            std::lock_guard<std::mutex> lock(slotMutex);
            const auto                  iter = pendingJobs.find(result.uuid);
            if (iter == pendingJobs.end()) {
                return;
            }
            if (iter->second.requestId != result.requestId || !iter->second.targets.erase(result.target)) {
                return;
            }
            if (!iter->second.targets.empty()) {
                return;
            }
            owner       = iter->second.owner;
            completion  = std::move(iter->second.completion);
            placeholder = std::move(iter->second.placeholder);
            pendingJobs.erase(iter);
            if (placeholder) {
                if (const auto aIt = assets.find(result.uuid); aIt != assets.end() && aIt->second.lock() == placeholder) {
                    assets.erase(aIt);
                }
            }
        }

        if (scheduled && placeholder) {
            placeholder->BindBulkSlice(bulkSlice, std::move(bulkToken));
            ScheduleAssetDecode(placeholder, std::move(payload), completion);
        } else {
            bulkToken.reset();
            if (placeholder) {
                FinalizeLoad(std::move(placeholder), false, failError, completion);
            } else if (completion) {
                AssetExecutor::Get()->CompleteLoadBarrier(completion);
            }
        }
        if (owner != result.uuid) {
            auto childResult = result;
            if (!scheduled) {
                childResult.retCode = AssetBuildRetCode::FAILED;
                childResult.error   = "owner cook did not produce a readable child product";
            }
            ThreadDispatcher::Get()->PostToMain(
                [childResult]() { AssetEvent::BroadCast(childResult.uuid, &IAssetEvent::OnAssetBuildFinished, childResult); });
        }
    }

    void AssetManager::AddAssetProductBundle(AssetProductBundle *bundle)
    {
        if (!bundle) {
            return;
        }
        const FileSystemPtr    fs  = bundle->GetFileSystem();
        const ProductBundleKey key = bundle->GetKey();
        {
            std::unique_lock<std::shared_mutex> bLock(bundleMutex);
            if (!key.empty()) {
                cookOutputTargets.erase(key);
            }
            bundles.emplace_back(bundle);
        }
        if (fs && !fs->IsReadOnly()) {
            (void)RecoverPendingProductTransaction(fs, true, false);
            BulkIoService::Get()->SweepStaleGenerations(fs->GetPath());
        }
        (void)productCatalogs.Get(fs);
    }

    void AssetManager::MountOrReplaceProductBundle(const FileSystemPtr &fs, const ProductBundleKey &key)
    {
        if (!fs || key.empty()) {
            return;
        }
        FileSystemPtr replacedFs;
        bool          unchanged = false;
        {
            std::unique_lock<std::shared_mutex> bLock(bundleMutex);
            cookOutputTargets.erase(key);
            bool replaced = false;
            for (auto &bundle : bundles) {
                if (bundle && bundle->GetKey() == key) {
                    if (bundle->GetFileSystem().Get() == fs.Get()) {
                        unchanged = true;
                    } else {
                        replacedFs = bundle->GetFileSystem();
                        bundle     = std::make_unique<AssetProductBundle>(fs, key);
                    }
                    replaced = true;
                    break;
                }
            }
            if (!replaced) {
                bundles.emplace_back(std::make_unique<AssetProductBundle>(fs, key));
            }
        }
        if (unchanged) {
            return;
        }
        if (replacedFs) {
            productCatalogs.Invalidate(replacedFs);
        }
        if (!fs->IsReadOnly()) {
            (void)RecoverPendingProductTransaction(fs, true, false);
            BulkIoService::Get()->SweepStaleGenerations(fs->GetPath());
        }
        productCatalogs.Invalidate(fs);
        (void)productCatalogs.Get(fs);
    }

    void AssetManager::UnmountProductBundle(const ProductBundleKey &key)
    {
        if (key.empty()) {
            return;
        }
        std::vector<FileSystemPtr> removed;
        {
            std::unique_lock<std::shared_mutex> bLock(bundleMutex);
            for (auto it = bundles.begin(); it != bundles.end();) {
                if (*it && (*it)->GetKey() == key) {
                    if ((*it)->GetFileSystem()) {
                        removed.push_back((*it)->GetFileSystem());
                    }
                    it = bundles.erase(it);
                } else {
                    ++it;
                }
            }
        }
        for (const auto &fs : removed) {
            productCatalogs.Invalidate(fs);
        }
    }

    void AssetManager::RegisterCookOutputTarget(const ProductBundleKey &key, const FileSystemPtr &fs)
    {
        if (key.empty() || !fs) {
            return;
        }
        bool changed = false;
        {
            std::unique_lock<std::shared_mutex> bLock(bundleMutex);
            auto                               &slot = cookOutputTargets[key];
            if (slot.Get() != fs.Get()) {
                slot    = fs;
                changed = true;
            }
        }
        if (changed && !fs->IsReadOnly()) {
            (void)RecoverPendingProductTransaction(fs, true, false);
            BulkIoService::Get()->SweepStaleGenerations(fs->GetPath());
        }
    }

    void AssetManager::UnregisterCookOutputTarget(const ProductBundleKey &key)
    {
        if (key.empty()) {
            return;
        }
        FileSystemPtr removed;
        {
            std::unique_lock<std::shared_mutex> bLock(bundleMutex);
            if (const auto it = cookOutputTargets.find(key); it != cookOutputTargets.end()) {
                removed = it->second;
                cookOutputTargets.erase(it);
            }
        }
        if (removed) {
            productCatalogs.Invalidate(removed);
        }
    }

    void AssetManager::NotifyProductsPublished(std::span<const Uuid> products, const FileSystemPtr &changedBundleFs)
    {
        if (!products.empty()) {
            NotifyProductsChanged(products, changedBundleFs);
        } else if (changedBundleFs) {
            productCatalogs.Invalidate(changedBundleFs);
            (void)productCatalogs.Get(changedBundleFs);
        }
    }

    AssetPtr AssetManager::FindAsset(const Uuid &uuid) const
    {
        std::lock_guard<std::mutex> lock(slotMutex);
        const auto                  iter = assets.find(uuid);
        if (iter != assets.end()) {
            if (auto res = iter->second.lock(); res) {
                return res;
            }
        }
        return {};
    }

    AssetPtr AssetManager::FindOrCreateAsset(const Uuid &uuid, const Name &type)
    {
        AssetPtr created;
        {
            std::shared_lock<std::shared_mutex> hLock(handlerMutex);
            const auto                          hIter = assetHandlers.find(type);
            if (hIter == assetHandlers.end() || !hIter->second) {
                LOG_E(TAG, "Asset handler not registered asset %s", uuid.ToString().c_str());
                return {};
            }
            created = hIter->second->CreateAsset();
            if (!created) {
                return {};
            }
            created->constructionOwner = hIter->second->constructionOwner;
        }
        // Initialize identity and type completely BEFORE publishing into assets cache.
        created->SetUuid(uuid);
        created->SetType(type);

        std::lock_guard<std::mutex> lock(slotMutex);
        auto                       &ref = assets[uuid];
        if (auto existing = ref.lock(); existing) {
            return existing->GetType() == type ? existing : AssetPtr{};
        }
        ref = created;
        return created;
    }

    ProductStatus
    AssetManager::InspectProduct(const Uuid &uuid, const ProductBundleKey &bundle, AssetProductInspection &out, bool validatePayload) const
    {
        const auto bundleFs = GetBundleFs(bundle);
        if (!uuid || !bundleFs) {
            return {ProductError::NotFound, "product bundle unavailable"};
        }
        const auto file = bundleFs->OpenFile(ProductFilePath(uuid));
        if (!file) {
            return {ProductError::NotFound, "product file unavailable"};
        }
        AssetProductInspection inspected;
        if (const auto status = ProductCodec::VerifyFullProduct(file, uuid, inspected); !status) {
            return status;
        }
        inspected.bulkFile = file;
        if (validatePayload) {
            std::shared_lock<std::shared_mutex> hLock(handlerMutex);
            const auto                          found = assetHandlers.find(Name(inspected.type.c_str()));
            if (found != assetHandlers.end() && found->second && inspected.payload) {
                const auto pos             = inspected.payload->GetStream().tellg();
                auto       validationAsset = found->second->CreateAsset();
                if (!validationAsset) {
                    return {ProductError::InvalidData, "product handler failed to create validation asset"};
                }
                validationAsset->SetUuid(uuid);
                validationAsset->SetType(Name(inspected.type.c_str()));
                if (!found->second->Load(*inspected.payload, validationAsset) ||
                    !found->second->ValidateProductBulk(*validationAsset, inspected.bulkSize)) {
                    return {ProductError::InvalidData, "product payload or bulk layout failed handler validation"};
                }
                inspected.payload->GetStream().clear();
                inspected.payload->GetStream().seekg(pos);
            }
        }
        out = std::move(inspected);
        return {};
    }

    void AssetManager::UpdateRegisteredDepsLocked(const Uuid &id, std::span<const Uuid> deps)
    {
        if (!id) {
            return;
        }
        if (const auto prev = registeredForwardDeps.find(id); prev != registeredForwardDeps.end()) {
            for (const auto &oldDep : prev->second) {
                if (const auto rev = reverseDeps.find(oldDep); rev != reverseDeps.end()) {
                    rev->second.erase(id);
                    if (rev->second.empty()) {
                        reverseDeps.erase(rev);
                    }
                }
            }
            registeredForwardDeps.erase(prev);
        }
        if (deps.empty()) {
            return;
        }
        std::vector<Uuid> uniqueDeps;
        uniqueDeps.reserve(deps.size());
        std::unordered_set<Uuid> seen;
        for (const auto &dep : deps) {
            if (dep && seen.insert(dep).second) {
                uniqueDeps.push_back(dep);
                reverseDeps[dep].insert(id);
            }
        }
        if (!uniqueDeps.empty()) {
            registeredForwardDeps.emplace(id, std::move(uniqueDeps));
        }
    }

    void AssetManager::UnregisterDepsLocked(const Uuid &id)
    {
        UpdateRegisteredDepsLocked(id, {});
    }

    void AssetManager::SweepExpiredAssetsLocked()
    {
        if (assets.size() < 256) {
            return;
        }
        std::erase_if(assets, [](const auto &entry) { return entry.second.expired(); });
    }

    std::shared_ptr<AssetManager::InFlightLoad> AssetManager::AcquireLoadSlot(const Uuid &uuid)
    {
        std::lock_guard<std::mutex> lock(slotMutex);
        auto                       &weak = inflightSlots[uuid];
        auto                        slot = weak.lock();
        if (!slot) {
            slot = std::make_shared<InFlightLoad>();
            weak = slot;
        }
        ++slot->waiters;
        return slot;
    }

    void AssetManager::ReleaseLoadSlot(const Uuid &uuid, const std::shared_ptr<InFlightLoad> &slot)
    {
        std::lock_guard<std::mutex> lock(slotMutex);
        if (slot && slot->waiters > 0) {
            --slot->waiters;
        }
        const auto found = inflightSlots.find(uuid);
        if (found != inflightSlots.end()) {
            const auto locked = found->second.lock();
            if (!locked || (locked == slot && slot->waiters == 0)) {
                inflightSlots.erase(found);
            }
        }
    }

    std::shared_ptr<AssetLoadRequest> AssetManager::LoadAssetAsync(const Uuid &uuid, AssetLoadPolicy policy)
    {
        return LoadAssetAsync(uuid, policy, {});
    }

    std::shared_ptr<AssetLoadRequest>
    AssetManager::LoadAssetAsync(const Uuid &uuid, AssetLoadPolicy policy, AssetLoadCallback onResolved)
    {
        auto request = std::make_shared<AssetLoadRequest>();
        // Runs on ioPool so calling thread performs zero disk I/O and multiple async loads run in parallel.
        AssetExecutor::Get()->SubmitIoTask([this, request, uuid, policy, cb = std::move(onResolved)]() mutable {
            AssetLoadError err   = AssetLoadError::None;
            AssetPtr       asset = LoadAsset(uuid, policy, &err);
            request->asset       = asset;
            request->error       = err;
            request->resolved.store(true, std::memory_order_release);
            if (cb) {
                cb(std::move(asset), err);
            }
        });
        return request;
    }

    AssetPtr AssetManager::LoadAsset(const Uuid &uuid, AssetLoadPolicy policy, AssetLoadError *outError) // NOLINT
    {
        const auto setError = [outError](AssetLoadError err) {
            if (outError != nullptr) {
                *outError = err;
            }
        };
        setError(AssetLoadError::None);

        if (!uuid) {
            setError(AssetLoadError::InvalidUuid);
            return {};
        }

        if (policy == AssetLoadPolicy::AllowCook && sourceCatalog) {
            GeneratedAssetRecord generated;
            if (sourceCatalog->GetGenerated(uuid, generated) && !generated.active) {
                setError(AssetLoadError::InactiveGeneratedProduct);
                return {};
            }
        }

        // Fast path: cache hit without touching disk or per-UUID slot mutex.
        if (auto cached = FindAsset(uuid); cached && (cached->IsLoaded() || cached->GetStatus() == AssetBase::Status::LOADING)) {
            return cached;
        }

        // Coalesce concurrent header reads for the same UUID only; different UUIDs run I/O in parallel.
        struct CookDispatch {
            bool        schedule = false;
            Uuid        owner;
            std::string target;
            Uuid        requestId;
        };

        auto                slot = AcquireLoadSlot(uuid);
        AssetPtr            asset;
        IStreamArchivePtr   payload;
        AssetLoadBarrierPtr loadBarrier;
        CookDispatch        cookDispatch;

        {
            struct SlotReleaseGuard {
                AssetManager                  *manager;
                const Uuid                    &uuid;
                std::shared_ptr<InFlightLoad> &slot;
                ~SlotReleaseGuard()
                {
                    if (slot) {
                        manager->ReleaseLoadSlot(uuid, slot);
                    }
                }
            } slotRelease{this, uuid, slot};

            std::unique_lock<std::mutex> slotLock(slot->mutex);

            constexpr int MAX_GENERATION_RETRIES = 4;
            for (int attempt = 0; attempt < MAX_GENERATION_RETRIES; ++attempt) {
                if (auto cached = FindAsset(uuid); cached && (cached->IsLoaded() || cached->GetStatus() == AssetBase::Status::LOADING)) {
                    return cached;
                }

                const uint64_t         observedGen = GetAssetGeneration(uuid);
                AssetProductInspection header;
                BulkSliceRef           bulkSlice;
                BulkBackingTokenPtr    bulkToken;
                AssetLoadError         readErr = AssetLoadError::None;
                bool                   retry   = false;
                if (!ReadHeaderAndBindBulk(uuid, observedGen, header, bulkSlice, bulkToken, readErr, retry)) {
                    if (retry) {
                        continue;
                    }
                    if (readErr != AssetLoadError::MissingProduct) {
                        setError(readErr);
                        return {};
                    }
                    if (policy != AssetLoadPolicy::AllowCook) {
                        setError(AssetLoadError::MissingProduct);
                        return {};
                    }
                    if (sourceCatalog == nullptr || !sourceCatalog->Exists(uuid)) {
                        LOG_E(TAG, "Asset file missing %s", uuid.ToString().c_str());
                        setError(AssetLoadError::MissingProduct);
                        return {};
                    }
                    std::string type;
                    if (!sourceCatalog->GetType(uuid, type)) {
                        LOG_E(TAG, "No handler type for asset %s", uuid.ToString().c_str());
                        setError(AssetLoadError::MissingHandler);
                        return {};
                    }
                    std::string target;
                    (void)sourceCatalog->GetTarget(uuid, target);
                    Uuid owner;
                    if (!sourceCatalog->GetOwner(uuid, owner)) {
                        setError(AssetLoadError::MissingProduct);
                        return {};
                    }
                    AssetPtr loading = CreateBuildAsset(uuid, Name(type.c_str()));
                    if (!loading) {
                        setError(AssetLoadError::MissingHandler);
                        return {};
                    }

                    bool generationMismatch = false;
                    {
                        std::lock_guard<std::mutex> tableLock(slotMutex);
                        if (GetAssetGenerationLocked(uuid) != observedGen) {
                            generationMismatch = true;
                        } else {
                            if (const auto existingIter = assets.find(uuid); existingIter != assets.end()) {
                                if (auto existing = existingIter->second.lock();
                                    existing &&
                                    (existing->IsLoaded() || existing->GetStatus() == AssetBase::Status::LOADING || pendingJobs.contains(uuid))) {
                                    return existing;
                                }
                            }

                            loading->generation = observedGen;
                            loading->loadError.store(AssetLoadError::None, std::memory_order_release);
                            loading->status.store(AssetBase::Status::LOADING, std::memory_order_release);
                            auto barrier = AssetExecutor::Get()->CreateLoadBarrier();
                            loading->SetWaitHandle(barrier->GetFuture());
                            assets[uuid] = loading;
                            SweepExpiredAssetsLocked();

                            const uint64_t ownerGen            = GetAssetGenerationLocked(owner);
                            const auto     [pending, inserted] = pendingOwners.try_emplace(owner.ToString() + "#" + target, Uuid::Create());
                            cookDispatch                       = {inserted, owner, target, pending->second};
                            pendingJobs[uuid]                  = PendingCook{{target}, std::move(barrier), owner, loading, pending->second,
                                                                             observedGen, ownerGen};
                            asset                              = std::move(loading);
                        }
                    }
                    if (generationMismatch) {
                        continue;
                    }
                    break;
                }

                AssetPtr candidate = CreateBuildAsset(uuid, Name(header.type.c_str()));
                if (!candidate) {
                    bulkToken.reset();
                    setError(AssetLoadError::MissingHandler);
                    return {};
                }

                candidate->revision   = GetProductChangeSerial() + 1;
                candidate->generation = observedGen;
                candidate->BindBulkSlice(bulkSlice, std::move(bulkToken));

                auto barrier = AssetExecutor::Get()->CreateLoadBarrier();
                candidate->loadError.store(AssetLoadError::None, std::memory_order_release);
                candidate->status.store(AssetBase::Status::LOADING, std::memory_order_release);
                candidate->SetWaitHandle(barrier->GetFuture());

                bool generationMatched = false;
                {
                    std::lock_guard<std::mutex> tableLock(slotMutex);
                    if (GetAssetGenerationLocked(uuid) == observedGen) {
                        candidate->dependencies    = header.dependencies;
                        candidate->dependencyFlags = header.dependencyFlags;
                        UpdateRegisteredDepsLocked(uuid, header.dependencies);
                        assets[uuid] = candidate;
                        SweepExpiredAssetsLocked();
                        generationMatched = true;
                    }
                }
                if (!generationMatched) {
                    candidate->ReleaseBulk();
                    continue;
                }

                asset       = std::move(candidate);
                payload     = std::move(header.payload);
                loadBarrier = std::move(barrier);
                break;
            }
        }

        if (!asset) {
            setError(AssetLoadError::Cancelled);
            return {};
        }

        // Per-UUID slot mutex & table entry are now released before cook submission or async decode.
        if (cookDispatch.schedule) {
            const Uuid               requestId = cookDispatch.requestId;
            const std::weak_ptr<int> weakLife  = lifetimeToken;
            AssetDataBase           *reqDb     = sourceCatalog != nullptr ? sourceCatalog->AsAssetDataBase() : nullptr;
            AssetBuilderManager::Get()->RequestCookFor(
                this, reqDb, cookDispatch.owner, cookDispatch.target, [this, weakLife, requestId](const AssetBuildResult &value) {
                    if (weakLife.expired()) {
                        return;
                    }
                    auto result      = value;
                    result.requestId = requestId;
                    OnCookFinished(result);
                });
            return asset;
        }

        if (payload) {
            ScheduleAssetDecode(asset, std::move(payload), std::move(loadBarrier));
        }
        return asset;
    }

    void AssetManager::ScheduleAssetDecode(const AssetPtr &asset, IStreamArchivePtr payload, AssetLoadBarrierPtr barrier)
    {
        AssetExecutor::Get()->DependentAsync(
            [this, weakAsset = std::weak_ptr<AssetBase>(asset), payload = std::move(payload), barrier = std::move(barrier)]() mutable {
                auto target = weakAsset.lock();
                if (!target) {
                    AssetExecutor::Get()->CompleteLoadBarrier(barrier);
                    return;
                }
                SKY_PROFILE_NAME("LoadAsset")
                const bool success = LoadInto(target, payload);
                FinalizeLoad(std::move(target), success, success ? AssetLoadError::None : AssetLoadError::DecodeFailed, barrier);
            });
    }

    bool AssetManager::LoadInto(const AssetPtr &asset, const IStreamArchivePtr &payload)
    {
        bool success = false;
        {
            std::shared_lock<std::shared_mutex> hLock(handlerMutex);
            const auto                          found = assetHandlers.find(asset->type);
            if (found != assetHandlers.end() && found->second) {
                success = found->second->Load(*payload, asset) && found->second->ValidateProductBulk(*asset, asset->GetBulkSize());
            }
        }
        return success;
    }

    void AssetManager::FinalizeLoad(AssetPtr asset, bool success, AssetLoadError error, const AssetLoadBarrierPtr &barrier)
    {
        const Uuid                         uuid        = asset->uuid;
        const auto                         finalStatus = success ? AssetBase::Status::LOADED : AssetBase::Status::FAILED;
        const auto                         finalError  = success ? AssetLoadError::None : error;
        std::vector<std::function<void()>> callbacks;
        {
            std::lock_guard<std::mutex> lock(asset->asyncMutex);
            asset->loadError.store(finalError, std::memory_order_release);
            asset->status.store(finalStatus, std::memory_order_release);
            callbacks.swap(asset->completionCallbacks);
        }
        // Drop the worker's strong reference before unblocking waiters so weak cache expiry is deterministic.
        asset.reset();
        AssetExecutor::Get()->CompleteLoadBarrier(barrier);
        for (auto &cb : callbacks) {
            if (cb) {
                cb();
            }
        }
        ThreadDispatcher::Get()->PostToMain([uuid, finalStatus, finalError]() {
            AssetEvent::BroadCast(uuid, &IAssetEvent::OnAssetLoaded);
            AssetEvent::BroadCast(uuid, &IAssetEvent::OnAssetLoadFinished, finalStatus, finalError);
        });
    }

    FileSystemPtr AssetManager::FindExplicitBundleFs(const ProductBundleKey &key) const
    {
        if (key.empty()) {
            return {};
        }
        std::shared_lock<std::shared_mutex> bLock(bundleMutex);
        for (const auto &bundle : bundles) {
            if (bundle && bundle->GetKey() == key) {
                return bundle->GetFileSystem();
            }
        }
        if (const auto it = cookOutputTargets.find(key); it != cookOutputTargets.end()) {
            return it->second;
        }
        return {};
    }

    FileSystemPtr AssetManager::GetBundleFs(const ProductBundleKey &target) const
    {
        std::shared_lock<std::shared_mutex> bLock(bundleMutex);
        if (target.empty()) {
            return bundles.empty() ? FileSystemPtr{} : bundles[0]->GetFileSystem();
        }
        for (const auto &bundle : bundles) {
            if (bundle && bundle->GetKey() == target) {
                return bundle->GetFileSystem();
            }
        }
        if (const auto it = cookOutputTargets.find(target); it != cookOutputTargets.end()) {
            return it->second;
        }
        return {};
    }

    bool AssetManager::HasProduct(const Uuid &uuid, const ProductBundleKey &bundle) const
    {
        const auto bundleFs = GetBundleFs(bundle);
        return bundleFs != nullptr && uuid && bundleFs->OpenFile(ProductFilePath(uuid)) != nullptr;
    }

    Uuid AssetManager::FindProductPath(std::string_view canonical)
    {
        Uuid resolved;
        for (const auto &bundleFs : SnapshotBundleFileSystems()) {
            const auto snapshot = productCatalogs.Get(bundleFs);
            const auto id       = snapshot->FindPath(canonical);
            if (!id) {
                continue;
            }
            if (resolved && resolved != id) {
                return {};
            }
            resolved = id;
        }
        return resolved;
    }

    bool AssetManager::GetCatalogDependencies(const Uuid &uuid, std::vector<AssetCatalogDep> &out) const
    {
        out.clear();
        if (!uuid) {
            return false;
        }
        for (const auto &bundleFs : SnapshotBundleFileSystems()) {
            const auto snapshot = productCatalogs.Get(bundleFs);
            if (snapshot && snapshot->GetDependencies(uuid, out)) {
                return true;
            }
        }
        return false;
    }

    Uuid AssetManager::ResolveProductPath(std::string_view path)
    {
        const auto canonical = NormalizeLogicalProductPath(path);
        return canonical.empty() ? Uuid{} : FindProductPath(canonical);
    }

    Uuid AssetManager::ResolveAssetPath(std::string_view path, AssetLoadPolicy policy)
    {
        const auto canonical = NormalizeLogicalProductPath(path);
        if (canonical.empty()) {
            return {};
        }
        if (policy == AssetLoadPolicy::AllowCook && sourceCatalog) {
            Uuid resolved;
            if (sourceCatalog->ResolvePath(canonical, resolved)) {
                return resolved;
            }
        }
        return FindProductPath(canonical);
    }

    AssetPtr AssetManager::LoadAssetFromPath(const std::string &path, AssetLoadPolicy policy)
    {
        const auto id = ResolveAssetPath(path, policy);
        return id ? LoadAsset(id, policy) : AssetPtr{};
    }

    FilePtr AssetManager::OpenProductForRead(const Uuid &uuid, FileSystemPtr &outBundleFs, BulkBackingTokenPtr &outSnapshotToken) const
    {
        outBundleFs.Reset(nullptr);
        outSnapshotToken.reset();
        if (!uuid) {
            return {};
        }
        const auto relPath = ProductFilePath(uuid);
        for (const auto &bundleFs : SnapshotBundleFileSystems()) {
            if (!bundleFs->IsReadOnly() && !bundleFs->GetPath().GetStr().empty()) {
                FilePtr             snapFile;
                BulkBackingTokenPtr snapToken;
                if (BulkIoService::Get()->AcquireLooseSnapshot(bundleFs->GetPath(), relPath, uuid, snapFile, snapToken)) {
                    outBundleFs      = bundleFs;
                    outSnapshotToken = std::move(snapToken);
                    return snapFile;
                }
            }
            if (auto file = bundleFs->OpenFile(relPath); file) {
                outBundleFs = bundleFs;
                return file;
            }
        }
        return {};
    }

    FilePtr AssetManager::OpenFile(const Uuid &uuid) const
    {
        if (!uuid) {
            return {};
        }
        const auto relPath = ProductFilePath(uuid);
        for (const auto &bundleFs : SnapshotBundleFileSystems()) {
            if (auto file = bundleFs->OpenFile(relPath); file) {
                return file;
            }
        }
        return {};
    }

    void AssetManager::BuildDependencyGraph(AssetDependencyGraph &graph) const
    {
        std::unordered_set<Uuid> cataloged;
        for (const auto &bundleFs : SnapshotBundleFileSystems()) {
            const auto snapshot = productCatalogs.Get(bundleFs);
            if (!snapshot) {
                continue;
            }
            for (const auto &entry : snapshot->ToEntries()) {
                if (!cataloged.insert(entry.uuid).second) {
                    continue;
                }
                std::vector<Uuid> deps;
                deps.reserve(entry.dependencies.size());
                for (const auto &dep : entry.dependencies) {
                    deps.push_back(dep.uuid);
                }
                graph.Add(entry.uuid, deps);
            }
        }

        std::lock_guard<std::mutex> lock(slotMutex);
        for (const auto &[id, weak] : assets) {
            if (auto asset = weak.lock()) {
                graph.Add(id, asset->dependencies);
            }
        }
    }

    void AssetManager::RegisterAssetHandler(const std::string_view &type, AssetHandlerBase *handler)
    {
        std::unique_lock<std::shared_mutex> hLock(handlerMutex);
        assetHandlers[Name(std::string(type).c_str())].reset(handler);
    }

} // namespace sky
