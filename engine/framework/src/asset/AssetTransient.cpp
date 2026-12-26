//
// Transient product admission, bulk sealing, and cloning for AssetManager.
//

#include <framework/asset/AssetManager.h>

#include <algorithm>
#include <core/archive/MemoryStreamArchive.h>
#include <unordered_map>
#include <unordered_set>

namespace sky {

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
        constexpr uint64_t                  MAX_HEADER = ProductCodec::MAX_HEADER_BYTES;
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
                product->status.load() != AssetBase::Status::INITIAL || product->bulkToken != nullptr || product->bulkSlice.IsValid() ||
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
                ready->constructionOwner || ready->bulkToken != nullptr || ready->bulkSlice.IsValid() || ready->immutableBulk ||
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
            if (ready->GetStatus() != AssetBase::Status::INITIAL || ready->GetWaitHandle().valid() || ready->uuid != product->uuid ||
                ready->type != product->type || ready->constructionOwner != handler->constructionOwner || ready->immutableBulk ||
                ready->bulkToken != nullptr || ready->bulkSlice.IsValid() || !ready->bulk.empty() || !ready->dependencies.empty() ||
                !ready->depAssets.empty()) {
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
            ready->revision        = product->revision;
            ready->dependencies    = product->dependencies;
            ready->dependencyFlags = product->dependencyFlags;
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
        if (!product || !product->uuid || product->GetStatus() != AssetBase::Status::INITIAL || product->bulkToken != nullptr ||
            product->bulkSlice.IsValid() || product->immutableBulk || product->GetWaitHandle().valid() || !product->depAssets.empty() ||
            product->bulk.empty() || product->bulk.size() > 512ULL * 1024 * 1024) {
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
            ((product->bulkToken != nullptr || product->bulkSlice.IsValid()) && !product->immutableBulk)) {
            return {ProductError::InvalidData, "Transient clone requires a ready product with an immutable in-memory bulk"};
        }
        const auto handler = assetHandlers.find(product->type);
        if (handler == assetHandlers.end() || product->constructionOwner != handler->second->constructionOwner) {
            return {ProductError::OwnerConflict, "Transient clone requires the current registered construction owner"};
        }
        OMemoryArchive header;
        if (!handler->second->SaveChecked(header, product) || !header.Size() || header.Size() > ProductCodec::MAX_HEADER_BYTES) {
            return {ProductError::InvalidData, "Transient clone metadata cannot be encoded within budget"};
        }
        const auto candidate = handler->second->CreateAsset();
        if (!candidate || candidate == product || candidate.use_count() != 1 || candidate->GetStatus() != AssetBase::Status::INITIAL ||
            candidate->immutableBulk || candidate->bulkToken != nullptr || candidate->bulkSlice.IsValid() || !candidate->bulk.empty() ||
            !candidate->dependencies.empty() || !candidate->depAssets.empty() || candidate->GetWaitHandle().valid()) {
            return {ProductError::OwnerConflict, "Transient clone handler returned a non-fresh destination"};
        }
        candidate->constructionOwner = handler->second->constructionOwner;
        candidate->SetUuid(id);
        candidate->SetType(product->type);
        IMemoryArchive payload(header.Data(), header.Size());
        if (!handler->second->Load(payload, candidate) || payload.GetStream().tellg() != static_cast<std::streamoff>(header.Size()) ||
            candidate->GetStatus() != AssetBase::Status::INITIAL || candidate->GetWaitHandle().valid() || candidate->uuid != id ||
            candidate->type != product->type || candidate->constructionOwner != handler->second->constructionOwner || candidate->immutableBulk ||
            candidate->bulkToken != nullptr || candidate->bulkSlice.IsValid() || !candidate->bulk.empty() || !candidate->dependencies.empty() ||
            !candidate->depAssets.empty()) {
            return {ProductError::InvalidData, "Transient clone failed complete metadata decoding"};
        }
        candidate->dependencies    = product->dependencies;
        candidate->dependencyFlags = product->dependencyFlags;
        candidate->immutableBulk   = product->immutableBulk;
        if (id == product->uuid) {
            candidate->revision = product->revision;
        }
        out = candidate;
        return {};
    }

} // namespace sky
