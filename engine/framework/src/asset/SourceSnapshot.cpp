//
// Single-read immutable SourceSnapshot implementation (see SourceSnapshot.h).
//

#include <framework/asset/SourceSnapshot.h>

#include "AssetBuildGuard.h"
#include <core/hash/Sha256.h>
#include <framework/asset/AssetDataBase.h>

#include <algorithm>
#include <cstring>
#include <limits>

namespace sky {

    namespace {

        std::string CacheKeyForFile(const FileSystemPtr &fs, const FilePath &relPath)
        {
            std::string rootKey;
            if (fs && !fs->GetPath().GetStr().empty()) {
                rootKey = fs->GetPath().FullPath().GetStr();
                std::replace(rootKey.begin(), rootKey.end(), '\\', '/');
                while (rootKey.size() > 1 && rootKey.back() == '/') {
                    if (rootKey.size() == 3 && rootKey[1] == ':') {
                        break;
                    }
                    rootKey.pop_back();
                }
            }
            if (rootKey.empty()) {
                rootKey = "ptr:" + std::to_string(reinterpret_cast<uintptr_t>(fs.Get()));
            }
            std::string normalized;
            const bool  ok = NormalizeLogicalPath(relPath.GetStr(), normalized);
            const auto &pathPart = ok ? normalized : relPath.GetStr();
            std::string key;
            key.reserve(rootKey.size() + 1 + pathPart.size());
            key.append(rootKey);
            key.push_back('\0');
            key.append(pathPart);
            return key;
        }

        bool IsSourceRevisionCurrent(const AssetDataBase                          &db,
                                     const Uuid                                   &uuid,
                                     const std::shared_ptr<std::atomic<uint64_t>> &expectedRevPtr,
                                     uint64_t                                      expectedRev,
                                     const FilePath                               &expectedPath,
                                     const std::string                            *expectedMount = nullptr)
        {
            const auto     verify = db.CaptureSource(uuid);
            const uint64_t rev    = verify.source && verify.source->revision
                                        ? verify.source->revision->load(std::memory_order_acquire)
                                        : 0;
            if (!verify.source || verify.source->revision.get() != expectedRevPtr.get() || rev != expectedRev ||
                verify.source->path != expectedPath) {
                return false;
            }
            return expectedMount == nullptr || verify.source->mount == *expectedMount;
        }

    } // namespace

    FilePtr SourceSnapshot::MakePrimaryFile() const
    {
        if (!primary.bytes || !source) {
            return {};
        }
        const std::string absPath = mountFs ? (mountFs->GetPath() / source->path).GetStr() : source->path.GetStr();
        return new BuildInputFile(absPath, primary.bytes);
    }

    FilePtr SourceSnapshot::FindAuxiliaryFile(std::string_view normalizedRelPath) const
    {
        std::string targetNormalized;
        const auto  target = NormalizeLogicalPath(normalizedRelPath, targetNormalized) ? std::string_view(targetNormalized) : normalizedRelPath;
        for (const auto &entry : auxiliaryFiles) {
            const std::string entryRaw = entry.mountRelativePath.GetStr();
            std::string       entryNormalized;
            const bool        ok = NormalizeLogicalPath(entryRaw, entryNormalized);
            if ((ok ? std::string_view(entryNormalized) : std::string_view(entryRaw)) == target) {
                const std::string absPath = mountFs ? (mountFs->GetPath() / entry.mountRelativePath).GetStr() : entry.mountRelativePath.GetStr();
                return new BuildInputFile(absPath, entry.bytes);
            }
        }
        return {};
    }

    FilePtr SourceSnapshot::FindUpstreamSourceFile(const Uuid &id) const
    {
        for (const auto &[srcId, entry] : upstreamSources) {
            if (srcId == id) {
                return new BuildInputFile(entry.mountRelativePath.GetStr(), entry.bytes);
            }
        }
        return {};
    }

