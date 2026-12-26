#include <core/archive/MemoryStreamArchive.h>
#include <core/file/FileSystem.h>
#include <core/math/Vector3.h>
#include <core/name/Name.h>
#include <core/util/Uuid.h>
#include <framework/asset/Asset.h>
#include <framework/asset/AssetCommon.h>
#include <framework/asset/AssetExecutor.h>
#include <framework/asset/AssetManager.h>
#include <framework/asset/AssetProductBundle.h>
#include <framework/asset/BulkIoService.h>
#include <framework/serialization/BinaryArchive.h>
#include <pvs/PVSAsset.h>
#include <pvs/PVSLoader.h>
#include <pvs/PVSTypes.h>
#ifdef SKY_HAS_PVS_BUILDER
#include <builder/pvs/PVSBuilder.h>
#endif

#include <gtest/gtest.h>

#include <cstdint>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <utility>
#include <vector>

using namespace sky;

namespace {

    struct TempPvsDir {
        std::filesystem::path root;
        std::filesystem::path srcDir;
        std::filesystem::path prodDir;

        explicit TempPvsDir(const char *prefix)
            : root(std::filesystem::temp_directory_path() / (std::string(prefix) + Uuid::Create().ToString()))
            , srcDir(root / "src")
            , prodDir(root / "products")
        {
            std::error_code ec;
            std::filesystem::create_directories(srcDir, ec);
            std::filesystem::create_directories(prodDir, ec);
        }

        ~TempPvsDir()
        {
            std::error_code ec;
            std::filesystem::remove_all(root, ec);
        }

        TempPvsDir(const TempPvsDir &)            = delete;
        TempPvsDir &operator=(const TempPvsDir &) = delete;
    };

    void WriteText(const std::filesystem::path &path, const std::string &text)
    {
        std::ofstream out(path, std::ios::binary | std::ios::trunc);
        ASSERT_TRUE(out.is_open()) << path.string();
        out.write(text.data(), static_cast<std::streamsize>(text.size()));
        ASSERT_TRUE(out.good());
    }

    PVSConfig MakeSentinelConfig()
    {
        PVSConfig cfg;
        cfg.worldOffset     = Vector3(11.f, 22.f, 33.f);
        cfg.cellSize        = 44.f;
        cfg.cellSizeY       = 55.f;
        cfg.cellsInSectorXZ = 6;
        cfg.cellsPerChunk   = 12;
        return cfg;
    }

    PVSSector MakeSentinelSector()
    {
        PVSSector sector;
        sector.version   = PVSSector::CURRENT_VERSION;
        sector.chunkSize = 8u;
        sector.cells.resize(4u);
        sector.cells[0] = PVSCell{0u, 0u};
        PVSChunk chunk;
        chunk.storage = std::make_unique<uint8_t[]>(8u);
        for (uint32_t i = 0; i < 8u; ++i) {
            chunk.storage[i] = static_cast<uint8_t>(0xA0u + i);
        }
        sector.chunks.push_back(std::move(chunk));
        return sector;
    }

    void ExpectConfigMatchesSentinel(const PVSConfig &actual, const PVSConfig &sentinel)
    {
        EXPECT_FLOAT_EQ(actual.worldOffset.x, sentinel.worldOffset.x);
        EXPECT_FLOAT_EQ(actual.worldOffset.y, sentinel.worldOffset.y);
        EXPECT_FLOAT_EQ(actual.worldOffset.z, sentinel.worldOffset.z);
        EXPECT_FLOAT_EQ(actual.cellSize, sentinel.cellSize);
        EXPECT_FLOAT_EQ(actual.cellSizeY, sentinel.cellSizeY);
        EXPECT_EQ(actual.cellsInSectorXZ, sentinel.cellsInSectorXZ);
        EXPECT_EQ(actual.cellsPerChunk, sentinel.cellsPerChunk);
    }

