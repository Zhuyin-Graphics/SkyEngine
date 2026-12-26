//
// Stage 3 AssetDdc, single-read SourceSnapshot, unified CookEngine, and dependency graph tests.
//

#include <gtest/gtest.h>

#include <core/file/FileSystem.h>
#include <core/type/TypeInfoObj.h>
#include <framework/asset/AssetBuilder.h>
#include <framework/asset/AssetBuilderManager.h>
#include <framework/asset/AssetCatalog.h>
#include <framework/asset/AssetDataBase.h>
#include <framework/asset/AssetDdc.h>
#include <framework/asset/AssetDependencyProvider.h>
#include <framework/asset/AssetManager.h>
#include <framework/asset/CookConfig.h>
#include <framework/asset/CookEngine.h>
#include <framework/asset/ProductCodec.h>
#include <framework/asset/SourceSnapshot.h>
#include <framework/ipc/FrameChannel.h>
#include <framework/serialization/SerializationContext.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

using namespace sky;

namespace {

    std::filesystem::path MakeTempDir(const char *prefix)
    {
        std::error_code ec;
        const auto      dir = std::filesystem::temp_directory_path(ec) / (std::string(prefix) + "-" + Uuid::Create().ToString());
        std::filesystem::create_directories(dir, ec);
        return dir;
    }

    bool WriteValidSprdProduct(const FileSystemPtr &bundleFs, const Uuid &uuid, std::string_view payloadText, std::vector<uint8_t> *outBytes = nullptr)
    {
        std::vector<uint8_t> encoded;
        const auto           payload = std::span<const uint8_t>(reinterpret_cast<const uint8_t *>(payloadText.data()), payloadText.size());
        if (!ProductCodec::EncodePayload(uuid, "DdcTestAsset", {}, payload, {}, false, CompressionMethod::LZ4, encoded)) {
            return false;
        }
        if (outBytes != nullptr) {
            *outBytes = encoded;
        }
        const auto path = ProductFilePath(uuid);
        const auto tmp  = FilePath(path.GetStr() + ".tmp");
        return static_cast<bool>(bundleFs->WriteFileExclusive(tmp, encoded)) && static_cast<bool>(bundleFs->ReplaceFileAtomic(tmp, path));
    }

    // NativeFileSystem wrapper that counts how many times each relative path is opened for reading.
    class CountingReadFs final : public NativeFileSystem {
    public:
        explicit CountingReadFs(const FilePath &root) : NativeFileSystem(root)
        {
        }

        FilePtr OpenFile(const FilePath &name) override
        {
            const std::string key = name.GetStr();
            if (!key.ends_with("assets.jsonl") && !key.ends_with(".lock")) {
                std::lock_guard lock(countMutex);
                openCounts[key]++;
            }
            return NativeFileSystem::OpenFile(name);
        }

        uint32_t GetOpenCount(const std::string &path) const
        {
            std::lock_guard lock(countMutex);
            const auto      it = openCounts.find(path);
            return it != openCounts.end() ? it->second : 0u;
        }

        void ResetCounts()
        {
            std::lock_guard lock(countMutex);
            openCounts.clear();
        }

    private:
        mutable std::mutex                        countMutex;
        mutable std::unordered_map<std::string, uint32_t> openCounts;
    };

    struct DdcEngineTestAsset : public AssetBase {
        std::string text;
        const uint8_t *GetData() const override
        {
            return reinterpret_cast<const uint8_t *>(text.data());
        }
    };

    class DdcEngineTestHandler final : public AssetHandlerBase {
    public:
        AssetPtr CreateAsset() override
        {
            return std::make_shared<DdcEngineTestAsset>();
        }
        bool SaveChecked(OStreamArchive &archive, const AssetPtr &asset) override
        {
            const auto &s = std::static_pointer_cast<DdcEngineTestAsset>(asset)->text;
            const auto  n = static_cast<uint32_t>(s.size());
            return archive.Save(n) && (n == 0 || archive.SaveRaw(s.data(), n));
        }
        bool Load(IStreamArchive &archive, const AssetPtr &asset) override
        {
            uint32_t n = 0;
            if (!archive.Load(n) || n > 1024 * 1024) {
                return false;
            }
            std::string s(n, '\0');
            if (n > 0 && !archive.LoadRaw(s.data(), n)) {
                return false;
            }
            std::static_pointer_cast<DdcEngineTestAsset>(asset)->text = std::move(s);
            return true;
        }
    };

    // Portable builder for `.port` sources (reads primary file + optional auxiliary `.aux` and upstream `.port` ref).
    class PortableDagBuilder final : public AssetBuilder {
    public:
        explicit PortableDagBuilder(AssetDataBase &dbRef, AssetManager &amRef) : db(dbRef), am(amRef)
        {
        }

        std::atomic<uint32_t> buildCalls{0};
        std::vector<Uuid>     buildOrder;
        std::mutex            orderMutex;

        const std::vector<std::string> &GetExtensions() const override
        {
            static const std::vector<std::string> exts{".port"};
            return exts;
        }
        std::string_view QueryType(const std::string &) const override
        {
            return "DdcTestAsset";
        }
        bool IsPlatformDependent() const override
        {
            return false;
        }

