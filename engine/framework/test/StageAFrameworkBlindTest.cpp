//
// Blind specification tests for Stage A framework asset pipeline contracts:
// - AssetBuilder::GetVersionForSettings default fallback & CookEngine CookKey scoping
// - AssetBuilder::AppendExtraCookKeyBytes CookKey differentiation & fail-closed abort
// - sky::asset_io::ForEachBundleRegularFile native/VFS/MultiFileSystem/PackageFileSystem/null traversal
// - ExportPresets::Save / ExportPresets::Load normal, malformed rollback, and Windows long-path round-trip
//

#include "CoreTestHelpers.h"
#include "FrameworkTestHelpers.h"
#include "asset/AssetIoInternal.h"

#include <core/file/FileSystem.h>
#include <core/file/MultiFileSystem.h>
#include <core/file/PackageWriter.h>
#include <core/name/Name.h>
#include <core/type/TypeInfoObj.h>
#include <core/util/Uuid.h>

#include <framework/asset/AssetBuilder.h>
#include <framework/asset/AssetBuilderManager.h>
#include <framework/asset/AssetCatalog.h>
#include <framework/asset/AssetDataBase.h>
#include <framework/asset/AssetDdc.h>
#include <framework/asset/AssetManager.h>
#include <framework/asset/CookConfig.h>
#include <framework/asset/CookEngine.h>
#include <framework/project/ExportPreset.h>
#include <framework/serialization/SerializationContext.h>

#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

using namespace sky;

namespace {

    using sky_test::ReadStringTestPayload;
    using sky_test::ScopedFrameworkTempDir;
    using sky_test::StringTestAsset;
    using sky_test::StringTestHandler;
    using sky_test::WriteRawBytes;
    using sky_test::WriteTextFile;

    std::string NormalizeSlashes(std::string path)
    {
        std::replace(path.begin(), path.end(), '\\', '/');
        return path;
    }

    struct StageAScopedCookSettings {
        uint32_t mode    = 0u;
        uint32_t quality = 1u;
    };

    class DefaultHooksBuilder final : public AssetBuilder {
    public:
        explicit DefaultHooksBuilder(uint32_t baseVer) : version(baseVer)
        {
        }

        const std::vector<std::string> &GetExtensions() const override
        {
            return exts;
        }

        uint32_t GetVersion() const override
        {
            return version;
        }

    private:
        std::vector<std::string> exts{".stadef"};
        uint32_t                 version = 1u;
    };

    // Builder whose GetVersionForSettings varies per reflected StageAScopedCookSettings::mode
    // while keeping GetVersion() fixed, plus optional AppendExtraCookKeyBytes injection.
    class StageAHooksCookBuilder final : public AssetBuilder {
    public:
        StageAHooksCookBuilder(AssetManager &amRef, std::string ext, std::string typeName, bool useSettingsType = true)
            : am(amRef), exts{std::move(ext)}, assetType(std::move(typeName)), hasSettingsType(useSettingsType)
        {
        }

        std::atomic<uint32_t>         mode0Version{10u};
        std::atomic<uint32_t>         mode1Version{20u};
        std::atomic<uint32_t>         fallbackVersion{30u};
        std::atomic<uint32_t>         requestCount{0u};
        mutable std::atomic<uint32_t> getVersionForSettingsCalls{0u};
        mutable std::atomic<uint32_t> appendExtraCalls{0u};

        mutable std::mutex  mutex;
        bool                failExtraBytes = false;
        std::string         extraTag;
        bool                foldDomainFromConfig = false;
        std::string         domainToFold;
        mutable std::string lastTargetSeen;

        const std::vector<std::string> &GetExtensions() const override
        {
            return exts;
        }

        std::string_view QueryType(const std::string &) const override
        {
            return assetType;
        }

        uint32_t GetVersion() const override
        {
            return 7u;
        }

        bool IsPlatformDependent() const override
        {
            return true;
        }

        std::string_view GetSettingsDomain() const override
        {
            return hasSettingsType ? std::string_view("stagea") : std::string_view{};
        }

        const TypeInfoRT *GetSettingsType() const override
        {
            return hasSettingsType ? TypeInfoObj<StageAScopedCookSettings>::Get()->RtInfo() : nullptr;
        }

        Any MakeDefaultSettings() const override
        {
            return hasSettingsType ? Any(StageAScopedCookSettings{}) : Any{};
        }

        uint32_t GetVersionForSettings(const Any &resolvedSettings) const override
        {
            getVersionForSettingsCalls.fetch_add(1u, std::memory_order_acq_rel);
            if (const auto *cfg = resolvedSettings.GetAsConst<StageAScopedCookSettings>()) {
                return cfg->mode == 0u ? mode0Version.load(std::memory_order_acquire) : mode1Version.load(std::memory_order_acquire);
            }
            return fallbackVersion.load(std::memory_order_acquire);
        }

        bool AppendExtraCookKeyBytes(const CookConfig     &config,
                                     const std::string    &target,
                                     const Any            &resolvedSettings,
                                     std::vector<uint8_t> &out) const override
        {
            (void)resolvedSettings;
            appendExtraCalls.fetch_add(1u, std::memory_order_acq_rel);

            bool        shouldFail = false;
            std::string tagCopy;
            bool        shouldFold = false;
            std::string domainCopy;
            {
                std::lock_guard<std::mutex> lock(mutex);
                lastTargetSeen = target;
                shouldFail     = failExtraBytes;
                tagCopy        = extraTag;
                shouldFold     = foldDomainFromConfig;
                domainCopy     = domainToFold;
            }
            if (shouldFail) {
                return false;
            }
            if (shouldFold) {
                std::string mergedJson;
                std::string err;
                if (!config.ResolveMergedDomainJson(target, domainCopy, mergedJson, &err)) {
                    return false;
                }
                const std::string prefix = domainCopy + ":";
                out.insert(out.end(), prefix.begin(), prefix.end());
                out.insert(out.end(), mergedJson.begin(), mergedJson.end());
            }
            if (!tagCopy.empty()) {
                out.insert(out.end(), tagCopy.begin(), tagCopy.end());
            }
            return true;
        }