    bool SnapshotFileCache::ReadOnce(const FileSystemPtr &fs,
                                     const FilePath      &relPath,
                                     std::string_view     mountId,
                                     std::string_view     logicalKey,
                                     SnapshotFile        &out,
                                     std::string         &error)
    {
        error.clear();
        if (!fs) {
            error = "Source snapshot filesystem is unavailable";
            return false;
        }

        const std::string cacheKey = CacheKeyForFile(fs, relPath);
        {
            std::lock_guard lock(mutex);
            if (const auto it = entries.find(cacheKey); it != entries.end()) {
                out            = it->second;
                out.logicalKey = std::string(logicalKey);
                out.mountId    = std::string(mountId);
                cacheHits.fetch_add(1, std::memory_order_relaxed);
                return true;
            }
        }

        const auto file = fs->OpenFile(relPath);
        if (!file) {
            error = "Failed to open source file: " + relPath.GetStr();
            return false;
        }
        const BinaryDataPtr binary = file->ReadBin();
        if (!binary) {
            error = "Failed to read source file: " + relPath.GetStr();
            return false;
        }
        diskReads.fetch_add(1, std::memory_order_relaxed);

        const auto bytesSpan = binary->Size() != 0 ? std::span<const uint8_t>(binary->Data(), binary->Size()) : std::span<const uint8_t>{};

        SnapshotFile captured;
        captured.logicalKey        = std::string(logicalKey);
        captured.mountRelativePath = relPath;
        captured.mountId           = std::string(mountId);
        captured.bytes             = binary;
        captured.sha256            = Sha256Hex(bytesSpan);

        {
            std::lock_guard lock(mutex);
            const auto [it, inserted] = entries.emplace(cacheKey, captured);
            out                       = it->second;
            out.logicalKey            = std::string(logicalKey);
            out.mountId               = std::string(mountId);
        }
        return true;
    }

    void SnapshotFileCache::Invalidate(const FileSystemPtr &fs, const FilePath &relPath)
    {
        if (!fs) {
            return;
        }
        const std::string cacheKey = CacheKeyForFile(fs, relPath);
        std::lock_guard   lock(mutex);
        entries.erase(cacheKey);
    }

    void SnapshotFileCache::Clear()
    {
        std::lock_guard lock(mutex);
        entries.clear();
    }