    void ExpectSectorMatchesSentinel(const PVSSector &actual)
    {
        EXPECT_EQ(actual.version, PVSSector::CURRENT_VERSION);
        EXPECT_EQ(actual.chunkSize, 8u);
        ASSERT_EQ(actual.cells.size(), 4u);
        ASSERT_EQ(actual.chunks.size(), 1u);
        ASSERT_NE(actual.chunks[0].storage, nullptr);
        EXPECT_EQ(actual.chunks[0].storage[0], 0xA0u);
        EXPECT_EQ(actual.chunks[0].storage[7], 0xA7u);
    }

    class PVSHardeningFixture : public ::testing::Test {
    protected:
        void SetUp() override
        {
            AssetExecutor::Get()->WaitForAll();
            AssetManager::Get()->ResetRuntimeState();
            BulkIoService::Get()->EvictAllHandles();
        }

        void TearDown() override
        {
            AssetExecutor::Get()->WaitForAll();
            AssetManager::Get()->ResetRuntimeState();
            BulkIoService::Get()->EvictAllHandles();
        }
    };

#ifdef SKY_HAS_PVS_BUILDER
    AssetBuildResult RunPVSBuilder(const TempPvsDir  &dir,
                                   const std::string &bundleKey,
                                   const std::string &filename,
                                   const std::string &jsonText,
                                   Uuid              &outId)
    {
        WriteText(dir.srcDir / filename, jsonText);
        const NativeFileSystemPtr srcFs  = new NativeFileSystem(FilePath(dir.srcDir));
        const NativeFileSystemPtr prodFs = NativeFileSystem::Create(FilePath(dir.prodDir));
        auto                     *mgr    = AssetManager::Get();
        mgr->MountOrReplaceProductBundle(prodFs, bundleKey);

        outId = Uuid::Create();
        AssetBuildRequest req;
        req.file            = srcFs->OpenFile(FilePath(filename));
        req.assetInfo       = new AssetSourceInfo();
        req.assetInfo->uuid = outId;
        req.assetInfo->path = FilePath(filename);
        req.assetInfo->ext  = ".pvs";
        req.target          = bundleKey;

        builder::PVSBuilder builder;
        AssetBuildResult    res{};
        builder.Request(req, res);
        return res;
    }
#endif

} // namespace

#ifdef SKY_HAS_PVS_BUILDER
TEST_F(PVSHardeningFixture, PVSBuilderAcceptsValidConfigAndMaxCellGridBoundary)
{
    const TempPvsDir  dir("sky_pvs_valid_");
    const std::string bundle = "pvs_valid_bundle";

    // Exact boundary: 256 * 256 == PVSSector::MAX_CELLS (65536).
    const std::string boundaryJson = R"({
        "worldOffset": [-100.0, 0.0, 250.0],
        "cellSize": 10.0,
        "cellSizeY": 5.0,
        "cellsInSectorXZ": 256,
        "cellsPerChunk": 16,
        "cellDataSize": 4,
        "sectors": []
    })";

    Uuid       id;
    const auto res = RunPVSBuilder(dir, bundle, "boundary.pvs", boundaryJson, id);
    EXPECT_EQ(res.retCode, AssetBuildRetCode::SUCCESS) << res.error;
    EXPECT_TRUE(AssetManager::Get()->HasProduct(id, bundle));
}

