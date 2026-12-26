// Blind tests for batch atomicity, SourceSnapshot Stale, SCAT v2, CookEngine, AssetDdc,
// CookSettingsCodec, workspace lock boundaries, and ProjectDescriptor lossless round-trip.

#include <core/file/BinaryCodec.h>
#include <core/file/FileSystem.h>
#include <core/thread/ThreadDispatcher.h>
#include <core/util/Uuid.h>

#include <framework/asset/Asset.h>
#include <framework/asset/AssetBuilder.h>
#include <framework/asset/AssetBuilderManager.h>
#include <framework/asset/AssetCatalog.h>
#include <framework/asset/AssetDataBase.h>
#include <framework/asset/AssetDdc.h>
#include <framework/asset/AssetEvent.h>
#include <framework/asset/AssetExecutor.h>
#include <framework/asset/AssetIndexFile.h>
#include <framework/asset/AssetManager.h>
#include <framework/asset/AssetProduct.h>
#include <framework/asset/AssetProductBundle.h>
#include <framework/asset/CookConfig.h>
#include <framework/asset/CookEngine.h>
#include <framework/asset/CookSettingsCodec.h>
#include <framework/asset/ISourceCatalog.h>
#include <framework/asset/JsonLines.h>
#include <framework/asset/ProductCodec.h>
#include <framework/asset/SourceGroup.h>
#include <framework/asset/SourceSnapshot.h>
#include <framework/compression/Compressor.h>
#include <framework/project/ProjectDescriptor.h>
#include <framework/serialization/BinaryArchive.h>
#include <framework/serialization/SerializationContext.h>

#include <rapidjson/document.h>

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <barrier>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

using namespace sky;

namespace {

    struct ScopedTempDir {
        std::filesystem::path root;

        explicit ScopedTempDir(std::string_view prefix)
        {
            std::error_code ec;
            const auto      base = std::filesystem::temp_directory_path(ec);
            EXPECT_FALSE(ec);
            root = base / (std::string(prefix) + "-" + Uuid::Create().ToString());
            std::filesystem::create_directories(ToNativeFsPath(root), ec);
            EXPECT_FALSE(ec);
        }

        ~ScopedTempDir()
        {
            AssetExecutor::Get()->WaitForAll();
            if (root.empty()) {
                return;
            }
            std::error_code ec;
            std::filesystem::remove_all(ToNativeFsPath(root), ec);
            EXPECT_FALSE(ec);
        }
    };

    bool WriteTextFile(const std::filesystem::path &path, std::string_view text)
    {
        std::error_code ec;
        std::filesystem::create_directories(ToNativeFsPath(path.parent_path()), ec);
        if (ec) {
            return false;
        }
        std::ofstream out(ToNativeFsPath(path), std::ios::binary | std::ios::trunc);
        if (!out.is_open()) {
            return false;
        }
        out.write(text.data(), static_cast<std::streamsize>(text.size()));
        return static_cast<bool>(out);
    }

