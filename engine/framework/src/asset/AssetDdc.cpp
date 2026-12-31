//
// Content-addressed Derived Data Cache (see AssetDdc.h).
//

#include <framework/asset/AssetDdc.h>

#include "AssetBuildGuard.h"
#include "AssetIoInternal.h"
#include <core/file/BinaryCodec.h>
#include <core/file/FileTransaction.h>
#include <core/hash/Sha256.h>
#include <core/logger/Logger.h>
#include <core/util/String.h>
#include <framework/asset/AssetProduct.h>
#include <framework/asset/ProductCodec.h>

#include <algorithm>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <limits>
#include <rapidjson/document.h>
#include <rapidjson/stringbuffer.h>
#include <rapidjson/writer.h>
#include <system_error>

static const char *TAG = "AssetDdc";

namespace sky {

    namespace {

        void AppendBytes(std::vector<uint8_t> &buf, std::span<const uint8_t> data)
        {
            AppendU32LE(buf, static_cast<uint32_t>(data.size()));
            buf.insert(buf.end(), data.begin(), data.end());
        }

        void AppendStr(std::vector<uint8_t> &buf, std::string_view text)
        {
            AppendBytes(buf, std::span<const uint8_t>(reinterpret_cast<const uint8_t *>(text.data()), text.size()));
        }

        bool ReadFileBytes(const std::filesystem::path &path, std::vector<uint8_t> &out)
        {
            out.clear();
            const FilePtr file = new NativeFile(FilePath(path));
            return file->ReadBin(out);
        }

        bool WriteBytesAtomicPath(const std::filesystem::path &dest, std::span<const uint8_t> bytes)
        {
            std::error_code ec;
            const auto      parent = dest.parent_path();
            if (!parent.empty()) {
                std::filesystem::create_directories(ToNativeFsPath(parent), ec);
                if (ec) {
                    return false;
                }
            }
            const FileSystemPtr parentFs = new NativeFileSystem(FilePath(parent));
            return asset_io::SaveBytesAtomic(parentFs, FilePath(dest.filename()), bytes);
        }

        bool FileMatchesProductRecord(const FilePtr &file, const AssetDdcProductRecord &record, bool verifyBulk = true)
        {
            AssetProductInspection insp;
            if (!file || !ProductCodec::ReadPrefixAndHeader(file, record.uuid, insp)) {
                return false;
            }
            if (insp.type != record.type || insp.flags != record.flags || insp.headerSize != record.headerSize ||
                insp.checksum != record.headerChecksum || insp.bulkSize != record.bulkSize || insp.bulkChecksum != record.bulkChecksum) {
                return false;
            }
            if (verifyBulk && !ProductCodec::VerifyBulkChecksum(file, insp)) {
                return false;
            }
            return true;
        }

        bool VerifyBlobFast(const std::filesystem::path &blobPath, const AssetDdcProductRecord &record, bool verifyBulk)
        {
            std::error_code ec;
            const auto      nativeBlob = ToNativeFsPath(blobPath);
            if (!std::filesystem::is_regular_file(nativeBlob, ec) || ec) {
                return false;
            }
            return FileMatchesProductRecord(new NativeFile(FilePath(blobPath)), record, verifyBulk);
        }

        bool DestinationMatchesRecord(const FileSystemPtr &destFs, const FilePath &destRelPath, const AssetDdcProductRecord &record)
        {
            if (!destFs || !destFs->FileExist(destRelPath)) {
                return false;
            }
            return FileMatchesProductRecord(destFs->OpenFile(destRelPath), record, true);
        }

        bool ComputeNewestTempMtime(const std::filesystem::path &path, bool isDir, std::filesystem::file_time_type &outTime)
        {
            std::error_code timeEc;
            outTime = std::filesystem::last_write_time(path, timeEc);
            if (timeEc) {
                return false;
            }
            if (isDir) {
                std::error_code childIterEc;
                for (std::filesystem::directory_iterator childIt(path, childIterEc), childEnd; !childIterEc && childIt != childEnd;
                     childIt.increment(childIterEc)) {
                    std::error_code childTimeEc;
                    const auto      childTime = std::filesystem::last_write_time(childIt->path(), childTimeEc);
                    if (!childTimeEc && childTime > outTime) {
                        outTime = childTime;
                    }
                }
            }
            return true;
        }

