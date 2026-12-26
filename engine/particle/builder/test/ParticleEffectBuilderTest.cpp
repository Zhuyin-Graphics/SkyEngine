#include <filesystem>
#include <string_view>
#include <framework/asset/AssetBuilderManager.h>
#include <framework/asset/AssetDataBase.h>
#include <framework/asset/AssetManager.h>
#include <framework/asset/AssetProduct.h>
#include <gtest/gtest.h>
#include <particle/assets/ParticleEffectAsset.h>
#include <particle/builder/ParticleEffectBuilder.h>

using namespace sky;
using namespace sky::particle;

TEST(ParticleEffectBuilder, PublishesProductTracksDependenciesAndRejectsInvalidSources)
{
    RegisterParticleBuilder();
    std::error_code error;
    const auto      root = std::filesystem::temp_directory_path(error) / ("sky-particle-builder-" + Uuid::Create().ToString());
    ASSERT_FALSE(error);
    {
        NativeFileSystemPtr sourceFs = NativeFileSystem::Create(FilePath(root / "assets"));
        NativeFileSystemPtr products = NativeFileSystem::Create(FilePath(root / "products"));
        auto               *catalog  = AssetDataBase::Get();
        catalog->SetWorkSpaceFs(sourceFs);
        auto *manager = AssetManager::Get();
        manager->SetSourceCatalog(catalog);
        manager->AddAssetProductBundle(new AssetProductBundle(products, "particle-tests"));
        const auto file  = sourceFs->CreateOrOpenFile("spark.particle");
        const auto write = [&](std::string_view text) {
            const auto stream = file->WriteAsArchive();
            ASSERT_TRUE(stream->SaveRaw(text.data(), text.size()));
            stream->Flush();
        };

        write(R"({
            "schemaVersion": 1,
            "emitters": [{
                "name": "sparks",
                "simTarget": "CPU",
                "capacity": 32,
                "emitterUpdate": [
                    {"type": "SpawnRateOp", "params": {"rate": 8.0}}
                ],
                "particleSpawn": [
                    {"type": "InitAttributesOp", "params": {"lifetime": 1.2}}
                ],
                "renderers": [
                    {"type": "SpriteRendererConfig", "params": {"blend": "ALPHA", "texture": "00000000-0000-0000-0000-000000000002"}}
                ]
            }]
        })");
        const auto info = catalog->RegisterAsset("spark.particle", false);
        ASSERT_NE(info, nullptr);
        AssetBuilderManager::Get()->RequestCook(info->uuid, "particle-tests");
        AssetExecutor::Get()->WaitForAll();
        const auto productFile = products->OpenFile(ProductFilePath(info->uuid));
        ASSERT_NE(productFile, nullptr);
        std::vector<uint8_t> first;
        ASSERT_TRUE(productFile->ReadBin(first));
        EXPECT_FALSE(first.empty());

        // Recook with updated capacity produces a distinct binary product.
        write(R"({
            "schemaVersion": 1,
            "emitters": [{
                "name": "sparks",
                "simTarget": "GPU",
                "capacity": 128,
                "emitterUpdate": [
                    {"type": "SpawnRateOp", "params": {"rate": 24.0}}
                ],
                "particleSpawn": [
                    {"type": "InitAttributesOp", "params": {"lifetime": 2.0}}
                ],
                "renderers": [
                    {"type": "SpriteRendererConfig", "params": {"blend": "ADDITIVE"}}
                ]
            }]
        })");
        AssetBuilderManager::Get()->RequestCook(info->uuid, "particle-tests");
        AssetExecutor::Get()->WaitForAll();
        const auto changed = products->OpenFile(ProductFilePath(info->uuid));
        ASSERT_NE(changed, nullptr);
        std::vector<uint8_t> recooked;
        ASSERT_TRUE(changed->ReadBin(recooked));
        EXPECT_NE(recooked, first);

        // Invalid source (empty emitters) must not overwrite last valid cooked product.
        write(R"({"schemaVersion": 2, "emitters": []})");
        AssetBuilderManager::Get()->RequestCook(info->uuid, "particle-tests");
        AssetExecutor::Get()->WaitForAll();
        const auto failed = products->OpenFile(ProductFilePath(info->uuid));
        ASSERT_NE(failed, nullptr);
        std::vector<uint8_t> retained;
        ASSERT_TRUE(failed->ReadBin(retained));
        EXPECT_EQ(retained, recooked);

        EXPECT_TRUE(manager->ResetRuntimeState());
        catalog->Reset();
        manager->SetSourceCatalog(nullptr);
        AssetExecutor::Get()->WaitForAll();
    }
    std::filesystem::remove_all(root, error);
}

