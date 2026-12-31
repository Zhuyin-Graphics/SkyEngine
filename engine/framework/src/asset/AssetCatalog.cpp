#include <framework/asset/AssetCatalog.h>

#include "AssetIoInternal.h"

#include <algorithm>
#include <core/hash/Fnv1a.h>
#include <core/util/String.h>
#include <cstring>
#include <framework/asset/ProductCodec.h>
#include <limits>
#include <unordered_set>

namespace sky {
    namespace {
        constexpr uint32_t MAX_CATALOG_ASSETS = 1000000U;
        constexpr uint32_t MAX_CATALOG_TYPES  = 65536U;
        constexpr uint32_t MAX_CATALOG_DEPS   = 16000000U;
        constexpr uint64_t MAX_STRING_TABLE   = 256ULL * 1024ULL * 1024ULL;

        int CompareUuidBytes(const Uuid &a, const Uuid &b) noexcept
        {
            return std::memcmp(a.data, b.data, sizeof(Uuid));
        }

        bool ValidTypeName(std::string_view type)
        {
            return !type.empty() && type.size() <= ProductCodec::MAX_TYPE_LENGTH && type.find('\0') == std::string_view::npos;
        }

        bool ValidCookKey(std::string_view cookKey)
        {
            return cookKey.empty() || IsLowerHex(cookKey, 64);
        }

        std::string_view StringSlice(const uint8_t *buf, uint64_t stringBase, uint32_t offset, uint32_t length)
        {
            return std::string_view(reinterpret_cast<const char *>(buf + stringBase + offset), length);
        }

        bool AddCheckedU64(uint64_t a, uint64_t b, uint64_t &out)
        {
            if (a > std::numeric_limits<uint64_t>::max() - b) {
                return false;
            }
            out = a + b;
            return true;
        }

        template <typename LayoutT>
        AssetCatalogEntryView DecodeViewAt(const std::vector<uint8_t> &buffer, const LayoutT &layout, uint32_t index)
        {
            const uint8_t *ptr        = buffer.data() + layout.assetOffset + static_cast<uint64_t>(index) * ASSET_CATALOG_ASSET_ENTRY_BYTES;
            const uint32_t typeIndex  = ReadU32LE(ptr + 16);
            const uint8_t *typePtr    = buffer.data() + layout.typeOffset + static_cast<uint64_t>(typeIndex) * ASSET_CATALOG_TYPE_ENTRY_BYTES;
            const uint32_t pathOff    = ReadU32LE(ptr + 36);
            const uint32_t pathLen    = ReadU32LE(ptr + 40);
            const uint32_t cookKeyOff = ReadU32LE(ptr + 72);
            const uint32_t cookKeyLen = ReadU32LE(ptr + 76);

            AssetCatalogEntryView view;
            std::memcpy(view.uuid.data, ptr + 0, sizeof(Uuid));
            view.type            = StringSlice(buffer.data(), layout.stringOffset, ReadU32LE(typePtr + 0), ReadU32LE(typePtr + 4));
            view.path            = pathLen != 0 ? StringSlice(buffer.data(), layout.stringOffset, pathOff, pathLen) : std::string_view{};
            view.cookKey         = cookKeyLen != 0 ? StringSlice(buffer.data(), layout.stringOffset, cookKeyOff, cookKeyLen) : std::string_view{};
            view.chunkId         = ReadU32LE(ptr + 20);
            view.flags           = ReadU32LE(ptr + 24);
            view.depOffset       = ReadU32LE(ptr + 28);
            view.depCount        = ReadU32LE(ptr + 32);
            view.headerSize      = ReadU64LE(ptr + 48);
            view.bulkSize        = ReadU64LE(ptr + 56);
            view.contentChecksum = ReadU64LE(ptr + 64);
            return view;
        }

        AssetCatalogEntry ViewToEntry(const AssetCatalogEntryView &view)
        {
            AssetCatalogEntry entry;
            entry.uuid            = view.uuid;
            entry.type            = std::string(view.type);
            entry.path            = std::string(view.path);
            entry.cookKey         = std::string(view.cookKey);
            entry.chunkId         = view.chunkId;
            entry.flags           = view.flags;
            entry.headerSize      = view.headerSize;
            entry.bulkSize        = view.bulkSize;
            entry.contentChecksum = view.contentChecksum;
            return entry;
        }

        AssetCatalogSaveResult PrepareCatalogWrite(const FileSystemPtr &fs, const AssetCatalog &catalog, std::vector<uint8_t> &outBytes)
        {
            if (!fs) {
                return {{FileOperationError::InvalidPath, "missing bundle filesystem"}, {}};
            }
            if (fs->IsReadOnly()) {
                return {{FileOperationError::Unsupported, "asset catalog filesystem is read-only"}, {}};
            }
            if (!catalog.Serialize(outBytes)) {
                return {{FileOperationError::IOError, "asset catalog exceeds serialization limits"}, {}};
            }
            return {};
        }

        AssetCatalogSaveResult CommitCatalogBytesAtomic(const FileSystemPtr &fs, std::span<const uint8_t> bytes)
        {
            AssetCatalogSaveResult saved;
            asset_io::SaveBytesAtomic(fs, FilePath(ASSET_CATALOG_FILENAME), bytes, &saved.status, &saved.recovery, "stage-product-catalog",
                                      "cleanup-product-catalog-staging", true);
            return saved;
        }
    } // namespace

