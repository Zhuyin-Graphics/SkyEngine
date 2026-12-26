#include <animation/assets/SkeletonAsset.h>
#include <animation/assets/SkinRigRecipe.h>
#include <animation/authoring/ClipAuthoring.h>
#include <aurora/adaptor/assets/LodGroupAsset.h>
#include <aurora/adaptor/assets/MaterialAsset.h>
#include <aurora/adaptor/assets/MeshAsset.h>
#include <aurora/adaptor/assets/SceneAssets.h>
#include <aurora/adaptor/assets/SkinAsset.h>
#include <aurora/cook/lodgroup/AuroraLodGroupBuilder.h>
#include <aurora/cook/mesh/AuroraSkinRigBuilder.h>
#include <aurora/cook/mesh/MeshAssetWriter.h>
#include <aurora/cook/mesh/MeshBuildConfig.h>
#include <aurora/cook/procedural/ProceduralMeshRecipe.h>
#include <aurora/rhi/Core.h>
#include <core/file/FileSystem.h>
#include <core/name/Name.h>
#include <core/util/Uuid.h>
#include <framework/asset/Asset.h>
#include <framework/asset/AssetBulkCodec.h>
#include <framework/asset/AssetDataBase.h>
#include <framework/asset/AssetExecutor.h>
#include <framework/asset/AssetManager.h>
#include <framework/asset/AssetProductBundle.h>
#include <framework/asset/BulkIoService.h>
#include <framework/serialization/Any.h>

#include <gtest/gtest.h>

#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <utility>
#include <vector>

using namespace sky;
using namespace sky::animation;
using namespace sky::aurora;
using namespace sky::aurora::cook;

namespace {

    struct TempCookDir {
        std::filesystem::path root;
        std::filesystem::path sourceDir;
        std::filesystem::path productDir;
        std::filesystem::path engineDir;

        explicit TempCookDir(const char *prefix)
            : root(std::filesystem::temp_directory_path() / (std::string(prefix) + Uuid::Create().ToString()))
            , sourceDir(root / "source")
            , productDir(root / "products")
            , engineDir(root / "engine")
        {
            std::error_code ec;
            std::filesystem::create_directories(sourceDir, ec);
            std::filesystem::create_directories(productDir, ec);
            std::filesystem::create_directories(engineDir / "assets" / "materials", ec);
        }

        ~TempCookDir()
        {
            std::error_code ec;
            std::filesystem::remove_all(root, ec);
        }

        TempCookDir(const TempCookDir &)            = delete;
        TempCookDir &operator=(const TempCookDir &) = delete;
    };

    void WriteTextFile(const std::filesystem::path &path, const std::string &text)
    {
        std::ofstream out(path, std::ios::binary | std::ios::trunc);
        ASSERT_TRUE(out.is_open()) << path.string();
        out.write(text.data(), static_cast<std::streamsize>(text.size()));
        ASSERT_TRUE(out.good());
    }

    class AuroraCookHardeningFixture : public ::testing::Test {
    protected:
        void SetUp() override
        {
            AssetExecutor::Get()->WaitForAll();
            AssetDataBase::Get()->Reset();
            AssetManager::Get()->SetSourceCatalog(nullptr);
            AssetManager::Get()->ResetRuntimeState();
            BulkIoService::Get()->EvictAllHandles();
        }

        void TearDown() override
        {
            AssetExecutor::Get()->WaitForAll();
            AssetDataBase::Get()->Reset();
            AssetManager::Get()->SetSourceCatalog(nullptr);
            AssetManager::Get()->ResetRuntimeState();
            BulkIoService::Get()->EvictAllHandles();
        }

        AssetBuildResult RunLodGroupCook(const TempCookDir &dir,
                                         const std::string &bundleKey,
                                         const std::string &filename,
                                         const std::string &jsonText,
                                         Uuid              &outId)
        {
            WriteTextFile(dir.sourceDir / filename, jsonText);
            const NativeFileSystemPtr srcFs  = new NativeFileSystem(FilePath(dir.sourceDir));
            const NativeFileSystemPtr prodFs = NativeFileSystem::Create(FilePath(dir.productDir));
            auto                     *mgr    = AssetManager::Get();
            mgr->MountOrReplaceProductBundle(prodFs, bundleKey);

            outId = Uuid::Create();
            AssetBuildRequest req;
            req.file            = srcFs->OpenFile(FilePath(filename));
            req.assetInfo       = new AssetSourceInfo();
            req.assetInfo->uuid = outId;
            req.assetInfo->path = FilePath(filename);
            req.assetInfo->ext  = ".lod";
            req.target          = bundleKey;

            AuroraLodGroupBuilder builder;
            AssetBuildResult      res{};
            builder.Request(req, res);
            return res;
        }
    };