        std::filesystem::path BlobFilePath(const FilePath &entryDir, const Uuid &productUuid)
        {
            return std::filesystem::path(entryDir.GetStr()) / (productUuid.ToString() + ".bin");
        }

    } // namespace

    AssetDdc::AssetDdc(AssetDdcConfig cfg) : config(std::move(cfg))
    {
    }

    void AssetDdc::Configure(AssetDdcConfig cfg)
    {
        std::lock_guard lock(configMutex);
        config = std::move(cfg);
    }

    AssetDdcConfig AssetDdc::GetConfig() const
    {
        std::lock_guard lock(configMutex);
        return config;
    }

    std::string AssetDdc::Sha256Hex(std::span<const uint8_t> bytes)
    {
        return sky::Sha256Hex(bytes);
    }

    std::string AssetDdc::ComputeCookKey(const CookKeyInput &input)
    {
        std::vector<uint8_t> buf;
        buf.reserve(512 + input.canonicalSettingsBytes.size());

        AppendStr(buf, "SKY_COOK_V3");
        AppendU32LE(buf, ASSET_PRODUCT_VERSION);
        AppendU32LE(buf, input.archiveFormatVersion);
        AppendU32LE(buf, input.compressProducts ? 1u : 0u);
        AppendU32LE(buf, input.compressionMethod);
        AppendStr(buf, input.sourceUuid.ToString());
        AppendStr(buf, input.builderId);
        AppendU32LE(buf, input.builderVersion);
        AppendStr(buf, input.isPlatformDependent ? input.target : std::string_view("<portable>"));
        AppendBytes(buf, input.canonicalSettingsBytes);
        AppendStr(buf, input.sourceSha256);

        auto extras = input.extraInputSha256;
        std::sort(extras.begin(), extras.end());
        AppendU32LE(buf, static_cast<uint32_t>(extras.size()));
        for (const auto &[logicalKey, sha] : extras) {
            AppendStr(buf, logicalKey);
            AppendStr(buf, sha);
        }

        std::vector<std::pair<std::string, std::string>> deps;
        deps.reserve(input.directDepCookKeys.size());
        for (const auto &[depId, depKey] : input.directDepCookKeys) {
            deps.emplace_back(depId.ToString(), depKey);
        }
        std::sort(deps.begin(), deps.end());
        AppendU32LE(buf, static_cast<uint32_t>(deps.size()));
        for (const auto &[depId, depKey] : deps) {
            AppendStr(buf, depId);
            AppendStr(buf, depKey);
        }

        return Sha256Hex(buf);
    }

    bool AssetDdc::IsValidCookKey(std::string_view key)
    {
        return IsLowerHex(key, 64);
    }

    FilePath AssetDdc::EntryDirPath(const FilePath &root, std::string_view cookKey)
    {
        return root / FilePath("v1") / FilePath(std::string(cookKey.substr(0, 2))) / FilePath(std::string(cookKey));
    }