    bool WriteRawBytes(const std::filesystem::path &path, std::span<const uint8_t> bytes)
    {
        std::error_code ec;
        std::filesystem::create_directories(ToNativeFsPath(path.parent_path()), ec);
        if (ec) {
            return false;
        }
        std::ofstream out(ToNativeFsPath(path), std::ios::binary | std::ios::trunc);
        if (!out.is_open()) {
            return false;
        }
        if (!bytes.empty()) {
            out.write(reinterpret_cast<const char *>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
        }
        return static_cast<bool>(out);
    }

    bool ReadRawBytes(const std::filesystem::path &path, std::vector<uint8_t> &out)
    {
        std::ifstream in(ToNativeFsPath(path), std::ios::binary | std::ios::ate);
        if (!in.is_open()) {
            return false;
        }
        const auto pos = in.tellg();
        if (pos < 0) {
            return false;
        }
        out.resize(static_cast<size_t>(pos));
        in.seekg(0, std::ios::beg);
        if (!out.empty()) {
            in.read(reinterpret_cast<char *>(out.data()), static_cast<std::streamsize>(out.size()));
        }
        return static_cast<bool>(in);
    }

    bool ReadTextFile(const std::filesystem::path &path, std::string &out)
    {
        std::vector<uint8_t> bytes;
        if (!ReadRawBytes(path, bytes)) {
            return false;
        }
        out.assign(reinterpret_cast<const char *>(bytes.data()), bytes.size());
        return true;
    }

    bool FlipByteInFile(const std::filesystem::path &path, size_t offset)
    {
        std::vector<uint8_t> bytes;
        if (!ReadRawBytes(path, bytes) || offset >= bytes.size()) {
            return false;
        }
        bytes[offset] ^= 0x5Au;
        return WriteRawBytes(path, bytes);
    }

    bool HasAnySkyOrLockUnder(const std::filesystem::path &dir)
    {
        std::error_code ec;
        if (!std::filesystem::exists(ToNativeFsPath(dir), ec) || ec) {
            return false;
        }
        for (const auto &entry : std::filesystem::recursive_directory_iterator(ToNativeFsPath(dir), ec)) {
            if (ec) {
                return true;
            }
            const auto name = entry.path().filename().string();
            if (name == ".sky" || name.ends_with(".lock")) {
                return true;
            }
        }
        return false;
    }

    bool HasAnyRegularFileUnder(const std::filesystem::path &dir)
    {
        std::error_code ec;
        if (!std::filesystem::exists(ToNativeFsPath(dir), ec) || ec) {
            return false;
        }
        for (const auto &entry : std::filesystem::recursive_directory_iterator(ToNativeFsPath(dir), ec)) {
            if (!ec && entry.is_regular_file()) {
                return true;
            }
        }
        return false;
    }

    bool HasAnyFileWithSuffixUnder(const std::filesystem::path &dir, std::string_view suffix)
    {
        std::error_code ec;
        if (!std::filesystem::exists(ToNativeFsPath(dir), ec) || ec) {
            return false;
        }
        for (const auto &entry : std::filesystem::recursive_directory_iterator(ToNativeFsPath(dir), ec)) {
            if (!ec && entry.is_regular_file() && entry.path().filename().string().ends_with(suffix)) {
                return true;
            }
        }
        return false;
    }

    AssetDdcConfig MakeDdcConfig(const std::filesystem::path             &rootDir,
                                 const std::vector<std::filesystem::path> &mirrors          = {},
                                 uint64_t                                  maxDiskBytes     = 64ULL * 1024ULL * 1024ULL,
                                 uint32_t                                  minAgeSeconds    = 60u,
                                 uint32_t                                  staleTempSeconds = 600u)
    {
        AssetDdcConfig cfg;
        cfg.rootDir = FilePath(rootDir);
        for (const auto &m : mirrors) {
            cfg.readOnlyMirrors.emplace_back(m);
        }
        cfg.maxDiskBytes     = maxDiskBytes;
        cfg.minAgeSeconds    = minAgeSeconds;
        cfg.staleTempSeconds = staleTempSeconds;
        cfg.enabled          = true;
        return cfg;
    }

    struct ScopedTypeUnregister {
        std::vector<Uuid> ids;

        ~ScopedTypeUnregister()
        {
            auto *ctx = SerializationContext::Get();
            for (auto it = ids.rbegin(); it != ids.rend(); ++it) {
                ctx->Unregister(*it);
            }
        }
    };

    struct HardeningDagAsset final : public AssetBase {
        std::string payload;

        const uint8_t *GetData() const override
        {
            return reinterpret_cast<const uint8_t *>(payload.data());
        }
    };

    class HardeningDagHandler final : public AssetHandlerBase {
    public:
        AssetPtr CreateAsset() override
        {
            return std::make_shared<HardeningDagAsset>();
        }

        bool SaveChecked(OStreamArchive &archive, const AssetPtr &asset) override
        {
            const auto &text = std::static_pointer_cast<HardeningDagAsset>(asset)->payload;
            const auto  len  = static_cast<uint32_t>(text.size());
            return archive.Save(len) && (len == 0u || archive.SaveRaw(text.data(), len));
        }

        bool Load(IStreamArchive &archive, const AssetPtr &asset) override
        {
            uint32_t len = 0u;
            if (!archive.Load(len) || len > 4u * 1024u * 1024u) {
                return false;
            }
            std::string text(len, '\0');
            if (len > 0u && !archive.LoadRaw(text.data(), len)) {
                return false;
            }
            std::static_pointer_cast<HardeningDagAsset>(asset)->payload = std::move(text);
            return true;
        }
    };

    struct TxnTestAsset final : public AssetBase {
        uint32_t       value = 0u;
        const uint8_t *GetData() const override
        {
            return reinterpret_cast<const uint8_t *>(&value);
        }
    };

    class TxnTestHandler final : public AssetHandlerBase {
    public:
        AssetPtr CreateAsset() override
        {
            return std::make_shared<TxnTestAsset>();
        }
        bool Load(IStreamArchive &archive, const AssetPtr &asset) override
        {
            return archive.Load(std::static_pointer_cast<TxnTestAsset>(asset)->value);
        }
        bool SaveChecked(OStreamArchive &archive, const AssetPtr &asset) override
        {
            return archive.Save(std::static_pointer_cast<TxnTestAsset>(asset)->value);
        }
    };

    class TxnSourceCatalogStub final : public ISourceCatalog {
    public:
        std::unordered_map<Uuid, std::string> paths;
        std::unordered_map<std::string, Uuid> byPath;

        void Add(const Uuid &id, std::string path)
        {
            byPath[path] = id;
            paths[id]    = std::move(path);
        }
        bool ResolvePath(const std::string &path, Uuid &out) const override
        {
            const auto it = byPath.find(path);
            if (it == byPath.end()) {
                return false;
            }
            out = it->second;
            return true;
        }
        bool Exists(const Uuid &id) const override
        {
            return paths.contains(id);
        }
        bool GetType(const Uuid &id, std::string &out) const override
        {
            if (!paths.contains(id)) {
                return false;
            }
            out = "TxnTestAsset";
            return true;
        }
        bool GetTarget(const Uuid &, std::string &out) const override
        {
            out = "test";
            return true;
        }
        bool GetSourcePath(const Uuid &id, std::string &out) const override
        {
            const auto it = paths.find(id);
            if (it == paths.end()) {
                return false;
            }
            out = it->second;
            return true;
        }
    };

    // Fault-injecting filesystem for P0-1 batch replace, backup-restore, remove, and catalog failures.
    class BatchTxnFaultFs final : public NativeFileSystem {
    public:
        explicit BatchTxnFaultFs(const FilePath &root) : NativeFileSystem(root)
        {
        }

        std::string failReplaceTargetGeneric;
        bool        failBackupRestore    = false;
        bool        failCatalogReplace   = false;
        std::string failRemoveTargetGeneric;

        void ResetFaults()
        {
            failReplaceTargetGeneric.clear();
            failBackupRestore  = false;
            failCatalogReplace = false;
            failRemoveTargetGeneric.clear();
        }

        FileOperationStatus ReplaceFileAtomic(const FilePath &from, const FilePath &to) const override
        {
            const auto fromStr = std::filesystem::path(from.GetStr()).generic_string();
            const auto toStr   = std::filesystem::path(to.GetStr()).generic_string();
            if (failBackupRestore && fromStr.ends_with(".bak")) {
                return {FileOperationError::IOError, "injected backup restore failure"};
            }
            if (failCatalogReplace && to.FileName() == ASSET_CATALOG_FILENAME) {
                return {FileOperationError::IOError, "injected catalog replace failure"};
            }
            if (!failReplaceTargetGeneric.empty() && toStr == failReplaceTargetGeneric) {
                return {FileOperationError::IOError, "injected target replace failure"};
            }
            return NativeFileSystem::ReplaceFileAtomic(from, to);
        }

        FileOperationStatus RemoveFile(const FilePath &path) const override
        {
            const auto pathStr = std::filesystem::path(path.GetStr()).generic_string();
            if (!failRemoveTargetGeneric.empty() && pathStr == failRemoveTargetGeneric) {
                return {FileOperationError::IOError, "injected remove failure"};
            }
            return NativeFileSystem::RemoveFile(path);
        }
    };

    bool ReadCookedDagPayload(AssetManager &assets, const Uuid &uuid, const std::string &target, std::string &outText)
    {
        AssetProductInspection insp;
        if (!assets.InspectProduct(uuid, target, insp) || !insp.payload) {
            return false;
        }
        uint32_t len = 0u;
        if (!insp.payload->Load(len) || len > 4u * 1024u * 1024u) {
            return false;
        }
        outText.assign(len, '\0');
        return len == 0u || insp.payload->LoadRaw(outText.data(), len);
    }

    // Portable DAG builder reading upstream cooked payloads via InspectProduct so stale outputs are observable.
    class HardeningDagBuilder final : public AssetBuilder {
    public:
        HardeningDagBuilder(AssetDataBase &dbRef, AssetManager &amRef) : db(dbRef), am(amRef)
        {
        }

        mutable std::mutex                             stateMutex;
        std::unordered_map<Uuid, uint32_t>             buildCounts;
        std::unordered_set<Uuid>                       failUuids;
        mutable std::atomic<uint32_t>                  gatherCalls{0u};
        std::function<void(const SourceReadView &)>    onGatherInputs;

        uint32_t GetBuildCount(const Uuid &id) const
        {
            std::lock_guard<std::mutex> lock(stateMutex);
            const auto                  it = buildCounts.find(id);
            return it != buildCounts.end() ? it->second : 0u;
        }

        void ResetBuildCounts()
        {
            std::lock_guard<std::mutex> lock(stateMutex);
            buildCounts.clear();
            gatherCalls.store(0u, std::memory_order_release);
        }

        void SetFailUuid(const Uuid &id, bool shouldFail)
        {
            std::lock_guard<std::mutex> lock(stateMutex);
            if (shouldFail) {
                failUuids.insert(id);
            } else {
                failUuids.erase(id);
            }
        }

        const std::vector<std::string> &GetExtensions() const override
        {
            static const std::vector<std::string> exts{".hdag"};
            return exts;
        }

        std::string_view QueryType(const std::string &) const override
        {
            return "HardeningDagAsset";
        }

        bool IsPlatformDependent() const override
        {
            return false;
        }

        ProductStatus GatherBuildInputs(const SourceReadView &view, BuildInputManifest &out) const override
        {
            gatherCalls.fetch_add(1u, std::memory_order_acq_rel);
            if (onGatherInputs) {
                onGatherInputs(view);
            }
            std::string text;
            if (!view.primaryFile || !view.primaryFile->ReadString(text)) {
                return {ProductError::IOError, "failed to read primary source"};
            }
            size_t pos = 0u;
            while (pos < text.size()) {
                const size_t end  = text.find('\n', pos);
                auto         line = text.substr(pos, end == std::string::npos ? std::string::npos : end - pos);
                if (!line.empty() && line.back() == '\r') {
                    line.pop_back();
                }
                if (line.starts_with("dep:")) {
                    const auto depSrc = db.FindAsset(FilePath(line.substr(4u)));
                    if (depSrc) {
                        out.upstreamProducts.push_back(depSrc->uuid);
                    }
                } else if (line.starts_with("dep_uuid:")) {
                    out.upstreamProducts.push_back(Uuid::CreateFromString(line.substr(9u)));
                } else if (line.starts_with("usrc:")) {
                    const auto depSrc = db.FindAsset(FilePath(line.substr(5u)));
                    if (depSrc) {
                        out.upstreamSources.push_back(depSrc->uuid);
                    }
                } else if (line.starts_with("aux:")) {
                    out.auxiliaryFiles.emplace_back(line.substr(4u));
                }
                if (end == std::string::npos) {
                    break;
                }
                pos = end + 1u;
            }
            return {};
        }

        void Request(const AssetBuildRequest &request, AssetBuildResult &result) override
        {
            const Uuid uuid = request.assetInfo->uuid;
            bool       fail = false;
            {
                std::lock_guard<std::mutex> lock(stateMutex);
                buildCounts[uuid]++;
                fail = failUuids.count(uuid) > 0u;
            }
            if (fail) {
                result.retCode = AssetBuildRetCode::FAILED;
                result.error   = "injected builder failure";
                return;
            }

            std::string text;
            if (!request.file || !request.file->ReadString(text)) {
                result.retCode = AssetBuildRetCode::FAILED;
                result.error   = "failed to read request primary source";
                return;
            }

            auto asset = std::static_pointer_cast<HardeningDagAsset>(am.CreateBuildAsset(uuid, Name("HardeningDagAsset")));
            if (!asset) {
                result.retCode = AssetBuildRetCode::FAILED;
                result.error   = "handler missing";
                return;
            }

            std::string combined = "self=" + text;
            size_t      pos      = 0u;
            while (pos < text.size()) {
                const size_t end  = text.find('\n', pos);
                auto         line = text.substr(pos, end == std::string::npos ? std::string::npos : end - pos);
                if (!line.empty() && line.back() == '\r') {
                    line.pop_back();
                }
                if (line.starts_with("dep:")) {
                    const auto depSrc = db.FindAsset(FilePath(line.substr(4u)));
                    if (!depSrc) {
                        result.retCode = AssetBuildRetCode::FAILED;
                        result.error   = "missing upstream source";
                        return;
                    }
                    std::string depCooked;
                    if (!ReadCookedDagPayload(am, depSrc->uuid, request.target, depCooked)) {
                        result.retCode = AssetBuildRetCode::FAILED;
                        result.error   = "failed to read upstream cooked product";
                        return;
                    }
                    asset->AddDependencies(depSrc->uuid);
                    combined += "|upstream[" + depCooked + "]";
                }
                if (end == std::string::npos) {
                    break;
                }
                pos = end + 1u;
            }

            asset->payload = std::move(combined);
            if (const auto st = am.SaveAsset(asset, request.target, request.publication); !st) {
                result.retCode = AssetBuildRetCode::FAILED;
                result.error   = st.Describe();
                return;
            }
            result.retCode = AssetBuildRetCode::SUCCESS;
        }

    private:
        AssetDataBase &db;
        AssetManager  &am;
    };

    class CatalogFailReplaceFs final : public NativeFileSystem {
    public:
        explicit CatalogFailReplaceFs(const FilePath &root) : NativeFileSystem(root)
        {
        }

        bool failCatalogReplace = false;

        FileOperationStatus ReplaceFileAtomic(const FilePath &from, const FilePath &to) const override
        {
            if (failCatalogReplace && to.FileName() == ASSET_CATALOG_FILENAME) {
                return {FileOperationError::IOError, "injected catalog.bin replace failure"};
            }
            return NativeFileSystem::ReplaceFileAtomic(from, to);
        }
    };

    // File wrapper that triggers a one-shot callback right after reading bytes to simulate mid-capture mutation.
    class CallbackOnReadFile final : public IFile {
    public:
        CallbackOnReadFile(FilePtr innerFile, std::function<void()> onReadFn)
            : inner(std::move(innerFile)), onRead(std::move(onReadFn))
        {
        }

        bool GetSize(uint64_t &outSize) const override
        {
            return inner && inner->GetSize(outSize);
        }
        FileReadResult ReadRange(uint64_t offset, uint64_t size, uint8_t *out) const override
        {
            return inner ? inner->ReadRange(offset, size, out) : FileReadResult{FileReadError::IOError, 0u};
        }
        IStreamArchivePtr ReadAsArchive() override
        {
            return inner ? inner->ReadAsArchive() : nullptr;
        }
        OStreamArchivePtr WriteAsArchive() override
        {
            return inner ? inner->WriteAsArchive() : nullptr;
        }
        bool ReadBin(std::vector<uint8_t> &out) override
        {
            const bool ok = inner && inner->ReadBin(out);
            if (ok && onRead) {
                auto cb = std::move(onRead);
                cb();
            }
            return ok;
        }
        bool ReadString(std::string &out) override
        {
            const bool ok = inner && inner->ReadString(out);
            if (ok && onRead) {
                auto cb = std::move(onRead);
                cb();
            }
            return ok;
        }
        BinaryDataPtr ReadBin() override
        {
            auto data = inner ? inner->ReadBin() : nullptr;
            if (data && onRead) {
                auto cb = std::move(onRead);
                cb();
            }
            return data;
        }
        std::optional<uint64_t> AppendData(const char *data, uint64_t size) override
        {
            return inner ? inner->AppendData(data, size) : std::nullopt;
        }
        std::string GetPath() const override
        {
            return inner ? inner->GetPath() : std::string{};
        }

    private:
        FilePtr               inner;
        std::function<void()> onRead;
    };

    class MutatingOnReadFs final : public NativeFileSystem {
    public:
        explicit MutatingOnReadFs(const FilePath &root) : NativeFileSystem(root)
        {
        }

        std::string           targetRelGeneric;
        std::atomic<bool>     armed{false};
        std::function<void()> onTargetRead;

        FilePtr OpenFile(const FilePath &path) override
        {
            auto inner = NativeFileSystem::OpenFile(path);
            if (!inner) {
                return nullptr;
            }
            const auto norm = std::filesystem::path(path.GetStr()).generic_string();
            if (norm == targetRelGeneric && armed.exchange(false, std::memory_order_acq_rel) && onTargetRead) {
                return new CallbackOnReadFile(std::move(inner), onTargetRead);
            }
            return inner;
        }
    };

    struct CookTestHarness {
        ScopedTempDir         tmp;
        std::filesystem::path projectDir;
        std::filesystem::path assetsDir;
        std::filesystem::path cfgDir;
        NativeFileSystemPtr   workFs;
        NativeFileSystemPtr   sourceFs;
        NativeFileSystemPtr   outFs;
        AssetDataBase         db;
        AssetManager          assets;
        AssetBuilderManager   builders;
        HardeningDagBuilder  *dagBuilder = nullptr;

        explicit CookTestHarness(std::string_view prefix)
            : tmp(prefix), projectDir(tmp.root / "project"), assetsDir(projectDir / "assets"), cfgDir(projectDir / "configs")
        {
            std::error_code ec;
            std::filesystem::create_directories(assetsDir, ec);
            std::filesystem::create_directories(cfgDir, ec);
            EXPECT_FALSE(ec);

            EXPECT_TRUE(WriteTextFile(cfgDir / "cook_targets.jsonc", R"({
              "targets": {
                "windows": {},
                "android": {}
              }
            })"));

            workFs   = new NativeFileSystem(FilePath(projectDir));
            sourceFs = new NativeFileSystem(FilePath(assetsDir));
            outFs    = NativeFileSystem::Create(FilePath(projectDir / "Intermediate" / "cooked" / "windows"));

            db.SetLockFileSystem(workFs->CreateSubSystem(".sky/locks", true));
            db.SetWorkSpaceFs(sourceFs);

            assets.RegisterAssetHandler("HardeningDagAsset", new HardeningDagHandler());
            assets.SetSourceCatalog(&db);
            assets.MountOrReplaceProductBundle(outFs, "windows");

            dagBuilder = new HardeningDagBuilder(db, assets);
            builders.RegisterBuilder(dagBuilder);
            std::string err;
            EXPECT_TRUE(builders.SetWorkSpaceFs(workFs, &err)) << err;
            builders.SetActivePlatform("windows");
        }

        CookEngine MakeEngine()
        {
            return CookEngine(db, builders, assets, builders.GetAssetDdc());
        }

        CookSessionOptions MakeOptions() const
        {
            CookSessionOptions opts;
            opts.target     = "windows";
            opts.outputFs   = outFs;
            opts.emitEvents = false;
            return opts;
        }
    };

    bool MakeSprdBlobWithBulk(const Uuid              &uuid,
                              std::string_view         headerSeed,
                              std::span<const uint8_t> bulkBytes,
                              bool                     compressHeader,
                              std::vector<uint8_t>    &outBlob,
                              AssetProductInspection  &outInspect,
                              const FileSystemPtr     &scratchFs)
    {
        std::vector<uint8_t> headerPayload(headerSeed.begin(), headerSeed.end());
        if (!ProductCodec::EncodePayload(uuid, "DdcBulkHardeningAsset", {}, headerPayload, bulkBytes, compressHeader, CompressionMethod::LZ4,
                                         outBlob)) {
            return false;
        }
        const FilePath tmpRel("inspect_" + uuid.ToString() + ".bin");
        const FilePath stageRel("inspect_" + uuid.ToString() + ".tmp");
        if (!scratchFs->WriteFileExclusive(stageRel, outBlob) || !scratchFs->ReplaceFileAtomic(stageRel, tmpRel)) {
            return false;
        }
        const auto file = scratchFs->OpenFile(tmpRel);
        return file != nullptr && static_cast<bool>(ProductCodec::VerifyFullProduct(file, uuid, outInspect));
    }

    struct BuildFinishedRecorder final : public IAssetEvent {
        std::mutex                    mutex;
        std::vector<AssetBuildResult> results;

        void OnAssetBuildFinished(const AssetBuildResult &result) override
        {
            std::lock_guard<std::mutex> lock(mutex);
            results.push_back(result);
        }
    };

    struct HardeningNumericSettings {
        int32_t     i32   = 7;
        uint32_t    u32   = 11u;
        int64_t     i64   = -99;
        uint64_t    u64   = 123456ULL;
        float       f32   = 0.5f;
        double      f64   = 2.25;
        bool        flag  = false;
        std::string label = "default";

        bool operator==(const HardeningNumericSettings &) const = default;
    };

} // namespace

TEST(CookDdcCatalogTransactionHardening, PublishProductsReplaceBatchPartialFailureRestoresExactV1BytesAndNotCommitted)
{
    ScopedTempDir               tmp("sky-p0-batch-atomic");
    CounterPtr<BatchTxnFaultFs> fs = new BatchTxnFaultFs(FilePath(tmp.root));

    AssetManager       manager;
    TxnSourceCatalogStub catalog;
    const Uuid         mesh  = Uuid::CreateFromString("10000000-0000-4000-8000-000000000101");
    const Uuid         skin  = Uuid::CreateFromString("20000000-0000-4000-8000-000000000202");
    const Uuid         fresh = Uuid::CreateFromString("30000000-0000-4000-8000-000000000303");
    catalog.Add(mesh, "models/mesh.asset");
    catalog.Add(skin, "models/skin.asset");
    catalog.Add(fresh, "models/fresh.asset");

    manager.RegisterAssetHandler("TxnTestAsset", new TxnTestHandler());
    manager.SetSourceCatalog(&catalog);
    manager.AddAssetProductBundle(new AssetProductBundle(fs, "test"));

    const auto makeAsset = [&](const Uuid &id, uint32_t value, uint8_t bulkFill, size_t bulkLen) {
        auto asset = std::static_pointer_cast<TxnTestAsset>(manager.CreateBuildAsset(id, Name("TxnTestAsset")));
        EXPECT_NE(asset, nullptr);
        if (asset) {
            asset->value = value;
            if (bulkLen > 0u) {
                const std::vector<uint8_t> bulk(bulkLen, bulkFill);
                asset->AddBulk(bulk.data(), bulk.size());
            }
        }
        return asset;
    };

    // 1. Seed v1 batch {mesh=111, skin=222} cleanly and record exact on-disk bytes.
    ASSERT_TRUE(manager.SaveProducts(std::array<AssetPtr, 2>{makeAsset(mesh, 111u, 0x11u, 64u), makeAsset(skin, 222u, 0x22u, 96u)}, "test"));

    std::vector<uint8_t> meshV1Bytes;
    std::vector<uint8_t> skinV1Bytes;
    std::vector<uint8_t> catalogV1Bytes;
    ASSERT_TRUE(fs->OpenFile(ProductFilePath(mesh))->ReadBin(meshV1Bytes));
    ASSERT_TRUE(fs->OpenFile(ProductFilePath(skin))->ReadBin(skinV1Bytes));
    ASSERT_TRUE(fs->OpenFile(FilePath(ASSET_CATALOG_FILENAME))->ReadBin(catalogV1Bytes));

    const uint64_t genMeshBefore = manager.GetAssetGeneration(mesh);

    // 2. Replace {mesh=v2(333), skin=v2(444)} failing on skin (replace #2): exact v1 bytes restored, NotCommitted.
    fs->failReplaceTargetGeneric = std::filesystem::path(ProductFilePath(skin).GetStr()).generic_string();
    const auto failReplace =
        manager.SaveProducts(std::array<AssetPtr, 2>{makeAsset(mesh, 333u, 0x33u, 256u), makeAsset(skin, 444u, 0x44u, 320u)}, "test");
    EXPECT_FALSE(static_cast<bool>(failReplace));
    EXPECT_EQ(failReplace.state, AssetCommitState::NotCommitted);
    EXPECT_GT(manager.GetAssetGeneration(mesh), genMeshBefore);

    std::vector<uint8_t> meshAfter;
    std::vector<uint8_t> skinAfter;
    std::vector<uint8_t> catalogAfter;
    ASSERT_TRUE(fs->OpenFile(ProductFilePath(mesh))->ReadBin(meshAfter));
    ASSERT_TRUE(fs->OpenFile(ProductFilePath(skin))->ReadBin(skinAfter));
    ASSERT_TRUE(fs->OpenFile(FilePath(ASSET_CATALOG_FILENAME))->ReadBin(catalogAfter));
    EXPECT_EQ(meshAfter, meshV1Bytes);
    EXPECT_EQ(skinAfter, skinV1Bytes);
    EXPECT_EQ(catalogAfter, catalogV1Bytes);
    EXPECT_FALSE(fs->FileExist(FilePath("product.txn")));
    EXPECT_FALSE(HasAnyFileWithSuffixUnder(tmp.root, ".bak"));
    EXPECT_FALSE(HasAnyFileWithSuffixUnder(tmp.root, ".tmp"));

    const auto loadedMesh = manager.LoadAsset(mesh, AssetLoadPolicy::ProductsOnly);
    const auto loadedSkin = manager.LoadAsset(skin, AssetLoadPolicy::ProductsOnly);
    ASSERT_NE(loadedMesh, nullptr);
    ASSERT_NE(loadedSkin, nullptr);
    loadedMesh->BlockUntilLoaded();
    loadedSkin->BlockUntilLoaded();
    ASSERT_TRUE(loadedMesh->IsLoaded());
    ASSERT_TRUE(loadedSkin->IsLoaded());
    EXPECT_EQ(std::static_pointer_cast<TxnTestAsset>(loadedMesh)->value, 111u);
    EXPECT_EQ(std::static_pointer_cast<TxnTestAsset>(loadedSkin)->value, 222u);
    EXPECT_EQ(loadedMesh->ReadBulk(0u, 64u), std::vector<uint8_t>(64u, 0x11u));
    EXPECT_EQ(loadedSkin->ReadBulk(0u, 96u), std::vector<uint8_t>(96u, 0x22u));

    // 3. Mixed 3-product batch {mesh=v2, skin=v2, fresh=new} failing on fresh: mesh+skin stay v1, fresh removed.
    fs->ResetFaults();
    fs->failReplaceTargetGeneric = std::filesystem::path(ProductFilePath(fresh).GetStr()).generic_string();
    const auto failMixed         = manager.SaveProducts(
        std::array<AssetPtr, 3>{makeAsset(mesh, 555u, 0x55u, 128u), makeAsset(skin, 666u, 0x66u, 128u), makeAsset(fresh, 777u, 0x77u, 64u)}, "test");
    EXPECT_FALSE(static_cast<bool>(failMixed));
    EXPECT_EQ(failMixed.state, AssetCommitState::NotCommitted);
    ASSERT_TRUE(fs->OpenFile(ProductFilePath(mesh))->ReadBin(meshAfter));
    ASSERT_TRUE(fs->OpenFile(ProductFilePath(skin))->ReadBin(skinAfter));
    EXPECT_EQ(meshAfter, meshV1Bytes);
    EXPECT_EQ(skinAfter, skinV1Bytes);
    EXPECT_FALSE(fs->FileExist(ProductFilePath(fresh)));
    EXPECT_FALSE(fs->FileExist(FilePath("product.txn")));
    EXPECT_FALSE(HasAnyFileWithSuffixUnder(tmp.root, ".bak"));

    // 4. All-fresh batch {freshA, freshB} failing on freshB: neither exists on disk, NotCommitted.
    const Uuid freshA = Uuid::CreateFromString("40000000-0000-4000-8000-000000000404");
    const Uuid freshB = Uuid::CreateFromString("50000000-0000-4000-8000-000000000505");
    fs->ResetFaults();
    fs->failReplaceTargetGeneric = std::filesystem::path(ProductFilePath(freshB).GetStr()).generic_string();
    const auto failFresh =
        manager.SaveProducts(std::array<AssetPtr, 2>{makeAsset(freshA, 10u, 0xAAu, 32u), makeAsset(freshB, 20u, 0xBBu, 32u)}, "test");
    EXPECT_FALSE(static_cast<bool>(failFresh));
    EXPECT_EQ(failFresh.state, AssetCommitState::NotCommitted);
    EXPECT_FALSE(fs->FileExist(ProductFilePath(freshA)));
    EXPECT_FALSE(fs->FileExist(ProductFilePath(freshB)));
    EXPECT_FALSE(fs->FileExist(FilePath("product.txn")));
    EXPECT_FALSE(HasAnyFileWithSuffixUnder(tmp.root, ".bak"));

    // 5. Catalog failure after both .bin files replaced cleanly returns CommittedNeedsRepair and keeps complete v2 batch.
    fs->ResetFaults();
    fs->failCatalogReplace = true;
    const auto catFail =
        manager.SaveProducts(std::array<AssetPtr, 2>{makeAsset(mesh, 888u, 0x88u, 48u), makeAsset(skin, 999u, 0x99u, 48u)}, "test");
    EXPECT_FALSE(static_cast<bool>(catFail));
    EXPECT_EQ(catFail.state, AssetCommitState::CommittedNeedsRepair);
    EXPECT_FALSE(fs->FileExist(FilePath("product.txn")));
    EXPECT_FALSE(HasAnyFileWithSuffixUnder(tmp.root, ".bak"));

    const auto loadedMeshV2 = manager.LoadAsset(mesh, AssetLoadPolicy::ProductsOnly);
    const auto loadedSkinV2 = manager.LoadAsset(skin, AssetLoadPolicy::ProductsOnly);
    ASSERT_NE(loadedMeshV2, nullptr);
    ASSERT_NE(loadedSkinV2, nullptr);
    loadedMeshV2->BlockUntilLoaded();
    loadedSkinV2->BlockUntilLoaded();
    EXPECT_EQ(std::static_pointer_cast<TxnTestAsset>(loadedMeshV2)->value, 888u);
    EXPECT_EQ(std::static_pointer_cast<TxnTestAsset>(loadedSkinV2)->value, 999u);
}

TEST(CookDdcCatalogTransactionHardening, PublishProductsRollbackFailedAndCrashRecoveryOnMountAndNextPublish)
{
    ScopedTempDir               tmp("sky-p0-crash-recovery");
    CounterPtr<BatchTxnFaultFs> fs = new BatchTxnFaultFs(FilePath(tmp.root));

    const Uuid mesh  = Uuid::CreateFromString("10000000-0000-4000-8000-000000000601");
    const Uuid skin  = Uuid::CreateFromString("20000000-0000-4000-8000-000000000602");
    const Uuid other = Uuid::CreateFromString("30000000-0000-4000-8000-000000000603");

    const auto makeAsset = [](AssetManager &mgr, const Uuid &id, uint32_t value) {
        auto asset = std::static_pointer_cast<TxnTestAsset>(mgr.CreateBuildAsset(id, Name("TxnTestAsset")));
        EXPECT_NE(asset, nullptr);
        if (asset) {
            asset->value = value;
        }
        return asset;
    };

    // 1. Seed v1 batch {mesh=111, skin=222}.
    std::vector<uint8_t> meshV1Bytes;
    std::vector<uint8_t> skinV1Bytes;
    {
        AssetManager mgr;
        mgr.RegisterAssetHandler("TxnTestAsset", new TxnTestHandler());
        mgr.AddAssetProductBundle(new AssetProductBundle(fs, "test"));
        ASSERT_TRUE(mgr.SaveProducts(std::array<AssetPtr, 2>{makeAsset(mgr, mesh, 111u), makeAsset(mgr, skin, 222u)}, "test"));
        ASSERT_TRUE(fs->OpenFile(ProductFilePath(mesh))->ReadBin(meshV1Bytes));
        ASSERT_TRUE(fs->OpenFile(ProductFilePath(skin))->ReadBin(skinV1Bytes));

        // 2. Fail BOTH replace #2 (skin) AND restore-from-backup -> RollbackFailed with "restore-product-backup".
        fs->failReplaceTargetGeneric = std::filesystem::path(ProductFilePath(skin).GetStr()).generic_string();
        fs->failBackupRestore        = true;
        const auto rbFail            = mgr.SaveProducts(std::array<AssetPtr, 2>{makeAsset(mgr, mesh, 333u), makeAsset(mgr, skin, 444u)}, "test");
        EXPECT_FALSE(static_cast<bool>(rbFail));
        EXPECT_EQ(rbFail.state, AssetCommitState::RollbackFailed);
        bool hasRestoreIssue = false;
        for (const auto &issue : rbFail.recovery) {
            if (issue.stage == "restore-product-backup") {
                hasRestoreIssue = true;
            }
        }
        EXPECT_TRUE(hasRestoreIssue);
        EXPECT_TRUE(fs->FileExist(FilePath("product.txn")));
        EXPECT_TRUE(HasAnyFileWithSuffixUnder(tmp.root, ".bak"));
    }

    // 3. Crash recovery on writable mount restores exact v1 bytes and removes product.txn + .bak.
    fs->ResetFaults();
    {
        AssetManager recoveredMgr;
        recoveredMgr.RegisterAssetHandler("TxnTestAsset", new TxnTestHandler());
        recoveredMgr.MountOrReplaceProductBundle(fs, "test");

        EXPECT_FALSE(fs->FileExist(FilePath("product.txn")));
        EXPECT_FALSE(HasAnyFileWithSuffixUnder(tmp.root, ".bak"));
        std::vector<uint8_t> restoredMesh;
        std::vector<uint8_t> restoredSkin;
        ASSERT_TRUE(fs->OpenFile(ProductFilePath(mesh))->ReadBin(restoredMesh));
        ASSERT_TRUE(fs->OpenFile(ProductFilePath(skin))->ReadBin(restoredSkin));
        EXPECT_EQ(restoredMesh, meshV1Bytes);
        EXPECT_EQ(restoredSkin, skinV1Bytes);

        const auto loadedMesh = recoveredMgr.LoadAsset(mesh, AssetLoadPolicy::ProductsOnly);
        ASSERT_NE(loadedMesh, nullptr);
        loadedMesh->BlockUntilLoaded();
        EXPECT_EQ(std::static_pointer_cast<TxnTestAsset>(loadedMesh)->value, 111u);

        // 4. Trigger RollbackFailed again, keep mounted, disarm faults, and recover via next PublishProducts.
        fs->failReplaceTargetGeneric = std::filesystem::path(ProductFilePath(skin).GetStr()).generic_string();
        fs->failBackupRestore        = true;
        const auto rbFail2 =
            recoveredMgr.SaveProducts(std::array<AssetPtr, 2>{makeAsset(recoveredMgr, mesh, 555u), makeAsset(recoveredMgr, skin, 666u)}, "test");
        EXPECT_EQ(rbFail2.state, AssetCommitState::RollbackFailed);
        ASSERT_TRUE(fs->FileExist(FilePath("product.txn")));

        fs->ResetFaults();
        ASSERT_TRUE(recoveredMgr.SaveAsset(makeAsset(recoveredMgr, other, 999u), "test"));
        EXPECT_FALSE(fs->FileExist(FilePath("product.txn")));
        EXPECT_FALSE(HasAnyFileWithSuffixUnder(tmp.root, ".bak"));

        ASSERT_TRUE(fs->OpenFile(ProductFilePath(mesh))->ReadBin(restoredMesh));
        EXPECT_EQ(restoredMesh, meshV1Bytes);
        const auto loadedAfterPublish = recoveredMgr.LoadAsset(mesh, AssetLoadPolicy::ProductsOnly);
        ASSERT_NE(loadedAfterPublish, nullptr);
        loadedAfterPublish->BlockUntilLoaded();
        EXPECT_EQ(std::static_pointer_cast<TxnTestAsset>(loadedAfterPublish)->value, 111u);
    }

    // 5. Fresh batch rollback removal failure reports RollbackFailed with "remove-product-file" and recovers on mount.
    const Uuid freshA = Uuid::CreateFromString("40000000-0000-4000-8000-000000000604");
    const Uuid freshB = Uuid::CreateFromString("50000000-0000-4000-8000-000000000605");
    {
        AssetManager mgr;
        mgr.RegisterAssetHandler("TxnTestAsset", new TxnTestHandler());
        mgr.AddAssetProductBundle(new AssetProductBundle(fs, "test"));
        fs->failReplaceTargetGeneric = std::filesystem::path(ProductFilePath(freshB).GetStr()).generic_string();
        fs->failRemoveTargetGeneric  = std::filesystem::path(ProductFilePath(freshA).GetStr()).generic_string();
        const auto rbFresh = mgr.SaveProducts(std::array<AssetPtr, 2>{makeAsset(mgr, freshA, 1u), makeAsset(mgr, freshB, 2u)}, "test");
        EXPECT_FALSE(static_cast<bool>(rbFresh));
        EXPECT_EQ(rbFresh.state, AssetCommitState::RollbackFailed);
        bool hasRemoveIssue = false;
        for (const auto &issue : rbFresh.recovery) {
            if (issue.stage == "remove-product-file") {
                hasRemoveIssue = true;
            }
        }
        EXPECT_TRUE(hasRemoveIssue);
        EXPECT_TRUE(fs->FileExist(FilePath("product.txn")));
    }

    fs->ResetFaults();
    {
        AssetManager cleanMountMgr;
        cleanMountMgr.MountOrReplaceProductBundle(fs, "test");
        EXPECT_FALSE(fs->FileExist(FilePath("product.txn")));
        EXPECT_FALSE(fs->FileExist(ProductFilePath(freshA)));
        EXPECT_FALSE(fs->FileExist(ProductFilePath(freshB)));
    }
}

TEST(CookDdcCatalogTransactionHardening, SourceSnapshotFailFastStaleOnPrimaryAndUpstreamRevisionBumpInvalidatesCache)
{
    ScopedTempDir               tmp("sky-snapshot-stale");
    const auto                  projectDir = tmp.root / "project";
    const auto                  assetsDir  = projectDir / "assets";
    std::error_code             ec;
    std::filesystem::create_directories(assetsDir, ec);
    ASSERT_FALSE(ec);

    CounterPtr<MutatingOnReadFs> sourceFs = new MutatingOnReadFs(FilePath(assetsDir));
    NativeFileSystemPtr          workFs   = new NativeFileSystem(FilePath(projectDir));

    AssetDataBase db;
    db.SetLockFileSystem(workFs->CreateSubSystem(".sky/locks", true));
    db.SetWorkSpaceFs(sourceFs);

    AssetManager        assets;
    HardeningDagBuilder builder(db, assets);

    ASSERT_TRUE(WriteTextFile(assetsDir / "primary.hdag", "primary_v1"));
    ASSERT_TRUE(WriteTextFile(assetsDir / "upstream.hdag", "upstream_v1"));
    ASSERT_TRUE(WriteTextFile(assetsDir / "consumer.hdag", "usrc:upstream.hdag\nconsumer_body"));

    const auto srcPrimary  = db.RegisterAsset(FilePath("primary.hdag"), false);
    const auto srcUpstream = db.RegisterAsset(FilePath("upstream.hdag"), false);
    const auto srcConsumer = db.RegisterAsset(FilePath("consumer.hdag"), false);
    ASSERT_TRUE(srcPrimary && srcUpstream && srcConsumer);

    // 1. Primary source revision bump during GatherBuildInputs fails fast with ProductError::Stale (no retry loop)
    // and invalidates SnapshotFileCache so the next capture sees updated bytes + SHA-256.
    SnapshotFileCache cache;
    std::atomic<bool> bumpPrimaryOnce{true};
    builder.onGatherInputs = [&](const SourceReadView &view) {
        if (view.uuid == srcPrimary->uuid && bumpPrimaryOnce.exchange(false, std::memory_order_acq_rel)) {
            EXPECT_TRUE(static_cast<bool>(db.WriteSource(srcPrimary->uuid, "primary_v2_updated")));
        }
    };

    std::shared_ptr<SourceSnapshot> staleSnap;
    std::string                     err;
    builder.ResetBuildCounts();
    const auto staleStatus = CaptureSourceSnapshot(db, &builder, srcPrimary->uuid, cache, staleSnap, err);
    EXPECT_EQ(staleStatus.error, ProductError::Stale);
    EXPECT_EQ(staleSnap, nullptr);
    // Strict fail-fast: GatherBuildInputs must have run exactly once (no internal retry).
    EXPECT_EQ(builder.gatherCalls.load(std::memory_order_acquire), 1u);

    const uint64_t readsAfterStale = cache.GetDiskReadCount();
    std::shared_ptr<SourceSnapshot> freshSnap;
    err.clear();
    const auto freshStatus = CaptureSourceSnapshot(db, &builder, srcPrimary->uuid, cache, freshSnap, err);
    ASSERT_TRUE(static_cast<bool>(freshStatus)) << freshStatus.Describe() << " " << err;
    ASSERT_NE(freshSnap, nullptr);
    EXPECT_GT(cache.GetDiskReadCount(), readsAfterStale);

    std::string capturedPrimary;
    ASSERT_TRUE(freshSnap->MakePrimaryFile()->ReadString(capturedPrimary));
    EXPECT_EQ(capturedPrimary, "primary_v2_updated");
    const std::string expectedPrimarySha = AssetDdc::Sha256Hex(
        {reinterpret_cast<const uint8_t *>(capturedPrimary.data()), capturedPrimary.size()});
    EXPECT_EQ(freshSnap->primary.sha256, expectedPrimarySha);

    // 2. Upstream source revision bump mid-capture fails fast with ProductError::Stale and invalidates cache.
    builder.onGatherInputs   = {};
    sourceFs->targetRelGeneric = "upstream.hdag";
    sourceFs->onTargetRead     = [&]() { EXPECT_TRUE(static_cast<bool>(db.WriteSource(srcUpstream->uuid, "upstream_v2_updated"))); };
    sourceFs->armed.store(true, std::memory_order_release);

    std::shared_ptr<SourceSnapshot> staleUpSnap;
    err.clear();
    builder.ResetBuildCounts();
    const auto staleUpStatus = CaptureSourceSnapshot(db, &builder, srcConsumer->uuid, cache, staleUpSnap, err);
    EXPECT_EQ(staleUpStatus.error, ProductError::Stale);
    EXPECT_EQ(staleUpSnap, nullptr);
    EXPECT_EQ(builder.gatherCalls.load(std::memory_order_acquire), 1u);

    // Fresh capture on the SAME cache reads updated upstream v2 bytes and SHA-256.
    std::shared_ptr<SourceSnapshot> freshUpSnap;
    err.clear();
    const auto freshUpStatus = CaptureSourceSnapshot(db, &builder, srcConsumer->uuid, cache, freshUpSnap, err);
    ASSERT_TRUE(static_cast<bool>(freshUpStatus)) << freshUpStatus.Describe() << " " << err;
    ASSERT_NE(freshUpSnap, nullptr);
    ASSERT_EQ(freshUpSnap->upstreamSources.size(), 1u);
    EXPECT_EQ(freshUpSnap->upstreamSources[0].first, srcUpstream->uuid);

    std::string capturedUp;
    ASSERT_TRUE(freshUpSnap->FindUpstreamSourceFile(srcUpstream->uuid)->ReadString(capturedUp));
    EXPECT_EQ(capturedUp, "upstream_v2_updated");
    const std::string expectedUpSha = AssetDdc::Sha256Hex({reinterpret_cast<const uint8_t *>(capturedUp.data()), capturedUp.size()});
    EXPECT_EQ(freshUpSnap->upstreamSources[0].second.sha256, expectedUpSha);
}

TEST(CookDdcCatalogTransactionHardening, SnapshotFileCacheInvalidateClearAndDistinctMountKeyIsolation)
{
    ScopedTempDir tmp("sky-snap-cache-ops");
    const auto    dirA = tmp.root / "mount_a";
    const auto    dirB = tmp.root / "mount_b";
    ASSERT_TRUE(WriteTextFile(dirA / "f1.txt", "a_v1"));
    ASSERT_TRUE(WriteTextFile(dirA / "f2.txt", "keep_v1"));
    ASSERT_TRUE(WriteTextFile(dirB / "f1.txt", "b_v1"));

    FileSystemPtr fsA = new NativeFileSystem(FilePath(dirA));
    FileSystemPtr fsB = new NativeFileSystem(FilePath(dirB));

    SnapshotFileCache cache;
    SnapshotFile      sf;
    std::string       err;

    ASSERT_TRUE(cache.ReadOnce(fsA, FilePath("f1.txt"), "mA", "f1.txt", sf, err));
    EXPECT_EQ(std::string(reinterpret_cast<const char *>(sf.bytes->Data()), sf.bytes->Size()), "a_v1");
    ASSERT_TRUE(cache.ReadOnce(fsA, FilePath("f2.txt"), "mA", "f2.txt", sf, err));
    ASSERT_TRUE(cache.ReadOnce(fsB, FilePath("f1.txt"), "mB", "f1.txt", sf, err));
    EXPECT_EQ(std::string(reinterpret_cast<const char *>(sf.bytes->Data()), sf.bytes->Size()), "b_v1");
    EXPECT_EQ(cache.GetDiskReadCount(), 3u);

    // Second read hits cache.
    ASSERT_TRUE(cache.ReadOnce(fsA, FilePath("f1.txt"), "mA", "f1.txt", sf, err));
    EXPECT_EQ(cache.GetCacheHitCount(), 1u);

    // Overwrite f1 on disk and Invalidate only (fsA, f1.txt): f1 reloads while f2 stays cached.
    ASSERT_TRUE(WriteTextFile(dirA / "f1.txt", "a_v2"));
    cache.Invalidate(fsA, FilePath("f1.txt"));
    ASSERT_TRUE(cache.ReadOnce(fsA, FilePath("f1.txt"), "mA", "f1.txt", sf, err));
    EXPECT_EQ(std::string(reinterpret_cast<const char *>(sf.bytes->Data()), sf.bytes->Size()), "a_v2");
    EXPECT_EQ(cache.GetDiskReadCount(), 4u);

    ASSERT_TRUE(cache.ReadOnce(fsA, FilePath("f2.txt"), "mA", "f2.txt", sf, err));
    EXPECT_EQ(cache.GetCacheHitCount(), 2u);

    // Clear forces fresh disk read for all files.
    ASSERT_TRUE(WriteTextFile(dirA / "f2.txt", "keep_v2"));
    cache.Clear();
    ASSERT_TRUE(cache.ReadOnce(fsA, FilePath("f2.txt"), "mA", "f2.txt", sf, err));
    EXPECT_EQ(std::string(reinterpret_cast<const char *>(sf.bytes->Data()), sf.bytes->Size()), "keep_v2");
    EXPECT_EQ(cache.GetDiskReadCount(), 5u);
}

TEST(CookDdcCatalogTransactionHardening, AssetCatalogScatV2RoundTripRejectsV1AndMalformedCookKeysAndPublishClearsCookKey)
{
    EXPECT_EQ(ASSET_CATALOG_VERSION, 2u);
    EXPECT_EQ(ASSET_CATALOG_ASSET_ENTRY_BYTES, 80u);

    const Uuid        ownerId = Uuid::Create();
    const Uuid        childId = Uuid::Create();
    const Uuid        plainId = Uuid::Create();
    const std::string keyHex  = AssetDdc::Sha256Hex({reinterpret_cast<const uint8_t *>("scat-v2-key"), 11u});
    ASSERT_EQ(keyHex.size(), 64u);

    AssetCatalog cat;
    AssetCatalogEntry eOwner;
    eOwner.uuid            = ownerId;
    eOwner.type            = "Mesh";
    eOwner.path            = "models/hero.mesh";
    eOwner.headerSize      = 128u;
    eOwner.bulkSize        = 4096u;
    eOwner.contentChecksum = 0x123456789ABCDEF0ULL;
    eOwner.cookKey         = keyHex;
    eOwner.dependencies    = {{childId, ASSET_DEP_FLAG_SOFT}};
    cat.Upsert(eOwner);

    AssetCatalogEntry eChild;
    eChild.uuid       = childId;
    eChild.type       = "Skin";
    eChild.headerSize = 64u;
    eChild.cookKey    = keyHex; // shared with owner
    cat.Upsert(eChild);

    AssetCatalogEntry ePlain;
    ePlain.uuid       = plainId;
    ePlain.type       = "Texture";
    ePlain.path       = "textures/albedo.tex";
    ePlain.headerSize = 32u;
    ePlain.cookKey    = ""; // empty cookKey allowed (e.g., Shipping)
    cat.Upsert(ePlain);

    std::vector<uint8_t> bytes;
    ASSERT_TRUE(cat.Serialize(bytes));
    ASSERT_GE(bytes.size(), ASSET_CATALOG_HEADER_BYTES);
    EXPECT_EQ(ReadU32LE(bytes.data() + 0u), ASSET_CATALOG_MAGIC);
    EXPECT_EQ(ReadU32LE(bytes.data() + 4u), 2u);

    AssetCatalog parsed;
    ASSERT_TRUE(parsed.Parse(bytes));
    EXPECT_EQ(parsed.AssetCount(), 3u);

    AssetCatalogEntryView viewOwner;
    ASSERT_TRUE(parsed.FindUuid(ownerId, viewOwner));
    EXPECT_EQ(viewOwner.cookKey, keyHex);
    AssetCatalogEntryView viewChild;
    ASSERT_TRUE(parsed.FindUuid(childId, viewChild));
    EXPECT_EQ(viewChild.cookKey, keyHex);
    AssetCatalogEntryView viewPlain;
    ASSERT_TRUE(parsed.FindUuid(plainId, viewPlain));
    EXPECT_TRUE(viewPlain.cookKey.empty());

    AssetCatalogEntry fullOwner;
    ASSERT_TRUE(parsed.GetEntry(ownerId, fullOwner));
    EXPECT_EQ(fullOwner.cookKey, keyHex);

    // Reject SCAT v1 header version fail-closed.
    auto v1Bytes = bytes;
    WriteU32LE(v1Bytes.data() + 4u, 1u);
    AssetCatalog v1Parsed;
    EXPECT_FALSE(v1Parsed.Parse(v1Bytes));

    // Reject malformed cookKey bytes in SCAT v2 StringTable (non-hex and uppercase hex).
    const auto keyPos = std::search(bytes.begin(), bytes.end(), keyHex.begin(), keyHex.end());
    ASSERT_NE(keyPos, bytes.end());
    const size_t keyOffset = static_cast<size_t>(std::distance(bytes.begin(), keyPos));
    {
        auto nonHexBytes = bytes;
        nonHexBytes[keyOffset] = static_cast<uint8_t>('z');
        AssetCatalog bad;
        EXPECT_FALSE(bad.Parse(nonHexBytes));
    }
    {
        auto upperHexBytes = bytes;
        // Find a lowercase a..f character in keyHex and uppercase it.
        const size_t alphaIdx = keyHex.find_first_of("abcdef");
        ASSERT_NE(alphaIdx, std::string::npos);
        upperHexBytes[keyOffset + alphaIdx] = static_cast<uint8_t>(keyHex[alphaIdx] - 'a' + 'A');
        AssetCatalog bad;
        EXPECT_FALSE(bad.Parse(upperHexBytes));
    }

    // Reject malformed cookKey strings (wrong length, uppercase, non-hex) from round-tripping through Serialize/Parse.
    const std::vector<std::string> badCookKeys = {
        "deadbeef",
        std::string(63u, 'a'),
        std::string(65u, 'a'),
        std::string(64u, 'A'),
        std::string(63u, '0') + "g",
    };
    for (const auto &badKey : badCookKeys) {
        SCOPED_TRACE(badKey);
        AssetCatalog      badCat;
        AssetCatalogEntry badEntry = ePlain;
        badEntry.cookKey           = badKey;
        badCat.Upsert(badEntry);
        std::vector<uint8_t> badBuf;
        const bool           serialized = badCat.Serialize(badBuf);
        if (serialized) {
            AssetCatalog check;
            EXPECT_FALSE(check.Parse(badBuf));
        }
    }

    // Direct PublishProducts (SaveAsset) MUST clear cookKey written by CookEngine.
    CookTestHarness h("sky-scat-v2-publish-clears");
    ASSERT_TRUE(WriteTextFile(h.assetsDir / "one.hdag", "hello_scat_v2"));
    const auto src = h.db.RegisterAsset(FilePath("one.hdag"), false);
    ASSERT_NE(src, nullptr);

    auto       engine = h.MakeEngine();
    const auto rep    = engine.Run(h.MakeOptions());
    ASSERT_TRUE(rep.Succeeded());
    ASSERT_TRUE(rep.cookKeys.contains(src->uuid));

    AssetCatalog cookedCat;
    ASSERT_TRUE(AssetCatalog::Load(h.outFs, cookedCat));
    AssetCatalogEntry cookedEntry;
    ASSERT_TRUE(cookedCat.GetEntry(src->uuid, cookedEntry));
    EXPECT_EQ(cookedEntry.cookKey, rep.cookKeys.at(src->uuid));
    EXPECT_EQ(cookedEntry.cookKey.size(), 64u);

    auto manualAsset     = std::static_pointer_cast<HardeningDagAsset>(h.assets.CreateBuildAsset(src->uuid, Name("HardeningDagAsset")));
    manualAsset->payload = "manual_overwrite";
    ASSERT_TRUE(h.assets.SaveAsset(manualAsset, "windows"));

    AssetCatalog afterPublishCat;
    ASSERT_TRUE(AssetCatalog::Load(h.outFs, afterPublishCat));
    AssetCatalogEntry afterPublishEntry;
    ASSERT_TRUE(afterPublishCat.GetEntry(src->uuid, afterPublishEntry));
    EXPECT_TRUE(afterPublishEntry.cookKey.empty());
}

TEST(CookDdcCatalogTransactionHardening, SubsetCookAutoClosureCooksMissingOrStaleUpstreamAndSkipsFreshScatV2)
{
    CookTestHarness h("sky-cook-auto-closure");
    ASSERT_TRUE(WriteTextFile(h.assetsDir / "a.hdag", "up_v1"));
    ASSERT_TRUE(WriteTextFile(h.assetsDir / "b.hdag", "dep:a.hdag\ndown_v1"));

    const auto srcA = h.db.RegisterAsset(FilePath("a.hdag"), false);
    const auto srcB = h.db.RegisterAsset(FilePath("b.hdag"), false);
    ASSERT_TRUE(srcA && srcB);

    auto engine = h.MakeEngine();

    // 1. Subset cook of ONLY B when unselected upstream A is MISSING on disk -> auto-cooks A then B.
    CookSessionOptions subB = h.MakeOptions();
    subB.useSourceFilter    = true;
    subB.sourceFilter       = {srcB->uuid};
    const auto rep1         = engine.Run(subB);
    ASSERT_TRUE(rep1.Succeeded()) << (rep1.errors.empty() ? "" : rep1.errors.front());
    EXPECT_TRUE(rep1.catalogCommitted);
    EXPECT_EQ(h.dagBuilder->GetBuildCount(srcA->uuid), 1u);
    EXPECT_EQ(h.dagBuilder->GetBuildCount(srcB->uuid), 1u);
    EXPECT_TRUE(h.outFs->FileExist(ProductFilePath(srcA->uuid)));
    EXPECT_TRUE(h.outFs->FileExist(ProductFilePath(srcB->uuid)));

    std::string cookedB;
    ASSERT_TRUE(ReadCookedDagPayload(h.assets, srcB->uuid, "windows", cookedB));
    EXPECT_NE(cookedB.find("up_v1"), std::string::npos);

    AssetCatalog cat;
    ASSERT_TRUE(AssetCatalog::Load(h.outFs, cat));
    AssetCatalogEntry entryA, entryB;
    ASSERT_TRUE(cat.GetEntry(srcA->uuid, entryA));
    ASSERT_TRUE(cat.GetEntry(srcB->uuid, entryB));
    EXPECT_EQ(entryA.cookKey.size(), 64u);
    EXPECT_EQ(entryB.cookKey.size(), 64u);

    // 2. Modify unselected upstream A to v2 without cooking A -> subset cook of B detects stale SCAT v2 cookKey
    // and automatically recooks A_v2 before B.
    ASSERT_TRUE(h.db.WriteSource(srcA->uuid, "up_v2"));
    h.dagBuilder->ResetBuildCounts();
    const auto rep2 = engine.Run(subB);
    ASSERT_TRUE(rep2.Succeeded()) << (rep2.errors.empty() ? "" : rep2.errors.front());
    EXPECT_EQ(h.dagBuilder->GetBuildCount(srcA->uuid), 1u);
    EXPECT_EQ(h.dagBuilder->GetBuildCount(srcB->uuid), 1u);
    ASSERT_TRUE(ReadCookedDagPayload(h.assets, srcB->uuid, "windows", cookedB));
    EXPECT_NE(cookedB.find("up_v2"), std::string::npos);
    EXPECT_EQ(cookedB.find("up_v1"), std::string::npos);

    // 3. Modify ONLY B while unselected A_v2 is fresh on disk with matching SCAT v2 cookKey -> A is skipped!
    ASSERT_TRUE(h.db.WriteSource(srcB->uuid, "dep:a.hdag\ndown_v2"));
    h.dagBuilder->ResetBuildCounts();
    const auto rep3 = engine.Run(subB);
    ASSERT_TRUE(rep3.Succeeded()) << (rep3.errors.empty() ? "" : rep3.errors.front());
    EXPECT_EQ(h.dagBuilder->GetBuildCount(srcA->uuid), 0u);
    EXPECT_EQ(h.dagBuilder->GetBuildCount(srcB->uuid), 1u);
    ASSERT_TRUE(ReadCookedDagPayload(h.assets, srcB->uuid, "windows", cookedB));
    EXPECT_NE(cookedB.find("down_v2"), std::string::npos);
    EXPECT_NE(cookedB.find("up_v2"), std::string::npos);

    // 4. Direct PublishProducts overwrites A and clears its SCAT v2 cookKey -> subset cook of B repairs A via DDC/cook.
    auto staleManualA     = std::static_pointer_cast<HardeningDagAsset>(h.assets.CreateBuildAsset(srcA->uuid, Name("HardeningDagAsset")));
    staleManualA->payload = "rogue_unkeyed_A";
    ASSERT_TRUE(h.assets.SaveAsset(staleManualA, "windows"));

    ASSERT_TRUE(h.db.WriteSource(srcB->uuid, "dep:a.hdag\ndown_v3"));
    const auto rep4 = engine.Run(subB);
    ASSERT_TRUE(rep4.Succeeded()) << (rep4.errors.empty() ? "" : rep4.errors.front());
    ASSERT_TRUE(ReadCookedDagPayload(h.assets, srcB->uuid, "windows", cookedB));
    EXPECT_NE(cookedB.find("up_v2"), std::string::npos);
    EXPECT_EQ(cookedB.find("rogue_unkeyed_A"), std::string::npos);
}

TEST(CookDdcCatalogTransactionHardening, SubsetCookFailsClosedOnMissingSourceOrMissingBuilderExternalDepWithoutDdcWrite)
{
    CookTestHarness h("sky-cook-ext-failclosed");

    // Case 1: upstreamProducts references an unregistered random UUID.
    const Uuid missingUuid = Uuid::Create();
    ASSERT_TRUE(WriteTextFile(h.assetsDir / "bad_missing.hdag", "dep_uuid:" + missingUuid.ToString() + "\nbody"));
    const auto srcMissingDep = h.db.RegisterAsset(FilePath("bad_missing.hdag"), false);
    ASSERT_NE(srcMissingDep, nullptr);

    // Case 2: upstreamProducts references a registered source that has NO AssetBuilder.
    ASSERT_TRUE(WriteTextFile(h.assetsDir / "orphan.nobuilder", "raw"));
    const auto srcNoBuilder = h.db.RegisterAsset(FilePath("orphan.nobuilder"), false);
    ASSERT_NE(srcNoBuilder, nullptr);
    ASSERT_TRUE(WriteTextFile(h.assetsDir / "bad_nobuilder.hdag", "dep:orphan.nobuilder\nbody"));
    const auto srcBadNoBuilder = h.db.RegisterAsset(FilePath("bad_nobuilder.hdag"), false);
    ASSERT_NE(srcBadNoBuilder, nullptr);

    auto engine = h.MakeEngine();

    for (const Uuid &targetUuid : {srcMissingDep->uuid, srcBadNoBuilder->uuid}) {
        SCOPED_TRACE(targetUuid.ToString());
        h.dagBuilder->ResetBuildCounts();
        h.builders.GetAssetDdc().ResetStats();

        CookSessionOptions opts = h.MakeOptions();
        opts.useSourceFilter    = true;
        opts.sourceFilter       = {targetUuid};
        const auto rep          = engine.Run(opts);
        EXPECT_FALSE(rep.Succeeded());
        EXPECT_GE(rep.failedCount, 1u);
        EXPECT_EQ(h.dagBuilder->GetBuildCount(targetUuid), 0u);
        EXPECT_EQ(h.builders.GetAssetDdc().GetStats().stores, 0u);
        EXPECT_FALSE(h.outFs->FileExist(ProductFilePath(targetUuid)));
    }
}

TEST(CookDdcCatalogTransactionHardening, CookEngineNonStickyCycleAllowsAcyclicBranchAndEmitsAllDeferredEventsWithSessionId)
{
    CookTestHarness h("sky-cook-nonsticky-cycle");

    const Uuid missingUuid = Uuid::Create();
    ASSERT_TRUE(WriteTextFile(h.assetsDir / "c.hdag", "dep:d.hdag\nc_body"));
    ASSERT_TRUE(WriteTextFile(h.assetsDir / "d.hdag", "dep:c.hdag\nd_body"));
    ASSERT_TRUE(WriteTextFile(h.assetsDir / "e.hdag", "acyclic_e_body"));
    ASSERT_TRUE(WriteTextFile(h.assetsDir / "f.hdag", "dep_uuid:" + missingUuid.ToString() + "\nphase_a_fail"));

    const auto srcC = h.db.RegisterAsset(FilePath("c.hdag"), false);
    const auto srcD = h.db.RegisterAsset(FilePath("d.hdag"), false);
    const auto srcE = h.db.RegisterAsset(FilePath("e.hdag"), false);
    const auto srcF = h.db.RegisterAsset(FilePath("f.hdag"), false);
    ASSERT_TRUE(srcC && srcD && srcE && srcF);

    ThreadDispatcher::Get()->Dispatch(ThreadRole::Main);
    BuildFinishedRecorder listener;
    AssetEvent::Connect(srcC->uuid, &listener);
    AssetEvent::Connect(srcD->uuid, &listener);
    AssetEvent::Connect(srcE->uuid, &listener);
    AssetEvent::Connect(srcF->uuid, &listener);
    struct DisconnectGuard {
        IAssetEvent *ev;
        ~DisconnectGuard()
        {
            AssetEvent::DisConnect(ev);
            ThreadDispatcher::Get()->Dispatch(ThreadRole::Main);
            (void)ThreadDispatcher::Get()->ReleaseRole(ThreadRole::Main);
        }
    } disconnect{&listener};

    std::mutex                     cbMutex;
    std::unordered_map<Uuid, bool> callbackResults;

    constexpr uint64_t SESSION_ID = 424242ULL;
    CookSessionOptions opts       = h.MakeOptions();
    opts.emitEvents               = true;
    opts.sessionId                = SESSION_ID;
    opts.onSourceFinished         = [&](const Uuid &id, const std::string &, bool ok, bool, const std::string &) {
        std::lock_guard<std::mutex> lock(cbMutex);
        callbackResults[id] = ok;
    };

    auto       engine = h.MakeEngine();
    const auto rep    = engine.Run(opts);

    // Cycle is reported accurately with exact cycle nodes, while independent acyclic E still cooks cleanly.
    EXPECT_FALSE(rep.Succeeded());
    EXPECT_TRUE(rep.hasCycle);
    const std::unordered_set<Uuid> cycleSet(rep.cycleNodes.begin(), rep.cycleNodes.end());
    EXPECT_TRUE(cycleSet.contains(srcC->uuid));
    EXPECT_TRUE(cycleSet.contains(srcD->uuid));
    EXPECT_FALSE(cycleSet.contains(srcE->uuid));

    EXPECT_EQ(h.dagBuilder->GetBuildCount(srcC->uuid), 0u);
    EXPECT_EQ(h.dagBuilder->GetBuildCount(srcD->uuid), 0u);
    EXPECT_EQ(h.dagBuilder->GetBuildCount(srcF->uuid), 0u);
    EXPECT_EQ(h.dagBuilder->GetBuildCount(srcE->uuid), 1u);
    EXPECT_TRUE(rep.catalogCommitted);
    EXPECT_TRUE(rep.catalogError.empty());

    std::string cookedE;
    ASSERT_TRUE(ReadCookedDagPayload(h.assets, srcE->uuid, "windows", cookedE));
    EXPECT_NE(cookedE.find("acyclic_e_body"), std::string::npos);

    ASSERT_TRUE(callbackResults.contains(srcC->uuid));
    ASSERT_TRUE(callbackResults.contains(srcD->uuid));
    ASSERT_TRUE(callbackResults.contains(srcE->uuid));
    ASSERT_TRUE(callbackResults.contains(srcF->uuid));
    EXPECT_FALSE(callbackResults.at(srcC->uuid));
    EXPECT_FALSE(callbackResults.at(srcD->uuid));
    EXPECT_FALSE(callbackResults.at(srcF->uuid));
    EXPECT_TRUE(callbackResults.at(srcE->uuid));

    // Dispatch deferred Phase-D main-thread events: ALL four (cycle nodes, Phase A failure, acyclic success) arrive with sessionId.
    ThreadDispatcher::Get()->Dispatch(ThreadRole::Main);
    std::unordered_map<Uuid, AssetBuildResult> received;
    {
        std::lock_guard<std::mutex> lock(listener.mutex);
        for (const auto &r : listener.results) {
            received[r.uuid] = r;
        }
    }

    ASSERT_TRUE(received.contains(srcC->uuid));
    ASSERT_TRUE(received.contains(srcD->uuid));
    ASSERT_TRUE(received.contains(srcE->uuid));
    ASSERT_TRUE(received.contains(srcF->uuid));
    EXPECT_EQ(received.at(srcC->uuid).retCode, AssetBuildRetCode::FAILED);
    EXPECT_EQ(received.at(srcD->uuid).retCode, AssetBuildRetCode::FAILED);
    EXPECT_EQ(received.at(srcF->uuid).retCode, AssetBuildRetCode::FAILED);
    EXPECT_EQ(received.at(srcE->uuid).retCode, AssetBuildRetCode::SUCCESS);
    for (const auto &[id, res] : received) {
        EXPECT_EQ(res.cookSessionId, SESSION_ID) << "Missing cookSessionId for " << id.ToString();
    }
}

TEST(CookDdcCatalogTransactionHardening, CookSessionReportCatalogCommittedCatalogErrorAndSessionIdPropagation)
{
    CookTestHarness h("sky-cook-report-catalog-status");
    ASSERT_TRUE(WriteTextFile(h.assetsDir / "item.hdag", "v1"));
    const auto src = h.db.RegisterAsset(FilePath("item.hdag"), false);
    ASSERT_NE(src, nullptr);

    ThreadDispatcher::Get()->Dispatch(ThreadRole::Main);
    BuildFinishedRecorder listener;
    AssetEvent::Connect(src->uuid, &listener);
    struct DisconnectGuard {
        IAssetEvent *ev;
        ~DisconnectGuard()
        {
            AssetEvent::DisConnect(ev);
            ThreadDispatcher::Get()->Dispatch(ThreadRole::Main);
            (void)ThreadDispatcher::Get()->ReleaseRole(ThreadRole::Main);
        }
    } disconnect{&listener};

    auto engine = h.MakeEngine();

    // 1. Success path sets catalogCommitted = true, empty catalogError, and propagates sessionId.
    CookSessionOptions okOpts = h.MakeOptions();
    okOpts.emitEvents         = true;
    okOpts.sessionId          = 778899ULL;
    const auto okRep          = engine.Run(okOpts);
    ASSERT_TRUE(okRep.Succeeded());
    EXPECT_TRUE(okRep.catalogCommitted);
    EXPECT_TRUE(okRep.catalogError.empty());

    ThreadDispatcher::Get()->Dispatch(ThreadRole::Main);
    {
        std::lock_guard<std::mutex> lock(listener.mutex);
        ASSERT_EQ(listener.results.size(), 1u);
        EXPECT_EQ(listener.results[0].retCode, AssetBuildRetCode::SUCCESS);
        EXPECT_EQ(listener.results[0].cookSessionId, 778899ULL);
        listener.results.clear();
    }

    // 2. Catalog commit failure sets catalogCommitted = false, populates catalogError, and still bumps generation.
    CounterPtr<CatalogFailReplaceFs> failFs = new CatalogFailReplaceFs(FilePath(h.projectDir / "Intermediate" / "cooked" / "fail_cat_status"));
    failFs->failCatalogReplace              = true;
    const uint64_t genBefore                = h.assets.GetAssetGeneration(src->uuid);

    CookSessionOptions failOpts = h.MakeOptions();
    failOpts.outputFs           = failFs;
    failOpts.forceRecook        = true;
    failOpts.emitEvents         = true;
    failOpts.sessionId          = 5566ULL;
    const auto failRep          = engine.Run(failOpts);
    EXPECT_FALSE(failRep.Succeeded());
    EXPECT_FALSE(failRep.catalogCommitted);
    EXPECT_FALSE(failRep.catalogError.empty());
    EXPECT_GT(h.assets.GetAssetGeneration(src->uuid), genBefore);

    // 3. Read-only outputFs fails catalog commit cleanly with structured catalogError.
    const auto          roDir = h.projectDir / "Intermediate" / "cooked" / "ro_out";
    std::error_code     ec;
    std::filesystem::create_directories(roDir, ec);
    ASSERT_FALSE(ec);
    NativeFileSystemPtr roFs = new NativeFileSystem(FilePath(roDir), true);

    CookSessionOptions roOpts = h.MakeOptions();
    roOpts.outputFs           = roFs;
    const auto roRep          = engine.Run(roOpts);
    EXPECT_FALSE(roRep.Succeeded());
    EXPECT_FALSE(roRep.catalogCommitted);
    EXPECT_FALSE(roRep.catalogError.empty());
}

TEST(CookDdcCatalogTransactionHardening, AssetDdcTryLookupNoBulkVerifyAndMaterializeTamperRejectsWithoutClobbering)
{
    ScopedTempDir       tmp("sky-ddc-nobulk-tamper");
    const auto          ddcDir    = tmp.root / "ddc";
    NativeFileSystemPtr scratchFs = NativeFileSystem::Create(FilePath(tmp.root / "scratch"));
    NativeFileSystemPtr outFs     = NativeFileSystem::Create(FilePath(tmp.root / "out"));

    const Uuid             assetId = Uuid::Create();
    std::vector<uint8_t>   bulkV1(2048u, 0x1Au);
    std::vector<uint8_t>   bulkV2(2048u, 0x2Bu);
    std::vector<uint8_t>   blobV1, blobV2;
    AssetProductInspection inspV1, inspV2;
    ASSERT_TRUE(MakeSprdBlobWithBulk(assetId, "nb-hdr-v1", bulkV1, false, blobV1, inspV1, scratchFs));
    ASSERT_TRUE(MakeSprdBlobWithBulk(assetId, "nb-hdr-v2", bulkV2, true, blobV2, inspV2, scratchFs));

    const std::string keyV1 = AssetDdc::Sha256Hex({reinterpret_cast<const uint8_t *>("nb-v1"), 5u});
    const std::string keyV2 = AssetDdc::Sha256Hex({reinterpret_cast<const uint8_t *>("nb-v2"), 5u});
    AssetDdc          ddc(MakeDdcConfig(ddcDir));

    AssetDdcEntry entryV1;
    entryV1.cookKey    = keyV1;
    entryV1.sourceUuid = assetId;
    entryV1.products   = {{assetId, inspV1.type, "a.bin", inspV1.flags, inspV1.headerSize, inspV1.bulkSize, inspV1.checksum, inspV1.bulkChecksum,
                           {}, {}}};
    ASSERT_TRUE(ddc.Store(entryV1, {{assetId, blobV1}}));
    ASSERT_TRUE(ddc.MaterializeProduct(keyV1, entryV1.products[0], outFs, ProductFilePath(assetId)));

    AssetDdcEntry entryV2;
    entryV2.cookKey    = keyV2;
    entryV2.sourceUuid = assetId;
    entryV2.products   = {{assetId, inspV2.type, "a.bin", inspV2.flags, inspV2.headerSize, inspV2.bulkSize, inspV2.checksum, inspV2.bulkChecksum,
                           {}, {}}};
    ASSERT_TRUE(ddc.Store(entryV2, {{assetId, blobV2}}));

    // 1. Lookup with verifyBulk = false succeeds, then tamper cached srcBlob bulk byte BEFORE MaterializeProduct.
    AssetDdcEntry lookedUp;
    ASSERT_TRUE(ddc.TryLookup(keyV2, lookedUp, false));
    const auto binV2 = ddcDir / "v1" / keyV2.substr(0u, 2u) / keyV2 / (assetId.ToString() + ".bin");
    ASSERT_TRUE(FlipByteInFile(binV2, static_cast<size_t>(inspV2.bulkOffset + 777u)));

    // MaterializeProduct verifies the blob once and rejects without clobbering existing v1 or leaving temp files.
    EXPECT_FALSE(ddc.MaterializeProduct(keyV2, lookedUp.products[0], outFs, ProductFilePath(assetId)));

    std::vector<uint8_t> remaining;
    ASSERT_TRUE(outFs->OpenFile(ProductFilePath(assetId))->ReadBin(remaining));
    EXPECT_EQ(remaining, blobV1);
    EXPECT_FALSE(HasAnyFileWithSuffixUnder(tmp.root / "out", ".tmp"));

    // 2. RecoverCorruptEntry deletes the corrupt local entry and records a recovery.
    const uint64_t recBefore = ddc.GetStats().recoveries;
    ddc.RecoverCorruptEntry(keyV2);
    EXPECT_GT(ddc.GetStats().recoveries, recBefore);
    EXPECT_FALSE(std::filesystem::exists(binV2.parent_path()));
    AssetDdcEntry afterRecover;
    EXPECT_FALSE(ddc.TryLookup(keyV2, afterRecover, false));
}

TEST(CookDdcCatalogTransactionHardening, AssetDdcPruneIfNeededReclaimsStaleTempDirsUnderMaxDiskBytes)
{
    ScopedTempDir       tmp("sky-ddc-prune-tmp");
    const auto          ddcDir    = tmp.root / "ddc";
    NativeFileSystemPtr scratchFs = NativeFileSystem::Create(FilePath(tmp.root / "scratch"));

    // Huge maxDiskBytes ensures quota eviction does NOT trigger; staleTempSeconds alone must reclaim old .tmp dirs.
    AssetDdc ddc(MakeDdcConfig(ddcDir, {}, 512ULL * 1024ULL * 1024ULL, 3600u, 10u));

    const Uuid             assetId = Uuid::Create();
    std::vector<uint8_t>   bulk(256u, 0x55u);
    std::vector<uint8_t>   blob;
    AssetProductInspection insp;
    ASSERT_TRUE(MakeSprdBlobWithBulk(assetId, "keep-hdr", bulk, false, blob, insp, scratchFs));

    const std::string key = AssetDdc::Sha256Hex({reinterpret_cast<const uint8_t *>("keep-key"), 8u});
    AssetDdcEntry     entry;
    entry.cookKey    = key;
    entry.sourceUuid = assetId;
    entry.products   = {{assetId, insp.type, "k.bin", insp.flags, insp.headerSize, insp.bulkSize, insp.checksum, insp.bulkChecksum, {}, {}}};
    ASSERT_TRUE(ddc.Store(entry, {{assetId, blob}}));

    const auto shardDir    = ddcDir / "v1" / key.substr(0u, 2u);
    const auto staleTmpDir = shardDir / (key + ".000000000001.tmp");
    const auto freshTmpDir = shardDir / (key + ".000000000002.tmp");
    ASSERT_TRUE(WriteTextFile(staleTmpDir / "partial.bin", "abandoned"));
    ASSERT_TRUE(WriteTextFile(freshTmpDir / "active.bin", "in-progress"));

    // Deterministically backdate staleTmpDir past staleTempSeconds (10s) without sleeping.
    std::error_code ec;
    const auto      oldTime = std::filesystem::file_time_type::clock::now() - std::chrono::seconds(120);
    std::filesystem::last_write_time(ToNativeFsPath(staleTmpDir / "partial.bin"), oldTime, ec);
    ASSERT_FALSE(ec);
    std::filesystem::last_write_time(ToNativeFsPath(staleTmpDir), oldTime, ec);
    ASSERT_FALSE(ec);

    (void)ddc.PruneIfNeeded();

    EXPECT_FALSE(std::filesystem::exists(ToNativeFsPath(staleTmpDir)));
    EXPECT_TRUE(std::filesystem::exists(ToNativeFsPath(freshTmpDir)));

    AssetDdcEntry stillValid;
    EXPECT_TRUE(ddc.TryLookup(key, stillValid));
}

TEST(CookDdcCatalogTransactionHardening, CookEngineEmptyUseSourceFilterAndReconcileOrphansFalsePreserveCatalog)
{
    CookTestHarness h("sky-cook-empty-filter");
    ASSERT_TRUE(WriteTextFile(h.assetsDir / "a.hdag", "keep_a"));
    ASSERT_TRUE(WriteTextFile(h.assetsDir / "b.hdag", "keep_b"));
    const auto srcA = h.db.RegisterAsset(FilePath("a.hdag"), false);
    const auto srcB = h.db.RegisterAsset(FilePath("b.hdag"), false);
    ASSERT_TRUE(srcA && srcB);

    auto engine = h.MakeEngine();
    ASSERT_TRUE(engine.Run(h.MakeOptions()).Succeeded());

    // 1. useSourceFilter = true with EMPTY sourceFilter must cook 0 sources without wiping catalog or products.
    h.dagBuilder->ResetBuildCounts();
    CookSessionOptions emptyFilter = h.MakeOptions();
    emptyFilter.useSourceFilter    = true;
    emptyFilter.sourceFilter.clear();
    emptyFilter.reconcileOrphans = true;
    const auto emptyRep          = engine.Run(emptyFilter);
    ASSERT_TRUE(emptyRep.Succeeded()) << (emptyRep.errors.empty() ? "" : emptyRep.errors.front());
    EXPECT_EQ(emptyRep.totalSources, 0u);
    EXPECT_EQ(emptyRep.builtCount, 0u);
    EXPECT_EQ(emptyRep.ddcHitCount, 0u);
    EXPECT_EQ(emptyRep.removedOrphans, 0u);
    EXPECT_EQ(h.dagBuilder->GetBuildCount(srcA->uuid), 0u);
    EXPECT_EQ(h.dagBuilder->GetBuildCount(srcB->uuid), 0u);
    EXPECT_TRUE(h.outFs->FileExist(ProductFilePath(srcA->uuid)));
    EXPECT_TRUE(h.outFs->FileExist(ProductFilePath(srcB->uuid)));

    AssetCatalog cat;
    ASSERT_TRUE(AssetCatalog::Load(h.outFs, cat));
    EXPECT_EQ(cat.AssetCount(), 2u);
    EXPECT_EQ(cat.FindPath("a.hdag"), srcA->uuid);
    EXPECT_EQ(cat.FindPath("b.hdag"), srcB->uuid);

    // 2. Plant an extra product + catalog entry, then run full cook with reconcileOrphans = false:
    // both the extra .bin file AND pre-existing catalog entry MUST be preserved!
    const Uuid extraId = Uuid::Create();
    ASSERT_TRUE(h.outFs->WriteFileExclusive(ProductFilePath(extraId), std::vector<uint8_t>{'e', 'x'}));
    AssetCatalogEntry extraEntry;
    extraEntry.uuid       = extraId;
    extraEntry.type       = "HardeningDagAsset";
    extraEntry.path       = "preexisting/extra.hdag";
    extraEntry.headerSize = 16u;
    cat.Upsert(extraEntry);
    ASSERT_TRUE(static_cast<bool>(AssetCatalog::SaveAtomic(h.outFs, cat)));

    CookSessionOptions noReconcile = h.MakeOptions();
    noReconcile.reconcileOrphans   = false;
    const auto noRecRep            = engine.Run(noReconcile);
    ASSERT_TRUE(noRecRep.Succeeded());
    EXPECT_EQ(noRecRep.removedOrphans, 0u);
    EXPECT_TRUE(h.outFs->FileExist(ProductFilePath(extraId)));
    ASSERT_TRUE(AssetCatalog::Load(h.outFs, cat));
    EXPECT_EQ(cat.AssetCount(), 3u);
    EXPECT_EQ(cat.FindPath("preexisting/extra.hdag"), extraId);

    // 3. Full cook with reconcileOrphans = true prunes both the orphan catalog entry and orphan .bin file.
    CookSessionOptions doReconcile = h.MakeOptions();
    doReconcile.reconcileOrphans   = true;
    const auto doRecRep            = engine.Run(doReconcile);
    ASSERT_TRUE(doRecRep.Succeeded());
    EXPECT_GE(doRecRep.removedOrphans, 1u);
    EXPECT_FALSE(h.outFs->FileExist(ProductFilePath(extraId)));
    ASSERT_TRUE(AssetCatalog::Load(h.outFs, cat));
    EXPECT_EQ(cat.AssetCount(), 2u);
    EXPECT_FALSE(static_cast<bool>(cat.FindPath("preexisting/extra.hdag")));
}

TEST(CookDdcCatalogTransactionHardening, ZeroSourceFullCookRejectsUnscannedAndUnmountedWipeAndSucceedsAfterScan)
{
    CookTestHarness h("sky-cook-zero-guard");
    ASSERT_TRUE(WriteTextFile(h.assetsDir / "seed.hdag", "seed_data"));
    const auto srcSeed = h.db.RegisterAsset(FilePath("seed.hdag"), false);
    ASSERT_NE(srcSeed, nullptr);

    auto seedEngine = h.MakeEngine();
    ASSERT_TRUE(seedEngine.Run(h.MakeOptions()).Succeeded());
    ASSERT_TRUE(h.outFs->FileExist(ProductFilePath(srcSeed->uuid)));

    AssetCatalog cat;
    ASSERT_TRUE(AssetCatalog::Load(h.outFs, cat));
    ASSERT_EQ(cat.AssetCount(), 1u);

    // Case 1: Unscanned database (mounted to an empty directory, RebuildCacheFromScan NOT called) refuses to wipe non-empty catalog.
    const auto emptyAssetsDir = h.projectDir / "empty_assets";
    std::error_code ec;
    std::filesystem::create_directories(emptyAssetsDir, ec);
    ASSERT_FALSE(ec);

    AssetDataBase unscannedDb;
    unscannedDb.SetLockFileSystem(h.workFs->CreateSubSystem(".sky/locks", true));
    unscannedDb.SetWorkSpaceFs(new NativeFileSystem(FilePath(emptyAssetsDir)));
    EXPECT_FALSE(unscannedDb.HasScanned());

    CookEngine         unscannedEngine(unscannedDb, h.builders, h.assets, h.builders.GetAssetDdc());
    CookSessionOptions wipeOpts = h.MakeOptions();
    wipeOpts.reconcileOrphans   = true;
    const auto unscannedRep     = unscannedEngine.Run(wipeOpts);
    EXPECT_FALSE(unscannedRep.Succeeded());
    EXPECT_FALSE(unscannedRep.catalogCommitted);
    EXPECT_FALSE(unscannedRep.errors.empty());
    EXPECT_TRUE(h.outFs->FileExist(ProductFilePath(srcSeed->uuid)));
    ASSERT_TRUE(AssetCatalog::Load(h.outFs, cat));
    EXPECT_EQ(cat.AssetCount(), 1u);

    // Case 2: Unmounted database (zero mounts) also refuses to wipe non-empty catalog.
    AssetDataBase unmountedDb;
    EXPECT_TRUE(unmountedDb.GetMounts().empty());
    CookEngine unmountedEngine(unmountedDb, h.builders, h.assets, h.builders.GetAssetDdc());
    const auto unmountedRep = unmountedEngine.Run(wipeOpts);
    EXPECT_FALSE(unmountedRep.Succeeded());
    EXPECT_FALSE(unmountedRep.catalogCommitted);
    EXPECT_TRUE(h.outFs->FileExist(ProductFilePath(srcSeed->uuid)));
    ASSERT_TRUE(AssetCatalog::Load(h.outFs, cat));
    EXPECT_EQ(cat.AssetCount(), 1u);

    // Case 3: After scanning genuinely empty directory (HasScanned() == true), zero-source cook with reconcileOrphans = true
    // succeeds cleanly, writes an empty SCAT v2 catalog, and sweeps stale .bin files.
    const auto scanReport = unscannedDb.RebuildCacheFromScan();
    ASSERT_TRUE(scanReport.Complete());
    EXPECT_TRUE(unscannedDb.HasScanned());

    const auto scannedRep = unscannedEngine.Run(wipeOpts);
    ASSERT_TRUE(scannedRep.Succeeded()) << (scannedRep.errors.empty() ? "" : scannedRep.errors.front());
    EXPECT_TRUE(scannedRep.catalogCommitted);
    EXPECT_GE(scannedRep.removedOrphans, 1u);
    EXPECT_FALSE(h.outFs->FileExist(ProductFilePath(srcSeed->uuid)));
    ASSERT_TRUE(AssetCatalog::Load(h.outFs, cat));
    EXPECT_EQ(cat.AssetCount(), 0u);
    EXPECT_EQ(cat.PathCount(), 0u);
}

TEST(CookDdcCatalogTransactionHardening, CookKeyInputArchiveFormatVersionSaltsComputeCookKey)
{
    EXPECT_GE(BINARY_ARCHIVE_FORMAT_VERSION, 2u);

    CookKeyInput base;
    EXPECT_EQ(base.archiveFormatVersion, BINARY_ARCHIVE_FORMAT_VERSION);
    base.sourceUuid          = Uuid::CreateFromString("aaaaaaaa-bbbb-4ccc-8ddd-eeeeeeeeeeee");
    base.builderId           = "TestBuilder";
    base.builderVersion      = 1u;
    base.isPlatformDependent = false;
    base.target              = "windows";
    base.sourceSha256        = AssetDdc::Sha256Hex({reinterpret_cast<const uint8_t *>("src"), 3u});

    const std::string keyDefault = AssetDdc::ComputeCookKey(base);
    ASSERT_EQ(keyDefault.size(), 64u);

    CookKeyInput v1         = base;
    v1.archiveFormatVersion = 1u;
    const std::string keyV1 = AssetDdc::ComputeCookKey(v1);
    ASSERT_EQ(keyV1.size(), 64u);

    CookKeyInput vNext         = base;
    vNext.archiveFormatVersion = BINARY_ARCHIVE_FORMAT_VERSION + 1u;
    const std::string keyVNext = AssetDdc::ComputeCookKey(vNext);
    ASSERT_EQ(keyVNext.size(), 64u);

    EXPECT_NE(keyDefault, keyV1);
    EXPECT_NE(keyDefault, keyVNext);
    EXPECT_NE(keyV1, keyVNext);
}

TEST(CookDdcCatalogTransactionHardening, CookSettingsCodecRejectsMalformedNumericsAndLosslesslyRoundTripsFloats)
{
    ScopedTypeUnregister unregister;
    auto                *ctx = SerializationContext::Get();
    ctx->Register<HardeningNumericSettings>("HardeningNumericSettings")
        .Member<&HardeningNumericSettings::i32>("i32")
        .Member<&HardeningNumericSettings::u32>("u32")
        .Member<&HardeningNumericSettings::i64>("i64")
        .Member<&HardeningNumericSettings::u64>("u64")
        .Member<&HardeningNumericSettings::f32>("f32")
        .Member<&HardeningNumericSettings::f64>("f64")
        .Member<&HardeningNumericSettings::flag>("flag")
        .Member<&HardeningNumericSettings::label>("label");
    unregister.ids.push_back(TypeInfo<HardeningNumericSettings>::RegisteredId());

    const TypeNode *type = ctx->FindTypeById(TypeInfo<HardeningNumericSettings>::RegisteredId());
    ASSERT_NE(type, nullptr);

    // 1. Reject locale commas, hex floats, nan/inf, underflow/overflow, and whitespace without mutating caller Any.
    const std::vector<std::string> invalidFloatTokens = {
        "1,5",
        "0,25",
        "0x1p0",
        "0X1.8p+1",
        "-0x1p-2",
        "nan",
        "NaN",
        "-nan",
        "inf",
        "+inf",
        "-inf",
        "infinity",
        "INFINITY",
        "1e-400",
        "-1e-400",
        "1e400",
        "-1e400",
        " 1.5",
        "1.5 ",
        "\t1.5",
        "1.5\n",
        "1.5f",
        "abc",
        "",
    };

    for (const auto &tok : invalidFloatTokens) {
        SCOPED_TRACE("f64:" + tok);
        HardeningNumericSettings sentinel;
        sentinel.f32 = 1.25f;
        sentinel.f64 = 3.5;
        Any         inst(sentinel);
        std::string err;

        EXPECT_FALSE(cook_settings::ApplyOverrideMap(type, {{"f64", tok}}, inst, err));
        EXPECT_FALSE(err.empty());
        EXPECT_EQ(*inst.GetAsConst<HardeningNumericSettings>(), sentinel);

        err.clear();
        EXPECT_FALSE(cook_settings::ApplyOverrideMap(type, {{"f32", tok}}, inst, err));
        EXPECT_FALSE(err.empty());
        EXPECT_EQ(*inst.GetAsConst<HardeningNumericSettings>(), sentinel);
    }

    // Float-specific non-zero underflow (1e-50 < FLT_TRUE_MIN) and overflow (1e50 > FLT_MAX) must also fail.
    for (const auto &tok : std::vector<std::string>{"1e-50", "-1e-50", "1e50", "-1e50"}) {
        SCOPED_TRACE("f32-range:" + tok);
        HardeningNumericSettings sentinel;
        sentinel.f32 = 2.5f;
        Any         inst(sentinel);
        std::string err;
        EXPECT_FALSE(cook_settings::ApplyOverrideMap(type, {{"f32", tok}}, inst, err));
        EXPECT_EQ(*inst.GetAsConst<HardeningNumericSettings>(), sentinel);
    }

    // Invalid integer tokens must fail cleanly without mutating caller Any.
    const std::vector<std::string> invalidIntTokens = {" 42", "42 ", "0x10", "1.0", "42abc", "", "99999999999999999999999999"};
    for (const auto &tok : invalidIntTokens) {
        SCOPED_TRACE("int:" + tok);
        HardeningNumericSettings sentinel;
        Any                      inst(sentinel);
        std::string              err;
        EXPECT_FALSE(cook_settings::ApplyOverrideMap(type, {{"i32", tok}}, inst, err));
        EXPECT_EQ(*inst.GetAsConst<HardeningNumericSettings>(), sentinel);
        EXPECT_FALSE(cook_settings::ApplyOverrideMap(type, {{"u32", tok}}, inst, err));
        EXPECT_EQ(*inst.GetAsConst<HardeningNumericSettings>(), sentinel);
    }
    {
        HardeningNumericSettings sentinel;
        Any                      inst(sentinel);
        std::string              err;
        EXPECT_FALSE(cook_settings::ApplyOverrideMap(type, {{"u32", "-1"}}, inst, err));
        EXPECT_FALSE(cook_settings::ApplyOverrideMap(type, {{"u64", "-1"}}, inst, err));
        EXPECT_EQ(*inst.GetAsConst<HardeningNumericSettings>(), sentinel);
    }

    // 2. Lossless round-trip of finite float and double values through Diff -> ApplyOverrideMap & SerializeCanonicalBytes.
    const std::vector<std::pair<float, double>> finitePairs = {
        {0.0f, 0.0},
        {1.0f, -1.0},
        {0.1f, 0.1},
        {0.3f, 0.3},
        {-1.2345678f, 3.141592653589793},
        {1e-7f, -1e-100},
        {16777215.0f, 1e100},
        {std::numeric_limits<float>::max(), std::numeric_limits<double>::max()},
        {std::numeric_limits<float>::min(), std::numeric_limits<double>::min()},
    };

    const Any baseline(HardeningNumericSettings{});
    for (const auto &[fv, dv] : finitePairs) {
        HardeningNumericSettings edited;
        edited.f32 = fv;
        edited.f64 = dv;
        edited.i32 = -123456789;
        edited.u64 = 18446744073709551615ULL;

        const Any  editedAny(edited);
        const auto diff = cook_settings::Diff(type, baseline, editedAny);
        Any        reconstructed(HardeningNumericSettings{});
        std::string err;
        ASSERT_TRUE(cook_settings::ApplyOverrideMap(type, diff, reconstructed, err)) << err;

        const auto *got = reconstructed.GetAsConst<HardeningNumericSettings>();
        ASSERT_NE(got, nullptr);
        EXPECT_EQ(got->f32, fv);
        EXPECT_EQ(got->f64, dv);
        EXPECT_EQ(got->i32, edited.i32);
        EXPECT_EQ(got->u64, edited.u64);

        std::vector<uint8_t> bytesExpected;
        std::vector<uint8_t> bytesGot;
        ASSERT_TRUE(cook_settings::SerializeCanonicalBytes(type, editedAny, bytesExpected));
        ASSERT_TRUE(cook_settings::SerializeCanonicalBytes(type, reconstructed, bytesGot));
        EXPECT_EQ(bytesGot, bytesExpected);
    }

    // 3. CookConfig::GetTargetSettings -> ApplyOverrideMap preserves full double precision.
    CookConfig cfg;
    ASSERT_TRUE(cfg.Parse(R"({"targets":{"windows":{}}})"));
    const std::string cookJson = R"({"settings":{"windows":{"f64":3.141592653589793,"f32":0.1}}})";
    const auto        overrides = cfg.GetTargetSettings(cookJson, "windows");
    Any               fromCfg(HardeningNumericSettings{});
    std::string       cfgErr;
    ASSERT_TRUE(cook_settings::ApplyOverrideMap(type, overrides, fromCfg, cfgErr)) << cfgErr;
    EXPECT_EQ(fromCfg.GetAsConst<HardeningNumericSettings>()->f64, 3.141592653589793);
    EXPECT_EQ(fromCfg.GetAsConst<HardeningNumericSettings>()->f32, 0.1f);
}

TEST(CookDdcCatalogTransactionHardening, ResolveLockFileSystemAnchorsUppercaseNestedAssetsAndNeverCreatesTempDotSky)
{
    // 1. Uppercase "Assets" directory anchors locks to ws/.sky/locks and shares lock identity.
    {
        ScopedTempDir tmp("sky-lock-upper-assets");
        const auto    ws        = tmp.root / "ws";
        const auto    assetsDir = ws / "Assets";
        const auto    matDir    = assetsDir / "materials";
        const auto    locksDir  = ws / ".sky" / "locks";
        std::error_code ec;
        std::filesystem::create_directories(matDir, ec);
        ASSERT_FALSE(ec);

        FileSystemPtr assetsFs = new NativeFileSystem(FilePath(assetsDir));
        AssetDataBase db;
        db.SetWorkSpaceFs(assetsFs);

        const std::vector<uint8_t> bytes{'u', 'p', 'p', 'e', 'r'};
        ASSERT_TRUE(static_cast<bool>(db.CreateAsset("workspace", FilePath("materials/a.mat"), bytes)));

        EXPECT_TRUE(HasAnyRegularFileUnder(locksDir));
        EXPECT_FALSE(HasAnySkyOrLockUnder(assetsDir));

        FileSystemPtr matFs = new NativeFileSystem(FilePath(matDir));
        std::string   beforeManifest;
        ASSERT_TRUE(matFs->OpenFile("assets.jsonl")->ReadString(beforeManifest));
        const std::vector<SourceGroupFile> grp = {{"a.mat", bytes}, {"assets.jsonl", {beforeManifest.begin(), beforeManifest.end()}}};

        {
            FileLockPtr held;
            ASSERT_TRUE(db.AcquireDirectoryLock("workspace", FilePath("materials"), held));
            EXPECT_EQ(PublishSourceGroup(matFs, grp, beforeManifest).error, ProductError::Busy);
        }
        ASSERT_TRUE(static_cast<bool>(PublishSourceGroup(matFs, grp, beforeManifest)));
        EXPECT_FALSE(HasAnySkyOrLockUnder(assetsDir));
    }

    // 2. Nested ws/assets/props/assets/sub anchors to OUTERMOST ws/.sky/locks (not inner assets/).
    {
        ScopedTempDir tmp("sky-lock-nested-assets");
        const auto    ws        = tmp.root / "ws";
        const auto    assetsDir = ws / "assets";
        const auto    nestedDir = assetsDir / "props" / "assets" / "sub";
        const auto    locksDir  = ws / ".sky" / "locks";
        std::error_code ec;
        std::filesystem::create_directories(nestedDir, ec);
        ASSERT_FALSE(ec);

        FileSystemPtr assetsFs = new NativeFileSystem(FilePath(assetsDir));
        AssetDataBase db;
        db.SetWorkSpaceFs(assetsFs);

        const std::vector<uint8_t> bytes{'n', 'e', 's', 't'};
        ASSERT_TRUE(static_cast<bool>(db.CreateAsset("workspace", FilePath("props/assets/sub/item.mat"), bytes)));

        EXPECT_TRUE(HasAnyRegularFileUnder(locksDir));
        EXPECT_FALSE(std::filesystem::exists(assetsDir / "props" / ".sky"));
        EXPECT_FALSE(std::filesystem::exists(assetsDir / "props" / "assets" / ".sky"));
        EXPECT_FALSE(HasAnySkyOrLockUnder(assetsDir));

        FileSystemPtr subFs = new NativeFileSystem(FilePath(nestedDir));
        std::string   beforeManifest;
        ASSERT_TRUE(subFs->OpenFile("assets.jsonl")->ReadString(beforeManifest));
        const std::vector<SourceGroupFile> grp = {{"item.mat", bytes}, {"assets.jsonl", {beforeManifest.begin(), beforeManifest.end()}}};

        {
            FileLockPtr held;
            ASSERT_TRUE(db.AcquireDirectoryLock("workspace", FilePath("props/assets/sub"), held));
            EXPECT_EQ(PublishSourceGroup(subFs, grp, beforeManifest).error, ProductError::Busy);
        }
        ASSERT_TRUE(static_cast<bool>(PublishSourceGroup(subFs, grp, beforeManifest)));
        EXPECT_FALSE(std::filesystem::exists(assetsDir / "props" / ".sky"));
        EXPECT_FALSE(HasAnySkyOrLockUnder(assetsDir));
    }

    // 3. Standalone temp directory directly under temp_directory_path() NEVER creates <tempDir>/.sky
    // and shares identical canonical lock identity between AssetDataBase and SourceGroup.
    {
        std::error_code ec;
        const auto      tempRoot          = std::filesystem::temp_directory_path(ec);
        ASSERT_FALSE(ec);
        const bool      tempDotSkyExisted = std::filesystem::exists(ToNativeFsPath(tempRoot / ".sky"), ec);

        ScopedTempDir standalone("sky-standalone-lock");
        FileSystemPtr rootFs = new NativeFileSystem(FilePath(standalone.root));
        AssetDataBase db;
        db.SetWorkSpaceFs(rootFs);

        const std::vector<uint8_t> bytes{'s', 't', 'a', 'n', 'd'};
        ASSERT_TRUE(static_cast<bool>(db.CreateAsset("workspace", FilePath("solo.mat"), bytes)));

        std::string beforeManifest;
        ASSERT_TRUE(rootFs->OpenFile("assets.jsonl")->ReadString(beforeManifest));
        const std::vector<SourceGroupFile> grp = {{"solo.mat", bytes}, {"assets.jsonl", {beforeManifest.begin(), beforeManifest.end()}}};

        // Pass equivalent path with trailing "/." to also exercise canonical lock identity matching.
        FileSystemPtr dotFs = new NativeFileSystem(FilePath(standalone.root / "."));
        {
            FileLockPtr held;
            ASSERT_TRUE(db.AcquireDirectoryLock("workspace", FilePath(""), held));
            EXPECT_EQ(PublishSourceGroup(dotFs, grp, beforeManifest).error, ProductError::Busy);
        }
        ASSERT_TRUE(static_cast<bool>(PublishSourceGroup(dotFs, grp, beforeManifest)));

        if (!tempDotSkyExisted) {
            EXPECT_FALSE(std::filesystem::exists(ToNativeFsPath(tempRoot / ".sky"), ec));
        }
    }
}

TEST(CookDdcCatalogTransactionHardening, ProjectDescriptorLosslessRoundTripOfStringsObjectsDisabledAndExtraJson)
{
    ScopedTempDir tmp("sky-projdesc-roundtrip");
    const auto    inPath  = tmp.root / "project.skyproj";
    const auto    outPath = tmp.root / "project_roundtrip.skyproj";

    const std::string inputJson = R"({
  "id": "proj-rt-001",
  "name": "RoundTripProject",
  "engineVersion": "0.1.0",
  "defaultScene": "assets/scenes/main.world",
  "settings": {
    "rhi": "metal",
    "versionName": "2.4.1",
    "versionCode": 42
  },
  "modules": [
    "CoreMod",
    {
      "id": "DisabledMod",
      "enabled": false,
      "priority": 7
    }
  ],
  "plugins": [
    "Terrain",
    {
      "id": "foo",
      "enabled": false,
      "custom": {
        "k": 1,
        "tags": ["a", "b"]
      }
    },
    {
      "id": "EnabledObj",
      "enabled": true,
      "flag": true
    }
  ],
  "resourceModules": [
    "plugins/custom/resources.json"
  ]
})";
    ASSERT_TRUE(WriteTextFile(inPath, inputJson));

    ProjectDescriptor desc;
    ASSERT_TRUE(desc.Read(inPath.string()));
    EXPECT_EQ(desc.id, "proj-rt-001");
    EXPECT_EQ(desc.name, "RoundTripProject");
    EXPECT_EQ(desc.engineVersion, "0.1.0");
    EXPECT_EQ(desc.defaultScene, "assets/scenes/main.world");
    EXPECT_EQ(desc.rhi, "metal");
    EXPECT_EQ(desc.versionName, "2.4.1");
    EXPECT_EQ(desc.versionCode, 42);
    EXPECT_EQ(desc.resourceModules, (std::vector<std::string>{"plugins/custom/resources.json"}));

    ASSERT_EQ(desc.modules.size(), 2u);
    EXPECT_EQ(desc.modules[0].id, "CoreMod");
    EXPECT_TRUE(desc.modules[0].enabled);
    EXPECT_FALSE(desc.modules[0].fromObject);
    EXPECT_TRUE(desc.modules[0].extraJson.empty());
    EXPECT_EQ(desc.modules[1].id, "DisabledMod");
    EXPECT_FALSE(desc.modules[1].enabled);
    EXPECT_TRUE(desc.modules[1].fromObject);
    EXPECT_FALSE(desc.modules[1].extraJson.empty());

    ASSERT_EQ(desc.plugins.size(), 3u);
    EXPECT_EQ(desc.plugins[0].id, "Terrain");
    EXPECT_TRUE(desc.plugins[0].enabled);
    EXPECT_FALSE(desc.plugins[0].fromObject);
    EXPECT_EQ(desc.plugins[1].id, "foo");
    EXPECT_FALSE(desc.plugins[1].enabled);
    EXPECT_TRUE(desc.plugins[1].fromObject);
    EXPECT_FALSE(desc.plugins[1].extraJson.empty());
    EXPECT_EQ(desc.plugins[2].id, "EnabledObj");
    EXPECT_TRUE(desc.plugins[2].enabled);
    EXPECT_TRUE(desc.plugins[2].fromObject);

    EXPECT_EQ(desc.EnabledModules(), (std::vector<std::string>{"CoreMod"}));
    EXPECT_EQ(desc.EnabledPlugins(), (std::vector<std::string>{"Terrain", "EnabledObj"}));
    EXPECT_EQ(desc.DisabledPlugins(), (std::vector<std::string>{"foo"}));

    // Write and re-read: every entry (including disabled entries and nested custom JSON) survives losslessly.
    ASSERT_TRUE(desc.Write(outPath.string()));

    ProjectDescriptor desc2;
    ASSERT_TRUE(desc2.Read(outPath.string()));
    EXPECT_EQ(desc2.id, desc.id);
    EXPECT_EQ(desc2.name, desc.name);
    EXPECT_EQ(desc2.rhi, desc.rhi);
    EXPECT_EQ(desc2.versionCode, desc.versionCode);
    EXPECT_EQ(desc2.modules, desc.modules);
    EXPECT_EQ(desc2.plugins, desc.plugins);
    EXPECT_EQ(desc2.EnabledModules(), desc.EnabledModules());
    EXPECT_EQ(desc2.EnabledPlugins(), desc.EnabledPlugins());
    EXPECT_EQ(desc2.DisabledPlugins(), desc.DisabledPlugins());

    // Inspect serialized JSON structure: string entries stay strings, object entries preserve custom fields.
    std::string writtenText;
    ASSERT_TRUE(ReadTextFile(outPath, writtenText));
    rapidjson::Document doc;
    doc.Parse(writtenText.c_str(), writtenText.size());
    ASSERT_FALSE(doc.HasParseError());
    ASSERT_TRUE(doc.IsObject());
    ASSERT_TRUE(doc.HasMember("plugins") && doc["plugins"].IsArray() && doc["plugins"].Size() == 3u);
    EXPECT_TRUE(doc["plugins"][0].IsString());
    EXPECT_STREQ(doc["plugins"][0].GetString(), "Terrain");

    ASSERT_TRUE(doc["plugins"][1].IsObject());
    EXPECT_STREQ(doc["plugins"][1]["id"].GetString(), "foo");
    EXPECT_FALSE(doc["plugins"][1]["enabled"].GetBool());
    ASSERT_TRUE(doc["plugins"][1].HasMember("custom") && doc["plugins"][1]["custom"].IsObject());
    EXPECT_EQ(doc["plugins"][1]["custom"]["k"].GetInt(), 1);
    ASSERT_TRUE(doc["plugins"][1]["custom"]["tags"].IsArray() && doc["plugins"][1]["custom"]["tags"].Size() == 2u);
    EXPECT_STREQ(doc["plugins"][1]["custom"]["tags"][0].GetString(), "a");
    EXPECT_STREQ(doc["plugins"][1]["custom"]["tags"][1].GetString(), "b");

    ASSERT_TRUE(doc["plugins"][2].IsObject());
    EXPECT_STREQ(doc["plugins"][2]["id"].GetString(), "EnabledObj");
    EXPECT_TRUE(doc["plugins"][2]["enabled"].GetBool());
    EXPECT_TRUE(doc["plugins"][2]["flag"].GetBool());
}

