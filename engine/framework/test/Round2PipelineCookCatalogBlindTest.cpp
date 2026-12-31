//
// Created on 2026/12/29.
//

#include "FrameworkTestHelpers.h"
#include "CoreTestHelpers.h"

#include <core/archive/BinaryData.h>
#include <core/archive/MemoryStreamArchive.h>
#include <core/file/FileSystem.h>
#include <core/file/FileTransaction.h>
#include <core/name/Name.h>
#include <core/thread/ThreadDispatcher.h>
#include <core/util/Uuid.h>

#include <framework/asset/Asset.h>
#include <framework/asset/AssetBuilder.h>
#include <framework/asset/AssetBuilderManager.h>
#include <framework/asset/AssetCatalog.h>
#include <framework/asset/AssetCommon.h>
#include <framework/asset/AssetDataBase.h>
#include <framework/asset/AssetDdc.h>
#include <framework/asset/AssetDependencyProvider.h>
#include <framework/asset/AssetEvent.h>
#include <framework/asset/AssetExecutor.h>
#include <framework/asset/AssetManager.h>
#include <framework/asset/AssetProduct.h>
#include <framework/asset/AssetProductBundle.h>
#include <framework/asset/CookConfig.h>
#include <framework/asset/CookEngine.h>
#include <framework/asset/SourceSnapshot.h>
#include <framework/project/ProjectDescriptor.h>
#include <framework/project/ProjectLock.h>

#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_set>
#include <utility>
#include <vector>

using namespace sky;

namespace {

    using sky_test::ReadRawBytes;
    using sky_test::ReadStringTestPayload;
    using sky_test::ScopedFrameworkTempDir;
    using sky_test::ScopedSignalDisconnect;
    using sky_test::StringTestAsset;
    using sky_test::StringTestHandler;
    using sky_test::WriteTextFile;

    bool IsCanonicalLowerHex64(std::string_view key)
    {
        if (key.size() != 64u) {
            return false;
        }
        return std::all_of(key.begin(), key.end(), [](char ch) {
            return (ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'f');
        });
    }

    bool ClearDirectoryContents(const std::filesystem::path &dir)
    {
        std::error_code ec;
        if (!std::filesystem::exists(ToNativeFsPath(dir), ec) || ec) {
            return !ec;
        }
        for (const auto &entry : std::filesystem::directory_iterator(ToNativeFsPath(dir), ec)) {
            if (ec) {
                return false;
            }
            std::filesystem::remove_all(entry.path(), ec);
            if (ec) {
                return false;
            }
        }
        return true;
    }

    bool HasAnyTempFileInDir(const std::filesystem::path &dir)
    {
        std::error_code ec;
        if (!std::filesystem::exists(ToNativeFsPath(dir), ec) || ec) {
            return false;
        }
        for (const auto &entry : std::filesystem::directory_iterator(ToNativeFsPath(dir), ec)) {
            if (ec) {
                return true;
            }
            const auto name = entry.path().filename().string();
            if (name.find(".tmp") != std::string::npos) {
                return true;
            }
        }
        return false;
    }

    // Restores global AssetDataBase, AssetBuilderManager, AssetManager, and ThreadDispatcher state across tests.
    struct ScopedGlobalPipelineFixture {
        ScopedFrameworkTempDir tmp;
        std::filesystem::path  projectDir;
        std::filesystem::path  assetsDir;
        std::filesystem::path  configsDir;
        std::filesystem::path  cookedDir;

        AssetDataBase       *db = AssetDataBase::Get();
        AssetBuilderManager *bm = AssetBuilderManager::Get();
        AssetManager        *am = AssetManager::Get();

        FileSystemPtr       prevDbWorkFs;
        NativeFileSystemPtr prevDbEngineFs;
        FileSystemPtr       prevDbLockFs;

        NativeFileSystemPtr prevBmWorkFs;
        NativeFileSystemPtr prevBmEngineFs;
        CookConfig          prevCookCfg;
        AssetDdcConfig      prevDdcCfg;

        NativeFileSystemPtr         workFs;
        NativeFileSystemPtr         sourceFs;
        FileSystemPtr               outFs;
        std::vector<AssetBuilder *> registeredBuilders;
        std::vector<std::string>    mountedBundleKeys;

        explicit ScopedGlobalPipelineFixture(std::string_view prefix)
            : tmp(prefix)
            , projectDir(tmp.root / "project")
            , assetsDir(projectDir / "assets")
            , configsDir(projectDir / "configs")
            , cookedDir(projectDir / "Intermediate" / "cooked" / "windows")
        {
            AssetExecutor::Get()->WaitForAll();
            ThreadDispatcher::Get()->Dispatch(ThreadRole::Main);

            prevDbWorkFs   = db->GetWorkSpaceFs();
            prevDbEngineFs = db->GetEngineFs();
            prevDbLockFs   = db->GetLockFileSystem();

            prevBmWorkFs   = bm->GetWorkSpaceFs();
            prevBmEngineFs = bm->GetEngineFs();
            prevCookCfg  = bm->GetCookConfig();
            prevDdcCfg   = bm->GetAssetDdc().GetConfig();

            std::error_code ec;
            std::filesystem::create_directories(ToNativeFsPath(assetsDir), ec);
            EXPECT_FALSE(ec);
            std::filesystem::create_directories(ToNativeFsPath(configsDir), ec);
            EXPECT_FALSE(ec);

            EXPECT_TRUE(WriteTextFile(configsDir / "cook_targets.jsonc", R"({
              "targets": {
                "windows": {}
              }
            })"));

            workFs   = new NativeFileSystem(FilePath(projectDir));
            sourceFs = new NativeFileSystem(FilePath(assetsDir));

            db->Reset();
            db->SetEngineFs({});
            db->SetLockFileSystem(workFs->CreateSubSystem(".sky/locks", true));
            db->SetWorkSpaceFs(sourceFs);

            EXPECT_TRUE(am->ResetRuntimeState());
            am->SetSourceCatalog(db);

            bm->SetEngineFs({});
            std::string cfgErr;
            EXPECT_TRUE(bm->SetWorkSpaceFs(workFs, &cfgErr)) << cfgErr;
            bm->SetActivePlatform("windows");

            AssetDdcConfig ddcCfg;
            ddcCfg.rootDir = FilePath(projectDir / "cache" / "ddc");
            ddcCfg.enabled = true;
            bm->ConfigureAssetDdc(ddcCfg);
            bm->GetAssetDdc().ResetStats();

            outFs = bm->EnsureTargetOutputFs("windows", *am);
            EXPECT_NE(outFs, nullptr);
            mountedBundleKeys.emplace_back("windows");
        }

        ScopedGlobalPipelineFixture(const ScopedGlobalPipelineFixture &)            = delete;
        ScopedGlobalPipelineFixture &operator=(const ScopedGlobalPipelineFixture &) = delete;