TEST_F(PVSHardeningFixture, PVSBuilderRejectsOverflowingNegativeAndZeroCellsInSectorXZ)
{
    const TempPvsDir  dir("sky_pvs_cells_xz_");
    const std::string bundle = "pvs_cells_xz_bundle";

    // Includes 46341 (signed int32 square overflow) and 65536 (uint32 square wraps to 0).
    const std::vector<std::pair<std::string, std::string>> badValues = {
        {"zero.pvs",      "0"},
        {"neg_one.pvs",   "-1"},
        {"neg_eight.pvs", "-8"},
        {"int32_min.pvs", "-2147483648"},
        {"over_max.pvs",  "257"},
        {"i32_ovf.pvs",   "46341"},
        {"u32_wrap0.pvs", "65536"},
        {"int32_max.pvs", "2147483647"},
        {"huge_u64.pvs",  "9999999999"},
    };

    for (const auto &[filename, val] : badValues) {
        const std::string json = std::string(R"({
            "worldOffset": [0.0, 0.0, 0.0],
            "cellSize": 10.0,
            "cellSizeY": 10.0,
            "cellsInSectorXZ": )") + val + R"(,
            "cellsPerChunk": 16,
            "cellDataSize": 4,
            "sectors": []
        })";

        Uuid       id;
        const auto res = RunPVSBuilder(dir, bundle, filename, json, id);
        EXPECT_EQ(res.retCode, AssetBuildRetCode::FAILED) << filename;
        EXPECT_FALSE(res.error.empty()) << filename;
        EXPECT_FALSE(AssetManager::Get()->HasProduct(id, bundle)) << filename;
    }
}

TEST_F(PVSHardeningFixture, PVSBuilderRejectsOverflowingAndInvalidCellDataSizeTimesCellsPerChunk)
{
    const TempPvsDir  dir("sky_pvs_chunk_ovf_");
    const std::string bundle = "pvs_chunk_ovf_bundle";

    struct ChunkCase {
        std::string filename;
        std::string cellsPerChunk;
        std::string cellDataSize;
    };

    // 65536*65536 wraps to 0 in uint32; 65537*65536 wraps to 65536 in uint32 (<= MAX_CHUNK_SIZE).
    const std::vector<ChunkCase> cases = {
        {"zero_cells_per_chunk.pvs", "0",          "4"},
        {"zero_cell_data.pvs",       "16",         "0"},
        {"wrap_zero_u32.pvs",        "65536",      "65536"},
        {"wrap_small_u32_a.pvs",     "65537",      "65536"},
        {"wrap_small_u32_b.pvs",     "1048576",    "4097"},
        {"over_max_chunk.pvs",       "1024",       "32768"},
        {"huge_u32_mul.pvs",         "4294967295", "2"},
        {"neg_cells_per_chunk.pvs",  "-16",        "4"},
        {"neg_cell_data.pvs",        "16",         "-4"},
    };

    for (const auto &c : cases) {
        const std::string json = std::string(R"({
            "worldOffset": [0.0, 0.0, 0.0],
            "cellSize": 10.0,
            "cellSizeY": 10.0,
            "cellsInSectorXZ": 8,
            "cellsPerChunk": )") + c.cellsPerChunk + R"(,
            "cellDataSize": )" + c.cellDataSize + R"(,
            "sectors": []
        })";

        Uuid       id;
        const auto res = RunPVSBuilder(dir, bundle, c.filename, json, id);
        EXPECT_EQ(res.retCode, AssetBuildRetCode::FAILED) << c.filename;
        EXPECT_FALSE(res.error.empty()) << c.filename;
        EXPECT_FALSE(AssetManager::Get()->HasProduct(id, bundle)) << c.filename;
    }
}

