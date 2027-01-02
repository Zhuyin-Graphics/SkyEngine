//
// Unified C++ CookEngine implementation (see CookEngine.h).
//

#include <framework/asset/CookEngine.h>

#include "AssetBuildGuard.h"
#include "AssetIoInternal.h"
#include <core/file/FileTransaction.h>
#include <core/logger/Logger.h>
#include <core/thread/ThreadDispatcher.h>
#include <framework/asset/AssetBuilder.h>
#include <framework/asset/AssetBuilderManager.h>
#include <framework/asset/AssetCatalog.h>
#include <framework/asset/AssetDataBase.h>
#include <framework/asset/AssetDdc.h>
#include <framework/asset/AssetDependencyProvider.h>
#include <framework/asset/AssetEvent.h>
#include <framework/asset/AssetExecutor.h>
#include <framework/asset/AssetManager.h>
#include <framework/asset/AssetProduct.h>
#include <framework/asset/ProductCodec.h>
#include <framework/asset/SourceSnapshot.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <filesystem>
#include <mutex>
#include <unordered_set>

static const char *TAG = "CookEngine";

namespace sky {

    namespace {

        // Revision and live-source guard for CookEngine single-read snapshots.
        class SnapshotRevisionGuard final : public AssetPublicationGuard {
        public:
            AssetDataBase                         *db = nullptr;
            std::string                            mount;
            FilePath                               sourcePath;
            FileSystemPtr                          sourceFs;
            uint64_t                               expectedSize = 0;
            std::string                            expectedSha256;
            std::shared_ptr<std::atomic<uint64_t>> sourceRev;
            uint64_t                               expectedSourceRev = 0;
            std::vector<UpstreamSourceRevision>    upstreamSourceRevisions;
            std::vector<std::pair<Uuid, std::string>> expectedUpstreamSha256;
            std::shared_ptr<std::atomic<uint64_t>> configRev;
            uint64_t                               expectedConfigRev = 0;
            Uuid                                   expectedUuid;
            mutable std::atomic<bool>              acquiredOnce{false};

            ProductStatus CheckRevision() const
            {
                if (sourceRev && sourceRev->load(std::memory_order_acquire) != expectedSourceRev) {
                    return {ProductError::Stale, "Cook source revision changed during build"};
                }
                for (const auto &up : upstreamSourceRevisions) {
                    if (up.revision && up.revision->load(std::memory_order_acquire) != up.expectedRevision) {
                        return {ProductError::Stale, "Upstream cook source revision changed during build"};
                    }
                }
                if (configRev && configRev->load(std::memory_order_acquire) != expectedConfigRev) {
                    return {ProductError::Stale, "Cook configuration revision changed during build"};
                }
                return {};
            }

            ProductStatus ValidateLiveSource() const
            {
                FileSystemPtr fs = sourceFs;
                if (db != nullptr) {
                    const auto liveSnap = db->CaptureSource(expectedUuid);
                    if (!liveSnap.source || liveSnap.source->uuid != expectedUuid || liveSnap.source->mount != mount ||
                        liveSnap.source->path != sourcePath) {
                        return {ProductError::Stale, "Cook source was moved or removed"};
                    }
                    if (liveSnap.filesystem) {
                        fs = liveSnap.filesystem;
                    }
                }
                if (!fs) {
                    return {ProductError::Stale, "Cook source filesystem is unavailable"};
                }
                const std::string rootStr = fs->GetPath().GetStr();
                if (!rootStr.empty()) {
                    const auto      nativePath = ToNativeFsPath(std::filesystem::path(rootStr) / sourcePath.GetStr());
                    std::error_code ec;
                    if (!std::filesystem::is_regular_file(nativePath, ec) || ec) {
                        return {ProductError::Stale, "Cook source changed on disk during build"};
                    }
                    const FilePtr liveFile = new NativeFile(FilePath(nativePath));
                    uint64_t      liveSize = 0;
                    if (!liveFile || !liveFile->GetSize(liveSize) || liveSize != expectedSize) {
                        return {ProductError::Stale, "Cook source changed on disk during build"};
                    }
                    std::vector<uint8_t> liveBytes;
                    if (!liveFile->ReadBin(liveBytes) || liveBytes.size() != expectedSize || AssetDdc::Sha256Hex(liveBytes) != expectedSha256) {
                        return {ProductError::Stale, "Cook source changed on disk during build"};
                    }
                }
                if (db != nullptr) {
                    for (const auto &[upId, upSha] : expectedUpstreamSha256) {
                        const auto upLive = db->CaptureSource(upId);
                        if (!upLive.source || !upLive.filesystem) {
                            return {ProductError::Stale, "Upstream cook source was moved or removed"};
                        }
                        const std::string upRootStr = upLive.filesystem->GetPath().GetStr();
                        if (!upRootStr.empty()) {
                            const auto      upNative = ToNativeFsPath(std::filesystem::path(upRootStr) / upLive.source->path.GetStr());
                            std::error_code upEc;
                            if (!std::filesystem::is_regular_file(upNative, upEc) || upEc) {
                                return {ProductError::Stale, "Upstream cook source changed on disk during build"};
                            }
                            const FilePtr        upFile = new NativeFile(FilePath(upNative));
                            std::vector<uint8_t> upBytes;
                            if (!upFile || !upFile->ReadBin(upBytes) || AssetDdc::Sha256Hex(upBytes) != upSha) {
                                return {ProductError::Stale, "Upstream cook source changed on disk during build"};
                            }
                        }
                    }
                }
                return {};
            }

            ProductStatus CheckSource(const Uuid &owner, const FileSystemPtr &, const FilePath &) const override
            {
                if (owner != expectedUuid) {
                    return {ProductError::Stale, "Cook source owner mismatch"};
                }
                if (const auto status = CheckRevision(); !status) {
                    return status;
                }
                return ValidateLiveSource();
            }

            ProductStatus Acquire(std::unique_ptr<AssetPublicationScope> &out) const override
            {
                struct Scope final : AssetPublicationScope {};
                if (const auto status = CheckRevision(); !status) {
                    return status;
                }
                if (const auto status = ValidateLiveSource(); !status) {
                    return status;
                }
                acquiredOnce.store(true, std::memory_order_release);
                out = std::make_unique<Scope>();
                return {};
            }
        };

        std::string NormalizeSourcePrefix(std::string_view raw)
        {
            std::string norm(raw);
            std::replace(norm.begin(), norm.end(), '\\', '/');
            while (!norm.empty() && norm.front() == '/') {
                norm.erase(norm.begin());
            }
            while (!norm.empty() && norm.back() == '/') {
                norm.pop_back();
            }
            return norm;
        }

        bool MatchesPrefix(const FilePath &path, const std::string &prefix)
        {
            if (prefix.empty()) {
                return true;
            }
            std::string normalized;
            if (!NormalizeLogicalPath(path.GetStr(), normalized)) {
                return false;
            }
            if (normalized == prefix) {
                return true;
            }
            return normalized.size() > prefix.size() && normalized.compare(0, prefix.size(), prefix) == 0 && normalized[prefix.size()] == '/';
        }