    bool AssetDdc::ReadManifest(const FilePath &manifestPath, AssetDdcEntry &outEntry)
    {
        std::vector<uint8_t> bytes;
        if (!ReadFileBytes(std::filesystem::path(manifestPath.GetStr()), bytes) || bytes.empty()) {
            return false;
        }
        rapidjson::Document doc;
        doc.Parse(reinterpret_cast<const char *>(bytes.data()), bytes.size());
        if (doc.HasParseError() || !doc.IsObject()) {
            return false;
        }
        if (!doc.HasMember("schema") || !doc["schema"].IsUint() || doc["schema"].GetUint() != SCHEMA_VERSION) {
            return false;
        }
        if (!doc.HasMember("cookKey") || !doc["cookKey"].IsString() || !doc.HasMember("sourceUuid") || !doc["sourceUuid"].IsString() ||
            !doc.HasMember("products") || !doc["products"].IsArray()) {
            return false;
        }
        AssetDdcEntry entry;
        entry.cookKey    = doc["cookKey"].GetString();
        entry.sourceUuid = Uuid::CreateFromString(doc["sourceUuid"].GetString());
        if (!IsValidCookKey(entry.cookKey) || !entry.sourceUuid) {
            return false;
        }

        for (const auto &p : doc["products"].GetArray()) {
            if (!p.IsObject() || !p.HasMember("uuid") || !p["uuid"].IsString() || !p.HasMember("type") || !p["type"].IsString() ||
                !p.HasMember("headerSize") || !p["headerSize"].IsUint64() || !p.HasMember("bulkSize") || !p["bulkSize"].IsUint64() ||
                !p.HasMember("headerChecksum") || !p["headerChecksum"].IsUint64() || !p.HasMember("bulkChecksum") ||
                !p["bulkChecksum"].IsUint64()) {
                return false;
            }
            AssetDdcProductRecord rec;
            rec.uuid           = Uuid::CreateFromString(p["uuid"].GetString());
            rec.type           = p["type"].GetString();
            rec.headerSize     = p["headerSize"].GetUint64();
            rec.bulkSize       = p["bulkSize"].GetUint64();
            rec.headerChecksum = p["headerChecksum"].GetUint64();
            rec.bulkChecksum   = p["bulkChecksum"].GetUint64();
            if (!rec.uuid || rec.type.empty()) {
                return false;
            }
            if (p.HasMember("logicalPath") && p["logicalPath"].IsString()) {
                rec.logicalPath = p["logicalPath"].GetString();
            }
            if (p.HasMember("flags") && p["flags"].IsUint()) {
                rec.flags = p["flags"].GetUint();
            }
            if (p.HasMember("dependencies") && p["dependencies"].IsArray()) {
                for (const auto &dep : p["dependencies"].GetArray()) {
                    if (!dep.IsObject() || !dep.HasMember("uuid") || !dep["uuid"].IsString()) {
                        return false;
                    }
                    const Uuid depId = Uuid::CreateFromString(dep["uuid"].GetString());
                    if (!depId) {
                        return false;
                    }
                    rec.dependencies.push_back(depId);
                    const uint8_t depFlag = (dep.HasMember("flags") && dep["flags"].IsUint()) ? static_cast<uint8_t>(dep["flags"].GetUint()) : 0u;
                    rec.dependencyFlags.push_back(depFlag);
                }
            }
            entry.products.push_back(std::move(rec));
        }

        if (doc.HasMember("generatedManifest") && doc["generatedManifest"].IsObject()) {
            entry.hasGeneratedManifest = true;
            const auto &gm             = doc["generatedManifest"];
            if (gm.HasMember("records") && gm["records"].IsArray()) {
                for (const auto &r : gm["records"].GetArray()) {
                    if (!r.IsObject() || !r.HasMember("key") || !r["key"].IsString() || !r.HasMember("uuid") || !r["uuid"].IsString() ||
                        !r.HasMember("type") || !r["type"].IsString()) {
                        return false;
                    }
                    GeneratedAssetRecord rec;
                    rec.owner  = entry.sourceUuid;
                    rec.key    = r["key"].GetString();
                    rec.uuid   = Uuid::CreateFromString(r["uuid"].GetString());
                    rec.type   = r["type"].GetString();
                    rec.active = !r.HasMember("active") || !r["active"].IsBool() || r["active"].GetBool();
                    if (!rec.uuid || rec.key.empty() || rec.type.empty()) {
                        return false;
                    }
                    entry.generatedRecords.push_back(std::move(rec));
                }
            }
            if (gm.HasMember("defaults") && gm["defaults"].IsObject()) {
                for (const auto &kv : gm["defaults"].GetObject()) {
                    if (kv.value.IsString()) {
                        entry.generatedDefaults.emplace(kv.name.GetString(), kv.value.GetString());
                    }
                }
            }
        }

        outEntry = std::move(entry);
        return true;
    }

