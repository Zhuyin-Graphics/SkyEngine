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
            const std::string rootStr = fs->GetPath().GetStr();
            if (!rootStr.empty()) {
                const std::filesystem::path root = ToNativeFsPath(std::filesystem::path(rootStr));
                std::error_code             ec;
                if (!std::filesystem::is_directory(root, ec) || ec) {
                    return;
                }
                std::vector<FilePath> toRemove;
                for (std::filesystem::recursive_directory_iterator it(root, ec), end; !ec && it != end; it.increment(ec)) {
                    std::error_code entryEc;
                    if (it->is_directory(entryEc) && !entryEc) {
                        if (it->path().filename() == ".bulk_gen") {
                            it.disable_recursion_pending();
                        }
                        continue;
                    }
                    if (!it->is_regular_file(entryEc) || entryEc) {
                        continue;
                    }
                    if (it->path().filename().string().ends_with(".bak")) {
                        std::error_code relEc;
                        const auto      rel = std::filesystem::relative(it->path(), root, relEc);
                        if (!relEc && !rel.empty()) {
                            toRemove.emplace_back(rel.generic_string());
                        }
                    }
                }
                for (const auto &rel : toRemove) {
                    (void)fs->RemoveFile(rel);
                }
                return;
            }
            std::vector<std::string> files;
            if (fs->ListFiles(files)) {
                for (const auto &f : files) {
                    if (f.ends_with(".bak")) {
                        (void)fs->RemoveFile(FilePath(f));
                    }
                }
            }
        }

        template <typename EncodedT>
        void UnpackEncodedPrefix(EncodedT &output)
        {
            if (output.bytes.size() >= ASSET_PRODUCT_HEADER_BYTES) {
                output.flags          = asset_io::ReadU32LE(output.bytes.data() + 8);
                output.headerSize     = asset_io::ReadU64LE(output.bytes.data() + 32);
                output.headerChecksum = asset_io::ReadU64LE(output.bytes.data() + 40);
                output.bulkSize       = asset_io::ReadU64LE(output.bytes.data() + 48);
            }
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

        const auto           txnFile = fs->OpenFile(txnPath);
        std::vector<uint8_t> txnBytes;
        if (!txnFile || !txnFile->ReadBin(txnBytes) || txnBytes.empty()) {
            return {ProductError::IOError,
                    "Unable to read pending product.txn journal",
                    AssetCommitState::RollbackFailed,
                    "recover-product-transaction",
                    {{"recover-product-transaction", fs->GetPath() / txnPath, {FileOperationError::IOError, "failed to read product.txn"}}}};
        }

        rapidjson::Document doc;
        doc.Parse(reinterpret_cast<const char *>(txnBytes.data()), txnBytes.size());
        if (doc.HasParseError() || !doc.IsArray() || doc.Empty()) {
            return {ProductError::IOError,
                    "Malformed pending product.txn journal",
                    AssetCommitState::RollbackFailed,
                    "recover-product-transaction",
                    {{"recover-product-transaction", fs->GetPath() / txnPath, {FileOperationError::IOError, "invalid product.txn JSON"}}}};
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
                return {ProductError::IOError,
                        "Invalid entry in pending product.txn journal",
                        AssetCommitState::RollbackFailed,
                        "recover-product-transaction",
                        {{"recover-product-transaction", fs->GetPath() / txnPath, {FileOperationError::IOError, "invalid product.txn entry"}}}};
            }
            Uuid id;
            if (!Uuid::TryParseCanonical(std::string_view(v["uuid"].GetString(), v["uuid"].GetStringLength()), id) || !id) {
                return {ProductError::IOError,
                        "Invalid UUID in pending product.txn journal",
                        AssetCommitState::RollbackFailed,
                        "recover-product-transaction",
                        {{"recover-product-transaction", fs->GetPath() / txnPath, {FileOperationError::IOError, "invalid UUID in product.txn"}}}};
            }
            const std::string_view rawFinal(v["finalPath"].GetString(), v["finalPath"].GetStringLength());
            std::string            normFinal;
            if (!NormalizeLogicalPath(rawFinal, normFinal)) {
                return {ProductError::IOError,
                        "Unsafe finalPath in pending product.txn journal",
                        AssetCommitState::RollbackFailed,
                        "recover-product-transaction",
                        {{"recover-product-transaction", fs->GetPath() / txnPath,
                          {FileOperationError::InvalidPath, "invalid finalPath in product.txn"}}}};
            }
            const bool             existedBefore = v["existedBefore"].GetBool();
            const std::string_view rawBackup(v["backupPath"].GetString(), v["backupPath"].GetStringLength());
            std::string            normBackup;
            if (existedBefore) {
                if (rawBackup.empty() || !NormalizeLogicalPath(rawBackup, normBackup) || normBackup == normFinal) {
                    return {ProductError::IOError,
                            "Unsafe or missing backupPath in pending product.txn journal",
                            AssetCommitState::RollbackFailed,
                            "recover-product-transaction",
                            {{"recover-product-transaction", fs->GetPath() / txnPath,
                              {FileOperationError::InvalidPath, "invalid backupPath in product.txn"}}}};
                }
            } else if (!rawBackup.empty()) {
                if (!NormalizeLogicalPath(rawBackup, normBackup) || normBackup == normFinal) {
                    return {ProductError::IOError,
                            "Unsafe backupPath in pending product.txn journal",
                            AssetCommitState::RollbackFailed,
                            "recover-product-transaction",
                            {{"recover-product-transaction", fs->GetPath() / txnPath,
                              {FileOperationError::InvalidPath, "invalid backupPath in product.txn"}}}};
                }
            }
            entries.push_back({id, FilePath(normFinal), normBackup.empty() ? FilePath{} : FilePath(normBackup), existedBefore});
            recoveredUuids.push_back(id);
        }

        for (const auto &entry : entries) {
            if (entry.existedBefore && !fs->FileExist(entry.backupPath)) {
                return {ProductError::IOError,
                        "Missing product backup required for crash recovery",
                        AssetCommitState::RollbackFailed,
                        "restore-product-backup",
                        {{"restore-product-backup", fs->GetPath() / entry.backupPath,
                          {FileOperationError::IOError, "product backup file is missing"}}}};
            }
        }

        MarkProductsReplacing(recoveredUuids);

        ProductStatus recoveryStatus;
        bool          allOk = true;
        for (auto it = entries.rbegin(); it != entries.rend(); ++it) {
            if (it->existedBefore) {
                if (const auto restored = fs->ReplaceFileAtomic(it->backupPath, it->finalPath); !restored) {
                    allOk                  = false;
                    recoveryStatus.error   = ProductError::IOError;
                    recoveryStatus.state   = AssetCommitState::RollbackFailed;
                    recoveryStatus.stage   = "restore-product-backup";
                    recoveryStatus.message = "Failed to restore product backup during crash recovery";
                    recoveryStatus.recovery.push_back({"restore-product-backup", fs->GetPath() / it->backupPath, restored});
                }
            } else {
                if (fs->FileExist(it->finalPath)) {
                    if (const auto removed = fs->RemoveFile(it->finalPath); !removed) {
                        allOk                  = false;
                        recoveryStatus.error   = ProductError::IOError;
                        recoveryStatus.state   = AssetCommitState::RollbackFailed;
                        recoveryStatus.stage   = "remove-product-file";
                        recoveryStatus.message = "Failed to remove uncommitted product during crash recovery";
                        recoveryStatus.recovery.push_back({"remove-product-file", fs->GetPath() / it->finalPath, removed});
                    }
                }
                if (!it->backupPath.GetStr().empty() && fs->FileExist(it->backupPath)) {
                    if (const auto removed = fs->RemoveFile(it->backupPath); !removed) {
                        allOk                  = false;
                        recoveryStatus.error   = ProductError::IOError;
                        recoveryStatus.state   = AssetCommitState::RollbackFailed;
                        recoveryStatus.stage   = "remove-product-backup";
                        recoveryStatus.message = "Failed to remove stale product backup during crash recovery";
                        recoveryStatus.recovery.push_back({"remove-product-backup", fs->GetPath() / it->backupPath, removed});
                    }
                }
            }
        }

        if (allOk) {
            if (const auto removedTxn = fs->RemoveFile(txnPath); !removedTxn) {
                allOk                  = false;
                recoveryStatus.error   = ProductError::IOError;
                recoveryStatus.state   = AssetCommitState::RollbackFailed;
                recoveryStatus.stage   = "remove-product-txn";
                recoveryStatus.message = "Failed to remove recovered product.txn journal";
                recoveryStatus.recovery.push_back({"remove-product-txn", fs->GetPath() / txnPath, removedTxn});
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

        // Short critical section: guard check -> product.lock -> crash recovery -> backups -> atomic renames -> catalog.bin.
        std::unique_ptr<AssetPublicationScope> sourceScope;
        if (publication) {
            if (const auto status = publication->Acquire(sourceScope); !status) {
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

        struct PathSelection {
            std::string canonical;
            Uuid        product;
            Uuid        selected;
            Uuid        observed;
            bool        resolved = false;
            bool        known    = false;
        };
        std::vector<PathSelection> selections;
        if (sourceCatalog) {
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

        {
            productCatalogs.Invalidate(filesystem);
            AssetCatalog catalog;
            bool         catalogExisted = false;
            if (!AssetCatalog::Load(filesystem, catalog, &catalogExisted) && catalogExisted) {
                std::vector<AssetRecoveryIssue> recovery;
                (void)cleanupTxnAndBackups(&recovery);
                lock.reset();
                sourceScope.reset();
                {
                    std::lock_guard<std::mutex> depLock(slotMutex);
                    for (const auto &product : products) {
                        UpdateRegisteredDepsLocked(product.uuid, product.dependencies);
                    }
                }
                NotifyProductsChanged(published, filesystem);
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
                (void)cleanupTxnAndBackups(&recovery);
                lock.reset();
                sourceScope.reset();
                {
                    std::lock_guard<std::mutex> depLock(slotMutex);
                    for (const auto &product : products) {
                        UpdateRegisteredDepsLocked(product.uuid, product.dependencies);
                    }
                }
                NotifyProductsChanged(published, filesystem);
                return {ProductError::IOError,
                        "Products committed; product catalog requires repair: " + saved.status.message,
                        AssetCommitState::CommittedNeedsRepair,
                        "publish-product-catalog",
                        std::move(recovery)};
            }
        }

        (void)cleanupTxnAndBackups(nullptr);
        lock.reset();
        sourceScope.reset();
        {
            std::lock_guard<std::mutex> depLock(slotMutex);
            for (const auto &product : products) {
                UpdateRegisteredDepsLocked(product.uuid, product.dependencies);
            }
        }
        NotifyProductsChanged(published, filesystem);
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
        for (const auto &fs : writableBundles) {
            FileLockPtr lock;
            if (!AcquireProductLockWithRetry(fs, FilePath("product.lock"), lock)) {
                continue;
            }
            for (const auto &id : uuids) {
                if (id) {
                    const auto path = ProductFilePath(id);
                    if (fs->FileExist(path)) {
                        fs->RemoveFile(path);
                    }
                }
            }
            productCatalogs.Invalidate(fs);
            AssetCatalog catalog;
            bool         existed = false;
            if (AssetCatalog::Load(fs, catalog, &existed) && existed) {
                bool changed = false;
                for (const auto &id : uuids) {
                    if (id && catalog.RemoveUuid(id)) {
                        changed = true;
                    }
                }
                if (changed) {
                    productCatalogs.Save(fs, catalog);
                }
            }
        }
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
        for (const auto &fs : SnapshotWritableBundleAndCookFileSystems()) {
            FileLockPtr lock;
            if (!AcquireProductLockWithRetry(fs, FilePath("product.lock"), lock)) {
                continue;
            }
            productCatalogs.Invalidate(fs);
            AssetCatalog catalog;
            bool         existed = false;
            if (AssetCatalog::Load(fs, catalog, &existed) && existed) {
                if (catalog.RemovePath(canonical)) {
                    productCatalogs.Save(fs, catalog);
                }
            }
        }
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
        for (const auto &fs : SnapshotWritableBundleAndCookFileSystems()) {
            FileLockPtr lock;
            if (!AcquireProductLockWithRetry(fs, FilePath("product.lock"), lock)) {
                continue;
            }
            productCatalogs.Invalidate(fs);
            AssetCatalog catalog;
            bool         existed = false;
            if (AssetCatalog::Load(fs, catalog, &existed) && existed) {
                bool changed = false;
                if (hasFrom && catalog.RemovePath(canonicalFrom)) {
                    changed = true;
                }
                AssetCatalogEntry entry;
                if (hasTo && uuid && catalog.GetEntry(uuid, entry)) {
                    catalog.SetPath(uuid, canonicalTo);
                    changed = true;
                }
                if (changed) {
                    productCatalogs.Save(fs, catalog);
                }
            }
        }
    }

} // namespace sky
