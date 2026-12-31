#include <framework/asset/AssetManager.h>

#include "AssetIoInternal.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <core/archive/MemoryStreamArchive.h>
#include <core/thread/ThreadDispatcher.h>
#include <filesystem>
#include <framework/asset/AssetEvent.h>
#include <framework/asset/ISourceCatalog.h>
#include <queue>
#include <rapidjson/document.h>
#include <rapidjson/stringbuffer.h>
#include <rapidjson/writer.h>
#include <thread>
#include <unordered_set>

namespace sky {
    namespace {
        inline constexpr const char *PRODUCT_TXN_FILENAME = "product.txn";

        ProductStatus FileStatus(const FileOperationStatus &status)
        {
            return status ? ProductStatus{}
                          : ProductStatus{status.error == FileOperationError::Unsupported ? ProductError::Unsupported
                                          : status.error == FileOperationError::Busy      ? ProductError::Busy
                                                                                          : ProductError::IOError,
                                          status.message};
        }

        FileOperationStatus AcquireProductLockWithRetry(const FileSystemPtr &fs, const FilePath &lockPath, FileLockPtr &out)
        {
            return asset_io::AcquireFileLockWithRetry(fs, lockPath, out, std::chrono::milliseconds(2000), std::chrono::milliseconds(2),
                                                      std::chrono::milliseconds(25));
        }

        struct ProductTxnRecord {
            Uuid        uuid;
            std::string finalPath;
            std::string backupPath;
            bool        existedBefore = false;
        };

        std::vector<uint8_t> SerializeProductTxn(std::span<const ProductTxnRecord> records)
        {
            rapidjson::StringBuffer                    buffer;
            rapidjson::Writer<rapidjson::StringBuffer> writer(buffer);
            writer.StartArray();
            for (const auto &rec : records) {
                writer.StartObject();
                const std::string idStr = rec.uuid.ToString();
                writer.Key("uuid");
                writer.String(idStr.c_str(), static_cast<rapidjson::SizeType>(idStr.size()));
                writer.Key("finalPath");
                writer.String(rec.finalPath.c_str(), static_cast<rapidjson::SizeType>(rec.finalPath.size()));
                writer.Key("backupPath");
                writer.String(rec.backupPath.c_str(), static_cast<rapidjson::SizeType>(rec.backupPath.size()));
                writer.Key("existedBefore");
                writer.Bool(rec.existedBefore);
                writer.EndObject();
            }
            writer.EndArray();
            const auto *ptr = reinterpret_cast<const uint8_t *>(buffer.GetString());
            return std::vector<uint8_t>(ptr, ptr + buffer.GetSize());
        }

        bool CreateProductBackup(const FileSystemPtr &fs, const FilePath &finalPath, const FilePath &backupPath, FileOperationStatus &outStatus)
        {
            const std::string rootStr = fs->GetPath().GetStr();
            if (!rootStr.empty()) {
                const auto      srcNative = ToNativeFsPath(std::filesystem::path(rootStr) / finalPath.GetStr());
                const auto      dstNative = ToNativeFsPath(std::filesystem::path(rootStr) / backupPath.GetStr());
                std::error_code ec;
                if (std::filesystem::is_regular_file(srcNative, ec) && !ec) {
                    const auto parent = dstNative.parent_path();
                    if (!parent.empty()) {
                        std::filesystem::create_directories(parent, ec);
                    }
                    if (!ec) {
                        std::filesystem::create_hard_link(srcNative, dstNative, ec);
                        if (!ec) {
                            (void)fs->FlushDirectory(backupPath.Parent());
                            outStatus = {};
                            return true;
                        }
                    }
                }
            }
            const auto           file = fs->OpenFile(finalPath);
            std::vector<uint8_t> bytes;
            if (!file || !file->ReadBin(bytes)) {
                outStatus = {FileOperationError::IOError, "failed to read existing product for backup"};
                return false;
            }
            outStatus = fs->WriteFileExclusive(backupPath, bytes);
            return static_cast<bool>(outStatus);
        }

        void SweepOrphanBackups(const FileSystemPtr &fs)
        {
            if (!fs || fs->IsReadOnly()) {
                return;
            }
            std::vector<FilePath> toRemove;
            asset_io::ForEachBundleRegularFile(fs, [&](const FilePath &rel) {
                if (rel.GetStr().ends_with(".bak")) {
                    toRemove.push_back(rel);
                }
            });
            for (const auto &rel : toRemove) {
                (void)fs->RemoveFile(rel);
            }
        }

        template <typename EncodedT>
        void UnpackEncodedPrefix(EncodedT &output)
        {
            if (output.bytes.size() >= ASSET_PRODUCT_HEADER_BYTES) {
                output.flags          = ReadU32LE(output.bytes.data() + 8);
                output.headerSize     = ReadU64LE(output.bytes.data() + 32);
                output.headerChecksum = ReadU64LE(output.bytes.data() + 40);
                output.bulkSize       = ReadU64LE(output.bytes.data() + 48);
                output.bulkChecksum   = ReadU64LE(output.bytes.data() + 56);
            }
        }

