//
// Created on 2026/12/23.
//

#include <framework/asset/BulkIoService.h>

#include <core/file/FileTransaction.h>
#include <core/logger/Logger.h>
#include <core/util/String.h>
#include <framework/asset/AssetExecutor.h>

#include <algorithm>
#include <filesystem>
#include <limits>
#include <unordered_map>
#include <unordered_set>

static const char *TAG = "BulkIoService";

namespace sky {

    namespace {
        constexpr const char *BULK_GEN_DIR_NAME     = ".bulk_gen";
        constexpr const char *BULK_SESSIONS_DIRNAME = "sessions";

        size_t PriorityIndex(BulkIoPriority priority) noexcept
        {
            switch (priority) {
            case BulkIoPriority::Low: return 0;
            case BulkIoPriority::Normal: return 1;
            case BulkIoPriority::High: return 2;
            case BulkIoPriority::END: break;
            }
            return 1;
        }

        std::string MakeSessionId()
        {
            static constexpr char HEX[] = "0123456789abcdef";
            const Uuid            id    = Uuid::Create();
            std::string           out;
            out.reserve(16u);
            for (size_t i = 0; i < 8u; ++i) {
                out.push_back(HEX[(id.data[i] >> 4u) & 0x0Fu]);
                out.push_back(HEX[id.data[i] & 0x0Fu]);
            }
            return out;
        }

        bool IsLowerHex16(std::string_view value) noexcept
        {
            if (value.size() != 16u) {
                return false;
            }
            for (const char ch : value) {
                const bool digit = ch >= '0' && ch <= '9';
                const bool hex   = ch >= 'a' && ch <= 'f';
                if (!digit && !hex) {
                    return false;
                }
            }
            return true;
        }

        bool ParseUint64Digits(std::string_view digits, uint64_t &outId) noexcept
        {
            if (digits.empty()) {
                return false;
            }
            uint64_t value = 0;
            for (const char ch : digits) {
                if (ch < '0' || ch > '9') {
                    return false;
                }
                const uint64_t digit = static_cast<uint64_t>(ch - '0');
                if (value > (std::numeric_limits<uint64_t>::max() - digit) / 10u) {
                    return false;
                }
                value = value * 10u + digit;
            }
            outId = value;
            return true;
        }

        // Parses <uuid>.<16hex>.g<id>.bin strictly to prevent path traversal or unrelated deletions.
        bool ParseSessionSnapshotName(std::string_view fileName, std::string &outSessionId, uint64_t &outId)
        {
            if (!fileName.ends_with(".bin")) {
                return false;
            }
            const std::string_view stem   = fileName.substr(0, fileName.size() - 4u);
            const size_t           marker = stem.rfind(".g");
            if (marker != 53u) {
                return false;
            }
            const std::string_view uuidPart    = stem.substr(0, 36u);
            const std::string_view sessionPart = stem.substr(37u, 16u);
            const std::string_view idPart      = stem.substr(marker + 2u);
            if (stem[36u] != '.' || !Uuid::IsCanonicalString(uuidPart) || !IsLowerHex16(sessionPart)) {
                return false;
            }
            if (!ParseUint64Digits(idPart, outId)) {
                return false;
            }
            outSessionId.assign(sessionPart);
            return true;
        }

        // Parses legacy <uuid>.g<id>.bin regular files directly inside .bulk_gen/.
        bool ParseLegacySnapshotName(std::string_view fileName, uint64_t &outId) noexcept
        {
            if (!fileName.ends_with(".bin")) {
                return false;
            }
            const std::string_view stem = fileName.substr(0, fileName.size() - 4u);
            if (stem.size() <= 38u || stem[36u] != '.' || stem[37u] != 'g' || !Uuid::IsCanonicalString(stem.substr(0, 36u))) {
                return false;
            }
            return ParseUint64Digits(stem.substr(38u), outId);
        }

        bool ParseSessionLockName(std::string_view fileName, std::string &outSessionId)
        {
            if (fileName.size() != 21u || !fileName.ends_with(".lock")) {
                return false;
            }
            const std::string_view sessionPart = fileName.substr(0, 16u);
            if (!IsLowerHex16(sessionPart)) {
                return false;
            }
            outSessionId.assign(sessionPart);
            return true;
        }