TEST(CookDdcCatalogTransactionHardening, ProjectDescriptorTransactionalReadPreservesPriorStateOnMalformedInputs)
{
    ScopedTempDir tmp("sky-projdesc-malformed");
    const auto    goodPath = tmp.root / "good.skyproj";
    ASSERT_TRUE(WriteTextFile(goodPath, R"({
      "id": "good-id",
      "name": "GoodProject",
      "engineVersion": "0.1.0",
      "defaultScene": "assets/good.world",
      "settings": {"rhi": "vulkan", "versionName": "1.2", "versionCode": 9},
      "modules": ["ModA"],
      "plugins": ["PlugA", {"id": "PlugB", "enabled": false, "extra": 5}]
    })"));

    ProjectDescriptor live;
    ASSERT_TRUE(live.Read(goodPath.string()));
    const ProjectDescriptor snapshot = live;

    // Missing file preserves prior state.
    EXPECT_FALSE(live.Read((tmp.root / "missing.skyproj").string()));
    EXPECT_EQ(live.id, snapshot.id);
    EXPECT_EQ(live.name, snapshot.name);
    EXPECT_EQ(live.filePath, snapshot.filePath);
    EXPECT_EQ(live.plugins, snapshot.plugins);

    const std::vector<std::pair<std::string, std::string>> badCases = {
        {"broken_json", "{not-json"},
        {"root_array", "[]"},
        {"plugins_string", R"({"name":"x","plugins":"Terrain"})"},
        {"plugins_object", R"({"name":"x","plugins":{"id":"Terrain"}})"},
        {"modules_int", R"({"name":"x","modules":123})"},
        {"missing_id", R"({"name":"x","plugins":[{"enabled":false}]})"},
        {"name_only_object", R"({"name":"x","plugins":[{"name":"foo","enabled":false}]})"},
        {"empty_string_entry", R"({"name":"x","plugins":[""]})"},
        {"empty_id_object", R"({"name":"x","plugins":[{"id":""}]})"},
        {"non_string_id", R"({"name":"x","plugins":[{"id":42}]})"},
        {"non_bool_enabled_str", R"({"name":"x","plugins":[{"id":"foo","enabled":"false"}]})"},
        {"non_bool_enabled_int", R"({"name":"x","plugins":[{"id":"foo","enabled":0}]})"},
        {"non_bool_enabled_null", R"({"name":"x","plugins":[{"id":"foo","enabled":null}]})"},
        {"primitive_element_int", R"({"name":"x","plugins":[123]})"},
        {"primitive_element_null", R"({"name":"x","modules":[null]})"},
        {"nested_array_element", R"({"name":"x","plugins":[["foo"]]})"},
    };

    for (const auto &[label, json] : badCases) {
        SCOPED_TRACE(label);
        const auto badPath = tmp.root / (label + ".skyproj");
        ASSERT_TRUE(WriteTextFile(badPath, json));
        EXPECT_FALSE(live.Read(badPath.string()));

        // Prior valid ProjectDescriptor state MUST remain 100% untouched.
        EXPECT_EQ(live.id, snapshot.id);
        EXPECT_EQ(live.name, snapshot.name);
        EXPECT_EQ(live.defaultScene, snapshot.defaultScene);
        EXPECT_EQ(live.versionCode, snapshot.versionCode);
        EXPECT_EQ(live.filePath, snapshot.filePath);
        EXPECT_EQ(live.modules, snapshot.modules);
        EXPECT_EQ(live.plugins, snapshot.plugins);
        EXPECT_EQ(live.EnabledPlugins(), snapshot.EnabledPlugins());
        EXPECT_EQ(live.DisabledPlugins(), snapshot.DisabledPlugins());
    }

    // Write rejects malformed extraJson (syntax error or non-object JSON).
    ProjectDescriptor badWrite = snapshot;
    badWrite.plugins.push_back(ProjectEntryRef{.id = "bad_extra", .enabled = true, .fromObject = true, .extraJson = "{broken"});
    EXPECT_FALSE(badWrite.Write((tmp.root / "bad_write_1.skyproj").string()));

    badWrite.plugins.back().extraJson = "[1,2,3]";
    EXPECT_FALSE(badWrite.Write((tmp.root / "bad_write_2.skyproj").string()));
}