        void PostBuildEvent(bool               emitEvents,
                            const Uuid        &uuid,
                            const std::string &target,
                            AssetBuildRetCode  code,
                            const std::string &error,
                            uint64_t           sessionId)
        {
            if (!emitEvents) {
                return;
            }
            AssetBuildResult evt;
            evt.uuid          = uuid;
            evt.target        = target;
            evt.retCode       = code;
            evt.error         = error;
            evt.cookSessionId = sessionId;
            ThreadDispatcher::Get()->PostToMain([evt]() { AssetEvent::BroadCast(evt.uuid, &IAssetEvent::OnAssetBuildFinished, evt); });
        }

        std::string ResolveLiveCatalogPath(AssetDataBase &db, const Uuid &sourceUuid, const Uuid &productUuid, const FilePath &sourcePath)
        {
            if (productUuid != sourceUuid) {
                return {};
            }
            std::string normPrimary;
            if (!NormalizeLogicalPath(sourcePath.GetStr(), normPrimary)) {
                return {};
            }
            Uuid winner;
            return (db.ResolvePath(normPrimary, winner) && winner == sourceUuid) ? normPrimary : std::string{};
        }

        AssetCatalogEntry ToCatalogEntry(const AssetDdcProductRecord &rec, std::string livePath, std::string cookKey)
        {
            AssetCatalogEntry entry;
            entry.uuid            = rec.uuid;
            entry.type            = rec.type;
            entry.path            = std::move(livePath);
            entry.cookKey         = std::move(cookKey);
            entry.flags           = rec.flags;
            entry.headerSize      = rec.headerSize;
            entry.bulkSize        = rec.bulkSize;
            entry.contentChecksum = rec.headerChecksum;
            entry.dependencies.reserve(rec.dependencies.size());
            for (size_t i = 0; i < rec.dependencies.size(); ++i) {
                const uint32_t depFlag = i < rec.dependencyFlags.size() ? rec.dependencyFlags[i] : 0u;
                entry.dependencies.push_back({rec.dependencies[i], depFlag});
            }
            return entry;
        }

        bool CatalogEntryMatches(const AssetCatalog &existingCatalog, const AssetCatalogEntry &desired)
        {
            AssetCatalogEntry existing;
            if (!existingCatalog.GetEntry(desired.uuid, existing)) {
                return false;
            }
            if (existing.type != desired.type || existing.path != desired.path || existing.cookKey != desired.cookKey ||
                existing.flags != desired.flags || existing.headerSize != desired.headerSize || existing.bulkSize != desired.bulkSize ||
                existing.contentChecksum != desired.contentChecksum || existing.dependencies.size() != desired.dependencies.size()) {
                return false;
            }
            if (!desired.path.empty() && existingCatalog.FindPath(desired.path) != desired.uuid) {
                return false;
            }
            for (size_t i = 0; i < desired.dependencies.size(); ++i) {
                if (existing.dependencies[i].uuid != desired.dependencies[i].uuid ||
                    existing.dependencies[i].flags != desired.dependencies[i].flags) {
                    return false;
                }
            }
            return true;
        }

        bool VerifySnapshotUpstreamSources(const Uuid &selfUuid, const SourceSnapshot &snap, std::string &outError)
        {
            for (const auto &upId : snap.manifest.upstreamSources) {
                if (!upId) {
                    outError = "Invalid null UUID in upstream build input sources";
                    return false;
                }
                if (upId == selfUuid) {
                    continue;
                }
                const auto found = std::find_if(snap.upstreamSources.begin(), snap.upstreamSources.end(),
                                                [&upId](const auto &pair) { return pair.first == upId; });
                if (found == snap.upstreamSources.end() || !found->second.bytes || found->second.sha256.empty()) {
                    outError = "Missing or incomplete upstream build input source snapshot: " + upId.ToString();
                    return false;
                }
            }
            return true;
        }

        bool IsExternalDepFreshOnDisk(const AssetCatalog  &existingCatalog,
                                      const FileSystemPtr &targetFs,
                                      AssetDataBase       &db,
                                      const Uuid          &ownerUuid,
                                      std::string_view     expectedCookKey)
        {
            if (!targetFs) {
                return false;
            }
            AssetCatalogEntryView ownerView;
            if (!existingCatalog.FindUuid(ownerUuid, ownerView) || ownerView.cookKey != expectedCookKey) {
                return false;
            }
            if (!targetFs->FileExist(ProductFilePath(ownerUuid))) {
                return false;
            }
            GeneratedAssetManifest genManifest;
            if (db.GetGeneratedManifest(ownerUuid, genManifest)) {
                for (const auto &rec : genManifest.records) {
                    if (!rec.active || rec.uuid == ownerUuid) {
                        continue;
                    }
                    AssetCatalogEntryView childView;
                    if (!existingCatalog.FindUuid(rec.uuid, childView) || childView.cookKey != expectedCookKey) {
                        return false;
                    }
                    if (!targetFs->FileExist(ProductFilePath(rec.uuid))) {
                        return false;
                    }
                }
            }
            return true;
        }

        bool TargetHasProductBinFiles(const FileSystemPtr &targetFs)
        {
            bool found = false;
            asset_io::ForEachBundleRegularFile(targetFs, [&](const FilePath &relPath) {
                if (relPath.FileName() != ASSET_CATALOG_FILENAME && relPath.Extension() == ".bin") {
                    found = true;
                    return false;
                }
                return true;
            });
            return found;
        }

        bool HasOrphanBinFiles(const FileSystemPtr &targetFs, const std::unordered_set<Uuid> &activeProducts)
        {
            if (!targetFs || targetFs->IsReadOnly()) {
                return false;
            }
            bool found = false;
            asset_io::ForEachBundleRegularFile(targetFs, [&](const FilePath &relPath) {
                const std::string filename = relPath.FileName();
                if (filename == ASSET_CATALOG_FILENAME || relPath.Extension() != ".bin") {
                    return true;
                }
                const Uuid id = Uuid::CreateFromString(std::filesystem::path(filename).stem().string());
                if (!id || !activeProducts.contains(id)) {
                    found = true;
                    return false;
                }
                return true;
            });
            return found;
        }

        uint32_t RemoveOrphanBinFiles(AssetManager                   &assets,
                                      const FileSystemPtr            &targetFs,
                                      const std::unordered_set<Uuid> &activeProducts,
                                      std::vector<Uuid>              &outRemovedUuids)
        {
            if (!targetFs || targetFs->IsReadOnly()) {
                return 0;
            }
            std::vector<FilePath>              toRemove;
            std::vector<Uuid>                  replacingIds;
            std::vector<std::filesystem::path> dirsToClean;
            asset_io::ForEachBundleRegularFile(
                targetFs,
                [&](const FilePath &relPath) {
                    const std::string filename = relPath.FileName();
                    if (filename == ASSET_CATALOG_FILENAME || relPath.Extension() != ".bin") {
                        return;
                    }
                    const Uuid id = Uuid::CreateFromString(std::filesystem::path(filename).stem().string());
                    if (!id || !activeProducts.contains(id)) {
                        toRemove.push_back(relPath);
                        if (id) {
                            replacingIds.push_back(id);
                        }
                    }
                },
                &dirsToClean);
            if (!replacingIds.empty()) {
                assets.MarkProductsReplacing(replacingIds);
            }
            uint32_t removed = 0;
            for (const auto &rel : toRemove) {
                if (targetFs->RemoveFile(rel)) {
                    ++removed;
                }
            }
            for (const auto &id : replacingIds) {
                outRemovedUuids.push_back(id);
            }
            std::sort(dirsToClean.begin(), dirsToClean.end(), [](const auto &a, const auto &b) { return a.native().size() > b.native().size(); });
            std::error_code ec;
            for (const auto &dir : dirsToClean) {
                if (std::filesystem::is_empty(dir, ec) && !ec) {
                    std::filesystem::remove(dir, ec);
                }
            }
            return removed;
        }