TEST_F(PVSHardeningFixture, PVSBuilderRejectsNonFiniteAndNonPositiveFloatConfigParameters)
{
    const TempPvsDir  dir("sky_pvs_floats_");
    const std::string bundle = "pvs_floats_bundle";

    // Valid JSON numbers like 1e40 overflow float to +/-Inf when narrowed from double.
    const std::vector<std::pair<std::string, std::string>> cases = {
        {"cellsize_zero.pvs",     R"({"worldOffset":[0,0,0],"cellSize":0.0,"cellSizeY":10.0,"cellsInSectorXZ":8,"cellsPerChunk":16,"cellDataSize":4,"sectors":[]})"},
        {"cellsize_neg.pvs",      R"({"worldOffset":[0,0,0],"cellSize":-10.0,"cellSizeY":10.0,"cellsInSectorXZ":8,"cellsPerChunk":16,"cellDataSize":4,"sectors":[]})"},
        {"cellsize_pos_inf.pvs",  R"({"worldOffset":[0,0,0],"cellSize":1e40,"cellSizeY":10.0,"cellsInSectorXZ":8,"cellsPerChunk":16,"cellDataSize":4,"sectors":[]})"},
        {"cellsize_neg_inf.pvs",  R"({"worldOffset":[0,0,0],"cellSize":-1e40,"cellSizeY":10.0,"cellsInSectorXZ":8,"cellsPerChunk":16,"cellDataSize":4,"sectors":[]})"},
        {"cellsize_nan.pvs",      R"({"worldOffset":[0,0,0],"cellSize":NaN,"cellSizeY":10.0,"cellsInSectorXZ":8,"cellsPerChunk":16,"cellDataSize":4,"sectors":[]})"},
        {"cellsize_inf_tok.pvs",  R"({"worldOffset":[0,0,0],"cellSize":Infinity,"cellSizeY":10.0,"cellsInSectorXZ":8,"cellsPerChunk":16,"cellDataSize":4,"sectors":[]})"},
        {"cellsizey_zero.pvs",    R"({"worldOffset":[0,0,0],"cellSize":10.0,"cellSizeY":0.0,"cellsInSectorXZ":8,"cellsPerChunk":16,"cellDataSize":4,"sectors":[]})"},
        {"cellsizey_neg.pvs",     R"({"worldOffset":[0,0,0],"cellSize":10.0,"cellSizeY":-5.0,"cellsInSectorXZ":8,"cellsPerChunk":16,"cellDataSize":4,"sectors":[]})"},
        {"cellsizey_pos_inf.pvs", R"({"worldOffset":[0,0,0],"cellSize":10.0,"cellSizeY":1e40,"cellsInSectorXZ":8,"cellsPerChunk":16,"cellDataSize":4,"sectors":[]})"},
        {"cellsizey_neg_inf.pvs", R"({"worldOffset":[0,0,0],"cellSize":10.0,"cellSizeY":-1e40,"cellsInSectorXZ":8,"cellsPerChunk":16,"cellDataSize":4,"sectors":[]})"},
        {"offset_x_inf.pvs",      R"({"worldOffset":[1e40,0,0],"cellSize":10.0,"cellSizeY":10.0,"cellsInSectorXZ":8,"cellsPerChunk":16,"cellDataSize":4,"sectors":[]})"},
        {"offset_y_ninf.pvs",     R"({"worldOffset":[0,-1e40,0],"cellSize":10.0,"cellSizeY":10.0,"cellsInSectorXZ":8,"cellsPerChunk":16,"cellDataSize":4,"sectors":[]})"},
        {"offset_z_inf.pvs",      R"({"worldOffset":[0,0,1e308],"cellSize":10.0,"cellSizeY":10.0,"cellsInSectorXZ":8,"cellsPerChunk":16,"cellDataSize":4,"sectors":[]})"},
        {"offset_nan.pvs",        R"({"worldOffset":[NaN,0,0],"cellSize":10.0,"cellSizeY":10.0,"cellsInSectorXZ":8,"cellsPerChunk":16,"cellDataSize":4,"sectors":[]})"},
    };

    for (const auto &[filename, jsonText] : cases) {
        Uuid       id;
        const auto res = RunPVSBuilder(dir, bundle, filename, jsonText, id);
        EXPECT_EQ(res.retCode, AssetBuildRetCode::FAILED) << filename;
        EXPECT_FALSE(res.error.empty()) << filename;
        EXPECT_FALSE(AssetManager::Get()->HasProduct(id, bundle)) << filename;
    }
}