        std::string CanonicalBundleKey(const FilePath &bundleRoot)
        {
            const std::filesystem::path raw(bundleRoot.GetStr());
            std::error_code             ec;
            std::filesystem::path       canon = std::filesystem::weakly_canonical(ToNativeFsPath(raw), ec);
            if (ec) {
                canon = raw.lexically_normal();
            }
            std::string key = canon.generic_string();
            while (key.size() > 1u && key.back() == '/') {
                key.pop_back();
            }
#ifdef _WIN32
            key = ToLowerAscii(key);
#endif
            return key;
        }

        bool IsFileExistsError(const std::error_code &ec) noexcept
        {
            if (ec == std::errc::file_exists) {
                return true;
            }
#ifdef _WIN32
            // ERROR_FILE_EXISTS (80) and ERROR_ALREADY_EXISTS (183).
            const int val = ec.value();
            if (val == 80 || val == 183) {
                return true;
            }
#endif
            return false;
        }

        void ReleaseLockAndFile(FileLockPtr &lock, const FilePath &lockFilePath)
        {
            const std::filesystem::path rawLock(lockFilePath.GetStr());
            const std::filesystem::path nativeLock = ToNativeFsPath(rawLock);
            std::error_code             ec;
#ifdef _WIN32
            lock.reset();
            if (!rawLock.empty()) {
                std::filesystem::remove(nativeLock, ec);
            }
#else
            if (!rawLock.empty()) {
                std::filesystem::remove(nativeLock, ec);
            }
            lock.reset();
#endif
        }
    } // namespace

    BulkBackingToken::~BulkBackingToken()
    {
        if (backingId == 0) {
            return;
        }
        if (auto *service = BulkIoService::TryGet()) {
            service->ReleaseBacking(backingId);
        }
    }

    BulkIoService::~BulkIoService()
    {
        std::vector<PendingRead> cancelledPending;
        {
            std::unique_lock<std::mutex> lock(queueMutex);
            shuttingDown = true;
            for (auto &q : pendingQueues) {
                while (!q.empty()) {
                    cancelledPending.push_back(std::move(q.front()));
                    q.pop_front();
                }
            }
        }
        for (auto &item : cancelledPending) {
            if (item.onComplete) {
                cancelledReads.fetch_add(1, std::memory_order_relaxed);
                item.onComplete({AssetLoadError::Cancelled, {}});
            }
        }
        cancelledPending.clear();

        // Drain all in-flight ReadAsync workers before destroying mutexes, backings, and OS handles.
        {
            std::unique_lock<std::mutex> lock(queueMutex);
            asyncDrainCv.wait(lock, [this]() { return activeAsyncWorkers == 0; });
        }

        std::vector<FilePtr>       handlesToClose;
        std::vector<FilePath>      tempFilesToRemove;
        std::vector<BundleSession> sessionsToClose;
        {
            std::lock_guard<std::mutex> lock(mutex);
            handlesToClose.reserve(openHandles.size());
            for (auto &[id, entry] : openHandles) {
                (void)id;
                handlesToClose.push_back(std::move(entry.file));
            }
            openHandles.clear();
            lruOrder.clear();

            for (auto &[id, entry] : backings) {
                (void)id;
                if (entry.ownedTempFile && !entry.loosePath.GetStr().empty()) {
                    tempFilesToRemove.push_back(entry.loosePath);
                }
            }
            backings.clear();
            inflightCreations.clear();

            sessionsToClose.reserve(bundleSessions.size());
            for (auto &[key, session] : bundleSessions) {
                (void)key;
                sessionsToClose.push_back(std::move(session));
            }
            bundleSessions.clear();
        }

        // Close OS handles, then unlink snapshots, then release session locks.
        handlesToClose.clear();
        std::error_code ec;
        for (const auto &path : tempFilesToRemove) {
            std::filesystem::remove(ToNativeFsPath(std::filesystem::path(path.GetStr())), ec);
        }
        for (auto &session : sessionsToClose) {
            ReleaseLockAndFile(session.lock, session.lockFilePath);
        }
    }