        bool AcquireCatalogLock(const FileSystemPtr &fs, FileLockPtr &out)
        {
            return static_cast<bool>(asset_io::AcquireFileLockWithRetry(fs, FilePath("product.lock"), out, std::chrono::milliseconds(2000),
                                                                        std::chrono::milliseconds(2), std::chrono::milliseconds(25)));
        }

        void ReportSourceFailure(const CookSessionOptions &options,
                                 const std::string        &target,
                                 const Uuid               &uuid,
                                 const std::string        &reportMsg,
                                 const std::string        &callbackErr,
                                 CookSessionReport        &report)
        {
            report.failedCount++;
            report.errors.push_back(reportMsg);
            report.sourceResults[uuid] = AssetBuildRetCode::FAILED;
            report.sourceErrors[uuid]  = callbackErr;
            if (options.onSourceFinished) {
                options.onSourceFinished(uuid, target, false, false, callbackErr);
            }
            PostBuildEvent(options.emitEvents, uuid, target, AssetBuildRetCode::FAILED, callbackErr, options.sessionId);
        }

        AssetBuildRequest MakeBuildRequest(AssetDataBase                                *db,
                                           const std::shared_ptr<SourceSnapshot>        &snap,
                                           const AssetSourcePtr                         &assetInfo,
                                           const std::shared_ptr<std::atomic<uint64_t>> &configRevCounter,
                                           uint64_t                                      configRev,
                                           const std::string                            &cookKey,
                                           const std::string                            &target,
                                           const std::map<std::string, std::string>     &overrideSettings,
                                           const Any                                    &resolvedSettings,
                                           CookBatchProductSink                         *batchSink    = nullptr,
                                           std::shared_ptr<SnapshotRevisionGuard>       *outRevGuard  = nullptr)
        {
            auto guard                     = std::make_shared<SnapshotRevisionGuard>();
            guard->db                      = db;
            guard->mount                   = snap->source->mount;
            guard->sourcePath              = snap->source->path;
            guard->sourceFs                = snap->mountFs ? snap->mountFs : (db != nullptr ? db->CaptureSource(snap->source->uuid).filesystem : FileSystemPtr{});
            guard->expectedSize            = snap->primary.bytes ? snap->primary.bytes->Size() : 0;
            guard->expectedSha256          = snap->primary.sha256;
            guard->sourceRev               = snap->source->revision;
            guard->expectedSourceRev       = snap->sourceRevision;
            guard->upstreamSourceRevisions = snap->upstreamSourceRevisions;
            guard->expectedUpstreamSha256.reserve(snap->upstreamSources.size());
            for (const auto &[upId, upFile] : snap->upstreamSources) {
                guard->expectedUpstreamSha256.emplace_back(upId, upFile.sha256);
            }
            guard->configRev               = configRevCounter;
            guard->expectedConfigRev       = configRev;
            guard->expectedUuid            = snap->source->uuid;
            guard->batchSink               = batchSink;
            if (outRevGuard != nullptr) {
                *outRevGuard = guard;
            }

            AssetBuildRequest req;
            req.file             = snap->MakePrimaryFile();
            req.assetInfo        = assetInfo;
            req.publication      = std::move(guard);
            req.snapshot         = snap;
            req.inputFingerprint = cookKey;
            req.localRevision    = std::to_string(configRev) + ":" + std::to_string(snap->sourceRevision);
            req.sourceRevision   = snap->sourceRevision;
            req.cookJson         = snap->cookJson;
            req.target           = target;
            req.settings         = overrideSettings;
            req.resolvedSettings = resolvedSettings;
            return req;
        }

        void AppendUniqueDeps(std::vector<Uuid> &dest, const Uuid &selfId, const std::vector<Uuid> &src)
        {
            for (const auto &dep : src) {
                if (dep && dep != selfId && std::find(dest.begin(), dest.end(), dep) == dest.end()) {
                    dest.push_back(dep);
                }
            }
        }

        bool TryTakeCapturedProduct(CookBatchProductSink &batchSink, const Uuid &pid, CapturedCookProduct &out)
        {
            std::lock_guard<std::mutex> lock(batchSink.mutex);
            const auto                  it = batchSink.products.find(pid);
            if (it == batchSink.products.end()) {
                return false;
            }
            out = std::move(it->second);
            batchSink.products.erase(it);
            return true;
        }

        bool CollectBuiltProducts(AssetDataBase                                  &db,
                                  const FileSystemPtr                            &targetFs,
                                  CookBatchProductSink                           &batchSink,
                                  const SourceSnapshot                           &snap,
                                  const std::string                              &cookKey,
                                  AssetDdcEntry                                  &outEntry,
                                  std::unordered_map<Uuid, std::vector<uint8_t>> &outBlobs,
                                  std::vector<Uuid>                              &outDeactivatedChildren,
                                  std::vector<Uuid>                              &outConsumedFromSink,
                                  std::string                                    &error)
        {
            outEntry            = {};
            outEntry.cookKey    = cookKey;
            outEntry.sourceUuid = snap.source->uuid;
            outBlobs.clear();
            outDeactivatedChildren.clear();
            outConsumedFromSink.clear();

            std::vector<std::pair<Uuid, std::string>> productTargets;
            std::string                               normPrimary;
            (void)NormalizeLogicalPath(snap.source->path.GetStr(), normPrimary);
            productTargets.emplace_back(snap.source->uuid, normPrimary);

            GeneratedAssetManifest genManifest;
            if (db.GetGeneratedManifest(snap.source->uuid, genManifest) && (!genManifest.records.empty() || !genManifest.defaults.empty())) {
                outEntry.hasGeneratedManifest = true;
                outEntry.generatedRecords     = genManifest.records;
                outEntry.generatedDefaults    = genManifest.defaults;
                for (const auto &rec : genManifest.records) {
                    if (rec.active) {
                        if (rec.uuid != snap.source->uuid) {
                            productTargets.emplace_back(rec.uuid, std::string{});
                        }
                    } else if (rec.uuid != snap.source->uuid) {
                        outDeactivatedChildren.push_back(rec.uuid);
                    }
                }
            }

            for (const auto &[pid, logicalPath] : productTargets) {
                (void)logicalPath;
                CapturedCookProduct captured;
                if (TryTakeCapturedProduct(batchSink, pid, captured) && !captured.bytes.empty()) {
                    outConsumedFromSink.push_back(pid);
                    if (captured.bytes.size() > std::numeric_limits<uint32_t>::max() ||
                        captured.bytes.size() < ASSET_PRODUCT_HEADER_BYTES) {
                        error = "Captured cooked product size is invalid for " + pid.ToString();
                        return false;
                    }
                    const uint64_t bulkCrc = captured.bulkChecksum != 0 ? captured.bulkChecksum : ReadU64LE(captured.bytes.data() + 56);
                    AssetDdcProductRecord rec;
                    rec.uuid            = pid;
                    rec.type            = std::move(captured.type);
                    rec.logicalPath     = ResolveLiveCatalogPath(db, snap.source->uuid, pid, snap.source->path);
                    rec.flags           = captured.flags;
                    rec.headerSize      = captured.headerSize;
                    rec.bulkSize        = captured.bulkSize;
                    rec.headerChecksum  = captured.headerChecksum;
                    rec.bulkChecksum    = bulkCrc;
                    rec.dependencies    = std::move(captured.dependencies);
                    rec.dependencyFlags = std::move(captured.dependencyFlags);
                    outEntry.products.push_back(std::move(rec));
                    outBlobs.emplace(pid, std::move(captured.bytes));
                    continue;
                }

                // Fallback for custom builders writing .bin files directly outside PublishProducts.
                const FilePath rel  = ProductFilePath(pid);
                const auto     file = targetFs ? targetFs->OpenFile(rel) : FilePtr{};
                if (!file) {
                    continue;
                }
                std::vector<uint8_t> raw;
                if (!file->ReadBin(raw) || raw.empty()) {
                    error = "Failed to read cooked product bytes for " + pid.ToString();
                    return false;
                }
                if (raw.size() > std::numeric_limits<uint32_t>::max()) {
                    error = "Cooked product exceeds 4 GiB limit for " + pid.ToString();
                    return false;
                }
                const FilePtr          memFile = BuildInputFile::FromBytes(rel.GetStr(), raw);
                AssetProductInspection insp;
                if (const auto status = ProductCodec::VerifyFullProduct(memFile, pid, insp); !status) {
                    error = "Cooked product failed SPRD v3 validation for " + pid.ToString() + ": " + status.message;
                    return false;
                }
                AssetDdcProductRecord rec;
                rec.uuid            = pid;
                rec.type            = insp.type;
                rec.logicalPath     = ResolveLiveCatalogPath(db, snap.source->uuid, pid, snap.source->path);
                rec.flags           = insp.flags;
                rec.headerSize      = insp.headerSize;
                rec.bulkSize        = insp.bulkSize;
                rec.headerChecksum  = insp.checksum;
                rec.bulkChecksum    = insp.bulkChecksum;
                rec.dependencies    = insp.dependencies;
                rec.dependencyFlags = insp.dependencyFlags;
                outEntry.products.push_back(std::move(rec));
                outBlobs.emplace(pid, std::move(raw));
            }
            return true;
        }