    std::string MakeDenseProceduralCharacterJson(const std::string &materialsJsonField)
    {
        const std::string matAttr = materialsJsonField.empty() ? "" : R"("material": "default", )";
        std::string       json    = "{\n  \"version\": 1,\n  \"pivot\": \"bottom_center\",\n  \"optimize\": false,\n";
        if (!materialsJsonField.empty()) {
            json += "  \"materials\": " + materialsJsonField + ",\n";
        }
        json += "  \"nodes\": [\n";
        json += "    { \"id\": \"torso\", \"boneTag\": \"Spine\", " + matAttr +
                "\"op\": \"sphere\", \"radius\": 0.24, \"transform\": { \"translation\": [0, 1.15, 0] } },\n";
        json += "    { \"id\": \"head_part\", \"boneTag\": \"Head\", " + matAttr +
                "\"op\": \"sphere\", \"radius\": 0.14, \"transform\": { \"translation\": [0, 1.60, 0] } },\n";
        json += "    { \"id\": \"leg_l\", \"boneTag\": \"LeftUpperLeg\", " + matAttr +
                "\"op\": \"cylinder\", \"radius\": 0.08, \"height\": 0.85, \"transform\": { \"translation\": [-0.11, 0.425, 0] } },\n";
        json += "    { \"id\": \"leg_r\", \"boneTag\": \"RightUpperLeg\", " + matAttr +
                "\"op\": \"cylinder\", \"radius\": 0.08, \"height\": 0.85, \"transform\": { \"translation\": [0.11, 0.425, 0] } }\n";
        json += "  ]\n}";
        return json;
    }

    void VerifyExtraLodIndexBulk(const std::shared_ptr<Asset<Mesh>> &meshAsset)
    {
        ASSERT_NE(meshAsset, nullptr);
        const auto    &meshData = meshAsset->Data();
        const uint64_t bulkSize = meshAsset->GetBulkSize();
        EXPECT_TRUE(meshData.ValidateBulk(bulkSize));
        ASSERT_FALSE(meshData.extraLods.empty());

        const uint64_t indexStride = (meshData.indexType == static_cast<uint32_t>(IndexType::U16)) ? 2u : 4u;
        uint64_t       prevEnd     = meshData.indexOffset + meshData.indexSize;
        for (size_t lodIdx = 0; lodIdx < meshData.extraLods.size(); ++lodIdx) {
            const auto &lod = meshData.extraLods[lodIdx];
            EXPECT_GT(lod.indexCount, 0u) << "lod=" << (lodIdx + 1);
            EXPECT_LT(lod.indexCount, meshData.indexCount) << "lod=" << (lodIdx + 1);
            EXPECT_EQ(lod.indexSize, static_cast<uint64_t>(lod.indexCount) * indexStride) << "lod=" << (lodIdx + 1);
            EXPECT_TRUE(BulkSliceFits(lod.indexOffset, lod.indexSize, bulkSize)) << "lod=" << (lodIdx + 1);
            EXPECT_GE(lod.indexOffset, prevEnd) << "lod=" << (lodIdx + 1);
            prevEnd = lod.indexOffset + lod.indexSize;

            const auto lodBytes = meshAsset->ReadBulk(lod.indexOffset, lod.indexSize);
            ASSERT_EQ(lodBytes.size(), lod.indexSize) << "lod=" << (lodIdx + 1);

            bool anyNonZero = false;
            for (uint32_t k = 0; k < lod.indexCount; ++k) {
                uint32_t idxVal = 0;
                if (indexStride == 2u) {
                    uint16_t v16 = 0;
                    std::memcpy(&v16, lodBytes.data() + k * 2u, sizeof(uint16_t));
                    idxVal = v16;
                } else {
                    std::memcpy(&idxVal, lodBytes.data() + k * 4u, sizeof(uint32_t));
                }
                EXPECT_LT(idxVal, meshData.vertexCount) << "lod=" << (lodIdx + 1) << " index=" << k;
                if (idxVal != 0u) {
                    anyNonZero = true;
                }
            }
            EXPECT_TRUE(anyNonZero) << "lod=" << (lodIdx + 1);
            EXPECT_FALSE(lod.subMeshes.empty()) << "lod=" << (lodIdx + 1);
            for (const auto &sub : lod.subMeshes) {
                EXPECT_LE(sub.indexOffset + sub.indexCount, lod.indexCount);
            }
        }
    }

} // namespace