        ProductStatus GatherBuildInputs(const SourceReadView &view, BuildInputManifest &out) const override
        {
            std::string text;
            if (view.primaryFile) {
                if (!view.primaryFile->ReadString(text)) {
                    return {ProductError::IOError, "failed to read primary file"};
                }
            }
            // Syntax: "dep:<relpath>" or "aux:<relpath>"
            size_t pos = 0;
            while (pos < text.size()) {
                const size_t end  = text.find('\n', pos);
                auto         line = text.substr(pos, end == std::string::npos ? std::string::npos : end - pos);
                if (!line.empty() && line.back() == '\r') {
                    line.pop_back();
                }
                if (line.starts_with("dep:")) {
                    const auto depSrc = db.FindAsset(FilePath(line.substr(4)));
                    if (depSrc) {
                        out.upstreamProducts.push_back(depSrc->uuid);
                    }
                } else if (line.starts_with("aux:")) {
                    out.auxiliaryFiles.emplace_back(line.substr(4));
                }
                if (end == std::string::npos) {
                    break;
                }
                pos = end + 1;
            }
            return {};
        }

        void Request(const AssetBuildRequest &request, AssetBuildResult &result) override
        {
            buildCalls.fetch_add(1, std::memory_order_acq_rel);
            {
                std::lock_guard lock(orderMutex);
                buildOrder.push_back(request.assetInfo->uuid);
            }
            std::string content;
            if (!request.file || !request.file->ReadString(content)) {
                result.retCode = AssetBuildRetCode::FAILED;
                result.error   = "Failed to read primary source";
                return;
            }
            auto asset = std::static_pointer_cast<DdcEngineTestAsset>(am.CreateBuildAsset(request.assetInfo->uuid, Name("DdcTestAsset")));
            if (!asset) {
                result.retCode = AssetBuildRetCode::FAILED;
                result.error   = "Handler missing";
                return;
            }
            asset->text = "cooked:" + content;
            if (const auto status = am.SaveAsset(asset, request.target, request.publication); !status) {
                result.retCode = AssetBuildRetCode::FAILED;
                result.error   = status.Describe();
                return;
            }
            result.retCode = AssetBuildRetCode::SUCCESS;
        }

    private:
        AssetDataBase &db;
        AssetManager  &am;
    };

    // Platform-dependent builder for `.plat` sources (produces target-specific content + generated child).
    class PlatformMultiProductBuilder final : public AssetBuilder {
    public:
        explicit PlatformMultiProductBuilder(AssetDataBase &dbRef, AssetManager &amRef) : db(dbRef), am(amRef)
        {
        }

        std::atomic<uint32_t> buildCalls{0};

        const std::vector<std::string> &GetExtensions() const override
        {
            static const std::vector<std::string> exts{".plat"};
            return exts;
        }
        std::string_view QueryType(const std::string &) const override
        {
            return "DdcTestAsset";
        }
        bool IsPlatformDependent() const override
        {
            return true;
        }