        void SelectCookSources(AssetDataBase              &db,
                               AssetBuilderManager        &builders,
                               const CookSessionOptions   &options,
                               bool                        isFilteredSubset,
                               const std::string          &target,
                               const std::string          &prefixFilter,
                               std::vector<Uuid>          &selected,
                               std::unordered_set<Uuid>   &selectedSet,
                               CookSessionReport          &report)
        {
            if (isFilteredSubset) {
                for (const auto &rawId : options.sourceFilter) {
                    Uuid owner;
                    if (!db.GetOwner(rawId, owner)) {
                        const std::string err = "Source or generated asset is not registered: " + rawId.ToString();
                        ReportSourceFailure(options, target, rawId, err, err, report);
                        continue;
                    }
                    const auto src = db.FindAsset(owner);
                    if (!src || !builders.HasBuilder(src->ext)) {
                        const std::string err = "No registered AssetBuilder for source: " + (src ? src->path.GetStr() : owner.ToString());
                        ReportSourceFailure(options, target, owner, err, err, report);
                        continue;
                    }
                    if (selectedSet.insert(owner).second) {
                        selected.push_back(owner);
                    }
                }
                return;
            }
            db.ForEachSource([&](const AssetSourcePtr &src) {
                if (!src || !MatchesPrefix(src->path, prefixFilter)) {
                    return;
                }
                if (!builders.HasBuilder(src->ext)) {
                    const std::string err = "no builder for extension '" + src->ext + "' (" + src->path.GetStr() + ")";
                    ReportSourceFailure(options, target, src->uuid, err, err, report);
                    return;
                }
                if (selectedSet.insert(src->uuid).second) {
                    selected.push_back(src->uuid);
                }
            });
            std::sort(selected.begin(), selected.end(), [](const Uuid &a, const Uuid &b) { return a.ToString() < b.ToString(); });
        }

        bool CommitCatalogAndOrphans(const AssetDataBase                               &db,
                                     AssetManager                                      &assets,
                                     const FileSystemPtr                               &targetFs,
                                     const CookSessionOptions                          &options,
                                     bool                                               isFilteredSubset,
                                     bool                                               selectedEmpty,
                                     const std::string                                 &target,
                                     const std::string                                 &prefixFilter,
                                     const AssetCatalog                                &existingCatalog,
                                     bool                                               existingCatalogPresent,
                                     const std::unordered_map<Uuid, AssetCatalogEntry> &catalogEntries,
                                     const std::unordered_set<Uuid>                    &activeProducts,
                                     const std::vector<Uuid>                           &deactivatedChildren,
                                     std::vector<Uuid>                                 &changedProductUuids,
                                     bool                                              &outCatalogWritten,
                                     CookSessionReport                                 &report)
        {
            outCatalogWritten      = false;
            const auto failCatalog = [&](std::string err) {
                report.catalogCommitted = false;
                report.catalogError     = err;
                report.errors.push_back(std::move(err));
                report.failedCount++;
                return false;
            };

            if (!targetFs) {
                if (!catalogEntries.empty() || !deactivatedChildren.empty() || options.reconcileOrphans) {
                    return failCatalog("Unable to create or mount output directory for target '" + target + "'");
                }
                if (report.failedCount > 0 || report.hasCycle || !report.errors.empty()) {
                    report.catalogCommitted = false;
                    report.catalogError     = !report.errors.empty()
                                                  ? report.errors.back()
                                                  : std::string("Catalog was not committed because build or publication failed");
                    return false;
                }
                report.catalogCommitted = true;
                report.catalogError.clear();
                return true;
            }

            const bool isFullCleanCook = !isFilteredSubset && prefixFilter.empty() && report.failedCount == 0 && report.errors.empty();
            const bool shouldReconcile = isFullCleanCook && options.reconcileOrphans;

            if (shouldReconcile && selectedEmpty && (db.GetMounts().empty() || !db.HasScanned())) {
                bool hasExisting = existingCatalogPresent && !existingCatalog.Empty();
                if (!hasExisting) {
                    hasExisting = TargetHasProductBinFiles(targetFs);
                }
                if (hasExisting) {
                    return failCatalog("Refusing to reconcile orphans with 0 sources on an unmounted or unscanned database for target '" + target +
                                       "'");
                }
            }

            const bool catalogNeedsPrune = shouldReconcile && (!existingCatalogPresent || existingCatalog.AssetCount() != activeProducts.size());
            const bool diskHasOrphans    = shouldReconcile && HasOrphanBinFiles(targetFs, activeProducts);
            const bool catalogDirty      = !catalogEntries.empty() || !deactivatedChildren.empty() || catalogNeedsPrune;

            if (targetFs->IsReadOnly() && (catalogDirty || diskHasOrphans || report.totalSources > 0 || shouldReconcile)) {
                return failCatalog("Target output filesystem is read-only for target '" + target + "'");
            }
            if (targetFs->IsReadOnly() || (!catalogDirty && !diskHasOrphans)) {
                if (report.failedCount > 0 || report.hasCycle || !report.errors.empty()) {
                    report.catalogCommitted = false;
                    report.catalogError     = !report.errors.empty()
                                                  ? report.errors.back()
                                                  : std::string("Catalog was not committed because build or publication failed");
                    return false;
                }
                report.catalogCommitted = true;
                report.catalogError.clear();
                return true;
            }

            FileLockPtr catLock;
            if (!AcquireCatalogLock(targetFs, catLock)) {
                return failCatalog("Failed to acquire catalog lock for target '" + target + "'");
            }
            AssetCatalog catalog;
            bool         existed = false;
            if (!AssetCatalog::Load(targetFs, catalog, &existed) && existed) {
                return failCatalog("Existing catalog.bin is unreadable or corrupt for target '" + target + "'");
            }

            bool catalogMutated = !catalogEntries.empty() || !existed;
            for (const auto &dead : deactivatedChildren) {
                if (catalog.RemoveUuid(dead)) {
                    catalogMutated = true;
                }
                const FilePath deadPath = ProductFilePath(dead);
                if (targetFs->FileExist(deadPath)) {
                    assets.MarkProductsReplacing(std::span<const Uuid>(&dead, 1));
                    if (targetFs->RemoveFile(deadPath)) {
                        changedProductUuids.push_back(dead);
                    }
                }
            }

            // Sort by UUID for deterministic catalog serialization and path-winner updates.
            std::vector<AssetCatalogEntry> sortedEntries;
            sortedEntries.reserve(catalogEntries.size());
            for (const auto &[pid, entry] : catalogEntries) {
                (void)pid;
                sortedEntries.push_back(entry);
            }
            std::sort(sortedEntries.begin(), sortedEntries.end(), [](const AssetCatalogEntry &a, const AssetCatalogEntry &b) {
                return a.uuid < b.uuid;
            });
            for (const auto &entry : sortedEntries) {
                catalog.Upsert(entry);
            }
            if (shouldReconcile) {
                if (catalog.PruneToUuids(activeProducts) > 0) {
                    catalogMutated = true;
                }
                report.removedOrphans = RemoveOrphanBinFiles(assets, targetFs, activeProducts, changedProductUuids);
            }
            if (catalogMutated) {
                if (!AssetCatalog::SaveAtomic(targetFs, catalog)) {
                    return failCatalog("Failed to write catalog.bin for target '" + target + "'");
                }
                outCatalogWritten = true;
            }
            report.catalogCommitted = true;
            report.catalogError.clear();
            return true;
        }