TEST_F(AuroraCookHardeningFixture, LodGroupBuilderAcceptsValidCanonicalLevelsIncludingBoundaries)
{
    const TempCookDir dir("sky_lod_valid_");
    const std::string bundle = "lod_valid_bundle";
    const Uuid        mesh0  = Uuid::Create();
    const Uuid        mesh1  = Uuid::Create();
    const Uuid        mesh2  = Uuid::Create();

    const std::string validJson = std::string(R"({
        "levels": [
            { "screenSize": 1.0, "mesh": ")") + mesh0.ToString() + R"(" },
            { "screenSize": 0.35, "mesh": ")" + mesh1.ToString() + R"(" },
            { "screenSize": 0.0, "mesh": ")" + mesh2.ToString() + R"(" }
        ]
    })";

    {
        Uuid       lodId;
        const auto res = RunLodGroupCook(dir, bundle, "valid.lod", validJson, lodId);
        ASSERT_EQ(res.retCode, AssetBuildRetCode::SUCCESS) << res.error;

        const auto loaded = AssetManager::Get()->LoadAsset<LodGroup>(lodId, AssetLoadPolicy::ProductsOnly);
        ASSERT_NE(loaded, nullptr);
        loaded->BlockUntilLoaded();
        ASSERT_TRUE(loaded->IsLoaded());
        ASSERT_EQ(loaded->Data().levels.size(), 3u);
        EXPECT_FLOAT_EQ(loaded->Data().levels[0].screenSize, 1.0f);
        EXPECT_EQ(loaded->Data().levels[0].mesh, mesh0);
        EXPECT_FLOAT_EQ(loaded->Data().levels[1].screenSize, 0.35f);
        EXPECT_EQ(loaded->Data().levels[1].mesh, mesh1);
        EXPECT_FLOAT_EQ(loaded->Data().levels[2].screenSize, 0.0f);
        EXPECT_EQ(loaded->Data().levels[2].mesh, mesh2);
    }
}

TEST_F(AuroraCookHardeningFixture, LodGroupBuilderRejectsNonNumericScreenSizeWithoutCrashing)
{
    const TempCookDir dir("sky_lod_nonnum_");
    const std::string bundle   = "lod_nonnum_bundle";
    const std::string meshUuid = Uuid::Create().ToString();

    const std::vector<std::pair<std::string, std::string>> cases = {
        {"string_val.lod", R"({"levels":[{"screenSize":"0.5","mesh":")" + meshUuid + R"("}]})"},
        {"null_val.lod",   R"({"levels":[{"screenSize":null,"mesh":")" + meshUuid + R"("}]})"},
        {"object_val.lod", R"({"levels":[{"screenSize":{},"mesh":")" + meshUuid + R"("}]})"},
        {"array_val.lod",  R"({"levels":[{"screenSize":[0.5],"mesh":")" + meshUuid + R"("}]})"},
        {"bool_val.lod",   R"({"levels":[{"screenSize":true,"mesh":")" + meshUuid + R"("}]})"},
    };

    for (const auto &[filename, jsonText] : cases) {
        Uuid       lodId;
        const auto res = RunLodGroupCook(dir, bundle, filename, jsonText, lodId);
        EXPECT_EQ(res.retCode, AssetBuildRetCode::FAILED) << filename;
        EXPECT_FALSE(res.error.empty()) << filename;
        EXPECT_FALSE(AssetManager::Get()->HasProduct(lodId, bundle)) << filename;
    }
}

TEST_F(AuroraCookHardeningFixture, LodGroupBuilderRejectsNonFiniteOutOfRangeAndEmptyLevels)
{
    const TempCookDir dir("sky_lod_range_");
    const std::string bundle   = "lod_range_bundle";
    const std::string meshUuid = Uuid::Create().ToString();

    const std::vector<std::pair<std::string, std::string>> cases = {
        {"empty_levels.lod",   R"({"levels":[]})"},
        {"missing_levels.lod", R"({})"},
        {"levels_not_arr.lod", R"({"levels":{}})"},
        {"level_not_obj.lod",  R"({"levels":["bad"]})"},
        {"corrupt_json.lod",   R"({"levels":[{)"},
        {"nan_token.lod",      R"({"levels":[{"screenSize":NaN,"mesh":")" + meshUuid + R"("}]})"},
        {"inf_token.lod",      R"({"levels":[{"screenSize":Infinity,"mesh":")" + meshUuid + R"("}]})"},
        {"pos_inf_float.lod",  R"({"levels":[{"screenSize":1e40,"mesh":")" + meshUuid + R"("}]})"},
        {"neg_inf_float.lod",  R"({"levels":[{"screenSize":-1e40,"mesh":")" + meshUuid + R"("}]})"},
        {"neg_small.lod",      R"({"levels":[{"screenSize":-0.001,"mesh":")" + meshUuid + R"("}]})"},
        {"neg_one.lod",        R"({"levels":[{"screenSize":-1.0,"mesh":")" + meshUuid + R"("}]})"},
        {"above_one.lod",      R"({"levels":[{"screenSize":1.001,"mesh":")" + meshUuid + R"("}]})"},
        {"large_pos.lod",      R"({"levels":[{"screenSize":5.0,"mesh":")" + meshUuid + R"("}]})"},
    };

    for (const auto &[filename, jsonText] : cases) {
        Uuid       lodId;
        const auto res = RunLodGroupCook(dir, bundle, filename, jsonText, lodId);
        EXPECT_EQ(res.retCode, AssetBuildRetCode::FAILED) << filename;
        EXPECT_FALSE(res.error.empty()) << filename;
        EXPECT_FALSE(AssetManager::Get()->HasProduct(lodId, bundle)) << filename;
    }
}