        void Request(const AssetBuildRequest &request, AssetBuildResult &result) override
        {
            buildCalls.fetch_add(1, std::memory_order_acq_rel);
            std::string content;
            if (!request.file || !request.file->ReadString(content)) {
                result.retCode = AssetBuildRetCode::FAILED;
                result.error   = "Failed to read .plat source";
                return;
            }
            const std::array<GeneratedAssetDescriptor, 1> children{{{"child_0", "DdcTestAsset"}}};
            GeneratedAssetManifest                        manifest;
            if (const auto st = db.UpdateGeneratedProducts(request.assetInfo->uuid, children, {{"main", "child_0"}}, manifest, request.publication); !st) {
                result.retCode = AssetBuildRetCode::FAILED;
                result.error   = st.Describe();
                return;
            }
            const Uuid childId = manifest.records.front().uuid;
            auto       ownerA  = std::static_pointer_cast<DdcEngineTestAsset>(am.CreateBuildAsset(request.assetInfo->uuid, Name("DdcTestAsset")));
            auto       childA  = std::static_pointer_cast<DdcEngineTestAsset>(am.CreateBuildAsset(childId, Name("DdcTestAsset")));
            ownerA->text       = request.target + ":" + content;
            childA->text       = request.target + ":child:" + content;
            ownerA->AddDependencies(childId);

            if (const auto st = am.SaveProducts(std::array<AssetPtr, 2>{ownerA, childA}, request.target, request.publication); !st) {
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

} // namespace

TEST(AssetDdcTest, CookKeyV3SensitivityAndPortableInvariance)
{
    const std::string srcA = "source-bytes-a";
    const std::string srcB = "source-bytes-b";
    const Uuid        dep1 = Uuid::Create();

    CookKeyInput base;
    base.sourceUuid             = Uuid::Create();
    base.builderId              = ".mesh";
    base.builderVersion         = 1;
    base.isPlatformDependent    = false;
    base.target                 = "windows";
    base.compressProducts       = true;
    base.compressionMethod      = static_cast<uint32_t>(CompressionMethod::LZ4);
    base.canonicalSettingsBytes = {1, 2, 3};
    base.sourceSha256           = AssetDdc::Sha256Hex({reinterpret_cast<const uint8_t *>(srcA.data()), srcA.size()});
    base.extraInputSha256       = {{"sub/extra.bin", AssetDdc::Sha256Hex({reinterpret_cast<const uint8_t *>("aux"), 3})}};
    base.directDepCookKeys      = {{dep1, "dep-key-1"}};

    const auto keyPortableWin = AssetDdc::ComputeCookKey(base);
    EXPECT_EQ(keyPortableWin.size(), 64U);

    // Portable builder ignores target name.
    auto samePortableAndroid   = base;
    samePortableAndroid.target = "android";
    EXPECT_EQ(AssetDdc::ComputeCookKey(samePortableAndroid), keyPortableWin);

    // Platform-dependent builder distinguishes targets.
    auto depWin                = base;
    depWin.isPlatformDependent = true;
    auto depAndroid            = depWin;
    depAndroid.target          = "android";
    EXPECT_NE(AssetDdc::ComputeCookKey(depWin), AssetDdc::ComputeCookKey(depAndroid));

    // Changing compression flags, settings bytes, extra inputs, source hash, version, or dep key invalidates key.
    auto diffComp             = base;
    diffComp.compressProducts = false;
    EXPECT_NE(AssetDdc::ComputeCookKey(diffComp), keyPortableWin);

    auto diffSettings                   = base;
    diffSettings.canonicalSettingsBytes = {1, 2, 4};
    EXPECT_NE(AssetDdc::ComputeCookKey(diffSettings), keyPortableWin);

    auto diffSrc        = base;
    diffSrc.sourceSha256 = AssetDdc::Sha256Hex({reinterpret_cast<const uint8_t *>(srcB.data()), srcB.size()});
    EXPECT_NE(AssetDdc::ComputeCookKey(diffSrc), keyPortableWin);

    auto diffVer           = base;
    diffVer.builderVersion = 2;
    EXPECT_NE(AssetDdc::ComputeCookKey(diffVer), keyPortableWin);

    auto diffDep              = base;
    diffDep.directDepCookKeys = {{dep1, "dep-key-2"}};
    EXPECT_NE(AssetDdc::ComputeCookKey(diffDep), keyPortableWin);
}

TEST(AssetDdcTest, StoreLookupMirrorSelfHealMaterializeAndBoundedLruGc)
{
    const auto root      = MakeTempDir("sky-asset-ddc");
    const auto localDir  = root / "local_ddc";
    const auto mirrorDir = root / "mirror_ddc";
    const auto outDir    = root / "cooked_out";
    const auto stageDir  = root / "stage";
    std::filesystem::create_directories(stageDir);

    NativeFileSystemPtr stageFs = new NativeFileSystem(FilePath(stageDir));
    NativeFileSystemPtr outFs   = new NativeFileSystem(FilePath(outDir));

    const Uuid ownerId = Uuid::Create();
    const Uuid childId = Uuid::Create();
    std::vector<uint8_t> ownerBlob;
    std::vector<uint8_t> childBlob;
    ASSERT_TRUE(WriteValidSprdProduct(stageFs, ownerId, "owner-data", &ownerBlob));
    ASSERT_TRUE(WriteValidSprdProduct(stageFs, childId, "child-data", &childBlob));

    AssetProductInspection ownerInsp;
    AssetProductInspection childInsp;
    ASSERT_TRUE(ProductCodec::ReadPrefixAndHeader(stageFs->OpenFile(ProductFilePath(ownerId)), ownerId, ownerInsp));
    ASSERT_TRUE(ProductCodec::ReadPrefixAndHeader(stageFs->OpenFile(ProductFilePath(childId)), childId, childInsp));

    const std::string cookKey = AssetDdc::Sha256Hex({reinterpret_cast<const uint8_t *>("test-entry-1"), 12});

    AssetDdcEntry entry;
    entry.cookKey    = cookKey;
    entry.sourceUuid = ownerId;
    entry.products   = {
        {ownerId, ownerInsp.type, "meshes/hero.plat", ownerInsp.flags, ownerInsp.headerSize, ownerInsp.bulkSize, ownerInsp.checksum,
         ownerInsp.bulkChecksum, {childId}, {0}},
        {childId, childInsp.type, "", childInsp.flags, childInsp.headerSize, childInsp.bulkSize, childInsp.checksum, childInsp.bulkChecksum, {}, {}},
    };
    entry.hasGeneratedManifest = true;
    entry.generatedRecords.push_back(GeneratedAssetRecord{childId, ownerId, "child_0", "DdcTestAsset", true});
    entry.generatedDefaults["main"] = "child_0";

    std::unordered_map<Uuid, std::vector<uint8_t>> blobs{{ownerId, ownerBlob}, {childId, childBlob}};

    // Store into mirror first.
    AssetDdc mirrorDdc;
    mirrorDdc.Configure({FilePath(mirrorDir), {}, 64ULL * 1024ULL * 1024ULL, 60u, true});
    ASSERT_TRUE(mirrorDdc.Store(entry, blobs));

    // Local DDC with read-only mirror hits mirror and promotes entry into local DDC.
    AssetDdc localDdc;
    localDdc.Configure({FilePath(localDir), {FilePath(mirrorDir)}, 64ULL * 1024ULL * 1024ULL, 60u, true});
    AssetDdcEntry loaded;
    ASSERT_TRUE(localDdc.TryLookup(cookKey, loaded));
    EXPECT_EQ(localDdc.GetStats().mirrorHits, 1u);
    EXPECT_EQ(loaded.products.size(), 2u);
    EXPECT_TRUE(loaded.hasGeneratedManifest);
    ASSERT_EQ(loaded.generatedRecords.size(), 1u);
    EXPECT_EQ(loaded.generatedRecords[0].uuid, childId);

    // Second lookup hits local DDC directly.
    AssetDdcEntry loaded2;
    ASSERT_TRUE(localDdc.TryLookup(cookKey, loaded2));
    EXPECT_EQ(localDdc.GetStats().hits, 2u);

    // Materialize products into target output FS and verify fast skip on second materialization.
    for (const auto &prod : loaded2.products) {
        ASSERT_TRUE(localDdc.MaterializeProduct(cookKey, prod, outFs, ProductFilePath(prod.uuid)));
        EXPECT_TRUE(outFs->FileExist(ProductFilePath(prod.uuid)));
        ASSERT_TRUE(localDdc.MaterializeProduct(cookKey, prod, outFs, ProductFilePath(prod.uuid)));
    }

    // Corrupting the local cached .bin triggers automatic self-healing recovery (without mirror fallback).
    AssetDdc noMirrorDdc;
    noMirrorDdc.Configure({FilePath(localDir), {}, 64ULL * 1024ULL * 1024ULL, 60u, true});
    const auto cachedBin = localDir / "v1" / cookKey.substr(0, 2) / cookKey / (childId.ToString() + ".bin");
    ASSERT_TRUE(std::filesystem::exists(cachedBin));
    {
        std::ofstream corrupt(cachedBin, std::ios::binary | std::ios::trunc);
        const std::vector<uint8_t> junk(96, 0xAB);
        corrupt.write(reinterpret_cast<const char *>(junk.data()), static_cast<std::streamsize>(junk.size()));
    }
    AssetDdcEntry corruptOut;
    EXPECT_FALSE(noMirrorDdc.TryLookup(cookKey, corruptOut));
    EXPECT_GE(noMirrorDdc.GetStats().recoveries, 1u);
    EXPECT_FALSE(std::filesystem::exists(cachedBin.parent_path()));

    // Bounded LRU eviction trims entries exceeding maxDiskBytes.
    AssetDdc tinyDdc;
    tinyDdc.Configure({FilePath(root / "tiny_ddc"), {}, 64u, 60u, true}); // tiny 64B cap forces eviction of older entries
    ASSERT_TRUE(tinyDdc.Store(entry, blobs));
    const auto entryDir = root / "tiny_ddc" / "v1" / cookKey.substr(0, 2) / cookKey;
    ASSERT_TRUE(std::filesystem::exists(entryDir));
    // Backdate mtime beyond 60s grace window so eviction reclaims it.
    std::error_code ec;
    const auto      oldTime = std::filesystem::file_time_type::clock::now() - std::chrono::minutes(10);
    std::filesystem::last_write_time(entryDir / "manifest.json", oldTime, ec);
    const auto evicted = tinyDdc.PruneIfNeeded();
    EXPECT_GE(evicted, 1u);
    EXPECT_FALSE(std::filesystem::exists(entryDir));

    std::filesystem::remove_all(root, ec);
}

TEST(AssetDdcTest, MaterializeOverwritesWhenOnlyBulkPayloadChangesWithIdenticalHeader)
{
    const auto root     = MakeTempDir("sky-asset-ddc-bulk-revert");
    const auto ddcDir   = root / "ddc";
    const auto outDir   = root / "cooked_out";
    const auto stageDir = root / "stage";
    std::filesystem::create_directories(stageDir);

    NativeFileSystemPtr stageFs = new NativeFileSystem(FilePath(stageDir));
    NativeFileSystemPtr outFs   = new NativeFileSystem(FilePath(outDir));

    const Uuid                 assetId = Uuid::Create();
    const std::vector<uint8_t> headerPayload{'T', 'E', 'X', 'H', 1, 0, 0, 0};
    const std::vector<uint8_t> bulkA(256, 0x11);
    const std::vector<uint8_t> bulkB(256, 0xEE);

    std::vector<uint8_t> blobA;
    std::vector<uint8_t> blobB;
    ASSERT_TRUE(ProductCodec::EncodePayload(assetId, "BulkRevertTestAsset", {}, headerPayload, bulkA, false, CompressionMethod::LZ4, blobA));
    ASSERT_TRUE(ProductCodec::EncodePayload(assetId, "BulkRevertTestAsset", {}, headerPayload, bulkB, false, CompressionMethod::LZ4, blobB));

    const FilePath rel = ProductFilePath(assetId);
    ASSERT_TRUE(stageFs->WriteFileExclusive(FilePath("a.bin"), blobA));
    ASSERT_TRUE(stageFs->WriteFileExclusive(FilePath("b.bin"), blobB));

    AssetProductInspection inspA;
    AssetProductInspection inspB;
    ASSERT_TRUE(ProductCodec::ReadPrefixAndHeader(stageFs->OpenFile(FilePath("a.bin")), assetId, inspA));
    ASSERT_TRUE(ProductCodec::ReadPrefixAndHeader(stageFs->OpenFile(FilePath("b.bin")), assetId, inspB));
    // Precondition: identical header checksum & bulk size, differing ONLY in bulkChecksum.
    ASSERT_EQ(inspA.checksum, inspB.checksum);
    ASSERT_EQ(inspA.headerSize, inspB.headerSize);
    ASSERT_EQ(inspA.bulkSize, inspB.bulkSize);
    ASSERT_NE(inspA.bulkChecksum, inspB.bulkChecksum);

    const std::string keyA = AssetDdc::Sha256Hex({reinterpret_cast<const uint8_t *>("bulk-version-A"), 14});
    const std::string keyB = AssetDdc::Sha256Hex({reinterpret_cast<const uint8_t *>("bulk-version-B"), 14});

    AssetDdc ddc;
    ddc.Configure({FilePath(ddcDir), {}, 64ULL * 1024ULL * 1024ULL, 60u, true});

    AssetDdcEntry entryA;
    entryA.cookKey    = keyA;
    entryA.sourceUuid = assetId;
    entryA.products   = {{assetId, inspA.type, "textures/same_dim.png", inspA.flags, inspA.headerSize, inspA.bulkSize, inspA.checksum,
                          inspA.bulkChecksum, {}, {}}};
    ASSERT_TRUE(ddc.Store(entryA, {{assetId, blobA}}));

    AssetDdcEntry entryB;
    entryB.cookKey    = keyB;
    entryB.sourceUuid = assetId;
    entryB.products   = {{assetId, inspB.type, "textures/same_dim.png", inspB.flags, inspB.headerSize, inspB.bulkSize, inspB.checksum,
                          inspB.bulkChecksum, {}, {}}};
    ASSERT_TRUE(ddc.Store(entryB, {{assetId, blobB}}));

    // Materialize A -> B -> A and verify destination bytes reflect the reverted bulk payload every time.
    ASSERT_TRUE(ddc.MaterializeProduct(keyA, entryA.products[0], outFs, rel));
    std::vector<uint8_t> readBack;
    ASSERT_TRUE(outFs->OpenFile(rel)->ReadBin(readBack));
    EXPECT_EQ(readBack, blobA);

    ASSERT_TRUE(ddc.MaterializeProduct(keyB, entryB.products[0], outFs, rel));
    readBack.clear();
    ASSERT_TRUE(outFs->OpenFile(rel)->ReadBin(readBack));
    EXPECT_EQ(readBack, blobB);

    ASSERT_TRUE(ddc.MaterializeProduct(keyA, entryA.products[0], outFs, rel));
    readBack.clear();
    ASSERT_TRUE(outFs->OpenFile(rel)->ReadBin(readBack));
    EXPECT_EQ(readBack, blobA);

    std::error_code ec;
    std::filesystem::remove_all(root, ec);
}

TEST(AssetDdcTest, LongNestedRootPathStoreLookupAndMaterialize)
{
    const auto root    = MakeTempDir("sky-ddc-long");
    const auto deepDdc = root / "segment_alpha_0123456789_0123456789" / "segment_beta_0123456789_0123456789" /
                         "segment_gamma_0123456789_0123456789" / "Intermediate" / "ddc";
    const auto stageDir = root / "stage";
    const auto outDir   = root / "out";
    std::filesystem::create_directories(stageDir);

    NativeFileSystemPtr stageFs = new NativeFileSystem(FilePath(stageDir));
    NativeFileSystemPtr outFs   = new NativeFileSystem(FilePath(outDir));

    const Uuid           id = Uuid::Create();
    std::vector<uint8_t> blob;
    ASSERT_TRUE(WriteValidSprdProduct(stageFs, id, "long-path-ddc-payload", &blob));
    AssetProductInspection insp;
    ASSERT_TRUE(ProductCodec::ReadPrefixAndHeader(stageFs->OpenFile(ProductFilePath(id)), id, insp));

    const std::string key = AssetDdc::Sha256Hex({reinterpret_cast<const uint8_t *>("long-path-key"), 13});
    AssetDdcEntry     entry;
    entry.cookKey    = key;
    entry.sourceUuid = id;
    entry.products   = {{id, insp.type, "deep/asset.bin", insp.flags, insp.headerSize, insp.bulkSize, insp.checksum, insp.bulkChecksum, {}, {}}};

    AssetDdc ddc({FilePath(deepDdc), {}, 64ULL * 1024ULL * 1024ULL, 0, true});
    ASSERT_TRUE(ddc.Store(entry, {{id, blob}}));

    AssetDdcEntry hit;
    ASSERT_TRUE(ddc.TryLookup(key, hit));
    ASSERT_EQ(hit.products.size(), 1u);
    EXPECT_EQ(hit.products[0].uuid, id);
    EXPECT_EQ(ddc.GetStats().recoveries, 0u);

    const FilePath rel = ProductFilePath(id);
    ASSERT_TRUE(ddc.MaterializeProduct(key, hit.products[0], outFs, rel));
    std::vector<uint8_t> readBack;
    ASSERT_TRUE(outFs->OpenFile(rel)->ReadBin(readBack));
    EXPECT_EQ(readBack, blob);

    std::error_code ec;
    std::filesystem::remove_all(root, ec);
}

TEST(CookEngineTest, SingleReadSnapshotDagWavesDdcHitsCrossTargetReuseOrphansAndRunAsync)
{
    const auto root      = MakeTempDir("sky-cook-engine");
    const auto project   = root / "project";
    const auto assetsDir = project / "assets";
    const auto cfgDir    = project / "configs";
    std::filesystem::create_directories(assetsDir);
    std::filesystem::create_directories(cfgDir);

    std::ofstream(cfgDir / "cook_targets.jsonc") << R"({
      "targets": {
        "windows": {},
        "android": {}
      }
    })";
    std::ofstream(assetsDir / "extra.aux", std::ios::binary) << "aux-v1";
    std::ofstream(assetsDir / "leaf.port", std::ios::binary) << "aux:extra.aux\nleaf-body";
    std::ofstream(assetsDir / "root.port", std::ios::binary) << "dep:leaf.port\nroot-body";
    std::ofstream(assetsDir / "hero.plat", std::ios::binary) << "hero-body";

