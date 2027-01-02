//
// Blind TDD tests for WaterSurface.slang.json PIPELINE variant domain alignment,
// pipeline_variants.json schema merging, and standalone PRODUCTS cook/resolution parity.
//

#include <aurora/rhi/ShaderArtifact.h>
#include <aurora/shader/GlobalVariantLayout.h>
#include <aurora/shader/ShaderCacheService.h>
#include <aurora/shader/ShaderCacheStore.h>
#include <aurora/shader/ShaderCompanion.h>
#include <aurora/shader/ShaderCompilerSlang.h>
#include <aurora/shader/ShaderDistribution.h>
#include <aurora/shader/ShaderFileSystem.h>
#include <aurora/shader/ShaderHash.h>
#include <aurora/shader/ShaderResolver.h>
#include <aurora/shader/ShaderTechnique.h>
#include <aurora/shader/ShaderUsage.h>
#include <core/file/FileSystem.h>
#include <core/util/Uuid.h>

#include <gtest/gtest.h>

#include <cstdint>
#include <filesystem>
#include <limits>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

using namespace sky;
using namespace sky::aurora;

namespace {

    struct ScopedTempProductsDir {
        std::filesystem::path path;
        FileSystemPtr         fs;

        explicit ScopedTempProductsDir(std::string_view prefix)
        {
            std::error_code ec;
            path = std::filesystem::temp_directory_path(ec) / (std::string(prefix) + "-" + Uuid::Create().ToString());
            EXPECT_FALSE(ec);
            std::filesystem::create_directories(ToNativeFsPath(path), ec);
            EXPECT_FALSE(ec);
            fs = new NativeFileSystem(FilePath(path));
        }

        ScopedTempProductsDir(const ScopedTempProductsDir &)            = delete;
        ScopedTempProductsDir &operator=(const ScopedTempProductsDir &) = delete;

        ~ScopedTempProductsDir()
        {
            fs = nullptr;
            if (!path.empty()) {
                std::error_code ec;
                std::filesystem::remove_all(ToNativeFsPath(path), ec);
            }
        }
    };

    struct ScopedSlangCompilerAndCache {
        ShaderCompilerSlang                        compiler;
        std::shared_ptr<const ShaderCompilerLease> previousOwnedLease;
        IShaderCompiler                           *previousCompiler = nullptr;
        bool                                       previousMemCache = false;

        ScopedSlangCompilerAndCache()
            : previousOwnedLease(ShaderCompilerFactory::Get().Acquire(false))
            , previousCompiler(ShaderCompilerFactory::Get().GetCompiler())
            , previousMemCache(ShaderCacheService::Get().IsMemoryOnlyCacheEnabled())
        {
            ShaderCacheService::Get().ResetForTesting();
            ShaderCompilerFactory::Get().Register(&compiler);
        }

        ~ScopedSlangCompilerAndCache()
        {
            ShaderCompilerFactory::Get().Register(nullptr);
            if (previousOwnedLease && previousOwnedLease->compiler) {
                (void)ShaderCompilerFactory::Get().RegisterOwned(previousOwnedLease->compiler);
            } else if (previousCompiler != nullptr) {
                ShaderCompilerFactory::Get().Register(previousCompiler);
            }
            ShaderCacheService::Get().ResetForTesting();
            ShaderCacheService::Get().SetMemoryOnlyCacheEnabled(previousMemCache);
        }
    };

    std::optional<ShaderVariantValue> FindVariantValue(const std::vector<ShaderVariantValue> &values, std::string_view name)
    {
        for (const auto &v : values) {
            if (v.name == name) {
                return v;
            }
        }
        return std::nullopt;
    }

    void AppendWaterSurfaceUsage(std::vector<ShaderUsageEntry> &out,
                                 ShaderTarget                   target,
                                 const ShaderTargetEnvironment &env,
                                 uint32_t                       tileLocalRead,
                                 uint32_t                       debugView)
    {
        const std::vector<std::pair<std::string, ShaderStageFlagBit>> entries = {
            {"VSMain", ShaderStageFlagBit::VS},
            {"VSReactive", ShaderStageFlagBit::VS},
            {"FSMain", ShaderStageFlagBit::FS},
            {"FSReactive", ShaderStageFlagBit::FS},
        };
        for (const auto &[entryName, stage] : entries) {
            ShaderUsageEntry item;
            item.relativePath    = "water/WaterSurface.slang";
            item.entry           = entryName;
            item.stage           = static_cast<uint32_t>(stage);
            item.target          = static_cast<uint32_t>(target);
            item.environment     = env;
            item.variant.entries = {
                {Name("AURORA_TILE_LOCAL_READ"), tileLocalRead, ShaderVariantType::BOOL},
                {Name("WATER_DEBUG_VIEW"), debugView, ShaderVariantType::BOOL},
            };
            out.push_back(std::move(item));
        }
    }

} // namespace