    bool AssetCatalog::ReadLayout(Layout &out) const
    {
        if (!bufferValid || buffer.size() < ASSET_CATALOG_HEADER_BYTES) {
            return false;
        }
        out.assetCount      = ReadU32LE(buffer.data() + 12);
        out.pathCount       = ReadU32LE(buffer.data() + 16);
        out.depCount        = ReadU32LE(buffer.data() + 20);
        out.typeCount       = ReadU32LE(buffer.data() + 24);
        out.stringTableSize = ReadU64LE(buffer.data() + 32);
        out.typeOffset      = ASSET_CATALOG_HEADER_BYTES;
        out.assetOffset     = out.typeOffset + static_cast<uint64_t>(out.typeCount) * ASSET_CATALOG_TYPE_ENTRY_BYTES;
        out.pathOffset      = out.assetOffset + static_cast<uint64_t>(out.assetCount) * ASSET_CATALOG_ASSET_ENTRY_BYTES;
        out.depOffset       = out.pathOffset + static_cast<uint64_t>(out.pathCount) * ASSET_CATALOG_PATH_ENTRY_BYTES;
        out.stringOffset    = out.depOffset + static_cast<uint64_t>(out.depCount) * ASSET_CATALOG_DEP_ENTRY_BYTES;
        return out.stringOffset + out.stringTableSize == buffer.size();
    }