        void Request(const AssetBuildRequest &request, AssetBuildResult &result) override
        {
            const uint32_t buildNum = requestCount.fetch_add(1u, std::memory_order_acq_rel) + 1u;
            std::string    srcText;
            if (!request.file || !request.file->ReadString(srcText)) {
                result.retCode = AssetBuildRetCode::FAILED;
                result.error   = "failed to read primary source";
                return;
            }
            auto asset = std::static_pointer_cast<StringTestAsset>(am.CreateBuildAsset(request.assetInfo->uuid, Name(assetType.c_str())));
            if (!asset) {
                result.retCode = AssetBuildRetCode::FAILED;
                result.error   = "missing string test handler";
                return;
            }
            asset->payload = srcText + "|build=" + std::to_string(buildNum);
            if (const auto st = am.SaveAsset(asset, request.target, request.publication); !st) {
                result.retCode = AssetBuildRetCode::FAILED;
                result.error   = st.Describe();
                return;
            }
            result.retCode = AssetBuildRetCode::SUCCESS;
        }

    private:
        AssetManager            &am;
        std::vector<std::string> exts;
        std::string              assetType;
        bool                     hasSettingsType = true;
    };

    // RAII fixture saving and restoring global AssetDataBase, AssetBuilderManager, AssetManager, and ThreadDispatcher.
    struct ScopedCookHarness {
        ScopedFrameworkTempDir tmp;
        std::filesystem::path  projectDir;
        std::filesystem::path  assetsDir;
        std::filesystem::path  configsDir;
        std::filesystem::path  ddcDir;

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
        NativeFileSystemPtr         assetsFs;
        std::vector<AssetBuilder *> registeredBuilders;
        std::vector<std::string>    mountedBundleKeys;

        ScopedCookHarness(std::string_view prefix, std::string_view cookTargetsJsonc)
            : tmp(prefix)
            , projectDir(tmp.root / "project")
            , assetsDir(projectDir / "assets")
            , configsDir(projectDir / "configs")
            , ddcDir(projectDir / "cache" / "ddc")
        {
            AssetExecutor::Get()->WaitForAll();

            prevDbWorkFs   = db->GetWorkSpaceFs();
            prevDbEngineFs = db->GetEngineFs();
            prevDbLockFs   = db->GetLockFileSystem();

            prevBmWorkFs   = bm->GetWorkSpaceFs();
            prevBmEngineFs = bm->GetEngineFs();
            prevCookCfg    = bm->GetCookConfig();
            prevDdcCfg     = bm->GetAssetDdc().GetConfig();

            std::error_code ec;
            std::filesystem::create_directories(ToNativeFsPath(assetsDir), ec);
            EXPECT_FALSE(ec);
            std::filesystem::create_directories(ToNativeFsPath(configsDir), ec);
            EXPECT_FALSE(ec);
            EXPECT_TRUE(WriteTextFile(configsDir / "cook_targets.jsonc", cookTargetsJsonc));

            workFs   = new NativeFileSystem(FilePath(projectDir));
            assetsFs = new NativeFileSystem(FilePath(assetsDir));

            db->Reset();
            db->SetEngineFs({});
            db->SetLockFileSystem(workFs->CreateSubSystem(".sky/locks", true));
            db->SetWorkSpaceFs(assetsFs);

            EXPECT_TRUE(am->ResetRuntimeState());
            am->SetSourceCatalog(db);

            bm->SetEngineFs({});
        }

        bool LoadWorkspaceCookConfig(std::string *outError = nullptr)
        {
            if (!bm->SetWorkSpaceFs(workFs, outError)) {
                return false;
            }
            AssetDdcConfig ddcCfg;
            ddcCfg.rootDir = FilePath(ddcDir);
            ddcCfg.enabled = true;
            bm->ConfigureAssetDdc(ddcCfg);
            bm->GetAssetDdc().ResetStats();
            return true;
        }

        ScopedCookHarness(const ScopedCookHarness &)            = delete;
        ScopedCookHarness &operator=(const ScopedCookHarness &) = delete;

        ~ScopedCookHarness()
        {
            AssetExecutor::Get()->WaitForAll();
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

        FileSystemPtr EnsureTargetOut(const std::string &target)
        {
            const auto      dir = projectDir / "Intermediate" / "cooked" / target;
            std::error_code ec;
            std::filesystem::create_directories(ToNativeFsPath(dir), ec);
            EXPECT_FALSE(ec);
            FileSystemPtr fs = new NativeFileSystem(FilePath(dir));
            am->MountOrReplaceProductBundle(fs, target);
            mountedBundleKeys.push_back(target);
            return fs;
        }

        CookSessionReport CookSingle(const Uuid &srcId, const std::string &target, const FileSystemPtr &outFs)
        {
            CookEngine         engine(*db, *bm, *am, bm->GetAssetDdc());
            CookSessionOptions opts;
            opts.target           = target;
            opts.sourceFilter     = {srcId};
            opts.useSourceFilter  = true;
            opts.outputFs         = outFs;
            opts.reconcileOrphans = false;
            opts.pruneDdc         = false;
            opts.emitEvents       = false;
            return engine.Run(opts);
        }
    };

