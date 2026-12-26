//
// Single-read immutable source snapshots shared across CookEngine DAG planning,
// SKY_COOK_V3 CookKey hashing, DDC lookup, and builder execution.
//

#pragma once

#include <core/file/FileSystem.h>
#include <core/util/Uuid.h>
#include <framework/asset/AssetBuilder.h>
#include <framework/asset/AssetCommon.h>

#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace sky {

    class AssetDataBase;

    struct SnapshotFile {
        std::string   logicalKey;
        FilePath      mountRelativePath;
        std::string   mountId;
        BinaryDataPtr bytes;
        std::string   sha256;
    };

    struct UpstreamSourceRevision {
        Uuid                                   uuid;
        std::shared_ptr<std::atomic<uint64_t>> revision;
        uint64_t                               expectedRevision = 0;
    };

    struct SourceSnapshot {
        AssetSourcePtr                             source;
        FileSystemPtr                              mountFs;
        std::string                                cookJson;
        SnapshotFile                               primary;
        BuildInputManifest                         manifest;
        std::vector<SnapshotFile>                  auxiliaryFiles;  // sorted by logicalKey
        std::vector<std::pair<Uuid, SnapshotFile>> upstreamSources; // sorted by Uuid
        std::vector<UpstreamSourceRevision>        upstreamSourceRevisions;
        uint64_t                                   sourceRevision = 0;

        FilePtr MakePrimaryFile() const;
        FilePtr FindAuxiliaryFile(std::string_view normalizedRelPath) const;
        FilePtr FindUpstreamSourceFile(const Uuid &id) const;
    };

    // Session-scoped cache ensuring each source/auxiliary file is read and SHA-256 hashed at most once.
    class SnapshotFileCache {
    public:
        bool ReadOnce(const FileSystemPtr &fs,
                      const FilePath      &relPath,
                      std::string_view     mountId,
                      std::string_view     logicalKey,
                      SnapshotFile        &out,
                      std::string         &error);

        void Invalidate(const FileSystemPtr &fs, const FilePath &relPath);
        void Clear();

        uint64_t GetDiskReadCount() const
        {
            return diskReads.load(std::memory_order_acquire);
        }
        uint64_t GetCacheHitCount() const
        {
            return cacheHits.load(std::memory_order_acquire);
        }

    private:
        mutable std::mutex                            mutex;
        std::unordered_map<std::string, SnapshotFile> entries;
        std::atomic<uint64_t>                         diskReads{0};
        std::atomic<uint64_t>                         cacheHits{0};
    };

    // Capture a single-read SourceSnapshot outside mutationMutex/configMutex and run builder->GatherBuildInputs.
    ProductStatus CaptureSourceSnapshot(AssetDataBase                   &db,
                                        AssetBuilder                    *builder,
                                        const Uuid                      &sourceUuid,
                                        SnapshotFileCache               &cache,
                                        std::shared_ptr<SourceSnapshot> &out,
                                        std::string                     &error);

} // namespace sky