    bool AssetCatalog::Parse(std::span<const uint8_t> bytes)
    {
        if (bytes.size() < ASSET_CATALOG_HEADER_BYTES) {
            return false;
        }
        const uint32_t magic           = ReadU32LE(bytes.data() + 0);
        const uint32_t version         = ReadU32LE(bytes.data() + 4);
        const uint32_t flags           = ReadU32LE(bytes.data() + 8);
        const uint32_t assetCount      = ReadU32LE(bytes.data() + 12);
        const uint32_t pathCount       = ReadU32LE(bytes.data() + 16);
        const uint32_t depCount        = ReadU32LE(bytes.data() + 20);
        const uint32_t typeCount       = ReadU32LE(bytes.data() + 24);
        const uint32_t reserved        = ReadU32LE(bytes.data() + 28);
        const uint64_t stringTableSize = ReadU64LE(bytes.data() + 32);
        const uint64_t bodySize        = ReadU64LE(bytes.data() + 40);
        const uint64_t bodyChecksum    = ReadU64LE(bytes.data() + 48);
        const uint64_t reserved64      = ReadU64LE(bytes.data() + 56);

        if (magic != ASSET_CATALOG_MAGIC || version != ASSET_CATALOG_VERSION || flags != 0 || reserved != 0 || reserved64 != 0 ||
            assetCount > MAX_CATALOG_ASSETS || pathCount > assetCount || depCount > MAX_CATALOG_DEPS || typeCount > MAX_CATALOG_TYPES ||
            stringTableSize > MAX_STRING_TABLE) {
            return false;
        }

        const uint64_t typeBytes  = static_cast<uint64_t>(typeCount) * ASSET_CATALOG_TYPE_ENTRY_BYTES;
        const uint64_t assetBytes = static_cast<uint64_t>(assetCount) * ASSET_CATALOG_ASSET_ENTRY_BYTES;
        const uint64_t pathBytes  = static_cast<uint64_t>(pathCount) * ASSET_CATALOG_PATH_ENTRY_BYTES;
        const uint64_t depBytes   = static_cast<uint64_t>(depCount) * ASSET_CATALOG_DEP_ENTRY_BYTES;

        uint64_t expectedBody = 0;
        if (!AddCheckedU64(typeBytes, assetBytes, expectedBody) || !AddCheckedU64(expectedBody, pathBytes, expectedBody) ||
            !AddCheckedU64(expectedBody, depBytes, expectedBody) || !AddCheckedU64(expectedBody, stringTableSize, expectedBody) ||
            expectedBody != bodySize) {
            return false;
        }
        uint64_t totalBytes = 0;
        if (!AddCheckedU64(ASSET_CATALOG_HEADER_BYTES, bodySize, totalBytes) || totalBytes != bytes.size()) {
            return false;
        }

        const auto     bodyView = bytes.subspan(ASSET_CATALOG_HEADER_BYTES);
        const uint64_t actual   = bodyView.empty() ? 0ULL : Fnv1a64(bodyView);
        if (actual != bodyChecksum) {
            return false;
        }

        const uint64_t typeOffset   = ASSET_CATALOG_HEADER_BYTES;
        const uint64_t assetOffset  = typeOffset + typeBytes;
        const uint64_t pathOffset   = assetOffset + assetBytes;
        const uint64_t depOffset    = pathOffset + pathBytes;
        const uint64_t stringOffset = depOffset + depBytes;

        // Validate TypeTable.
        std::string_view prevType;
        for (uint32_t i = 0; i < typeCount; ++i) {
            const uint8_t *ptr        = bytes.data() + typeOffset + static_cast<uint64_t>(i) * ASSET_CATALOG_TYPE_ENTRY_BYTES;
            const uint32_t nameOffset = ReadU32LE(ptr + 0);
            const uint32_t nameLength = ReadU32LE(ptr + 4);
            if (nameLength == 0 || nameOffset > stringTableSize || nameLength > stringTableSize - nameOffset) {
                return false;
            }
            const std::string_view name = StringSlice(bytes.data(), stringOffset, nameOffset, nameLength);
            if (!ValidTypeName(name)) {
                return false;
            }
            if (i > 0 && name <= prevType) {
                return false;
            }
            prevType = name;
        }

        // Validate DependencyPool.
        for (uint32_t i = 0; i < depCount; ++i) {
            const uint8_t *ptr = bytes.data() + depOffset + static_cast<uint64_t>(i) * ASSET_CATALOG_DEP_ENTRY_BYTES;
            Uuid           depUuid;
            std::memcpy(depUuid.data, ptr + 0, sizeof(Uuid));
            const uint32_t depFlags = ReadU32LE(ptr + 16);
            if (!depUuid || (depFlags & ~static_cast<uint32_t>(ASSET_DEP_FLAG_SOFT)) != 0u) {
                return false;
            }
        }

        // Validate AssetEntryTable.
        Uuid     prevUuid;
        uint32_t assetsWithPaths = 0;
        for (uint32_t i = 0; i < assetCount; ++i) {
            const uint8_t *ptr = bytes.data() + assetOffset + static_cast<uint64_t>(i) * ASSET_CATALOG_ASSET_ENTRY_BYTES;
            Uuid           uuid;
            std::memcpy(uuid.data, ptr + 0, sizeof(Uuid));
            const uint32_t typeIndex     = ReadU32LE(ptr + 16);
            const uint32_t entryDepOff   = ReadU32LE(ptr + 28);
            const uint32_t entryDepCount = ReadU32LE(ptr + 32);
            const uint32_t entryPathOff  = ReadU32LE(ptr + 36);
            const uint32_t entryPathLen  = ReadU32LE(ptr + 40);
            const uint32_t entryReserved = ReadU32LE(ptr + 44);
            const uint32_t cookKeyOff    = ReadU32LE(ptr + 72);
            const uint32_t cookKeyLen    = ReadU32LE(ptr + 76);
            if (!uuid || typeIndex >= typeCount || entryReserved != 0 || entryDepOff > depCount || entryDepCount > depCount - entryDepOff ||
                entryDepCount > ProductCodec::MAX_DEPENDENCIES) {
                return false;
            }
            if (i > 0 && CompareUuidBytes(uuid, prevUuid) <= 0) {
                return false;
            }
            prevUuid = uuid;

            if (entryPathLen != 0) {
                if (entryPathOff > stringTableSize || entryPathLen > stringTableSize - entryPathOff) {
                    return false;
                }
                const std::string_view path = StringSlice(bytes.data(), stringOffset, entryPathOff, entryPathLen);
                std::string            normalized;
                if (!NormalizeLogicalPath(path, normalized) || normalized != path) {
                    return false;
                }
                ++assetsWithPaths;
            } else if (entryPathOff != 0) {
                return false;
            }

            if (cookKeyLen != 0) {
                if (cookKeyLen != 64 || cookKeyOff > stringTableSize || cookKeyLen > stringTableSize - cookKeyOff) {
                    return false;
                }
                const std::string_view cookKey = StringSlice(bytes.data(), stringOffset, cookKeyOff, cookKeyLen);
                if (!ValidCookKey(cookKey)) {
                    return false;
                }
            } else if (cookKeyOff != 0) {
                return false;
            }

            if (entryDepCount != 0) {
                std::unordered_set<Uuid> uniqueDeps;
                uniqueDeps.reserve(entryDepCount);
                for (uint32_t d = 0; d < entryDepCount; ++d) {
                    const uint8_t *dPtr = bytes.data() + depOffset + static_cast<uint64_t>(entryDepOff + d) * ASSET_CATALOG_DEP_ENTRY_BYTES;
                    Uuid           depId;
                    std::memcpy(depId.data, dPtr, sizeof(Uuid));
                    if (depId == uuid || !uniqueDeps.insert(depId).second) {
                        return false;
                    }
                }
            }
        }
        if (assetsWithPaths != pathCount) {
            return false;
        }

        // Validate PathTable.
        uint64_t             prevHash = 0;
        std::string_view     prevPath;
        std::vector<uint8_t> seenAsset(assetCount, 0);
        for (uint32_t i = 0; i < pathCount; ++i) {
            const uint8_t *ptr          = bytes.data() + pathOffset + static_cast<uint64_t>(i) * ASSET_CATALOG_PATH_ENTRY_BYTES;
            const uint64_t pathHash     = ReadU64LE(ptr + 0);
            const uint32_t entryPathOff = ReadU32LE(ptr + 8);
            const uint32_t entryPathLen = ReadU32LE(ptr + 12);
            const uint32_t assetIndex   = ReadU32LE(ptr + 16);
            const uint32_t pathReserved = ReadU32LE(ptr + 20);
            if (pathReserved != 0 || entryPathLen == 0 || entryPathOff > stringTableSize || entryPathLen > stringTableSize - entryPathOff ||
                assetIndex >= assetCount || seenAsset[assetIndex] != 0) {
                return false;
            }
            seenAsset[assetIndex] = 1;
            const std::string_view path = StringSlice(bytes.data(), stringOffset, entryPathOff, entryPathLen);
            if (Fnv1a64(path) != pathHash) {
                return false;
            }
            const uint8_t *assetPtr = bytes.data() + assetOffset + static_cast<uint64_t>(assetIndex) * ASSET_CATALOG_ASSET_ENTRY_BYTES;
            if (ReadU32LE(assetPtr + 36) != entryPathOff || ReadU32LE(assetPtr + 40) != entryPathLen) {
                return false;
            }
            if (i > 0 && (pathHash < prevHash || (pathHash == prevHash && path <= prevPath))) {
                return false;
            }
            prevHash = pathHash;
            prevPath = path;
        }

        buffer.assign(bytes.begin(), bytes.end());
        bufferValid = true;
        editable    = false;
        entries.clear();
        return true;
    }