TEST_F(AuroraCookHardeningFixture, LodGroupBuilderRejectsNonCanonicalUuidStrings)
{
    const TempCookDir dir("sky_lod_uuid_");
    const std::string bundle = "lod_uuid_bundle";

    // Wrong separators at indices 8/13/18/23 trap naive Uuid::CreateFromString callers.
    const std::vector<std::pair<std::string, std::string>> cases = {
        {"underscores.lod",    R"({"levels":[{"screenSize":0.5,"mesh":"11111111_2222_4333_8444_555555555555"}]})"},
        {"letter_sep.lod",     R"({"levels":[{"screenSize":0.5,"mesh":"11111111X2222X4333X8444X555555555555"}]})"},
        {"no_hyphens.lod",     R"({"levels":[{"screenSize":0.5,"mesh":"11111111222243338444555555555555"}]})"},
        {"non_hex_char.lod",   R"({"levels":[{"screenSize":0.5,"mesh":"11111111-2222-4333-8444-55555555555g"}]})"},
        {"too_short.lod",      R"({"levels":[{"screenSize":0.5,"mesh":"11111111-2222-4333-8444-55555555555"}]})"},
        {"trailing_space.lod", R"({"levels":[{"screenSize":0.5,"mesh":"11111111-2222-4333-8444-555555555555 "}]})"},
        {"empty_uuid.lod",     R"({"levels":[{"screenSize":0.5,"mesh":""}]})"},
        {"nil_uuid.lod",       R"({"levels":[{"screenSize":0.5,"mesh":"00000000-0000-0000-0000-000000000000"}]})"},
        {"numeric_mesh.lod",   R"({"levels":[{"screenSize":0.5,"mesh":12345}]})"},
        {"null_mesh.lod",      R"({"levels":[{"screenSize":0.5,"mesh":null}]})"},
    };

    for (const auto &[filename, jsonText] : cases) {
        Uuid       lodId;
        const auto res = RunLodGroupCook(dir, bundle, filename, jsonText, lodId);
        EXPECT_EQ(res.retCode, AssetBuildRetCode::FAILED) << filename;
        EXPECT_FALSE(res.error.empty()) << filename;
        EXPECT_FALSE(AssetManager::Get()->HasProduct(lodId, bundle)) << filename;
    }
}