    bool AssetDdc::WriteManifestAtomic(const FilePath &manifestPath, const AssetDdcEntry &entry)
    {
        rapidjson::StringBuffer                    buffer;
        rapidjson::Writer<rapidjson::StringBuffer> writer(buffer);
        writer.StartObject();
        writer.Key("schema");
        writer.Uint(SCHEMA_VERSION);
        writer.Key("cookKey");
        writer.String(entry.cookKey.c_str(), static_cast<rapidjson::SizeType>(entry.cookKey.size()));
        writer.Key("sourceUuid");
        const std::string srcId = entry.sourceUuid.ToString();
        writer.String(srcId.c_str(), static_cast<rapidjson::SizeType>(srcId.size()));

        writer.Key("products");
        writer.StartArray();
        for (const auto &p : entry.products) {
            writer.StartObject();
            const std::string pid = p.uuid.ToString();
            writer.Key("uuid");
            writer.String(pid.c_str(), static_cast<rapidjson::SizeType>(pid.size()));
            writer.Key("type");
            writer.String(p.type.c_str(), static_cast<rapidjson::SizeType>(p.type.size()));
            writer.Key("logicalPath");
            writer.String(p.logicalPath.c_str(), static_cast<rapidjson::SizeType>(p.logicalPath.size()));
            writer.Key("flags");
            writer.Uint(p.flags);
            writer.Key("headerSize");
            writer.Uint64(p.headerSize);
            writer.Key("bulkSize");
            writer.Uint64(p.bulkSize);
            writer.Key("headerChecksum");
            writer.Uint64(p.headerChecksum);
            writer.Key("bulkChecksum");
            writer.Uint64(p.bulkChecksum);
            writer.Key("dependencies");
            writer.StartArray();
            for (size_t i = 0; i < p.dependencies.size(); ++i) {
                writer.StartObject();
                const std::string depId = p.dependencies[i].ToString();
                writer.Key("uuid");
                writer.String(depId.c_str(), static_cast<rapidjson::SizeType>(depId.size()));
                writer.Key("flags");
                writer.Uint(i < p.dependencyFlags.size() ? p.dependencyFlags[i] : 0u);
                writer.EndObject();
            }
            writer.EndArray();
            writer.EndObject();
        }
        writer.EndArray();

        if (entry.hasGeneratedManifest) {
            writer.Key("generatedManifest");
            writer.StartObject();
            writer.Key("records");
            writer.StartArray();
            for (const auto &rec : entry.generatedRecords) {
                writer.StartObject();
                writer.Key("key");
                writer.String(rec.key.c_str(), static_cast<rapidjson::SizeType>(rec.key.size()));
                const std::string rid = rec.uuid.ToString();
                writer.Key("uuid");
                writer.String(rid.c_str(), static_cast<rapidjson::SizeType>(rid.size()));
                writer.Key("type");
                writer.String(rec.type.c_str(), static_cast<rapidjson::SizeType>(rec.type.size()));
                writer.Key("active");
                writer.Bool(rec.active);
                writer.EndObject();
            }
            writer.EndArray();
            writer.Key("defaults");
            writer.StartObject();
            for (const auto &[k, v] : entry.generatedDefaults) {
                writer.Key(k.c_str(), static_cast<rapidjson::SizeType>(k.size()));
                writer.String(v.c_str(), static_cast<rapidjson::SizeType>(v.size()));
            }
            writer.EndObject();
            writer.EndObject();
        }
        writer.EndObject();

        const auto bytes = std::span<const uint8_t>(reinterpret_cast<const uint8_t *>(buffer.GetString()), buffer.GetSize());
        return WriteBytesAtomicPath(std::filesystem::path(manifestPath.GetStr()), bytes);
    }

    bool AssetDdc::ValidateEntryBlobs(const FilePath &entryDir, const AssetDdcEntry &entry, bool verifyBulk)
    {
        if (entry.products.empty()) {
            return false;
        }
        for (const auto &product : entry.products) {
            if (!VerifyBlobFast(BlobFilePath(entryDir, product.uuid), product, verifyBulk)) {
                return false;
            }
        }
        return true;
    }

    void AssetDdc::TouchIfStale(const FilePath &manifestPath)
    {
        std::error_code             ec;
        const std::filesystem::path p     = ToNativeFsPath(std::filesystem::path(manifestPath.GetStr()));
        const auto                  mtime = std::filesystem::last_write_time(p, ec);
        if (ec) {
            return;
        }
        const auto now = std::filesystem::file_time_type::clock::now();
        if (now > mtime && (now - mtime) > std::chrono::hours(1)) {
            std::filesystem::last_write_time(p, now, ec);
        }
    }

    bool AssetDdc::PromoteMirrorEntry(const FilePath &mirrorEntryDir, const AssetDdcEntry &entry)
    {
        const auto cfg = GetConfig();
        if (cfg.rootDir.GetStr().empty()) {
            return false;
        }
        std::unordered_map<Uuid, std::vector<uint8_t>> blobs;
        for (const auto &product : entry.products) {
            std::vector<uint8_t> bytes;
            if (!ReadFileBytes(BlobFilePath(mirrorEntryDir, product.uuid), bytes)) {
                return false;
            }
            blobs.emplace(product.uuid, std::move(bytes));
        }
        return Store(entry, blobs);
    }