TEST_F(PVSHardeningFixture, PVSBuilderRejectsCorruptJsonAndWrongFieldTypesWithoutCrashing)
{
    const TempPvsDir  dir("sky_pvs_corrupt_");
    const std::string bundle = "pvs_corrupt_bundle";

    const std::vector<std::pair<std::string, std::string>> cases = {
        {"empty.pvs",         ""},
        {"truncated.pvs",     R"({"cellSize": 10.0, "cellsInSectorXZ": )"},
        {"array_root.pvs",    R"([1, 2, 3])"},
        {"str_cells_xz.pvs",  R"({"worldOffset":[0,0,0],"cellSize":10.0,"cellSizeY":10.0,"cellsInSectorXZ":"8","cellsPerChunk":16,"cellDataSize":4,"sectors":[]})"},
        {"null_cellsize.pvs", R"({"worldOffset":[0,0,0],"cellSize":null,"cellSizeY":10.0,"cellsInSectorXZ":8,"cellsPerChunk":16,"cellDataSize":4,"sectors":[]})"},
        {"str_offset.pvs",    R"({"worldOffset":["bad",0,0],"cellSize":10.0,"cellSizeY":10.0,"cellsInSectorXZ":8,"cellsPerChunk":16,"cellDataSize":4,"sectors":[]})"},
        {"short_offset.pvs",  R"({"worldOffset":[0,0],"cellSize":10.0,"cellSizeY":10.0,"cellsInSectorXZ":8,"cellsPerChunk":16,"cellDataSize":4,"sectors":[]})"},
    };

    for (const auto &[filename, jsonText] : cases) {
        Uuid       id;
        const auto res = RunPVSBuilder(dir, bundle, filename, jsonText, id);
        EXPECT_EQ(res.retCode, AssetBuildRetCode::FAILED) << filename;
        EXPECT_FALSE(res.error.empty()) << filename;
        EXPECT_FALSE(AssetManager::Get()->HasProduct(id, bundle)) << filename;
    }
}
#endif

TEST_F(PVSHardeningFixture, PVSSectorLoadRejectsMalformedStreamsWithoutClobberingCallerOutput)
{
    const auto validSector = MakeSentinelSector();
    OMemoryArchive      validMem;
    BinaryOutputArchive validOut(validMem);
    validSector.Save(validOut);
    ASSERT_TRUE(validOut.IsValid());
    const auto *rawValid = reinterpret_cast<const uint8_t *>(validMem.Data());
    const std::vector<uint8_t> validBytes(rawValid, rawValid + validMem.Size());

    // 1. Empty and truncated streams preserve caller sector.
    for (const size_t cut : {size_t{0u}, size_t{1u}, size_t{4u}, validBytes.size() / 2u, validBytes.size() - 1u}) {
        PVSSector          target = MakeSentinelSector();
        IMemoryArchive     mem(validBytes.data(), cut);
        BinaryInputArchive in(mem);
        target.Load(in);
        EXPECT_FALSE(in.IsValid()) << "cut=" << cut;
        ExpectSectorMatchesSentinel(target);
    }

    // 2. Unsupported version and oversized chunkSize / cellCount / chunkCount preserve caller sector.
    const auto checkRawHeader = [](uint32_t ver, uint32_t chunkSize, uint32_t cellCount, uint32_t chunkCount, const char *label) {
        OMemoryArchive      memOut;
        BinaryOutputArchive out(memOut);
        out.SaveValue(ver);
        out.SaveValue(chunkSize);
        out.SaveValue(cellCount);
        out.SaveValue(chunkCount);

        PVSSector          target = MakeSentinelSector();
        IMemoryArchive     memIn(memOut.Data(), memOut.Size());
        BinaryInputArchive in(memIn);
        target.Load(in);
        EXPECT_FALSE(in.IsValid()) << label;
        ExpectSectorMatchesSentinel(target);
    };

    checkRawHeader(0u, 8u, 4u, 1u, "version_0");
    checkRawHeader(PVSSector::CURRENT_VERSION + 1u, 8u, 4u, 1u, "version_future");
    checkRawHeader(PVSSector::CURRENT_VERSION, PVSSector::MAX_CHUNK_SIZE + 1u, 4u, 1u, "oversized_chunkSize");
    checkRawHeader(PVSSector::CURRENT_VERSION, 8u, PVSSector::MAX_CELLS + 1u, 1u, "oversized_cells");
    checkRawHeader(PVSSector::CURRENT_VERSION, 8u, 4u, PVSSector::MAX_CHUNKS + 1u, "oversized_chunks");
    checkRawHeader(PVSSector::CURRENT_VERSION, 8u, 0x7FFFFFFFu, 0x7FFFFFFFu, "oom_counts");
}