TEST_F(AuroraCookHardeningFixture, SkinRigBuilderPreservesExtraLodIndexDataInBulkAndMatchesValidateBulk)
{
    const TempCookDir dir("sky_skinrig_lods_");
    const std::string bundle = "skinrig_lods_bundle";

    {
        const Uuid        matId       = Uuid::Create();
        const std::string matField    = R"([{ "name": "default", "assetUuid": ")" + matId.ToString() + R"(" }])";
        const std::string skymeshJson = MakeDenseProceduralCharacterJson(matField);

        ProceduralMeshResult previewMesh;
        ASSERT_TRUE(EvaluateProceduralMeshRecipe(skymeshJson, previewMesh)) << previewMesh.triangleCount;
        ASSERT_GE(previewMesh.triangleCount, 200u);

        WriteTextFile(dir.sourceDir / "hero.skymesh", skymeshJson);

        const SkeletonData skelData = BuildHumanoidSkeletonPreset(1.75f, true);
        std::string        skelJson;
        ASSERT_TRUE(WriteSkeletonSource(skelData, skelJson));
        WriteTextFile(dir.sourceDir / "hero.skeleton", skelJson);

        const NativeFileSystemPtr srcFs  = new NativeFileSystem(FilePath(dir.sourceDir));
        const NativeFileSystemPtr prodFs = NativeFileSystem::Create(FilePath(dir.productDir));

        auto *catalog = AssetDataBase::Get();
        catalog->SetWorkSpaceFs(srcFs);
        auto *manager = AssetManager::Get();
        manager->SetSourceCatalog(catalog);
        manager->MountOrReplaceProductBundle(prodFs, bundle);

        const auto mat = std::static_pointer_cast<Asset<Material>>(manager->CreateBuildAsset(matId, Name("AuroraMaterial")));
        ASSERT_NE(mat, nullptr);
        ASSERT_TRUE(manager->SaveAsset(mat, bundle));

        const auto meshInfo = catalog->RegisterAsset("hero.skymesh", false);
        const auto skelInfo = catalog->RegisterAsset("hero.skeleton", false);
        ASSERT_NE(meshInfo, nullptr);
        ASSERT_NE(skelInfo, nullptr);

        SkinRigRecipeData recipe;
        recipe.sourceMesh          = meshInfo->uuid;
        recipe.skeleton            = skelInfo->uuid;
        recipe.solverMode          = "geodesic_voxel";
        recipe.defaultRadius       = 0.16f;
        recipe.smoothingIterations = 2;
        recipe.mirrorX             = true;
        std::string rigJson;
        ASSERT_TRUE(WriteSkinRigRecipe(recipe, rigJson));
        WriteTextFile(dir.sourceDir / "hero.skinrig", rigJson);

        const auto rigInfo = catalog->RegisterAsset("hero.skinrig", false);
        ASSERT_NE(rigInfo, nullptr);

        MeshBuildConfig cfg;
        cfg.lodLevels        = 3;
        cfg.lodTargetRatio   = 0.5f;
        cfg.lodTargetError   = 0.05f;
        cfg.lodDistanceScale = 4.0f;
        cfg.optimize         = true;

        AssetBuildRequest req;
        req.file             = srcFs->OpenFile("hero.skinrig");
        req.assetInfo        = rigInfo;
        req.target           = bundle;
        req.resolvedSettings = Any(cfg);

        AuroraSkinRigBuilder builder;
        AssetBuildResult     res{};
        builder.Request(req, res);
        ASSERT_EQ(res.retCode, AssetBuildRetCode::SUCCESS) << res.error;

        AssetProductInspection insp;
        ASSERT_TRUE(manager->InspectProduct(rigInfo->uuid, bundle, insp));
        EXPECT_GT(insp.bulkSize, 0u);

        const auto meshAsset = manager->LoadAsset<Mesh>(rigInfo->uuid, AssetLoadPolicy::ProductsOnly);
        ASSERT_NE(meshAsset, nullptr);
        meshAsset->BlockUntilLoaded();
        ASSERT_TRUE(meshAsset->IsLoaded());
        EXPECT_EQ(meshAsset->GetBulkSize(), insp.bulkSize);

        ASSERT_FALSE(meshAsset->Data().materials.empty());
        for (const auto &matSlot : meshAsset->Data().materials) {
            EXPECT_TRUE(static_cast<bool>(matSlot));
            EXPECT_EQ(matSlot, matId);
        }
        VerifyExtraLodIndexBulk(meshAsset);
    }
}

TEST_F(AuroraCookHardeningFixture, SkinRigBuilderFailsClosedOnUnassignedMaterialSlotsWithoutDefaultOrEngineFallback)
{
    const TempCookDir dir("sky_skinrig_unassigned_fail_");
    const std::string bundle = "skinrig_unassigned_fail_bundle";

    {
        const std::string skymeshEmptyUuid   = MakeDenseProceduralCharacterJson(R"([{ "name": "default", "assetUuid": "" }])");
        const std::string skymeshNoMaterials = MakeDenseProceduralCharacterJson("");

        WriteTextFile(dir.sourceDir / "empty_uuid.skymesh", skymeshEmptyUuid);
        WriteTextFile(dir.sourceDir / "no_mats.skymesh", skymeshNoMaterials);

        const SkeletonData skelData = BuildHumanoidSkeletonPreset(1.75f, true);
        std::string        skelJson;
        ASSERT_TRUE(WriteSkeletonSource(skelData, skelJson));
        WriteTextFile(dir.sourceDir / "hero.skeleton", skelJson);

        const NativeFileSystemPtr srcFs  = new NativeFileSystem(FilePath(dir.sourceDir));
        const NativeFileSystemPtr prodFs = NativeFileSystem::Create(FilePath(dir.productDir));

        auto *catalog = AssetDataBase::Get();
        catalog->SetWorkSpaceFs(srcFs);
        auto *manager = AssetManager::Get();
        manager->SetSourceCatalog(catalog);
        manager->MountOrReplaceProductBundle(prodFs, bundle);

        const auto meshEmptyInfo = catalog->RegisterAsset("empty_uuid.skymesh", false);
        const auto meshNoMatInfo = catalog->RegisterAsset("no_mats.skymesh", false);
        const auto skelInfo      = catalog->RegisterAsset("hero.skeleton", false);
        ASSERT_NE(meshEmptyInfo, nullptr);
        ASSERT_NE(meshNoMatInfo, nullptr);
        ASSERT_NE(skelInfo, nullptr);

        // Both empty assetUuid and omitted materials must fail closed without emitting Uuid{} slots.
        const std::vector<std::pair<std::string, Uuid>> cases = {
            {"rig_empty_uuid.skinrig", meshEmptyInfo->uuid},
            {"rig_no_mats.skinrig",    meshNoMatInfo->uuid},
        };

        for (const auto &[rigFile, sourceMeshUuid] : cases) {
            SkinRigRecipeData recipe;
            recipe.sourceMesh = sourceMeshUuid;
            recipe.skeleton   = skelInfo->uuid;
            recipe.solverMode = "bone_capsule";
            std::string rigJson;
            ASSERT_TRUE(WriteSkinRigRecipe(recipe, rigJson));
            WriteTextFile(dir.sourceDir / rigFile, rigJson);

            const auto rigInfo = catalog->RegisterAsset(rigFile, false);
            ASSERT_NE(rigInfo, nullptr);

            MeshBuildConfig cfg;
            cfg.defaultMaterial = Uuid{};
            cfg.lodLevels       = 2;

            AssetBuildRequest req;
            req.file             = srcFs->OpenFile(rigFile);
            req.assetInfo        = rigInfo;
            req.target           = bundle;
            req.resolvedSettings = Any(cfg);

            AuroraSkinRigBuilder builder;
            AssetBuildResult     res{};
            builder.Request(req, res);

            EXPECT_EQ(res.retCode, AssetBuildRetCode::FAILED) << rigFile;
            EXPECT_FALSE(res.error.empty()) << rigFile;
            EXPECT_FALSE(manager->HasProduct(rigInfo->uuid, bundle)) << rigFile;
        }
    }
}