TEST(CookDdcCatalogTransactionHardening, SubsetCookIncludesUpstreamKeyAndInvalidatesWhenUpstreamChanges)
{
    CookTestHarness h("sky-cook-subset-key");
    ASSERT_TRUE(WriteTextFile(h.assetsDir / "a.hdag", "alpha_v1"));
    ASSERT_TRUE(WriteTextFile(h.assetsDir / "b.hdag", "dep:a.hdag\nbeta_body"));

    const auto srcA = h.db.RegisterAsset(FilePath("a.hdag"), false);
    const auto srcB = h.db.RegisterAsset(FilePath("b.hdag"), false);
    ASSERT_TRUE(srcA && srcB);

    auto engine = h.MakeEngine();

    const auto full1 = engine.Run(h.MakeOptions());
    ASSERT_TRUE(full1.Succeeded()) << (full1.errors.empty() ? "" : full1.errors.front());
    ASSERT_EQ(full1.builtCount, 2u);
    ASSERT_TRUE(full1.cookKeys.contains(srcA->uuid));
    ASSERT_TRUE(full1.cookKeys.contains(srcB->uuid));
    const std::string keyB_v1 = full1.cookKeys.at(srcB->uuid);

    std::string cookedB;
    ASSERT_TRUE(ReadCookedDagPayload(h.assets, srcB->uuid, "windows", cookedB));
    EXPECT_NE(cookedB.find("alpha_v1"), std::string::npos);

    h.dagBuilder->ResetBuildCounts();
    auto subsetSame            = h.MakeOptions();
    subsetSame.useSourceFilter = true;
    subsetSame.sourceFilter    = {srcB->uuid};
    const auto subHit          = engine.Run(subsetSame);
    ASSERT_TRUE(subHit.Succeeded()) << (subHit.errors.empty() ? "" : subHit.errors.front());
    ASSERT_TRUE(subHit.cookKeys.contains(srcB->uuid));
    EXPECT_EQ(subHit.cookKeys.at(srcB->uuid), keyB_v1);
    EXPECT_EQ(subHit.ddcHitCount, 1u);
    EXPECT_EQ(subHit.builtCount, 0u);
    EXPECT_EQ(h.dagBuilder->GetBuildCount(srcB->uuid), 0u);

    ASSERT_TRUE(h.db.WriteSource(srcA->uuid, "alpha_v2"));
    auto subsetA            = h.MakeOptions();
    subsetA.useSourceFilter = true;
    subsetA.sourceFilter    = {srcA->uuid};
    const auto recookA      = engine.Run(subsetA);
    ASSERT_TRUE(recookA.Succeeded()) << (recookA.errors.empty() ? "" : recookA.errors.front());
    EXPECT_EQ(recookA.builtCount, 1u);

    h.dagBuilder->ResetBuildCounts();
    auto subsetB            = h.MakeOptions();
    subsetB.useSourceFilter = true;
    subsetB.sourceFilter    = {srcB->uuid};
    const auto recookB      = engine.Run(subsetB);
    ASSERT_TRUE(recookB.Succeeded()) << (recookB.errors.empty() ? "" : recookB.errors.front());
    ASSERT_TRUE(recookB.cookKeys.contains(srcB->uuid));
    EXPECT_NE(recookB.cookKeys.at(srcB->uuid), keyB_v1);
    EXPECT_EQ(recookB.ddcHitCount, 0u);
    EXPECT_EQ(recookB.builtCount, 1u);
    EXPECT_EQ(h.dagBuilder->GetBuildCount(srcB->uuid), 1u);

    ASSERT_TRUE(ReadCookedDagPayload(h.assets, srcB->uuid, "windows", cookedB));
    EXPECT_NE(cookedB.find("alpha_v2"), std::string::npos);
    EXPECT_EQ(cookedB.find("alpha_v1"), std::string::npos);
}