TEST_F(PVSHardeningFixture, AssetPVSSectorProviderSafelyRejectsNullInitialAndFailedAssets)
{
    const PVSConfig sentinelCfg = MakeSentinelConfig();

    // 1. Null PVSAssetPtr.
    {
        AssetPVSSectorProvider provider(nullptr);
        PVSConfig              cfg    = sentinelCfg;
        PVSSector              sector = MakeSentinelSector();
        EXPECT_FALSE(provider.LoadHeader(cfg));
        EXPECT_FALSE(provider.LoadSector(PVSSectorCoord{0, 0}, sector));
        ExpectConfigMatchesSentinel(cfg, sentinelCfg);
        ExpectSectorMatchesSentinel(sector);
    }

    // 2. Unloaded (Status::INITIAL) PVSAsset even when Data() and build bulk are populated.
    {
        const auto unloadedAsset = std::make_shared<Asset<PVSAsset>>();
        ASSERT_FALSE(unloadedAsset->IsLoaded());
        ASSERT_EQ(unloadedAsset->GetStatus(), AssetBase::Status::INITIAL);

        PVSConfig populatedCfg;
        populatedCfg.worldOffset     = Vector3(1.f, 2.f, 3.f);
        populatedCfg.cellSize        = 25.f;
        populatedCfg.cellSizeY       = 25.f;
        populatedCfg.cellsInSectorXZ = 4;
        populatedCfg.cellsPerChunk   = 4;

        PVSSector populatedSector;
        populatedSector.Init(populatedCfg, 4u);
        PVSChunk chunk;
        chunk.storage = std::make_unique<uint8_t[]>(populatedSector.chunkSize);
        for (uint32_t i = 0; i < populatedSector.chunkSize; ++i) {
            chunk.storage[i] = 0x55u;
        }
        populatedSector.chunks.push_back(std::move(chunk));
        populatedSector.cells[0] = PVSCell{0u, 0u};

        std::vector<std::pair<PVSSectorCoord, PVSSector>> inputs;
        inputs.emplace_back(PVSSectorCoord{0, 0}, std::move(populatedSector));
        std::vector<uint8_t> bulk;
        unloadedAsset->Data().config       = populatedCfg;
        unloadedAsset->Data().cellDataSize = 4u;
        ASSERT_TRUE(PackPVSSectorsToBulk(inputs, unloadedAsset->Data(), bulk));
        unloadedAsset->AddBulk(bulk.data(), bulk.size());

        AssetPVSSectorProvider provider(unloadedAsset);
        PVSConfig              cfg    = sentinelCfg;
        PVSSector              sector = MakeSentinelSector();
        EXPECT_FALSE(provider.LoadHeader(cfg));
        EXPECT_FALSE(provider.LoadSector(PVSSectorCoord{0, 0}, sector));
        ExpectConfigMatchesSentinel(cfg, sentinelCfg);
        ExpectSectorMatchesSentinel(sector);
    }

    // 3. Failed (Status::FAILED) PVSAsset from ProductsOnly load of nonexistent UUID.
    {
        const TempPvsDir          dir("sky_pvs_failed_");
        const NativeFileSystemPtr prodFs = NativeFileSystem::Create(FilePath(dir.prodDir));
        AssetManager::Get()->MountOrReplaceProductBundle(prodFs, "pvs_empty_bundle");

        const auto missing = AssetManager::Get()->LoadAsset<PVSAsset>(Uuid::Create(), AssetLoadPolicy::ProductsOnly);
        if (missing != nullptr) {
            missing->BlockUntilLoaded();
            ASSERT_FALSE(missing->IsLoaded());
            ASSERT_EQ(missing->GetStatus(), AssetBase::Status::FAILED);
        }

        AssetPVSSectorProvider provider(missing);
        PVSConfig              cfg    = sentinelCfg;
        PVSSector              sector = MakeSentinelSector();
        EXPECT_FALSE(provider.LoadHeader(cfg));
        EXPECT_FALSE(provider.LoadSector(PVSSectorCoord{0, 0}, sector));
        ExpectConfigMatchesSentinel(cfg, sentinelCfg);
        ExpectSectorMatchesSentinel(sector);
    }
}