    CounterPtr<CountingReadFs> sourceFs = new CountingReadFs(FilePath(assetsDir));
    NativeFileSystemPtr        workFs   = new NativeFileSystem(FilePath(project));

    AssetDataBase db;
    db.SetLockFileSystem(workFs->CreateSubSystem(".sky/locks", true));
    db.SetWorkSpaceFs(sourceFs);

    AssetManager assets;
    assets.RegisterAssetHandler("DdcTestAsset", new DdcEngineTestHandler());
    assets.SetSourceCatalog(&db);

    AssetBuilderManager builders;
    auto               *portBuilder = new PortableDagBuilder(db, assets);
    auto               *platBuilder = new PlatformMultiProductBuilder(db, assets);
    builders.RegisterBuilder(portBuilder);
    builders.RegisterBuilder(platBuilder);
    std::string err;
    ASSERT_TRUE(builders.SetWorkSpaceFs(workFs, &err)) << err;

    const auto leafSrc = db.RegisterAsset(FilePath("leaf.port"));
    const auto rootSrc = db.RegisterAsset(FilePath("root.port"));
    const auto heroSrc = db.RegisterAsset(FilePath("hero.plat"));
    ASSERT_TRUE(leafSrc && rootSrc && heroSrc);

    sourceFs->ResetCounts();