TEST(CookDdcCatalogTransactionHardening, TransitiveChainSubsetAndPrefixCookPropagateRootCookKeyChanges)
{
    CookTestHarness h("sky-cook-transitive-subset");
    ASSERT_TRUE(WriteTextFile(h.assetsDir / "dir_a" / "a.hdag", "root_v1"));
    ASSERT_TRUE(WriteTextFile(h.assetsDir / "dir_b" / "b.hdag", "dep:dir_a/a.hdag\nmid_body"));
    ASSERT_TRUE(WriteTextFile(h.assetsDir / "dir_c" / "c.hdag", "dep:dir_b/b.hdag\nleaf_body"));

    const auto srcA = h.db.RegisterAsset(FilePath("dir_a/a.hdag"), false);
    const auto srcB = h.db.RegisterAsset(FilePath("dir_b/b.hdag"), false);
    const auto srcC = h.db.RegisterAsset(FilePath("dir_c/c.hdag"), false);
    ASSERT_TRUE(srcA && srcB && srcC);

    auto       engine         = h.MakeEngine();
    const auto full1          = engine.Run(h.MakeOptions());
    ASSERT_TRUE(full1.Succeeded()) << (full1.errors.empty() ? "" : full1.errors.front());
    const std::string keyC_v1 = full1.cookKeys.at(srcC->uuid);

    ASSERT_TRUE(h.db.WriteSource(srcA->uuid, "root_v2"));
    auto optsAB            = h.MakeOptions();
    optsAB.useSourceFilter = true;
    optsAB.sourceFilter    = {srcA->uuid, srcB->uuid};
    ASSERT_TRUE(engine.Run(optsAB).Succeeded());

    h.dagBuilder->ResetBuildCounts();
    auto optsC         = h.MakeOptions();
    optsC.sourcePrefix = "dir_c/";
    const auto repC    = engine.Run(optsC);
    ASSERT_TRUE(repC.Succeeded()) << (repC.errors.empty() ? "" : repC.errors.front());
    ASSERT_TRUE(repC.cookKeys.contains(srcC->uuid));
    EXPECT_NE(repC.cookKeys.at(srcC->uuid), keyC_v1);
    EXPECT_EQ(repC.ddcHitCount, 0u);
    EXPECT_EQ(repC.builtCount, 1u);

    std::string cookedC;
    ASSERT_TRUE(ReadCookedDagPayload(h.assets, srcC->uuid, "windows", cookedC));
    EXPECT_NE(cookedC.find("root_v2"), std::string::npos);
    EXPECT_EQ(cookedC.find("root_v1"), std::string::npos);
}