TEST_F(PVSHardeningFixture, AssetPVSSectorProviderHandlesReleasedBulkCleanlyOnLoadedAsset)
{
    const TempPvsDir  dir("sky_pvs_relbulk_");
    const std::string bundle = "pvs_relbulk_bundle";

    {
        const NativeFileSystemPtr prodFs = NativeFileSystem::Create(FilePath(dir.prodDir));
        auto                     *mgr    = AssetManager::Get();
        mgr->MountOrReplaceProductBundle(prodFs, bundle);

        PVSConfig cfg;
        cfg.worldOffset     = Vector3(0.f, 0.f, 0.f);
        cfg.cellSize        = 20.f;
        cfg.cellSizeY       = 10.f;
        cfg.cellsInSectorXZ = 4;
        cfg.cellsPerChunk   = 4;

        PVSSector inputSector;
        inputSector.Init(cfg, 4u);
        PVSChunk chunk;
        chunk.storage = std::make_unique<uint8_t[]>(inputSector.chunkSize);
        for (uint32_t i = 0; i < inputSector.chunkSize; ++i) {
            chunk.storage[i] = static_cast<uint8_t>(i + 1u);
        }
        inputSector.chunks.push_back(std::move(chunk));
        inputSector.cells[0] = PVSCell{0u, 0u};

        std::vector<std::pair<PVSSectorCoord, PVSSector>> sectorList;
        sectorList.emplace_back(PVSSectorCoord{2, -1}, std::move(inputSector));

        const Uuid id    = Uuid::Create();
        const auto build = std::static_pointer_cast<Asset<PVSAsset>>(
            mgr->CreateBuildAsset(id, Name(AssetTraits<PVSAsset>::ASSET_TYPE.data())));
        ASSERT_NE(build, nullptr);
        build->Data().config       = cfg;
        build->Data().cellDataSize = 4u;
        std::vector<uint8_t> bulk;
        ASSERT_TRUE(PackPVSSectorsToBulk(sectorList, build->Data(), bulk));
        build->AddBulk(bulk.data(), bulk.size());
        ASSERT_TRUE(mgr->SaveAsset(build, bundle));

        const auto loaded = mgr->LoadAsset<PVSAsset>(id, AssetLoadPolicy::ProductsOnly);
        ASSERT_NE(loaded, nullptr);
        loaded->BlockUntilLoaded();
        ASSERT_TRUE(loaded->IsLoaded());

        AssetPVSSectorProvider provider(loaded);
        PVSConfig              loadedCfg;
        ASSERT_TRUE(provider.LoadHeader(loadedCfg));
        EXPECT_FLOAT_EQ(loadedCfg.cellSize, 20.f);

        PVSSector okSector;
        ASSERT_TRUE(provider.LoadSector(PVSSectorCoord{2, -1}, okSector));
        ASSERT_EQ(okSector.chunks.size(), 1u);
        EXPECT_EQ(okSector.chunks[0].storage[0], 1u);

        // After releasing bulk backing, LoadSector must fail cleanly without clobbering prior output.
        loaded->ReleaseBulk();
        PVSSector sentinel = MakeSentinelSector();
        EXPECT_FALSE(provider.LoadSector(PVSSectorCoord{2, -1}, sentinel));
        ExpectSectorMatchesSentinel(sentinel);
    }
}
