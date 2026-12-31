//
// Content-addressed Derived Data Cache (`cache/ddc/v1/`) for cooked SPRD v3 products
// and GeneratedAssetManifest metadata. Replaces per-(target, bundle) `.cookstate` files.
//

#pragma once

#include <core/file/FileSystem.h>
#include <core/util/Uuid.h>
#include <framework/asset/AssetCommon.h>
#include <framework/asset/GeneratedAssetCatalog.h>
#include <framework/asset/ISourceCatalog.h>
#include <framework/serialization/BinaryArchive.h>

#include <atomic>
#include <cstdint>
#include <map>
#include <mutex>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace sky {

    struct AssetDdcConfig {
        FilePath              rootDir;                                  // defaults to <workspace>/cache/ddc
        std::vector<FilePath> readOnlyMirrors;                          // optional team/CI shared read-only DDC roots
        uint64_t              maxDiskBytes     = 2ULL * 1024 * 1024 * 1024; // 2 GiB bounded LRU budget
        uint32_t              minAgeSeconds    = 60;                       // eviction grace window
        bool                  enabled          = true;
        uint32_t              staleTempSeconds = 600;                      // stale .tmp staging cleanup age
    };

    struct CookKeyInput {
        Uuid                                             sourceUuid;
        std::string                                      builderId;
        uint32_t                                         builderVersion       = 1;
        bool                                             isPlatformDependent  = false;
        std::string                                      target;
        bool                                             compressProducts     = true;
        uint32_t                                         compressionMethod    = 0;
        uint32_t                                         archiveFormatVersion = BINARY_ARCHIVE_FORMAT_VERSION;
        std::vector<uint8_t>                             canonicalSettingsBytes;
        std::string                                      sourceSha256;      // hex SHA-256 of primary source bytes
        std::vector<std::pair<std::string, std::string>> extraInputSha256;  // sorted (logicalKey, sha256)
        std::vector<std::pair<Uuid, std::string>>        directDepCookKeys; // sorted (depUuid, cookKey)
    };

    struct AssetDdcProductRecord {
        Uuid                 uuid;
        std::string          type;
        std::string          logicalPath;
        uint32_t             flags          = 0;
        uint64_t             headerSize     = 0;
        uint64_t             bulkSize       = 0;
        uint64_t             headerChecksum = 0;
        uint64_t             bulkChecksum   = 0;
        std::vector<Uuid>    dependencies;
        std::vector<uint8_t> dependencyFlags;
    };

    struct AssetDdcEntry {
        std::string                        cookKey;
        Uuid                               sourceUuid;
        std::vector<AssetDdcProductRecord> products;
        bool                               hasGeneratedManifest = false;
        std::vector<GeneratedAssetRecord>  generatedRecords;
        std::map<std::string, std::string> generatedDefaults;
    };

    struct AssetDdcStats {
        uint64_t hits       = 0;
        uint64_t mirrorHits = 0;
        uint64_t misses     = 0;
        uint64_t stores     = 0;
        uint64_t recoveries = 0;
        uint64_t evictions  = 0;
    };

    // Content-addressed disk cache storing immutable SPRD v3 product blobs keyed by SKY_COOK_V3 SHA-256.
    class AssetDdc {
    public:
        static constexpr uint32_t SCHEMA_VERSION = 2;

        AssetDdc() = default;
        explicit AssetDdc(AssetDdcConfig cfg);

        void           Configure(AssetDdcConfig cfg);
        AssetDdcConfig GetConfig() const;

        static std::string Sha256Hex(std::span<const uint8_t> bytes);
        static std::string ComputeCookKey(const CookKeyInput &input);

        // Lookup by CookKey in local DDC then read-only mirrors; corrupt local entries self-heal as misses.
        bool TryLookup(std::string_view cookKey, AssetDdcEntry &outEntry, bool verifyBulk = true);

        // Remove a corrupt local DDC entry so subsequent lookups miss and rebuild cleanly.
        void RecoverCorruptEntry(std::string_view cookKey);

        // Store all product blobs atomically before committing manifest.json (commit barrier).
        bool Store(const AssetDdcEntry &entry, const std::unordered_map<Uuid, std::vector<uint8_t>> &productBlobs);

        // Check whether destination already holds an up-to-date product matching record without mutating disk.
        bool IsProductMaterialized(std::string_view             cookKey,
                                   const AssetDdcProductRecord &record,
                                   const FileSystemPtr         &destBundleFs,
                                   const FilePath              &destRelPath) const;

        // Materialize a cached product blob into destBundleFs (skips unchanged matching products,
        // prefers O(1) hard-link + atomic rename on native volumes with atomic copy fallback).
        bool MaterializeProduct(std::string_view             cookKey,
                                const AssetDdcProductRecord &record,
                                const FileSystemPtr         &destBundleFs,
                                const FilePath              &destRelPath,
                                bool                        *outChanged = nullptr) const;

        // Evict oldest entries down to 80% of maxDiskBytes honoring minAgeSeconds.
        uint32_t PruneIfNeeded();

        AssetDdcStats GetStats() const;
        void          ResetStats();

    private:
        static bool        IsValidCookKey(std::string_view key);
        static FilePath    EntryDirPath(const FilePath &root, std::string_view cookKey);
        static bool        ReadManifest(const FilePath &manifestPath, AssetDdcEntry &outEntry);
        static bool        WriteManifestAtomic(const FilePath &manifestPath, const AssetDdcEntry &entry);
        static bool        ValidateEntryBlobs(const FilePath &entryDir, const AssetDdcEntry &entry, bool verifyBulk = true);
        static void        TouchIfStale(const FilePath &manifestPath);
        bool               PromoteMirrorEntry(const FilePath &mirrorEntryDir, const AssetDdcEntry &entry);

        mutable std::mutex    configMutex;
        AssetDdcConfig        config;
        std::atomic<uint64_t> statHits{0};
        std::atomic<uint64_t> statMirrorHits{0};
        std::atomic<uint64_t> statMisses{0};
        std::atomic<uint64_t> statStores{0};
        std::atomic<uint64_t> statRecoveries{0};
        std::atomic<uint64_t> statEvictions{0};
    };

} // namespace sky
