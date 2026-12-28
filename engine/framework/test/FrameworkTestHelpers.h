//
// Shared header-only test helpers and test doubles for FrameworkTest.
//

#pragma once

#include "CoreTestHelpers.h"

#include <core/archive/StreamArchive.h>
#include <core/file/FileSystem.h>
#include <core/name/Name.h>
#include <core/thread/ThreadDispatcher.h>
#include <core/util/Uuid.h>

#include <framework/asset/Asset.h>
#include <framework/asset/AssetBuilder.h>
#include <framework/asset/AssetBuilderManager.h>
#include <framework/asset/AssetCatalog.h>
#include <framework/asset/AssetDataBase.h>
#include <framework/asset/AssetEvent.h>
#include <framework/asset/AssetExecutor.h>
#include <framework/asset/AssetManager.h>
#include <framework/asset/AssetProduct.h>
#include <framework/asset/CookConfig.h>
#include <framework/asset/GeneratedAssetCatalog.h>
#include <framework/asset/ISourceCatalog.h>
#include <framework/serialization/SerializationContext.h>

#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace sky_test {

    // Drains AssetExecutor before base ScopedTempDir removes the temp tree.
    struct ScopedFrameworkTempDir : ScopedTempDir {
        using ScopedTempDir::ScopedTempDir;

        ~ScopedFrameworkTempDir()
        {
            sky::AssetExecutor::Get()->WaitForAll();
        }
    };

    struct ScopedTypeUnregister {
        std::vector<sky::Uuid> ids;

        ScopedTypeUnregister()                                        = default;
        ScopedTypeUnregister(const ScopedTypeUnregister &)            = delete;
        ScopedTypeUnregister &operator=(const ScopedTypeUnregister &) = delete;

        ~ScopedTypeUnregister()
        {
            auto *ctx = sky::SerializationContext::Get();
            for (auto it = ids.rbegin(); it != ids.rend(); ++it) {
                ctx->Unregister(*it);
            }
        }
    };

    template <typename T>
    class ScopedTestTypeRegistration {
    public:
        ScopedTestTypeRegistration(std::string_view name, const sky::Uuid &id) : typeId(id)
        {
            sky::SerializationContext::Get()->Register<T>(name, id);
        }

        ~ScopedTestTypeRegistration()
        {
            sky::SerializationContext::Get()->Unregister(typeId);
        }

        ScopedTestTypeRegistration(const ScopedTestTypeRegistration &)            = delete;
        ScopedTestTypeRegistration &operator=(const ScopedTestTypeRegistration &) = delete;

    private:
        sky::Uuid typeId;
    };

    class Uint32TestAsset final : public sky::AssetBase {
    public:
        uint32_t value = 0u;

        const uint8_t *GetData() const override
        {
            return reinterpret_cast<const uint8_t *>(&value);
        }
    };

    class Uint32TestHandler final : public sky::AssetHandlerBase {
    public:
        bool                    failSave                = false;
        bool                    requireBulkAtLeastValue = false;
        std::optional<uint32_t> rejectedValue;
        std::optional<uint32_t> failLoadValue;

        sky::AssetPtr CreateAsset() override
        {
            return std::make_shared<Uint32TestAsset>();
        }

        bool Load(sky::IStreamArchive &archive, const sky::AssetPtr &asset) override
        {
            auto &val = std::static_pointer_cast<Uint32TestAsset>(asset)->value;
            return archive.Load(val) && (!failLoadValue.has_value() || val != *failLoadValue);
        }

        bool SaveChecked(sky::OStreamArchive &archive, const sky::AssetPtr &asset) override
        {
            const auto val = std::static_pointer_cast<Uint32TestAsset>(asset)->value;
            return !failSave && (!rejectedValue.has_value() || val != *rejectedValue) && archive.Save(val);
        }

        bool ValidateProductBulk(const sky::AssetBase &asset, uint64_t bulkSize) const override
        {
            if (!requireBulkAtLeastValue) {
                return true;
            }
            const auto &typed = static_cast<const Uint32TestAsset &>(asset);
            return bulkSize >= typed.value;
        }
    };

    struct StringTestAsset final : public sky::AssetBase {
        std::string payload;

        const uint8_t *GetData() const override
        {
            return reinterpret_cast<const uint8_t *>(payload.data());
        }
    };

    class StringTestHandler final : public sky::AssetHandlerBase {
    public:
        static constexpr uint32_t MAX_PAYLOAD_BYTES = 4u * 1024u * 1024u;

        sky::AssetPtr CreateAsset() override
        {
            return std::make_shared<StringTestAsset>();
        }

        bool SaveChecked(sky::OStreamArchive &archive, const sky::AssetPtr &asset) override
        {
            const auto &text = std::static_pointer_cast<StringTestAsset>(asset)->payload;
            const auto  len  = static_cast<uint32_t>(text.size());
            return archive.Save(len) && (len == 0u || archive.SaveRaw(text.data(), len));
        }

        bool Load(sky::IStreamArchive &archive, const sky::AssetPtr &asset) override
        {
            uint32_t len = 0u;
            if (!archive.Load(len) || len > MAX_PAYLOAD_BYTES) {
                return false;
            }
            std::string text(len, '\0');
            if (len > 0u && !archive.LoadRaw(text.data(), len)) {
                return false;
            }
            std::static_pointer_cast<StringTestAsset>(asset)->payload = std::move(text);
            return true;
        }
    };

    inline bool ReadStringTestPayload(sky::AssetManager &assets, const sky::Uuid &uuid, const std::string &target, std::string &outText)
    {
        sky::AssetProductInspection insp;
        if (!assets.InspectProduct(uuid, target, insp) || !insp.payload) {
            return false;
        }
        uint32_t len = 0u;
        if (!insp.payload->Load(len) || len > StringTestHandler::MAX_PAYLOAD_BYTES) {
            return false;
        }
        outText.assign(len, '\0');
        return len == 0u || insp.payload->LoadRaw(outText.data(), len);
    }

    class MapSourceCatalog final : public sky::ISourceCatalog {
    public:
        std::unordered_map<sky::Uuid, std::string> paths;
        std::unordered_map<std::string, sky::Uuid> byPath;
        std::string                                assetType;
        std::string                                target;

        explicit MapSourceCatalog(std::string inAssetType = "TestAsset", std::string inTarget = "test")
            : assetType(std::move(inAssetType)), target(std::move(inTarget))
        {
        }

        void Add(const sky::Uuid &id, std::string path)
        {
            byPath[path] = id;
            paths[id]    = std::move(path);
        }

        bool ResolvePath(const std::string &path, sky::Uuid &out) const override
        {
            const auto it = byPath.find(path);
            if (it == byPath.end()) {
                return false;
            }
            out = it->second;
            return true;
        }

        bool Exists(const sky::Uuid &id) const override
        {
            return paths.contains(id);
        }

        bool GetType(const sky::Uuid &id, std::string &out) const override
        {
            if (!paths.contains(id)) {
                return false;
            }
            out = assetType;
            return true;
        }

        bool GetTarget(const sky::Uuid &, std::string &out) const override
        {
            out = target;
            return true;
        }

        bool GetSourcePath(const sky::Uuid &id, std::string &out) const override
        {
            const auto it = paths.find(id);
            if (it == paths.end()) {
                return false;
            }
            out = it->second;
            return true;
        }
    };

    class FaultInjectingFileSystem final : public sky::NativeFileSystem {
    public:
        using sky::NativeFileSystem::NativeFileSystem;

        mutable std::atomic<uint32_t> writes{0u};
        mutable std::atomic<uint32_t> replacements{0u};
        uint32_t                      failWrite          = 0u;
        uint32_t                      failReplace        = 0u;
        bool                          corruptWrite       = false;
        bool                          failFlush          = false;
        bool                          failCatalogReplace = false;
        bool                          unsupportedWrite   = false;
        bool                          failRemoveBin      = false;
        bool                          failRestoreBackup  = false;
        std::string                   failReplaceTargetGeneric;
        std::string                   failRemoveTargetGeneric;

        void SetFailReplaceTarget(const sky::FilePath &target)
        {
            failReplaceTargetGeneric = std::filesystem::path(target.GetStr()).generic_string();
        }

        void SetFailRemoveTarget(const sky::FilePath &target)
        {
            failRemoveTargetGeneric = std::filesystem::path(target.GetStr()).generic_string();
        }

        void ResetFaults()
        {
            failWrite          = 0u;
            failReplace        = 0u;
            corruptWrite       = false;
            failFlush          = false;
            failCatalogReplace = false;
            unsupportedWrite   = false;
            failRemoveBin      = false;
            failRestoreBackup  = false;
            failReplaceTargetGeneric.clear();
            failRemoveTargetGeneric.clear();
        }

        void ResetFaultsWithCounters(uint32_t newFailWrite = 0u, const sky::FilePath &newFailReplaceTarget = {})
        {
            writes.store(0u, std::memory_order_release);
            replacements.store(0u, std::memory_order_release);
            ResetFaults();
            failWrite = newFailWrite;
            if (!newFailReplaceTarget.GetStr().empty()) {
                SetFailReplaceTarget(newFailReplaceTarget);
            }
        }

        sky::FileOperationStatus RemoveFile(const sky::FilePath &path) const override
        {
            if (failRemoveBin && path.Extension() == ".bin") {
                return {sky::FileOperationError::IOError, "injected product cleanup failure"};
            }
            const auto pathStr = std::filesystem::path(path.GetStr()).generic_string();
            if (!failRemoveTargetGeneric.empty() && pathStr == failRemoveTargetGeneric) {
                return {sky::FileOperationError::IOError, "injected remove failure"};
            }
            return sky::NativeFileSystem::RemoveFile(path);
        }

        sky::FileOperationStatus WriteFileExclusive(const sky::FilePath &path, std::span<const uint8_t> bytes) const override
        {
            if (unsupportedWrite) {
                return {sky::FileOperationError::Unsupported, "injected unsupported write"};
            }
            const uint32_t n = writes.fetch_add(1u, std::memory_order_acq_rel) + 1u;
            if (failWrite != 0u && n == failWrite) {
                return {sky::FileOperationError::IOError, "injected write failure"};
            }
            const auto status = sky::NativeFileSystem::WriteFileExclusive(
                path, corruptWrite && !bytes.empty() ? bytes.first(bytes.size() - 1u) : bytes);
            return status && failFlush ? sky::FileOperationStatus{sky::FileOperationError::IOError, "injected flush failure"} : status;
        }

        sky::FileOperationStatus ReplaceFileAtomic(const sky::FilePath &from, const sky::FilePath &to) const override
        {
            const auto fromStr = std::filesystem::path(from.GetStr()).generic_string();
            const auto toStr   = std::filesystem::path(to.GetStr()).generic_string();
            if (failRestoreBackup && fromStr.ends_with(".bak")) {
                return {sky::FileOperationError::IOError, "injected backup restore failure"};
            }
            const uint32_t n = replacements.fetch_add(1u, std::memory_order_acq_rel) + 1u;
            if ((failReplace != 0u && n == failReplace) ||
                (failCatalogReplace && to.FileName() == sky::ASSET_CATALOG_FILENAME) ||
                (!failReplaceTargetGeneric.empty() && toStr == failReplaceTargetGeneric)) {
                return {sky::FileOperationError::IOError, "injected replacement failure"};
            }
            return sky::NativeFileSystem::ReplaceFileAtomic(from, to);
        }
    };

    struct SyncGate {
        std::mutex              mutex;
        std::condition_variable cv;
        bool                    entered  = false;
        bool                    released = false;

        void NotifyEnteredAndWait(std::chrono::seconds timeout = std::chrono::seconds(5))
        {
            std::unique_lock<std::mutex> lock(mutex);
            entered = true;
            cv.notify_all();
            cv.wait_for(lock, timeout, [this] { return released; });
        }

        bool WaitUntilEntered(std::chrono::seconds timeout = std::chrono::seconds(5))
        {
            std::unique_lock<std::mutex> lock(mutex);
            return cv.wait_for(lock, timeout, [this] { return entered; });
        }

        void Wait(std::chrono::seconds timeout = std::chrono::seconds(10))
        {
            std::unique_lock<std::mutex> lock(mutex);
            cv.wait_for(lock, timeout, [this] { return released; });
        }

        void Release()
        {
            {
                std::lock_guard<std::mutex> lock(mutex);
                released = true;
            }
            cv.notify_all();
        }
    };

    class CallbackTestBuilder final : public sky::AssetBuilder {
    public:
        std::atomic<uint32_t>                                                        requests{0u};
        std::mutex                                                                   mutex;
        sky::Uuid                                                                    lastUuid;
        std::function<void(const sky::AssetBuildRequest &, sky::AssetBuildResult &)> onRequest;

        CallbackTestBuilder(std::string ext, std::string assetType)
            : extensions{std::move(ext)}, typeName(std::move(assetType))
        {
        }

        const std::vector<std::string> &GetExtensions() const override
        {
            return extensions;
        }

        std::string_view QueryType(const std::string &) const override
        {
            return typeName;
        }

        void Request(const sky::AssetBuildRequest &request, sky::AssetBuildResult &result) override
        {
            std::function<void(const sky::AssetBuildRequest &, sky::AssetBuildResult &)> fn;
            {
                std::lock_guard<std::mutex> lock(mutex);
                lastUuid = request.assetInfo ? request.assetInfo->uuid : sky::Uuid{};
                fn       = onRequest;
            }
            requests.fetch_add(1u, std::memory_order_acq_rel);
            if (fn) {
                fn(request, result);
            } else {
                result.retCode = sky::AssetBuildRetCode::FAILED;
                result.error   = "unhandled test cook";
            }
        }

    private:
        std::vector<std::string> extensions;
        std::string              typeName;
    };

    struct ScopedTestCookEnv {
        sky::AssetDataBase       *db = sky::AssetDataBase::Get();
        sky::AssetBuilderManager *bm = sky::AssetBuilderManager::Get();
        sky::FileSystemPtr        prevWorkFs;
        sky::NativeFileSystemPtr  prevEngineFs;
        sky::FileSystemPtr        prevLockFs;
        sky::CookConfig           prevCookCfg;
        sky::FileSystemPtr        srcFs;
        CallbackTestBuilder      *builder = nullptr;

        ScopedTestCookEnv(const std::filesystem::path &root, std::string ext, std::string assetType)
        {
            prevWorkFs   = db->GetWorkSpaceFs();
            prevEngineFs = db->GetEngineFs();
            prevLockFs   = db->GetLockFileSystem();
            prevCookCfg  = bm->GetCookConfig();

            std::error_code ec;
            std::filesystem::create_directories(sky::ToNativeFsPath(root / "src"), ec);
            std::filesystem::create_directories(sky::ToNativeFsPath(root / "locks"), ec);
            srcFs = new sky::NativeFileSystem(sky::FilePath(root / "src"));
            db->Reset();
            db->SetEngineFs({});
            db->SetLockFileSystem(new sky::NativeFileSystem(sky::FilePath(root / "locks")));
            db->SetWorkSpaceFs(srcFs);

            sky::CookConfig cfg;
            (void)cfg.Parse(R"({"targets":{"test":{}}})");
            cfg.SetActivePlatform("test");
            bm->SetCookConfig(std::move(cfg));

            builder = new CallbackTestBuilder(std::move(ext), std::move(assetType));
            bm->RegisterBuilder(builder);
        }

        ScopedTestCookEnv(const ScopedTestCookEnv &)            = delete;
        ScopedTestCookEnv &operator=(const ScopedTestCookEnv &) = delete;

        ~ScopedTestCookEnv()
        {
            sky::AssetExecutor::Get()->WaitForAll();
            bm->UnRegisterBuilder(builder);
            bm->SetCookConfig(std::move(prevCookCfg));
            db->Reset();
            db->SetLockFileSystem(prevLockFs);
            db->SetEngineFs(prevEngineFs);
            db->SetWorkSpaceFs(prevWorkFs);
        }

        bool AddSource(const sky::Uuid &id, const std::string &name, const sky::GeneratedAssetManifest &gen = {})
        {
            const std::array<uint8_t, 2> bytes{'o', 'k'};
            return static_cast<bool>(db->RestoreAsset("workspace", sky::FilePath(name), id, bytes, {}, gen));
        }
    };

    struct DagTestBuilderConfig {
        std::string extension             = ".hdag";
        std::string assetType             = "HardeningDagAsset";
        bool        embedUpstreamProducts = true;
    };

    class DagTestBuilder final : public sky::AssetBuilder {
    public:
        DagTestBuilder(sky::AssetDataBase &dbRef, sky::AssetManager &amRef, DagTestBuilderConfig cfg = {})
            : db(dbRef), am(amRef), config(std::move(cfg)), extensions{config.extension}
        {
        }

        mutable std::mutex                               stateMutex;
        std::atomic<uint32_t>                            buildCalls{0u};
        std::vector<sky::Uuid>                           buildOrder;
        std::unordered_map<sky::Uuid, uint32_t>          buildCounts;
        std::unordered_set<sky::Uuid>                    failUuids;
        mutable std::atomic<uint32_t>                    gatherCalls{0u};
        std::function<void(const sky::SourceReadView &)> onGatherInputs;

        uint32_t GetBuildCount(const sky::Uuid &id) const
        {
            std::lock_guard<std::mutex> lock(stateMutex);
            const auto                  it = buildCounts.find(id);
            return it != buildCounts.end() ? it->second : 0u;
        }

        void ResetBuildCounts()
        {
            std::lock_guard<std::mutex> lock(stateMutex);
            buildCounts.clear();
            buildOrder.clear();
            buildCalls.store(0u, std::memory_order_release);
            gatherCalls.store(0u, std::memory_order_release);
        }

        void SetFailUuid(const sky::Uuid &id, bool shouldFail)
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
            return extensions;
        }

        std::string_view QueryType(const std::string &) const override
        {
            return config.assetType;
        }

        bool IsPlatformDependent() const override
        {
            return false;
        }

        template <typename Fn>
        static bool ForEachLine(std::string_view text, Fn &&fn)
        {
            size_t pos = 0u;
            while (pos < text.size()) {
                const size_t     end  = text.find('\n', pos);
                std::string_view line = text.substr(pos, end == std::string_view::npos ? std::string_view::npos : end - pos);
                if (!line.empty() && line.back() == '\r') {
                    line.remove_suffix(1u);
                }
                if (!fn(line)) {
                    return false;
                }
                if (end == std::string_view::npos) {
                    break;
                }
                pos = end + 1u;
            }
            return true;
        }

        sky::ProductStatus GatherBuildInputs(const sky::SourceReadView &view, sky::BuildInputManifest &out) const override
        {
            gatherCalls.fetch_add(1u, std::memory_order_acq_rel);
            if (onGatherInputs) {
                onGatherInputs(view);
            }
            std::string text;
            if (!view.primaryFile || !view.primaryFile->ReadString(text)) {
                return {sky::ProductError::IOError, "failed to read primary source"};
            }
            (void)ForEachLine(text, [&](std::string_view line) {
                if (line.starts_with("dep:")) {
                    if (const auto depSrc = db.FindAsset(sky::FilePath(std::string(line.substr(4u))))) {
                        out.upstreamProducts.push_back(depSrc->uuid);
                    }
                } else if (line.starts_with("dep_uuid:")) {
                    out.upstreamProducts.push_back(sky::Uuid::CreateFromString(line.substr(9u)));
                } else if (line.starts_with("usrc:")) {
                    if (const auto depSrc = db.FindAsset(sky::FilePath(std::string(line.substr(5u))))) {
                        out.upstreamSources.push_back(depSrc->uuid);
                    }
                } else if (line.starts_with("aux:")) {
                    out.auxiliaryFiles.emplace_back(std::string(line.substr(4u)));
                }
                return true;
            });
            return {};
        }

        void Request(const sky::AssetBuildRequest &request, sky::AssetBuildResult &result) override
        {
            const sky::Uuid uuid = request.assetInfo->uuid;
            buildCalls.fetch_add(1u, std::memory_order_acq_rel);
            bool fail = false;
            {
                std::lock_guard<std::mutex> lock(stateMutex);
                buildOrder.push_back(uuid);
                buildCounts[uuid]++;
                fail = failUuids.contains(uuid);
            }
            if (fail) {
                result.retCode = sky::AssetBuildRetCode::FAILED;
                result.error   = "injected builder failure";
                return;
            }

            std::string text;
            if (!request.file || !request.file->ReadString(text)) {
                result.retCode = sky::AssetBuildRetCode::FAILED;
                result.error   = "failed to read request primary source";
                return;
            }

            const auto asset = std::static_pointer_cast<StringTestAsset>(am.CreateBuildAsset(uuid, sky::Name(config.assetType.c_str())));
            if (!asset) {
                result.retCode = sky::AssetBuildRetCode::FAILED;
                result.error   = "handler missing";
                return;
            }

            if (config.embedUpstreamProducts) {
                std::string combined = "self=" + text;
                const bool  ok       = ForEachLine(text, [&](std::string_view line) {
                    if (!line.starts_with("dep:")) {
                        return true;
                    }
                    const auto depSrc = db.FindAsset(sky::FilePath(std::string(line.substr(4u))));
                    if (!depSrc) {
                        result.retCode = sky::AssetBuildRetCode::FAILED;
                        result.error   = "missing upstream source";
                        return false;
                    }
                    std::string depCooked;
                    if (!ReadStringTestPayload(am, depSrc->uuid, request.target, depCooked)) {
                        result.retCode = sky::AssetBuildRetCode::FAILED;
                        result.error   = "failed to read upstream cooked product";
                        return false;
                    }
                    asset->AddDependencies(depSrc->uuid);
                    combined += "|upstream[" + depCooked + "]";
                    return true;
                });
                if (!ok) {
                    return;
                }
                asset->payload = std::move(combined);
            } else {
                asset->payload = "cooked:" + text;
            }

            if (const auto st = am.SaveAsset(asset, request.target, request.publication); !st) {
                result.retCode = sky::AssetBuildRetCode::FAILED;
                result.error   = st.Describe();
                return;
            }
            result.retCode = sky::AssetBuildRetCode::SUCCESS;
        }

    private:
        sky::AssetDataBase      &db;
        sky::AssetManager       &am;
        DagTestBuilderConfig     config;
        std::vector<std::string> extensions;
    };

    struct ScopedSignalDisconnect {
        sky::IAssetEvent *listener = nullptr;

        explicit ScopedSignalDisconnect(sky::IAssetEvent *ev) : listener(ev)
        {
        }

        ScopedSignalDisconnect(const ScopedSignalDisconnect &)            = delete;
        ScopedSignalDisconnect &operator=(const ScopedSignalDisconnect &) = delete;

        ~ScopedSignalDisconnect()
        {
            if (listener != nullptr) {
                sky::AssetEvent::DisConnect(listener);
            }
            sky::ThreadDispatcher::Get()->Dispatch(sky::ThreadRole::Main);
            (void)sky::ThreadDispatcher::Get()->ReleaseRole(sky::ThreadRole::Main);
        }
    };

} // namespace sky_test