TEST(WaterVariantDomainBlindTest, WaterSurfaceCompanionDeclaresTileLocalReadAsPipelineAndMergesWithPipelineVariants)
{
    NativeFileSystem bundle{FilePath(WATER_TEST_BUNDLE)};
    const auto       loaded = LoadShaderResources(bundle, API::VULKAN, ShaderResourceMode::DEVELOPMENT);
    ASSERT_TRUE(std::holds_alternative<ShaderResources>(loaded)) << std::get<std::string>(loaded);
    const auto &sources = std::get<ShaderResources>(loaded).sources;
    ASSERT_NE(sources, nullptr);

    ShaderCompanion waterCompanion;
    std::string     error;
    ASSERT_TRUE(LoadShaderCompanion(*sources, "water/WaterSurface.slang", waterCompanion, &error)) << error;
    ASSERT_TRUE(waterCompanion.schema.Validate(&error)) << error;

    // Verify all 4 WaterSurface entry points are declared in the companion.
    const std::set<std::string> entrySet(waterCompanion.entryPoints.begin(), waterCompanion.entryPoints.end());
    EXPECT_TRUE(entrySet.contains("VSMain"));
    EXPECT_TRUE(entrySet.contains("VSReactive"));
    EXPECT_TRUE(entrySet.contains("FSMain"));
    EXPECT_TRUE(entrySet.contains("FSReactive"));

    // AURORA_TILE_LOCAL_READ must be in PIPELINE domain; WATER_DEBUG_VIEW must remain in SHADER domain.
    const auto *tileEntry = waterCompanion.schema.FindEntry(Name("AURORA_TILE_LOCAL_READ"));
    ASSERT_NE(tileEntry, nullptr);
    EXPECT_EQ(tileEntry->domain, ShaderVariantDomain::PIPELINE);
    EXPECT_EQ(tileEntry->type, ShaderVariantType::BOOL);
    EXPECT_EQ(tileEntry->bitWidth, 1u);
    EXPECT_EQ(tileEntry->defaultValue, 0u);

    const auto *debugEntry = waterCompanion.schema.FindEntry(Name("WATER_DEBUG_VIEW"));
    ASSERT_NE(debugEntry, nullptr);
    EXPECT_EQ(debugEntry->domain, ShaderVariantDomain::SHADER);
    EXPECT_EQ(debugEntry->type, ShaderVariantType::BOOL);
    EXPECT_EQ(debugEntry->bitWidth, 1u);
    EXPECT_EQ(debugEntry->defaultValue, 0u);

    // Load global pipeline_variants.json and verify conflict-free schema merging.
    GlobalVariantLayout pipelineLayout;
    ASSERT_TRUE(pipelineLayout.Load(*sources, "aurora/config/pipeline_variants.json", &error)) << error;
    ASSERT_NE(pipelineLayout.Find(Name("AURORA_TILE_LOCAL_READ")), nullptr);
    ASSERT_NE(pipelineLayout.Find(Name("AURORA_TILE_DEPTH_LOCAL_READ")), nullptr);

    const ShaderVariantSchema merged = MergeVariantSchemas(waterCompanion.schema, &pipelineLayout.schema);
    ASSERT_NE(merged.totalBits, std::numeric_limits<uint32_t>::max());
    ASSERT_TRUE(merged.Validate(&error)) << error;

    const auto *mergedTile  = merged.FindEntry(Name("AURORA_TILE_LOCAL_READ"));
    const auto *mergedDepth = merged.FindEntry(Name("AURORA_TILE_DEPTH_LOCAL_READ"));
    const auto *mergedDebug = merged.FindEntry(Name("WATER_DEBUG_VIEW"));
    ASSERT_NE(mergedTile, nullptr);
    ASSERT_NE(mergedDepth, nullptr);
    ASSERT_NE(mergedDebug, nullptr);
    EXPECT_EQ(mergedTile->domain, ShaderVariantDomain::PIPELINE);
    EXPECT_EQ(mergedTile->type, ShaderVariantType::BOOL);
    EXPECT_EQ(mergedDepth->domain, ShaderVariantDomain::PIPELINE);
    EXPECT_EQ(mergedDepth->type, ShaderVariantType::BOOL);
    EXPECT_EQ(mergedDebug->domain, ShaderVariantDomain::SHADER);
    EXPECT_EQ(mergedDebug->type, ShaderVariantType::BOOL);

    // Merging again with the same pipeline schema must be idempotent.
    const ShaderVariantSchema mergedTwice = MergeVariantSchemas(merged, &pipelineLayout.schema);
    ASSERT_NE(mergedTwice.totalBits, std::numeric_limits<uint32_t>::max());
    ASSERT_TRUE(mergedTwice.Validate(&error)) << error;
    EXPECT_EQ(HashSchema(mergedTwice), HashSchema(merged));
}