    bool AssetCatalog::BuildBuffer(std::vector<uint8_t> &out) const
    {
        if (entries.size() > MAX_CATALOG_ASSETS) {
            return false;
        }

        std::vector<const AssetCatalogEntry *> orderedAssets;
        orderedAssets.reserve(entries.size());
        std::map<std::string_view, uint32_t> typeMap;
        uint64_t                             totalDeps = 0;
        for (const auto &[uuid, entry] : entries) {
            if (!uuid || !ValidTypeName(entry.type) || !ValidCookKey(entry.cookKey) ||
                entry.dependencies.size() > ProductCodec::MAX_DEPENDENCIES) {
                return false;
            }
            orderedAssets.push_back(&entry);
            typeMap.emplace(entry.type, 0u);
            totalDeps += entry.dependencies.size();
        }
        if (typeMap.size() > MAX_CATALOG_TYPES || totalDeps > MAX_CATALOG_DEPS) {
            return false;
        }

        // Intern sorted type names into StringTable.
        std::string stringTable;
        struct TypeRec {
            uint32_t offset = 0;
            uint32_t length = 0;
        };
        std::vector<TypeRec> typeTable;
        typeTable.reserve(typeMap.size());
        uint32_t nextTypeIdx = 0;
        for (auto &[typeName, index] : typeMap) {
            if (typeName.size() > MAX_STRING_TABLE - stringTable.size()) {
                return false;
            }
            index = nextTypeIdx++;
            typeTable.push_back({static_cast<uint32_t>(stringTable.size()), static_cast<uint32_t>(typeName.size())});
            stringTable.append(typeName);
        }

        struct PathRec {
            uint64_t         hash       = 0;
            std::string_view path;
            uint32_t         offset     = 0;
            uint32_t         length     = 0;
            uint32_t         assetIndex = 0;
        };
        struct EncodedAsset {
            const AssetCatalogEntry *entry         = nullptr;
            uint32_t                 typeIndex     = 0;
            uint32_t                 depOffset     = 0;
            uint32_t                 pathOffset    = 0;
            uint32_t                 pathLength    = 0;
            uint32_t                 cookKeyOffset = 0;
            uint32_t                 cookKeyLength = 0;
        };

        std::vector<EncodedAsset>                   assetRecs;
        std::vector<PathRec>                        pathRecs;
        std::vector<AssetCatalogDep>                depPool;
        std::unordered_map<std::string_view, uint32_t> internedCookKeys;
        assetRecs.reserve(orderedAssets.size());
        depPool.reserve(static_cast<size_t>(totalDeps));

        for (uint32_t i = 0; i < orderedAssets.size(); ++i) {
            const auto *entry = orderedAssets[i];
            EncodedAsset rec;
            rec.entry     = entry;
            rec.typeIndex = typeMap.at(entry->type);
            rec.depOffset = static_cast<uint32_t>(depPool.size());
            for (const auto &dep : entry->dependencies) {
                if (!dep.uuid || dep.uuid == entry->uuid || (dep.flags & ~static_cast<uint32_t>(ASSET_DEP_FLAG_SOFT)) != 0u) {
                    return false;
                }
                depPool.push_back(dep);
            }
            if (!entry->path.empty()) {
                if (entry->path.size() > MAX_STRING_TABLE - stringTable.size()) {
                    return false;
                }
                rec.pathOffset = static_cast<uint32_t>(stringTable.size());
                rec.pathLength = static_cast<uint32_t>(entry->path.size());
                stringTable.append(entry->path);
                pathRecs.push_back({Fnv1a64(entry->path), entry->path, rec.pathOffset, rec.pathLength, i});
            }
            if (!entry->cookKey.empty()) {
                const auto [it, inserted] = internedCookKeys.try_emplace(entry->cookKey, 0u);
                if (inserted) {
                    if (entry->cookKey.size() > MAX_STRING_TABLE - stringTable.size()) {
                        return false;
                    }
                    it->second = static_cast<uint32_t>(stringTable.size());
                    stringTable.append(entry->cookKey);
                }
                rec.cookKeyOffset = it->second;
                rec.cookKeyLength = static_cast<uint32_t>(entry->cookKey.size());
            }
            assetRecs.push_back(rec);
        }

        std::sort(pathRecs.begin(), pathRecs.end(), [](const PathRec &a, const PathRec &b) {
            return a.hash != b.hash ? a.hash < b.hash : a.path < b.path;
        });

        const uint32_t typeCount  = static_cast<uint32_t>(typeTable.size());
        const uint32_t assetCount = static_cast<uint32_t>(assetRecs.size());
        const uint32_t pathCount  = static_cast<uint32_t>(pathRecs.size());
        const uint32_t depCount   = static_cast<uint32_t>(depPool.size());
        const uint64_t strSize    = stringTable.size();

        const uint64_t typeBytes  = static_cast<uint64_t>(typeCount) * ASSET_CATALOG_TYPE_ENTRY_BYTES;
        const uint64_t assetBytes = static_cast<uint64_t>(assetCount) * ASSET_CATALOG_ASSET_ENTRY_BYTES;
        const uint64_t pathBytes  = static_cast<uint64_t>(pathCount) * ASSET_CATALOG_PATH_ENTRY_BYTES;
        const uint64_t depBytes   = static_cast<uint64_t>(depCount) * ASSET_CATALOG_DEP_ENTRY_BYTES;
        const uint64_t bodySize   = typeBytes + assetBytes + pathBytes + depBytes + strSize;

        out.assign(static_cast<size_t>(ASSET_CATALOG_HEADER_BYTES + bodySize), 0u);
        uint64_t cursor = ASSET_CATALOG_HEADER_BYTES;

        for (const auto &t : typeTable) {
            WriteU32LE(out.data() + cursor + 0, t.offset);
            WriteU32LE(out.data() + cursor + 4, t.length);
            cursor += ASSET_CATALOG_TYPE_ENTRY_BYTES;
        }
        for (const auto &a : assetRecs) {
            uint8_t *dst = out.data() + cursor;
            std::memcpy(dst + 0, a.entry->uuid.data, sizeof(Uuid));
            WriteU32LE(dst + 16, a.typeIndex);
            WriteU32LE(dst + 20, a.entry->chunkId);
            WriteU32LE(dst + 24, a.entry->flags);
            WriteU32LE(dst + 28, a.depOffset);
            WriteU32LE(dst + 32, static_cast<uint32_t>(a.entry->dependencies.size()));
            WriteU32LE(dst + 36, a.pathOffset);
            WriteU32LE(dst + 40, a.pathLength);
            WriteU32LE(dst + 44, 0u);
            WriteU64LE(dst + 48, a.entry->headerSize);
            WriteU64LE(dst + 56, a.entry->bulkSize);
            WriteU64LE(dst + 64, a.entry->contentChecksum);
            WriteU32LE(dst + 72, a.cookKeyOffset);
            WriteU32LE(dst + 76, a.cookKeyLength);
            cursor += ASSET_CATALOG_ASSET_ENTRY_BYTES;
        }
        for (const auto &p : pathRecs) {
            uint8_t *dst = out.data() + cursor;
            WriteU64LE(dst + 0, p.hash);
            WriteU32LE(dst + 8, p.offset);
            WriteU32LE(dst + 12, p.length);
            WriteU32LE(dst + 16, p.assetIndex);
            WriteU32LE(dst + 20, 0u);
            cursor += ASSET_CATALOG_PATH_ENTRY_BYTES;
        }
        for (const auto &d : depPool) {
            uint8_t *dst = out.data() + cursor;
            std::memcpy(dst + 0, d.uuid.data, sizeof(Uuid));
            WriteU32LE(dst + 16, d.flags);
            cursor += ASSET_CATALOG_DEP_ENTRY_BYTES;
        }
        if (!stringTable.empty()) {
            std::memcpy(out.data() + cursor, stringTable.data(), stringTable.size());
        }

        const auto     bodyView     = std::span<const uint8_t>(out).subspan(ASSET_CATALOG_HEADER_BYTES);
        const uint64_t bodyChecksum = bodyView.empty() ? 0ULL : Fnv1a64(bodyView);

        WriteU32LE(out.data() + 0, ASSET_CATALOG_MAGIC);
        WriteU32LE(out.data() + 4, ASSET_CATALOG_VERSION);
        WriteU32LE(out.data() + 8, 0u);
        WriteU32LE(out.data() + 12, assetCount);
        WriteU32LE(out.data() + 16, pathCount);
        WriteU32LE(out.data() + 20, depCount);
        WriteU32LE(out.data() + 24, typeCount);
        WriteU32LE(out.data() + 28, 0u);
        WriteU64LE(out.data() + 32, strSize);
        WriteU64LE(out.data() + 40, bodySize);
        WriteU64LE(out.data() + 48, bodyChecksum);
        WriteU64LE(out.data() + 56, 0ULL);
        return true;
    }

