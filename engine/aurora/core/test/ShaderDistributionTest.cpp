//
// Created on 2026/10/22.
//

#include <aurora/shader/ShaderFileSystem.h>
#include <aurora/shader/ShaderResolver.h>
#include <aurora/shader/ShaderUsage.h>
#include <cstdlib>
#include <filesystem>
#include <gtest/gtest.h>
#include <map>
#include <set>

using namespace sky;
using namespace sky::aurora;

TEST(ShaderDistribution, RelocatedProductsResolveWithoutSourcesOrCompiler)
{
    const char      *packageRoot = std::getenv("SKY_SHADER_PACKAGE_ROOT");
    const char      *reqEnv      = std::getenv("SKY_SHADER_PACKAGE_REQUIREMENTS");
    NativeFileSystem products{FilePath(packageRoot ? packageRoot : SHADER_TEST_PACKAGE_ROOT)};
    std::vector<ShaderUsageEntry> requirements;
    if (reqEnv != nullptr && *reqEnv != '\0') {
        const std::filesystem::path reqPath(reqEnv);
        NativeFileSystem            reqFs{FilePath(reqPath.parent_path())};
        if (!reqFs.FileExist(reqPath.filename().string())) {
            GTEST_SKIP() << "Run python/tests/run_shader_package_tests.py to prepare the real project cook fixture";
        }
        EXPECT_FALSE(products.FileExist("requirements.json"));
        ASSERT_TRUE(ShaderUsageCollector::Load(reqFs, reqPath.filename().string(), requirements));
    } else if (products.FileExist("requirements.json")) {
        ASSERT_TRUE(ShaderUsageCollector::Load(products, "requirements.json", requirements));
    } else {
        GTEST_SKIP() << "Run python/tests/run_shader_package_tests.py to prepare the real project cook fixture";
    }
    ASSERT_EQ(ShaderCompilerFactory::Get().GetCompiler(), nullptr);
    ASSERT_GE(requirements.size(), 11u);
    ShaderFileSystem                          emptySources;
    ShaderResolver                            resolver(&products, nullptr, emptySources, 0, 0, ShaderResolveMode::PRODUCTS);
    std::set<std::string>                     owners;
    std::set<uint32_t>                        targets;
    std::map<uint32_t, std::set<std::string>> temporalEntries;
    std::map<uint32_t, std::set<uint32_t>>    motionVariants;
    for (const auto &entry : requirements) {
        SCOPED_TRACE(entry.relativePath + ":" + entry.entry);
        ShaderResolver::Request request;
        request.relativePath = entry.relativePath;
        request.entry        = entry.entry;
        request.stage        = static_cast<ShaderStageFlagBit>(entry.stage);
        request.target       = entry.target;
        request.variantHash  = entry.variantHash;
        request.variant      = entry.variant.entries.empty() ? nullptr : &entry.variant;
        request.environment  = entry.environment;
        ShaderCompileResult result;
        ShaderCompileTask   task;
        std::string         error, source;
        EXPECT_FALSE(emptySources.ReadFile(entry.relativePath, source));
        ASSERT_EQ(resolver.PrepareShader(request, result, task, &error), ShaderResolveStatus::Ready) << error;
        EXPECT_FALSE(result.data.empty());
        owners.insert(entry.relativePath.substr(0, entry.relativePath.find('/')));
        targets.insert(entry.target);
        if (entry.relativePath == "aurora/materials/Motion.slang")
            for (const auto &variant : entry.variant.entries)
                if (variant.key == Name("SKINNED"))
                    motionVariants[entry.target].insert(variant.value);
        if (entry.relativePath == "aurora/pipeline/Tsaa.slang" || entry.relativePath == "aurora/materials/Motion.slang")
            temporalEntries[entry.target].insert(entry.relativePath + ":" + entry.entry);
    }
    EXPECT_TRUE(owners.contains("aurora"));
    EXPECT_TRUE(owners.contains("first"));
    EXPECT_TRUE(owners.contains("second"));
    for (const auto target : targets) {
        EXPECT_EQ(motionVariants[target], (std::set<uint32_t>{0, 1}));
        for (const char *entry : {"VSMain", "FSResolve", "FSSharpen", "FSDebug", "FSStatistics"})
            EXPECT_TRUE(temporalEntries[target].contains(std::string("aurora/pipeline/Tsaa.slang:") + entry));
        for (const char *entry : {"VSMain", "FSMain"})
            EXPECT_TRUE(temporalEntries[target].contains(std::string("aurora/materials/Motion.slang:") + entry));
        EXPECT_TRUE(products.FileExist(std::string(ShaderTargetDirName(target)) + "/index.bin"));
    }
}