TEST(CookDdcCatalogTransactionHardening, WaveFailurePropagatesBlocksDownstreamAndPreventsDdcPoisoning)
{
    CookTestHarness h("sky-cook-wave-fail");
    ASSERT_TRUE(WriteTextFile(h.assetsDir / "a.hdag", "payload_v1"));
    ASSERT_TRUE(WriteTextFile(h.assetsDir / "b.hdag", "dep:a.hdag\nconsumer_body"));

    const auto srcA = h.db.RegisterAsset(FilePath("a.hdag"), false);
    const auto srcB = h.db.RegisterAsset(FilePath("b.hdag"), false);
    ASSERT_TRUE(srcA && srcB);

    auto engine = h.MakeEngine();
    ASSERT_TRUE(engine.Run(h.MakeOptions()).Succeeded());
    ASSERT_TRUE(h.outFs->FileExist(ProductFilePath(srcA->uuid)));

    ASSERT_TRUE(h.db.WriteSource(srcA->uuid, "payload_v2"));
    h.dagBuilder->ResetBuildCounts();
    h.dagBuilder->SetFailUuid(srcA->uuid, true);

    std::mutex                     cbMutex;
    std::unordered_map<Uuid, bool> finishedOk;
    auto                           failOpts = h.MakeOptions();
    failOpts.onSourceFinished = [&](const Uuid &id, const std::string &, bool ok, bool, const std::string &) {
        std::lock_guard<std::mutex> lock(cbMutex);
        finishedOk[id] = ok;
    };

    const auto failedRep = engine.Run(failOpts);
    EXPECT_FALSE(failedRep.Succeeded());
    EXPECT_GE(failedRep.failedCount, 2u);
    EXPECT_EQ(h.dagBuilder->GetBuildCount(srcA->uuid), 1u);
    EXPECT_EQ(h.dagBuilder->GetBuildCount(srcB->uuid), 0u);
    ASSERT_TRUE(finishedOk.contains(srcA->uuid));
    ASSERT_TRUE(finishedOk.contains(srcB->uuid));
    EXPECT_FALSE(finishedOk.at(srcA->uuid));
    EXPECT_FALSE(finishedOk.at(srcB->uuid));

    if (failedRep.cookKeys.contains(srcB->uuid)) {
        AssetDdcEntry poisoned;
        EXPECT_FALSE(h.builders.GetAssetDdc().TryLookup(failedRep.cookKeys.at(srcB->uuid), poisoned));
    }

    h.dagBuilder->SetFailUuid(srcA->uuid, false);
    h.dagBuilder->ResetBuildCounts();
    const auto recoveredRep = engine.Run(h.MakeOptions());
    ASSERT_TRUE(recoveredRep.Succeeded()) << (recoveredRep.errors.empty() ? "" : recoveredRep.errors.front());
    EXPECT_EQ(recoveredRep.ddcHitCount, 0u);
    EXPECT_EQ(recoveredRep.builtCount, 2u);
    EXPECT_EQ(h.dagBuilder->GetBuildCount(srcB->uuid), 1u);

    std::string cookedB;
    ASSERT_TRUE(ReadCookedDagPayload(h.assets, srcB->uuid, "windows", cookedB));
    EXPECT_NE(cookedB.find("payload_v2"), std::string::npos);
    EXPECT_EQ(cookedB.find("payload_v1"), std::string::npos);
}