        template <typename BeforeCatalogFn, typename MutateCatalogFn>
        void ForEachWritableBundleCatalog(const std::vector<FileSystemPtr> &bundles,
                                          AssetCatalogCache                &catalogs,
                                          BeforeCatalogFn                 &&beforeCatalog,
                                          MutateCatalogFn                 &&mutateCatalog)
        {
            for (const auto &fs : bundles) {
                FileLockPtr lock;
                if (!AcquireProductLockWithRetry(fs, FilePath("product.lock"), lock)) {
                    continue;
                }
                beforeCatalog(fs);
                catalogs.Invalidate(fs);
                AssetCatalog catalog;
                bool         existed = false;
                if (AssetCatalog::Load(fs, catalog, &existed) && existed && mutateCatalog(catalog)) {
                    catalogs.Save(fs, catalog);
                }
            }
        }

        template <typename MutateCatalogFn>
        void ForEachWritableBundleCatalog(const std::vector<FileSystemPtr> &bundles,
                                          AssetCatalogCache                &catalogs,
                                          MutateCatalogFn                 &&mutateCatalog)
        {
            ForEachWritableBundleCatalog(bundles, catalogs, [](const FileSystemPtr &) {}, std::forward<MutateCatalogFn>(mutateCatalog));
        }
    } // namespace

    std::string
    DescribeAssetOperation(std::string_view message, AssetCommitState state, std::string_view stage, std::span<const AssetRecoveryIssue> recovery)
    {
        std::string result(message);
        if (state == AssetCommitState::CommittedNeedsRepair) {
            result += "; committed, repair required";
        } else if (state == AssetCommitState::RollbackFailed) {
            result += "; rollback failed";
        }
        if (!stage.empty()) {
            result += "; stage: " + std::string(stage);
        }
        for (const auto &issue : recovery) {
            result += "; " + issue.stage + " at " + issue.path.GetStr() + ": " + issue.status.message;
        }
        return result;
    }

    AssetFileWriteResult SaveAtomic(const FileSystemPtr &fs, const FilePath &path, const std::string &text)
    {
        AssetFileWriteResult result;
        const auto           bytes = std::span<const uint8_t>(reinterpret_cast<const uint8_t *>(text.data()), text.size());
        // Preserve failed exclusive-write files for recovery rather than removing unowned paths.
        asset_io::SaveBytesAtomic(fs, path, bytes, &result.status, &result.recovery, "write-temporary", "remove-temporary", false);
        return result;
    }

    FilePath ProductFilePath(const Uuid &uuid)
    {
        const auto name = uuid.ToString();
        return FilePath(name.substr(0, 2) + "/" + name + ".bin");
    }

    AssetPtr AssetManager::CreateBuildAsset(const Uuid &uuid, const Name &type) const
    {
        std::shared_lock<std::shared_mutex> hLock(handlerMutex);
        const auto                          handler = assetHandlers.find(type);
        if (!uuid || handler == assetHandlers.end() || !handler->second) {
            return {};
        }
        auto asset = handler->second->CreateAsset();
        if (!asset) {
            return {};
        }
        asset->constructionOwner = handler->second->constructionOwner;
        asset->SetUuid(uuid);
        asset->SetType(type);
        return asset;
    }

    ProductStatus AssetManager::EncodeProduct(const AssetPtr &asset, std::vector<uint8_t> &out) const
    {
        if (!asset || !asset->GetUuid() || asset->GetStatus() != AssetBase::Status::INITIAL) {
            return {ProductError::InvalidData, "product publication requires a fresh build asset"};
        }
        OMemoryArchive header;
        const auto buildBulk = asset->GetBuildBulk();
        {
            std::shared_lock<std::shared_mutex> hLock(handlerMutex);
            const auto                          handler = assetHandlers.find(asset->GetType());
            if (handler == assetHandlers.end() || !handler->second) {
                return {ProductError::InvalidData, "product handler is unavailable"};
            }
            if (!handler->second->SaveChecked(header, asset) || header.Size() == 0 || header.Size() > ProductCodec::MAX_HEADER_BYTES) {
                return {ProductError::InvalidData, "product handler failed checked serialization"};
            }
            IMemoryArchive validationInput(header.Data(), header.Size());
            const auto     validationAsset = handler->second->CreateAsset();
            if (!validationAsset || !handler->second->Load(validationInput, validationAsset) ||
                !handler->second->ValidateProductBulk(*validationAsset, buildBulk.size())) {
                return {ProductError::InvalidData, "encoded product failed handler validation"};
            }
        }
        return ProductCodec::EncodePayload(asset->uuid, asset->type.GetStr(), asset->dependencies,
                                           {reinterpret_cast<const uint8_t *>(header.Data()), header.Size()}, buildBulk, compressProducts,
                                           compressionMethod, out, asset->dependencyFlags);
    }