    AssetCatalogEntry AssetCatalog::DecodeEntryAt(const Layout &layout, uint32_t index) const
    {
        const AssetCatalogEntryView view  = DecodeViewAt(buffer, layout, index);
        AssetCatalogEntry           entry = ViewToEntry(view);
        ReadDependenciesAt(layout, view.depOffset, view.depCount, entry.dependencies);
        return entry;
    }

    void AssetCatalog::ReadDependenciesAt(const Layout &layout, uint32_t depOff, uint32_t depCnt, std::vector<AssetCatalogDep> &out) const
    {
        out.clear();
        out.reserve(depCnt);
        for (uint32_t d = 0; d < depCnt; ++d) {
            const uint8_t  *dPtr = buffer.data() + layout.depOffset + static_cast<uint64_t>(depOff + d) * ASSET_CATALOG_DEP_ENTRY_BYTES;
            AssetCatalogDep dep;
            std::memcpy(dep.uuid.data, dPtr + 0, sizeof(Uuid));
            dep.flags = ReadU32LE(dPtr + 16);
            out.push_back(dep);
        }
    }

    void AssetCatalog::ClearPathConflicts(const Uuid &owner, std::string_view normalizedPath)
    {
        if (normalizedPath.empty()) {
            return;
        }
        for (auto &[id, existing] : entries) {
            if (id != owner && existing.path == normalizedPath) {
                existing.path.clear();
            }
        }
    }