    class SyntheticVirtualFs final : public IFileSystem {
    public:
        SyntheticVirtualFs(FilePath inPath, std::vector<std::string> inFiles) : syntheticPath(std::move(inPath)), entries(std::move(inFiles))
        {
        }

        bool FileExist(const FilePath &) const override
        {
            return false;
        }
        FilePtr OpenFile(const FilePath &) override
        {
            return nullptr;
        }
        FilePtr CreateOrOpenFile(const FilePath &) override
        {
            return nullptr;
        }
        const FilePath &GetPath() const override
        {
            return syntheticPath;
        }
        bool ListFiles(std::vector<std::string> &out) const override
        {
            listFilesCalls.fetch_add(1u, std::memory_order_acq_rel);
            out = entries;
            return true;
        }

        mutable std::atomic<uint32_t> listFilesCalls{0u};

    private:
        FilePath                 syntheticPath;
        std::vector<std::string> entries;
    };

    // MultiFileSystem subclass exposing ListFiles() while inheriting MultiFileSystem's non-empty synthetic GetPath().
    class ListingMultiFileSystem final : public MultiFileSystem {
    public:
        explicit ListingMultiFileSystem(std::vector<std::string> listed) : listedPaths(std::move(listed))
        {
        }

        bool ListFiles(std::vector<std::string> &out) const override
        {
            listFilesCalls.fetch_add(1u, std::memory_order_acq_rel);
            out = listedPaths;
            return true;
        }

        mutable std::atomic<uint32_t> listFilesCalls{0u};

    private:
        std::vector<std::string> listedPaths;
    };

    class StageAFrameworkCookBlindTest : public ::testing::Test {
    public:
        static void SetUpTestSuite()
        {
            auto *ctx = SerializationContext::Get();
            ctx->Register<StageAScopedCookSettings>("StageAScopedCookSettings")
                .Member<&StageAScopedCookSettings::mode>("mode")
                .Member<&StageAScopedCookSettings::quality>("quality");
        }
    };

} // namespace

TEST(StageAFrameworkBlindTest, AssetBuilderDefaultVersionAndExtraBytesHooksBehaveAsSpecified)
{
    DefaultHooksBuilder builder(42u);
    const AssetBuilder &base = builder;

    EXPECT_EQ(base.GetVersion(), 42u);
    EXPECT_EQ(base.GetVersionForSettings(Any{}), 42u);
    EXPECT_EQ(base.GetVersionForSettings(Any(uint32_t{99u})), 42u);
    EXPECT_EQ(base.GetVersionForSettings(Any(std::string("unrelated"))), 42u);

    CookConfig cfg;
    ASSERT_TRUE(cfg.Parse(R"({"targets":{"windows":{}}})"));

    std::vector<uint8_t> out = {0x11u, 0x22u, 0x33u};
    EXPECT_TRUE(base.AppendExtraCookKeyBytes(cfg, "windows", Any{}, out));
    EXPECT_EQ(out, (std::vector<uint8_t>{0x11u, 0x22u, 0x33u}));

    EXPECT_TRUE(base.AppendExtraCookKeyBytes(cfg, "nonexistent", Any(uint32_t{5u}), out));
    EXPECT_EQ(out, (std::vector<uint8_t>{0x11u, 0x22u, 0x33u}));
}

TEST_F(StageAFrameworkCookBlindTest, GetVersionForSettingsScopesCookKeyAndDdcHitsPerSettings)
{
    constexpr std::string_view kCookCfg = R"({
        "targets": {
            "target_m0": {
                "stagea": { "mode": 0, "quality": 2 }
            },
            "target_m1": {
                "stagea": { "mode": 1, "quality": 2 }
            }
        }
    })";

    ScopedCookHarness env("stagea_ver_settings", kCookCfg);
    env.am->RegisterAssetHandler("StageAScopedAsset", new StringTestHandler());

    auto       *builder = env.AddBuilder(new StageAHooksCookBuilder(*env.am, ".staver", "StageAScopedAsset", true));
    std::string cfgErr;
    ASSERT_TRUE(env.LoadWorkspaceCookConfig(&cfgErr)) << cfgErr;

    ASSERT_TRUE(WriteTextFile(env.assetsDir / "sample.staver", "identical_source_payload"));
    const auto src = env.db->RegisterAsset(FilePath("sample.staver"), false);
    ASSERT_NE(src, nullptr);

    const auto outM0 = env.EnsureTargetOut("target_m0");
    const auto outM1 = env.EnsureTargetOut("target_m1");

    // 1. Cold cooks for both targets populate DDC with distinct keys.
    const auto rM0First = env.CookSingle(src->uuid, "target_m0", outM0);
    ASSERT_TRUE(rM0First.Succeeded()) << (rM0First.errors.empty() ? "" : rM0First.errors.front());
    EXPECT_EQ(rM0First.builtCount, 1u);
    EXPECT_EQ(rM0First.ddcHitCount, 0u);
    ASSERT_TRUE(rM0First.cookKeys.contains(src->uuid));
    const std::string keyM0V1 = rM0First.cookKeys.at(src->uuid);

    const auto rM1First = env.CookSingle(src->uuid, "target_m1", outM1);
    ASSERT_TRUE(rM1First.Succeeded()) << (rM1First.errors.empty() ? "" : rM1First.errors.front());
    EXPECT_EQ(rM1First.builtCount, 1u);
    EXPECT_EQ(rM1First.ddcHitCount, 0u);
    ASSERT_TRUE(rM1First.cookKeys.contains(src->uuid));
    const std::string keyM1V1 = rM1First.cookKeys.at(src->uuid);
    EXPECT_NE(keyM0V1, keyM1V1);
    EXPECT_EQ(builder->requestCount.load(), 2u);

    // 2. Bump ONLY mode1Version: mode 0 must stay a DDC hit with identical CookKey; mode 1 must miss & rebuild.
    builder->mode1Version.store(21u, std::memory_order_release);

    const auto rM0Second = env.CookSingle(src->uuid, "target_m0", outM0);
    ASSERT_TRUE(rM0Second.Succeeded());
    EXPECT_EQ(rM0Second.builtCount, 0u);
    EXPECT_EQ(rM0Second.ddcHitCount, 1u);
    EXPECT_EQ(rM0Second.cookKeys.at(src->uuid), keyM0V1);

    const auto rM1Second = env.CookSingle(src->uuid, "target_m1", outM1);
    ASSERT_TRUE(rM1Second.Succeeded());
    EXPECT_EQ(rM1Second.builtCount, 1u);
    EXPECT_EQ(rM1Second.ddcHitCount, 0u);
    const std::string keyM1V2 = rM1Second.cookKeys.at(src->uuid);
    EXPECT_NE(keyM1V2, keyM1V1);
    EXPECT_EQ(builder->requestCount.load(), 3u);

    // 3. Re-cooking target_m1 at the same bumped version hits DDC.
    const auto rM1Third = env.CookSingle(src->uuid, "target_m1", outM1);
    ASSERT_TRUE(rM1Third.Succeeded());
    EXPECT_EQ(rM1Third.builtCount, 0u);
    EXPECT_EQ(rM1Third.ddcHitCount, 1u);
    EXPECT_EQ(rM1Third.cookKeys.at(src->uuid), keyM1V2);
    EXPECT_EQ(builder->requestCount.load(), 3u);
}

