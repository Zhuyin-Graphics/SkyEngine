#pragma once

#include <core/file/FileSystem.h>
#include <core/util/Uuid.h>
#include <framework/asset/AssetProduct.h>

#include <cstdint>
#include <cstring>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace sky {

    inline constexpr const char *ASSET_CATALOG_FILENAME          = "catalog.bin";
    inline constexpr uint32_t    ASSET_CATALOG_MAGIC             = 0x54414353; // "SCAT"
    inline constexpr uint32_t    ASSET_CATALOG_VERSION           = 2;
    inline constexpr uint64_t    ASSET_CATALOG_HEADER_BYTES      = 64;
    inline constexpr uint64_t    ASSET_CATALOG_TYPE_ENTRY_BYTES  = 8;
    inline constexpr uint64_t    ASSET_CATALOG_ASSET_ENTRY_BYTES = 80;
    inline constexpr uint64_t    ASSET_CATALOG_PATH_ENTRY_BYTES  = 24;
    inline constexpr uint64_t    ASSET_CATALOG_DEP_ENTRY_BYTES   = 20;

    struct AssetCatalogDep {
        Uuid     uuid;
        uint32_t flags = 0;
    };

    struct AssetCatalogEntry {
        Uuid                         uuid;
        std::string                  type;
        std::string                  path;
        std::string                  cookKey;
        uint32_t                     chunkId         = 0;
        uint32_t                     flags           = 0;
        uint64_t                     headerSize      = 0;
        uint64_t                     bulkSize        = 0;
        uint64_t                     contentChecksum = 0;
        std::vector<AssetCatalogDep> dependencies;
    };

    // Non-owning view into a parsed immutable AssetCatalog buffer.
    struct AssetCatalogEntryView {
        Uuid             uuid;
        std::string_view type;
        std::string_view path;
        std::string_view cookKey;
        uint32_t         chunkId         = 0;
        uint32_t         flags           = 0;
        uint32_t         depOffset       = 0;
        uint32_t         depCount        = 0;
        uint64_t         headerSize      = 0;
        uint64_t         bulkSize        = 0;
        uint64_t         contentChecksum = 0;
    };

    using AssetCatalogSaveResult = AssetFileWriteResult;

    // Binary SCAT v2 bundle catalog: O(log N) path and UUID lookup, interned types/cookKeys, and flat dependency pool.
    class AssetCatalog {
    public:
        AssetCatalog() = default;

        static bool                   Load(const FileSystemPtr &fs, AssetCatalog &out, bool *existed = nullptr);
        static AssetCatalogSaveResult SaveAtomic(const FileSystemPtr &fs, const AssetCatalog &catalog);

        bool Parse(std::span<const uint8_t> bytes);
        bool Serialize(std::vector<uint8_t> &out) const;

        Uuid FindPath(std::string_view canonicalPath) const;
        bool FindUuid(const Uuid &uuid, AssetCatalogEntryView &out) const;
        bool GetEntry(const Uuid &uuid, AssetCatalogEntry &out) const;
        bool GetDependencies(const Uuid &uuid, std::vector<AssetCatalogDep> &out) const;
        void ForEachDependencyEdge(const std::function<void(const Uuid &assetUuid, std::span<const Uuid> deps)> &visitor) const;

        uint32_t AssetCount() const;
        uint32_t PathCount() const;
        uint32_t TypeCount() const;
        uint32_t DepCount() const;
        bool     Empty() const
        {
            return AssetCount() == 0;
        }

        void     Upsert(const AssetCatalogEntry &entry);
        bool     SetPath(const Uuid &uuid, std::string_view canonicalPath);
        bool     RemovePath(std::string_view canonicalPath);
        bool     RemoveUuid(const Uuid &uuid);
        uint32_t PruneToUuids(const std::unordered_set<Uuid> &keepUuids);

        std::vector<AssetCatalogEntry> ToEntries() const;
        static AssetCatalog            FromEntries(std::span<const AssetCatalogEntry> entries);

    private:
        friend class AssetCatalogCache;

        struct UuidBytesComparator {
            bool operator()(const Uuid &a, const Uuid &b) const noexcept
            {
                return UuidBytesLess(a, b);
            }
        };

        struct Layout {
            uint32_t assetCount      = 0;
            uint32_t pathCount       = 0;
            uint32_t depCount        = 0;
            uint32_t typeCount       = 0;
            uint64_t stringTableSize = 0;
            uint64_t typeOffset      = 0;
            uint64_t assetOffset     = 0;
            uint64_t pathOffset      = 0;
            uint64_t depOffset       = 0;
            uint64_t stringOffset    = 0;
        };

        bool              ReadLayout(Layout &out) const;
        bool              BuildBuffer(std::vector<uint8_t> &out) const;
        void              EnsureEditable();
        AssetCatalogEntry DecodeEntryAt(const Layout &layout, uint32_t index) const;
        void              ReadDependenciesAt(const Layout &layout, uint32_t depOff, uint32_t depCnt, std::vector<AssetCatalogDep> &out) const;
        void              ClearPathConflicts(const Uuid &owner, std::string_view normalizedPath);

        std::vector<uint8_t>                                buffer;
        bool                                                bufferValid = true;
        bool                                                editable    = false;
        std::map<Uuid, AssetCatalogEntry, UuidBytesComparator> entries;
    };

    // Thread-safe cache of immutable AssetCatalog snapshots keyed by bundle filesystem pointer.
    class AssetCatalogCache {
    public:
        std::shared_ptr<const AssetCatalog> Get(const FileSystemPtr &fs);
        void                                Invalidate(const FileSystemPtr &fs);
        AssetCatalogSaveResult              Save(const FileSystemPtr &fs, const AssetCatalog &catalog);
        void                                Clear();

    private:
        struct Slot {
            std::mutex                          mutex;
            std::shared_ptr<const AssetCatalog> snapshot;
        };

        std::shared_ptr<Slot> GetSlot(const FileSystemPtr &fs);

        std::mutex                                                      mutex;
        std::unordered_map<const IFileSystem *, std::shared_ptr<Slot>>  slots;
    };

} // namespace sky