TEST(CookDdcCatalogTransactionHardening, MultiWaveTransitiveFailureBlocksChainWhileIndependentBranchCompletes)
{
    CookTestHarness h("sky-cook-multiwave-fail");
    ASSERT_TRUE(WriteTextFile(h.assetsDir / "a.hdag", "a_v1"));
    ASSERT_TRUE(WriteTextFile(h.assetsDir / "b.hdag", "dep:a.hdag\nb_body"));
    ASSERT_TRUE(WriteTextFile(h.assetsDir / "c.hdag", "dep:b.hdag\nc_body"));
    ASSERT_TRUE(WriteTextFile(h.assetsDir / "d.hdag", "d_v1"));

    const auto srcA = h.db.RegisterAsset(FilePath("a.hdag"), false);
    const auto srcB = h.db.RegisterAsset(FilePath("b.hdag"), false);
    const auto srcC = h.db.RegisterAsset(FilePath("c.hdag"), false);
    const auto srcD = h.db.RegisterAsset(FilePath("d.hdag"), false);
    ASSERT_TRUE(srcA && srcB && srcC && srcD);

    auto engine = h.MakeEngine();
    ASSERT_TRUE(engine.Run(h.MakeOptions()).Succeeded());

    ASSERT_TRUE(h.db.WriteSource(srcA->uuid, "a_v2"));
    ASSERT_TRUE(h.db.WriteSource(srcD->uuid, "d_v2"));
    h.dagBuilder->ResetBuildCounts();
    h.dagBuilder->SetFailUuid(srcA->uuid, true);

    const auto rep = engine.Run(h.MakeOptions());
    EXPECT_FALSE(rep.Succeeded());
    EXPECT_EQ(rep.failedCount, 3u);
    EXPECT_EQ(h.dagBuilder->GetBuildCount(srcB->uuid), 0u);
    EXPECT_EQ(h.dagBuilder->GetBuildCount(srcC->uuid), 0u);
    EXPECT_EQ(h.dagBuilder->GetBuildCount(srcD->uuid), 1u);

    std::string cookedD;
    ASSERT_TRUE(ReadCookedDagPayload(h.assets, srcD->uuid, "windows", cookedD));
    EXPECT_NE(cookedD.find("d_v2"), std::string::npos);

    EXPECT_TRUE(h.outFs->FileExist(ProductFilePath(srcA->uuid)));
    EXPECT_TRUE(h.outFs->FileExist(ProductFilePath(srcB->uuid)));
    EXPECT_TRUE(h.outFs->FileExist(ProductFilePath(srcC->uuid)));
}

TEST(CookDdcCatalogTransactionHardening, AssetDdcTryLookupDetectsSilentBulkOnlyBitFlipInLocalAndMirror)
{
    ScopedTempDir       tmp("sky-ddc-bulk-corrupt");
    const auto          localDir  = tmp.root / "local_ddc";
    const auto          mirrorDir = tmp.root / "mirror_ddc";
    NativeFileSystemPtr scratchFs = NativeFileSystem::Create(FilePath(tmp.root / "scratch"));

    for (const bool compressHeader : {false, true}) {
        SCOPED_TRACE(compressHeader ? "compressed-header" : "uncompressed-header");
        const Uuid           assetId = Uuid::Create();
        const std::string    header(1024u, 'H');
        std::vector<uint8_t> bulk(4096u, 0u);
        for (size_t i = 0; i < bulk.size(); ++i) {
            bulk[i] = static_cast<uint8_t>((i * 23u + 11u) & 0xFFu);
        }

        std::vector<uint8_t>   blob;
        AssetProductInspection insp;
        ASSERT_TRUE(MakeSprdBlobWithBulk(assetId, header, bulk, compressHeader, blob, insp, scratchFs));
        ASSERT_EQ(insp.bulkSize, bulk.size());
        ASSERT_GE(insp.bulkOffset, ASSET_PRODUCT_HEADER_BYTES);

        const std::string key = AssetDdc::Sha256Hex({reinterpret_cast<const uint8_t *>(assetId.data), sizeof(Uuid)});
        AssetDdcEntry     entry;
        entry.cookKey    = key;
        entry.sourceUuid = assetId;
        entry.products   = {{assetId, insp.type, "textures/bulk.tex", insp.flags, insp.headerSize, insp.bulkSize, insp.checksum, insp.bulkChecksum,
                             {}, {}}};

        AssetDdc localDdc(MakeDdcConfig(localDir));
        ASSERT_TRUE(localDdc.Store(entry, {{assetId, blob}}));

        AssetDdcEntry cleanHit;
        ASSERT_TRUE(localDdc.TryLookup(key, cleanHit));

        const auto cachedBin = localDir / "v1" / key.substr(0u, 2u) / key / (assetId.ToString() + ".bin");
        ASSERT_TRUE(std::filesystem::exists(cachedBin));
        const uint64_t sizeBefore = std::filesystem::file_size(cachedBin);
        ASSERT_TRUE(FlipByteInFile(cachedBin, static_cast<size_t>(insp.bulkOffset + insp.bulkSize / 2u)));
        ASSERT_EQ(std::filesystem::file_size(cachedBin), sizeBefore);

        AssetProductInspection headerOnly;
        const FilePtr          cachedBinFile = new NativeFile(FilePath(cachedBin));
        ASSERT_TRUE(ProductCodec::ReadPrefixAndHeader(cachedBinFile, assetId, headerOnly));
        EXPECT_EQ(headerOnly.checksum, insp.checksum);
        EXPECT_EQ(headerOnly.bulkChecksum, insp.bulkChecksum);

        AssetDdcEntry badHit;
        EXPECT_FALSE(localDdc.TryLookup(key, badHit));
        EXPECT_GE(localDdc.GetStats().recoveries, 1u);
        EXPECT_FALSE(std::filesystem::exists(cachedBin.parent_path()));
    }

    const Uuid             mirrorId = Uuid::Create();
    std::vector<uint8_t>   mirrorBulk(2048u, 0x3Cu);
    std::vector<uint8_t>   mirrorBlob;
    AssetProductInspection mirrorInsp;
    ASSERT_TRUE(MakeSprdBlobWithBulk(mirrorId, "mirror-hdr", mirrorBulk, false, mirrorBlob, mirrorInsp, scratchFs));

    const std::string mirrorKey = AssetDdc::Sha256Hex({reinterpret_cast<const uint8_t *>(mirrorId.data), sizeof(Uuid)});
    AssetDdcEntry     mirrorEntry;
    mirrorEntry.cookKey    = mirrorKey;
    mirrorEntry.sourceUuid = mirrorId;
    mirrorEntry.products   = {{mirrorId, mirrorInsp.type, "m/a.bin", mirrorInsp.flags, mirrorInsp.headerSize, mirrorInsp.bulkSize,
                               mirrorInsp.checksum, mirrorInsp.bulkChecksum, {}, {}}};

    AssetDdc mirrorWriter(MakeDdcConfig(mirrorDir));
    ASSERT_TRUE(mirrorWriter.Store(mirrorEntry, {{mirrorId, mirrorBlob}}));
    const auto mirrorBin = mirrorDir / "v1" / mirrorKey.substr(0u, 2u) / mirrorKey / (mirrorId.ToString() + ".bin");
    ASSERT_TRUE(FlipByteInFile(mirrorBin, static_cast<size_t>(mirrorInsp.bulkOffset + 128u)));

    const auto    localOnlyDir = tmp.root / "local_from_mirror";
    AssetDdc      consumerDdc(MakeDdcConfig(localOnlyDir, {mirrorDir}));
    AssetDdcEntry mirrorLookupOut;
    EXPECT_FALSE(consumerDdc.TryLookup(mirrorKey, mirrorLookupOut));
    EXPECT_TRUE(std::filesystem::exists(mirrorBin));
    EXPECT_FALSE(std::filesystem::exists(localOnlyDir / "v1" / mirrorKey.substr(0u, 2u) / mirrorKey));
}

TEST(CookDdcCatalogTransactionHardening, AssetDdcMaterializeDetectsPostLookupBulkCorruptionWithoutPublishing)
{
    ScopedTempDir       tmp("sky-ddc-materialize-corrupt");
    const auto          ddcDir    = tmp.root / "ddc";
    NativeFileSystemPtr scratchFs = NativeFileSystem::Create(FilePath(tmp.root / "scratch"));
    NativeFileSystemPtr outFs     = NativeFileSystem::Create(FilePath(tmp.root / "out"));

    const Uuid             assetId = Uuid::Create();
    std::vector<uint8_t>   bulkV1(2048u, 0x11u);
    std::vector<uint8_t>   bulkV2(2048u, 0x22u);
    std::vector<uint8_t>   blobV1, blobV2;
    AssetProductInspection inspV1, inspV2;
    ASSERT_TRUE(MakeSprdBlobWithBulk(assetId, "mat-hdr-v1", bulkV1, false, blobV1, inspV1, scratchFs));
    ASSERT_TRUE(MakeSprdBlobWithBulk(assetId, "mat-hdr-v2", bulkV2, false, blobV2, inspV2, scratchFs));

    const std::string keyV1 = AssetDdc::Sha256Hex({reinterpret_cast<const uint8_t *>("mat-v1"), 6u});
    const std::string keyV2 = AssetDdc::Sha256Hex({reinterpret_cast<const uint8_t *>("mat-v2"), 6u});
    AssetDdc          ddc(MakeDdcConfig(ddcDir));

    AssetDdcEntry entryV1;
    entryV1.cookKey    = keyV1;
    entryV1.sourceUuid = assetId;
    entryV1.products   = {{assetId, inspV1.type, "a.bin", inspV1.flags, inspV1.headerSize, inspV1.bulkSize, inspV1.checksum, inspV1.bulkChecksum,
                           {}, {}}};
    ASSERT_TRUE(ddc.Store(entryV1, {{assetId, blobV1}}));
    ASSERT_TRUE(ddc.MaterializeProduct(keyV1, entryV1.products[0], outFs, ProductFilePath(assetId)));

    AssetDdcEntry entryV2;
    entryV2.cookKey    = keyV2;
    entryV2.sourceUuid = assetId;
    entryV2.products   = {{assetId, inspV2.type, "a.bin", inspV2.flags, inspV2.headerSize, inspV2.bulkSize, inspV2.checksum, inspV2.bulkChecksum,
                           {}, {}}};
    ASSERT_TRUE(ddc.Store(entryV2, {{assetId, blobV2}}));

    AssetDdcEntry lookedUp;
    ASSERT_TRUE(ddc.TryLookup(keyV2, lookedUp));
    const auto binV2 = ddcDir / "v1" / keyV2.substr(0u, 2u) / keyV2 / (assetId.ToString() + ".bin");
    ASSERT_TRUE(FlipByteInFile(binV2, static_cast<size_t>(inspV2.bulkOffset + 500u)));

    EXPECT_FALSE(ddc.MaterializeProduct(keyV2, lookedUp.products[0], outFs, ProductFilePath(assetId)));

    std::vector<uint8_t> remaining;
    ASSERT_TRUE(outFs->OpenFile(ProductFilePath(assetId))->ReadBin(remaining));
    EXPECT_EQ(remaining, blobV1);
}

TEST(CookDdcCatalogTransactionHardening, AssetDdcConcurrentStoreLookupAndMaterializeSameKeyStress)
{
    ScopedTempDir       tmp("sky-ddc-concurrent-same-key");
    const auto          ddcDir    = tmp.root / "ddc";
    NativeFileSystemPtr scratchFs = NativeFileSystem::Create(FilePath(tmp.root / "scratch"));
    AssetDdc            ddc(MakeDdcConfig(ddcDir, {}, 256ULL * 1024ULL * 1024ULL, 60u, 600u));

    constexpr int THREADS = 8;
    constexpr int ROUNDS  = 25;

    std::atomic<uint32_t> storeFailures{0u};
    std::atomic<uint32_t> lookupFailures{0u};
    std::atomic<uint32_t> materializeFailures{0u};
    std::atomic<uint32_t> byteMismatches{0u};

    for (int round = 0; round < ROUNDS; ++round) {
        const Uuid ownerId = Uuid::Create();
        const Uuid childId = Uuid::Create();

        std::vector<uint8_t>   ownerBulk(1024u, static_cast<uint8_t>(round + 1));
        std::vector<uint8_t>   childBulk(768u, static_cast<uint8_t>(round + 101));
        std::vector<uint8_t>   ownerBlob, childBlob;
        AssetProductInspection ownerInsp, childInsp;
        ASSERT_TRUE(MakeSprdBlobWithBulk(ownerId, "owner-hdr", ownerBulk, false, ownerBlob, ownerInsp, scratchFs));
        ASSERT_TRUE(MakeSprdBlobWithBulk(childId, "child-hdr", childBulk, false, childBlob, childInsp, scratchFs));

        const std::string seed    = "portable-race-round-" + std::to_string(round);
        const std::string cookKey = AssetDdc::Sha256Hex({reinterpret_cast<const uint8_t *>(seed.data()), seed.size()});

        AssetDdcEntry entry;
        entry.cookKey    = cookKey;
        entry.sourceUuid = ownerId;
        entry.products   = {
            {ownerId, ownerInsp.type, "p/owner.hdag", ownerInsp.flags, ownerInsp.headerSize, ownerInsp.bulkSize, ownerInsp.checksum,
             ownerInsp.bulkChecksum, {childId}, {0u}},
            {childId, childInsp.type, "", childInsp.flags, childInsp.headerSize, childInsp.bulkSize, childInsp.checksum, childInsp.bulkChecksum, {},
             {}},
        };
        const std::unordered_map<Uuid, std::vector<uint8_t>> blobs{{ownerId, ownerBlob}, {childId, childBlob}};

        std::barrier             gate(THREADS);
        std::vector<std::thread> workers;
        workers.reserve(THREADS);
        for (int t = 0; t < THREADS; ++t) {
            workers.emplace_back([&, t]() {
                NativeFileSystemPtr threadOut =
                    NativeFileSystem::Create(FilePath(tmp.root / ("out_r" + std::to_string(round) + "_t" + std::to_string(t))));
                gate.arrive_and_wait();

                if (!ddc.Store(entry, blobs)) {
                    storeFailures.fetch_add(1u, std::memory_order_relaxed);
                    return;
                }
                AssetDdcEntry hit;
                if (!ddc.TryLookup(cookKey, hit) || hit.products.size() != 2u) {
                    lookupFailures.fetch_add(1u, std::memory_order_relaxed);
                    return;
                }
                for (const auto &prod : hit.products) {
                    const FilePath rel = ProductFilePath(prod.uuid);
                    if (!ddc.MaterializeProduct(cookKey, prod, threadOut, rel)) {
                        materializeFailures.fetch_add(1u, std::memory_order_relaxed);
                        continue;
                    }
                    std::vector<uint8_t> got;
                    const auto           f = threadOut->OpenFile(rel);
                    if (!f || !f->ReadBin(got) || got != blobs.at(prod.uuid)) {
                        byteMismatches.fetch_add(1u, std::memory_order_relaxed);
                    }
                }
            });
        }
        for (auto &w : workers) {
            w.join();
        }

        const auto shardDir = ddcDir / "v1" / cookKey.substr(0u, 2u);
        ASSERT_TRUE(std::filesystem::exists(shardDir));
        for (const auto &dirEntry : std::filesystem::directory_iterator(shardDir)) {
            const auto name = dirEntry.path().filename().string();
            EXPECT_EQ(name.size(), 64u) << "Unexpected leftover staging entry: " << name;
        }
    }

    EXPECT_EQ(storeFailures.load(), 0u);
    EXPECT_EQ(lookupFailures.load(), 0u);
    EXPECT_EQ(materializeFailures.load(), 0u);
    EXPECT_EQ(byteMismatches.load(), 0u);
    EXPECT_EQ(ddc.GetStats().recoveries, 0u);
}