    // 1. Cold cook on windows: single disk read per source, DAG waves (leaf before root), writes Intermediate/cooked/windows/.
    CookEngine         engine(db, builders, assets, builders.GetAssetDdc());
    CookSessionOptions winOpts;
    winOpts.target   = "windows";
    winOpts.outputFs = workFs->CreateSubSystem("Intermediate/cooked/windows", true);
    const auto cold  = engine.Run(winOpts);
    ASSERT_TRUE(cold.Succeeded()) << (cold.errors.empty() ? "" : cold.errors.front());
    EXPECT_EQ(cold.totalSources, 3u);
    EXPECT_EQ(cold.builtCount, 3u);
    EXPECT_EQ(cold.ddcHitCount, 0u);
    EXPECT_EQ(cold.materializedProducts, 4u); // leaf + root + hero + hero#child_0

    // Single-read invariant: every primary & auxiliary source read from disk AT MOST ONCE!
    EXPECT_EQ(sourceFs->GetOpenCount("leaf.port"), 1u);
    EXPECT_EQ(sourceFs->GetOpenCount("root.port"), 1u);
    EXPECT_EQ(sourceFs->GetOpenCount("hero.plat"), 1u);
    EXPECT_EQ(sourceFs->GetOpenCount("extra.aux"), 1u);