TEST(ParticleEffectBuilder, ResolvesReferencedCurveAssetsTracksDependenciesAndRejectsChannelMismatch)
{
    RegisterParticleBuilder();
    std::error_code error;
    const auto      root = std::filesystem::temp_directory_path(error) / ("sky-particle-curve-builder-" + Uuid::Create().ToString());
    ASSERT_FALSE(error);
    {
        NativeFileSystemPtr sourceFs = NativeFileSystem::Create(FilePath(root / "assets"));
        NativeFileSystemPtr products = NativeFileSystem::Create(FilePath(root / "products"));
        auto               *catalog  = AssetDataBase::Get();
        catalog->SetWorkSpaceFs(sourceFs);
        auto *manager = AssetManager::Get();
        manager->SetSourceCatalog(catalog);
        manager->AddAssetProductBundle(new AssetProductBundle(products, "particle-curve-tests"));

        const auto writeFile = [&](const std::string &path, std::string_view text) {
            const auto file   = sourceFs->CreateOrOpenFile(path);
            ASSERT_NE(file, nullptr);
            const auto stream = file->WriteAsArchive();
            ASSERT_TRUE(stream->SaveRaw(text.data(), text.size()));
            stream->Flush();
        };

        // 1-channel cubic ease-out curve asset: at t=0.5 with m0=3, m1=0 -> 0.875.
        writeFile("size_ease.curve", R"({
            "version": 1,
            "channels": 1,
            "interpolation": "cubic",
            "preWrap": "clamp",
            "postWrap": "clamp",
            "keys": [
                {"time": 0.0, "value": [0.0], "tangentIn": [0.0], "tangentOut": [3.0]},
                {"time": 1.0, "value": [1.0], "tangentIn": [0.0], "tangentOut": [0.0]}
            ]
        })");
        const auto curveInfo = catalog->RegisterAsset("size_ease.curve", false);
        ASSERT_NE(curveInfo, nullptr);

        const std::string particleJson = std::string(R"({
            "schemaVersion": 1,
            "emitters": [{
                "name": "curve_driven",
                "simTarget": "CPU",
                "capacity": 32,
                "emitterUpdate": [{"type": "SpawnRateOp", "params": {"rate": 10.0}}],
                "particleSpawn": [{"type": "InitAttributesOp", "params": {"lifetime": 1.0}}],
                "solverUpdate": [
                    {"type": "SolveForcesOp", "params": {}},
                    {"type": "SizeOverLifeOp", "params": {"mode": "OVERRIDE", "curveAsset": ")") +
                                         curveInfo->uuid.ToString() + R"("}}
                ],
                "renderers": [{"type": "SpriteRendererConfig", "params": {"blend": "ALPHA"}}]
            }]
        })";
        writeFile("curve_driven.particle", particleJson);
        const auto partInfo = catalog->RegisterAsset("curve_driven.particle", false);
        ASSERT_NE(partInfo, nullptr);

        AssetBuilderManager::Get()->RequestCook(partInfo->uuid, "particle-curve-tests");
        AssetExecutor::Get()->WaitForAll();

        auto cooked = manager->LoadAsset<ParticleEffectAsset>(partInfo->uuid, AssetLoadPolicy::ProductsOnly);
        ASSERT_NE(cooked, nullptr);
        AssetExecutor::Get()->WaitForAll();
        ASSERT_TRUE(cooked->IsLoaded());
        ASSERT_TRUE(cooked->Data().valid);
        ASSERT_EQ(cooked->Data().system.emitters.size(), 1u);
        EXPECT_NEAR(cooked->Data().system.emitters[0].lutAtlas.SampleChannel(0u, 0u, 0.5f), 0.875f, 0.02f);

        // Curves are baked into LUTs at cook time: declared as build-only upstreamSources, never runtime product deps.
        const auto deps = cooked->GetDependencies();
        EXPECT_EQ(std::find(deps.begin(), deps.end(), curveInfo->uuid), deps.end());

        auto              *builder = AssetBuilderManager::Get()->QueryBuilder(".particle");
        ASSERT_NE(builder, nullptr);
        BuildInputManifest manifest;
        SourceReadView     view{sourceFs, FilePath("curve_driven.particle"), "workspace", partInfo->uuid, catalog};
        ASSERT_TRUE(builder->GatherBuildInputs(view, manifest));
        EXPECT_NE(std::find(manifest.upstreamSources.begin(), manifest.upstreamSources.end(), curveInfo->uuid), manifest.upstreamSources.end());
        EXPECT_TRUE(manifest.upstreamProducts.empty());

        // Assigning a 1-channel curve to 4-channel ColorOverLifeOp must fail cook cleanly.
        const std::string badParticle = std::string(R"({
            "schemaVersion": 1,
            "emitters": [{
                "name": "bad_curve_ch",
                "simTarget": "CPU",
                "capacity": 16,
                "emitterUpdate": [{"type": "SpawnRateOp", "params": {"rate": 5.0}}],
                "particleSpawn": [{"type": "InitAttributesOp", "params": {"lifetime": 1.0}}],
                "solverUpdate": [
                    {"type": "ColorOverLifeOp", "params": {"mode": "OVERRIDE", "curveAsset": ")") +
                                        curveInfo->uuid.ToString() + R"("}}
                ],
                "renderers": [{"type": "SpriteRendererConfig", "params": {"blend": "ALPHA"}}]
            }]
        })";
        writeFile("bad_curve.particle", badParticle);
        const auto badInfo = catalog->RegisterAsset("bad_curve.particle", false);
        ASSERT_NE(badInfo, nullptr);
        AssetBuilderManager::Get()->RequestCook(badInfo->uuid, "particle-curve-tests");
        AssetExecutor::Get()->WaitForAll();
        EXPECT_EQ(products->OpenFile(ProductFilePath(badInfo->uuid)), nullptr);

        EXPECT_TRUE(manager->ResetRuntimeState());
        catalog->Reset();
        manager->SetSourceCatalog(nullptr);
        AssetExecutor::Get()->WaitForAll();
    }
    std::filesystem::remove_all(root, error);
}