    void AssetManager::NotifyProductsChanged(std::span<const Uuid> products, const FileSystemPtr &changedBundleFs)
    {
        if (changedBundleFs) {
            productCatalogs.Invalidate(changedBundleFs);
            (void)productCatalogs.Get(changedBundleFs);
        }
        std::vector<Uuid> affected;
        {
            std::lock_guard<std::mutex> lock(slotMutex);
            std::unordered_set<Uuid> visited;
            std::vector<Uuid>        direct;
            std::queue<Uuid>         pending;
            direct.reserve(products.size());
            for (const auto &id : products) {
                if (id && visited.insert(id).second) {
                    direct.push_back(id);
                    pending.push(id);
                }
            }
            while (!pending.empty()) {
                const Uuid current = pending.front();
                pending.pop();
                affected.push_back(current);
                assetGenerations[current] = nextAssetGeneration.fetch_add(1, std::memory_order_acq_rel) + 1;
                if (!pendingJobs.contains(current)) {
                    assets.erase(current);
                }
                if (const auto rev = reverseDeps.find(current); rev != reverseDeps.end()) {
                    for (const auto &dependent : rev->second) {
                        if (visited.insert(dependent).second) {
                            pending.push(dependent);
                        }
                    }
                }
            }
            const uint64_t nextSerial = productChangeSerial.fetch_add(1, std::memory_order_acq_rel) + 1;
            changeFeed.push_back({nextSerial, std::move(direct), affected});
            if (changeFeed.size() > MAX_CHANGE_FEED) {
                changeFeed.pop_front();
            }
        }
        if (!affected.empty()) {
            ThreadDispatcher::Get()->PostToMain([ids = std::move(affected)]() {
                for (const auto &id : ids) {
                    AssetEvent::BroadCast(id, &IAssetEvent::OnAssetReload);
                }
            });
        }
    }

    ProductStatus
    AssetManager::SaveAsset(const AssetPtr &asset, const ProductBundleKey &bundle, const std::shared_ptr<const AssetPublicationGuard> &publication)
    {
        return SaveProducts(std::array<AssetPtr, 1>{asset}, bundle, publication);
    }

    ProductStatus AssetManager::SaveProducts(std::span<const AssetPtr>                           products,
                                             const ProductBundleKey                             &bundle,
                                             const std::shared_ptr<const AssetPublicationGuard> &publication)
    {
        if (products.empty() || products.size() > 4096) {
            return {ProductError::InvalidData, "product publication requires products within the batch limit"};
        }
        // Encode outside all file/slot locks.
        std::vector<EncodedProduct> encoded;
        encoded.reserve(products.size());
        for (const auto &product : products) {
            if (!product) {
                return {ProductError::InvalidData, "missing product"};
            }
            EncodedProduct output;
            output.uuid            = product->GetUuid();
            output.type            = product->GetType().GetStr();
            output.dependencies    = product->dependencies;
            output.dependencyFlags = product->dependencyFlags;
            if (const auto status = EncodeProduct(product, output.bytes); !status) {
                return status;
            }
            UnpackEncodedPrefix(output);
            encoded.emplace_back(std::move(output));
        }
        return PublishProducts(encoded, bundle, publication);
    }

    ProductStatus AssetManager::SaveProductData(std::span<const AssetProductData>                   products,
                                                const ProductBundleKey                             &bundle,
                                                const std::shared_ptr<const AssetPublicationGuard> &publication)
    {
        if (products.empty() || products.size() > 4096) {
            return {ProductError::InvalidData, "product publication requires products within the batch limit"};
        }
        std::vector<EncodedProduct> encoded;
        encoded.reserve(products.size());
        for (const auto &product : products) {
            EncodedProduct output;
            output.uuid            = product.uuid;
            output.type            = product.type;
            output.dependencies    = product.dependencies;
            output.dependencyFlags = product.dependencyFlags;
            if (const auto status = ProductCodec::EncodePayload(product.uuid, product.type, product.dependencies, product.payload, product.bulk,
                                                                compressProducts, compressionMethod, output.bytes, product.dependencyFlags);
                !status) {
                return status;
            }
            UnpackEncodedPrefix(output);
            encoded.emplace_back(std::move(output));
        }
        return PublishProducts(encoded, bundle, publication);
    }