TEST_F(StageAFrameworkCookBlindTest, GetVersionForSettingsInvokedWithEmptyAnyForSettingsFreeBuilder)
{
    ScopedCookHarness env("stagea_ver_nosettings", R"({"targets":{"windows":{}}})");
    env.am->RegisterAssetHandler("StageANoSettingsAsset", new StringTestHandler());

    auto       *builder = env.AddBuilder(new StageAHooksCookBuilder(*env.am, ".stans", "StageANoSettingsAsset", false));
    std::string cfgErr;
    ASSERT_TRUE(env.LoadWorkspaceCookConfig(&cfgErr)) << cfgErr;

    ASSERT_TRUE(WriteTextFile(env.assetsDir / "plain.stans", "plain_body"));
    const auto src = env.db->RegisterAsset(FilePath("plain.stans"), false);
    ASSERT_NE(src, nullptr);

    const auto outWin = env.EnsureTargetOut("windows");

    builder->fallbackVersion.store(100u, std::memory_order_release);
    const auto r1 = env.CookSingle(src->uuid, "windows", outWin);
    ASSERT_TRUE(r1.Succeeded());
    EXPECT_EQ(r1.builtCount, 1u);
    const std::string key1 = r1.cookKeys.at(src->uuid);
    EXPECT_GE(builder->getVersionForSettingsCalls.load(), 1u);

    builder->fallbackVersion.store(101u, std::memory_order_release);
    const auto r2 = env.CookSingle(src->uuid, "windows", outWin);
    ASSERT_TRUE(r2.Succeeded());
    EXPECT_EQ(r2.builtCount, 1u);
    EXPECT_EQ(r2.ddcHitCount, 0u);
    EXPECT_NE(r2.cookKeys.at(src->uuid), key1);
}