TEST(CookDdcCatalogTransactionHardening, MoveAssetAndDdcHitUpdatesCatalogPathWithoutResurrectingOldPath)
{
    CookTestHarness h("sky-cook-move-ddc");
    ASSERT_TRUE(WriteTextFile(h.assetsDir / "old" / "path" / "item.hdag", "movable_payload"));
    const auto src = h.db.RegisterAsset(FilePath("old/path/item.hdag"), false);
    ASSERT_NE(src, nullptr);
    const Uuid id = src->uuid;

    auto       engine = h.MakeEngine();
    const auto cold   = engine.Run(h.MakeOptions());
    ASSERT_TRUE(cold.Succeeded());
    EXPECT_EQ(cold.builtCount, 1u);

    AssetCatalog cat;
    ASSERT_TRUE(AssetCatalog::Load(h.outFs, cat));
    EXPECT_EQ(cat.FindPath("old/path/item.hdag"), id);

    const auto move1 = h.db.MoveAsset(FilePath("old/path/item.hdag"), FilePath("new/path/item.hdag"));
    ASSERT_TRUE(static_cast<bool>(move1)) << move1.Describe();

    h.dagBuilder->ResetBuildCounts();
    const auto warm1 = engine.Run(h.MakeOptions());
    ASSERT_TRUE(warm1.Succeeded());
    EXPECT_EQ(warm1.ddcHitCount, 1u);
    EXPECT_EQ(warm1.builtCount, 0u);
    EXPECT_EQ(h.dagBuilder->GetBuildCount(id), 0u);

    ASSERT_TRUE(AssetCatalog::Load(h.outFs, cat));
    EXPECT_EQ(cat.FindPath("new/path/item.hdag"), id);
    EXPECT_FALSE(static_cast<bool>(cat.FindPath("old/path/item.hdag")));
    AssetCatalogEntry entry;
    ASSERT_TRUE(cat.GetEntry(id, entry));
    EXPECT_EQ(entry.path, "new/path/item.hdag");

    const auto move2 = h.db.MoveAsset(FilePath("new/path/item.hdag"), FilePath("final/nested/item.hdag"));
    ASSERT_TRUE(static_cast<bool>(move2)) << move2.Describe();

    auto subsetOpts            = h.MakeOptions();
    subsetOpts.useSourceFilter = true;
    subsetOpts.sourceFilter    = {id};
    const auto warm2           = engine.Run(subsetOpts);
    ASSERT_TRUE(warm2.Succeeded());
    EXPECT_EQ(warm2.ddcHitCount, 1u);
    EXPECT_EQ(warm2.builtCount, 0u);

    ASSERT_TRUE(AssetCatalog::Load(h.outFs, cat));
    EXPECT_EQ(cat.FindPath("final/nested/item.hdag"), id);
    EXPECT_FALSE(static_cast<bool>(cat.FindPath("new/path/item.hdag")));
    EXPECT_FALSE(static_cast<bool>(cat.FindPath("old/path/item.hdag")));

    h.assets.RefreshProductIndex();
    EXPECT_EQ(h.assets.ResolveProductPath("final/nested/item.hdag"), id);
    EXPECT_FALSE(static_cast<bool>(h.assets.ResolveProductPath("old/path/item.hdag")));
    EXPECT_FALSE(static_cast<bool>(h.assets.ResolveProductPath("new/path/item.hdag")));
}

TEST(CookDdcCatalogTransactionHardening, CrossMountShadowingDeterministicallyResolvesWorkspaceWinnerRegardlessOfUuidOrder)
{
    const Uuid lowUuid  = Uuid::CreateFromString("00000000-0000-4000-8000-000000000001");
    const Uuid highUuid = Uuid::CreateFromString("ffffffff-ffff-4fff-8fff-ffffffffffff");

    for (const bool workspaceIsHigherUuid : {false, true}) {
        SCOPED_TRACE(workspaceIsHigherUuid ? "workspace>engine" : "workspace<engine");
        const Uuid uuidWorkspace = workspaceIsHigherUuid ? highUuid : lowUuid;
        const Uuid uuidEngine    = workspaceIsHigherUuid ? lowUuid : highUuid;

        ScopedTempDir   tmp("sky-cook-shadow-det");
        const auto      engineRoot = tmp.root / "engine";
        const auto      projRoot   = tmp.root / "project";
        const auto      engAssets  = engineRoot / "assets";
        const auto      projAssets = projRoot / "assets";
        const auto      cfgDir     = projRoot / "configs";
        std::error_code ec;
        std::filesystem::create_directories(engAssets / "shared", ec);
        std::filesystem::create_directories(projAssets / "shared", ec);
        std::filesystem::create_directories(cfgDir, ec);
        ASSERT_FALSE(ec);

        ASSERT_TRUE(WriteTextFile(cfgDir / "cook_targets.jsonc", R"({"targets":{"windows":{}}})"));
        ASSERT_TRUE(WriteTextFile(engAssets / "shared" / "shadowed.hdag", "engine_source_data"));
        ASSERT_TRUE(WriteTextFile(projAssets / "shared" / "shadowed.hdag", "workspace_source_data"));

        NativeFileSystemPtr engAssetsFs  = new NativeFileSystem(FilePath(engAssets));
        NativeFileSystemPtr projAssetsFs = new NativeFileSystem(FilePath(projAssets));
        NativeFileSystemPtr workFs       = new NativeFileSystem(FilePath(projRoot));

        AssetIndexFile engManifest("file", "cook");
        engManifest.Set({"shadowed.hdag", uuidEngine, {}, {}});
        ASSERT_TRUE(SaveAtomic(engAssetsFs, FilePath("shared/assets.jsonl"), engManifest.Serialize()));

        AssetIndexFile projManifest("file", "cook");
        projManifest.Set({"shadowed.hdag", uuidWorkspace, {}, {}});
        ASSERT_TRUE(SaveAtomic(projAssetsFs, FilePath("shared/assets.jsonl"), projManifest.Serialize()));

        AssetManager assets;
        assets.RegisterAssetHandler("HardeningDagAsset", new HardeningDagHandler());

        AssetDataBase db;
        db.SetLockFileSystem(workFs->CreateSubSystem(".sky/locks", true));
        db.SetEngineFs(new NativeFileSystem(FilePath(engineRoot)));
        db.SetWorkSpaceFs(projAssetsFs);

        auto *scanBuilder = new HardeningDagBuilder(db, assets);
        AssetBuilderManager::Get()->RegisterBuilder(scanBuilder);
        const auto scan = db.RebuildCacheFromScan();
        AssetBuilderManager::Get()->UnRegisterBuilder(scanBuilder);
        ASSERT_TRUE(scan.Complete());

        const auto winner = db.FindAsset(FilePath("shared/shadowed.hdag"));
        ASSERT_NE(winner, nullptr);
        ASSERT_EQ(winner->uuid, uuidWorkspace);
        ASSERT_NE(db.FindAsset("engine", FilePath("shared/shadowed.hdag")), nullptr);
        ASSERT_EQ(db.FindAsset("engine", FilePath("shared/shadowed.hdag"))->uuid, uuidEngine);

        assets.SetSourceCatalog(&db);

        AssetBuilderManager builders;
        builders.RegisterBuilder(new HardeningDagBuilder(db, assets));
        std::string err;
        ASSERT_TRUE(builders.SetWorkSpaceFs(workFs, &err)) << err;
        builders.SetActivePlatform("windows");

        NativeFileSystemPtr outCold = NativeFileSystem::Create(FilePath(projRoot / "Intermediate" / "cooked" / "windows"));
        CookEngine          engine(db, builders, assets, builders.GetAssetDdc());
        CookSessionOptions  opts;
        opts.target     = "windows";
        opts.outputFs   = outCold;
        opts.emitEvents = false;

        const auto cold = engine.Run(opts);
        ASSERT_TRUE(cold.Succeeded()) << (cold.errors.empty() ? "" : cold.errors.front());

        AssetCatalog cat;
        ASSERT_TRUE(AssetCatalog::Load(outCold, cat));
        EXPECT_EQ(cat.FindPath("shared/shadowed.hdag"), uuidWorkspace);
        AssetCatalogEntry wsEntry, engEntry;
        ASSERT_TRUE(cat.GetEntry(uuidWorkspace, wsEntry));
        ASSERT_TRUE(cat.GetEntry(uuidEngine, engEntry));
        EXPECT_EQ(wsEntry.path, "shared/shadowed.hdag");

        NativeFileSystemPtr outWarm = NativeFileSystem::Create(FilePath(projRoot / "Intermediate" / "cooked" / "windows_warm"));
        opts.outputFs               = outWarm;
        const auto warm             = engine.Run(opts);
        ASSERT_TRUE(warm.Succeeded()) << (warm.errors.empty() ? "" : warm.errors.front());
        EXPECT_EQ(warm.ddcHitCount, 2u);
        EXPECT_EQ(warm.builtCount, 0u);

        ASSERT_TRUE(AssetCatalog::Load(outWarm, cat));
        EXPECT_EQ(cat.FindPath("shared/shadowed.hdag"), uuidWorkspace);

        opts.useSourceFilter = true;
        opts.sourceFilter    = {uuidEngine};
        const auto subEng    = engine.Run(opts);
        ASSERT_TRUE(subEng.Succeeded()) << (subEng.errors.empty() ? "" : subEng.errors.front());
        ASSERT_TRUE(AssetCatalog::Load(outWarm, cat));
        EXPECT_EQ(cat.FindPath("shared/shadowed.hdag"), uuidWorkspace);
    }
}

TEST(CookDdcCatalogTransactionHardening, CommitCatalogFailsClosedOnCorruptExistingCatalogDuringSubsetCook)
{
    CookTestHarness h("sky-cook-corrupt-catalog");
    ASSERT_TRUE(WriteTextFile(h.assetsDir / "a.hdag", "asset_a"));
    ASSERT_TRUE(WriteTextFile(h.assetsDir / "b.hdag", "asset_b"));

    const auto srcA = h.db.RegisterAsset(FilePath("a.hdag"), false);
    const auto srcB = h.db.RegisterAsset(FilePath("b.hdag"), false);
    ASSERT_TRUE(srcA && srcB);

    auto engine = h.MakeEngine();
    ASSERT_TRUE(engine.Run(h.MakeOptions()).Succeeded());

    const auto                 catPath = std::filesystem::path(h.outFs->GetPath().GetStr()) / ASSET_CATALOG_FILENAME;
    const std::vector<uint8_t> corruptBytes{'B', 'A', 'D', '!', 0xDEu, 0xADu, 0xBEu, 0xEFu, 1u, 2u, 3u, 4u};
    ASSERT_TRUE(WriteRawBytes(catPath, corruptBytes));

    auto subsetFilter            = h.MakeOptions();
    subsetFilter.useSourceFilter = true;
    subsetFilter.sourceFilter    = {srcA->uuid};
    const auto rep1              = engine.Run(subsetFilter);
    EXPECT_FALSE(rep1.Succeeded());
    EXPECT_FALSE(rep1.catalogCommitted);
    EXPECT_FALSE(rep1.catalogError.empty());
    EXPECT_FALSE(rep1.errors.empty());

    std::vector<uint8_t> afterBytes;
    ASSERT_TRUE(ReadRawBytes(catPath, afterBytes));
    EXPECT_EQ(afterBytes, corruptBytes);
    AssetCatalog cat;
    EXPECT_FALSE(AssetCatalog::Load(h.outFs, cat));

    auto subsetPrefix         = h.MakeOptions();
    subsetPrefix.sourcePrefix = "a";
    const auto rep2           = engine.Run(subsetPrefix);
    EXPECT_FALSE(rep2.Succeeded());
    EXPECT_FALSE(rep2.catalogCommitted);
    EXPECT_FALSE(rep2.catalogError.empty());
    ASSERT_TRUE(ReadRawBytes(catPath, afterBytes));
    EXPECT_EQ(afterBytes, corruptBytes);

    CounterPtr<CatalogFailReplaceFs> failFs = new CatalogFailReplaceFs(FilePath(h.projectDir / "Intermediate" / "cooked" / "fail_cat"));
    failFs->failCatalogReplace              = true;
    auto failWriteOpts                      = h.MakeOptions();
    failWriteOpts.outputFs                  = failFs;
    const auto rep3                         = engine.Run(failWriteOpts);
    EXPECT_FALSE(rep3.Succeeded());
    EXPECT_FALSE(rep3.catalogCommitted);
    EXPECT_FALSE(rep3.catalogError.empty());
}

TEST(CookDdcCatalogTransactionHardening, SourceGroupAndAssetDataBaseShareWorkspaceLocksAndNeverPolluteAssetsDir)
{
    for (const bool withProjectMarker : {true, false}) {
        SCOPED_TRACE(withProjectMarker ? "with-project-skyproj" : "without-project-skyproj");
        ScopedTempDir tmp("sky-lock-isolation");
        const auto    workspace = tmp.root / "workspace";
        const auto    assetsDir = workspace / "assets";
        const auto    matDir    = assetsDir / "materials";
        const auto    locksDir  = workspace / ".sky" / "locks";

        std::error_code ec;
        std::filesystem::create_directories(matDir, ec);
        std::filesystem::create_directories(workspace / "configs", ec);
        ASSERT_FALSE(ec);
        if (withProjectMarker) {
            ASSERT_TRUE(WriteTextFile(workspace / "project.skyproj", R"({"name":"LockIsoTest"})"));
        }

        FileSystemPtr assetsFs = new NativeFileSystem(FilePath(assetsDir));
        AssetDataBase db;
        db.SetWorkSpaceFs(assetsFs);

        const std::vector<uint8_t> initBytes{'m', 'a', 't', '_', 'v', '1'};
        const auto                 created = db.CreateAsset("workspace", FilePath("materials/a.mat"), initBytes);
        ASSERT_TRUE(static_cast<bool>(created)) << created.Describe();
        const auto moved = db.MoveAsset(FilePath("materials/a.mat"), FilePath("materials/b.mat"));
        ASSERT_TRUE(static_cast<bool>(moved)) << moved.Describe();
        const auto cookSet = db.SetCookJson(created.source->uuid, R"({"targets":["windows"]})");
        ASSERT_TRUE(static_cast<bool>(cookSet)) << cookSet.Describe();

        {
            FileLockPtr dirLock;
            ASSERT_TRUE(db.AcquireDirectoryLock("workspace", FilePath("materials"), dirLock));
            ASSERT_NE(dirLock, nullptr);
            FileLockPtr authLock;
            ASSERT_TRUE(db.AcquireAuthoringLock("workspace", FilePath("materials/b.mat"), authLock));
            ASSERT_NE(authLock, nullptr);
        }

        EXPECT_TRUE(HasAnyRegularFileUnder(locksDir));
        EXPECT_FALSE(std::filesystem::exists(assetsDir / ".sky"));
        EXPECT_FALSE(std::filesystem::exists(matDir / ".sky"));
        EXPECT_FALSE(HasAnySkyOrLockUnder(assetsDir));

        FileSystemPtr matFs = new NativeFileSystem(FilePath(matDir));
        std::string   beforeManifest;
        ASSERT_TRUE(matFs->OpenFile("assets.jsonl")->ReadString(beforeManifest));

        AssetIndexFile nextIndex("file", "cook");
        ASSERT_TRUE(nextIndex.ParseChecked(beforeManifest));
        nextIndex.Set({"c.mat", Uuid::Create(), {}, {}});
        const std::string                  nextManifest = nextIndex.Serialize();
        const std::vector<SourceGroupFile> matGroup     = {
            {"b.mat", {'m', 'a', 't', '_', 'v', '2'}},
            {"c.mat", {'m', 'a', 't', '_', 'c'}},
            {"assets.jsonl", {nextManifest.begin(), nextManifest.end()}},
        };

        {
            FileLockPtr heldDirLock;
            ASSERT_TRUE(db.AcquireDirectoryLock("workspace", FilePath("materials"), heldDirLock));
            ASSERT_NE(heldDirLock, nullptr);
            const auto busyStatus = PublishSourceGroup(matFs, matGroup, beforeManifest);
            EXPECT_EQ(busyStatus.error, ProductError::Busy);
        }

        const auto published = PublishSourceGroup(matFs, matGroup, beforeManifest);
        ASSERT_TRUE(static_cast<bool>(published)) << published.Describe();
        ASSERT_TRUE(static_cast<bool>(RecoverSourceGroup(matFs)));

        EXPECT_TRUE(HasAnyRegularFileUnder(locksDir));
        EXPECT_FALSE(std::filesystem::exists(assetsDir / ".sky"));
        EXPECT_FALSE(std::filesystem::exists(matDir / ".sky"));
        EXPECT_FALSE(HasAnySkyOrLockUnder(assetsDir));

        const auto rootCreated = db.CreateAsset("workspace", FilePath("root.mat"), initBytes);
        ASSERT_TRUE(static_cast<bool>(rootCreated)) << rootCreated.Describe();
        std::string rootBefore;
        ASSERT_TRUE(assetsFs->OpenFile("assets.jsonl")->ReadString(rootBefore));
        AssetIndexFile rootNext("file", "cook");
        ASSERT_TRUE(rootNext.ParseChecked(rootBefore));
        rootNext.Set({"root2.mat", Uuid::Create(), {}, {}});
        const std::string                  rootNextStr = rootNext.Serialize();
        const std::vector<SourceGroupFile> rootGroup   = {
            {"root.mat", {'r', '1'}},
            {"root2.mat", {'r', '2'}},
            {"assets.jsonl", {rootNextStr.begin(), rootNextStr.end()}},
        };

        {
            FileLockPtr heldRootLock;
            ASSERT_TRUE(db.AcquireDirectoryLock("workspace", FilePath(""), heldRootLock));
            ASSERT_NE(heldRootLock, nullptr);
            EXPECT_EQ(PublishSourceGroup(assetsFs, rootGroup, rootBefore).error, ProductError::Busy);
        }
        const auto rootPub = PublishSourceGroup(assetsFs, rootGroup, rootBefore);
        ASSERT_TRUE(static_cast<bool>(rootPub)) << rootPub.Describe();

        EXPECT_TRUE(HasAnyRegularFileUnder(locksDir));
        EXPECT_FALSE(std::filesystem::exists(assetsDir / ".sky"));
        EXPECT_FALSE(std::filesystem::exists(matDir / ".sky"));
        EXPECT_FALSE(HasAnySkyOrLockUnder(assetsDir));
    }
}