    ProductStatus AssetManager::RecoverPendingProductTransaction(const FileSystemPtr &fs, bool sweepOrphanBackups, bool lockAlreadyHeld)
    {
        if (!fs || fs->IsReadOnly()) {
            return {};
        }
        const FilePath txnPath(PRODUCT_TXN_FILENAME);
        if (lockAlreadyHeld && !sweepOrphanBackups && !fs->FileExist(txnPath)) {
            return {};
        }

        FileLockPtr heldLock;
        if (!lockAlreadyHeld) {
            const auto locked = AcquireProductLockWithRetry(fs, FilePath("product.lock"), heldLock);
            if (!locked) {
                if (locked.error == FileOperationError::Unsupported) {
                    return {};
                }
                return FileStatus(locked);
            }
        }

        if (!fs->FileExist(txnPath)) {
            if (sweepOrphanBackups) {
                SweepOrphanBackups(fs);
            }
            return {};
        }

        const auto makeTxnError = [&](std::string        message,
                                      FileOperationError fileError,
                                      std::string        detail,
                                      const char        *stage = "recover-product-transaction",
                                      const FilePath    *path  = nullptr) -> ProductStatus {
            return {ProductError::IOError,
                    std::move(message),
                    AssetCommitState::RollbackFailed,
                    stage,
                    {{stage, fs->GetPath() / (path != nullptr ? *path : txnPath), {fileError, std::move(detail)}}}};
        };

        const auto           txnFile = fs->OpenFile(txnPath);
        std::vector<uint8_t> txnBytes;
        if (!txnFile || !txnFile->ReadBin(txnBytes) || txnBytes.empty()) {
            return makeTxnError("Unable to read pending product.txn journal", FileOperationError::IOError, "failed to read product.txn");
        }

        rapidjson::Document doc;
        doc.Parse(reinterpret_cast<const char *>(txnBytes.data()), txnBytes.size());
        if (doc.HasParseError() || !doc.IsArray() || doc.Empty()) {
            return makeTxnError("Malformed pending product.txn journal", FileOperationError::IOError, "invalid product.txn JSON");
        }

        struct TxnEntry {
            Uuid     uuid;
            FilePath finalPath;
            FilePath backupPath;
            bool     existedBefore = false;
        };
        std::vector<TxnEntry> entries;
        std::vector<Uuid>     recoveredUuids;
        entries.reserve(doc.Size());
        recoveredUuids.reserve(doc.Size());

        for (const auto &v : doc.GetArray()) {
            if (!v.IsObject() || !v.HasMember("uuid") || !v["uuid"].IsString() || !v.HasMember("finalPath") || !v["finalPath"].IsString() ||
                !v.HasMember("backupPath") || !v["backupPath"].IsString() || !v.HasMember("existedBefore") || !v["existedBefore"].IsBool()) {
                return makeTxnError("Invalid entry in pending product.txn journal", FileOperationError::IOError, "invalid product.txn entry");
            }
            Uuid id;
            if (!Uuid::TryParseCanonical(std::string_view(v["uuid"].GetString(), v["uuid"].GetStringLength()), id) || !id) {
                return makeTxnError("Invalid UUID in pending product.txn journal", FileOperationError::IOError, "invalid UUID in product.txn");
            }
            const std::string_view rawFinal(v["finalPath"].GetString(), v["finalPath"].GetStringLength());
            std::string            normFinal;
            if (!NormalizeLogicalPath(rawFinal, normFinal)) {
                return makeTxnError("Unsafe finalPath in pending product.txn journal", FileOperationError::InvalidPath,
                                    "invalid finalPath in product.txn");
            }
            const bool             existedBefore = v["existedBefore"].GetBool();
            const std::string_view rawBackup(v["backupPath"].GetString(), v["backupPath"].GetStringLength());
            std::string            normBackup;
            if ((existedBefore && rawBackup.empty()) ||
                (!rawBackup.empty() && (!NormalizeLogicalPath(rawBackup, normBackup) || normBackup == normFinal))) {
                return makeTxnError(existedBefore ? "Unsafe or missing backupPath in pending product.txn journal"
                                                  : "Unsafe backupPath in pending product.txn journal",
                                    FileOperationError::InvalidPath, "invalid backupPath in product.txn");
            }
            entries.push_back({id, FilePath(normFinal), normBackup.empty() ? FilePath{} : FilePath(normBackup), existedBefore});
            recoveredUuids.push_back(id);
        }

        for (const auto &entry : entries) {
            if (entry.existedBefore && !fs->FileExist(entry.backupPath)) {
                return makeTxnError("Missing product backup required for crash recovery", FileOperationError::IOError,
                                    "product backup file is missing", "restore-product-backup", &entry.backupPath);
            }
        }

        MarkProductsReplacing(recoveredUuids);

        ProductStatus recoveryStatus;
        bool          allOk                 = true;
        const auto    recordRecoveryFailure = [&](const char *stage, const char *message, const FilePath &relPath, const FileOperationStatus &st) {
            allOk                  = false;
            recoveryStatus.error   = ProductError::IOError;
            recoveryStatus.state   = AssetCommitState::RollbackFailed;
            recoveryStatus.stage   = stage;
            recoveryStatus.message = message;
            recoveryStatus.recovery.push_back({stage, fs->GetPath() / relPath, st});
        };

        for (auto it = entries.rbegin(); it != entries.rend(); ++it) {
            if (it->existedBefore) {
                if (const auto restored = fs->ReplaceFileAtomic(it->backupPath, it->finalPath); !restored) {
                    recordRecoveryFailure("restore-product-backup", "Failed to restore product backup during crash recovery", it->backupPath,
                                          restored);
                }
            } else {
                if (fs->FileExist(it->finalPath)) {
                    if (const auto removed = fs->RemoveFile(it->finalPath); !removed) {
                        recordRecoveryFailure("remove-product-file", "Failed to remove uncommitted product during crash recovery", it->finalPath,
                                              removed);
                    }
                }
                if (!it->backupPath.GetStr().empty() && fs->FileExist(it->backupPath)) {
                    if (const auto removed = fs->RemoveFile(it->backupPath); !removed) {
                        recordRecoveryFailure("remove-product-backup", "Failed to remove stale product backup during crash recovery", it->backupPath,
                                              removed);
                    }
                }
            }
        }

        if (allOk) {
            if (const auto removedTxn = fs->RemoveFile(txnPath); !removedTxn) {
                recordRecoveryFailure("remove-product-txn", "Failed to remove recovered product.txn journal", txnPath, removedTxn);
            } else {
                SweepOrphanBackups(fs);
            }
        }

        heldLock.reset();
        NotifyProductsChanged(recoveredUuids, fs);
        return allOk ? ProductStatus{} : recoveryStatus;
    }