    void AssetDdc::RecoverCorruptEntry(std::string_view cookKey)
    {
        const auto cfg = GetConfig();
        if (!cfg.enabled || cfg.rootDir.GetStr().empty() || !IsValidCookKey(cookKey)) {
            return;
        }
        const FilePath              localDir     = EntryDirPath(cfg.rootDir, cookKey);
        const std::filesystem::path localDirLong = ToNativeFsPath(std::filesystem::path(localDir.GetStr()));
        std::error_code             ec;
        if (std::filesystem::exists(localDirLong, ec) && !ec) {
            std::filesystem::remove_all(localDirLong, ec);
            statRecoveries.fetch_add(1, std::memory_order_relaxed);
            LOG_W(TAG, "Recovered corrupt DDC entry %.*s", static_cast<int>(cookKey.size()), cookKey.data());
        }
    }

    bool AssetDdc::TryLookup(std::string_view cookKey, AssetDdcEntry &outEntry, bool verifyBulk)
    {
        const auto cfg = GetConfig();
        if (!cfg.enabled || cfg.rootDir.GetStr().empty() || !IsValidCookKey(cookKey)) {
            statMisses.fetch_add(1, std::memory_order_relaxed);
            return false;
        }

        const FilePath              localDir      = EntryDirPath(cfg.rootDir, cookKey);
        const FilePath              localManifest = localDir / FilePath("manifest.json");
        const std::filesystem::path localDirLong  = ToNativeFsPath(std::filesystem::path(localDir.GetStr()));
        std::error_code             ec;
        if (std::filesystem::is_directory(localDirLong, ec) && !ec) {
            AssetDdcEntry candidate;
            if (ReadManifest(localManifest, candidate) && candidate.cookKey == cookKey && ValidateEntryBlobs(localDir, candidate, verifyBulk)) {
                TouchIfStale(localManifest);
                outEntry = std::move(candidate);
                statHits.fetch_add(1, std::memory_order_relaxed);
                return true;
            }
            // Corrupt published local entry: self-heal by deleting it and treating as a miss.
            std::filesystem::remove_all(localDirLong, ec);
            statRecoveries.fetch_add(1, std::memory_order_relaxed);
            LOG_W(TAG, "Recovered corrupt DDC entry %.*s", static_cast<int>(cookKey.size()), cookKey.data());
        }

        for (const auto &mirrorRoot : cfg.readOnlyMirrors) {
            if (mirrorRoot.GetStr().empty()) {
                continue;
            }
            const FilePath mirrorDir      = EntryDirPath(mirrorRoot, cookKey);
            const FilePath mirrorManifest = mirrorDir / FilePath("manifest.json");
            AssetDdcEntry  candidate;
            if (ReadManifest(mirrorManifest, candidate) && candidate.cookKey == cookKey && ValidateEntryBlobs(mirrorDir, candidate, true)) {
                if (PromoteMirrorEntry(mirrorDir, candidate)) {
                    outEntry = std::move(candidate);
                    statHits.fetch_add(1, std::memory_order_relaxed);
                    statMirrorHits.fetch_add(1, std::memory_order_relaxed);
                    return true;
                }
            }
        }

        statMisses.fetch_add(1, std::memory_order_relaxed);
        return false;
    }