        ~ScopedGlobalPipelineFixture()
        {
            AssetExecutor::Get()->WaitForAll();
            ThreadDispatcher::Get()->Dispatch(ThreadRole::Main);
            (void)ThreadDispatcher::Get()->ReleaseRole(ThreadRole::Main);

            for (auto *builder : registeredBuilders) {
                bm->UnRegisterBuilder(builder);
            }
            for (const auto &key : mountedBundleKeys) {
                am->UnmountProductBundle(key);
            }
            (void)am->ResetRuntimeState();
            am->SetSourceCatalog(nullptr);

            bm->ConfigureAssetDdc(prevDdcCfg);
            bm->SetEngineFs(prevBmEngineFs);
            (void)bm->SetWorkSpaceFs(prevBmWorkFs);
            bm->SetCookConfig(std::move(prevCookCfg));

            db->Reset();
            db->SetLockFileSystem(prevDbLockFs);
            db->SetEngineFs(prevDbEngineFs);
            db->SetWorkSpaceFs(prevDbWorkFs);

            AssetExecutor::Get()->WaitForAll();
        }

        template <typename BuilderT>
        BuilderT *AddBuilder(BuilderT *builder)
        {
            bm->RegisterBuilder(builder);
            registeredBuilders.push_back(builder);
            return builder;
        }
    };

    class UpstreamSnapshotBuilder final : public AssetBuilder {
    public:
        UpstreamSnapshotBuilder(std::string ext, std::string type)
            : extensions{std::move(ext)}, assetType(std::move(type))
        {
        }

        std::atomic<uint32_t> buildCount{0u};
        std::atomic<bool>     sawNullSnapshot{false};
        std::atomic<bool>     sawSnapshotMismatch{false};

        const std::vector<std::string> &GetExtensions() const override
        {
            return extensions;
        }

        std::string_view QueryType(const std::string &) const override
        {
            return assetType;
        }

        void Request(const AssetBuildRequest &request, AssetBuildResult &result) override
        {
            buildCount.fetch_add(1u, std::memory_order_acq_rel);
            if (!request.snapshot || !request.snapshot->primary.bytes || request.snapshot->primary.sha256.empty()) {
                sawNullSnapshot.store(true, std::memory_order_release);
                result.retCode = AssetBuildRetCode::FAILED;
                result.error   = "request.snapshot missing on upstream single-asset cook";
                return;
            }

            std::string fileText;
            std::string snapText;
            const auto  snapFile = request.snapshot->MakePrimaryFile();
            if (!request.file || !request.file->ReadString(fileText) || !snapFile || !snapFile->ReadString(snapText) ||
                fileText != snapText) {
                sawSnapshotMismatch.store(true, std::memory_order_release);
                result.retCode = AssetBuildRetCode::FAILED;
                result.error   = "primary file and SourceSnapshot bytes diverged";
                return;
            }

            auto *am    = AssetManager::Get();
            auto  asset = std::static_pointer_cast<StringTestAsset>(
                am->CreateBuildAsset(request.assetInfo->uuid, Name(assetType.c_str())));
            if (!asset) {
                result.retCode = AssetBuildRetCode::FAILED;
                result.error   = "missing upstream test handler";
                return;
            }
            asset->payload = "UP<" + snapText + ">";
            if (const auto st = am->SaveAsset(asset, request.target, request.publication); !st) {
                result.retCode = AssetBuildRetCode::FAILED;
                result.error   = st.Describe();
                return;
            }
            result.retCode = AssetBuildRetCode::SUCCESS;
        }

    private:
        std::vector<std::string> extensions;
        std::string              assetType;
    };

    class DownstreamRequiresUpstreamProductBuilder final : public AssetBuilder {
    public:
        DownstreamRequiresUpstreamProductBuilder(std::string ext, std::string type, Uuid upstreamId)
            : extensions{std::move(ext)}, assetType(std::move(type)), requiredUpstreamId(upstreamId)
        {
        }

        mutable std::atomic<uint32_t> gatherCount{0u};
        std::atomic<uint32_t>         buildCount{0u};
        std::atomic<bool>             sawNullSnapshot{false};
        std::atomic<bool>             sawMissingUpstreamProduct{false};

        const std::vector<std::string> &GetExtensions() const override
        {
            return extensions;
        }

        std::string_view QueryType(const std::string &) const override
        {
            return assetType;
        }

        ProductStatus GatherBuildInputs(const SourceReadView &view, BuildInputManifest &out) const override
        {
            gatherCount.fetch_add(1u, std::memory_order_acq_rel);
            if (!view.primaryFile) {
                return {ProductError::IOError, "missing SourceReadView primaryFile"};
            }
            out.upstreamProducts.push_back(requiredUpstreamId);
            return {};
        }

        void Request(const AssetBuildRequest &request, AssetBuildResult &result) override
        {
            buildCount.fetch_add(1u, std::memory_order_acq_rel);
            if (!request.snapshot || !request.snapshot->primary.bytes || request.snapshot->primary.sha256.empty()) {
                sawNullSnapshot.store(true, std::memory_order_release);
                result.retCode = AssetBuildRetCode::FAILED;
                result.error   = "request.snapshot missing on downstream single-asset cook";
                return;
            }

            auto                  *am = AssetManager::Get();
            AssetProductInspection inspected;
            std::string            upstreamCookedPayload;
            if (!am->InspectProduct(requiredUpstreamId, request.target, inspected) ||
                !ReadStringTestPayload(*am, requiredUpstreamId, request.target, upstreamCookedPayload)) {
                sawMissingUpstreamProduct.store(true, std::memory_order_release);
                result.retCode = AssetBuildRetCode::FAILED;
                result.error   = "upstream product was not cooked before downstream Request()";
                return;
            }

            std::string selfText;
            if (!request.file || !request.file->ReadString(selfText)) {
                result.retCode = AssetBuildRetCode::FAILED;
                result.error   = "failed to read downstream source";
                return;
            }

            auto asset = std::static_pointer_cast<StringTestAsset>(
                am->CreateBuildAsset(request.assetInfo->uuid, Name(assetType.c_str())));
            if (!asset) {
                result.retCode = AssetBuildRetCode::FAILED;
                result.error   = "missing downstream test handler";
                return;
            }
            AddRuntimeDependency(asset, requiredUpstreamId);
            asset->payload = "DOWN<" + selfText + ">+" + upstreamCookedPayload;
            if (const auto st = am->SaveAsset(asset, request.target, request.publication); !st) {
                result.retCode = AssetBuildRetCode::FAILED;
                result.error   = st.Describe();
                return;
            }
            result.retCode = AssetBuildRetCode::SUCCESS;
        }

    private:
        std::vector<std::string> extensions;
        std::string              assetType;
        Uuid                     requiredUpstreamId;
    };

    struct ReloadCountListener final : public IAssetEvent {
        std::atomic<uint32_t> reloadCount{0u};
        std::atomic<uint32_t> buildFinishedCount{0u};

        void OnAssetReload() override
        {
            reloadCount.fetch_add(1u, std::memory_order_acq_rel);
        }

        void OnAssetBuildFinished(const AssetBuildResult &) override
        {
            buildFinishedCount.fetch_add(1u, std::memory_order_acq_rel);
        }
    };

    class PhaseDWaveProbeBuilder final : public AssetBuilder {
    public:
        PhaseDWaveProbeBuilder(AssetDataBase &dbRef, AssetManager &amRef, std::string ext, std::string type)
            : db(dbRef), am(amRef), extensions{std::move(ext)}, assetType(std::move(type))
        {
        }

        std::mutex                            probeMutex;
        Uuid                                  probeDownstreamUuid;
        std::function<void()>                 onProbeDownstreamRequest;
        std::atomic<uint32_t>                 totalRequests{0u};