    ProductStatus CaptureSourceSnapshot(AssetDataBase                   &db,
                                        AssetBuilder                    *builder,
                                        const Uuid                      &sourceUuid,
                                        SnapshotFileCache               &cache,
                                        std::shared_ptr<SourceSnapshot> &out,
                                        std::string                     &error)
    {
        error.clear();
        out.reset();

        const auto dbSnap = db.CaptureSource(sourceUuid);
        if (!dbSnap.source || !dbSnap.filesystem) {
            error = "Source asset is not registered: " + sourceUuid.ToString();
            return {ProductError::NotFound, error};
        }

        // Capture primary revision BEFORE reading cookJson and file bytes to detect concurrent edits.
        const uint64_t revBefore = dbSnap.source->revision ? dbSnap.source->revision->load(std::memory_order_acquire) : 0;

        std::vector<std::pair<FileSystemPtr, FilePath>> touchedFiles;
        const auto invalidateTouched = [&]() {
            for (const auto &[tfs, tpath] : touchedFiles) {
                cache.Invalidate(tfs, tpath);
            }
        };

        auto snapshot            = std::make_shared<SourceSnapshot>();
        snapshot->source         = dbSnap.source;
        snapshot->mountFs        = dbSnap.filesystem;
        snapshot->sourceRevision = revBefore;
        snapshot->cookJson       = db.GetCookJson(sourceUuid);

        std::string normPrimary;
        if (!NormalizeLogicalPath(dbSnap.source->path.GetStr(), normPrimary)) {
            error = "Invalid logical source path: " + dbSnap.source->path.GetStr();
            return {ProductError::InvalidData, error};
        }
        const std::string primaryKey = dbSnap.source->mount + "/" + normPrimary;
        touchedFiles.emplace_back(dbSnap.filesystem, dbSnap.source->path);
        if (!cache.ReadOnce(dbSnap.filesystem, dbSnap.source->path, dbSnap.source->mount, primaryKey, snapshot->primary, error)) {
            invalidateTouched();
            if (!IsSourceRevisionCurrent(db, sourceUuid, dbSnap.source->revision, revBefore, dbSnap.source->path)) {
                error = "Source revision changed while capturing snapshot: " + sourceUuid.ToString();
                return {ProductError::Stale, error};
            }
            return {ProductError::IOError, error};
        }

        if (builder != nullptr) {
            SourceReadView view;
            view.filesystem  = dbSnap.filesystem;
            view.logicalPath = dbSnap.source->path;
            view.mount       = dbSnap.source->mount;
            view.uuid        = sourceUuid;
            view.database    = &db;
            view.primaryFile = snapshot->MakePrimaryFile();
            if (const auto status = builder->GatherBuildInputs(view, snapshot->manifest); !status) {
                invalidateTouched();
                error = status.Describe();
                return status;
            }
        }

        for (const auto &aux : snapshot->manifest.auxiliaryFiles) {
            std::string norm;
            if (!NormalizeLogicalPath(aux.GetStr(), norm)) {
                invalidateTouched();
                error = "Invalid auxiliary build input path: " + aux.GetStr();
                return {ProductError::InvalidData, error};
            }
            const std::string auxKey = "aux:" + dbSnap.source->mount + "/" + norm;
            const FilePath    auxPath(norm);
            touchedFiles.emplace_back(dbSnap.filesystem, auxPath);
            SnapshotFile auxSnap;
            if (!cache.ReadOnce(dbSnap.filesystem, auxPath, dbSnap.source->mount, auxKey, auxSnap, error)) {
                invalidateTouched();
                return {ProductError::IOError, error};
            }
            snapshot->auxiliaryFiles.push_back(std::move(auxSnap));
        }
        std::sort(snapshot->auxiliaryFiles.begin(), snapshot->auxiliaryFiles.end(),
                  [](const SnapshotFile &a, const SnapshotFile &b) { return a.logicalKey < b.logicalKey; });
        snapshot->auxiliaryFiles.erase(
            std::unique(snapshot->auxiliaryFiles.begin(), snapshot->auxiliaryFiles.end(),
                        [](const SnapshotFile &a, const SnapshotFile &b) { return a.logicalKey == b.logicalKey; }),
            snapshot->auxiliaryFiles.end());

        std::vector<Uuid> uniqueUpSources;
        for (const auto &upId : snapshot->manifest.upstreamSources) {
            if (!upId) {
                invalidateTouched();
                error = "Invalid null UUID in upstream build input sources";
                return {ProductError::InvalidData, error};
            }
            if (upId == sourceUuid) {
                continue;
            }
            if (std::find(uniqueUpSources.begin(), uniqueUpSources.end(), upId) == uniqueUpSources.end()) {
                uniqueUpSources.push_back(upId);
            }
        }
        std::sort(uniqueUpSources.begin(), uniqueUpSources.end(), UuidBytesLess);

        struct CapturedUpstream {
            Uuid                                   uuid;
            std::shared_ptr<std::atomic<uint64_t>> revision;
            uint64_t                               expectedRevision = 0;
            FilePath                               path;
            std::string                            mount;
        };
        std::vector<CapturedUpstream> capturedUpstreams;
        capturedUpstreams.reserve(uniqueUpSources.size());

        for (const auto &upId : uniqueUpSources) {
            const auto upSnap = db.CaptureSource(upId);
            if (!upSnap.source || !upSnap.filesystem) {
                invalidateTouched();
                error = "Upstream build input source is not registered: " + upId.ToString();
                return {ProductError::NotFound, error};
            }
            std::string normUp;
            if (!NormalizeLogicalPath(upSnap.source->path.GetStr(), normUp)) {
                invalidateTouched();
                error = "Invalid logical upstream source path: " + upSnap.source->path.GetStr();
                return {ProductError::InvalidData, error};
            }
            // Capture upstream revision BEFORE reading bytes so mid-capture mutations fail fast as Stale.
            const uint64_t upRevBefore = upSnap.source->revision ? upSnap.source->revision->load(std::memory_order_acquire) : 0;
            capturedUpstreams.push_back({upId, upSnap.source->revision, upRevBefore, upSnap.source->path, upSnap.source->mount});
            snapshot->upstreamSourceRevisions.push_back({upId, upSnap.source->revision, upRevBefore});

            const std::string upKey = "src:" + upId.ToString();
            touchedFiles.emplace_back(upSnap.filesystem, upSnap.source->path);
            SnapshotFile fileSnap;
            if (!cache.ReadOnce(upSnap.filesystem, upSnap.source->path, upSnap.source->mount, upKey, fileSnap, error)) {
                invalidateTouched();
                if (!IsSourceRevisionCurrent(db, upId, upSnap.source->revision, upRevBefore, upSnap.source->path)) {
                    error = "Upstream source revision changed while capturing snapshot: " + upId.ToString();
                    return {ProductError::Stale, error};
                }
                return {ProductError::IOError, error};
            }
            snapshot->upstreamSources.emplace_back(upId, std::move(fileSnap));
        }

        if (!IsSourceRevisionCurrent(db, sourceUuid, dbSnap.source->revision, revBefore, dbSnap.source->path, &dbSnap.source->mount)) {
            invalidateTouched();
            error = "Source revision changed while capturing snapshot: " + sourceUuid.ToString();
            return {ProductError::Stale, error};
        }

        for (const auto &up : capturedUpstreams) {
            if (!IsSourceRevisionCurrent(db, up.uuid, up.revision, up.expectedRevision, up.path, &up.mount)) {
                invalidateTouched();
                error = "Upstream source revision changed while capturing snapshot: " + up.uuid.ToString();
                return {ProductError::Stale, error};
            }
        }

        out = std::move(snapshot);
        return {};
    }

} // namespace sky