TEST_F(AuroraCookHardeningFixture, SkinRigBuilderResolvesExplicitDefaultMaterialAndPreservesLods)
{
    const TempCookDir dir("sky_skinrig_default_mat_");
    const std::string bundle = "skinrig_default_mat_bundle";

    {
        const std::string skymeshEmptyUuid   = MakeDenseProceduralCharacterJson(R"([{ "name": "default", "assetUuid": "" }])");
        const std::string skymeshNoMaterials = MakeDenseProceduralCharacterJson("");

        WriteTextFile(dir.sourceDir / "empty_uuid.skymesh", skymeshEmptyUuid);
        WriteTextFile(dir.sourceDir / "no_mats.skymesh", skymeshNoMaterials);

        const SkeletonData skelData = BuildHumanoidSkeletonPreset(1.75f, true);
        std::string        skelJson;
        ASSERT_TRUE(WriteSkeletonSource(skelData, skelJson));
        WriteTextFile(dir.sourceDir / "hero.skeleton", skelJson);

        const NativeFileSystemPtr srcFs  = new NativeFileSystem(FilePath(dir.sourceDir));
        const NativeFileSystemPtr prodFs = NativeFileSystem::Create(FilePath(dir.productDir));

        auto *catalog = AssetDataBase::Get();
        catalog->SetWorkSpaceFs(srcFs);
        auto *manager = AssetManager::Get();
        manager->SetSourceCatalog(catalog);
        manager->MountOrReplaceProductBundle(prodFs, bundle);

        const Uuid defaultMatId = Uuid::Create();
        const auto defaultMat   = std::static_pointer_cast<Asset<Material>>(manager->CreateBuildAsset(defaultMatId, Name("AuroraMaterial")));
        ASSERT_NE(defaultMat, nullptr);
        ASSERT_TRUE(manager->SaveAsset(defaultMat, bundle));

        const auto meshEmptyInfo = catalog->RegisterAsset("empty_uuid.skymesh", false);
        const auto meshNoMatInfo = catalog->RegisterAsset("no_mats.skymesh", false);
        const auto skelInfo      = catalog->RegisterAsset("hero.skeleton", false);
        ASSERT_NE(meshEmptyInfo, nullptr);
        ASSERT_NE(meshNoMatInfo, nullptr);
        ASSERT_NE(skelInfo, nullptr);

        const std::vector<std::pair<std::string, Uuid>> cases = {
            {"rig_empty_default.skinrig", meshEmptyInfo->uuid},
            {"rig_nomat_default.skinrig", meshNoMatInfo->uuid},
        };

        for (const auto &[rigFile, sourceMeshUuid] : cases) {
            SkinRigRecipeData recipe;
            recipe.sourceMesh = sourceMeshUuid;
            recipe.skeleton   = skelInfo->uuid;
            recipe.solverMode = "bone_capsule";
            std::string rigJson;
            ASSERT_TRUE(WriteSkinRigRecipe(recipe, rigJson));
            WriteTextFile(dir.sourceDir / rigFile, rigJson);

            const auto rigInfo = catalog->RegisterAsset(rigFile, false);
            ASSERT_NE(rigInfo, nullptr);

            MeshBuildConfig cfg;
            cfg.defaultMaterial  = defaultMatId;
            cfg.lodLevels        = 3;
            cfg.lodTargetRatio   = 0.5f;
            cfg.lodTargetError   = 0.05f;
            cfg.lodDistanceScale = 4.0f;
            cfg.optimize         = true;

            AssetBuildRequest req;
            req.file             = srcFs->OpenFile(rigFile);
            req.assetInfo        = rigInfo;
            req.target           = bundle;
            req.resolvedSettings = Any(cfg);

            AuroraSkinRigBuilder builder;
            AssetBuildResult     res{};
            builder.Request(req, res);
            ASSERT_EQ(res.retCode, AssetBuildRetCode::SUCCESS) << rigFile << ": " << res.error;

            const auto loaded = manager->LoadAsset<Mesh>(rigInfo->uuid, AssetLoadPolicy::ProductsOnly);
            ASSERT_NE(loaded, nullptr) << rigFile;
            loaded->BlockUntilLoaded();
            ASSERT_TRUE(loaded->IsLoaded()) << rigFile;
            ASSERT_FALSE(loaded->Data().materials.empty()) << rigFile;
            for (const auto &slot : loaded->Data().materials) {
                EXPECT_TRUE(static_cast<bool>(slot)) << rigFile;
                EXPECT_EQ(slot, defaultMatId) << rigFile;
            }
            VerifyExtraLodIndexBulk(loaded);
        }
    }
}