        const std::vector<std::string> &GetExtensions() const override
        {
            return extensions;
        }

        std::string_view QueryType(const std::string &) const override
        {
            return assetType;
        }

        ProductStatus GatherBuildInputs(const SourceReadView &view, BuildInputManifest &out) const override
        {
            std::string text;
            if (!view.primaryFile || !view.primaryFile->ReadString(text)) {
                return {ProductError::IOError, "failed to read wave source"};
            }
            (void)sky_test::DagTestBuilder::ForEachLine(text, [&](std::string_view line) {
                if (line.starts_with("dep:")) {
                    if (const auto depSrc = db.FindAsset(FilePath(std::string(line.substr(4u))))) {
                        out.upstreamProducts.push_back(depSrc->uuid);
                    }
                }
                return true;
            });
            return {};
        }

        void Request(const AssetBuildRequest &request, AssetBuildResult &result) override
        {
            totalRequests.fetch_add(1u, std::memory_order_acq_rel);
            const Uuid selfId = request.assetInfo->uuid;

            std::function<void()> hook;
            {
                std::lock_guard<std::mutex> lock(probeMutex);
                if (selfId == probeDownstreamUuid) {
                    hook = onProbeDownstreamRequest;
                }
            }
            if (hook) {
                hook();
            }

            std::string text;
            if (!request.file || !request.file->ReadString(text)) {
                result.retCode = AssetBuildRetCode::FAILED;
                result.error   = "failed to read primary wave file";
                return;
            }

            auto asset = std::static_pointer_cast<StringTestAsset>(am.CreateBuildAsset(selfId, Name(assetType.c_str())));
            if (!asset) {
                result.retCode = AssetBuildRetCode::FAILED;
                result.error   = "missing wave handler";
                return;
            }

            std::string combined = "SELF(" + text + ")";
            const bool  ok       = sky_test::DagTestBuilder::ForEachLine(text, [&](std::string_view line) {
                if (!line.starts_with("dep:")) {
                    return true;
                }
                const auto depSrc = db.FindAsset(FilePath(std::string(line.substr(4u))));
                if (!depSrc) {
                    result.retCode = AssetBuildRetCode::FAILED;
                    result.error   = "missing wave upstream source";
                    return false;
                }
                std::string depCooked;
                if (!ReadStringTestPayload(am, depSrc->uuid, request.target, depCooked)) {
                    result.retCode = AssetBuildRetCode::FAILED;
                    result.error   = "missing wave upstream product";
                    return false;
                }
                AddRuntimeDependency(asset, depSrc->uuid);
                combined += "<-" + depCooked;
                return true;
            });
            if (!ok) {
                return;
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
        AssetDataBase           &db;
        AssetManager            &am;
        std::vector<std::string> extensions;
        std::string              assetType;
    };

    class MissingUpstreamSourceBuilder final : public AssetBuilder {
    public:
        MissingUpstreamSourceBuilder(std::string ext, std::string type, std::vector<Uuid> declaredUpstreamSources)
            : extensions{std::move(ext)}, assetType(std::move(type)), upstreamSourceIds(std::move(declaredUpstreamSources))
        {
        }

        std::atomic<uint32_t> requestCalledCount{0u};

        const std::vector<std::string> &GetExtensions() const override
        {
            return extensions;
        }

        std::string_view QueryType(const std::string &) const override
        {
            return assetType;
        }

        ProductStatus GatherBuildInputs(const SourceReadView &, BuildInputManifest &out) const override
        {
            for (const auto &id : upstreamSourceIds) {
                out.upstreamSources.push_back(id);
            }
            return {};
        }

        void Request(const AssetBuildRequest &request, AssetBuildResult &result) override
        {
            requestCalledCount.fetch_add(1u, std::memory_order_acq_rel);
            auto *am    = AssetManager::Get();
            auto  asset = std::static_pointer_cast<StringTestAsset>(
                am->CreateBuildAsset(request.assetInfo->uuid, Name(assetType.c_str())));
            if (asset) {
                asset->payload = "should_never_build";
                (void)am->SaveAsset(asset, request.target, request.publication);
            }
            result.retCode = AssetBuildRetCode::SUCCESS;
        }

    private:
        std::vector<std::string> extensions;
        std::string              assetType;
        std::vector<Uuid>        upstreamSourceIds;
    };

    class InMemoryCatalogFile final : public IFile {
    public:
        explicit InMemoryCatalogFile(std::vector<uint8_t> payload) : bytes(std::move(payload))
        {
        }

        bool GetSize(uint64_t &outSize) const override
        {
            outSize = static_cast<uint64_t>(bytes.size());
            return true;
        }

        FileReadResult ReadRange(uint64_t offset, uint64_t size, uint8_t *out) const override
        {
            const auto total = static_cast<uint64_t>(bytes.size());
            if (offset > total || size > total - offset) {
                return {FileReadError::OutOfRange, 0u};
            }
            if (size > 0u) {
                if (out == nullptr) {
                    return {FileReadError::IOError, 0u};
                }
                std::memcpy(out, bytes.data() + static_cast<size_t>(offset), static_cast<size_t>(size));
            }
            return {FileReadError::None, size};
        }

        IStreamArchivePtr ReadAsArchive() override
        {
            return new IMemoryArchive(bytes.data(), bytes.size());
        }

        OStreamArchivePtr WriteAsArchive() override
        {
            return nullptr;
        }

        bool ReadBin(std::vector<uint8_t> &out) override
        {
            out = bytes;
            return true;
        }

        bool ReadString(std::string &out) override
        {
            out.assign(reinterpret_cast<const char *>(bytes.data()), bytes.size());
            return true;
        }

        BinaryDataPtr ReadBin() override
        {
            BinaryDataPtr ptr = new BinaryData(static_cast<uint32_t>(bytes.size()));
            if (!bytes.empty()) {
                std::memcpy(ptr->Data(), bytes.data(), bytes.size());
            }
            return ptr;
        }

        std::optional<uint64_t> AppendData(const char *, uint64_t) override
        {
            return std::nullopt;
        }

        std::string GetPath() const override
        {
            return {};
        }

    private:
        std::vector<uint8_t> bytes;
    };

    // Custom read-only IFileSystem returning the default empty GetPath() to test pointer-keyed AssetCatalogCache slots.
    class EmptyPathMemoryCatalogFs final : public IFileSystem {
    public:
        explicit EmptyPathMemoryCatalogFs(std::vector<uint8_t> initialCatalogBytes)
            : catalogBytes(std::move(initialCatalogBytes))
        {
        }

        void UpdateCatalogBytes(std::vector<uint8_t> nextBytes)
        {
            std::lock_guard<std::mutex> lock(mutex);
            catalogBytes = std::move(nextBytes);
        }

        bool FileExist(const FilePath &path) const override
        {
            return path.FileName() == ASSET_CATALOG_FILENAME;
        }

        FilePtr OpenFile(const FilePath &name) override
        {
            if (name.FileName() != ASSET_CATALOG_FILENAME) {
                return nullptr;
            }
            std::lock_guard<std::mutex> lock(mutex);
            return new InMemoryCatalogFile(catalogBytes);
        }

        FilePtr CreateOrOpenFile(const FilePath &) override
        {
            return nullptr;
        }

    private:
        mutable std::mutex   mutex;
        std::vector<uint8_t> catalogBytes;
    };

    bool MakeSerializedCatalogBytes(std::span<const AssetCatalogEntry> entries, std::vector<uint8_t> &outBytes)
    {
        const AssetCatalog cat = AssetCatalog::FromEntries(entries);
        return cat.Serialize(outBytes);
    }

} // namespace

TEST(Round2PipelineCookCatalogBlindTest, AllowCookAutoCooksUpstreamWritesScatV2CookKeyAndHitsDdcAfterCookedWipe)
{
    ScopedGlobalPipelineFixture env("r2_allow_cook_unified");

    env.am->RegisterAssetHandler("R2AllowCookUpAsset", new StringTestHandler());
    env.am->RegisterAssetHandler("R2AllowCookDownAsset", new StringTestHandler());

    ASSERT_TRUE(WriteTextFile(env.assetsDir / "upstream.r2up", "up_body_v1"));
    ASSERT_TRUE(WriteTextFile(env.assetsDir / "downstream.r2down", "down_body_v1"));

    const auto *upBuilder = env.AddBuilder(new UpstreamSnapshotBuilder(".r2up", "R2AllowCookUpAsset"));

    const auto upSrc = env.db->RegisterAsset(FilePath("upstream.r2up"), false);
    ASSERT_NE(upSrc, nullptr);

    const auto *downBuilder = env.AddBuilder(
        new DownstreamRequiresUpstreamProductBuilder(".r2down", "R2AllowCookDownAsset", upSrc->uuid));

    const auto downSrc = env.db->RegisterAsset(FilePath("downstream.r2down"), false);
    ASSERT_NE(downSrc, nullptr);

    EXPECT_FALSE(env.am->HasProduct(upSrc->uuid, "windows"));
    EXPECT_FALSE(env.am->HasProduct(downSrc->uuid, "windows"));

    // 1. On-demand AllowCook on downstream auto-cooks upstream first, populates SourceSnapshot, and commits SCAT v2.
    const auto downAsset = env.am->LoadAsset(downSrc->uuid, AssetLoadPolicy::AllowCook);
    ASSERT_NE(downAsset, nullptr);
    downAsset->BlockUntilLoaded();

    EXPECT_FALSE(upBuilder->sawNullSnapshot.load(std::memory_order_acquire));
    EXPECT_FALSE(upBuilder->sawSnapshotMismatch.load(std::memory_order_acquire));
    EXPECT_FALSE(downBuilder->sawNullSnapshot.load(std::memory_order_acquire));
    EXPECT_FALSE(downBuilder->sawMissingUpstreamProduct.load(std::memory_order_acquire));
    ASSERT_EQ(downAsset->GetStatus(), AssetBase::Status::LOADED);
    EXPECT_EQ(downAsset->GetLoadError(), AssetLoadError::None);
    EXPECT_EQ(upBuilder->buildCount.load(std::memory_order_acquire), 1u);
    EXPECT_EQ(downBuilder->buildCount.load(std::memory_order_acquire), 1u);
    EXPECT_EQ(std::static_pointer_cast<StringTestAsset>(downAsset)->payload, "DOWN<down_body_v1>+UP<up_body_v1>");

    FileSystemPtr cookedReadFs = new NativeFileSystem(FilePath(env.cookedDir), true);
    AssetCatalog  firstCatalog;
    ASSERT_TRUE(AssetCatalog::Load(cookedReadFs, firstCatalog));
    AssetCatalogEntry upEntry;
    AssetCatalogEntry downEntry;
    ASSERT_TRUE(firstCatalog.GetEntry(upSrc->uuid, upEntry));
    ASSERT_TRUE(firstCatalog.GetEntry(downSrc->uuid, downEntry));
    EXPECT_TRUE(IsCanonicalLowerHex64(upEntry.cookKey)) << "upEntry.cookKey=" << upEntry.cookKey;
    EXPECT_TRUE(IsCanonicalLowerHex64(downEntry.cookKey)) << "downEntry.cookKey=" << downEntry.cookKey;

    std::error_code ec;
    EXPECT_TRUE(std::filesystem::exists(ToNativeFsPath(env.projectDir / "cache" / "ddc" / "v1"), ec));
    EXPECT_FALSE(ec);

    // 2. Wipe Intermediate/cooked/windows/ while retaining cache/ddc/v1/ and reload with AllowCook: 0 builder runs.
    AssetExecutor::Get()->WaitForAll();
    env.am->UnmountProductBundle("windows");
    ASSERT_TRUE(env.am->ResetRuntimeState());
    ASSERT_TRUE(ClearDirectoryContents(env.cookedDir));

    env.am->SetSourceCatalog(env.db);
    env.outFs = env.bm->EnsureTargetOutputFs("windows", *env.am);
    ASSERT_NE(env.outFs, nullptr);

    EXPECT_FALSE(env.am->HasProduct(upSrc->uuid, "windows"));
    EXPECT_FALSE(env.am->HasProduct(downSrc->uuid, "windows"));

    const auto ddcDownAsset = env.am->LoadAsset(downSrc->uuid, AssetLoadPolicy::AllowCook);
    ASSERT_NE(ddcDownAsset, nullptr);
    ddcDownAsset->BlockUntilLoaded();
    ASSERT_EQ(ddcDownAsset->GetStatus(), AssetBase::Status::LOADED);
    EXPECT_EQ(ddcDownAsset->GetLoadError(), AssetLoadError::None);
    EXPECT_EQ(std::static_pointer_cast<StringTestAsset>(ddcDownAsset)->payload, "DOWN<down_body_v1>+UP<up_body_v1>");

    EXPECT_EQ(upBuilder->buildCount.load(std::memory_order_acquire), 1u);
    EXPECT_EQ(downBuilder->buildCount.load(std::memory_order_acquire), 1u);

    AssetCatalog ddcCatalog;
    ASSERT_TRUE(AssetCatalog::Load(cookedReadFs, ddcCatalog));
    AssetCatalogEntry ddcUpEntry;
    AssetCatalogEntry ddcDownEntry;
    ASSERT_TRUE(ddcCatalog.GetEntry(upSrc->uuid, ddcUpEntry));
    ASSERT_TRUE(ddcCatalog.GetEntry(downSrc->uuid, ddcDownEntry));
    EXPECT_EQ(ddcUpEntry.cookKey, upEntry.cookKey);
    EXPECT_EQ(ddcDownEntry.cookKey, downEntry.cookKey);
}

TEST(Round2PipelineCookCatalogBlindTest, RequestCookRoutesThroughCookEngineWithUpstreamClosureAndDdcHit)
{
    ScopedGlobalPipelineFixture env("r2_request_cook_unified");

    env.am->RegisterAssetHandler("R2ReqCookUpAsset", new StringTestHandler());
    env.am->RegisterAssetHandler("R2ReqCookDownAsset", new StringTestHandler());

    ASSERT_TRUE(WriteTextFile(env.assetsDir / "req_up.r2requp", "req_up_v1"));
    ASSERT_TRUE(WriteTextFile(env.assetsDir / "req_down.r2reqdown", "req_down_v1"));

    const auto *upBuilder = env.AddBuilder(new UpstreamSnapshotBuilder(".r2requp", "R2ReqCookUpAsset"));
    const auto  upSrc     = env.db->RegisterAsset(FilePath("req_up.r2requp"), false);
    ASSERT_NE(upSrc, nullptr);

    const auto *downBuilder = env.AddBuilder(
        new DownstreamRequiresUpstreamProductBuilder(".r2reqdown", "R2ReqCookDownAsset", upSrc->uuid));
    const auto downSrc = env.db->RegisterAsset(FilePath("req_down.r2reqdown"), false);
    ASSERT_NE(downSrc, nullptr);

    std::mutex              cbMutex;
    std::optional<AssetBuildResult> firstResult;
    env.bm->RequestCook(downSrc->uuid, "windows", [&](const AssetBuildResult &res) {
        std::lock_guard<std::mutex> lock(cbMutex);
        firstResult = res;
    });
    AssetExecutor::Get()->WaitForAll();

    {
        std::lock_guard<std::mutex> lock(cbMutex);
        ASSERT_TRUE(firstResult.has_value());
        EXPECT_NE(firstResult->retCode, AssetBuildRetCode::FAILED) << firstResult->error;
    }
    EXPECT_FALSE(upBuilder->sawNullSnapshot.load(std::memory_order_acquire));
    EXPECT_FALSE(downBuilder->sawNullSnapshot.load(std::memory_order_acquire));
    EXPECT_FALSE(downBuilder->sawMissingUpstreamProduct.load(std::memory_order_acquire));
    EXPECT_EQ(upBuilder->buildCount.load(std::memory_order_acquire), 1u);
    EXPECT_EQ(downBuilder->buildCount.load(std::memory_order_acquire), 1u);

    FileSystemPtr cookedReadFs = new NativeFileSystem(FilePath(env.cookedDir), true);
    AssetCatalog  cookedCat;
    ASSERT_TRUE(AssetCatalog::Load(cookedReadFs, cookedCat));
    AssetCatalogEntry upCatEntry;
    AssetCatalogEntry downCatEntry;
    ASSERT_TRUE(cookedCat.GetEntry(upSrc->uuid, upCatEntry));
    ASSERT_TRUE(cookedCat.GetEntry(downSrc->uuid, downCatEntry));
    EXPECT_TRUE(IsCanonicalLowerHex64(upCatEntry.cookKey));
    EXPECT_TRUE(IsCanonicalLowerHex64(downCatEntry.cookKey));

    // Wipe cooked outputs while keeping DDC and invoke RequestCook again: served from DDC without builder execution.
    env.am->UnmountProductBundle("windows");
    ASSERT_TRUE(env.am->ResetRuntimeState());
    ASSERT_TRUE(ClearDirectoryContents(env.cookedDir));
    env.am->SetSourceCatalog(env.db);
    env.outFs = env.bm->EnsureTargetOutputFs("windows", *env.am);
    ASSERT_NE(env.outFs, nullptr);

    std::optional<AssetBuildResult> secondResult;
    env.bm->RequestCook(downSrc->uuid, "windows", [&](const AssetBuildResult &res) {
        std::lock_guard<std::mutex> lock(cbMutex);
        secondResult = res;
    });
    AssetExecutor::Get()->WaitForAll();

    {
        std::lock_guard<std::mutex> lock(cbMutex);
        ASSERT_TRUE(secondResult.has_value());
        EXPECT_TRUE(secondResult->retCode == AssetBuildRetCode::SUCCESS ||
                    secondResult->retCode == AssetBuildRetCode::SKIPPED)
            << secondResult->error;
    }
    EXPECT_EQ(upBuilder->buildCount.load(std::memory_order_acquire), 1u);
    EXPECT_EQ(downBuilder->buildCount.load(std::memory_order_acquire), 1u);

    const auto loadedDown = env.am->LoadAsset(downSrc->uuid, AssetLoadPolicy::ProductsOnly);
    ASSERT_NE(loadedDown, nullptr);
    loadedDown->BlockUntilLoaded();
    ASSERT_TRUE(loadedDown->IsLoaded());
    EXPECT_EQ(std::static_pointer_cast<StringTestAsset>(loadedDown)->payload, "DOWN<req_down_v1>+UP<req_up_v1>");
}

TEST(Round2PipelineCookCatalogBlindTest, SinglePhaseDCatalogCommitNoMidWaveReloadAndZeroChurnIncrementalDdcHits)
{
    ScopedGlobalPipelineFixture env("r2_phase_d_zero_churn");

    env.am->RegisterAssetHandler("R2PhaseDWaveAsset", new StringTestHandler());
    auto *waveBuilder = env.AddBuilder(
        new PhaseDWaveProbeBuilder(*env.db, *env.am, ".r2wave", "R2PhaseDWaveAsset"));

    ASSERT_TRUE(WriteTextFile(env.assetsDir / "a.r2wave", "a_v1"));
    ASSERT_TRUE(WriteTextFile(env.assetsDir / "b.r2wave", "dep:a.r2wave\nb_v1"));
    ASSERT_TRUE(WriteTextFile(env.assetsDir / "c.r2wave", "c_v1"));

    const auto srcA = env.db->RegisterAsset(FilePath("a.r2wave"), false);
    const auto srcB = env.db->RegisterAsset(FilePath("b.r2wave"), false);
    const auto srcC = env.db->RegisterAsset(FilePath("c.r2wave"), false);
    ASSERT_TRUE(srcA != nullptr && srcB != nullptr && srcC != nullptr);

    CookEngine engine(*env.db, *env.bm, *env.am, env.bm->GetAssetDdc());

    CookSessionOptions seedOpts;
    seedOpts.target     = "windows";
    seedOpts.outputFs   = env.outFs;
    seedOpts.emitEvents = false;
    const auto seedRep  = engine.Run(seedOpts);
    ASSERT_TRUE(seedRep.Succeeded()) << (seedRep.errors.empty() ? "" : seedRep.errors.front());
    ASSERT_TRUE(seedRep.catalogCommitted);
    ThreadDispatcher::Get()->Dispatch(ThreadRole::Main);

    // Pre-load A(v1) in AssetManager and record on-disk catalog.bin bytes prior to v2 multi-wave recook.
    const auto initialLoadedA = env.am->LoadAsset(srcA->uuid, AssetLoadPolicy::ProductsOnly);
    ASSERT_NE(initialLoadedA, nullptr);
    initialLoadedA->BlockUntilLoaded();
    ASSERT_TRUE(initialLoadedA->IsLoaded());
    ThreadDispatcher::Get()->Dispatch(ThreadRole::Main);

    std::vector<uint8_t> catalogBytesBeforeV2;
    ASSERT_TRUE(ReadRawBytes(env.cookedDir / ASSET_CATALOG_FILENAME, catalogBytesBeforeV2));
    ASSERT_FALSE(catalogBytesBeforeV2.empty());

    ReloadCountListener listenerA;
    ReloadCountListener listenerB;
    ReloadCountListener listenerC;
    AssetEvent::Connect(srcA->uuid, &listenerA);
    AssetEvent::Connect(srcB->uuid, &listenerB);
    AssetEvent::Connect(srcC->uuid, &listenerC);
    ScopedSignalDisconnect discA(&listenerA);
    ScopedSignalDisconnect discB(&listenerB);
    ScopedSignalDisconnect discC(&listenerC);

    std::atomic<bool>     wave2ProbeRan{false};
    std::atomic<uint32_t> reloadCountASeenMidWave{999u};
    std::atomic<bool>     catalogUnchangedMidWave{false};
    {
        std::lock_guard<std::mutex> lock(waveBuilder->probeMutex);
        waveBuilder->probeDownstreamUuid      = srcB->uuid;
        waveBuilder->onProbeDownstreamRequest = [&]() {
            reloadCountASeenMidWave.store(listenerA.reloadCount.load(std::memory_order_acquire), std::memory_order_release);
            std::vector<uint8_t> midWaveCatalog;
            if (ReadRawBytes(env.cookedDir / ASSET_CATALOG_FILENAME, midWaveCatalog)) {
                catalogUnchangedMidWave.store(midWaveCatalog == catalogBytesBeforeV2, std::memory_order_release);
            }
            wave2ProbeRan.store(true, std::memory_order_release);
        };
    }

    ASSERT_TRUE(env.db->WriteSource(srcA->uuid, "a_v2"));
    ASSERT_TRUE(env.db->WriteSource(srcB->uuid, "dep:a.r2wave\nb_v2"));

    CookSessionOptions v2Opts;
    v2Opts.target     = "windows";
    v2Opts.outputFs   = env.outFs;
    v2Opts.emitEvents = true;
    const auto v2Rep  = engine.Run(v2Opts);
    ThreadDispatcher::Get()->Dispatch(ThreadRole::Main);

    ASSERT_TRUE(v2Rep.Succeeded()) << (v2Rep.errors.empty() ? "" : v2Rep.errors.front());
    EXPECT_TRUE(v2Rep.catalogCommitted);
    EXPECT_TRUE(wave2ProbeRan.load(std::memory_order_acquire));
    EXPECT_EQ(reloadCountASeenMidWave.load(std::memory_order_acquire), 0u);
    EXPECT_TRUE(catalogUnchangedMidWave.load(std::memory_order_acquire));
    EXPECT_EQ(listenerA.reloadCount.load(std::memory_order_acquire), 1u);

    std::vector<uint8_t> catalogBytesAfterV2;
    ASSERT_TRUE(ReadRawBytes(env.cookedDir / ASSET_CATALOG_FILENAME, catalogBytesAfterV2));
    EXPECT_NE(catalogBytesAfterV2, catalogBytesBeforeV2);

    {
        std::lock_guard<std::mutex> lock(waveBuilder->probeMutex);
        waveBuilder->onProbeDownstreamRequest = {};
    }

    // Load A(v2), B(v2), and C(v1) into runtime cache, then modify ONLY C and run full incremental cook.
    const auto loadedA = env.am->LoadAsset(srcA->uuid, AssetLoadPolicy::ProductsOnly);
    const auto loadedB = env.am->LoadAsset(srcB->uuid, AssetLoadPolicy::ProductsOnly);
    const auto loadedC = env.am->LoadAsset(srcC->uuid, AssetLoadPolicy::ProductsOnly);
    ASSERT_TRUE(loadedA != nullptr && loadedB != nullptr && loadedC != nullptr);
    loadedA->BlockUntilLoaded();
    loadedB->BlockUntilLoaded();
    loadedC->BlockUntilLoaded();
    ASSERT_TRUE(loadedA->IsLoaded() && loadedB->IsLoaded() && loadedC->IsLoaded());

    const uint64_t genA = env.am->GetAssetGeneration(srcA->uuid);
    const uint64_t genB = env.am->GetAssetGeneration(srcB->uuid);
    const uint64_t genC = env.am->GetAssetGeneration(srcC->uuid);

    listenerA.reloadCount.store(0u, std::memory_order_release);
    listenerB.reloadCount.store(0u, std::memory_order_release);
    listenerC.reloadCount.store(0u, std::memory_order_release);

    ASSERT_TRUE(env.db->WriteSource(srcC->uuid, "c_v2_modified"));

    CookSessionOptions incOpts;
    incOpts.target     = "windows";
    incOpts.outputFs   = env.outFs;
    incOpts.emitEvents = true;
    const auto incRep  = engine.Run(incOpts);
    ThreadDispatcher::Get()->Dispatch(ThreadRole::Main);

    ASSERT_TRUE(incRep.Succeeded()) << (incRep.errors.empty() ? "" : incRep.errors.front());
    EXPECT_TRUE(incRep.catalogCommitted);
    EXPECT_EQ(incRep.builtCount, 1u);
    EXPECT_GE(incRep.ddcHitCount, 2u);

    EXPECT_EQ(env.am->GetAssetGeneration(srcA->uuid), genA);
    EXPECT_EQ(env.am->GetAssetGeneration(srcB->uuid), genB);
    EXPECT_GT(env.am->GetAssetGeneration(srcC->uuid), genC);

    EXPECT_EQ(env.am->FindAsset(srcA->uuid), loadedA);
    EXPECT_EQ(env.am->FindAsset(srcB->uuid), loadedB);
    EXPECT_EQ(listenerA.reloadCount.load(std::memory_order_acquire), 0u);
    EXPECT_EQ(listenerB.reloadCount.load(std::memory_order_acquire), 0u);
    EXPECT_EQ(listenerC.reloadCount.load(std::memory_order_acquire), 1u);
}

TEST(Round2PipelineCookCatalogBlindTest, CookEngineFailsClosedOnMissingDeclaredUpstreamSources)
{
    ScopedGlobalPipelineFixture env("r2_missing_upstream_src");

    env.am->RegisterAssetHandler("R2MissingUsrcAsset", new StringTestHandler());

    ASSERT_TRUE(WriteTextFile(env.assetsDir / "valid_helper.txt", "helper_v1"));
    const auto validUpstream = env.db->RegisterAsset(FilePath("valid_helper.txt"), false);
    ASSERT_NE(validUpstream, nullptr);

    const Uuid missingRandomUuid = Uuid::Create();
    auto      *badBuilder        = env.AddBuilder(
        new MissingUpstreamSourceBuilder(".r2badusrc", "R2MissingUsrcAsset", {validUpstream->uuid, missingRandomUuid}));

    ASSERT_TRUE(WriteTextFile(env.assetsDir / "consumer.r2badusrc", "consumer_body"));
    const auto consumerSrc = env.db->RegisterAsset(FilePath("consumer.r2badusrc"), false);
    ASSERT_NE(consumerSrc, nullptr);

    SnapshotFileCache               snapCache;
    std::shared_ptr<SourceSnapshot> captured;
    std::string                     snapErr;
    const auto snapStatus = CaptureSourceSnapshot(*env.db, badBuilder, consumerSrc->uuid, snapCache, captured, snapErr);
    EXPECT_FALSE(static_cast<bool>(snapStatus));
    EXPECT_EQ(captured, nullptr);

    CookEngine         engine(*env.db, *env.bm, *env.am, env.bm->GetAssetDdc());
    CookSessionOptions opts;
    opts.target     = "windows";
    opts.outputFs   = env.outFs;
    opts.emitEvents = false;

    const auto report = engine.Run(opts);
    EXPECT_FALSE(report.Succeeded());
    EXPECT_GE(report.failedCount, 1u);
    EXPECT_FALSE(report.errors.empty());
    EXPECT_EQ(badBuilder->requestCalledCount.load(std::memory_order_acquire), 0u);
    EXPECT_FALSE(env.outFs->FileExist(ProductFilePath(consumerSrc->uuid)));
}

TEST(Round2PipelineCookCatalogBlindTest, AssetManagerBuildDependencyGraphPreservesUncookedSourceGraphEdges)
{
    ScopedGlobalPipelineFixture env("r2_additive_dep_graph");

    const Uuid sharedLeaf      = Uuid::Create();
    const Uuid srcOnlyLeaf     = Uuid::Create();
    const Uuid cookedOnlyLeaf  = Uuid::Create();
    const Uuid manualSrcParent = Uuid::Create();
    const Uuid cookedParent    = Uuid::Create();

    ASSERT_TRUE(WriteTextFile(env.assetsDir / "src_parent.txt", "uncooked"));
    const auto dbSrcParent = env.db->RegisterAsset(FilePath("src_parent.txt"), false);
    ASSERT_NE(dbSrcParent, nullptr);
    env.db->SetBuildDependencies(dbSrcParent->uuid, {sharedLeaf, srcOnlyLeaf});

    AssetDependencyGraph graph;
    env.db->BuildDependencyGraph(graph);
    graph.Add(manualSrcParent, {sharedLeaf});

    AssetCatalogEntry cookedParentEntry;
    cookedParentEntry.uuid         = cookedParent;
    cookedParentEntry.type         = "R2DepGraphAsset";
    cookedParentEntry.path         = "cooked/parent.asset";
    cookedParentEntry.dependencies = {{sharedLeaf, 0u}, {cookedOnlyLeaf, 0u}};

    AssetCatalogEntry sharedLeafEntry;
    sharedLeafEntry.uuid = sharedLeaf;
    sharedLeafEntry.type = "R2DepGraphAsset";
    sharedLeafEntry.path = "cooked/shared_leaf.asset";

    std::vector<uint8_t> catBytes;
    const std::vector<AssetCatalogEntry> entries = {cookedParentEntry, sharedLeafEntry};
    ASSERT_TRUE(MakeSerializedCatalogBytes(entries, catBytes));

    FileSystemPtr memBundleFs = new EmptyPathMemoryCatalogFs(std::move(catBytes));
    env.am->AddAssetProductBundle(new AssetProductBundle(memBundleFs, "r2_dep_bundle"));
    env.mountedBundleKeys.emplace_back("r2_dep_bundle");

    env.am->BuildDependencyGraph(graph);

    const auto dependents = graph.Dependents(sharedLeaf);
    const std::unordered_set<Uuid> dependentSet(dependents.begin(), dependents.end());
    EXPECT_TRUE(dependentSet.contains(dbSrcParent->uuid));
    EXPECT_TRUE(dependentSet.contains(manualSrcParent));
    EXPECT_TRUE(dependentSet.contains(cookedParent));

    const auto srcDeps = graph.Dependencies(dbSrcParent->uuid);
    const std::unordered_set<Uuid> srcDepSet(srcDeps.begin(), srcDeps.end());
    EXPECT_TRUE(srcDepSet.contains(sharedLeaf));
    EXPECT_TRUE(srcDepSet.contains(srcOnlyLeaf));

    const auto cookedDeps = graph.Dependencies(cookedParent);
    const std::unordered_set<Uuid> cookedDepSet(cookedDeps.begin(), cookedDeps.end());
    EXPECT_TRUE(cookedDepSet.contains(sharedLeaf));
    EXPECT_TRUE(cookedDepSet.contains(cookedOnlyLeaf));
}

TEST(Round2PipelineCookCatalogBlindTest, AssetCatalogCacheIsolatesDistinctEmptyPathFileSystemsAcrossMountAndUnmount)
{
    ScopedGlobalPipelineFixture env("r2_empty_path_catalog_cache");

    const Uuid uuid1 = Uuid::Create();
    const Uuid uuid2 = Uuid::Create();
    const Uuid uuid3 = Uuid::Create();
    const Uuid dep1  = Uuid::Create();
    const Uuid dep2  = Uuid::Create();

    AssetCatalogEntry entry1;
    entry1.uuid         = uuid1;
    entry1.type         = "R2MemAsset";
    entry1.path         = "alpha/one.asset";
    entry1.dependencies = {{dep1, 0u}};

    AssetCatalogEntry entry2;
    entry2.uuid         = uuid2;
    entry2.type         = "R2MemAsset";
    entry2.path         = "beta/two.asset";
    entry2.dependencies = {{dep2, 0u}};

    AssetCatalogEntry entry3;
    entry3.uuid = uuid3;
    entry3.type = "R2MemAsset";
    entry3.path = "gamma/three.asset";

    std::vector<uint8_t> catBytes1;
    std::vector<uint8_t> catBytes2;
    std::vector<uint8_t> catBytes3;
    ASSERT_TRUE(MakeSerializedCatalogBytes(std::span<const AssetCatalogEntry>(&entry1, 1u), catBytes1));
    ASSERT_TRUE(MakeSerializedCatalogBytes(std::span<const AssetCatalogEntry>(&entry2, 1u), catBytes2));
    ASSERT_TRUE(MakeSerializedCatalogBytes(std::span<const AssetCatalogEntry>(&entry3, 1u), catBytes3));

    CounterPtr<EmptyPathMemoryCatalogFs> fs1 = new EmptyPathMemoryCatalogFs(catBytes1);
    CounterPtr<EmptyPathMemoryCatalogFs> fs2 = new EmptyPathMemoryCatalogFs(catBytes2);
    CounterPtr<EmptyPathMemoryCatalogFs> fs3 = new EmptyPathMemoryCatalogFs(catBytes3);
    ASSERT_TRUE(fs1->GetPath().GetStr().empty());
    ASSERT_TRUE(fs2->GetPath().GetStr().empty());
    ASSERT_TRUE(fs3->GetPath().GetStr().empty());

    // Direct AssetCatalogCache verification across distinct empty-path IFileSystem instances.
    {
        AssetCatalogCache directCache;
        const auto        snap1 = directCache.Get(fs1);
        const auto        snap2 = directCache.Get(fs2);
        ASSERT_NE(snap1, nullptr);
        ASSERT_NE(snap2, nullptr);
        EXPECT_NE(snap1.get(), snap2.get());
        EXPECT_EQ(snap1->FindPath("alpha/one.asset"), uuid1);
        EXPECT_EQ(snap1->FindPath("beta/two.asset"), Uuid{});
        EXPECT_EQ(snap2->FindPath("beta/two.asset"), uuid2);
        EXPECT_EQ(snap2->FindPath("alpha/one.asset"), Uuid{});

        directCache.Invalidate(fs1);
        EXPECT_EQ(directCache.Get(fs2).get(), snap2.get());
    }

    // Mounted AssetProductBundle resolution and selective unmount on AssetManager.
    env.am->AddAssetProductBundle(new AssetProductBundle(fs1, "mem1"));
    env.am->AddAssetProductBundle(new AssetProductBundle(fs2, "mem2"));
    env.mountedBundleKeys.emplace_back("mem1");
    env.mountedBundleKeys.emplace_back("mem2");

    EXPECT_EQ(env.am->ResolveProductPath("alpha/one.asset"), uuid1);
    EXPECT_EQ(env.am->ResolveProductPath("beta/two.asset"), uuid2);

    std::vector<AssetCatalogDep> deps1;
    std::vector<AssetCatalogDep> deps2;
    ASSERT_TRUE(env.am->GetCatalogDependencies(uuid1, deps1));
    ASSERT_EQ(deps1.size(), 1u);
    EXPECT_EQ(deps1[0].uuid, dep1);
    ASSERT_TRUE(env.am->GetCatalogDependencies(uuid2, deps2));
    ASSERT_EQ(deps2.size(), 1u);
    EXPECT_EQ(deps2[0].uuid, dep2);

    env.am->UnmountProductBundle("mem1");
    EXPECT_EQ(env.am->ResolveProductPath("alpha/one.asset"), Uuid{});
    EXPECT_FALSE(env.am->GetCatalogDependencies(uuid1, deps1));
    EXPECT_EQ(env.am->ResolveProductPath("beta/two.asset"), uuid2);
    deps2.clear();
    ASSERT_TRUE(env.am->GetCatalogDependencies(uuid2, deps2));
    ASSERT_EQ(deps2.size(), 1u);
    EXPECT_EQ(deps2[0].uuid, dep2);

    env.am->AddAssetProductBundle(new AssetProductBundle(fs3, "mem3"));
    env.mountedBundleKeys.emplace_back("mem3");
    EXPECT_EQ(env.am->ResolveProductPath("beta/two.asset"), uuid2);
    EXPECT_EQ(env.am->ResolveProductPath("gamma/three.asset"), uuid3);
}

TEST(Round2PipelineCookCatalogBlindTest, OsBackedProjectLockAndAtomicProjectDescriptorWrite)
{
    ScopedFrameworkTempDir tmp("r2_project_lock_desc");
    const auto             projDir  = tmp.root / "proj";
    const auto             cacheDir = projDir / "cache";
    std::error_code        ec;
    std::filesystem::create_directories(ToNativeFsPath(cacheDir), ec);
    ASSERT_FALSE(ec);

    const std::string projRoot = projDir.string();

    // 1. Pre-existing unlocked cache/editor.lock with fake PID text is acquired cleanly via OS FileLockPtr.
    ASSERT_TRUE(WriteTextFile(cacheDir / "editor.lock", "99999999\n"));

    ProjectLock lock1;
    ASSERT_TRUE(lock1.Acquire(projRoot));
    EXPECT_TRUE(lock1.IsLocked());

    // While lock1 is held, another ProjectLock AND a raw NativeFileSystem OS file lock probe MUST fail.
    ProjectLock lock2;
    EXPECT_FALSE(lock2.Acquire(projRoot));
    EXPECT_FALSE(lock2.IsLocked());

    NativeFileSystem projFs{FilePath(projDir)};
    {
        FileLockPtr probeLock;
        const auto  probeStatus = projFs.AcquireFileLock(FilePath("cache/editor.lock"), probeLock);
        EXPECT_FALSE(static_cast<bool>(probeStatus));
        EXPECT_EQ(probeStatus.error, FileOperationError::Busy);
        EXPECT_EQ(probeLock, nullptr);
    }

    // Releasing lock1 allows lock2 to acquire immediately.
    lock1.Release();
    EXPECT_FALSE(lock1.IsLocked());
    ASSERT_TRUE(lock2.Acquire(projRoot));
    EXPECT_TRUE(lock2.IsLocked());
    lock2.Release();
    EXPECT_FALSE(lock2.IsLocked());

    // Holding an external OS advisory lock on cache/editor.lock containing fake dead PID text blocks ProjectLock.
    ASSERT_TRUE(WriteTextFile(cacheDir / "editor.lock", "99999999\n"));
    {
        FileLockPtr externalOsLock;
        ASSERT_TRUE(static_cast<bool>(projFs.AcquireFileLock(FilePath("cache/editor.lock"), externalOsLock)));
        ASSERT_NE(externalOsLock, nullptr);

        ProjectLock lockWhileExternalHeld;
        EXPECT_FALSE(lockWhileExternalHeld.Acquire(projRoot));
        EXPECT_FALSE(lockWhileExternalHeld.IsLocked());
    }

    {
        ProjectLock scopedLock;
        ASSERT_TRUE(scopedLock.Acquire(projRoot));
    }
    ProjectLock afterDestructorLock;
    ASSERT_TRUE(afterDestructorLock.Acquire(projRoot));
    afterDestructorLock.Release();

    // 2. Atomic ProjectDescriptor::Write (overwrite without temp residue, directory rejection, and >260-char paths).
    const auto        skyprojPath = (projDir / "Game.skyproj").string();
    ProjectDescriptor descV1;
    descV1.id              = "r2-game";
    descV1.name            = "R2Game";
    descV1.engineVersion   = kEngineVersion;
    descV1.defaultScene    = "levels/main.world";
    descV1.rhi             = "vulkan";
    descV1.versionName     = "1.2";
    descV1.versionCode     = 4;
    descV1.modules         = {ProjectEntryRef{"CoreMod", true, false, {}}};
    descV1.plugins         = {ProjectEntryRef{"terrain", false, true, R"({"tier":2})"}};
    descV1.resourceModules = {"modules/ui/resources.json"};

    ASSERT_TRUE(descV1.Write(skyprojPath));
    EXPECT_FALSE(HasAnyTempFileInDir(projDir));

    ProjectDescriptor descV2 = descV1;
    descV2.defaultScene      = "levels/act2.world";
    descV2.versionCode       = 5;
    ASSERT_TRUE(descV2.Write(skyprojPath));
    EXPECT_FALSE(HasAnyTempFileInDir(projDir));

    ProjectDescriptor reloaded;
    ASSERT_TRUE(reloaded.Read(skyprojPath));
    EXPECT_EQ(reloaded.defaultScene, "levels/act2.world");
    EXPECT_EQ(reloaded.versionCode, 5);
    EXPECT_EQ(reloaded.modules, descV2.modules);
    EXPECT_EQ(reloaded.plugins, descV2.plugins);
    EXPECT_EQ(reloaded.resourceModules, descV2.resourceModules);

    // Writing onto an existing directory path fails cleanly without leaving staging artifacts.
    const auto dirCollision = projDir / "dir_target.skyproj";
    std::filesystem::create_directories(ToNativeFsPath(dirCollision), ec);
    ASSERT_FALSE(ec);
    EXPECT_FALSE(descV2.Write(dirCollision.string()));
    EXPECT_FALSE(HasAnyTempFileInDir(projDir));

    // Long (>260-char) path round-trip via ToNativeFsPath-safe Write and Read.
    std::filesystem::path deepDir = tmp.root / "long_proj";
    while (deepDir.string().size() < 260u) {
        deepDir /= "segment_long_descriptor_dir_0123456789";
    }
    std::filesystem::create_directories(ToNativeFsPath(deepDir), ec);
    ASSERT_FALSE(ec);
    const auto longSkyproj = (deepDir / "DeepProject.skyproj").string();
    ASSERT_GT(longSkyproj.size(), 265u);
    ASSERT_TRUE(descV2.Write(longSkyproj));
    EXPECT_FALSE(HasAnyTempFileInDir(deepDir));

    ProjectDescriptor deepLoaded;
    ASSERT_TRUE(deepLoaded.Read(longSkyproj));
    EXPECT_EQ(deepLoaded.defaultScene, descV2.defaultScene);
    EXPECT_EQ(deepLoaded.plugins, descV2.plugins);
}