    void AssetCatalog::EnsureEditable()
    {
        if (editable) {
            return;
        }
        entries.clear();
        Layout layout;
        if (ReadLayout(layout)) {
            for (uint32_t i = 0; i < layout.assetCount; ++i) {
                AssetCatalogEntry entry = DecodeEntryAt(layout, i);
                entries.emplace(entry.uuid, std::move(entry));
            }
        }
        editable = true;
    }

    bool AssetCatalog::Serialize(std::vector<uint8_t> &out) const
    {
        if (bufferValid && !buffer.empty()) {
            out = buffer;
            return true;
        }
        return BuildBuffer(out);
    }

    uint32_t AssetCatalog::AssetCount() const
    {
        if (editable && !bufferValid) {
            return static_cast<uint32_t>(entries.size());
        }
        return buffer.size() >= ASSET_CATALOG_HEADER_BYTES ? ReadU32LE(buffer.data() + 12) : 0u;
    }

    uint32_t AssetCatalog::PathCount() const
    {
        if (editable && !bufferValid) {
            uint32_t count = 0;
            for (const auto &[_, e] : entries) {
                if (!e.path.empty()) {
                    ++count;
                }
            }
            return count;
        }
        return buffer.size() >= ASSET_CATALOG_HEADER_BYTES ? ReadU32LE(buffer.data() + 16) : 0u;
    }

    uint32_t AssetCatalog::DepCount() const
    {
        if (editable && !bufferValid) {
            uint32_t count = 0;
            for (const auto &[_, e] : entries) {
                count += static_cast<uint32_t>(e.dependencies.size());
            }
            return count;
        }
        return buffer.size() >= ASSET_CATALOG_HEADER_BYTES ? ReadU32LE(buffer.data() + 20) : 0u;
    }

    uint32_t AssetCatalog::TypeCount() const
    {
        if (editable && !bufferValid) {
            std::unordered_set<std::string_view> types;
            for (const auto &[_, e] : entries) {
                types.insert(e.type);
            }
            return static_cast<uint32_t>(types.size());
        }
        return buffer.size() >= ASSET_CATALOG_HEADER_BYTES ? ReadU32LE(buffer.data() + 24) : 0u;
    }

    Uuid AssetCatalog::FindPath(std::string_view canonicalPath) const
    {
        if (canonicalPath.empty()) {
            return {};
        }
        if (!bufferValid) {
            for (const auto &[uuid, entry] : entries) {
                if (entry.path == canonicalPath) {
                    return uuid;
                }
            }
            return {};
        }
        Layout layout;
        if (!ReadLayout(layout) || layout.pathCount == 0) {
            return {};
        }
        const uint64_t targetHash = Fnv1a64(canonicalPath);
        uint32_t       lo         = 0;
        uint32_t       hi         = layout.pathCount;
        while (lo < hi) {
            const uint32_t mid     = lo + (hi - lo) / 2;
            const uint8_t *ptr     = buffer.data() + layout.pathOffset + static_cast<uint64_t>(mid) * ASSET_CATALOG_PATH_ENTRY_BYTES;
            const uint64_t midHash = ReadU64LE(ptr + 0);
            if (midHash < targetHash) {
                lo = mid + 1;
            } else if (midHash > targetHash) {
                hi = mid;
            } else {
                const std::string_view midPath = StringSlice(buffer.data(), layout.stringOffset, ReadU32LE(ptr + 8), ReadU32LE(ptr + 12));
                const int              cmp     = midPath.compare(canonicalPath);
                if (cmp == 0) {
                    const uint32_t assetIdx = ReadU32LE(ptr + 16);
                    const uint8_t *aPtr     = buffer.data() + layout.assetOffset + static_cast<uint64_t>(assetIdx) * ASSET_CATALOG_ASSET_ENTRY_BYTES;
                    Uuid           uuid;
                    std::memcpy(uuid.data, aPtr + 0, sizeof(Uuid));
                    return uuid;
                }
                if (cmp < 0) {
                    lo = mid + 1;
                } else {
                    hi = mid;
                }
            }
        }
        return {};
    }

    bool AssetCatalog::FindUuid(const Uuid &uuid, AssetCatalogEntryView &out) const
    {
        if (!uuid) {
            return false;
        }
        if (!bufferValid) {
            const auto it = entries.find(uuid);
            if (it == entries.end()) {
                return false;
            }
            const auto &e       = it->second;
            out.uuid            = e.uuid;
            out.type            = e.type;
            out.path            = e.path;
            out.cookKey         = e.cookKey;
            out.chunkId         = e.chunkId;
            out.flags           = e.flags;
            out.depOffset       = 0;
            out.depCount        = static_cast<uint32_t>(e.dependencies.size());
            out.headerSize      = e.headerSize;
            out.bulkSize        = e.bulkSize;
            out.contentChecksum = e.contentChecksum;
            return true;
        }
        Layout layout;
        if (!ReadLayout(layout) || layout.assetCount == 0) {
            return false;
        }
        uint32_t lo = 0;
        uint32_t hi = layout.assetCount;
        while (lo < hi) {
            const uint32_t mid = lo + (hi - lo) / 2;
            const uint8_t *ptr = buffer.data() + layout.assetOffset + static_cast<uint64_t>(mid) * ASSET_CATALOG_ASSET_ENTRY_BYTES;
            Uuid           midId;
            std::memcpy(midId.data, ptr + 0, sizeof(Uuid));
            const int cmp = CompareUuidBytes(midId, uuid);
            if (cmp < 0) {
                lo = mid + 1;
            } else if (cmp > 0) {
                hi = mid;
            } else {
                out = DecodeViewAt(buffer, layout, mid);
                return true;
            }
        }
        return false;
    }