    bool BulkIoService::AcquireBundleSession(const FilePath &bundleRoot, std::string &outBundleKey, std::string &outSessionId)
    {
        outBundleKey = CanonicalBundleKey(bundleRoot);
        {
            std::lock_guard<std::mutex> lock(mutex);
            if (const auto it = bundleSessions.find(outBundleKey); it != bundleSessions.end() && it->second.activeOwnedRefs > 0) {
                ++it->second.activeOwnedRefs;
                outSessionId = it->second.sessionId;
                return true;
            }
        }

        const std::filesystem::path genDirPath = std::filesystem::path(bundleRoot.GetStr()) / BULK_GEN_DIR_NAME;
        const std::filesystem::path nativeGen  = ToNativeFsPath(genDirPath);
        std::error_code             ec;
        std::filesystem::create_directories(nativeGen, ec);
        ec.clear();
        if (!std::filesystem::is_directory(nativeGen, ec) || ec) {
            return false;
        }

        const std::string           candidateId  = MakeSessionId();
        const std::string           lockRelPath  = std::string(BULK_SESSIONS_DIRNAME) + "/" + candidateId + ".lock";
        const FilePath              lockFullPath(genDirPath / BULK_SESSIONS_DIRNAME / (candidateId + ".lock"));
        FileLockPtr                 candidateLock;
        const NativeFileSystem      genFs(FilePath(genDirPath), false);
        const FileOperationStatus   lockStatus = genFs.AcquireFileLock(FilePath(lockRelPath), candidateLock);
        if (!lockStatus || !candidateLock) {
            LOG_W(TAG, "Failed to acquire bulk session lock '%s': %s", lockFullPath.GetStr().c_str(), lockStatus.message.c_str());
            return false;
        }

        bool duplicateSession = false;
        {
            std::lock_guard<std::mutex> lock(mutex);
            if (const auto it = bundleSessions.find(outBundleKey); it != bundleSessions.end() && it->second.activeOwnedRefs > 0) {
                ++it->second.activeOwnedRefs;
                outSessionId     = it->second.sessionId;
                duplicateSession = true;
            } else {
                BundleSession session;
                session.sessionId       = candidateId;
                session.bundleRoot      = bundleRoot;
                session.lockFilePath    = lockFullPath;
                session.lock            = std::move(candidateLock);
                session.activeOwnedRefs = 1u;
                bundleSessions[outBundleKey] = std::move(session);
                outSessionId                 = candidateId;
            }
        }

        if (duplicateSession) {
            ReleaseLockAndFile(candidateLock, lockFullPath);
        }
        return true;
    }

    void BulkIoService::ReleaseBundleSession(const std::string &bundleKey)
    {
        if (bundleKey.empty()) {
            return;
        }
        BundleSession deadSession;
        bool          shouldRelease = false;
        {
            std::lock_guard<std::mutex> lock(mutex);
            const auto                  it = bundleSessions.find(bundleKey);
            if (it == bundleSessions.end()) {
                return;
            }
            if (it->second.activeOwnedRefs > 1u) {
                --it->second.activeOwnedRefs;
                return;
            }
            deadSession   = std::move(it->second);
            shouldRelease = true;
            bundleSessions.erase(it);
        }
        if (shouldRelease) {
            ReleaseLockAndFile(deadSession.lock, deadSession.lockFilePath);
        }
    }

    bool BulkIoService::CreateBulkGenLink(const FilePath    &bundleRoot,
                                          const FilePath    &srcPath,
                                          const Uuid        &uuid,
                                          const std::string &sessionId,
                                          uint64_t           id,
                                          uint64_t           minRequiredBytes,
                                          FilePath          &outLinkPath,
                                          uint64_t          &outLinkedSize)
    {
        std::error_code             ec;
        const std::filesystem::path srcFsPath  = ToNativeFsPath(std::filesystem::path(srcPath.GetStr()));
        const std::filesystem::path genDirPath = std::filesystem::path(bundleRoot.GetStr()) / BULK_GEN_DIR_NAME;
        const std::filesystem::path genDir     = ToNativeFsPath(genDirPath);
        std::filesystem::create_directories(genDir, ec);
        ec.clear();
        if (!std::filesystem::is_directory(genDir, ec) || ec) {
            return false;
        }

        const std::string           fileName = uuid.ToString() + "." + sessionId + ".g" + std::to_string(id) + ".bin";
        const std::filesystem::path rawLink  = genDirPath / fileName;
        const std::filesystem::path linkPath = ToNativeFsPath(rawLink);

        std::filesystem::create_hard_link(srcFsPath, linkPath, ec);
        if (ec) {
            if (IsFileExistsError(ec)) {
                return false;
            }
            const auto copyStatus = CopyFileExclusive(std::filesystem::path(srcPath.GetStr()), rawLink);
            if (!copyStatus) {
                return false;
            }
            copyFallbacks.fetch_add(1, std::memory_order_relaxed);
        } else {
            hardLinkCreations.fetch_add(1, std::memory_order_relaxed);
        }

        ec.clear();
        const auto linkedSize = std::filesystem::file_size(linkPath, ec);
        if (ec || linkedSize < minRequiredBytes) {
            std::error_code rmEc;
            std::filesystem::remove(linkPath, rmEc);
            return false;
        }
        outLinkPath   = FilePath(rawLink);
        outLinkedSize = static_cast<uint64_t>(linkedSize);
        return true;
    }