TEST_F(StageAFrameworkCookBlindTest, AppendExtraCookKeyBytesDifferentiatesKeysAndFailsClosedOnFalse)
{
    constexpr std::string_view kCookCfg = R"({
        "targets": {
            "win_a": {
                "stagea": { "mode": 0, "quality": 1 },
                "mesh": { "defaultMaterial": "11111111-1111-1111-1111-111111111111" }
            },
            "win_b": {
                "stagea": { "mode": 0, "quality": 1 },
                "mesh": { "defaultMaterial": "22222222-2222-2222-2222-222222222222" }
            }
        }
    })";

    ScopedCookHarness env("stagea_extra_key", kCookCfg);
    env.am->RegisterAssetHandler("StageAExtraAsset", new StringTestHandler());

    auto       *builder = env.AddBuilder(new StageAHooksCookBuilder(*env.am, ".staext", "StageAExtraAsset", true));
    std::string cfgErr;
    ASSERT_TRUE(env.LoadWorkspaceCookConfig(&cfgErr)) << cfgErr;
    {
        std::lock_guard<std::mutex> lock(builder->mutex);
        builder->extraTag             = "|extra=v1";
        builder->foldDomainFromConfig = true;
        builder->domainToFold         = "mesh";
    }

    ASSERT_TRUE(WriteTextFile(env.assetsDir / "item.staext", "extra_source"));
    const auto src = env.db->RegisterAsset(FilePath("item.staext"), false);
    ASSERT_NE(src, nullptr);

    const auto outA = env.EnsureTargetOut("win_a");
    const auto outB = env.EnsureTargetOut("win_b");

    // 1. Cold cook on win_a succeeds and records target in AppendExtraCookKeyBytes.
    const auto rA1 = env.CookSingle(src->uuid, "win_a", outA);
    ASSERT_TRUE(rA1.Succeeded()) << (rA1.errors.empty() ? "" : rA1.errors.front());
    EXPECT_EQ(rA1.builtCount, 1u);
    EXPECT_EQ(rA1.ddcHitCount, 0u);
    const std::string keyA1 = rA1.cookKeys.at(src->uuid);
    {
        std::lock_guard<std::mutex> lock(builder->mutex);
        EXPECT_EQ(builder->lastTargetSeen, "win_a");
    }

    std::string cookedPayloadV1;
    ASSERT_TRUE(ReadStringTestPayload(*env.am, src->uuid, "win_a", cookedPayloadV1));
    EXPECT_EQ(cookedPayloadV1, "extra_source|build=1");

    // 2. Same inputs and same extra bytes hit DDC.
    const auto rA2 = env.CookSingle(src->uuid, "win_a", outA);
    ASSERT_TRUE(rA2.Succeeded());
    EXPECT_EQ(rA2.builtCount, 0u);
    EXPECT_EQ(rA2.ddcHitCount, 1u);
    EXPECT_EQ(rA2.cookKeys.at(src->uuid), keyA1);

    // 3. Different extra bytes on the SAME target & SAME source & SAME reflected settings force a DDC miss and distinct CookKey.
    {
        std::lock_guard<std::mutex> lock(builder->mutex);
        builder->extraTag = "|extra=v2";
    }
    const auto rA3 = env.CookSingle(src->uuid, "win_a", outA);
    ASSERT_TRUE(rA3.Succeeded());
    EXPECT_EQ(rA3.builtCount, 1u);
    EXPECT_EQ(rA3.ddcHitCount, 0u);
    const std::string keyA3 = rA3.cookKeys.at(src->uuid);
    EXPECT_NE(keyA3, keyA1);

    std::string cookedPayloadV2;
    ASSERT_TRUE(ReadStringTestPayload(*env.am, src->uuid, "win_a", cookedPayloadV2));
    EXPECT_EQ(cookedPayloadV2, "extra_source|build=2");

    // 4. Fail-closed: returning false from AppendExtraCookKeyBytes MUST abort without invoking Request(),
    // must NOT serve stale DDC hit, and must preserve previously published product on disk.
    const uint32_t buildsBeforeFail = builder->requestCount.load();
    {
        std::lock_guard<std::mutex> lock(builder->mutex);
        builder->failExtraBytes = true;
    }
    const auto rFailWarm = env.CookSingle(src->uuid, "win_a", outA);
    EXPECT_FALSE(rFailWarm.Succeeded());
    EXPECT_EQ(rFailWarm.failedCount, 1u);
    EXPECT_EQ(rFailWarm.builtCount, 0u);
    EXPECT_EQ(rFailWarm.ddcHitCount, 0u);
    EXPECT_EQ(builder->requestCount.load(), buildsBeforeFail);
    ASSERT_TRUE(rFailWarm.sourceResults.contains(src->uuid));
    EXPECT_EQ(rFailWarm.sourceResults.at(src->uuid), AssetBuildRetCode::FAILED);
    ASSERT_TRUE(rFailWarm.sourceErrors.contains(src->uuid));
    EXPECT_FALSE(rFailWarm.sourceErrors.at(src->uuid).empty());

    // Previously published win_a product remains intact after fail-closed abort.
    std::string preservedPayload;
    ASSERT_TRUE(ReadStringTestPayload(*env.am, src->uuid, "win_a", preservedPayload));
    EXPECT_EQ(preservedPayload, cookedPayloadV2);

    // 5. Cold target (win_b) also fails closed without invoking Request() or writing any product.
    const auto rFailCold = env.CookSingle(src->uuid, "win_b", outB);
    EXPECT_FALSE(rFailCold.Succeeded());
    EXPECT_EQ(rFailCold.failedCount, 1u);
    EXPECT_EQ(rFailCold.builtCount, 0u);
    EXPECT_EQ(rFailCold.ddcHitCount, 0u);
    EXPECT_EQ(builder->requestCount.load(), buildsBeforeFail);
    EXPECT_FALSE(env.am->HasProduct(src->uuid, "win_b"));

    // 6. Re-enabling AppendExtraCookKeyBytes allows win_b to cook cleanly with a distinct CookKey from win_a.
    {
        std::lock_guard<std::mutex> lock(builder->mutex);
        builder->failExtraBytes = false;
    }
    const auto rB = env.CookSingle(src->uuid, "win_b", outB);
    ASSERT_TRUE(rB.Succeeded());
    EXPECT_EQ(rB.builtCount, 1u);
    EXPECT_NE(rB.cookKeys.at(src->uuid), keyA3);
}