    bool AssetCatalog::GetEntry(const Uuid &uuid, AssetCatalogEntry &out) const
    {
        if (!uuid) {
            return false;
        }
        if (!bufferValid) {
            const auto it = entries.find(uuid);
            if (it == entries.end()) {
                return false;
            }
            out = it->second;
            return true;
        }
        Layout                layout;
        AssetCatalogEntryView view;
        if (!ReadLayout(layout) || !FindUuid(uuid, view)) {
            return false;
        }
        out = ViewToEntry(view);
        ReadDependenciesAt(layout, view.depOffset, view.depCount, out.dependencies);
        return true;
    }

    bool AssetCatalog::GetDependencies(const Uuid &uuid, std::vector<AssetCatalogDep> &out) const
    {
        out.clear();
        if (!uuid) {
            return false;
        }
        if (!bufferValid) {
            const auto it = entries.find(uuid);
            if (it == entries.end()) {
                return false;
            }
            out = it->second.dependencies;
            return true;
        }
        Layout                layout;
        AssetCatalogEntryView view;
        if (!ReadLayout(layout) || !FindUuid(uuid, view)) {
            return false;
        }
        ReadDependenciesAt(layout, view.depOffset, view.depCount, out);
        return true;
    }

    void AssetCatalog::ForEachDependencyEdge(const std::function<void(const Uuid &assetUuid, std::span<const Uuid> deps)> &visitor) const
    {
        if (!visitor) {
            return;
        }
        std::vector<Uuid> scratchDeps;
        if (!bufferValid) {
            for (const auto &[uuid, entry] : entries) {
                scratchDeps.clear();
                scratchDeps.reserve(entry.dependencies.size());
                for (const auto &dep : entry.dependencies) {
                    scratchDeps.push_back(dep.uuid);
                }
                visitor(uuid, scratchDeps);
            }
            return;
        }
        Layout layout;
        if (!ReadLayout(layout)) {
            return;
        }
        for (uint32_t i = 0; i < layout.assetCount; ++i) {
            const uint8_t *ptr = buffer.data() + layout.assetOffset + static_cast<uint64_t>(i) * ASSET_CATALOG_ASSET_ENTRY_BYTES;
            Uuid           uuid;
            std::memcpy(uuid.data, ptr + 0, sizeof(Uuid));
            const uint32_t depOff = ReadU32LE(ptr + 28);
            const uint32_t depCnt = ReadU32LE(ptr + 32);
            scratchDeps.resize(depCnt);
            for (uint32_t d = 0; d < depCnt; ++d) {
                const uint8_t *dPtr = buffer.data() + layout.depOffset + static_cast<uint64_t>(depOff + d) * ASSET_CATALOG_DEP_ENTRY_BYTES;
                std::memcpy(scratchDeps[d].data, dPtr + 0, sizeof(Uuid));
            }
            visitor(uuid, scratchDeps);
        }
    }

    void AssetCatalog::Upsert(const AssetCatalogEntry &entry)
    {
        if (!entry.uuid || !ValidTypeName(entry.type)) {
            return;
        }
        std::string normalizedPath;
        if (!entry.path.empty()) {
            if (!NormalizeLogicalPath(entry.path, normalizedPath)) {
                return;
            }
        }
        EnsureEditable();
        ClearPathConflicts(entry.uuid, normalizedPath);
        AssetCatalogEntry sanitized = entry;
        sanitized.path              = std::move(normalizedPath);
        sanitized.dependencies.clear();
        std::unordered_set<Uuid> seen;
        seen.reserve(entry.dependencies.size());
        for (const auto &dep : entry.dependencies) {
            if (dep.uuid && dep.uuid != entry.uuid && (dep.flags & ~static_cast<uint32_t>(ASSET_DEP_FLAG_SOFT)) == 0u &&
                seen.insert(dep.uuid).second) {
                sanitized.dependencies.push_back(dep);
            }
        }
        entries[entry.uuid] = std::move(sanitized);
        bufferValid         = false;
    }

    bool AssetCatalog::SetPath(const Uuid &uuid, std::string_view canonicalPath)
    {
        std::string normalized;
        if (!uuid || !NormalizeLogicalPath(canonicalPath, normalized)) {
            return false;
        }
        EnsureEditable();
        const auto target = entries.find(uuid);
        if (target == entries.end()) {
            return false;
        }
        ClearPathConflicts(uuid, normalized);
        target->second.path = std::move(normalized);
        bufferValid         = false;
        return true;
    }

    bool AssetCatalog::RemovePath(std::string_view canonicalPath)
    {
        std::string normalized;
        if (!NormalizeLogicalPath(canonicalPath, normalized)) {
            return false;
        }
        EnsureEditable();
        bool removed = false;
        for (auto &[_, existing] : entries) {
            if (existing.path == normalized) {
                existing.path.clear();
                removed = true;
            }
        }
        if (removed) {
            bufferValid = false;
        }
        return removed;
    }

    bool AssetCatalog::RemoveUuid(const Uuid &uuid)
    {
        if (!uuid) {
            return false;
        }
        EnsureEditable();
        const bool removed = entries.erase(uuid) > 0;
        if (removed) {
            bufferValid = false;
        }
        return removed;
    }

