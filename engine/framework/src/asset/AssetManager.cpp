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
#include <framework/asset/ICookRunner.h>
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
    } // namespace

    AssetManager::AssetManager() = default;

    void AssetManager::SetWorkFileSystem(const FileSystemPtr &fs)
    {
        workSpace = fs;
    }

    bool AssetManager::ResetRuntimeState()
    {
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
        }
        {
            std::unique_lock<std::shared_mutex> bLock(bundleMutex);
            toolBundles.clear();
            bundles.clear();
        }
        productIndices.Clear();
        workSpace.Reset(nullptr);
        sourceCatalog     = nullptr;
        cookRunner        = nullptr;
        compressProducts  = false;
        compressionMethod = CompressionMethod::LZ4;
        productChangeSerial.fetch_add(1, std::memory_order_release);
        return true;
    }

    bool AssetManager::ConsumeProductChanges(uint64_t &lastSerial, std::vector<Uuid> &outChanged) const
    {
        outChanged.clear();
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
        for (const auto &entry : changeFeed) {
            if (entry.serial > lastSerial) {
                for (const auto &id : entry.uuids) {
                    if (unique.insert(id).second) {
                        outChanged.push_back(id);
                    }
                }
            }
        }
        lastSerial = current;
        return true;
    }

    void AssetManager::SetCookRunner(ICookRunner *runner)
    {
        cookRunner = runner;
        if (cookRunner != nullptr) {
            cookRunner->SetCompletion([this](const AssetBuildResult &result) { OnCookFinished(result); });
        }
    }

    void AssetManager::RefreshProductIndex()
    {
        std::vector<FileSystemPtr> bundleFsList;
        {
            std::shared_lock<std::shared_mutex> bLock(bundleMutex);
            bundleFsList.reserve(bundles.size());
            for (const auto &bundle : bundles) {
                bundleFsList.push_back(bundle->GetFileSystem());
            }
        }
        for (const auto &bundleFs : bundleFsList) {
            productIndices.Invalidate(bundleFs);
            (void)productIndices.Get(bundleFs);
        }
    }

    void AssetManager::OnCookFinished(const AssetBuildResult &result)
    {
        if (result.retCode == AssetBuildRetCode::SUCCESS) {
            RefreshProductIndex();
        }
        std::vector<Uuid> members;
        {
            std::lock_guard<std::mutex> lock(slotMutex);
            const auto                  pending = pendingOwners.find(result.uuid.ToString() + "#" + result.target);
            if (pending == pendingOwners.end() || pending->second != result.requestId) {
                return;
            }
            pendingOwners.erase(pending);
            for (const auto &[id, job] : pendingJobs) {
                if (job.owner == result.uuid && job.targets.contains(result.target)) {
                    members.push_back(id);
                }
            }
        }
        if (sourceCatalog) {
            sourceCatalog->RefreshOwner(result.uuid);
        }
        if (result.retCode == AssetBuildRetCode::SUCCESS) {
            std::vector<Uuid> changed = members;
            changed.push_back(result.uuid);
            NotifyProductsChanged(changed);
        }
        for (const auto &member : members) {
            auto completed = result;
            completed.uuid = member;
            CompleteCookMember(completed);
        }
    }

    void AssetManager::CompleteCookMember(const AssetBuildResult &result)
    {
        const bool cookSucceeded = result.retCode == AssetBuildRetCode::SUCCESS;
        const bool sourceExists  = !sourceCatalog || sourceCatalog->Exists(result.uuid);
        const auto file          = (cookSucceeded && sourceExists) ? OpenFile(result.uuid) : FilePtr{};
        const bool produced      = file != nullptr;

        AssetLoadBarrierPtr completion;
        AssetPtr            placeholder;
        Uuid        owner;
        {
            std::lock_guard<std::mutex> lock(slotMutex);
            const auto                  iter = pendingJobs.find(result.uuid);
            if (iter == pendingJobs.end()) {
                return;
            }
            if (iter->second.requestId != result.requestId || !iter->second.targets.erase(result.target)) {
                return;
            }
            if (!(produced || iter->second.targets.empty())) {
                return;
            }
            owner       = iter->second.owner;
            completion  = std::move(iter->second.completion);
            placeholder = std::move(iter->second.placeholder);
            pendingJobs.erase(iter);
        }

        bool           scheduled = false;
        AssetLoadError failError = cookSucceeded ? AssetLoadError::MissingProduct : AssetLoadError::CookFailed;
        if (produced && placeholder) {
            AssetProductInspection header;
            if (!ProductCodec::ReadPrefixAndHeader(file, result.uuid, header) || !header.payload) {
                failError = AssetLoadError::CorruptProduct;
            } else if (placeholder->GetType() != Name(header.type.c_str())) {
                failError = AssetLoadError::TypeMismatch;
            } else {
                placeholder->revision = GetProductChangeSerial() + 1;
                placeholder->BindProductBulk(file, header.bulkOffset, header.bulkSize);
                {
                    std::lock_guard<std::mutex> lock(slotMutex);
                    placeholder->dependencies = header.dependencies;
                    UpdateRegisteredDepsLocked(result.uuid, header.dependencies);
                }
                ScheduleAssetDecode(placeholder, std::move(header.payload), completion);
                scheduled = true;
            }
        }
        if (!scheduled && placeholder) {
            FinalizeLoad(std::move(placeholder), false, failError, completion);
        } else if (!scheduled && completion) {
            AssetExecutor::Get()->CompleteLoadBarrier(completion);
        }
        if (owner != result.uuid) {
            auto childResult = result;
            if (!scheduled) {
                childResult.retCode = AssetBuildRetCode::FAILED;
                childResult.error   = "owner cook did not produce a readable child product";
            }
            ThreadDispatcher::Get()->PostToMain(
                [childResult]() { AsseEvent::BroadCast(childResult.uuid, &IAssetEvent::OnAssetBuildFinished, childResult); });
        }
    }

    void AssetManager::AddAssetProductBundle(AssetProductBundle *bundle)
    {
        if (!bundle) {
            return;
        }
        FileSystemPtr fs = bundle->GetFileSystem();
        {
            std::unique_lock<std::shared_mutex> bLock(bundleMutex);
            bundles.emplace_back(bundle);
        }
        (void)productIndices.Get(fs);
    }

    ProductStatus AssetManager::EnsureAssetProductBundle(const NativeFileSystemPtr &directory, const ProductBundleKey &key)
    {
        if (!directory || key.empty() || directory->GetPath().GetStr().empty() || directory->IsReadOnly()) {
            return {ProductError::InvalidData, "Tool product bundle requires a key and writable directory"};
        }
        {
            std::unique_lock<std::shared_mutex> bLock(bundleMutex);
            bool                                reused = false;
            for (const auto &bundle : bundles) {
                if (bundle->GetKey() != key) {
                    continue;
                }
                const auto owned = toolBundles.find(key);
                if (reused || owned == toolBundles.end() || owned->second != bundle.get() || bundle->GetFileSystem()->IsReadOnly() ||
                    bundle->GetFileSystem()->GetPath() != directory->GetPath()) {
                    return {ProductError::OwnerConflict, "Product bundle key already belongs to a different directory or layout"};
                }
                reused = true;
            }
            if (reused) {
                return {};
            }
            bundles.emplace_back(std::make_unique<AssetProductBundle>(directory, key));
            toolBundles.emplace(key, bundles.back().get());
        }
        (void)productIndices.Get(directory);
        return {};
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

    ProductStatus AssetManager::InspectProduct(const Uuid &uuid, const ProductBundleKey &bundle, AssetProductInspection &out) const
    {
        const auto bundleFs = GetBundleFs(bundle);
        if (!uuid || !bundleFs) {
            return {ProductError::NotFound, "product bundle unavailable"};
        }
        const auto file = bundleFs->OpenFile(ProductFilePath(uuid));
        if (!file) {
            return {ProductError::NotFound, "product file unavailable"};
        }
        return ProductCodec::VerifyFullProduct(file, uuid, out);
    }

    struct AssetManager::TransientAdmissionBatch {
        std::vector<AssetPtr>            candidate;
        std::vector<std::vector<size_t>> dependencies;
        std::vector<std::vector<size_t>> users;
        std::vector<size_t>              ordered;
        AssetAdmissionStats              measured;
    };

    ProductStatus
    AssetManager::AdmitTransientProducts(std::span<const AssetPtr> products, std::vector<AssetPtr> &out, AssetAdmissionStats *stats) const
    {
        TransientAdmissionBatch batch;
        if (const auto status = ValidateTransientBatch(products, batch); !status) {
            return status;
        }
        if (const auto status = TopologicalTransientAdmission(batch); !status) {
            return status;
        }
        PublishTransientAdmission(batch, out, stats);
        return {};
    }

    ProductStatus AssetManager::ValidateTransientBatch(std::span<const AssetPtr> products, TransientAdmissionBatch &batch) const
    {
        std::shared_lock<std::shared_mutex> hLock(handlerMutex);
        auto                               &measured   = batch.measured;
        constexpr uint64_t                  MAX_HEADER = 256ULL * 1024 * 1024;
        constexpr uint64_t                  MAX_BULK   = 512ULL * 1024 * 1024;
        constexpr uint64_t                  MAX_TOTAL  = 1024ULL * 1024 * 1024;
        if (products.empty() || products.size() > 4096) {
            return {ProductError::InvalidData, "Transient admission requires between 1 and 4096 products"};
        }

        std::unordered_map<Uuid, size_t> positions;
        uint64_t                         retainedBytes = 0;
        for (size_t i = 0; i < products.size(); ++i) {
            const auto &product = products[i];
            if (!product || !product->uuid || !product->revision || product->type.GetStr().empty() || product->type.GetStr().size() > 4096 ||
                product->status.load() != AssetBase::Status::INITIAL || product->bulkFile != nullptr || product->ownedBulk != nullptr ||
                !product->depAssets.empty() || product->GetWaitHandle().valid() || !positions.emplace(product->uuid, i).second) {
                return {ProductError::InvalidData, "Transient admission requires unique, fresh build assets"};
            }
            const auto handler = assetHandlers.find(product->type);
            if (handler == assetHandlers.end() || product->constructionOwner != handler->second->constructionOwner) {
                return {ProductError::OwnerConflict, "Transient asset was not created by its current registered handler"};
            }
            const auto bulk = product->GetBuildBulk();
            if ((!product->bulk.empty() && product->immutableBulk) || bulk.size() > MAX_BULK || bulk.size() > MAX_TOTAL - retainedBytes ||
                product->dependencies.size() > 4096) {
                return {ProductError::InvalidData, "Transient product bulk or dependency count exceeds its budget"};
            }
            retainedBytes += bulk.size();
        }

        auto &candidate    = batch.candidate;
        auto &dependencies = batch.dependencies;
        auto &users        = batch.users;
        candidate.reserve(products.size());
        dependencies.resize(products.size());
        users.resize(products.size());
        for (size_t i = 0; i < products.size(); ++i) {
            const auto &product  = products[i];
            const auto &handler  = assetHandlers.at(product->type);
            const auto  validate = [&](const AssetPtr &asset, std::vector<AssetProductReference> &references) -> ProductStatus {
                const auto   &sealed = product->immutableBulk;
                ProductStatus validation;
                bool          reused = false;
                if (sealed && sealed->validationOwner == handler->constructionOwner) {
                    std::vector<uint8_t> key;
                    const auto           status = handler->TransientBulkKey(asset, key);
                    if (status && key == sealed->validationKey) {
                        validation = handler->ValidateTransientMetadata(asset, sealed->Bytes().size(), references);
                        reused     = true;
                    } else if (!status && status.error != ProductError::Unsupported) {
                        return status;
                    }
                }
                if (!reused) {
                    if (!product->GetBuildBulk().empty()) {
                        ++measured.fullBulkValidations;
                    }
                    validation = handler->ValidateTransient(asset, product->GetBuildBulk(), references);
                }
                if (!validation) {
                    validation.message = product->uuid.ToString() + ": " + validation.message;
                    return validation;
                }
                if (references.size() > 4096) {
                    return {ProductError::InvalidData, "Transient asset reference count exceeds its budget"};
                }
                return {};
            };
            std::vector<AssetProductReference> references;
            if (const auto status = validate(product, references); !status) {
                return status;
            }

            OMemoryArchive header;
            if (!handler->SaveChecked(header, product) || !header.Size() || header.Size() > MAX_HEADER || header.Size() > MAX_TOTAL - retainedBytes) {
                return {ProductError::InvalidData, "Transient asset failed checked serialization or exceeded its payload budget"};
            }
            retainedBytes += header.Size();
            const auto ready = handler->CreateAsset();
            if (!ready || ready == product || ready.use_count() != 1 || ready->GetStatus() != AssetBase::Status::INITIAL ||
                ready->constructionOwner || ready->bulkFile != nullptr || ready->ownedBulk != nullptr || ready->immutableBulk ||
                !ready->bulk.empty() || !ready->dependencies.empty() || !ready->depAssets.empty() || ready->GetWaitHandle().valid()) {
                return {ProductError::OwnerConflict, "Transient handler did not create a fresh independent destination"};
            }
            ready->constructionOwner = handler->constructionOwner;
            ready->uuid              = product->uuid;
            ready->type              = product->type;
            IMemoryArchive payload(header.Data(), header.Size());
            if (!handler->Load(payload, ready) || payload.GetStream().tellg() != static_cast<std::streamoff>(header.Size())) {
                return {ProductError::InvalidData, "Transient encoded payload failed complete handler validation"};
            }
            if (ready->GetStatus() != AssetBase::Status::INITIAL || ready->GetWaitHandle().valid() ||
                ready->uuid != product->uuid || ready->type != product->type || ready->constructionOwner != handler->constructionOwner ||
                ready->immutableBulk || ready->bulkFile != nullptr || ready->ownedBulk != nullptr || !ready->bulk.empty() ||
                !ready->dependencies.empty() || !ready->depAssets.empty()) {
                return {ProductError::InvalidData, "Transient handler load modified task, dependency or readiness state"};
            }
            std::vector<AssetProductReference> decodedReferences;
            if (const auto status = validate(ready, decodedReferences); !status) {
                return status;
            }

            const auto collect = [&](const std::vector<AssetProductReference> &source, std::unordered_map<Uuid, std::string> &result) {
                for (const auto &reference : source) {
                    if (!reference.uuid || reference.uuid == product->uuid || reference.type.empty() || reference.type.size() > 4096 ||
                        reference.type.find('\0') != std::string::npos) {
                        return false;
                    }
                    const auto [entry, inserted] = result.emplace(reference.uuid, reference.type);
                    if (!inserted && entry->second != reference.type) {
                        return false;
                    }
                }
                return true;
            };
            std::unordered_map<Uuid, std::string> before, after;
            if (!collect(references, before) || !collect(decodedReferences, after) || before != after) {
                return {ProductError::InvalidData, "Transient asset references are invalid or changed during serialization"};
            }
            std::unordered_set<Uuid> declared;
            for (const auto &dependency : product->dependencies) {
                const auto actual = after.find(dependency);
                const auto target = positions.find(dependency);
                if (!dependency || dependency == product->uuid || !declared.insert(dependency).second || actual == after.end() ||
                    target == positions.end() || products[target->second]->type.GetStr() != actual->second) {
                    return {ProductError::InvalidData, "Transient dependency is missing, duplicated, mistyped or not used by its asset"};
                }
                dependencies[i].push_back(target->second);
                users[target->second].push_back(i);
            }
            if (declared.size() != after.size()) {
                return {ProductError::InvalidData, "Transient asset has undeclared product references"};
            }
            ready->revision     = product->revision;
            ready->dependencies = product->dependencies;
            if (product->immutableBulk) {
                ready->immutableBulk = product->immutableBulk;
            } else if (!product->bulk.empty()) {
                auto sealed   = std::shared_ptr<ImmutableAssetBulk>(new ImmutableAssetBulk());
                sealed->bytes = product->bulk;
                measured.copiedBulkBytes += product->bulk.size();
                ready->immutableBulk = std::move(sealed);
            }
            candidate.push_back(ready);
        }

        return {};
    }

    ProductStatus AssetManager::TopologicalTransientAdmission(TransientAdmissionBatch &batch)
    {
        std::vector<size_t> remaining(batch.candidate.size());
        auto               &ordered = batch.ordered;
        ordered.reserve(batch.candidate.size());
        for (size_t i = 0; i < batch.candidate.size(); ++i) {
            remaining[i] = batch.dependencies[i].size();
            if (!remaining[i]) {
                ordered.push_back(i);
            }
        }
        for (size_t cursor = 0; cursor < ordered.size(); ++cursor) {
            for (const auto user : batch.users[ordered[cursor]]) {
                if (--remaining[user] == 0) {
                    ordered.push_back(user);
                }
            }
        }
        if (ordered.size() != batch.candidate.size()) {
            return {ProductError::InvalidData, "Transient dependency graph contains a cycle"};
        }
        return {};
    }

    void AssetManager::PublishTransientAdmission(TransientAdmissionBatch &batch, std::vector<AssetPtr> &out, AssetAdmissionStats *stats)
    {
        for (const auto index : batch.ordered) {
            for (const auto dependency : batch.dependencies[index]) {
                batch.candidate[index]->depAssets.push_back(batch.candidate[dependency]);
            }
            batch.candidate[index]->status.store(AssetBase::Status::LOADED);
        }
        out = std::move(batch.candidate);
        if (stats) {
            *stats = batch.measured;
        }
    }

    ProductStatus AssetManager::SealTransientBulk(const AssetPtr &product, std::shared_ptr<const ImmutableAssetBulk> &out) const
    {
        std::shared_lock<std::shared_mutex> hLock(handlerMutex);
        if (!product || !product->uuid || product->GetStatus() != AssetBase::Status::INITIAL || product->bulkFile != nullptr ||
            product->ownedBulk != nullptr || product->immutableBulk || product->GetWaitHandle().valid() ||
            !product->depAssets.empty() || product->bulk.empty() || product->bulk.size() > 512ULL * 1024 * 1024) {
            return {ProductError::InvalidData, "Bulk sealing requires an exclusively owned fresh build payload within budget"};
        }
        const auto handler = assetHandlers.find(product->type);
        if (handler == assetHandlers.end() || product->constructionOwner != handler->second->constructionOwner) {
            return {ProductError::OwnerConflict, "Bulk sealing requires the current registered construction owner"};
        }
        auto                               candidate = std::shared_ptr<ImmutableAssetBulk>(new ImmutableAssetBulk());
        candidate->bytes                             = product->bulk;
        std::vector<AssetProductReference> references;
        if (const auto status = handler->second->ValidateTransient(product, candidate->Bytes(), references); !status) {
            return status;
        }
        std::vector<uint8_t> key;
        const auto           status = handler->second->TransientBulkKey(product, key);
        if (!status && status.error != ProductError::Unsupported) {
            return status;
        }
        if (status) {
            if (key.empty() || key.size() > 1024 * 1024) {
                return {ProductError::InvalidData, "Bulk validation key exceeds its exact metadata budget"};
            }
            std::vector<AssetProductReference> metadataReferences;
            if (const auto checked = handler->second->ValidateTransientMetadata(product, candidate->Bytes().size(), metadataReferences); !checked) {
                return checked;
            }
            if (references.size() != metadataReferences.size() ||
                !std::equal(references.begin(), references.end(), metadataReferences.begin(),
                            [](const auto &a, const auto &b) { return a.uuid == b.uuid && a.type == b.type; })) {
                return {ProductError::InvalidData, "Metadata and complete bulk validation report different references"};
            }
            candidate->validationKey   = std::move(key);
            candidate->validationOwner = handler->second->constructionOwner;
        }
        out = std::move(candidate);
        return {};
    }

    ProductStatus AssetManager::CloneBuildAsset(const AssetPtr &product, const Uuid &id, AssetPtr &out) const
    {
        std::shared_lock<std::shared_mutex> hLock(handlerMutex);
        if (!product || !id || !product->revision || product->GetStatus() != AssetBase::Status::LOADED || !product->bulk.empty() ||
            ((product->bulkFile != nullptr || product->ownedBulk != nullptr) && !product->immutableBulk)) {
            return {ProductError::InvalidData, "Transient clone requires a ready product with an immutable in-memory bulk"};
        }
        const auto handler = assetHandlers.find(product->type);
        if (handler == assetHandlers.end() || product->constructionOwner != handler->second->constructionOwner) {
            return {ProductError::OwnerConflict, "Transient clone requires the current registered construction owner"};
        }
        OMemoryArchive header;
        if (!handler->second->SaveChecked(header, product) || !header.Size() || header.Size() > 256ULL * 1024 * 1024) {
            return {ProductError::InvalidData, "Transient clone metadata cannot be encoded within budget"};
        }
        const auto candidate = handler->second->CreateAsset();
        if (!candidate || candidate == product || candidate.use_count() != 1 || candidate->GetStatus() != AssetBase::Status::INITIAL ||
            candidate->immutableBulk || candidate->bulkFile != nullptr || candidate->ownedBulk != nullptr || !candidate->bulk.empty() ||
            !candidate->dependencies.empty() || !candidate->depAssets.empty() || candidate->GetWaitHandle().valid()) {
            return {ProductError::OwnerConflict, "Transient clone handler returned a non-fresh destination"};
        }
        candidate->constructionOwner = handler->second->constructionOwner;
        candidate->SetUuid(id);
        candidate->SetType(product->type);
        IMemoryArchive payload(header.Data(), header.Size());
        if (!handler->second->Load(payload, candidate) || payload.GetStream().tellg() != static_cast<std::streamoff>(header.Size()) ||
            candidate->GetStatus() != AssetBase::Status::INITIAL || candidate->GetWaitHandle().valid() ||
            candidate->uuid != id || candidate->type != product->type || candidate->constructionOwner != handler->second->constructionOwner ||
            candidate->immutableBulk || candidate->bulkFile != nullptr || candidate->ownedBulk != nullptr || !candidate->bulk.empty() ||
            !candidate->dependencies.empty() || !candidate->depAssets.empty()) {
            return {ProductError::InvalidData, "Transient clone failed complete metadata decoding"};
        }
        candidate->dependencies  = product->dependencies;
        candidate->immutableBulk = product->immutableBulk;
        if (id == product->uuid) {
            candidate->revision = product->revision;
        }
        out = candidate;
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
        return slot;
    }

    void AssetManager::ReleaseLoadSlot(const Uuid &uuid, const std::shared_ptr<InFlightLoad> &slot)
    {
        std::lock_guard<std::mutex> lock(slotMutex);
        const auto                  found = inflightSlots.find(uuid);
        if (found != inflightSlots.end()) {
            if (const auto locked = found->second.lock(); !locked || locked == slot) {
                if (slot.use_count() <= 2) {
                    inflightSlots.erase(found);
                }
            }
        }
    }

    std::shared_ptr<AssetLoadRequest> AssetManager::LoadAssetAsync(const Uuid &uuid, AssetLoadPolicy policy)
    {
        auto request = std::make_shared<AssetLoadRequest>();
        // Runs on ioPool so calling thread performs zero disk I/O and multiple async loads run in parallel.
        AssetExecutor::Get()->SubmitIoTask([this, request, uuid, policy]() {
            AssetLoadError err = AssetLoadError::None;
            request->asset     = LoadAsset(uuid, policy, &err);
            request->error     = err;
            request->resolved.store(true, std::memory_order_release);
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
            std::string sourcePath;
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

            if (auto cached = FindAsset(uuid); cached && (cached->IsLoaded() || cached->GetStatus() == AssetBase::Status::LOADING)) {
                return cached;
            }

            const auto file = OpenFile(uuid);
            if (!file) {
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
                std::string sourcePath;
                (void)sourceCatalog->GetSourcePath(owner, sourcePath);

                // Register placeholder and pending cook atomically while holding slotLock, then release
                // slotLock before submitting the cook so synchronous cook callbacks cannot deadlock.
                {
                    std::lock_guard<std::mutex> tableLock(slotMutex);
                    if (const auto existingIter = assets.find(uuid); existingIter != assets.end()) {
                        if (auto existing = existingIter->second.lock();
                            existing && (existing->IsLoaded() || existing->GetStatus() == AssetBase::Status::LOADING || pendingJobs.contains(uuid))) {
                            return existing;
                        }
                    }

                    loading->loadError.store(AssetLoadError::None, std::memory_order_release);
                    loading->status.store(AssetBase::Status::LOADING, std::memory_order_release);
                    auto barrier = AssetExecutor::Get()->CreateLoadBarrier();
                    loading->SetWaitHandle(barrier->GetFuture());
                    assets[uuid] = loading;
                    SweepExpiredAssetsLocked();

                    const auto [pending, inserted] = pendingOwners.try_emplace(owner.ToString() + "#" + target, Uuid::Create());
                    cookDispatch                   = {inserted, owner, target, std::move(sourcePath), pending->second};
                    pendingJobs[uuid]              = PendingCook{{target}, {}, std::move(barrier), owner, loading, pending->second};
                    asset                          = std::move(loading);
                }
            } else {
                // Read ONLY 64B prefix + header section via positional ReadRange (zero bulk scan/copy).
                AssetProductInspection header;
                if (!ProductCodec::ReadPrefixAndHeader(file, uuid, header) || !header.payload) {
                    setError(AssetLoadError::CorruptProduct);
                    return {};
                }

                asset = CreateBuildAsset(uuid, Name(header.type.c_str()));
                if (!asset) {
                    setError(AssetLoadError::MissingHandler);
                    return {};
                }
                asset->revision = GetProductChangeSerial() + 1;
                asset->BindProductBulk(file, header.bulkOffset, header.bulkSize);

                payload     = std::move(header.payload);
                loadBarrier = AssetExecutor::Get()->CreateLoadBarrier();
                asset->loadError.store(AssetLoadError::None, std::memory_order_release);
                asset->status.store(AssetBase::Status::LOADING, std::memory_order_release);
                asset->SetWaitHandle(loadBarrier->GetFuture());

                {
                    std::lock_guard<std::mutex> tableLock(slotMutex);
                    asset->dependencies = header.dependencies;
                    UpdateRegisteredDepsLocked(uuid, header.dependencies);
                    assets[uuid] = asset;
                    SweepExpiredAssetsLocked();
                }
            }
        }

        // Per-UUID slot mutex & table entry are now released before cook submission or async decode.
        if (cookDispatch.schedule) {
            if (cookRunner != nullptr) {
                if (!cookRunner->Request(CookJob{cookDispatch.owner, cookDispatch.target, cookDispatch.sourcePath, cookDispatch.requestId})) {
                    OnCookFinished({cookDispatch.owner, cookDispatch.target, AssetBuildRetCode::FAILED, "cook runner rejected request",
                                    cookDispatch.requestId});
                }
            } else {
                const Uuid requestId = cookDispatch.requestId;
                AssetBuilderManager::Get()->BuildRequest(cookDispatch.owner, cookDispatch.target, [this, requestId](const AssetBuildResult &value) {
                    auto result      = value;
                    result.requestId = requestId;
                    OnCookFinished(result);
                });
            }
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
                success = found->second->Load(*payload, asset);
            }
        }
        return success;
    }

    void AssetManager::FinalizeLoad(AssetPtr asset, bool success, AssetLoadError error, const AssetLoadBarrierPtr &barrier)
    {
        const Uuid uuid        = asset->uuid;
        const auto finalStatus = success ? AssetBase::Status::LOADED : AssetBase::Status::FAILED;
        const auto finalError  = success ? AssetLoadError::None : error;
        asset->loadError.store(finalError, std::memory_order_release);
        asset->status.store(finalStatus, std::memory_order_release);
        // Drop the worker's strong reference before unblocking waiters so weak cache expiry is deterministic.
        asset.reset();
        AssetExecutor::Get()->CompleteLoadBarrier(barrier);
        ThreadDispatcher::Get()->PostToMain([uuid, finalStatus, finalError]() {
            AsseEvent::BroadCast(uuid, &IAssetEvent::OnAssetLoaded);
            AsseEvent::BroadCast(uuid, &IAssetEvent::OnAssetLoadFinished, finalStatus, finalError);
        });
    }

    FileSystemPtr AssetManager::GetBundleFs(const ProductBundleKey &target) const
    {
        std::shared_lock<std::shared_mutex> bLock(bundleMutex);
        if (bundles.empty()) {
            return {};
        }
        if (target.empty()) {
            return bundles[0]->GetFileSystem();
        }
        for (const auto &bundle : bundles) {
            if (bundle->GetKey() == target) {
                return bundle->GetFileSystem();
            }
        }
        return {};
    }

    bool AssetManager::HasProduct(const Uuid &uuid, const ProductBundleKey &bundle) const
    {
        const auto bundleFs = GetBundleFs(bundle);
        return bundleFs != nullptr && uuid && bundleFs->OpenFile(ProductFilePath(uuid)) != nullptr;
    }

    Uuid AssetManager::FindProductPath(std::string_view canonical, bool &ambiguous)
    {
        ambiguous = false;
        std::vector<FileSystemPtr> bundleFsList;
        {
            std::shared_lock<std::shared_mutex> bLock(bundleMutex);
            bundleFsList.reserve(bundles.size());
            for (const auto &bundle : bundles) {
                bundleFsList.push_back(bundle->GetFileSystem());
            }
        }
        Uuid resolved;
        for (const auto &bundleFs : bundleFsList) {
            const auto snapshot = productIndices.Get(bundleFs);
            const auto id       = snapshot->Find(canonical);
            if (!id) {
                continue;
            }
            if (resolved && resolved != id) {
                ambiguous = true;
                return {};
            }
            resolved = id;
        }
        return resolved;
    }

    Uuid AssetManager::ResolveProductPath(std::string_view path)
    {
        const auto canonical = NormalizeLogicalProductPath(path);
        if (canonical.empty()) {
            return {};
        }
        bool ambiguous = false;
        return FindProductPath(canonical, ambiguous);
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
        bool ambiguous = false;
        return FindProductPath(canonical, ambiguous);
    }

    AssetPtr AssetManager::LoadAssetFromPath(const std::string &path, AssetLoadPolicy policy)
    {
        const auto id = ResolveAssetPath(path, policy);
        return id ? LoadAsset(id, policy) : AssetPtr{};
    }

    FilePtr AssetManager::OpenFile(const Uuid &uuid) const
    {
        if (!uuid) {
            return {};
        }
        std::vector<FileSystemPtr> bundleFsList;
        {
            std::shared_lock<std::shared_mutex> bLock(bundleMutex);
            bundleFsList.reserve(bundles.size());
            for (const auto &bundle : bundles) {
                bundleFsList.push_back(bundle->GetFileSystem());
            }
        }
        const auto relPath = ProductFilePath(uuid);
        for (const auto &bundleFs : bundleFsList) {
            if (auto file = bundleFs->OpenFile(relPath); file) {
                return file;
            }
        }
        return {};
    }

    void AssetManager::BuildDependencyGraph(AssetDependencyGraph &graph) const
    {
        graph.Clear();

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