    ProductStatus AssetManager::PublishProducts(std::span<const EncodedProduct>                     products,
                                                const ProductBundleKey                             &bundleKey,
                                                const std::shared_ptr<const AssetPublicationGuard> &publication)
    {
        const auto filesystem = GetBundleFs(bundleKey);
        if (!filesystem) {
            return {ProductError::NotFound, "product bundle is unavailable"};
        }
        if (filesystem->IsReadOnly()) {
            return {ProductError::Unsupported, "product bundle filesystem is read-only"};
        }

        struct Output {
            const EncodedProduct *product       = nullptr;
            FilePath              finalPath;
            FilePath              staging;
            FilePath              backup;
            bool                  ownedStaging  = false;
            bool                  ownedBackup   = false;
            bool                  committed     = false;
            bool                  existedBefore = false;
        };
        std::unordered_set<Uuid> unique;
        std::vector<Output>      outputs;
        std::vector<Uuid>        published;
        outputs.reserve(products.size());
        published.reserve(products.size());
        for (const auto &product : products) {
            if (!product.uuid || product.bytes.empty() || !unique.insert(product.uuid).second) {
                return {ProductError::InvalidData, "product publication requires unique valid products"};
            }
            Output output;
            output.product   = &product;
            output.finalPath = ProductFilePath(product.uuid);
            output.staging   = FilePath(output.finalPath.GetStr() + "." + asset_io::ShortTempToken() + ".tmp");
            outputs.emplace_back(std::move(output));
            published.emplace_back(product.uuid);
        }

        const FilePath txnPath(PRODUCT_TXN_FILENAME);
        bool           txnWritten = false;

        const auto cleanupStaging = [&](ProductStatus status) {
            for (auto &output : outputs) {
                if (output.ownedStaging) {
                    if (const auto removed = filesystem->RemoveFile(output.staging); !removed) {
                        status.error = ProductError::IOError;
                        status.message += "; cleanup failed: " + removed.message;
                        status.recovery.push_back({"remove-product-staging", filesystem->GetPath() / output.staging, removed});
                    }
                    output.ownedStaging = false;
                }
            }
            return status;
        };

        const auto cleanupTxnAndBackups = [&](std::vector<AssetRecoveryIssue> *outRecovery) -> bool {
            bool ok = true;
            if (txnWritten) {
                if (const auto removed = filesystem->RemoveFile(txnPath); !removed) {
                    ok = false;
                    if (outRecovery != nullptr) {
                        outRecovery->push_back({"remove-product-txn", filesystem->GetPath() / txnPath, removed});
                    }
                    // Retain backups while product.txn still exists so recovery never sees dangling entries.
                    return false;
                }
                txnWritten = false;
            }
            for (auto &output : outputs) {
                if (output.ownedBackup) {
                    if (const auto removed = filesystem->RemoveFile(output.backup); !removed) {
                        ok = false;
                        if (outRecovery != nullptr) {
                            outRecovery->push_back({"remove-product-backup", filesystem->GetPath() / output.backup, removed});
                        }
                    } else {
                        output.ownedBackup = false;
                    }
                }
            }
            return ok;
        };

        // Stage all temporary product files OUTSIDE product.lock and publicationGuard so large disk I/O
        // does not serialize unrelated cooks or time out directory locks.
        for (auto &output : outputs) {
            if (const auto status = filesystem->WriteFileExclusive(output.staging, output.product->bytes); !status) {
                auto failed  = FileStatus(status);
                failed.stage = "stage-product";
                if (status.error != FileOperationError::AlreadyExists && filesystem->FileExist(output.staging)) {
                    failed.recovery.push_back({"stage-product", filesystem->GetPath() / output.staging, status});
                }
                return cleanupStaging(std::move(failed));
            }
            output.ownedStaging     = true;
            const auto stagedFile   = filesystem->OpenFile(output.staging);
            uint64_t   stagedLength = 0;
            if (!stagedFile || !stagedFile->GetSize(stagedLength) || stagedLength != output.product->bytes.size()) {
                return cleanupStaging({ProductError::IOError, "staged product size differs from encoded bytes"});
            }
        }

        const auto activeWave    = ScopedCookWavePublication::Active();
        const bool matchesWaveFs = (activeWave.targetFs != nullptr && activeWave.targetFs == filesystem.Get());
        const auto effectivePub  = (!publication && matchesWaveFs) ? activeWave.guard : publication;
        auto      *effectiveSink = (effectivePub && effectivePub->batchSink != nullptr)
                                       ? effectivePub->batchSink
                                       : ((matchesWaveFs && activeWave.guard) ? activeWave.guard->batchSink : nullptr);

        // Short critical section: guard check -> product.lock -> crash recovery -> backups -> atomic renames -> catalog.bin.
        std::unique_ptr<AssetPublicationScope> sourceScope;
        if (effectivePub) {
            if (const auto status = effectivePub->Acquire(sourceScope); !status) {
                return cleanupStaging(status);
            }
        }
        std::unique_ptr<AssetPublicationScope> waveGuardScope;
        if (matchesWaveFs && activeWave.guard && activeWave.guard.get() != effectivePub.get()) {
            if (const auto status = activeWave.guard->Acquire(waveGuardScope); !status) {
                return cleanupStaging(status);
            }
        }
        FileLockPtr lock;
        if (const auto locked = AcquireProductLockWithRetry(filesystem, FilePath("product.lock"), lock); !locked) {
            return cleanupStaging(FileStatus(locked));
        }

        if (const auto recovered = RecoverPendingProductTransaction(filesystem, false, true); !recovered) {
            return cleanupStaging(recovered);
        }

        const bool deferCatalogToBatch = (effectiveSink != nullptr);

        struct PathSelection {
            std::string canonical;
            Uuid        product;
            Uuid        selected;
            Uuid        observed;
            bool        resolved = false;
            bool        known    = false;
        };
        std::vector<PathSelection> selections;
        if (!deferCatalogToBatch && sourceCatalog) {
            productCatalogs.Invalidate(filesystem);
            const auto initial = productCatalogs.Get(filesystem);
            for (const auto &product : products) {
                std::string sourcePath;
                if (!sourceCatalog->GetSourcePath(product.uuid, sourcePath)) {
                    continue;
                }
                std::string canonical;
                if (!NormalizeLogicalPath(sourcePath, canonical)) {
                    continue;
                }
                PathSelection selection{canonical, product.uuid, {}, initial->FindPath(canonical), false, false};
                selection.resolved = sourceCatalog->ResolvePath(canonical, selection.selected);
                selection.known    = !selection.observed || sourceCatalog->Exists(selection.observed);
                selections.emplace_back(std::move(selection));
            }
        }

        for (auto &output : outputs) {
            output.existedBefore = filesystem->FileExist(output.finalPath);
        }

        // Multi-product batches back up pre-existing targets and journal into product.txn for all-old/all-new rollback.
        if (outputs.size() > 1) {
            std::vector<ProductTxnRecord> txnRecords;
            txnRecords.reserve(outputs.size());
            for (auto &output : outputs) {
                std::string normFinal;
                (void)NormalizeLogicalPath(output.finalPath.GetStr(), normFinal);
                std::string normBackup;
                if (output.existedBefore) {
                    output.backup = FilePath(output.finalPath.GetStr() + "." + asset_io::ShortTempToken() + ".bak");
                    (void)NormalizeLogicalPath(output.backup.GetStr(), normBackup);
                    FileOperationStatus bakStatus;
                    if (!CreateProductBackup(filesystem, output.finalPath, output.backup, bakStatus)) {
                        auto failed  = FileStatus(bakStatus);
                        failed.stage = "backup-product";
                        failed.state = AssetCommitState::NotCommitted;
                        (void)cleanupTxnAndBackups(&failed.recovery);
                        return cleanupStaging(std::move(failed));
                    }
                    output.ownedBackup = true;
                }
                txnRecords.push_back({output.product->uuid, std::move(normFinal), std::move(normBackup), output.existedBefore});
            }
            const auto txnBytes = SerializeProductTxn(txnRecords);
            if (const auto written = filesystem->WriteFileExclusive(txnPath, txnBytes); !written) {
                auto failed  = FileStatus(written);
                failed.stage = "write-product-txn";
                failed.state = AssetCommitState::NotCommitted;
                if (written.error != FileOperationError::AlreadyExists && filesystem->FileExist(txnPath)) {
                    (void)filesystem->RemoveFile(txnPath);
                }
                (void)cleanupTxnAndBackups(&failed.recovery);
                return cleanupStaging(std::move(failed));
            }
            txnWritten = true;
        }

        // Advance per-UUID generations ahead of atomic replacement so concurrent loads cannot pair old headers with new bulk.
        MarkProductsReplacing(published);

        uint32_t replaced = 0;
        for (size_t i = 0; i < outputs.size(); ++i) {
            auto &output = outputs[i];
            if (const auto status = filesystem->ReplaceFileAtomic(output.staging, output.finalPath); !status) {
                auto failed  = FileStatus(status);
                failed.stage = "replace-product";
                failed.state = AssetCommitState::NotCommitted;
                failed       = cleanupStaging(std::move(failed));

                if (replaced == 0) {
                    (void)cleanupTxnAndBackups(&failed.recovery);
                    return failed;
                }

                // Reverse-order true rollback for all already-replaced sibling outputs.
                bool              rollbackOk = true;
                std::vector<Uuid> touchedUuids;
                touchedUuids.reserve(replaced);
                for (size_t rev = i; rev > 0; --rev) {
                    auto &prev = outputs[rev - 1];
                    if (!prev.committed) {
                        continue;
                    }
                    touchedUuids.push_back(prev.product->uuid);
                    if (prev.existedBefore) {
                        if (const auto restored = filesystem->ReplaceFileAtomic(prev.backup, prev.finalPath); !restored) {
                            rollbackOk   = false;
                            failed.error = ProductError::IOError;
                            failed.message += "; restore backup failed: " + restored.message;
                            failed.recovery.push_back({"restore-product-backup", filesystem->GetPath() / prev.backup, restored});
                        } else {
                            prev.ownedBackup = false;
                            prev.committed   = false;
                        }
                    } else {
                        if (const auto removed = filesystem->RemoveFile(prev.finalPath); !removed) {
                            rollbackOk   = false;
                            failed.error = ProductError::IOError;
                            failed.message += "; cleanup failed: " + removed.message;
                            failed.recovery.push_back({"remove-product-file", filesystem->GetPath() / prev.finalPath, removed});
                        } else {
                            prev.committed = false;
                        }
                    }
                }

                // Always evict transient v2 cache entries and advance generations after rollback.
                NotifyProductsChanged(touchedUuids, filesystem);

                if (rollbackOk) {
                    if (!cleanupTxnAndBackups(&failed.recovery)) {
                        rollbackOk = false;
                    }
                } else if (txnWritten) {
                    // Narrow product.txn to only still-unrestored outputs so future recovery never sees consumed backups.
                    std::vector<ProductTxnRecord> remaining;
                    for (const auto &entry : outputs) {
                        if (!entry.committed) {
                            continue;
                        }
                        std::string normFinal;
                        std::string normBackup;
                        (void)NormalizeLogicalPath(entry.finalPath.GetStr(), normFinal);
                        if (entry.existedBefore) {
                            (void)NormalizeLogicalPath(entry.backup.GetStr(), normBackup);
                        }
                        remaining.push_back({entry.product->uuid, std::move(normFinal), std::move(normBackup), entry.existedBefore});
                    }
                    if (!remaining.empty() && asset_io::SaveBytesAtomic(filesystem, txnPath, SerializeProductTxn(remaining))) {
                        for (auto &entry : outputs) {
                            if (!entry.committed && entry.ownedBackup) {
                                if (filesystem->RemoveFile(entry.backup)) {
                                    entry.ownedBackup = false;
                                }
                            }
                        }
                    }
                }

                failed.state = rollbackOk ? AssetCommitState::NotCommitted : AssetCommitState::RollbackFailed;
                return failed;
            }
            output.ownedStaging = false;
            output.committed    = true;
            ++replaced;
        }

        if (deferCatalogToBatch) {
            for (const auto &product : products) {
                CapturedCookProduct captured;
                captured.uuid            = product.uuid;
                captured.type            = product.type;
                captured.flags           = product.flags;
                captured.headerSize      = product.headerSize;
                captured.bulkSize        = product.bulkSize;
                captured.headerChecksum  = product.headerChecksum;
                captured.bulkChecksum    = product.bulkChecksum;
                captured.dependencies    = product.dependencies;
                captured.dependencyFlags = product.dependencyFlags;
                captured.bytes           = product.bytes;
                effectiveSink->Record(std::move(captured));
            }
            (void)cleanupTxnAndBackups(nullptr);
            productCatalogs.Invalidate(filesystem);
            lock.reset();
            waveGuardScope.reset();
            sourceScope.reset();
            {
                std::lock_guard<std::mutex> depLock(slotMutex);
                for (const auto &product : products) {
                    UpdateRegisteredDepsLocked(product.uuid, product.dependencies);
                    if (!pendingJobs.contains(product.uuid)) {
                        assets.erase(product.uuid);
                    }
                }
            }
            return {ProductError::None, {}, AssetCommitState::Committed};
        }

        const auto finalizeCommitted = [&](std::vector<AssetRecoveryIssue> *outRecovery) {
            (void)cleanupTxnAndBackups(outRecovery);
            lock.reset();
            waveGuardScope.reset();
            sourceScope.reset();
            {
                std::lock_guard<std::mutex> depLock(slotMutex);
                for (const auto &product : products) {
                    UpdateRegisteredDepsLocked(product.uuid, product.dependencies);
                }
            }
            NotifyProductsChanged(published, filesystem);
        };

        {
            productCatalogs.Invalidate(filesystem);
            AssetCatalog catalog;
            bool         catalogExisted = false;
            if (!AssetCatalog::Load(filesystem, catalog, &catalogExisted) && catalogExisted) {
                std::vector<AssetRecoveryIssue> recovery;
                finalizeCommitted(&recovery);
                return {ProductError::IOError,
                        "Products committed; existing product catalog is unreadable or corrupt",
                        AssetCommitState::CommittedNeedsRepair,
                        "load-product-catalog",
                        std::move(recovery)};
            }
            for (const auto &product : products) {
                AssetCatalogEntry entry;
                if (AssetCatalogEntry existing; catalog.GetEntry(product.uuid, existing)) {
                    entry.path = std::move(existing.path);
                }
                entry.uuid            = product.uuid;
                entry.type            = product.type;
                entry.cookKey.clear(); // Direct PublishProducts overwrites invalidate any previous SCAT v2 cookKey.
                entry.flags           = product.flags;
                entry.headerSize      = product.headerSize;
                entry.bulkSize        = product.bulkSize;
                entry.contentChecksum = product.headerChecksum;
                entry.dependencies.reserve(product.dependencies.size());
                for (size_t i = 0; i < product.dependencies.size(); ++i) {
                    const uint32_t depFlag = i < product.dependencyFlags.size() ? product.dependencyFlags[i] : 0u;
                    entry.dependencies.push_back({product.dependencies[i], depFlag});
                }
                catalog.Upsert(entry);
            }
            if (sourceCatalog) {
                for (const auto &selection : selections) {
                    const auto currentId = catalog.FindPath(selection.canonical);
                    // A newer worker may have published an overlay outside this catalog's snapshot.
                    if (currentId != selection.observed || !selection.known) {
                        continue;
                    }
                    if (selection.resolved && selection.selected == selection.product) {
                        catalog.SetPath(selection.product, selection.canonical);
                    } else if (currentId && (!selection.resolved || currentId != selection.selected)) {
                        catalog.RemovePath(selection.canonical);
                    }
                }
            }
            if (const auto saved = productCatalogs.Save(filesystem, catalog); !saved) {
                auto recovery = saved.recovery;
                finalizeCommitted(&recovery);
                return {ProductError::IOError,
                        "Products committed; product catalog requires repair: " + saved.status.message,
                        AssetCommitState::CommittedNeedsRepair,
                        "publish-product-catalog",
                        std::move(recovery)};
            }
        }

        finalizeCommitted(nullptr);
        return {ProductError::None, {}, AssetCommitState::Committed};
    }