    uint32_t AssetCatalog::PruneToUuids(const std::unordered_set<Uuid> &keepUuids)
    {
        EnsureEditable();
        uint32_t removed = 0;
        for (auto it = entries.begin(); it != entries.end();) {
            if (!keepUuids.contains(it->first)) {
                it = entries.erase(it);
                ++removed;
            } else {
                ++it;
            }
        }
        if (removed != 0) {
            bufferValid = false;
        }
        return removed;
    }

    std::vector<AssetCatalogEntry> AssetCatalog::ToEntries() const
    {
        std::vector<AssetCatalogEntry> result;
        if (!bufferValid) {
            result.reserve(entries.size());
            for (const auto &[_, entry] : entries) {
                result.push_back(entry);
            }
            return result;
        }
        Layout layout;
        if (!ReadLayout(layout)) {
            return result;
        }
        result.reserve(layout.assetCount);
        for (uint32_t i = 0; i < layout.assetCount; ++i) {
            result.push_back(DecodeEntryAt(layout, i));
        }
        return result;
    }

    AssetCatalog AssetCatalog::FromEntries(std::span<const AssetCatalogEntry> entriesIn)
    {
        AssetCatalog catalog;
        for (const auto &entry : entriesIn) {
            catalog.Upsert(entry);
        }
        std::vector<uint8_t> built;
        if (catalog.BuildBuffer(built)) {
            catalog.buffer      = std::move(built);
            catalog.bufferValid = true;
            catalog.editable    = false;
            catalog.entries.clear();
        }
        return catalog;
    }

    bool AssetCatalog::Load(const FileSystemPtr &fs, AssetCatalog &out, bool *existed)
    {
        if (existed) {
            *existed = false;
        }
        if (!fs) {
            out = AssetCatalog{};
            return false;
        }
        const auto file = fs->OpenFile(FilePath(ASSET_CATALOG_FILENAME));
        if (!file) {
            out = AssetCatalog{};
            return true;
        }
        if (existed) {
            *existed = true;
        }
        std::vector<uint8_t> bytes;
        if (!file->ReadBin(bytes)) {
            return false;
        }
        AssetCatalog parsed;
        if (!parsed.Parse(bytes)) {
            return false;
        }
        out = std::move(parsed);
        return true;
    }

    AssetCatalogSaveResult AssetCatalog::SaveAtomic(const FileSystemPtr &fs, const AssetCatalog &catalog)
    {
        std::vector<uint8_t> bytes;
        if (const auto prepared = PrepareCatalogWrite(fs, catalog, bytes); !prepared) {
            return prepared;
        }
        return CommitCatalogBytesAtomic(fs, bytes);
    }

    std::shared_ptr<AssetCatalogCache::Slot> AssetCatalogCache::GetSlot(const FileSystemPtr &fs)
    {
        const IFileSystem          *key = fs.Get();
        std::lock_guard<std::mutex> lock(mutex);
        auto                       &slot = slots[key];
        if (!slot) {
            slot = std::make_shared<Slot>();
        }
        return slot;
    }

    std::shared_ptr<const AssetCatalog> AssetCatalogCache::Get(const FileSystemPtr &fs)
    {
        if (!fs) {
            return std::make_shared<AssetCatalog>();
        }
        const auto                  slot = GetSlot(fs);
        std::lock_guard<std::mutex> lock(slot->mutex);
        if (slot->snapshot) {
            return slot->snapshot;
        }
        auto loaded = std::make_shared<AssetCatalog>();
        if (AssetCatalog::Load(fs, *loaded)) {
            slot->snapshot = loaded;
        }
        return loaded;
    }

    void AssetCatalogCache::Invalidate(const FileSystemPtr &fs)
    {
        if (!fs) {
            return;
        }
        std::shared_ptr<Slot> removed;
        {
            std::lock_guard<std::mutex> lock(mutex);
            if (const auto it = slots.find(fs.Get()); it != slots.end()) {
                removed = std::move(it->second);
                slots.erase(it);
            }
        }
        if (removed) {
            std::lock_guard<std::mutex> slotLock(removed->mutex);
            removed->snapshot.reset();
        }
    }

    AssetCatalogSaveResult AssetCatalogCache::Save(const FileSystemPtr &fs, const AssetCatalog &catalog)
    {
        std::vector<uint8_t> serialized;
        if (const auto prepared = PrepareCatalogWrite(fs, catalog, serialized); !prepared) {
            return prepared;
        }
        const auto                  slot  = GetSlot(fs);
        std::lock_guard<std::mutex> lock(slot->mutex);
        const auto                  saved = CommitCatalogBytesAtomic(fs, serialized);
        if (!saved) {
            return saved;
        }
        auto published         = std::make_shared<AssetCatalog>();
        published->buffer      = std::move(serialized);
        published->bufferValid = true;
        published->editable    = false;
        slot->snapshot         = std::move(published);
        return saved;
    }

    void AssetCatalogCache::Clear()
    {
        std::vector<std::shared_ptr<Slot>> snapshotSlots;
        {
            std::lock_guard<std::mutex> lock(mutex);
            snapshotSlots.reserve(slots.size());
            for (auto &[_, slot] : slots) {
                snapshotSlots.push_back(slot);
            }
            slots.clear();
        }
        for (const auto &slot : snapshotSlots) {
            std::lock_guard<std::mutex> slotLock(slot->mutex);
            slot->snapshot.reset();
        }
    }

} // namespace sky