    // DAG ordering: leaf built strictly before root.
    ASSERT_EQ(portBuilder->buildOrder.size(), 2u);
    EXPECT_EQ(portBuilder->buildOrder[0], leafSrc->uuid);
    EXPECT_EQ(portBuilder->buildOrder[1], rootSrc->uuid);

    // Verify SCAT v1 catalog.bin written to Intermediate/cooked/windows/.
    AssetCatalog winCatalog;
    ASSERT_TRUE(AssetCatalog::Load(winOpts.outputFs, winCatalog));
    EXPECT_EQ(winCatalog.FindPath("leaf.port"), leafSrc->uuid);
    EXPECT_EQ(winCatalog.FindPath("root.port"), rootSrc->uuid);
    EXPECT_EQ(winCatalog.FindPath("hero.plat"), heroSrc->uuid);

    // 2. Warm cook on windows: 100% DDC hits, zero builder calls.
    portBuilder->buildCalls.store(0);
    platBuilder->buildCalls.store(0);
    sourceFs->ResetCounts();
    const auto warm = engine.Run(winOpts);
    ASSERT_TRUE(warm.Succeeded());
    EXPECT_EQ(warm.builtCount, 0u);
    EXPECT_EQ(warm.ddcHitCount, 3u);
    EXPECT_EQ(portBuilder->buildCalls.load(), 0u);
    EXPECT_EQ(platBuilder->buildCalls.load(), 0u);
    EXPECT_EQ(sourceFs->GetOpenCount("leaf.port"), 1u);