    void BulkIoService::EvictOverflowHandlesLocked(std::vector<FilePtr> &evicted)
    {
        while (openHandles.size() > maxOpenHandles && !lruOrder.empty()) {
            const uint64_t victimId = lruOrder.back();
            lruOrder.pop_back();
            if (const auto victimIt = openHandles.find(victimId); victimIt != openHandles.end()) {
                evicted.push_back(std::move(victimIt->second.file));
                openHandles.erase(victimIt);
                lruEvictions.fetch_add(1, std::memory_order_relaxed);
            }
        }
    }

    bool BulkIoService::AcquireLooseSnapshot(const FilePath      &bundleRoot,
                                             const FilePath      &relPath,
                                             const Uuid          &uuid,
                                             FilePtr             &outFile,
                                             BulkBackingTokenPtr &outToken)
    {
        outFile.Reset(nullptr);
        outToken.reset();
        if (bundleRoot.GetStr().empty() || relPath.GetStr().empty() || !uuid) {
            return false;
        }
        const FilePath              srcPath   = bundleRoot / relPath;
        const std::filesystem::path srcFsPath = ToNativeFsPath(std::filesystem::path(srcPath.GetStr()));
        std::error_code             ec;
        if (!std::filesystem::is_regular_file(srcFsPath, ec) || ec) {
            return false;
        }

        std::string bundleKey;
        std::string sessionId;
        if (!AcquireBundleSession(bundleRoot, bundleKey, sessionId)) {
            return false;
        }

        uint64_t id = 0;
        {
            std::lock_guard<std::mutex> lock(mutex);
            id = nextBackingId.fetch_add(1, std::memory_order_acq_rel);
            inflightCreations.insert(id);
        }
        FilePath linkPath;
        uint64_t linkedSize = 0;
        if (!CreateBulkGenLink(bundleRoot, srcPath, uuid, sessionId, id, 0u, linkPath, linkedSize)) {
            {
                std::lock_guard<std::mutex> lock(mutex);
                inflightCreations.erase(id);
            }
            ReleaseBundleSession(bundleKey);
            return false;
        }

        BackingEntry entry;
        entry.id            = id;
        entry.isLoose       = true;
        entry.ownedTempFile = true;
        entry.loosePath     = linkPath;
        entry.bundleKey     = std::move(bundleKey);
        entry.fileSize      = linkedSize;
        {
            std::lock_guard<std::mutex> lock(mutex);
            inflightCreations.erase(id);
            backings.emplace(id, std::move(entry));
        }

        FilePtr snapFile(new NativeFile(linkPath));
        snapFile->MarkImmutable(linkedSize);
        outFile  = std::move(snapFile);
        outToken = std::make_shared<BulkBackingToken>(id);
        return true;
    }

    bool BulkIoService::FinalizeLooseSnapshot(const BulkBackingTokenPtr &token,
                                              uint64_t                   offset,
                                              uint64_t                   size,
                                              uint64_t                   checksum,
                                              uint64_t                   generation,
                                              BulkSliceRef              &outSlice)
    {
        outSlice = {};
        if (!token || size == 0 || offset > std::numeric_limits<uint64_t>::max() - size) {
            return false;
        }
        const uint64_t id = token->GetId();
        {
            std::lock_guard<std::mutex> lock(mutex);
            const auto                  it = backings.find(id);
            if (it == backings.end() || it->second.fileSize < offset + size) {
                return false;
            }
            it->second.sliceOffset = offset;
            it->second.sliceSize   = size;
            it->second.checksum    = checksum;
            it->second.generation  = generation;
        }
        outSlice.backingId  = id;
        outSlice.offset     = offset;
        outSlice.size       = size;
        outSlice.checksum   = checksum;
        outSlice.generation = generation;
        return true;
    }