    FileSystemPtr AssetManager::GetBundleFileSystem(const ProductBundleKey &key) const
    {
        return GetBundleFs(key);
    }

    void AssetManager::RemoveProductsFromWritableBundles(std::span<const Uuid> uuids)
    {
        if (uuids.empty()) {
            return;
        }
        const auto writableBundles = SnapshotWritableBundleAndCookFileSystems();
        if (writableBundles.empty()) {
            return;
        }

        MarkProductsReplacing(uuids);
        ForEachWritableBundleCatalog(
            writableBundles, productCatalogs,
            [&](const FileSystemPtr &fs) {
                for (const auto &id : uuids) {
                    if (id) {
                        const auto path = ProductFilePath(id);
                        if (fs->FileExist(path)) {
                            fs->RemoveFile(path);
                        }
                    }
                }
            },
            [&](AssetCatalog &catalog) {
                bool changed = false;
                for (const auto &id : uuids) {
                    if (id && catalog.RemoveUuid(id)) {
                        changed = true;
                    }
                }
                return changed;
            });
        NotifyProductsChanged(uuids);
        {
            std::lock_guard<std::mutex> depLock(slotMutex);
            for (const auto &id : uuids) {
                if (id) {
                    UnregisterDepsLocked(id);
                }
            }
        }
    }