TEST_F(AuroraCookHardeningFixture, SkinRigBuilderResolvesMountedEngineDefaultMaterialAndPreservesLods)
{
    const TempCookDir dir("sky_skinrig_engine_mat_");
    const std::string bundle = "skinrig_engine_mat_bundle";

    {
        WriteTextFile(dir.engineDir / "assets" / scene_assets::UNLIT, R"({"techniques":[]})");
        const std::string skymeshEmptyUuid = MakeDenseProceduralCharacterJson(R"([{ "name": "default", "assetUuid": "" }])");
        WriteTextFile(dir.sourceDir / "empty_uuid.skymesh", skymeshEmptyUuid);

        const SkeletonData skelData = BuildHumanoidSkeletonPreset(1.75f, true);
        std::string        skelJson;
        ASSERT_TRUE(WriteSkeletonSource(skelData, skelJson));
        WriteTextFile(dir.sourceDir / "hero.skeleton", skelJson);

        const NativeFileSystemPtr engFs  = new NativeFileSystem(FilePath(dir.engineDir));
        const NativeFileSystemPtr srcFs  = new NativeFileSystem(FilePath(dir.sourceDir));
        const NativeFileSystemPtr prodFs = NativeFileSystem::Create(FilePath(dir.productDir));

        auto *catalog = AssetDataBase::Get();
        catalog->SetEngineFs(engFs);
        catalog->SetWorkSpaceFs(srcFs);
        auto *manager = AssetManager::Get();
        manager->SetSourceCatalog(catalog);
        manager->MountOrReplaceProductBundle(prodFs, bundle);

        const auto unlitInfo = catalog->RegisterAsset("engine", scene_assets::UNLIT, false);
        ASSERT_NE(unlitInfo, nullptr);
        ASSERT_TRUE(static_cast<bool>(unlitInfo->uuid));

        const auto unlitMat = std::static_pointer_cast<Asset<Material>>(
            manager->CreateBuildAsset(unlitInfo->uuid, Name("AuroraMaterial")));
        ASSERT_NE(unlitMat, nullptr);
        ASSERT_TRUE(manager->SaveAsset(unlitMat, bundle));

        const auto meshInfo = catalog->RegisterAsset("empty_uuid.skymesh", false);
        const auto skelInfo = catalog->RegisterAsset("hero.skeleton", false);
        ASSERT_NE(meshInfo, nullptr);
        ASSERT_NE(skelInfo, nullptr);

        SkinRigRecipeData recipe;
        recipe.sourceMesh = meshInfo->uuid;
        recipe.skeleton   = skelInfo->uuid;
        recipe.solverMode = "bone_capsule";
        std::string rigJson;
        ASSERT_TRUE(WriteSkinRigRecipe(recipe, rigJson));
        WriteTextFile(dir.sourceDir / "rig_engine_fallback.skinrig", rigJson);

        const auto rigInfo = catalog->RegisterAsset("rig_engine_fallback.skinrig", false);
        ASSERT_NE(rigInfo, nullptr);

        MeshBuildConfig cfg;
        cfg.defaultMaterial  = Uuid{};
        cfg.lodLevels        = 3;
        cfg.lodTargetRatio   = 0.5f;
        cfg.lodTargetError   = 0.05f;
        cfg.lodDistanceScale = 4.0f;
        cfg.optimize         = true;

        AssetBuildRequest req;
        req.file             = srcFs->OpenFile("rig_engine_fallback.skinrig");
        req.assetInfo        = rigInfo;
        req.target           = bundle;
        req.resolvedSettings = Any(cfg);

        AuroraSkinRigBuilder builder;
        AssetBuildResult     res{};
        builder.Request(req, res);
        ASSERT_EQ(res.retCode, AssetBuildRetCode::SUCCESS) << res.error;

        const auto loaded = manager->LoadAsset<Mesh>(rigInfo->uuid, AssetLoadPolicy::ProductsOnly);
        ASSERT_NE(loaded, nullptr);
        loaded->BlockUntilLoaded();
        ASSERT_TRUE(loaded->IsLoaded());
        ASSERT_FALSE(loaded->Data().materials.empty());
        for (const auto &slot : loaded->Data().materials) {
            EXPECT_TRUE(static_cast<bool>(slot));
            EXPECT_EQ(slot, unlitInfo->uuid);
        }
        VerifyExtraLodIndexBulk(loaded);
    }
}

