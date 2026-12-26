//
// Created on 2026/12/23.
//

#pragma once

#include <core/environment/Singleton.h>
#include <core/file/FileSystem.h>
#include <core/util/Macros.h>
#include <core/util/Uuid.h>
#include <framework/asset/AssetProduct.h>

#include <array>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <list>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace sky {

    enum class BulkIoPriority : uint8_t {
        Low    = 0,
        Normal = 1,
        High   = 2,
        END
    };

    struct BulkSliceRef {
        uint64_t backingId  = 0;
        uint64_t offset     = 0;
        uint64_t size       = 0;
        uint64_t checksum   = 0;
        uint64_t generation = 0;

        bool IsValid() const noexcept
        {
            return backingId != 0 && size != 0;
        }
    };

    class BulkReadToken final {
    public:
        void Cancel() noexcept
        {
            cancelled.store(true, std::memory_order_release);
        }

        bool IsCancelled() const noexcept
        {
            return cancelled.load(std::memory_order_acquire);
        }

    private:
        std::atomic<bool> cancelled{false};
    };
    using BulkReadTokenPtr = std::shared_ptr<BulkReadToken>;

    // Keeps a BulkIoService backing alive across active AssetBase instances and in-flight async reads.
    class BulkBackingToken final {
    public:
        explicit BulkBackingToken(uint64_t id) noexcept : backingId(id)
        {
        }
        ~BulkBackingToken();

        SKY_DISABLE_COPY(BulkBackingToken)

        uint64_t GetId() const noexcept
        {
            return backingId;
        }

    private:
        uint64_t backingId = 0;
    };
    using BulkBackingTokenPtr = std::shared_ptr<const BulkBackingToken>;

    struct BulkReadRequest {
        BulkBackingTokenPtr token;
        BulkSliceRef        slice;
        uint64_t            sliceOffset = 0;
        uint64_t            readSize    = 0;
        BulkIoPriority      priority    = BulkIoPriority::Normal;
        BulkReadTokenPtr    cancelToken;
    };

    struct BulkReadResult {
        AssetLoadError       error = AssetLoadError::None;
        std::vector<uint8_t> bytes;

        bool Succeeded() const noexcept
        {
            return error == AssetLoadError::None;
        }
    };

    struct BulkIoStats {
        uint64_t activeBackings      = 0;
        uint64_t activeLooseBackings = 0;
        uint64_t openLooseHandles    = 0;
        uint64_t maxOpenHandles      = 32;
        uint64_t lruEvictions        = 0;
        uint64_t hardLinkCreations   = 0;
        uint64_t copyFallbacks       = 0;
        uint64_t cancelledReads      = 0;
        uint64_t completedReads      = 0;
    };

    // Process-wide handle-free bulk I/O service: shares container FDs and bounds loose FDs via an LRU pool.
    class BulkIoService : public Singleton<BulkIoService> {
    public:
        static constexpr uint32_t DEFAULT_MAX_OPEN_HANDLES = 32;

        BulkIoService() = default;
        ~BulkIoService() override;

        // Materializes an immutable hard-link snapshot before header read so header and bulk always share one inode.
        bool AcquireLooseSnapshot(const FilePath      &bundleRoot,
                                  const FilePath      &relPath,
                                  const Uuid          &uuid,
                                  FilePtr             &outFile,
                                  BulkBackingTokenPtr &outToken);

        // Finalizes slice bounds on a previously acquired loose snapshot backing.
        bool FinalizeLooseSnapshot(const BulkBackingTokenPtr &token,
                                   uint64_t                   offset,
                                   uint64_t                   size,
                                   uint64_t                   checksum,
                                   uint64_t                   generation,
                                   BulkSliceRef              &outSlice);

        // Binds a product bulk section; loose writable bundles use immutable hard-links under <bundle>/.bulk_gen/.
        bool BindProductBulk(const FileSystemPtr &bundleFs,
                             FilePtr              openFile,
                             const Uuid          &uuid,
                             uint64_t             offset,
                             uint64_t             size,
                             uint64_t             checksum,
                             uint64_t             generation,
                             BulkSliceRef        &outSlice,
                             BulkBackingTokenPtr &outToken);

        AssetLoadError Read(const BulkBackingTokenPtr &token,
                            const BulkSliceRef        &slice,
                            uint64_t                   sliceOffset,
                            uint64_t                   readSize,
                            std::vector<uint8_t>      &outBytes);

        void ReadAsync(BulkReadRequest request, std::function<void(BulkReadResult)> onComplete);

        void ReleaseBacking(uint64_t backingId);

        // Removes unreferenced leftover .bulk_gen/ files from a writable bundle root.
        void SweepStaleGenerations(const FilePath &bundleRoot);

        void     SetMaxOpenHandles(uint32_t limit);
        uint32_t GetMaxOpenHandles() const;
        void     EvictAllHandles();

        BulkIoStats GetStats() const;
        void        ResetCounters();

    private:
        struct BackingEntry {
            uint64_t    id            = 0;
            bool        isLoose       = false;
            bool        ownedTempFile = false;
            FilePtr     containerFile;
            FilePath    loosePath;
            std::string bundleKey;
            uint64_t    fileSize    = 0;
            uint64_t    sliceOffset = 0;
            uint64_t    sliceSize   = 0;
            uint64_t    checksum    = 0;
            uint64_t    generation  = 0;
        };

        struct BundleSession {
            std::string sessionId;
            FilePath    bundleRoot;
            FilePath    lockFilePath;
            FileLockPtr lock;
            uint64_t    activeOwnedRefs = 0;
        };

        struct OpenHandleEntry {
            FilePtr                       file;
            std::list<uint64_t>::iterator lruIt;
        };

        struct PendingRead {
            BulkReadRequest                   request;
            std::function<void(BulkReadResult)> onComplete;
        };

        void DrainOneAsyncRead();
        bool AcquireBundleSession(const FilePath &bundleRoot, std::string &outBundleKey, std::string &outSessionId);
        void ReleaseBundleSession(const std::string &bundleKey);
        bool CreateBulkGenLink(const FilePath    &bundleRoot,
                               const FilePath    &srcPath,
                               const Uuid        &uuid,
                               const std::string &sessionId,
                               uint64_t           id,
                               uint64_t           minRequiredBytes,
                               FilePath          &outLinkPath,
                               uint64_t          &outLinkedSize);
        void EvictOverflowHandlesLocked(std::vector<FilePtr> &evicted);

        mutable std::mutex                             mutex;
        std::atomic<uint64_t>                          nextBackingId{1};
        uint32_t                                       maxOpenHandles = DEFAULT_MAX_OPEN_HANDLES;
        std::unordered_map<uint64_t, BackingEntry>     backings;
        std::unordered_map<std::string, BundleSession> bundleSessions;
        std::unordered_set<uint64_t>                   inflightCreations;
        std::list<uint64_t>                            lruOrder;
        std::unordered_map<uint64_t, OpenHandleEntry>  openHandles;

        std::mutex                                     queueMutex;
        std::condition_variable                        asyncDrainCv;
        bool                                           shuttingDown       = false;
        uint32_t                                       activeAsyncWorkers = 0;
        std::array<std::deque<PendingRead>, 3>         pendingQueues;

        std::atomic<uint64_t> lruEvictions{0};
        std::atomic<uint64_t> hardLinkCreations{0};
        std::atomic<uint64_t> copyFallbacks{0};
        std::atomic<uint64_t> cancelledReads{0};
        std::atomic<uint64_t> completedReads{0};
    };

} // namespace sky