    bool AssetDdc::Store(const AssetDdcEntry &entry, const std::unordered_map<Uuid, std::vector<uint8_t>> &productBlobs)
    {
        const auto cfg = GetConfig();
        if (!cfg.enabled || cfg.rootDir.GetStr().empty() || !IsValidCookKey(entry.cookKey) || entry.products.empty()) {
            return false;
        }
        const FilePath              localDir     = EntryDirPath(cfg.rootDir, entry.cookKey);
        const std::filesystem::path rawLocalDir  = std::filesystem::path(localDir.GetStr());
        const std::filesystem::path localDirLong = ToNativeFsPath(rawLocalDir);
        const std::filesystem::path rawStageDir  = rawLocalDir.parent_path() / (entry.cookKey + "." + asset_io::ShortTempToken() + ".tmp");
        const std::filesystem::path stageDirLong = ToNativeFsPath(rawStageDir);
        const FilePath              stageDirPath(rawStageDir);

        std::error_code ec;
        std::filesystem::create_directories(stageDirLong, ec);
        if (ec) {
            return false;
        }

        const auto cleanupStage = [&stageDirLong]() {
            std::error_code rmEc;
            std::filesystem::remove_all(stageDirLong, rmEc);
        };

        for (const auto &product : entry.products) {
            const auto blobIt = productBlobs.find(product.uuid);
            if (blobIt == productBlobs.end() || blobIt->second.empty()) {
                cleanupStage();
                return false;
            }
            if (!WriteBytesAtomicPath(BlobFilePath(stageDirPath, product.uuid), blobIt->second)) {
                cleanupStage();
                LOG_W(TAG, "Failed to store DDC blob for key %s product %s", entry.cookKey.c_str(), product.uuid.ToString().c_str());
                return false;
            }
        }
        if (!WriteManifestAtomic(stageDirPath / FilePath("manifest.json"), entry)) {
            cleanupStage();
            LOG_W(TAG, "Failed to store DDC manifest for key %s", entry.cookKey.c_str());
            return false;
        }

        const auto hasValidPublished = [&]() {
            AssetDdcEntry existing;
            return ReadManifest(localDir / FilePath("manifest.json"), existing) && existing.cookKey == entry.cookKey &&
                   ValidateEntryBlobs(localDir, existing);
        };

        // Publish staged directory atomically so concurrent TryLookup never sees a half-written entry.
        ec.clear();
        std::filesystem::rename(stageDirLong, localDirLong, ec);
        if (ec) {
            if (hasValidPublished()) {
                cleanupStage();
                statStores.fetch_add(1, std::memory_order_relaxed);
                return true;
            }
            std::error_code rmEc;
            std::filesystem::remove_all(localDirLong, rmEc);
            ec.clear();
            std::filesystem::rename(stageDirLong, localDirLong, ec);
            if (ec) {
                cleanupStage();
                if (hasValidPublished()) {
                    statStores.fetch_add(1, std::memory_order_relaxed);
                    return true;
                }
                LOG_W(TAG, "Failed to publish staged DDC directory for key %s", entry.cookKey.c_str());
                return false;
            }
        }
        statStores.fetch_add(1, std::memory_order_relaxed);
        return true;
    }

    bool AssetDdc::IsProductMaterialized(std::string_view             cookKey,
                                         const AssetDdcProductRecord &record,
                                         const FileSystemPtr         &destBundleFs,
                                         const FilePath              &destRelPath) const
    {
        if (!destBundleFs || !IsValidCookKey(cookKey)) {
            return false;
        }
        const auto cfg = GetConfig();
        if (!cfg.rootDir.GetStr().empty()) {
            const FilePath              entryDir   = EntryDirPath(cfg.rootDir, cookKey);
            const std::filesystem::path srcBlobRaw = BlobFilePath(entryDir, record.uuid);
            const std::filesystem::path srcBlob    = ToNativeFsPath(srcBlobRaw);
            const FilePath              destRoot   = destBundleFs->GetPath();
            std::error_code             ec;
            if (!destRoot.GetStr().empty() && std::filesystem::is_regular_file(srcBlob, ec) && !ec) {
                const std::filesystem::path destPath = ToNativeFsPath(std::filesystem::path(destRoot.GetStr()) / destRelPath.GetStr());
                std::error_code             eqEc;
                if (std::filesystem::equivalent(srcBlob, destPath, eqEc) && !eqEc) {
                    return FileMatchesProductRecord(FilePtr(new NativeFile(FilePath(srcBlobRaw))), record, false);
                }
            }
        }
        return DestinationMatchesRecord(destBundleFs, destRelPath, record);
    }

