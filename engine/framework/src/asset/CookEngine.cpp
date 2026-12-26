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

        // Lightweight in-memory revision guard for CookEngine single-read snapshots (zero extra source disk reads).
        class SnapshotRevisionGuard final : public AssetPublicationGuard {
        public:
            std::shared_ptr<std::atomic<uint64_t>> sourceRev;
            uint64_t                               expectedSourceRev = 0;
            std::vector<UpstreamSourceRevision>    upstreamSourceRevisions;
            std::shared_ptr<std::atomic<uint64_t>> configRev;
            uint64_t                               expectedConfigRev = 0;
            Uuid                                   expectedUuid;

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

            ProductStatus CheckSource(const Uuid &owner, const FileSystemPtr &, const FilePath &) const override
            {
                if (owner != expectedUuid) {
                    return {ProductError::Stale, "Cook source owner mismatch"};
                }
                return CheckRevision();
            }

            ProductStatus Acquire(std::unique_ptr<AssetPublicationScope> &out) const override
            {
                struct Scope final : AssetPublicationScope {};
                if (const auto status = CheckRevision(); !status) {
                    return status;
                }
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

        bool IsExternalDepFreshOnDisk(const AssetCatalog  &existingCatalog,
                                      const FileSystemPtr &targetFs,
                                      AssetDataBase       &db,
                                      const Uuid          &ownerUuid,
                                      std::string_view     expectedCookKey)
        {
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
            if (!targetFs) {
                return false;
            }
            const FilePath rootPath = targetFs->GetPath();
            if (!rootPath.GetStr().empty()) {
                const std::filesystem::path root = ToNativeFsPath(std::filesystem::path(rootPath.GetStr()));
                std::error_code             ec;
                if (!std::filesystem::is_directory(root, ec) || ec) {
                    return false;
                }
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
                    const auto filename = it->path().filename().string();
                    if (filename != ASSET_CATALOG_FILENAME && it->path().extension() == ".bin") {
                        return true;
                    }
                }
                return false;
            }
            std::vector<std::string> files;
            if (targetFs->ListFiles(files)) {
                for (const auto &file : files) {
                    if (file != ASSET_CATALOG_FILENAME && file.ends_with(".bin")) {
                        return true;
                    }
                }
            }
            return false;
        }

        uint32_t RemoveOrphanBinFiles(const FileSystemPtr &targetFs, const std::unordered_set<Uuid> &activeProducts)
        {
            if (!targetFs || targetFs->IsReadOnly()) {
                return 0;
            }
            const FilePath rootPath = targetFs->GetPath();
            if (rootPath.GetStr().empty()) {
                return 0;
            }
            const std::filesystem::path root = ToNativeFsPath(std::filesystem::path(rootPath.GetStr()));
            std::error_code             ec;
            if (!std::filesystem::is_directory(root, ec)) {
                return 0;
            }
            uint32_t                           removed = 0;
            std::vector<std::filesystem::path> dirsToClean;
            for (std::filesystem::recursive_directory_iterator it(root, ec), end; !ec && it != end; it.increment(ec)) {
                const auto &entry = *it;
                if (entry.is_directory(ec)) {
                    if (entry.path().filename() == ".bulk_gen") {
                        it.disable_recursion_pending();
                        continue;
                    }
                    dirsToClean.push_back(entry.path());
                    continue;
                }
                if (!entry.is_regular_file(ec)) {
                    continue;
                }
                const auto filename = entry.path().filename().string();
                if (filename == "catalog.bin" || entry.path().extension() != ".bin") {
                    continue;
                }
                const Uuid id = Uuid::CreateFromString(entry.path().stem().string());
                if (!id || !activeProducts.contains(id)) {
                    std::filesystem::remove(entry.path(), ec);
                    if (!ec) {
                        ++removed;
                    }
                }
            }
            std::sort(dirsToClean.begin(), dirsToClean.end(), [](const auto &a, const auto &b) { return a.native().size() > b.native().size(); });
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
                                                                        std::chrono::milliseconds(10), std::chrono::milliseconds(10)));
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
            if (options.onSourceFinished) {
                options.onSourceFinished(uuid, target, false, false, callbackErr);
            }
            PostBuildEvent(options.emitEvents, uuid, target, AssetBuildRetCode::FAILED, callbackErr, options.sessionId);
        }

        AssetBuildRequest MakeBuildRequest(const std::shared_ptr<SourceSnapshot>        &snap,
                                           const AssetSourcePtr                         &assetInfo,
                                           const std::shared_ptr<std::atomic<uint64_t>> &configRevCounter,
                                           uint64_t                                      configRev,
                                           const std::string                            &cookKey,
                                           const std::string                            &target,
                                           const std::map<std::string, std::string>     &overrideSettings,
                                           const Any                                    &resolvedSettings)
        {
            auto guard                     = std::make_shared<SnapshotRevisionGuard>();
            guard->sourceRev               = snap->source->revision;
            guard->expectedSourceRev       = snap->sourceRevision;
            guard->upstreamSourceRevisions = snap->upstreamSourceRevisions;
            guard->configRev               = configRevCounter;
            guard->expectedConfigRev       = configRev;
            guard->expectedUuid            = snap->source->uuid;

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

        bool CollectBuiltProducts(AssetDataBase                                    &db,
                                  const FileSystemPtr                              &targetFs,
                                  const SourceSnapshot                             &snap,
                                  const std::string                                &cookKey,
                                  AssetDdcEntry                                    &outEntry,
                                  std::unordered_map<Uuid, std::vector<uint8_t>>   &outBlobs,
                                  std::vector<Uuid>                                &outDeactivatedChildren,
                                  std::string                                      &error)
        {
            outEntry            = {};
            outEntry.cookKey    = cookKey;
            outEntry.sourceUuid = snap.source->uuid;
            outBlobs.clear();
            outDeactivatedChildren.clear();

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
                const FilePath rel  = ProductFilePath(pid);
                const auto     file = targetFs->OpenFile(rel);
                if (!file) {
                    if (pid == snap.source->uuid) {
                        error = "Builder succeeded but emitted no product file for " + pid.ToString();
                        return false;
                    }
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
                // Validate the already-read bytes in memory (zero second disk read / no TOCTOU).
                BinaryDataPtr memData = new BinaryData(static_cast<uint32_t>(raw.size()));
                std::memcpy(memData->Data(), raw.data(), raw.size());
                const FilePtr          memFile = new BuildInputFile(rel.GetStr(), memData);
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
            return !outEntry.products.empty();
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
                                     const FileSystemPtr                               &targetFs,
                                     const CookSessionOptions                          &options,
                                     bool                                               isFilteredSubset,
                                     bool                                               selectedEmpty,
                                     const std::string                                 &target,
                                     const std::string                                 &prefixFilter,
                                     const std::unordered_map<Uuid, AssetCatalogEntry> &catalogEntries,
                                     const std::unordered_set<Uuid>                    &activeProducts,
                                     const std::vector<Uuid>                           &deactivatedChildren,
                                     CookSessionReport                                 &report)
        {
            const auto failCatalog = [&](std::string err) {
                report.catalogCommitted = false;
                report.catalogError     = err;
                report.errors.push_back(std::move(err));
                report.failedCount++;
                return false;
            };

            const bool isFullCleanCook =
                !isFilteredSubset && prefixFilter.empty() && report.failedCount == 0 && report.errors.empty();
            const bool shouldReconcile = isFullCleanCook && options.reconcileOrphans;

            if (shouldReconcile && selectedEmpty && (db.GetMounts().empty() || !db.HasScanned())) {
                bool         hasExisting = false;
                AssetCatalog probe;
                bool         existed = false;
                if (!AssetCatalog::Load(targetFs, probe, &existed)) {
                    if (existed) {
                        hasExisting = true;
                    }
                } else if (existed && !probe.Empty()) {
                    hasExisting = true;
                }
                if (!hasExisting) {
                    hasExisting = TargetHasProductBinFiles(targetFs);
                }
                if (hasExisting) {
                    return failCatalog("Refusing to reconcile orphans with 0 sources on an unmounted or unscanned database for target '" + target +
                                       "'");
                }
            }

            const bool hasChanges = !catalogEntries.empty() || !deactivatedChildren.empty();
            if (targetFs->IsReadOnly()) {
                if (hasChanges || report.totalSources > 0 || shouldReconcile) {
                    return failCatalog("Target output filesystem is read-only for target '" + target + "'");
                }
                AssetCatalog existing;
                bool         existed = false;
                if (!AssetCatalog::Load(targetFs, existing, &existed) && existed) {
                    return failCatalog("Existing catalog.bin is unreadable or corrupt for target '" + target + "'");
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
            if (!hasChanges && !shouldReconcile) {
                // Subset or non-reconciling cooks with 0 changes still fail closed if an existing catalog.bin is corrupt.
                AssetCatalog existing;
                bool         existed = false;
                if (!AssetCatalog::Load(targetFs, existing, &existed) && existed) {
                    return failCatalog("Existing catalog.bin is unreadable or corrupt for target '" + target + "'");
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
            FileLockPtr catLock;
            if (!AcquireCatalogLock(targetFs, catLock)) {
                return failCatalog("Failed to acquire catalog lock for target '" + target + "'");
            }
            AssetCatalog catalog;
            if (!shouldReconcile) {
                bool existed = false;
                if (!AssetCatalog::Load(targetFs, catalog, &existed) && existed) {
                    return failCatalog("Existing catalog.bin is unreadable or corrupt for target '" + target + "'");
                }
            }
            for (const auto &dead : deactivatedChildren) {
                catalog.RemoveUuid(dead);
                (void)targetFs->RemoveFile(ProductFilePath(dead));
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
                catalog.PruneToUuids(activeProducts);
                report.removedOrphans = RemoveOrphanBinFiles(targetFs, activeProducts);
            }
            if (!AssetCatalog::SaveAtomic(targetFs, catalog)) {
                return failCatalog("Failed to write catalog.bin for target '" + target + "'");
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

    } // namespace

    CookEngine::CookEngine(AssetDataBase &db_, AssetBuilderManager &builders_, AssetManager &assets_, AssetDdc &ddc_)
        : db(db_), builders(builders_), assets(assets_), ddc(ddc_)
    {
    }

    CookSessionReport CookEngine::Run(const CookSessionOptions &options)
    {
        CookSessionReport report;
        const CookConfig  cookCfg   = builders.GetCookConfig();
        const uint64_t    configRev = builders.GetConfigRevision();

        std::string target = options.target.empty() ? cookCfg.ResolveTarget({}) : cookCfg.ResolveCanonicalTarget(options.target);
        if (target.empty()) {
            if (cookCfg.Empty() && !options.target.empty()) {
                target = options.target;
            } else {
                const std::string err = "Cook target '" + options.target + "' is unknown or abstract";
                report.catalogError   = err;
                report.errors.push_back(err);
                report.failedCount = 1;
                return report;
            }
        }
        if (!cookCfg.Empty() && !cookCfg.IsConcreteTarget(target)) {
            const std::string err = "Cook target '" + target + "' is abstract and cannot be cooked directly";
            report.catalogError   = err;
            report.errors.push_back(err);
            report.failedCount = 1;
            return report;
        }
        report.target = target;

        // Route all output filesystem resolution and host-target mounting through AssetBuilderManager's atomic gate.
        FileSystemPtr targetFs = builders.EnsureTargetOutputFs(target, assets, options.outputFs);
        if (!targetFs && !options.outputFs) {
            targetFs = assets.GetBundleFileSystem(target);
        }
        if (!targetFs) {
            const std::string err = "Unable to create or mount output directory for target '" + target + "'";
            report.catalogError   = err;
            report.errors.push_back(err);
            report.failedCount = 1;
            return report;
        }

        // Phase A: Select requested primary sources, validate existing SCAT v2 catalog, and expand upstreamProducts closure.
        const bool               isFilteredSubset = options.useSourceFilter || !options.sourceFilter.empty();
        const std::string        prefixFilter     = NormalizeSourcePrefix(options.sourcePrefix);
        std::vector<Uuid>        selected;
        std::unordered_set<Uuid> requestedSet;
        SelectCookSources(db, builders, options, isFilteredSubset, target, prefixFilter, selected, requestedSet, report);

        report.totalSources = static_cast<uint32_t>(selected.size());
        if (selected.empty()) {
            const std::unordered_map<Uuid, AssetCatalogEntry> emptyEntries;
            const std::unordered_set<Uuid>                    emptyActive;
            const std::vector<Uuid>                           emptyDeactivated;
            if (CommitCatalogAndOrphans(db, targetFs, options, isFilteredSubset, true, target, prefixFilter, emptyEntries, emptyActive,
                                        emptyDeactivated, report)) {
                assets.NotifyProductsPublished({}, targetFs);
            }
            return report;
        }

        AssetCatalog existingCatalog;
        bool         existingCatalogPresent = false;
        if (!AssetCatalog::Load(targetFs, existingCatalog, &existingCatalogPresent) && existingCatalogPresent) {
            const std::string err = "Existing catalog.bin is unreadable or corrupt for target '" + target + "'";
            report.catalogCommitted = false;
            report.catalogError     = err;
            report.errors.push_back(err);
            report.failedCount++;
            for (const auto &uuid : selected) {
                if (options.onSourceFinished) {
                    options.onSourceFinished(uuid, target, false, false, err);
                }
                PostBuildEvent(options.emitEvents, uuid, target, AssetBuildRetCode::FAILED, err, options.sessionId);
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
                failedSources.insert(uuid);
                failureReasons[uuid] = err;
                if (isRequested) {
                    report.failedCount++;
                    report.errors.push_back(err);
                    if (options.onSourceFinished) {
                        options.onSourceFinished(uuid, target, false, false, err);
                    }
                    deferredEvents.push_back({uuid, AssetBuildRetCode::FAILED, err});
                }
                continue;
            }

            std::shared_ptr<SourceSnapshot> snap;
            std::string                     snapErr;
            if (const auto status = CaptureSourceSnapshot(db, builder, uuid, fileCache, snap, snapErr); !status) {
                failedSources.insert(uuid);
                failureReasons[uuid] = snapErr;
                if (isRequested) {
                    report.failedCount++;
                    report.errors.push_back(src->path.GetStr() + ": " + snapErr);
                    if (options.onSourceFinished) {
                        options.onSourceFinished(uuid, target, false, false, snapErr);
                    }
                    deferredEvents.push_back({uuid, AssetBuildRetCode::FAILED, snapErr});
                }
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
                failedSources.insert(node);
                failureReasons[node] = cycleErr;
                if (requestedSet.contains(node)) {
                    report.failedCount++;
                    if (options.onSourceFinished) {
                        options.onSourceFinished(node, target, false, false, cycleErr);
                    }
                    deferredEvents.push_back({node, AssetBuildRetCode::FAILED, cycleErr});
                }
            }
        }

        // Phase B & C: Wave-parallel DDC lookup, auto-materialization of stale/missing external deps, and miss execution.
        const bool     compressProducts  = assets.IsProductCompressionEnabled();
        const uint32_t compressionMethod = static_cast<uint32_t>(assets.GetProductCompressionMethod());

        std::mutex                                  stateMutex;
        std::unordered_map<Uuid, AssetCatalogEntry> catalogEntries;
        std::unordered_set<Uuid>                    activeProducts;
        std::vector<Uuid>                           materializedUuids;
        std::vector<Uuid>                           deactivatedChildren;
        std::unordered_map<Uuid, std::string>       computedCookKeys;
        const auto                                  configRevCounter = builders.GetConfigRevisionCounter();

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
                    failedSources.insert(uuid);
                    failureReasons[uuid] = depErr;
                    if (isRequested) {
                        report.failedCount++;
                        report.errors.push_back(snap->source->path.GetStr() + ": " + depErr);
                        if (options.onSourceFinished) {
                            options.onSourceFinished(uuid, target, false, false, depErr);
                        }
                        deferredEvents.push_back({uuid, AssetBuildRetCode::FAILED, depErr});
                    }
                    continue;
                }

                Any         resolvedSettings;
                std::string settingsErr;
                if (!builder->ResolveSettings(cookCfg, target, snap->cookJson, resolvedSettings, settingsErr)) {
                    failedSources.insert(uuid);
                    failureReasons[uuid] = settingsErr;
                    if (isRequested) {
                        report.failedCount++;
                        report.errors.push_back(snap->source->path.GetStr() + ": " + settingsErr);
                        if (options.onSourceFinished) {
                            options.onSourceFinished(uuid, target, false, false, settingsErr);
                        }
                        deferredEvents.push_back({uuid, AssetBuildRetCode::FAILED, settingsErr});
                    }
                    continue;
                }

                std::vector<uint8_t> canonicalSettingsBytes;
                (void)builder->SerializeCanonicalSettings(resolvedSettings, canonicalSettingsBytes);

                CookKeyInput keyIn;
                keyIn.sourceUuid             = uuid;
                keyIn.builderId              = snap->source->ext;
                keyIn.builderVersion         = builder->GetVersion();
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
                            failedSources.insert(uuid);
                            failureReasons[uuid] = depErr;
                            if (isRequested) {
                                report.failedCount++;
                                report.errors.push_back(snap->source->path.GetStr() + ": " + depErr);
                                if (options.onSourceFinished) {
                                    options.onSourceFinished(uuid, target, false, false, depErr);
                                }
                                deferredEvents.push_back({uuid, AssetBuildRetCode::FAILED, depErr});
                            }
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
                if ((!options.forceRecook || !isRequested) && ddc.TryLookup(cookKey, hitEntry, false)) {
                    bool ok = true;
                    if (hitEntry.hasGeneratedManifest) {
                        if (const auto st = db.RestoreGeneratedManifest(uuid, hitEntry.generatedRecords, hitEntry.generatedDefaults); !st) {
                            ok = false;
                            LOG_W(TAG, "DDC generated manifest restore failed for %s: %s; falling back to build", snap->source->path.GetStr().c_str(),
                                  st.Describe().c_str());
                        }
                    }
                    if (ok) {
                        std::vector<Uuid> replacingIds;
                        replacingIds.reserve(hitEntry.products.size());
                        for (const auto &prod : hitEntry.products) {
                            replacingIds.push_back(prod.uuid);
                        }
                        assets.MarkProductsReplacing(replacingIds);
                        for (const auto &prod : hitEntry.products) {
                            if (!ddc.MaterializeProduct(cookKey, prod, targetFs, ProductFilePath(prod.uuid))) {
                                ddc.RecoverCorruptEntry(cookKey);
                                ok = false;
                                break;
                            }
                        }
                    }
                    if (ok) {
                        computedCookKeys[uuid] = cookKey;
                        for (const auto &prod : hitEntry.products) {
                            std::string livePath      = ResolveLiveCatalogPath(db, uuid, prod.uuid, snap->source->path);
                            catalogEntries[prod.uuid] = ToCatalogEntry(prod, std::move(livePath), cookKey);
                            activeProducts.insert(prod.uuid);
                            materializedUuids.push_back(prod.uuid);
                        }
                        if (hitEntry.hasGeneratedManifest) {
                            for (const auto &rec : hitEntry.generatedRecords) {
                                if (!rec.active && rec.uuid != uuid) {
                                    deactivatedChildren.push_back(rec.uuid);
                                }
                            }
                        }
                        if (isRequested) {
                            report.cookKeys[uuid] = cookKey;
                            report.ddcHitCount++;
                            if (options.onRequestReady) {
                                const auto req = MakeBuildRequest(snap, snap->source, configRevCounter, configRev, cookKey, target,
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

            // Work-stealing wave execution: coordinator participates directly so 1-thread cookPool can never deadlock.
            std::atomic<size_t> nextIndex{0};
            const auto          runJob = [&](size_t idx) {
                const auto &job = misses[idx];

                AssetSourcePtr buildSrc = job.snapshot->source->Clone(false);
                AppendUniqueDeps(buildSrc->dependencies, job.uuid, job.snapshot->manifest.upstreamProducts);
                AppendUniqueDeps(buildSrc->dependencies, job.uuid, job.snapshot->manifest.upstreamSources);

                const AssetBuildRequest req = MakeBuildRequest(job.snapshot, buildSrc, configRevCounter, configRev, job.cookKey, target,
                                                               job.overrideSettings, job.resolvedSettings);

                AssetBuildResult res;
                res.uuid   = job.uuid;
                res.target = target;
                job.builder->Request(req, res);

                if (res.retCode == AssetBuildRetCode::SUCCESS) {
                    (void)db.SetBuildDependencies(req);
                    AssetDdcEntry                                  ddcEntry;
                    std::unordered_map<Uuid, std::vector<uint8_t>> blobs;
                    std::vector<Uuid>                              deactivated;
                    std::string                                    collectErr;
                    if (!CollectBuiltProducts(db, targetFs, *job.snapshot, job.cookKey, ddcEntry, blobs, deactivated, collectErr)) {
                        res.retCode = AssetBuildRetCode::FAILED;
                        res.error   = collectErr;
                    } else {
                        (void)ddc.Store(ddcEntry, blobs);
                        {
                            std::lock_guard lock(stateMutex);
                            computedCookKeys[job.uuid] = job.cookKey;
                            for (const auto &prod : ddcEntry.products) {
                                std::string livePath      = ResolveLiveCatalogPath(db, job.uuid, prod.uuid, job.snapshot->source->path);
                                catalogEntries[prod.uuid] = ToCatalogEntry(prod, std::move(livePath), job.cookKey);
                                activeProducts.insert(prod.uuid);
                                materializedUuids.push_back(prod.uuid);
                            }
                            for (const auto &dead : deactivated) {
                                deactivatedChildren.push_back(dead);
                            }
                            if (job.isRequested) {
                                report.cookKeys[job.uuid] = job.cookKey;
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
                    std::lock_guard lock(stateMutex);
                    failedSources.insert(job.uuid);
                    failureReasons[job.uuid] = res.error;
                    if (job.isRequested) {
                        report.failedCount++;
                        report.errors.push_back(job.snapshot->source->path.GetStr() + ": " + res.error);
                        deferredEvents.push_back({job.uuid, AssetBuildRetCode::FAILED, res.error});
                    }
                }
                if (job.isRequested && options.onSourceFinished) {
                    options.onSourceFinished(job.uuid, target, false, false, res.error);
                }
            };

            const size_t            helperCount = misses.size() > 1 ? std::min<size_t>(misses.size() - 1, 7) : 0;
            std::mutex              doneMutex;
            std::condition_variable doneCv;
            std::atomic<size_t>     remainingHelpers{helperCount};

            for (size_t h = 0; h < helperCount; ++h) {
                const std::string taskKey = "cook-wave#" + target + "#" + Uuid::Create().ToString();
                AssetExecutor::Get()->PushCookTask(taskKey, [&nextIndex, &misses, &runJob, &doneMutex, &doneCv, &remainingHelpers]() {
                    while (true) {
                        const size_t idx = nextIndex.fetch_add(1, std::memory_order_acq_rel);
                        if (idx >= misses.size()) {
                            break;
                        }
                        runJob(idx);
                    }
                    if (remainingHelpers.fetch_sub(1, std::memory_order_acq_rel) == 1) {
                        std::lock_guard lock(doneMutex);
                        doneCv.notify_all();
                    }
                });
            }

            while (true) {
                const size_t idx = nextIndex.fetch_add(1, std::memory_order_acq_rel);
                if (idx >= misses.size()) {
                    break;
                }
                runJob(idx);
            }

            if (helperCount > 0) {
                std::unique_lock lock(doneMutex);
                doneCv.wait(lock, [&remainingHelpers]() { return remainingHelpers.load(std::memory_order_acquire) == 0; });
            }
        }

        report.snapshotDiskReads = fileCache.GetDiskReadCount();

        // Phase D: Atomic catalog.bin commit, exact-set orphan reconciliation, publication, and deferred event broadcast.
        const bool catalogOk = CommitCatalogAndOrphans(db, targetFs, options, isFilteredSubset, false, target, prefixFilter, catalogEntries,
                                                       activeProducts, deactivatedChildren, report);

        report.materializedProducts = static_cast<uint32_t>(activeProducts.size());
        std::vector<Uuid>        allTouchedUuids;
        std::unordered_set<Uuid> touchedSet;
        allTouchedUuids.reserve(materializedUuids.size() + deactivatedChildren.size());
        for (const auto &id : materializedUuids) {
            if (id && touchedSet.insert(id).second) {
                allTouchedUuids.push_back(id);
            }
        }
        for (const auto &id : deactivatedChildren) {
            if (id && touchedSet.insert(id).second) {
                allTouchedUuids.push_back(id);
            }
        }
        if (!allTouchedUuids.empty() || catalogOk) {
            assets.NotifyProductsPublished(allTouchedUuids, targetFs);
        }
        const std::string catalogErr =
            !report.catalogError.empty() ? report.catalogError : (!report.errors.empty() ? report.errors.back() : std::string("Catalog commit failed"));
        for (const auto &evt : deferredEvents) {
            if (!catalogOk && (evt.code == AssetBuildRetCode::SUCCESS || evt.code == AssetBuildRetCode::SKIPPED)) {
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