TEST(WaterVariantDomainBlindTest, WaterSurfaceStandaloneCookAndProductsResolutionParity)
{
    ScopedSlangCompilerAndCache compilerScope;
    ScopedTempProductsDir       productsDir("water_variant_products");

    NativeFileSystem bundle{FilePath(WATER_TEST_BUNDLE)};
    const auto       loaded = LoadShaderResources(bundle, API::VULKAN, ShaderResourceMode::DEVELOPMENT);
    ASSERT_TRUE(std::holds_alternative<ShaderResources>(loaded)) << std::get<std::string>(loaded);
    const auto &sources = std::get<ShaderResources>(loaded).sources;
    ASSERT_NE(sources, nullptr);

    GlobalVariantLayout pipelineLayout;
    std::string         error;
    ASSERT_TRUE(pipelineLayout.Load(*sources, "aurora/config/pipeline_variants.json", &error)) << error;

    ShaderCompanion waterCompanion;
    ASSERT_TRUE(LoadShaderCompanion(*sources, "water/WaterSurface.slang", waterCompanion, &error)) << error;
    const ShaderVariantSchema mergedSchema     = MergeVariantSchemas(waterCompanion.schema, &pipelineLayout.schema);
    ASSERT_NE(mergedSchema.totalBits, std::numeric_limits<uint32_t>::max());
    ASSERT_TRUE(mergedSchema.Validate(&error)) << error;
    const uint64_t expectedSchemaFp = HashSchema(mergedSchema);

    ShaderDistributionManifest manifest;
    manifest.formatVersion = SHADER_DISTRIBUTION_FORMAT_VERSION;
    manifest.platform      = CurrentShaderPlatform();

    std::vector<ShaderUsageEntry> usage;

    // SPIR-V cooks all 4 combinations of (AURORA_TILE_LOCAL_READ x WATER_DEBUG_VIEW).
    const ShaderTargetEnvironment spirvEnv  = DefaultShaderEnvironment(ShaderTarget::SPIRV, manifest.platform);
    const std::string             spirvName = ShaderTargetDirName(static_cast<uint32_t>(ShaderTarget::SPIRV));
    manifest.targets.push_back(spirvName);
    manifest.environments[spirvName] = spirvEnv;
    for (const uint32_t tileLocalRead : {0u, 1u}) {
        for (const uint32_t debugView : {0u, 1u}) {
            AppendWaterSurfaceUsage(usage, ShaderTarget::SPIRV, spirvEnv, tileLocalRead, debugView);
        }
    }

#if defined(_WIN32)
    // DXIL cooks only AURORA_TILE_LOCAL_READ=0 combinations (SubpassInput is unsupported on DXIL).
    const ShaderTargetEnvironment dxilEnv  = DefaultShaderEnvironment(ShaderTarget::DXIL, manifest.platform);
    const std::string             dxilName = ShaderTargetDirName(static_cast<uint32_t>(ShaderTarget::DXIL));
    manifest.targets.push_back(dxilName);
    manifest.environments[dxilName] = dxilEnv;
    for (const uint32_t debugView : {0u, 1u}) {
        AppendWaterSurfaceUsage(usage, ShaderTarget::DXIL, dxilEnv, 0u, debugView);
    }
#endif

    ShaderResolver devResolver(nullptr, productsDir.fs.Get(), *sources, 0, 0);
    ASSERT_TRUE(BuildUsageCache(devResolver, usage, &error, &pipelineLayout.schema)) << error;

    const std::string manifestJson = SerializeShaderDistributionJson(manifest);
    ASSERT_TRUE(WriteFileAtomic(*productsDir.fs, "distribution.json", {manifestJson.begin(), manifestJson.end()}));

    // Unregister compiler and clear RAM caches to guarantee pure PRODUCTS-mode disk resolution.
    ShaderCompilerFactory::Get().Register(nullptr);
    ShaderCacheService::Get().ClearMemoryCache();

    ShaderResources productsRes;
    productsRes.mode     = ShaderResourceMode::PRODUCTS;
    productsRes.sources  = std::make_shared<ShaderFileSystem>();
    productsRes.products = productsDir.fs;

    const std::vector<std::pair<std::string, std::string>> techniques = {
        {"VSMain", "FSMain"},
        {"VSReactive", "FSReactive"},
    };

    const auto verifyProductsCombo = [&](API backend, const std::string &vsEntry, const std::string &fsEntry, uint32_t tileLocalRead,
                                         uint32_t debugView) {
        SCOPED_TRACE(vsEntry + "/" + fsEntry + " tile=" + std::to_string(tileLocalRead) + " debug=" + std::to_string(debugView));
        ShaderTechnique tech;
        tech.vertex          = {"water/WaterSurface.slang", vsEntry};
        tech.fragment        = {"water/WaterSurface.slang", fsEntry};
        tech.variant.entries = {
            {Name("AURORA_TILE_LOCAL_READ"), tileLocalRead, ShaderVariantType::BOOL},
            {Name("WATER_DEBUG_VIEW"), debugView, ShaderVariantType::BOOL},
        };

        const auto compiled = CompileShaderTechnique(productsRes, backend, tech, nullptr);
        ASSERT_TRUE(std::holds_alternative<RenderTechniqueData>(compiled))
            << (std::holds_alternative<RendererError>(compiled) ? std::get<RendererError>(compiled).message : "");
        const auto &prog = std::get<RenderTechniqueData>(compiled);
        ASSERT_NE(prog.vertex, nullptr);
        ASSERT_NE(prog.fragment, nullptr);
        EXPECT_FALSE(prog.vertex->data.empty());
        EXPECT_FALSE(prog.fragment->data.empty());
        EXPECT_NE(prog.vertex->artifactId, 0u);
        EXPECT_NE(prog.fragment->artifactId, 0u);
        EXPECT_EQ(prog.vertex->identity.schemaFp, expectedSchemaFp);
        EXPECT_EQ(prog.fragment->identity.schemaFp, expectedSchemaFp);

        const auto selTile  = FindVariantValue(prog.selection, "AURORA_TILE_LOCAL_READ");
        const auto selDepth = FindVariantValue(prog.selection, "AURORA_TILE_DEPTH_LOCAL_READ");
        const auto selDebug = FindVariantValue(prog.selection, "WATER_DEBUG_VIEW");
        ASSERT_TRUE(selTile.has_value());
        ASSERT_TRUE(selDepth.has_value());
        ASSERT_TRUE(selDebug.has_value());
        EXPECT_EQ(selTile->value, tileLocalRead);
        EXPECT_EQ(selDepth->value, 0u);
        EXPECT_EQ(selDebug->value, debugView);
    };

    // Verify all 4 SPIR-V variants across both main and reactive techniques.
    for (const auto &[vsEntry, fsEntry] : techniques) {
        for (const uint32_t tileLocalRead : {0u, 1u}) {
            for (const uint32_t debugView : {0u, 1u}) {
                verifyProductsCombo(API::VULKAN, vsEntry, fsEntry, tileLocalRead, debugView);
            }
        }
    }

    // Empty technique.variant must default all keys cleanly to false and hit the cooked SPIR-V {0, 0} artifact.
    {
        ShaderTechnique defaultTech{.vertex = {"water/WaterSurface.slang", "VSMain"}, .fragment = {"water/WaterSurface.slang", "FSMain"}};
        const auto      compiled = CompileShaderTechnique(productsRes, API::VULKAN, defaultTech, nullptr);
        ASSERT_TRUE(std::holds_alternative<RenderTechniqueData>(compiled))
            << (std::holds_alternative<RendererError>(compiled) ? std::get<RendererError>(compiled).message : "");
        EXPECT_NE(std::get<RenderTechniqueData>(compiled).vertex, nullptr);
        EXPECT_NE(std::get<RenderTechniqueData>(compiled).fragment, nullptr);
    }

#if defined(_WIN32)
    // Verify valid DXIL variants (AURORA_TILE_LOCAL_READ=0) resolve cleanly across both techniques.
    for (const auto &[vsEntry, fsEntry] : techniques) {
        for (const uint32_t debugView : {0u, 1u}) {
            verifyProductsCombo(API::DX12, vsEntry, fsEntry, 0u, debugView);
        }
    }

    // Unpublished DXIL AURORA_TILE_LOCAL_READ=1 must fail cleanly in PRODUCTS mode.
    {
        ShaderTechnique forbiddenDxil{.vertex = {"water/WaterSurface.slang", "VSMain"}, .fragment = {"water/WaterSurface.slang", "FSMain"}};
        forbiddenDxil.variant.entries = {
            {Name("AURORA_TILE_LOCAL_READ"), 1u, ShaderVariantType::BOOL},
            {Name("WATER_DEBUG_VIEW"), 0u, ShaderVariantType::BOOL},
        };
        const auto res = CompileShaderTechnique(productsRes, API::DX12, forbiddenDxil, nullptr);
        EXPECT_TRUE(std::holds_alternative<RendererError>(res));
    }
#endif
}