TEST_F(AuroraCookHardeningFixture, SkinRigBuilderAndMaterialSlotBindingRejectOver8192MaterialSlots)
{
    const TempCookDir dir("sky_skinrig_slot_limit_");
    const std::string bundle = "skinrig_slot_limit_bundle";

    // Direct BindMeshMaterials boundary: 8193 slots must fail closed without mutating existing materials.
    {
        Asset<Mesh> asset;
        const Uuid  sentinel = Uuid::Create();
        asset.Data().subMeshes.push_back(MeshSubMeshData{0, 3, 0});
        asset.Data().materials = {sentinel};
        const std::vector<Uuid> oversized(8193u, sentinel);
        EXPECT_FALSE(static_cast<bool>(BindMeshMaterials(asset, oversized)));
        EXPECT_EQ(asset.Data().materials, std::vector<Uuid>{sentinel});
    }

    // End-to-end SkinRig cook with 8193 declared material slots must fail closed.
    {
        const Uuid  defaultMatId = Uuid::Create();
        std::string materialsJson = "[";
        for (uint32_t i = 0; i < 8193u; ++i) {
            if (i > 0u) {
                materialsJson += ",";
            }
            const std::string slotName = (i == 0u) ? "default" : ("mat_" + std::to_string(i));
            materialsJson += R"({"name":")" + slotName + R"(","assetUuid":")" + defaultMatId.ToString() + R"("})";
        }
        materialsJson += "]";

        const std::string skymeshJson = MakeDenseProceduralCharacterJson(materialsJson);
        WriteTextFile(dir.sourceDir / "too_many_mats.skymesh", skymeshJson);

        const SkeletonData skelData = BuildHumanoidSkeletonPreset(1.75f, true);
        std::string        skelJson;
        ASSERT_TRUE(WriteSkeletonSource(skelData, skelJson));
        WriteTextFile(dir.sourceDir / "hero.skeleton", skelJson);

        const NativeFileSystemPtr srcFs  = new NativeFileSystem(FilePath(dir.sourceDir));
        const NativeFileSystemPtr prodFs = NativeFileSystem::Create(FilePath(dir.productDir));

        auto *catalog = AssetDataBase::Get();
        catalog->SetWorkSpaceFs(srcFs);
        auto *manager = AssetManager::Get();
        manager->SetSourceCatalog(catalog);
        manager->MountOrReplaceProductBundle(prodFs, bundle);

        const auto meshInfo = catalog->RegisterAsset("too_many_mats.skymesh", false);
        const auto skelInfo = catalog->RegisterAsset("hero.skeleton", false);
        ASSERT_NE(meshInfo, nullptr);
        ASSERT_NE(skelInfo, nullptr);

        SkinRigRecipeData recipe;
        recipe.sourceMesh = meshInfo->uuid;
        recipe.skeleton   = skelInfo->uuid;
        recipe.solverMode = "bone_capsule";
        std::string rigJson;
        ASSERT_TRUE(WriteSkinRigRecipe(recipe, rigJson));
        WriteTextFile(dir.sourceDir / "rig_too_many.skinrig", rigJson);

        const auto rigInfo = catalog->RegisterAsset("rig_too_many.skinrig", false);
        ASSERT_NE(rigInfo, nullptr);

        MeshBuildConfig cfg;
        cfg.defaultMaterial = defaultMatId;
        cfg.lodLevels       = 1;

        AssetBuildRequest req;
        req.file             = srcFs->OpenFile("rig_too_many.skinrig");
        req.assetInfo        = rigInfo;
        req.target           = bundle;
        req.resolvedSettings = Any(cfg);

        AuroraSkinRigBuilder builder;
        AssetBuildResult     res{};
        builder.Request(req, res);

        EXPECT_EQ(res.retCode, AssetBuildRetCode::FAILED);
        EXPECT_FALSE(res.error.empty());
        EXPECT_FALSE(manager->HasProduct(rigInfo->uuid, bundle));
    }
}