    bool BulkIoService::BindProductBulk(const FileSystemPtr &bundleFs,
                                        FilePtr              openFile,
                                        const Uuid          &uuid,
                                        uint64_t             offset,
                                        uint64_t             size,
                                        uint64_t             checksum,
                                        uint64_t             generation,
                                        BulkSliceRef        &outSlice,
                                        BulkBackingTokenPtr &outToken)
    {
        outSlice = {};
        outToken.reset();

        if (size == 0) {
            return true;
        }
        if (!openFile || offset > std::numeric_limits<uint64_t>::max() - size) {
            return false;
        }

        const bool isLoose        = openFile->IsLooseNativeFile();
        const bool writableBundle = isLoose && bundleFs != nullptr && !bundleFs->IsReadOnly() && !bundleFs->GetPath().GetStr().empty();

        std::string bundleKey;
        std::string sessionId;
        if (writableBundle && !AcquireBundleSession(bundleFs->GetPath(), bundleKey, sessionId)) {
            return false;
        }

        uint64_t id = 0;
        {
            std::lock_guard<std::mutex> lock(mutex);
            id = nextBackingId.fetch_add(1, std::memory_order_acq_rel);
            inflightCreations.insert(id);
        }
        BackingEntry entry;
        entry.id          = id;
        entry.sliceOffset = offset;
        entry.sliceSize   = size;
        entry.checksum    = checksum;
        entry.generation  = generation;

        if (!isLoose) {
            entry.isLoose       = false;
            entry.ownedTempFile = false;
            entry.containerFile = std::move(openFile);
        } else {
            const FilePath srcPath(openFile->GetPath());
            uint64_t       knownSize = 0;
            if (!openFile->GetSize(knownSize) || knownSize < offset + size) {
                knownSize = offset + size;
            }
            // Drop canonical handle before linking so loose product files retain zero open FDs.
            openFile.Reset(nullptr);

            entry.isLoose  = true;
            entry.fileSize = knownSize;

            if (writableBundle) {
                FilePath linkPath;
                uint64_t linkedSize = 0;
                if (!CreateBulkGenLink(bundleFs->GetPath(), srcPath, uuid, sessionId, id, offset + size, linkPath, linkedSize)) {
                    {
                        std::lock_guard<std::mutex> lock(mutex);
                        inflightCreations.erase(id);
                    }
                    ReleaseBundleSession(bundleKey);
                    LOG_W(TAG, "Failed to materialize bulk generation link for %s", srcPath.GetStr().c_str());
                    return false;
                }
                entry.ownedTempFile = true;
                entry.loosePath     = std::move(linkPath);
                entry.bundleKey     = std::move(bundleKey);
                entry.fileSize      = linkedSize;
            } else {
                entry.ownedTempFile = false;
                entry.loosePath     = srcPath;
            }
        }

        {
            std::lock_guard<std::mutex> lock(mutex);
            inflightCreations.erase(id);
            backings.emplace(id, std::move(entry));
        }

        outSlice.backingId  = id;
        outSlice.offset     = offset;
        outSlice.size       = size;
        outSlice.checksum   = checksum;
        outSlice.generation = generation;
        outToken            = std::make_shared<BulkBackingToken>(id);
        return true;
    }

    AssetLoadError BulkIoService::Read(const BulkBackingTokenPtr &token,
                                       const BulkSliceRef        &slice,
                                       uint64_t                   sliceOffset,
                                       uint64_t                   readSize,
                                       std::vector<uint8_t>      &outBytes)
    {
        outBytes.clear();
        if (!token || !slice.IsValid() || token->GetId() != slice.backingId) {
            return AssetLoadError::MissingProduct;
        }
        if (sliceOffset > slice.size || readSize > slice.size - sliceOffset) {
            return AssetLoadError::CorruptProduct;
        }
        if (readSize > static_cast<uint64_t>(std::numeric_limits<size_t>::max()) ||
            slice.offset > std::numeric_limits<uint64_t>::max() - sliceOffset) {
            return AssetLoadError::CorruptProduct;
        }

        FilePtr              file;
        uint64_t             absOffset = 0;
        std::vector<FilePtr> evicted;
        {
            std::lock_guard<std::mutex> lock(mutex);
            const auto                  it = backings.find(slice.backingId);
            if (it == backings.end()) {
                return AssetLoadError::MissingProduct;
            }
            const BackingEntry &entry = it->second;
            if (slice.generation != entry.generation || slice.offset < entry.sliceOffset || slice.size > entry.sliceSize ||
                slice.offset - entry.sliceOffset > entry.sliceSize - slice.size) {
                return AssetLoadError::CorruptProduct;
            }
            if (readSize == 0) {
                return AssetLoadError::None;
            }
            absOffset = slice.offset + sliceOffset;

            if (!entry.isLoose) {
                file = entry.containerFile;
            } else {
                const auto handleIt = openHandles.find(slice.backingId);
                if (handleIt != openHandles.end()) {
                    lruOrder.splice(lruOrder.begin(), lruOrder, handleIt->second.lruIt);
                    file = handleIt->second.file;
                } else {
                    FilePtr opened(new NativeFile(entry.loosePath));
                    if (entry.fileSize != 0) {
                        opened->MarkImmutable(entry.fileSize);
                    }
                    lruOrder.push_front(slice.backingId);
                    openHandles.emplace(slice.backingId, OpenHandleEntry{opened, lruOrder.begin()});
                    file = std::move(opened);
                    EvictOverflowHandlesLocked(evicted);
                }
            }
        }

        // Release evicted OS handles outside mutex before performing positional read.
        evicted.clear();

        if (!file) {
            return AssetLoadError::MissingProduct;
        }

        outBytes.resize(static_cast<size_t>(readSize));
        const FileReadResult res = file->ReadRange(absOffset, readSize, outBytes.data());
        if (!res || res.bytesRead != readSize) {
            outBytes.clear();
            return AssetLoadError::CorruptProduct;
        }

        completedReads.fetch_add(1, std::memory_order_relaxed);
        return AssetLoadError::None;
    }