    // 3. Cross-target cook on android: portable `.port` hits DDC (0 builds!), platform-dependent `.plat` rebuilds (1 build!).
    CookSessionOptions androidOpts;
    androidOpts.target   = "android";
    androidOpts.outputFs = workFs->CreateSubSystem("Intermediate/cooked/android", true);
    const auto android   = engine.Run(androidOpts);
    ASSERT_TRUE(android.Succeeded());
    EXPECT_EQ(android.ddcHitCount, 2u);
    EXPECT_EQ(android.builtCount, 1u);
    EXPECT_EQ(portBuilder->buildCalls.load(), 0u);
    EXPECT_EQ(platBuilder->buildCalls.load(), 1u);

    // 4. Deleting a source and re-running full cook reconciles orphan `.bin` and catalog.bin.
    ASSERT_TRUE(db.DeleteAsset(heroSrc->uuid));
    const auto afterDelete = engine.Run(winOpts);
    ASSERT_TRUE(afterDelete.Succeeded());
    EXPECT_GE(afterDelete.removedOrphans, 2u); // hero owner + child_0
    EXPECT_FALSE(winOpts.outputFs->FileExist(ProductFilePath(heroSrc->uuid)));
    AssetCatalog prunedCatalog;
    ASSERT_TRUE(AssetCatalog::Load(winOpts.outputFs, prunedCatalog));
    EXPECT_FALSE(prunedCatalog.FindPath("hero.plat"));

    // 5. RunAsync executes cleanly on cookPool without deadlock even from temporary CookEngine handle.
    std::mutex              doneMutex;
    std::condition_variable doneCv;
    bool                    asyncFinished = false;
    CookSessionReport       asyncReport;
    CookEngine(db, builders, assets, builders.GetAssetDdc()).RunAsync(winOpts, [&](CookSessionReport r) {
        {
            std::lock_guard lock(doneMutex);
            asyncReport   = std::move(r);
            asyncFinished = true;
        }
        doneCv.notify_all();
    });
    {
        std::unique_lock lock(doneMutex);
        ASSERT_TRUE(doneCv.wait_for(lock, std::chrono::seconds(5), [&]() { return asyncFinished; }));
    }
    EXPECT_TRUE(asyncReport.Succeeded());
    EXPECT_EQ(asyncReport.ddcHitCount, 2u);

    // 6. Cyclic build dependency fails closed.
    std::ofstream(assetsDir / "leaf.port", std::ios::binary) << "dep:root.port\ncycle";
    const auto cycleReport = engine.Run(winOpts);
    EXPECT_FALSE(cycleReport.Succeeded());
    EXPECT_TRUE(cycleReport.hasCycle);
    EXPECT_EQ(cycleReport.cycleNodes.size(), 2u);