    bool AssetDdc::MaterializeProduct(std::string_view             cookKey,
                                      const AssetDdcProductRecord &record,
                                      const FileSystemPtr         &destBundleFs,
                                      const FilePath              &destRelPath,
                                      bool                        *outChanged) const
    {
        if (outChanged != nullptr) {
            *outChanged = false;
        }
        if (!destBundleFs || destBundleFs->IsReadOnly() || !IsValidCookKey(cookKey)) {
            return false;
        }
        const auto cfg = GetConfig();
        if (cfg.rootDir.GetStr().empty()) {
            return false;
        }
        const FilePath              entryDir   = EntryDirPath(cfg.rootDir, cookKey);
        const std::filesystem::path srcBlobRaw = BlobFilePath(entryDir, record.uuid);
        const std::filesystem::path srcBlob    = ToNativeFsPath(srcBlobRaw);
        std::error_code             ec;
        if (!std::filesystem::is_regular_file(srcBlob, ec) || ec) {
            return false;
        }

        const FilePath destRoot = destBundleFs->GetPath();
        if (!destRoot.GetStr().empty()) {
            const std::filesystem::path destPath = ToNativeFsPath(std::filesystem::path(destRoot.GetStr()) / destRelPath.GetStr());
            std::error_code             eqEc;
            if (std::filesystem::equivalent(srcBlob, destPath, eqEc) && !eqEc) {
                return FileMatchesProductRecord(FilePtr(new NativeFile(FilePath(srcBlobRaw))), record, false);
            }
        }
        if (DestinationMatchesRecord(destBundleFs, destRelPath, record)) {
            return true;
        }

        // Link first, verify the pinned link once, then rename atomically to eliminate verify-to-link TOCTOU.
        if (!destRoot.GetStr().empty()) {
            const std::filesystem::path rawDest    = std::filesystem::path(destRoot.GetStr()) / destRelPath.GetStr();
            const std::filesystem::path rawTmpLink = rawDest.parent_path() / (rawDest.filename().string() + "." + asset_io::ShortTempToken() + ".tmp");
            const std::filesystem::path tmpLink    = ToNativeFsPath(rawTmpLink);
            const std::filesystem::path destParent = rawDest.parent_path();
            std::filesystem::create_directories(ToNativeFsPath(destParent), ec);
            if (!ec) {
                std::filesystem::create_hard_link(srcBlob, tmpLink, ec);
                if (!ec) {
                    if (!FileMatchesProductRecord(FilePtr(new NativeFile(FilePath(rawTmpLink))), record, true)) {
                        std::error_code rmEc;
                        std::filesystem::remove(tmpLink, rmEc);
                        return false;
                    }
                    NativeFileSystem destParentFs{FilePath(destParent)};
                    if (destParentFs.ReplaceFileAtomic(FilePath(rawTmpLink.filename()), FilePath(rawDest.filename()))) {
                        if (outChanged != nullptr) {
                            *outChanged = true;
                        }
                        return true;
                    }
                    std::error_code rmEc;
                    std::filesystem::remove(tmpLink, rmEc);
                }
            }
        }

        // Cross-device or virtual FS fallback: read once into memory, verify once, and commit atomically.
        std::vector<uint8_t> bytes;
        if (!ReadFileBytes(srcBlobRaw, bytes) || bytes.empty()) {
            return false;
        }
        const FilePtr memFile = BuildInputFile::FromBytes(srcBlobRaw.string(), bytes);
        if (!memFile || !FileMatchesProductRecord(memFile, record, true)) {
            return false;
        }
        if (!asset_io::SaveBytesAtomic(destBundleFs, destRelPath, bytes)) {
            return false;
        }
        if (outChanged != nullptr) {
            *outChanged = true;
        }
        return true;
    }