    void BulkIoService::ReadAsync(BulkReadRequest request, std::function<void(BulkReadResult)> onComplete)
    {
        if (!onComplete) {
            return;
        }
        if (request.cancelToken && request.cancelToken->IsCancelled()) {
            cancelledReads.fetch_add(1, std::memory_order_relaxed);
            onComplete({AssetLoadError::Cancelled, {}});
            return;
        }
        bool isShuttingDown = false;
        {
            std::lock_guard<std::mutex> lock(queueMutex);
            isShuttingDown = shuttingDown;
        }
        if (isShuttingDown) {
            cancelledReads.fetch_add(1, std::memory_order_relaxed);
            onComplete({AssetLoadError::Cancelled, {}});
            return;
        }

        auto        *executor = AssetExecutor::Get();
        const size_t idx      = PriorityIndex(request.priority);
        {
            std::lock_guard<std::mutex> lock(queueMutex);
            if (shuttingDown) {
                isShuttingDown = true;
            } else {
                pendingQueues[idx].push_back({std::move(request), std::move(onComplete)});
                ++activeAsyncWorkers;
            }
        }
        if (isShuttingDown) {
            cancelledReads.fetch_add(1, std::memory_order_relaxed);
            onComplete({AssetLoadError::Cancelled, {}});
            return;
        }
        executor->SubmitIoTask([this]() { DrainOneAsyncRead(); });
    }

    void BulkIoService::DrainOneAsyncRead()
    {
        struct WorkerGuard {
            BulkIoService *self;
            ~WorkerGuard()
            {
                std::lock_guard<std::mutex> lock(self->queueMutex);
                if (self->activeAsyncWorkers > 0) {
                    --self->activeAsyncWorkers;
                }
                if (self->activeAsyncWorkers == 0 && self->shuttingDown) {
                    self->asyncDrainCv.notify_all();
                }
            }
        } guard{this};

        PendingRead item;
        bool        hasItem = false;
        {
            std::lock_guard<std::mutex> lock(queueMutex);
            if (shuttingDown) {
                return;
            }
            for (int p = 2; p >= 0; --p) {
                auto &q = pendingQueues[static_cast<size_t>(p)];
                if (!q.empty()) {
                    item = std::move(q.front());
                    q.pop_front();
                    hasItem = true;
                    break;
                }
            }
        }
        if (!hasItem || !item.onComplete) {
            return;
        }

        if (item.request.cancelToken && item.request.cancelToken->IsCancelled()) {
            cancelledReads.fetch_add(1, std::memory_order_relaxed);
            item.onComplete({AssetLoadError::Cancelled, {}});
            return;
        }

        BulkReadResult result;
        result.error = Read(item.request.token, item.request.slice, item.request.sliceOffset, item.request.readSize, result.bytes);

        if (item.request.cancelToken && item.request.cancelToken->IsCancelled()) {
            cancelledReads.fetch_add(1, std::memory_order_relaxed);
            result.bytes.clear();
            result.error = AssetLoadError::Cancelled;
        }

        item.onComplete(std::move(result));
    }