        struct DeferredBuildEvent {
            Uuid              uuid;
            AssetBuildRetCode code = AssetBuildRetCode::SUCCESS;
            std::string       error;
        };

        struct WaveQueue {
            std::atomic<size_t>         nextIndex{0};
            std::atomic<size_t>         completedJobs{0};
            size_t                      totalJobs = 0;
            std::mutex                  doneMutex;
            std::condition_variable     doneCv;
            std::function<void(size_t)> runJob;

            void Drain()
            {
                for (;;) {
                    const size_t idx = nextIndex.fetch_add(1, std::memory_order_acq_rel);
                    if (idx >= totalJobs) {
                        break;
                    }
                    runJob(idx);
                    if (completedJobs.fetch_add(1, std::memory_order_acq_rel) + 1 == totalJobs) {
                        std::lock_guard<std::mutex> lock(doneMutex);
                        doneCv.notify_all();
                    }
                }
            }
        };

    } // namespace

    CookEngine::CookEngine(AssetDataBase &db_, AssetBuilderManager &builders_, AssetManager &assets_, AssetDdc &ddc_)
        : db(db_), builders(builders_), assets(assets_), ddc(ddc_)
    {
    }

    CookSessionReport CookEngine::Run(const CookSessionOptions &options)
    {
        CookSessionReport report;
        const auto        failSession = [&](std::string err) {
            report.catalogError = err;
            report.errors.push_back(std::move(err));
            report.failedCount = 1;
            return report;
        };

        const CookConfig cookCfg   = builders.GetCookConfig();
        const uint64_t   configRev = builders.GetConfigRevision();

        std::string target;
        if (!cookCfg.Empty()) {
            target = options.target.empty() ? cookCfg.ResolveTarget({}) : cookCfg.ResolveCanonicalTarget(options.target);
            if (target.empty()) {
                return failSession("Cook target '" + options.target + "' is unknown or abstract");
            }
            if (!cookCfg.IsConcreteTarget(target)) {
                return failSession("Cook target '" + target + "' is abstract and cannot be cooked directly");
            }
        } else {
            target = !options.target.empty() ? options.target : cookCfg.GetActivePlatform();
        }
        report.target = target;

        // Route all output filesystem resolution and host-target mounting through AssetBuilderManager's atomic gate.
        FileSystemPtr targetFs = target.empty() ? options.outputFs : builders.EnsureTargetOutputFs(target, assets, options.outputFs);
        if (!targetFs && !options.outputFs) {
            targetFs = assets.GetBundleFileSystem(target);
            if (!targetFs && !target.empty()) {
                targetFs = assets.GetBundleFileSystem({});
                if (targetFs && !targetFs->IsReadOnly() && !assets.FindExplicitBundleFs(target)) {
                    assets.RegisterCookOutputTarget(target, targetFs);
                }
            }
        }
        if (!targetFs && options.reconcileOrphans) {
            return failSession("Unable to create or mount output directory for target '" + target + "'");
        }

        // Phase A: Select requested primary sources, validate existing SCAT v2 catalog, and expand upstreamProducts closure.
        const bool               isFilteredSubset = options.useSourceFilter || !options.sourceFilter.empty();
        const std::string        prefixFilter     = NormalizeSourcePrefix(options.sourcePrefix);
        std::vector<Uuid>        selected;
        std::unordered_set<Uuid> requestedSet;
        SelectCookSources(db, builders, options, isFilteredSubset, target, prefixFilter, selected, requestedSet, report);

        AssetCatalog existingCatalog;
        bool         existingCatalogPresent = false;
        if (targetFs && !AssetCatalog::Load(targetFs, existingCatalog, &existingCatalogPresent) && existingCatalogPresent) {
            const std::string err = "Existing catalog.bin is unreadable or corrupt for target '" + target + "'";
            report.catalogCommitted = false;
            report.catalogError     = err;
            report.errors.push_back(err);
            report.failedCount++;
            for (const auto &uuid : selected) {
                report.sourceResults[uuid] = AssetBuildRetCode::FAILED;
                report.sourceErrors[uuid]  = err;
                if (options.onSourceFinished) {
                    options.onSourceFinished(uuid, target, false, false, err);
                }
                PostBuildEvent(options.emitEvents, uuid, target, AssetBuildRetCode::FAILED, err, options.sessionId);
            }
            return report;
        }

        report.totalSources = static_cast<uint32_t>(selected.size());
        if (selected.empty()) {
            const std::unordered_map<Uuid, AssetCatalogEntry> emptyEntries;
            const std::unordered_set<Uuid>                    emptyActive;
            const std::vector<Uuid>                           emptyDeactivated;
            std::vector<Uuid>                                 changedUuids;
            bool                                              catalogWritten = false;
            if (CommitCatalogAndOrphans(db, assets, targetFs, options, isFilteredSubset, true, target, prefixFilter, existingCatalog,
                                        existingCatalogPresent, emptyEntries, emptyActive, emptyDeactivated, changedUuids, catalogWritten, report)) {
                if (!changedUuids.empty()) {
                    assets.NotifyProductsPublished(changedUuids, targetFs);
                } else if (catalogWritten) {
                    assets.NotifyProductsPublished({}, targetFs);
                }
            }
            return report;
        }

        SnapshotFileCache                                         fileCache;
        std::unordered_map<Uuid, std::shared_ptr<SourceSnapshot>> snapshots;
        std::unordered_map<Uuid, AssetBuilder *>                  sourceBuilders;
        std::unordered_map<Uuid, std::vector<Uuid>>               directProductDeps;
        std::unordered_set<Uuid>                                  failedSources;
        std::unordered_map<Uuid, std::string>                     failureReasons;
        std::vector<DeferredBuildEvent>                           deferredEvents;
        AssetDependencyGraph                                      buildGraph;

        const auto failSource = [&](const Uuid        &uuid,
                                    bool               isRequested,
                                    const std::string &reason,
                                    const std::string &reportMsg,
                                    bool               emitCallback = true) {
            failedSources.insert(uuid);
            failureReasons[uuid] = reason;
            if (isRequested) {
                report.failedCount++;
                report.sourceResults[uuid] = AssetBuildRetCode::FAILED;
                report.sourceErrors[uuid]  = reason;
                if (!reportMsg.empty()) {
                    report.errors.push_back(reportMsg);
                }
                if (emitCallback && options.onSourceFinished) {
                    options.onSourceFinished(uuid, target, false, false, reason);
                }
                deferredEvents.push_back({uuid, AssetBuildRetCode::FAILED, reason});
            }
        };

        // BFS closure expansion over upstreamProducts only (upstreamSources are raw source bytes hashed in extraInputSha256).
        std::unordered_set<Uuid> closureSet = requestedSet;
        std::deque<Uuid>         bfsQueue(selected.begin(), selected.end());

        while (!bfsQueue.empty()) {
            const Uuid uuid = bfsQueue.front();
            bfsQueue.pop_front();
            const bool isRequested = requestedSet.contains(uuid);

            const auto src     = db.FindAsset(uuid);
            auto      *builder = src ? builders.QueryBuilder(src->ext) : nullptr;
            if (!src || !builder) {
                const std::string err = !src ? ("Upstream build dependency source is not registered: " + uuid.ToString())
                                             : ("No registered AssetBuilder for build dependency: " + src->path.GetStr());
                failSource(uuid, isRequested, err, err);
                continue;
            }

            std::shared_ptr<SourceSnapshot> snap;
            std::string                     snapErr;
            if (const auto status = CaptureSourceSnapshot(db, builder, uuid, fileCache, snap, snapErr); !status) {
                failSource(uuid, isRequested, snapErr, src->path.GetStr() + ": " + snapErr);
                continue;
            }
            sourceBuilders[uuid] = builder;
            snapshots[uuid]      = snap;

            std::vector<Uuid> productDeps;
            for (const auto &up : snap->manifest.upstreamProducts) {
                if (!up) {
                    continue;
                }
                Uuid depOwner;
                if (!db.GetOwner(up, depOwner)) {
                    depOwner = up;
                }
                if (depOwner == uuid) {
                    continue;
                }
                if (std::find(productDeps.begin(), productDeps.end(), depOwner) == productDeps.end()) {
                    productDeps.push_back(depOwner);
                }
                if (closureSet.insert(depOwner).second) {
                    bfsQueue.push_back(depOwner);
                }
            }
            buildGraph.Add(uuid, productDeps);
            directProductDeps[uuid] = std::move(productDeps);
        }

        std::vector<std::vector<Uuid>> waves;
        std::vector<Uuid>              cycleNodes;
        if (!buildGraph.TopologicalWaves(waves, cycleNodes)) {
            const std::string cycleErr = "Cyclic build dependency graph detected";
            report.hasCycle            = true;
            report.cycleNodes          = cycleNodes;
            report.errors.push_back(cycleErr);
            for (const auto &node : cycleNodes) {
                failSource(node, requestedSet.contains(node), cycleErr, {});
            }
        }

        // Phase B & C: Wave-parallel DDC lookup, auto-materialization of stale/missing external deps, and miss execution.
        const bool     compressProducts  = assets.IsProductCompressionEnabled();
        const uint32_t compressionMethod = static_cast<uint32_t>(assets.GetProductCompressionMethod());

        std::mutex                                  stateMutex;
        CookBatchProductSink                        batchSink;
        std::unordered_map<Uuid, AssetCatalogEntry> catalogEntries;
        std::unordered_set<Uuid>                    activeProducts;
        std::vector<Uuid>                           changedProductUuids;
        std::vector<Uuid>                           deactivatedChildren;
        std::unordered_map<Uuid, std::string>       computedCookKeys;
        const auto                                  configRevCounter = builders.GetConfigRevisionCounter();

        const auto recordBuiltProducts = [&](const Uuid                               &ownerUuid,
                                             const FilePath                           &sourcePath,
                                             const std::string                        &cookKey,
                                             const std::vector<AssetDdcProductRecord> &products) {
            computedCookKeys[ownerUuid] = cookKey;
            for (const auto &prod : products) {
                std::string livePath      = ResolveLiveCatalogPath(db, ownerUuid, prod.uuid, sourcePath);
                catalogEntries[prod.uuid] = ToCatalogEntry(prod, std::move(livePath), cookKey);
                activeProducts.insert(prod.uuid);
                changedProductUuids.push_back(prod.uuid);
            }
        };

        struct WaveJob {
            Uuid                               uuid;
            bool                               isRequested = true;
            AssetBuilder                      *builder     = nullptr;
            std::shared_ptr<SourceSnapshot>    snapshot;
            std::string                        cookKey;
            Any                                resolvedSettings;
            std::map<std::string, std::string> overrideSettings;
        };

        for (const auto &wave : waves) {
            std::vector<WaveJob> misses;
            for (const auto &uuid : wave) {
                const auto snapIt = snapshots.find(uuid);
                const auto bIt    = sourceBuilders.find(uuid);
                if (snapIt == snapshots.end() || bIt == sourceBuilders.end()) {
                    continue;
                }
                const auto   &snap        = snapIt->second;
                AssetBuilder *builder     = bIt->second;
                const bool    isRequested = requestedSet.contains(uuid);

                // Propagate upstream wave failures fail-closed so downstream never cooks against stale/missing products.
                Uuid failedUpstream;
                if (const auto depsIt = directProductDeps.find(uuid); depsIt != directProductDeps.end()) {
                    for (const auto &depOwner : depsIt->second) {
                        if (failedSources.contains(depOwner)) {
                            failedUpstream = depOwner;
                            break;
                        }
                    }
                }
                if (failedUpstream) {
                    std::string depErr = "Upstream build dependency failed: " + failedUpstream.ToString();
                    if (const auto rIt = failureReasons.find(failedUpstream); rIt != failureReasons.end() && !rIt->second.empty()) {
                        depErr += " (" + rIt->second + ")";
                    }
                    failSource(uuid, isRequested, depErr, snap->source->path.GetStr() + ": " + depErr);
                    continue;
                }

                std::string upstreamSrcErr;
                if (!VerifySnapshotUpstreamSources(uuid, *snap, upstreamSrcErr)) {
                    failSource(uuid, isRequested, upstreamSrcErr, snap->source->path.GetStr() + ": " + upstreamSrcErr);
                    continue;
                }

                Any         resolvedSettings;
                std::string settingsErr;
                if (!builder->ResolveSettings(cookCfg, target, snap->cookJson, resolvedSettings, settingsErr)) {
                    failSource(uuid, isRequested, settingsErr, snap->source->path.GetStr() + ": " + settingsErr);
                    continue;
                }

                std::vector<uint8_t> canonicalSettingsBytes;
                (void)builder->SerializeCanonicalSettings(resolvedSettings, canonicalSettingsBytes);
                if (!builder->AppendExtraCookKeyBytes(cookCfg, target, resolvedSettings, canonicalSettingsBytes)) {
                    const std::string extraErr = "Failed to compute extra cook key inputs for target '" + target + "'";
                    failSource(uuid, isRequested, extraErr, snap->source->path.GetStr() + ": " + extraErr);
                    continue;
                }

                CookKeyInput keyIn;
                keyIn.sourceUuid             = uuid;
                keyIn.builderId              = snap->source->ext;
                keyIn.builderVersion         = builder->GetVersionForSettings(resolvedSettings);
                keyIn.isPlatformDependent    = builder->IsPlatformDependent();
                keyIn.target                 = target;
                keyIn.compressProducts       = compressProducts;
                keyIn.compressionMethod      = compressionMethod;
                keyIn.canonicalSettingsBytes = std::move(canonicalSettingsBytes);
                keyIn.sourceSha256           = snap->primary.sha256;
                for (const auto &aux : snap->auxiliaryFiles) {
                    keyIn.extraInputSha256.emplace_back(aux.logicalKey, aux.sha256);
                }
                for (const auto &[upId, upFile] : snap->upstreamSources) {
                    (void)upId;
                    keyIn.extraInputSha256.emplace_back(upFile.logicalKey, upFile.sha256);
                }

                bool missingDepKey = false;
                if (const auto depsIt = directProductDeps.find(uuid); depsIt != directProductDeps.end()) {
                    for (const auto &depOwner : depsIt->second) {
                        const auto dk = computedCookKeys.find(depOwner);
                        if (dk == computedCookKeys.end()) {
                            const std::string depErr = "Upstream build dependency cookKey unavailable: " + depOwner.ToString();
                            failSource(uuid, isRequested, depErr, snap->source->path.GetStr() + ": " + depErr);
                            missingDepKey = true;
                            break;
                        }
                        keyIn.directDepCookKeys.emplace_back(depOwner, dk->second);
                    }
                }
                if (missingDepKey) {
                    continue;
                }

                const std::string cookKey = AssetDdc::ComputeCookKey(keyIn);

                // Unselected external deps whose SCAT v2 cookKey and .bin products are fresh on disk skip rebuild cleanly.
                if (!isRequested && IsExternalDepFreshOnDisk(existingCatalog, targetFs, db, uuid, cookKey)) {
                    computedCookKeys[uuid] = cookKey;
                    continue;
                }

                AssetDdcEntry hitEntry;
                if (targetFs && (!options.forceRecook || !isRequested) && ddc.TryLookup(cookKey, hitEntry, false)) {
                    bool ok = true;
                    if (hitEntry.hasGeneratedManifest) {
                        if (const auto st = db.RestoreGeneratedManifest(uuid, hitEntry.generatedRecords, hitEntry.generatedDefaults); !st) {
                            ok = false;
                            LOG_W(TAG, "DDC generated manifest restore failed for %s: %s; falling back to build", snap->source->path.GetStr().c_str(),
                                  st.Describe().c_str());
                        }
                    }
                    std::vector<bool> prodFileChanged(hitEntry.products.size(), false);
                    if (ok) {
                        for (size_t pIdx = 0; pIdx < hitEntry.products.size(); ++pIdx) {
                            const auto    &prod    = hitEntry.products[pIdx];
                            const FilePath relPath = ProductFilePath(prod.uuid);
                            if (ddc.IsProductMaterialized(cookKey, prod, targetFs, relPath)) {
                                continue;
                            }
                            assets.MarkProductsReplacing(std::span<const Uuid>(&prod.uuid, 1));
                            bool fileChanged = false;
                            if (!ddc.MaterializeProduct(cookKey, prod, targetFs, relPath, &fileChanged)) {
                                ddc.RecoverCorruptEntry(cookKey);
                                ok = false;
                                break;
                            }
                            prodFileChanged[pIdx] = fileChanged;
                            if (fileChanged) {
                                changedProductUuids.push_back(prod.uuid);
                            }
                        }
                    }
                    if (ok) {
                        computedCookKeys[uuid] = cookKey;
                        for (size_t pIdx = 0; pIdx < hitEntry.products.size(); ++pIdx) {
                            const auto       &prod    = hitEntry.products[pIdx];
                            std::string       livePath = ResolveLiveCatalogPath(db, uuid, prod.uuid, snap->source->path);
                            AssetCatalogEntry desired  = ToCatalogEntry(prod, std::move(livePath), cookKey);
                            activeProducts.insert(prod.uuid);
                            if (prodFileChanged[pIdx] || !CatalogEntryMatches(existingCatalog, desired)) {
                                catalogEntries[prod.uuid] = std::move(desired);
                            }
                        }
                        if (hitEntry.hasGeneratedManifest) {
                            for (const auto &rec : hitEntry.generatedRecords) {
                                if (!rec.active && rec.uuid != uuid) {
                                    AssetCatalogEntryView deadView;
                                    const bool            inCatalog = existingCatalog.FindUuid(rec.uuid, deadView);
                                    const bool            onDisk    = targetFs->FileExist(ProductFilePath(rec.uuid));
                                    if (inCatalog || onDisk) {
                                        deactivatedChildren.push_back(rec.uuid);
                                    }
                                }
                            }
                        }
                        if (isRequested) {
                            report.cookKeys[uuid]      = cookKey;
                            report.sourceResults[uuid] = AssetBuildRetCode::SKIPPED;
                            report.ddcHitCount++;
                            if (options.onRequestReady) {
                                const auto req = MakeBuildRequest(&db, snap, snap->source, configRevCounter, configRev, cookKey, target,
                                                                  cookCfg.GetTargetSettings(snap->cookJson, target), resolvedSettings);
                                options.onRequestReady(req, true);
                            }
                            if (options.onSourceFinished) {
                                options.onSourceFinished(uuid, target, true, true, {});
                            }
                            deferredEvents.push_back({uuid, AssetBuildRetCode::SKIPPED, {}});
                        }
                        continue;
                    }
                }

                misses.push_back(
                    {uuid, isRequested, builder, snap, cookKey, std::move(resolvedSettings), cookCfg.GetTargetSettings(snap->cookJson, target)});
            }

            if (misses.empty()) {
                continue;
            }

            // Work-stealing wave execution: coordinator drains directly and completes on job count so saturated cookPools never deadlock.
            auto queue       = std::make_shared<WaveQueue>();
            queue->totalJobs = misses.size();
            queue->runJob    = [&](size_t idx) {
                const auto &job = misses[idx];

                AssetSourcePtr buildSrc = job.snapshot->source->Clone(false);
                AppendUniqueDeps(buildSrc->dependencies, job.uuid, job.snapshot->manifest.upstreamProducts);
                AppendUniqueDeps(buildSrc->dependencies, job.uuid, job.snapshot->manifest.upstreamSources);

                std::shared_ptr<SnapshotRevisionGuard> revGuard;
                const AssetBuildRequest req = MakeBuildRequest(&db, job.snapshot, buildSrc, configRevCounter, configRev, job.cookKey, target,
                                                               job.overrideSettings, job.resolvedSettings, &batchSink, &revGuard);

                AssetBuildResult res;
                res.uuid   = job.uuid;
                res.target = target;
                {
                    ScopedCookWavePublication waveScope(targetFs ? targetFs.Get() : nullptr, req.publication);
                    job.builder->Request(req, res);
                }

                if (res.retCode == AssetBuildRetCode::SUCCESS) {
                    if (revGuard && !revGuard->acquiredOnce.load(std::memory_order_acquire)) {
                        std::unique_ptr<AssetPublicationScope> verifyScope;
                        if (const auto pubStatus = revGuard->Acquire(verifyScope); !pubStatus) {
                            res.retCode = AssetBuildRetCode::FAILED;
                            res.error   = pubStatus.Describe();
                        }
                    }
                    if (res.retCode == AssetBuildRetCode::SUCCESS && !db.SetBuildDependencies(req)) {
                        res.retCode = AssetBuildRetCode::FAILED;
                        res.error   = "Cook source changed before dependency publication";
                    }
                }

                if (res.retCode == AssetBuildRetCode::SUCCESS) {
                    AssetDdcEntry                                  ddcEntry;
                    std::unordered_map<Uuid, std::vector<uint8_t>> blobs;
                    std::vector<Uuid>                              deactivated;
                    std::vector<Uuid>                              consumedFromSink;
                    std::string                                    collectErr;
                    if (!CollectBuiltProducts(db, targetFs, batchSink, *job.snapshot, job.cookKey, ddcEntry, blobs, deactivated, consumedFromSink,
                                              collectErr)) {
                        if (!consumedFromSink.empty()) {
                            std::lock_guard<std::mutex> lock(stateMutex);
                            for (const auto &pid : consumedFromSink) {
                                changedProductUuids.push_back(pid);
                            }
                        }
                        res.retCode = AssetBuildRetCode::FAILED;
                        res.error   = collectErr;
                    } else {
                        if (!ddcEntry.products.empty()) {
                            (void)ddc.Store(ddcEntry, blobs);
                        }
                        {
                            std::lock_guard<std::mutex> lock(stateMutex);
                            computedCookKeys[job.uuid] = job.cookKey;
                            if (!ddcEntry.products.empty()) {
                                recordBuiltProducts(job.uuid, job.snapshot->source->path, job.cookKey, ddcEntry.products);
                            }
                            for (const auto &dead : deactivated) {
                                AssetCatalogEntryView deadView;
                                if (existingCatalog.FindUuid(dead, deadView) || (targetFs && targetFs->FileExist(ProductFilePath(dead)))) {
                                    deactivatedChildren.push_back(dead);
                                }
                            }
                            if (job.isRequested) {
                                report.cookKeys[job.uuid]      = job.cookKey;
                                report.sourceResults[job.uuid] = AssetBuildRetCode::SUCCESS;
                                report.builtCount++;
                                deferredEvents.push_back({job.uuid, AssetBuildRetCode::SUCCESS, {}});
                            }
                        }
                        if (job.isRequested) {
                            if (options.onRequestReady) {
                                options.onRequestReady(req, false);
                            }
                            if (options.onSourceFinished) {
                                options.onSourceFinished(job.uuid, target, true, false, {});
                            }
                        }
                        return;
                    }
                }

                {
                    std::lock_guard<std::mutex> lock(stateMutex);
                    failSource(job.uuid, job.isRequested, res.error, job.snapshot->source->path.GetStr() + ": " + res.error, false);
                }
                if (job.isRequested && options.onSourceFinished) {
                    options.onSourceFinished(job.uuid, target, false, false, res.error);
                }
            };

            const size_t helperCount = misses.size() > 1 ? std::min<size_t>(misses.size() - 1, 7) : 0;
            for (size_t h = 0; h < helperCount; ++h) {
                const std::string taskKey = "cook-wave#" + target + "#" + Uuid::Create().ToString();
                AssetExecutor::Get()->PushCookTask(taskKey, [queue]() { queue->Drain(); });
            }

            queue->Drain();

            if (helperCount > 0) {
                std::unique_lock<std::mutex> lock(queue->doneMutex);
                queue->doneCv.wait(lock, [&queue]() { return queue->completedJobs.load(std::memory_order_acquire) == queue->totalJobs; });
            }
        }

        {
            std::lock_guard<std::mutex> sinkLock(batchSink.mutex);
            for (const auto &[pid, item] : batchSink.products) {
                (void)item;
                changedProductUuids.push_back(pid);
            }
            batchSink.products.clear();
        }

        report.snapshotDiskReads = fileCache.GetDiskReadCount();

        // Phase D: Atomic catalog.bin commit, exact-set orphan reconciliation, publication, and deferred event broadcast.
        bool       catalogWritten = false;
        const bool catalogOk = CommitCatalogAndOrphans(db, assets, targetFs, options, isFilteredSubset, false, target, prefixFilter, existingCatalog,
                                                       existingCatalogPresent, catalogEntries, activeProducts, deactivatedChildren,
                                                       changedProductUuids, catalogWritten, report);

        report.materializedProducts = static_cast<uint32_t>(activeProducts.size());
        std::vector<Uuid>        uniqueChangedUuids;
        std::unordered_set<Uuid> touchedSet;
        uniqueChangedUuids.reserve(changedProductUuids.size());
        for (const auto &id : changedProductUuids) {
            if (id && touchedSet.insert(id).second) {
                uniqueChangedUuids.push_back(id);
            }
        }
        if (!uniqueChangedUuids.empty()) {
            assets.NotifyProductsPublished(uniqueChangedUuids, targetFs);
        } else if (catalogWritten) {
            assets.NotifyProductsPublished({}, targetFs);
        }

        const std::string catalogErr =
            !report.catalogError.empty() ? report.catalogError : (!report.errors.empty() ? report.errors.back() : std::string("Catalog commit failed"));
        for (const auto &evt : deferredEvents) {
            if (!catalogOk && (evt.code == AssetBuildRetCode::SUCCESS || evt.code == AssetBuildRetCode::SKIPPED)) {
                report.sourceResults[evt.uuid] = AssetBuildRetCode::FAILED;
                report.sourceErrors[evt.uuid]  = catalogErr;
                PostBuildEvent(options.emitEvents, evt.uuid, target, AssetBuildRetCode::FAILED, catalogErr, options.sessionId);
            } else {
                PostBuildEvent(options.emitEvents, evt.uuid, target, evt.code, evt.error, options.sessionId);
            }
        }
        if (options.pruneDdc) {
            (void)ddc.PruneIfNeeded();
        }
        return report;
    }

    void CookEngine::RunAsync(CookSessionOptions options, std::function<void(CookSessionReport)> onDone)
    {
        const std::string    key         = "cook-session#" + options.target + "#" + Uuid::Create().ToString();
        AssetDataBase       *dbPtr       = &db;
        AssetBuilderManager *buildersPtr = &builders;
        AssetManager        *assetsPtr   = &assets;
        AssetDdc            *ddcPtr      = &ddc;
        AssetExecutor::Get()->PushCookTask(key, [dbPtr, buildersPtr, assetsPtr, ddcPtr, options = std::move(options), onDone = std::move(onDone)]() {
            CookEngine engine(*dbPtr, *buildersPtr, *assetsPtr, *ddcPtr);
            const auto report = engine.Run(options);
            if (onDone) {
                onDone(report);
            }
        });
    }

} // namespace sky