    void AssetManager::RemoveProductPathFromWritableBundles(std::string_view logicalPath)
    {
        std::string canonical;
        if (!NormalizeLogicalPath(logicalPath, canonical)) {
            return;
        }
        ForEachWritableBundleCatalog(SnapshotWritableBundleAndCookFileSystems(), productCatalogs,
                                     [&](AssetCatalog &catalog) { return catalog.RemovePath(canonical); });
    }

    void AssetManager::RenameProductPathInWritableBundles(const Uuid &uuid, std::string_view fromPath, std::string_view toPath)
    {
        std::string canonicalFrom;
        std::string canonicalTo;
        const bool  hasFrom = NormalizeLogicalPath(fromPath, canonicalFrom);
        const bool  hasTo   = !toPath.empty() && NormalizeLogicalPath(toPath, canonicalTo);
        if (!hasFrom && !hasTo) {
            return;
        }
        ForEachWritableBundleCatalog(SnapshotWritableBundleAndCookFileSystems(), productCatalogs, [&](AssetCatalog &catalog) {
            bool changed = false;
            if (hasFrom && catalog.RemovePath(canonicalFrom)) {
                changed = true;
            }
            AssetCatalogEntry entry;
            if (hasTo && uuid && catalog.GetEntry(uuid, entry)) {
                catalog.SetPath(uuid, canonicalTo);
                changed = true;
            }
            return changed;
        });
    }

} // namespace sky