    void BulkIoService::ReleaseBacking(uint64_t backingId)
    {
        if (backingId == 0) {
            return;
        }

        FilePtr     closedHandle;
        FilePtr     containerHandle;
        FilePath    tempToRemove;
        std::string bundleKey;
        bool        shouldRemove = false;
        {
            std::lock_guard<std::mutex> lock(mutex);
            if (const auto hIt = openHandles.find(backingId); hIt != openHandles.end()) {
                lruOrder.erase(hIt->second.lruIt);
                closedHandle = std::move(hIt->second.file);
                openHandles.erase(hIt);
            }
            if (const auto bIt = backings.find(backingId); bIt != backings.end()) {
                containerHandle = std::move(bIt->second.containerFile);
                if (bIt->second.ownedTempFile && !bIt->second.loosePath.GetStr().empty()) {
                    tempToRemove = std::move(bIt->second.loosePath);
                    bundleKey    = std::move(bIt->second.bundleKey);
                    shouldRemove = true;
                }
                backings.erase(bIt);
            }
        }

        closedHandle.Reset(nullptr);
        containerHandle.Reset(nullptr);
        if (shouldRemove) {
            std::error_code ec;
            std::filesystem::remove(ToNativeFsPath(std::filesystem::path(tempToRemove.GetStr())), ec);
            // Release session lock only after unlinking the backing file.
            ReleaseBundleSession(bundleKey);
        }
    }

    void BulkIoService::SweepStaleGenerations(const FilePath &bundleRoot)
    {
        if (bundleRoot.GetStr().empty()) {
            return;
        }
        const std::filesystem::path genDirPath   = std::filesystem::path(bundleRoot.GetStr()) / BULK_GEN_DIR_NAME;
        const std::filesystem::path nativeGenDir = ToNativeFsPath(genDirPath);
        std::error_code             ec;
        if (!std::filesystem::is_directory(nativeGenDir, ec) || ec) {
            return;
        }

        std::unordered_set<std::string> activePaths;
        std::unordered_set<std::string> ownSessionIds;
        std::unordered_set<uint64_t>    inflightSnapshot;
        uint64_t                        watermark = 0;
        {
            std::lock_guard<std::mutex> lock(mutex);
            watermark        = nextBackingId.load(std::memory_order_acquire);
            inflightSnapshot = inflightCreations;
            for (const auto &[id, entry] : backings) {
                (void)id;
                if (entry.ownedTempFile && !entry.loosePath.GetStr().empty()) {
                    activePaths.insert(std::filesystem::path(entry.loosePath.GetStr()).filename().string());
                }
            }
            for (const auto &[key, session] : bundleSessions) {
                (void)key;
                if (session.activeOwnedRefs > 0 && !session.sessionId.empty()) {
                    ownSessionIds.insert(session.sessionId);
                }
            }
        }

        std::unordered_map<std::string, std::vector<std::filesystem::path>> foreignSessionFiles;
        for (std::filesystem::directory_iterator it(nativeGenDir, ec), end; !ec && it != end; it.increment(ec)) {
            std::error_code entryEc;
            const auto      entryPath = it->path();
            const auto      st        = std::filesystem::symlink_status(ToNativeFsPath(entryPath), entryEc);
            if (entryEc || !std::filesystem::is_regular_file(st)) {
                continue;
            }
            const auto name = entryPath.filename().string();
            if (activePaths.contains(name)) {
                continue;
            }

            std::string fileSession;
            uint64_t    parsedId = 0;
            if (ParseSessionSnapshotName(name, fileSession, parsedId)) {
                if (ownSessionIds.contains(fileSession)) {
                    if (parsedId >= watermark || inflightSnapshot.contains(parsedId)) {
                        continue;
                    }
                    std::filesystem::remove(ToNativeFsPath(entryPath), entryEc);
                } else {
                    foreignSessionFiles[fileSession].push_back(entryPath);
                }
            } else if (ParseLegacySnapshotName(name, parsedId)) {
                std::filesystem::remove(ToNativeFsPath(entryPath), entryEc);
            }
        }

        const std::filesystem::path sessionsDirPath = genDirPath / BULK_SESSIONS_DIRNAME;
        const NativeFileSystem      genFs(FilePath(genDirPath), false);

        for (const auto &[foreignSession, files] : foreignSessionFiles) {
            const std::filesystem::path lockPath       = sessionsDirPath / (foreignSession + ".lock");
            const std::filesystem::path nativeLockPath = ToNativeFsPath(lockPath);
            std::error_code             stEc;
            const auto                  lockSt = std::filesystem::symlink_status(nativeLockPath, stEc);
            if (stEc == std::errc::no_such_file_or_directory || (!stEc && !std::filesystem::exists(lockSt))) {
                for (const auto &file : files) {
                    std::error_code rmEc;
                    std::filesystem::remove(ToNativeFsPath(file), rmEc);
                }
                continue;
            }
            if (stEc || !std::filesystem::is_regular_file(lockSt)) {
                continue;
            }

            FileLockPtr               probeLock;
            const FileOperationStatus probeStatus =
                genFs.AcquireFileLock(FilePath(std::string(BULK_SESSIONS_DIRNAME) + "/" + foreignSession + ".lock"), probeLock);
            if (!probeStatus) {
                // Busy means live foreign owner; IOError/other errors skip conservatively.
                continue;
            }
            for (const auto &file : files) {
                std::error_code rmEc;
                std::filesystem::remove(ToNativeFsPath(file), rmEc);
            }
            ReleaseLockAndFile(probeLock, FilePath(lockPath));
        }

        std::error_code sessEc;
        const auto      nativeSessionsDir = ToNativeFsPath(sessionsDirPath);
        if (std::filesystem::is_directory(nativeSessionsDir, sessEc) && !sessEc) {
            for (std::filesystem::directory_iterator it(nativeSessionsDir, sessEc), end; !sessEc && it != end; it.increment(sessEc)) {
                std::error_code entryEc;
                const auto      entryPath = it->path();
                const auto      st        = std::filesystem::symlink_status(ToNativeFsPath(entryPath), entryEc);
                if (entryEc || !std::filesystem::is_regular_file(st)) {
                    continue;
                }
                std::string lockSession;
                if (!ParseSessionLockName(entryPath.filename().string(), lockSession)) {
                    continue;
                }
                if (ownSessionIds.contains(lockSession) || foreignSessionFiles.contains(lockSession)) {
                    continue;
                }
                FileLockPtr               probeLock;
                const FileOperationStatus probeStatus =
                    genFs.AcquireFileLock(FilePath(std::string(BULK_SESSIONS_DIRNAME) + "/" + lockSession + ".lock"), probeLock);
                if (probeStatus) {
                    ReleaseLockAndFile(probeLock, FilePath(entryPath));
                }
            }
        }
    }