    uint32_t AssetDdc::PruneIfNeeded()
    {
        const auto cfg = GetConfig();
        if (!cfg.enabled || cfg.rootDir.GetStr().empty()) {
            return 0;
        }
        const std::filesystem::path v1Root = ToNativeFsPath(std::filesystem::path(cfg.rootDir.GetStr()) / "v1");
        std::error_code             ec;
        if (!std::filesystem::is_directory(v1Root, ec)) {
            return 0;
        }

        const auto now            = std::filesystem::file_time_type::clock::now();
        const auto staleThreshold = std::chrono::seconds(cfg.staleTempSeconds);
        const auto isStaleTemp    = [&](const std::filesystem::path &p, bool isDir) -> bool {
            if (cfg.staleTempSeconds == 0) {
                return true;
            }
            std::filesystem::file_time_type newest;
            if (!ComputeNewestTempMtime(p, isDir, newest)) {
                return false;
            }
            return now >= newest && (now - newest) >= staleThreshold;
        };

        struct DiskEntry {
            std::filesystem::path           dir;
            uint64_t                        bytes = 0;
            std::filesystem::file_time_type mtime;
        };
        std::vector<DiskEntry> entries;
        uint64_t               totalBytes  = 0;
        uint32_t               prunedTemps = 0;

        const auto tryPruneStaleTemp = [&](const std::filesystem::path &p, bool isDir) {
            if (!isStaleTemp(p, isDir)) {
                return;
            }
            std::error_code rmEc;
            if (isDir) {
                std::filesystem::remove_all(p, rmEc);
            } else {
                std::filesystem::remove(p, rmEc);
            }
            if (!rmEc) {
                ++prunedTemps;
            }
        };

        std::error_code shardIterEc;
        for (std::filesystem::directory_iterator shardIt(v1Root, shardIterEc), shardEnd; !shardIterEc && shardIt != shardEnd;
             shardIt.increment(shardIterEc)) {
            std::error_code innerEc;
            const bool      shardIsDir = shardIt->is_directory(innerEc) && !innerEc;
            const auto      shardName  = shardIt->path().filename().string();
            if (shardName.ends_with(".tmp")) {
                tryPruneStaleTemp(shardIt->path(), shardIsDir);
                continue;
            }
            if (!shardIsDir) {
                continue;
            }
            std::error_code keyIterEc;
            for (std::filesystem::directory_iterator keyIt(shardIt->path(), keyIterEc), keyEnd; !keyIterEc && keyIt != keyEnd;
                 keyIt.increment(keyIterEc)) {
                std::error_code keyEc;
                const bool      keyIsDir = keyIt->is_directory(keyEc) && !keyEc;
                const auto      keyName  = keyIt->path().filename().string();
                if (keyName.ends_with(".tmp")) {
                    tryPruneStaleTemp(keyIt->path(), keyIsDir);
                    continue;
                }
                if (!keyIsDir) {
                    continue;
                }
                uint64_t                        entryBytes = 0;
                std::error_code                 timeEc;
                std::filesystem::file_time_type entryTime = std::filesystem::last_write_time(keyIt->path(), timeEc);
                const auto                      manifest  = keyIt->path() / "manifest.json";
                std::error_code                 manifestEc;
                if (std::filesystem::is_regular_file(manifest, manifestEc) && !manifestEc) {
                    entryTime = std::filesystem::last_write_time(manifest, timeEc);
                }
                std::error_code fileIterEc;
                for (std::filesystem::directory_iterator fileIt(keyIt->path(), fileIterEc), fileEnd; !fileIterEc && fileIt != fileEnd;
                     fileIt.increment(fileIterEc)) {
                    std::error_code fileEc;
                    if (fileIt->is_regular_file(fileEc) && !fileEc) {
                        const auto size = fileIt->file_size(fileEc);
                        if (!fileEc) {
                            entryBytes += size;
                        }
                    }
                }
                totalBytes += entryBytes;
                entries.push_back({keyIt->path(), entryBytes, entryTime});
            }
        }

        if (cfg.maxDiskBytes == 0 || totalBytes <= cfg.maxDiskBytes) {
            return prunedTemps;
        }

        const uint64_t targetBytes = (cfg.maxDiskBytes * 80ULL) / 100ULL;
        const auto     grace       = std::chrono::seconds(cfg.minAgeSeconds);

        std::sort(entries.begin(), entries.end(), [](const DiskEntry &a, const DiskEntry &b) { return a.mtime < b.mtime; });

        uint32_t evicted = 0;
        for (const auto &entry : entries) {
            if (totalBytes <= targetBytes) {
                break;
            }
            if (now > entry.mtime && (now - entry.mtime) < grace) {
                continue;
            }
            std::filesystem::remove_all(entry.dir, ec);
            if (!ec) {
                totalBytes = totalBytes > entry.bytes ? totalBytes - entry.bytes : 0;
                ++evicted;
            }
        }
        if (evicted > 0) {
            statEvictions.fetch_add(evicted, std::memory_order_relaxed);
        }
        return prunedTemps + evicted;
    }

    AssetDdcStats AssetDdc::GetStats() const
    {
        return {
            statHits.load(std::memory_order_relaxed),
            statMirrorHits.load(std::memory_order_relaxed),
            statMisses.load(std::memory_order_relaxed),
            statStores.load(std::memory_order_relaxed),
            statRecoveries.load(std::memory_order_relaxed),
            statEvictions.load(std::memory_order_relaxed),
        };
    }

    void AssetDdc::ResetStats()
    {
        statHits.store(0, std::memory_order_relaxed);
        statMirrorHits.store(0, std::memory_order_relaxed);
        statMisses.store(0, std::memory_order_relaxed);
        statStores.store(0, std::memory_order_relaxed);
        statRecoveries.store(0, std::memory_order_relaxed);
        statEvictions.store(0, std::memory_order_relaxed);
    }

} // namespace sky