    builders.UnRegisterBuilder(portBuilder);
    builders.UnRegisterBuilder(platBuilder);
    assets.SetSourceCatalog(nullptr);
    AssetExecutor::Get()->WaitForAll();
    db.Reset();
    std::error_code ec;
    std::filesystem::remove_all(root, ec);
}

TEST(AssetDependencyGraphTest, TopologicalWavesCycleDetectionAndConcurrentDependents)
{
    AssetDependencyGraph graph;
    const Uuid           a = Uuid::Create();
    const Uuid           b = Uuid::Create();
    const Uuid           c = Uuid::Create();
    const Uuid           d = Uuid::Create();

    // c depends on a and b (with duplicate + self-loop); d depends on c.
    graph.Add(a, {});
    graph.Add(b, {});
    graph.Add(c, {a, b, a, c});
    graph.Add(d, {c});

    EXPECT_EQ(graph.Dependencies(c).size(), 2U);

    // Concurrent reverse-dependent queries must not race.
    std::vector<std::thread> threads;
    std::atomic<uint32_t>    okCount{0};
    for (int t = 0; t < 4; ++t) {
        threads.emplace_back([&]() {
            const auto depsOfA = graph.Dependents(a);
            if (depsOfA.size() == 1U && depsOfA[0] == c) {
                okCount.fetch_add(1, std::memory_order_relaxed);
            }
        });
    }
    for (auto &th : threads) {
        th.join();
    }
    EXPECT_EQ(okCount.load(), 4U);

    std::vector<std::vector<Uuid>> waves;
    std::vector<Uuid>              cycles;
    ASSERT_TRUE(graph.TopologicalWaves(waves, cycles));
    EXPECT_TRUE(cycles.empty());
    ASSERT_EQ(waves.size(), 3U);
    EXPECT_EQ(waves[0].size(), 2U); // a, b
    EXPECT_EQ(waves[1].size(), 1U); // c
    EXPECT_EQ(waves[1][0], c);
    EXPECT_EQ(waves[2].size(), 1U); // d
    EXPECT_EQ(waves[2][0], d);

    // Introduce a cycle: a -> d -> c -> a.
    graph.Add(a, {d});
    EXPECT_FALSE(graph.TopologicalWaves(waves, cycles));
    EXPECT_EQ(cycles.size(), 3U);
}

TEST(AssetDataBaseStage2Test, CowMoveGhostPruningCookJsonValidationAndProductCleanup)
{
    const auto          root      = MakeTempDir("sky-db-stage2");
    NativeFileSystemPtr workspace = NativeFileSystem::Create(FilePath(root / "assets"));
    NativeFileSystemPtr products  = NativeFileSystem::Create(FilePath(root / "products"));

    std::ofstream(root / "assets" / "one.world") << "{}";
    std::ofstream(root / "assets" / "ghost.world") << "{}";

    AssetDataBase db;
    db.SetWorkSpaceFs(workspace);
    ASSERT_TRUE(db.RebuildCacheFromScan().Complete());

    const auto one   = db.FindAsset(FilePath("one.world"));
    const auto ghost = db.FindAsset(FilePath("ghost.world"));
    ASSERT_NE(one, nullptr);
    ASSERT_NE(ghost, nullptr);

    // Reject malformed and non-object cook JSON.
    EXPECT_FALSE(db.SetCookJson(one->uuid, "{not-valid-json"));
    EXPECT_FALSE(db.SetCookJson(one->uuid, "[1,2,3]"));
    EXPECT_TRUE(db.SetCookJson(one->uuid, R"({"targets":["windows"]})"));

    // Register a writable bundle with products for `one` and `ghost`.
    auto *am = AssetManager::Get();
    am->AddAssetProductBundle(new AssetProductBundle(products, "stage2-db-test"));
    ASSERT_TRUE(WriteValidSprdProduct(products, one->uuid, "one-product"));
    ASSERT_TRUE(WriteValidSprdProduct(products, ghost->uuid, "ghost-product"));
    AssetCatalog cat;
    cat.UpsertPath("one.world", one->uuid, "World");
    cat.UpsertPath("ghost.world", ghost->uuid, "World");
    ASSERT_TRUE(AssetCatalog::SaveAtomic(products, cat));

    // COW MoveAsset: old AssetSourcePtr stays immutable while new lookup sees new path + ext;
    // stale path is removed from catalog.bin.
    const auto oldPtr = db.FindAsset(one->uuid);
    ASSERT_TRUE(db.MoveAsset(FilePath("one.world"), FilePath("renamed.scene")));
    EXPECT_EQ(oldPtr->path, FilePath("one.world"));
    EXPECT_EQ(oldPtr->ext, ".world");
    const auto newPtr = db.FindAsset(one->uuid);
    ASSERT_NE(newPtr, nullptr);
    EXPECT_NE(newPtr.Get(), oldPtr.Get());
    EXPECT_EQ(newPtr->path, FilePath("renamed.scene"));
    EXPECT_EQ(newPtr->ext, ".scene");

    AssetCatalog afterMove;
    ASSERT_TRUE(AssetCatalog::Load(products, afterMove));
    EXPECT_FALSE(afterMove.FindPath("one.world"));

    // DeleteAsset removes cooked product file and catalog.bin entry.
    ASSERT_TRUE(db.DeleteAsset(ghost->uuid));
    EXPECT_FALSE(products->FileExist(ProductFilePath(ghost->uuid)));
    AssetCatalog afterDelete;
    ASSERT_TRUE(AssetCatalog::Load(products, afterDelete));
    EXPECT_FALSE(afterDelete.FindPath("ghost.world"));

    // Externally deleting a source file must prune it on RebuildCacheFromScan.
    std::error_code ec;
    ASSERT_TRUE(std::filesystem::remove(root / "assets" / "renamed.scene", ec));
    ASSERT_FALSE(ec);
    ASSERT_TRUE(db.RebuildCacheFromScan().Succeeded());
    EXPECT_EQ(db.FindAsset(one->uuid), nullptr);

    am->ResetRuntimeState();
    db.Reset();
    std::filesystem::remove_all(root, ec);
}

TEST(FrameChannelTest, CleanEofClearsRunningFlag)
{
    std::atomic<bool> done{false};
    FrameChannel      channel(
        [&](uint8_t *, size_t, bool &eof) -> size_t {
            eof = true;
            done.store(true);
            return 0;
        },
        [](const uint8_t *, size_t) { return true; });
    channel.Start();
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (channel.IsRunning() && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    EXPECT_TRUE(done.load());
    EXPECT_FALSE(channel.IsRunning());
    EXPECT_FALSE(channel.IsFailed());
    channel.Stop();
}