TEST(StageAFrameworkBlindTest, ForEachBundleRegularFileHandlesNullAndNativeDirectoryWithBulkGenSkipAndEarlyStop)
{
    // 1. Null FileSystemPtr is a safe no-op.
    uint32_t                           nullVisits = 0u;
    std::vector<std::filesystem::path> visitedDirs;
    sky::asset_io::ForEachBundleRegularFile(
        FileSystemPtr{}, [&](const FilePath &) { ++nullVisits; }, &visitedDirs);
    EXPECT_EQ(nullVisits, 0u);
    EXPECT_TRUE(visitedDirs.empty());

    // 2. Native directory enumerates regular files, skips .bulk_gen at root and nested levels, and records non-.bulk_gen dirs.
    ScopedFrameworkTempDir tmp("stagea_foreach_native");
    ASSERT_TRUE(WriteTextFile(tmp.root / "catalog.bin", "cat"));
    ASSERT_TRUE(WriteTextFile(tmp.root / "aa" / "one.bin", "1"));
    ASSERT_TRUE(WriteTextFile(tmp.root / "bb" / "sub" / "two.bin", "2"));
    ASSERT_TRUE(WriteTextFile(tmp.root / ".bulk_gen" / "skip_root.bin", "skip"));
    ASSERT_TRUE(WriteTextFile(tmp.root / ".bulk_gen" / "deep" / "skip_deep.bin", "skip"));
    ASSERT_TRUE(WriteTextFile(tmp.root / "bb" / ".bulk_gen" / "skip_nested.bin", "skip"));

    const FileSystemPtr   nativeFs = new NativeFileSystem(FilePath(tmp.root), true);
    std::set<std::string> found;
    visitedDirs.clear();
    sky::asset_io::ForEachBundleRegularFile(
        nativeFs, [&](const FilePath &rel) { found.insert(NormalizeSlashes(rel.GetStr())); }, &visitedDirs);

    EXPECT_EQ(found, (std::set<std::string>{"aa/one.bin", "bb/sub/two.bin", "catalog.bin"}));
    for (const auto &dir : visitedDirs) {
        EXPECT_NE(dir.filename(), ".bulk_gen") << dir.string();
    }

    // 3. Early-stop bool visitor terminates after returning false on the first regular file.
    uint32_t earlyVisits = 0u;
    sky::asset_io::ForEachBundleRegularFile(nativeFs, [&](const FilePath &) -> bool {
        ++earlyVisits;
        return false;
    });
    EXPECT_EQ(earlyVisits, 1u);

    // 4. Non-existent directory path and existing regular file path do not crash and yield 0 files.
    const FileSystemPtr missingFs     = new NativeFileSystem(FilePath(tmp.root / "does_not_exist"), true);
    uint32_t            missingVisits = 0u;
    sky::asset_io::ForEachBundleRegularFile(missingFs, [&](const FilePath &) { ++missingVisits; });
    EXPECT_EQ(missingVisits, 0u);

    const FileSystemPtr regularFileAsRootFs = new NativeFileSystem(FilePath(tmp.root / "catalog.bin"), true);
    uint32_t            fileRootVisits      = 0u;
    sky::asset_io::ForEachBundleRegularFile(regularFileAsRootFs, [&](const FilePath &) { ++fileRootVisits; });
    EXPECT_EQ(fileRootVisits, 0u);
}

TEST(StageAFrameworkBlindTest, ForEachBundleRegularFileFallsThroughToListFilesForSyntheticMultiAndVirtualPaths)
{
    ScopedFrameworkTempDir tmp("stagea_foreach_multi");
    const auto             dirA = tmp.root / "layerA";
    const auto             dirB = tmp.root / "layerB";
    ASSERT_TRUE(WriteTextFile(dirA / "a.bin", "a"));
    ASSERT_TRUE(WriteTextFile(dirB / "b.bin", "b"));

    // 1. MultiFileSystem subclass with real non-empty synthetic GetPath() ("multi|layerA|layerB") MUST fall through to ListFiles().
    CounterPtr<ListingMultiFileSystem> listingMulti = new ListingMultiFileSystem({
        "catalog.bin",
        "\\aa\\one.bin",
        "/bb/sub/two.bin",
        ".bulk_gen",
        ".bulk_gen/ignored.bin",
        "aa/.bulk_gen/nested_ignored.bin",
        "",
        "///",
    });
    listingMulti->AddFileSystem(new NativeFileSystem(FilePath(dirA), true));
    listingMulti->AddFileSystem(new NativeFileSystem(FilePath(dirB), true));
    ASSERT_FALSE(listingMulti->GetPath().GetStr().empty());

    std::vector<std::string> visited;
    sky::asset_io::ForEachBundleRegularFile(FileSystemPtr(listingMulti.Get()),
                                            [&](const FilePath &rel) { visited.push_back(NormalizeSlashes(rel.GetStr())); });
    EXPECT_EQ(listingMulti->listFilesCalls.load(), 1u);
    EXPECT_EQ(visited, (std::vector<std::string>{"catalog.bin", "aa/one.bin", "bb/sub/two.bin"}));

    // Early-stop bool visitor stops immediately on virtual fallback path.
    std::vector<std::string> early;
    sky::asset_io::ForEachBundleRegularFile(FileSystemPtr(listingMulti.Get()), [&](const FilePath &rel) -> bool {
        early.push_back(NormalizeSlashes(rel.GetStr()));
        return early.size() < 2u;
    });
    EXPECT_EQ(early, (std::vector<std::string>{"catalog.bin", "aa/one.bin"}));

    // 2. Arbitrary synthetic non-empty GetPath() virtual filesystem (e.g., "pkg://virtual-root") falls through to ListFiles().
    CounterPtr<SyntheticVirtualFs> syntheticFs =
        new SyntheticVirtualFs(FilePath("virtual://bundle/root"), {"x/one.bin", ".bulk_gen/hidden.bin", "y\\two.bin"});
    ASSERT_FALSE(syntheticFs->GetPath().GetStr().empty());

    std::set<std::string> syntheticFound;
    sky::asset_io::ForEachBundleRegularFile(FileSystemPtr(syntheticFs.Get()),
                                            [&](const FilePath &rel) { syntheticFound.insert(NormalizeSlashes(rel.GetStr())); });
    EXPECT_EQ(syntheticFs->listFilesCalls.load(), 1u);
    EXPECT_EQ(syntheticFound, (std::set<std::string>{"x/one.bin", "y/two.bin"}));

    // 3. Empty GetPath() virtual filesystem continues to work identically.
    CounterPtr<SyntheticVirtualFs> emptyPathFs = new SyntheticVirtualFs(FilePath{}, {"only/file.bin", ".bulk_gen/x.bin"});
    ASSERT_TRUE(emptyPathFs->GetPath().GetStr().empty());

    std::vector<std::string> emptyPathFound;
    sky::asset_io::ForEachBundleRegularFile(FileSystemPtr(emptyPathFs.Get()),
                                            [&](const FilePath &rel) { emptyPathFound.push_back(NormalizeSlashes(rel.GetStr())); });
    EXPECT_EQ(emptyPathFound, (std::vector<std::string>{"only/file.bin"}));
}