    void BulkIoService::SetMaxOpenHandles(uint32_t limit)
    {
        const uint32_t       clamped = std::max<uint32_t>(1u, limit);
        std::vector<FilePtr> evicted;
        {
            std::lock_guard<std::mutex> lock(mutex);
            maxOpenHandles = clamped;
            EvictOverflowHandlesLocked(evicted);
        }
        evicted.clear();
    }

    uint32_t BulkIoService::GetMaxOpenHandles() const
    {
        std::lock_guard<std::mutex> lock(mutex);
        return maxOpenHandles;
    }

    void BulkIoService::EvictAllHandles()
    {
        std::vector<FilePtr> evicted;
        {
            std::lock_guard<std::mutex> lock(mutex);
            evicted.reserve(openHandles.size());
            for (auto &[id, entry] : openHandles) {
                (void)id;
                evicted.push_back(std::move(entry.file));
            }
            openHandles.clear();
            lruOrder.clear();
        }
        evicted.clear();
    }

    BulkIoStats BulkIoService::GetStats() const
    {
        BulkIoStats stats;
        {
            std::lock_guard<std::mutex> lock(mutex);
            stats.activeBackings   = backings.size();
            stats.openLooseHandles = openHandles.size();
            stats.maxOpenHandles   = maxOpenHandles;
            for (const auto &[id, entry] : backings) {
                (void)id;
                if (entry.isLoose) {
                    ++stats.activeLooseBackings;
                }
            }
        }
        stats.lruEvictions      = lruEvictions.load(std::memory_order_relaxed);
        stats.hardLinkCreations = hardLinkCreations.load(std::memory_order_relaxed);
        stats.copyFallbacks     = copyFallbacks.load(std::memory_order_relaxed);
        stats.cancelledReads    = cancelledReads.load(std::memory_order_relaxed);
        stats.completedReads    = completedReads.load(std::memory_order_relaxed);
        return stats;
    }

    void BulkIoService::ResetCounters()
    {
        lruEvictions.store(0, std::memory_order_relaxed);
        hardLinkCreations.store(0, std::memory_order_relaxed);
        copyFallbacks.store(0, std::memory_order_relaxed);
        cancelledReads.store(0, std::memory_order_relaxed);
        completedReads.store(0, std::memory_order_relaxed);
    }

} // namespace sky