TEST(StageAFrameworkBlindTest, ForEachBundleRegularFileEnumeratesRealPackageWriterPkgVolumeAndSubSystem)
{
    ScopedFrameworkTempDir tmp("stagea_foreach_pkg");
    const auto             pkgOutDir = tmp.root / "pkg_out";

    auto makeMemEntry = [](std::string logicalPath, std::string_view payload) {
        PackageWriteEntry entry;
        entry.logicalPath = std::move(logicalPath);
        entry.memoryBytes.assign(reinterpret_cast<const uint8_t *>(payload.data()),
                                 reinterpret_cast<const uint8_t *>(payload.data() + payload.size()));
        entry.useMemory = true;
        return entry;
    };

    PackageWriteOptions writeOpts;
    writeOpts.outputDir        = pkgOutDir;
    writeOpts.packageId        = "stagea-pkg-traversal";
    writeOpts.volumeLimitBytes = 0u;

    PackageWriteGroup baseGroup;
    baseGroup.name    = "base";
    baseGroup.entries = {
        makeMemEntry("products/catalog.bin", "SCAT"),
        makeMemEntry("products/aa/first.bin", "FIRST_PRODUCT"),
        makeMemEntry("products/bb/second.bin", "SECOND_PRODUCT"),
        makeMemEntry("products/.bulk_gen/temp_gen.bin", "SKIP_BULK_GEN"),
        makeMemEntry("configs/modules_game.json", "{}"),
    };
    writeOpts.groups.push_back(std::move(baseGroup));

    const PackageWriteResult written = WritePackage(writeOpts);
    ASSERT_TRUE(written.ok) << written.error;
    ASSERT_EQ(written.groups.size(), 1u);
    ASSERT_EQ(written.groups[0].volumes.size(), 1u);

    const FileSystemPtr sourceDirFs = new NativeFileSystem(FilePath(pkgOutDir), true);
    PackageGroupSpec    groupSpec;
    groupSpec.name              = written.groups[0].name;
    groupSpec.expectedPackageId = written.groups[0].packageId;
    groupSpec.checkPackageId    = true;
    groupSpec.volumes.push_back({written.groups[0].volumes[0].file, written.groups[0].volumes[0].size});

    const auto pkgFs = PackageFileSystem::Create(sourceDirFs, {groupSpec});
    ASSERT_NE(pkgFs, nullptr);
    ASSERT_TRUE(pkgFs->IsValid());
    // PackageFileSystem returns a non-empty synthetic/file path that is NOT an OS directory.
    ASSERT_FALSE(pkgFs->GetPath().GetStr().empty());

    std::set<std::string> allPkgFiles;
    sky::asset_io::ForEachBundleRegularFile(FileSystemPtr(pkgFs.Get()),
                                            [&](const FilePath &rel) { allPkgFiles.insert(NormalizeSlashes(rel.GetStr())); });
    EXPECT_EQ(allPkgFiles, (std::set<std::string>{
                               "configs/modules_game.json",
                               "products/aa/first.bin",
                               "products/bb/second.bin",
                               "products/catalog.bin",
                           }));

    // Early-stop visitor on PackageFileSystem terminates on first item.
    uint32_t pkgEarlyCount = 0u;
    sky::asset_io::ForEachBundleRegularFile(FileSystemPtr(pkgFs.Get()), [&](const FilePath &) -> bool {
        ++pkgEarlyCount;
        return false;
    });
    EXPECT_EQ(pkgEarlyCount, 1u);

    // SubSystem rooted at "products" also has non-empty synthetic path and enumerates only products/* (skipping .bulk_gen).
    const FileSystemPtr productsSub = pkgFs->CreateSubSystem("products", false);
    ASSERT_NE(productsSub, nullptr);
    ASSERT_FALSE(productsSub->GetPath().GetStr().empty());

    std::set<std::string> subFiles;
    sky::asset_io::ForEachBundleRegularFile(productsSub, [&](const FilePath &rel) { subFiles.insert(NormalizeSlashes(rel.GetStr())); });
    EXPECT_EQ(subFiles, (std::set<std::string>{"aa/first.bin", "bb/second.bin", "catalog.bin"}));
}

TEST(StageAFrameworkBlindTest, ExportPresetsRoundTripMalformedRollbackAndWindowsLongPath)
{
    ScopedFrameworkTempDir tmp("stagea_export_presets");

    ExportPresets expected;
    expected.hasDefaults                   = true;
    expected.defaults.assetPackaging       = "pkg";
    expected.defaults.shaderCachePackaging = "separate";
    expected.defaults.cacheVariables       = {{"SHARED_OPT", "ON"}};

    ExportPreset androidPreset;
    androidPreset.name                 = "StageA-Android-VK14";
    androidPreset.platform             = "android";
    androidPreset.cookTarget           = "android_vk14";
    androidPreset.variant              = "release";
    androidPreset.bundleId             = "com.skyengine.stagea";
    androidPreset.versionName          = "3.1";
    androidPreset.versionCode          = 12;
    androidPreset.assetPackaging       = "pkg";
    androidPreset.shaderCachePackaging = "separate";
    androidPreset.shaderTargets        = {"vulkan"};
    androidPreset.shaderEnvironments   = {
        ExportPresetShaderEnvironment{
              .target         = "vulkan",
              .codeFormat     = 1u,
              .profile        = "spirv_1_4",
              .minimumVersion = 10400u,
              .options        = {"opt_a"},
        },
    };
    androidPreset.worlds         = {"scenes/main.world"};
    androidPreset.extraRoots     = {"textures/logo.png"};
    androidPreset.cacheVariables = {{"SHARED_OPT", "ON"}, {"CUSTOM_FLAG", "42"}};
    expected.presets.push_back(androidPreset);

    // 1. Normal path save & load round-trip.
    const std::string normalPath = (tmp.root / "normal_presets.json").string();
    ASSERT_TRUE(expected.Save(normalPath));

    ExportPresets loaded;
    ASSERT_TRUE(loaded.Load(normalPath));
    EXPECT_TRUE(loaded.hasDefaults);
    EXPECT_EQ(loaded.defaults.assetPackaging, "pkg");
    ASSERT_EQ(loaded.presets.size(), 1u);
    const ExportPreset *found = loaded.Find("StageA-Android-VK14");
    ASSERT_NE(found, nullptr);
    EXPECT_EQ(found->cookTarget, "android_vk14");
    EXPECT_EQ(found->bundleId, "com.skyengine.stagea");
    EXPECT_EQ(found->versionCode, 12);
    ASSERT_EQ(found->shaderEnvironments.size(), 1u);
    EXPECT_EQ(found->shaderEnvironments[0].profile, "spirv_1_4");
    EXPECT_EQ(found->shaderEnvironments[0].minimumVersion, 10400u);

    // 2. Malformed JSON, missing file, and invalid root shape fail closed and preserve existing presets.
    const std::string badPath = (tmp.root / "malformed_presets.json").string();
    for (const char *badJson : {
             "{not valid json",
             "",
             R"({"defaults":{}})",
             R"([{"name":"bad","platform":"windows","assetPackaging":"invalid_mode"}])",
         }) {
        ASSERT_TRUE(WriteTextFile(badPath, badJson));
        EXPECT_FALSE(loaded.Load(badPath)) << badJson;
        EXPECT_TRUE(loaded.hasDefaults);
        ASSERT_EQ(loaded.presets.size(), 1u);
        EXPECT_EQ(loaded.presets[0].name, "StageA-Android-VK14");
        EXPECT_EQ(loaded.presets[0].cookTarget, "android_vk14");
    }
    EXPECT_FALSE(loaded.Load((tmp.root / "nonexistent_dir" / "missing.json").string()));
    EXPECT_TRUE(loaded.hasDefaults);
    ASSERT_EQ(loaded.presets.size(), 1u);
    EXPECT_EQ(loaded.presets[0].name, "StageA-Android-VK14");

#if defined(_WIN32)
    // 3. Windows >260-character long path Save + Load round-trip and malformed rollback.
    std::filesystem::path deepDir = tmp.root;
    for (int i = 0; i < 8; ++i) {
        deepDir /= ("stage_a_long_preset_segment_00000000000" + std::to_string(i));
    }
    const std::filesystem::path longPresetPath = deepDir / "export_presets.json";
    const std::string           longPathStr    = longPresetPath.string();
    ASSERT_GT(longPathStr.size(), 260u) << "Expected >260-char path, got " << longPathStr.size();

    ASSERT_TRUE(expected.Save(longPathStr)) << "Save failed on >260-char path: " << longPathStr.size();

    ExportPresets longLoaded;
    ASSERT_TRUE(longLoaded.Load(longPathStr)) << "Load failed on >260-char path: " << longPathStr.size();
    EXPECT_TRUE(longLoaded.hasDefaults);
    EXPECT_EQ(longLoaded.defaults.assetPackaging, "pkg");
    ASSERT_EQ(longLoaded.presets.size(), 1u);
    EXPECT_EQ(longLoaded.presets[0].name, "StageA-Android-VK14");
    EXPECT_EQ(longLoaded.presets[0].cookTarget, "android_vk14");
    EXPECT_EQ(longLoaded.presets[0].bundleId, "com.skyengine.stagea");
    ASSERT_EQ(longLoaded.presets[0].shaderEnvironments.size(), 1u);
    EXPECT_EQ(longLoaded.presets[0].shaderEnvironments[0].profile, "spirv_1_4");
    EXPECT_EQ(longLoaded.presets[0].shaderEnvironments[0].minimumVersion, 10400u);

    const std::filesystem::path longMalformedPath = deepDir / "malformed_long.json";
    ASSERT_TRUE(WriteTextFile(longMalformedPath, "{truncated_long_path_json"));
    EXPECT_FALSE(longLoaded.Load(longMalformedPath.string()));
    ASSERT_EQ(longLoaded.presets.size(), 1u);
    EXPECT_EQ(longLoaded.presets[0].name, "StageA-Android-VK14");
#endif
}
