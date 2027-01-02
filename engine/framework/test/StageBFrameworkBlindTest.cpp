//
// Blind specification tests for Stage B Framework contracts:
// - AssetToolCommandRegistry & PackageContributorRegistry (domain-agnostic, fail-closed, owner-checked, thread-safe)
// - ShippingHygieneGenerated.h (configs/modules.json single-source policy helpers)
// - ProjectResourceDiscovery (CollectProjectResourceConfigs, IsKnownPlatformName, FindPrimarySkyproj,
//   LoadProjectExportPreset, LoadProjectAndPreset, ResolveEffectiveTargetAndShaders)
// - ShaderSourceStager (CollectShaderSourceInventory, StageShaderSourceInventory, StageProjectShaderSources)
//

#include "CoreTestHelpers.h"

#include <core/file/FileSystem.h>
#include <core/util/Uuid.h>

#include <framework/application/ShippingHygieneGenerated.h>
#include <framework/asset/AssetToolExtensions.h>
#include <framework/project/ExportPreset.h>
#include <framework/project/ProjectDescriptor.h>
#include <framework/project/ProjectResourceDiscovery.h>
#include <framework/project/ShaderSourceStager.h>

#include <gtest/gtest.h>
#include <rapidjson/document.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <memory>
#include <set>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

using namespace sky;

namespace {

    namespace fs = std::filesystem;

    class MockAssetToolCommand final : public IAssetToolCommand {
    public:
        MockAssetToolCommand(std::string          inName,
                             std::string          inTrigger,
                             AssetToolCommandMode inMode            = AssetToolCommandMode::METADATA_ONLY,
                             bool                 inPostCookChain   = false)
            : name(std::move(inName)), trigger(std::move(inTrigger)), mode(inMode), postCookChain(inPostCookChain)
        {
        }

        std::string_view Name() const override
        {
            return name;
        }

        std::string_view TriggerToken() const override
        {
            return trigger;
        }

        AssetToolCommandMode Mode() const override
        {
            return mode;
        }

        bool SupportsPostCookChaining() const override
        {
            return postCookChain;
        }

        ProductStatus Execute(const AssetToolCommandContext &) const override
        {
            execCalls.fetch_add(1u, std::memory_order_relaxed);
            return {};
        }

        std::string                   name;
        std::string                   trigger;
        AssetToolCommandMode          mode          = AssetToolCommandMode::METADATA_ONLY;
        bool                          postCookChain = false;
        mutable std::atomic<uint32_t> execCalls{0u};
    };

    class DefaultMethodCommand final : public IAssetToolCommand {
    public:
        std::string_view Name() const override
        {
            return "default-cmd";
        }
        std::string_view TriggerToken() const override
        {
            return "--default-cmd";
        }
        AssetToolCommandMode Mode() const override
        {
            return AssetToolCommandMode::METADATA_ONLY;
        }
        ProductStatus Execute(const AssetToolCommandContext &) const override
        {
            return {};
        }
    };

    class DefaultMethodContributor final : public IPackageContributor {
    public:
        std::string_view Name() const override
        {
            return "default-contrib";
        }
    };

    class MockPackageContributor final : public IPackageContributor {
    public:
        explicit MockPackageContributor(std::string inName) : name(std::move(inName))
        {
        }

        std::string_view Name() const override
        {
            return name;
        }

        bool HandlesSourceExtension(std::string_view extension) const override
        {
            return !handledExt.empty() && extension == handledExt;
        }

        bool IsAuxiliarySourcePath(const FileSystemPtr &, std::string_view canonicalRelPath) const override
        {
            auxCalls.fetch_add(1u, std::memory_order_relaxed);
            return !auxSubstring.empty() && canonicalRelPath.find(auxSubstring) != std::string_view::npos;
        }

        bool HandlesSubsystem(std::string_view logicalPrefix) const override
        {
            return !handledPrefix.empty() && logicalPrefix == handledPrefix;
        }

        ProductStatus ValidateSubsystem(const PackageSubsystemContext &) const override
        {
            validateCalls.fetch_add(1u, std::memory_order_relaxed);
            return nextValidateStatus;
        }

        std::string                   name;
        std::string                   handledExt;
        std::string                   auxSubstring;
        std::string                   handledPrefix;
        ProductStatus                 nextValidateStatus;
        mutable std::atomic<uint32_t> auxCalls{0u};
        mutable std::atomic<uint32_t> validateCalls{0u};
    };

    // Unregisters any extension registered by a test on scope exit so singleton registries remain clean.
    struct ScopedCommandCleanup {
        std::vector<std::shared_ptr<IAssetToolCommand>> tracked;

        ~ScopedCommandCleanup()
        {
            auto *registry = AssetToolCommandRegistry::Get();
            for (const auto &cmd : tracked) {
                (void)registry->UnregisterCommand(cmd);
            }
        }
    };

    struct ScopedContributorCleanup {
        std::vector<std::shared_ptr<IPackageContributor>> tracked;

        ~ScopedContributorCleanup()
        {
            auto *registry = PackageContributorRegistry::Get();
            for (const auto &contrib : tracked) {
                (void)registry->UnregisterContributor(contrib);
            }
        }
    };

    std::string EscapeJsonString(std::string_view input)
    {
        std::string out;
        out.reserve(input.size() + 8u);
        for (char c : input) {
            switch (c) {
                case '\\':
                    out += "\\\\";
                    break;
                case '"':
                    out += "\\\"";
                    break;
                case '\n':
                    out += "\\n";
                    break;
                case '\r':
                    out += "\\r";
                    break;
                case '\t':
                    out += "\\t";
                    break;
                default:
                    out.push_back(c);
                    break;
            }
        }
        return out;
    }

    std::string JsonStringArray(const std::vector<std::string> &items)
    {
        std::string out = "[";
        for (size_t i = 0; i < items.size(); ++i) {
            if (i > 0u) {
                out += ", ";
            }
            out += "\"" + EscapeJsonString(items[i]) + "\"";
        }
        out += "]";
        return out;
    }

    fs::path WriteShaderModule(const fs::path                                      &moduleDir,
                               const std::string                                   &owner,
                               const std::vector<std::pair<std::string, std::string>> &files,
                               const std::vector<std::string>                      &dependencies   = {},
                               const std::vector<std::string>                      &includeRoots   = {},
                               const std::vector<std::pair<std::string, std::string>> &exports     = {},
                               const std::string                                   &configFileName = "plugin.json",
                               const std::vector<std::string>                      &targets        = {},
                               const std::string                                   &rootRelPath    = "assets/shaders")
    {
        const fs::path shaderRoot = moduleDir / rootRelPath;
        std::error_code ec;
        fs::create_directories(sky::ToNativeFsPath(shaderRoot), ec);
        EXPECT_FALSE(ec);

        for (const auto &[relPath, content] : files) {
            EXPECT_TRUE(sky_test::WriteTextFile(shaderRoot / relPath, content));
        }

        std::string exportsJson = "[";
        for (size_t i = 0; i < exports.size(); ++i) {
            if (i > 0u) {
                exportsJson += ", ";
            }
            exportsJson += "{\"source\": \"" + EscapeJsonString(exports[i].first) + "\", \"include\": \"" +
                           EscapeJsonString(exports[i].second) + "\"}";
        }
        exportsJson += "]";

        std::string targetsJson;
        if (!targets.empty()) {
            targetsJson = ", \"targets\": [";
            for (size_t i = 0; i < targets.size(); ++i) {
                if (i > 0u) {
                    targetsJson += ", ";
                }
                targetsJson += "{\"name\": \"" + EscapeJsonString(targets[i]) + "\", \"dependencies\": [\"Launcher\"]}";
            }
            targetsJson += "]";
        }

        const std::string json =
            "{\n"
            "  \"resources\": {\n"
            "    \"owner\": \"" + EscapeJsonString(owner) + "\",\n"
            "    \"roots\": [\n"
            "      {\n"
            "        \"kind\": \"shader\",\n"
            "        \"path\": \"" + EscapeJsonString(rootRelPath) + "\",\n"
            "        \"dependencies\": " + JsonStringArray(dependencies) + ",\n"
            "        \"includeRoots\": " + JsonStringArray(includeRoots) + ",\n"
            "        \"exports\": " + exportsJson + "\n"
            "      }\n"
            "    ]\n"
            "  }" + targetsJson + "\n"
            "}\n";

        const fs::path cfgPath = moduleDir / configFileName;
        EXPECT_TRUE(sky_test::WriteTextFile(cfgPath, json));
        return cfgPath;
    }

    std::string CanonicalPathKey(const fs::path &path)
    {
        std::error_code ec;
        const fs::path  canon = fs::weakly_canonical(path, ec);
        std::string     str   = (!ec ? canon : path).generic_string();
#if defined(_WIN32)
        std::transform(str.begin(), str.end(), str.begin(), [](unsigned char ch) {
            return static_cast<char>(ch >= 'A' && ch <= 'Z' ? ch - 'A' + 'a' : ch);
        });
#endif
        return str;
    }

    std::set<std::string> CollectConfigPathSet(const std::vector<LoadedResourceConfig> &configs)
    {
        std::set<std::string> result;
        for (const auto &entry : configs) {
            result.insert(CanonicalPathKey(entry.path));
        }
        return result;
    }

} // namespace

// ---------------------------------------------------------------------------
// 1. AssetToolCommandRegistry & PackageContributorRegistry
// ---------------------------------------------------------------------------

TEST(StageBFrameworkBlindTest, AssetToolCommandRegistryFailClosedDuplicateAndOwnerCheckedLifecycle)
{
    auto                *registry = AssetToolCommandRegistry::Get();
    ScopedCommandCleanup cleanup;

    const size_t baselineCount = registry->ListCommands().size();

    // Base default virtual method contract.
    DefaultMethodCommand defaultCmd;
    EXPECT_FALSE(defaultCmd.SupportsPostCookChaining());

    // Null, empty Name(), empty TriggerToken(), and Mode() >= END must fail closed.
    EXPECT_FALSE(registry->RegisterCommand(nullptr));
    EXPECT_FALSE(registry->UnregisterCommand(nullptr));
    EXPECT_FALSE(registry->RegisterCommand(std::make_shared<MockAssetToolCommand>("", "--empty-name")));
    EXPECT_FALSE(registry->RegisterCommand(std::make_shared<MockAssetToolCommand>("empty-trigger", "")));
    EXPECT_FALSE(registry->RegisterCommand(
        std::make_shared<MockAssetToolCommand>("bad-mode-end", "--bad-mode-end", AssetToolCommandMode::END)));
    EXPECT_FALSE(registry->RegisterCommand(std::make_shared<MockAssetToolCommand>(
        "bad-mode-oob", "--bad-mode-oob", static_cast<AssetToolCommandMode>(99u))));
    EXPECT_EQ(registry->ListCommands().size(), baselineCount);

    auto cmdA = std::make_shared<MockAssetToolCommand>("stageb-cmd-a", "--stageb-a", AssetToolCommandMode::METADATA_ONLY, true);
    auto cmdB = std::make_shared<MockAssetToolCommand>("stageb-cmd-b", "--stageb-b", AssetToolCommandMode::FULL_DEVELOP, false);
    cleanup.tracked.push_back(cmdA);
    cleanup.tracked.push_back(cmdB);

    // Unregister before register returns false.
    EXPECT_FALSE(registry->UnregisterCommand(cmdA));
    EXPECT_EQ(registry->FindCommand("stageb-cmd-a"), nullptr);
    EXPECT_EQ(registry->FindByTrigger("--stageb-a"), nullptr);

    // Register A and B cleanly.
    ASSERT_TRUE(registry->RegisterCommand(cmdA));
    ASSERT_TRUE(registry->RegisterCommand(cmdB));
    EXPECT_EQ(registry->ListCommands().size(), baselineCount + 2u);
    EXPECT_EQ(registry->FindCommand("stageb-cmd-a"), cmdA);
    EXPECT_EQ(registry->FindByTrigger("--stageb-a"), cmdA);
    EXPECT_EQ(registry->FindCommand("stageb-cmd-b"), cmdB);
    EXPECT_EQ(registry->FindByTrigger("--stageb-b"), cmdB);
    EXPECT_EQ(registry->FindCommand("stageb-missing"), nullptr);
    EXPECT_EQ(registry->FindByTrigger("--stageb-missing"), nullptr);

    // Duplicate pointer, duplicate Name() with new trigger, and duplicate TriggerToken() with new name
    // must all fail closed without mutating existing registrations.
    auto dupName = std::make_shared<MockAssetToolCommand>("stageb-cmd-a", "--stageb-other-trigger");
    auto dupTrig = std::make_shared<MockAssetToolCommand>("stageb-other-name", "--stageb-a");
    EXPECT_FALSE(registry->RegisterCommand(cmdA));
    EXPECT_FALSE(registry->RegisterCommand(dupName));
    EXPECT_FALSE(registry->RegisterCommand(dupTrig));
    EXPECT_EQ(registry->FindCommand("stageb-cmd-a"), cmdA);
    EXPECT_EQ(registry->FindByTrigger("--stageb-a"), cmdA);
    EXPECT_EQ(registry->FindByTrigger("--stageb-other-trigger"), nullptr);
    EXPECT_EQ(registry->FindCommand("stageb-other-name"), nullptr);
    EXPECT_EQ(registry->ListCommands().size(), baselineCount + 2u);

    // Unregister with mismatched pointer (even same Name/Trigger) or null must fail without mutating slot.
    auto imposterA = std::make_shared<MockAssetToolCommand>("stageb-cmd-a", "--stageb-a");
    EXPECT_FALSE(registry->UnregisterCommand(imposterA));
    EXPECT_FALSE(registry->UnregisterCommand(nullptr));
    EXPECT_EQ(registry->FindCommand("stageb-cmd-a"), cmdA);

    // Exact-owner unregister removes command; repeated unregister returns false.
    EXPECT_TRUE(registry->UnregisterCommand(cmdA));
    EXPECT_EQ(registry->FindCommand("stageb-cmd-a"), nullptr);
    EXPECT_EQ(registry->FindByTrigger("--stageb-a"), nullptr);
    EXPECT_FALSE(registry->UnregisterCommand(cmdA));
    EXPECT_EQ(registry->ListCommands().size(), baselineCount + 1u);

    // Re-registering a replacement command with the freed name & trigger succeeds (ModuleManager restart).
    cleanup.tracked.push_back(imposterA);
    ASSERT_TRUE(registry->RegisterCommand(imposterA));
    EXPECT_EQ(registry->FindCommand("stageb-cmd-a"), imposterA);
    EXPECT_EQ(registry->FindByTrigger("--stageb-a"), imposterA);

    EXPECT_TRUE(registry->UnregisterCommand(imposterA));
    EXPECT_TRUE(registry->UnregisterCommand(cmdB));
    EXPECT_EQ(registry->ListCommands().size(), baselineCount);
}

TEST(StageBFrameworkBlindTest, PackageContributorRegistryFailClosedDispatchAggregationAndOwnerLifecycle)
{
    auto                    *registry = PackageContributorRegistry::Get();
    ScopedContributorCleanup cleanup;

    const size_t baselineCount = registry->ListContributors().size();

    // Base default virtual method contracts.
    DefaultMethodContributor defaultContrib;
    EXPECT_FALSE(defaultContrib.HandlesSourceExtension(".world"));
    EXPECT_FALSE(defaultContrib.IsAuxiliarySourcePath(FileSystemPtr{}, "layers/base.layer.world"));
    EXPECT_FALSE(defaultContrib.HandlesSubsystem("products/shaders"));
    EXPECT_TRUE(static_cast<bool>(defaultContrib.ValidateSubsystem(PackageSubsystemContext{})));

    // Null and empty Name() fail closed.
    EXPECT_FALSE(registry->RegisterContributor(nullptr));
    EXPECT_FALSE(registry->UnregisterContributor(nullptr));
    EXPECT_FALSE(registry->RegisterContributor(std::make_shared<MockPackageContributor>("")));
    EXPECT_EQ(registry->ListContributors().size(), baselineCount);

    // Unhandled subsystem MUST fail closed with ProductError::InvalidData.
    {
        EXPECT_FALSE(registry->HasSourceExtensionHandler(".stageb_ext"));
        EXPECT_FALSE(registry->HasSubsystemHandler("products/stageb_unhandled"));
        PackageSubsystemContext ctx;
        ctx.logicalPrefix = "products/stageb_unhandled";
        const auto st     = registry->ValidateSubsystem(ctx);
        EXPECT_FALSE(static_cast<bool>(st));
        EXPECT_EQ(st.error, ProductError::InvalidData);
        EXPECT_FALSE(st.message.empty());
    }

    auto contribA            = std::make_shared<MockPackageContributor>("stageb.contrib.a");
    contribA->handledExt     = ".stageb_ext";
    contribA->auxSubstring   = "/aux_a/";
    contribA->handledPrefix  = "products/stageb_sub";

    auto contribB            = std::make_shared<MockPackageContributor>("stageb.contrib.b");
    contribB->auxSubstring   = "/aux_b/";
    contribB->handledPrefix  = "products/stageb_sub";

    cleanup.tracked.push_back(contribA);
    cleanup.tracked.push_back(contribB);

    EXPECT_FALSE(registry->UnregisterContributor(contribA));

    ASSERT_TRUE(registry->RegisterContributor(contribA));
    ASSERT_TRUE(registry->RegisterContributor(contribB));
    EXPECT_EQ(registry->ListContributors().size(), baselineCount + 2u);
    EXPECT_EQ(registry->FindContributor("stageb.contrib.a"), contribA);
    EXPECT_EQ(registry->FindContributor("stageb.contrib.b"), contribB);
    EXPECT_EQ(registry->FindContributor("stageb.missing"), nullptr);

    // Duplicate pointer or duplicate Name() must fail closed without mutating active slot.
    auto imposterA = std::make_shared<MockPackageContributor>("stageb.contrib.a");
    EXPECT_FALSE(registry->RegisterContributor(contribA));
    EXPECT_FALSE(registry->RegisterContributor(imposterA));
    EXPECT_EQ(registry->FindContributor("stageb.contrib.a"), contribA);

    // Source extension lookup and logical OR of IsAuxiliarySourcePath across contributors.
    EXPECT_TRUE(registry->HasSourceExtensionHandler(".stageb_ext"));
    EXPECT_FALSE(registry->HasSourceExtensionHandler(".other_ext"));
    EXPECT_TRUE(registry->IsAuxiliarySourcePath(FileSystemPtr{}, "scenes/aux_a/file.stageb_ext"));
    EXPECT_TRUE(registry->IsAuxiliarySourcePath(FileSystemPtr{}, "scenes/aux_b/file.stageb_ext"));
    EXPECT_FALSE(registry->IsAuxiliarySourcePath(FileSystemPtr{}, "scenes/primary.stageb_ext"));

    // Subsystem aggregation: when both matching contributors pass, both execute and return success.
    EXPECT_TRUE(registry->HasSubsystemHandler("products/stageb_sub"));
    {
        PackageSubsystemContext ctx;
        ctx.logicalPrefix = "products/stageb_sub";
        const auto st     = registry->ValidateSubsystem(ctx);
        EXPECT_TRUE(static_cast<bool>(st)) << st.Describe();
        EXPECT_EQ(contribA->validateCalls.load(), 1u);
        EXPECT_EQ(contribB->validateCalls.load(), 1u);
    }

    // Subsystem aggregation stops / fails closed when a matching contributor returns an error.
    contribB->nextValidateStatus = ProductStatus{ProductError::IOError, "corrupt stageb subsystem"};
    {
        PackageSubsystemContext ctx;
        ctx.logicalPrefix = "products/stageb_sub";
        const auto st     = registry->ValidateSubsystem(ctx);
        EXPECT_FALSE(static_cast<bool>(st));
        EXPECT_EQ(st.error, ProductError::IOError);
        EXPECT_NE(st.message.find("corrupt stageb subsystem"), std::string::npos);
    }

    // Mismatched owner unregister fails closed without mutating active slot.
    EXPECT_FALSE(registry->UnregisterContributor(imposterA));
    EXPECT_EQ(registry->FindContributor("stageb.contrib.a"), contribA);

    // Exact-owner unregister + re-register replacement succeeds cleanly.
    EXPECT_TRUE(registry->UnregisterContributor(contribA));
    EXPECT_FALSE(registry->UnregisterContributor(contribA));
    EXPECT_EQ(registry->FindContributor("stageb.contrib.a"), nullptr);
    cleanup.tracked.push_back(imposterA);
    ASSERT_TRUE(registry->RegisterContributor(imposterA));
    EXPECT_EQ(registry->FindContributor("stageb.contrib.a"), imposterA);

    EXPECT_TRUE(registry->UnregisterContributor(imposterA));
    EXPECT_TRUE(registry->UnregisterContributor(contribB));
    EXPECT_EQ(registry->ListContributors().size(), baselineCount);
}

TEST(StageBFrameworkBlindTest, AssetToolCommandRegistryConcurrentStressTest)
{
    auto        *registry      = AssetToolCommandRegistry::Get();
    const size_t baselineCount = registry->ListCommands().size();

    constexpr int            kWriterThreads = 4;
    constexpr int            kReaderThreads = 4;
    constexpr int            kIterations    = 250;
    std::atomic<bool>        stopReaders{false};
    std::atomic<uint32_t>    sharedSuccesses{0u};
    std::atomic<uint32_t>    readerDispatches{0u};
    std::vector<std::thread> writers;
    std::vector<std::thread> readers;

    for (int r = 0; r < kReaderThreads; ++r) {
        readers.emplace_back([&]() {
            AssetToolCommandContext ctx;
            while (!stopReaders.load(std::memory_order_acquire)) {
                if (auto cmd = registry->FindByTrigger("--stageb-stress-shared")) {
                    EXPECT_TRUE(static_cast<bool>(cmd->Execute(ctx)));
                    readerDispatches.fetch_add(1u, std::memory_order_relaxed);
                }
                const auto listed = registry->ListCommands();
                (void)listed.size();
                std::this_thread::yield();
            }
        });
    }

    for (int w = 0; w < kWriterThreads; ++w) {
        writers.emplace_back([&, w]() {
            auto sharedCmd = std::make_shared<MockAssetToolCommand>("stageb-stress-shared", "--stageb-stress-shared");
            auto uniqueCmd = std::make_shared<MockAssetToolCommand>(
                "stageb-stress-" + std::to_string(w), "--stageb-stress-" + std::to_string(w));
            for (int i = 0; i < kIterations; ++i) {
                if (registry->RegisterCommand(sharedCmd)) {
                    sharedSuccesses.fetch_add(1u, std::memory_order_relaxed);
                    EXPECT_TRUE(registry->UnregisterCommand(sharedCmd));
                } else {
                    EXPECT_FALSE(registry->UnregisterCommand(sharedCmd));
                }
                ASSERT_TRUE(registry->RegisterCommand(uniqueCmd));
                EXPECT_EQ(registry->FindCommand(uniqueCmd->Name()), uniqueCmd);
                EXPECT_TRUE(registry->UnregisterCommand(uniqueCmd));
            }
        });
    }

    for (auto &t : writers) {
        t.join();
    }
    stopReaders.store(true, std::memory_order_release);
    for (auto &t : readers) {
        t.join();
    }

    EXPECT_GT(sharedSuccesses.load(), 0u);
    EXPECT_EQ(registry->FindCommand("stageb-stress-shared"), nullptr);
    EXPECT_EQ(registry->ListCommands().size(), baselineCount);
}

TEST(StageBFrameworkBlindTest, PackageContributorRegistryConcurrentStressTest)
{
    auto        *registry      = PackageContributorRegistry::Get();
    const size_t baselineCount = registry->ListContributors().size();

    constexpr int            kWriterThreads = 4;
    constexpr int            kReaderThreads = 4;
    constexpr int            kIterations    = 250;
    std::atomic<bool>        stopReaders{false};
    std::atomic<uint32_t>    sharedSuccesses{0u};
    std::atomic<uint32_t>    readerValidations{0u};
    std::vector<std::thread> writers;
    std::vector<std::thread> readers;

    for (int r = 0; r < kReaderThreads; ++r) {
        readers.emplace_back([&]() {
            PackageSubsystemContext ctx;
            ctx.logicalPrefix = "products/stageb_stress";
            while (!stopReaders.load(std::memory_order_acquire)) {
                (void)registry->IsAuxiliarySourcePath(FileSystemPtr{}, "scenes/stress_aux/a.world");
                if (registry->HasSubsystemHandler("products/stageb_stress")) {
                    const auto st = registry->ValidateSubsystem(ctx);
                    if (st) {
                        readerValidations.fetch_add(1u, std::memory_order_relaxed);
                    }
                }
                std::this_thread::yield();
            }
        });
    }

    for (int w = 0; w < kWriterThreads; ++w) {
        writers.emplace_back([&, w]() {
            auto sharedContrib           = std::make_shared<MockPackageContributor>("stageb.stress.shared");
            sharedContrib->handledPrefix = "products/stageb_stress";
            sharedContrib->auxSubstring  = "stress_aux";

            auto uniqueContrib          = std::make_shared<MockPackageContributor>("stageb.stress." + std::to_string(w));
            uniqueContrib->auxSubstring = "stress_aux";

            for (int i = 0; i < kIterations; ++i) {
                if (registry->RegisterContributor(sharedContrib)) {
                    sharedSuccesses.fetch_add(1u, std::memory_order_relaxed);
                    EXPECT_TRUE(registry->UnregisterContributor(sharedContrib));
                } else {
                    EXPECT_FALSE(registry->UnregisterContributor(sharedContrib));
                }
                ASSERT_TRUE(registry->RegisterContributor(uniqueContrib));
                EXPECT_EQ(registry->FindContributor(uniqueContrib->Name()), uniqueContrib);
                EXPECT_TRUE(registry->UnregisterContributor(uniqueContrib));
            }
        });
    }

    for (auto &t : writers) {
        t.join();
    }
    stopReaders.store(true, std::memory_order_release);
    for (auto &t : readers) {
        t.join();
    }

    EXPECT_GT(sharedSuccesses.load(), 0u);
    EXPECT_EQ(registry->FindContributor("stageb.stress.shared"), nullptr);
    EXPECT_EQ(registry->ListContributors().size(), baselineCount);
}

// ---------------------------------------------------------------------------
// 2. ShippingHygieneGenerated.h
// ---------------------------------------------------------------------------

TEST(StageBFrameworkBlindTest, ShippingHygieneForbiddenModulesCoverAllForbiddenRolesAndAllowRuntime)
{
    const std::array<std::string_view, 34> forbiddenModules = {
        // TexComp builders (newly covered by single-source modules.json policy)
        "TexComp.BC",
        "TexComp.ASTC",
        "texcomp.bc",
        "TEXCOMP.ASTC",
        // Develop runtime & cookers
        "Aurora.ShaderCompiler",
        "aurora.shadercompiler",
        "Aurora.Cook",
        "AURORA.COOK",
        // All domain builders
        "Content.Builder.Module",
        "Animation.Builder",
        "SkyAudio.Builder",
        "JoltPhysics.Builder",
        "SkyNavigation.Builder",
        "SkyTerrain.Builder",
        "SkyVegetation.Builder",
        "PVS.Builder",
        "SoftBody.Builder",
        "Particle.Builder",
        "Weather.Builder",
        "CustomPlugin.Builder",
        "CustomPlugin.Builder.Module",
        // All editors, MCP, Sandbox
        "Content.Editor",
        "Animation.Editor",
        "Aurora.Render.Editor",
        "RecastNavigation.Editor",
        "SoftBody.Editor",
        "Particle.Editor",
        "Weather.Editor",
        "Water.Editor",
        "SkyUsd.Editor",
        "McpModule",
        "McpEditorModule",
        "SandboxModule",
        // Exporters
        "SkyUsd.Exporter",
    };

    for (const auto mod : forbiddenModules) {
        EXPECT_TRUE(sky::shipping::IsForbiddenShippingModule(mod)) << "Expected forbidden module: " << mod;
    }
    EXPECT_TRUE(sky::shipping::IsForbiddenShippingModule("SkyUsd.Metadata"));
    EXPECT_TRUE(sky::shipping::IsForbiddenShippingModule("skyusd.metadata"));
    EXPECT_TRUE(sky::shipping::IsForbiddenShippingModule("MCPMODULE"));
    EXPECT_TRUE(sky::shipping::IsForbiddenShippingModule("sandboxmodule"));
    EXPECT_TRUE(sky::shipping::IsForbiddenShippingModule("Custom.Editor"));

    const std::array<std::string_view, 36> allowedModules = {
        "Content.Metadata",
        "Content.World",
        "Animation.GraphAssets",
        "Animation.World",
        "Aurora.Metadata",
        "Aurora.Render",
        "Audio.Metadata",
        "AudioModule",
        "Audio.World",
        "Script.Metadata",
        "Script.World",
        "JoltPhysics.Metadata",
        "JoltPhysicsModule",
        "JoltPhysicsRenderModule",
        "RecastNavigation.Metadata",
        "RecastNavigation",
        "Terrain.Metadata",
        "TerrainRender",
        "Terrain.AuroraRender",
        "Vegetation.Metadata",
        "VegetationRender",
        "Vegetation.AuroraRender",
        "PVS.Metadata",
        "SoftBody.Assets",
        "SoftBody.World",
        "Particle.Assets",
        "Particle.World",
        "Particle.Render",
        "Weather.Metadata",
        "Weather.World",
        "Weather.Render",
        "Water.Metadata",
        "Water.World",
        "Water.Render",
        "Network.Metadata",
        "Network.World",
    };

    for (const auto mod : allowedModules) {
        EXPECT_FALSE(sky::shipping::IsForbiddenShippingModule(mod)) << "Expected allowed runtime/metadata module: " << mod;
    }
    EXPECT_FALSE(sky::shipping::IsForbiddenShippingModule("Network.Transport.Udp"));
    EXPECT_FALSE(sky::shipping::IsForbiddenShippingModule("Network.Transport.Stream"));
    EXPECT_FALSE(sky::shipping::IsForbiddenShippingModule("DemoGameModule"));
    EXPECT_FALSE(sky::shipping::IsForbiddenShippingModule(""));
}

TEST(StageBFrameworkBlindTest, ShippingHygieneBinaryStemsStripLibPrefixCaseInsensitively)
{
    const std::array<std::string_view, 30> forbiddenStems = {
        "TexComp.BC",
        "libTexComp.BC",
        "LIBTexComp.BC",
        "LibTexComp.bc",
        "TexComp.ASTC",
        "libTexComp.ASTC",
        "LIBTEXCOMP.ASTC",
        "Aurora.ShaderCompiler",
        "libAurora.ShaderCompiler",
        "Aurora.Cook",
        "libAurora.Cook",
        "SkyTerrain.Builder",
        "libSkyTerrain.Builder",
        "Aurora.Render.Editor",
        "libAurora.Render.Editor",
        "SkyUsd.Exporter",
        "libSkyUsd.Exporter",
        "SkyUsd.Metadata",
        "libSkyUsd.Metadata",
        "McpModule",
        "libMcpModule",
        "McpEditorModule",
        "SandboxModule",
        "libSandboxModule",
        "SandboxEditor",
        "AssetTool",
        "ShaderCookTool",
        "slang",
        "libslang",
        "dxcompiler",
    };

    for (const auto stem : forbiddenStems) {
        EXPECT_TRUE(sky::shipping::IsForbiddenBinaryStem(stem)) << "Expected forbidden binary stem: " << stem;
    }
    EXPECT_TRUE(sky::shipping::IsForbiddenBinaryStem("libdxcompiler"));
    EXPECT_TRUE(sky::shipping::IsForbiddenBinaryStem("dxil"));
    EXPECT_TRUE(sky::shipping::IsForbiddenBinaryStem("libdxil"));
    EXPECT_TRUE(sky::shipping::IsForbiddenBinaryStem("SkyMcpBridge"));
    EXPECT_TRUE(sky::shipping::IsForbiddenBinaryStem("ShaderHeaderTool"));

    const std::array<std::string_view, 14> allowedStems = {
        "Aurora.Render",
        "libAurora.Render",
        "Aurora.Metadata",
        "libAurora.Metadata",
        "Terrain.Metadata",
        "libTerrain.Metadata",
        "JoltPhysicsModule",
        "libJoltPhysicsModule",
        "SoftBody.Assets",
        "libSoftBody.Assets",
        "DemoGame",
        "libDemoGame",
        "lib",
        "",
    };

    for (const auto stem : allowedStems) {
        EXPECT_FALSE(sky::shipping::IsForbiddenBinaryStem(stem)) << "Expected allowed binary stem: " << stem;
    }
}

TEST(StageBFrameworkBlindTest, ShippingHygieneConfigsToolsAndScopedManifests)
{
    const std::array<std::string_view, 8> forbiddenDevConfigs = {
        "configs/modules.json",
        "configs/modules_editor.json",
        "configs/modules_asset_tool.json",
        "configs/modules_asset_audit.json",
        "configs/cook_targets.jsonc",
        "configs/export_preset.schema.json",
        "configs/shader_requirements.json",
        "CONFIGS/MODULES_EDITOR.JSON",
    };
    for (const auto cfg : forbiddenDevConfigs) {
        EXPECT_TRUE(sky::shipping::IsShippingDevOnlyConfig(cfg)) << "Expected dev-only config: " << cfg;
    }

    const std::array<std::string_view, 9> allowedConfigs = {
        "configs/modules_game.json",
        "configs/default_console.cfg",
        "configs/licenses/Jolt.txt",
        "configs/game_settings.json",
        "modules.json",
        "modules_editor.json",
        "assets/modules.json",
        "assets/ui/modules.json",
        "",
    };
    for (const auto cfg : allowedConfigs) {
        EXPECT_FALSE(sky::shipping::IsShippingDevOnlyConfig(cfg)) << "Expected allowed runtime/non-configs path: " << cfg;
    }

    const std::array<std::string_view, 9> forbiddenTools = {
        "AssetTool",
        "assettool",
        "SandboxEditor",
        "SANDBOXEDITOR",
        "ShaderCookTool",
        "ShaderHeaderTool",
        "SkyMcpBridge",
        "slangc",
        "dxc",
    };
    for (const auto tool : forbiddenTools) {
        EXPECT_TRUE(sky::shipping::IsForbiddenExtensionlessTool(tool)) << "Expected forbidden tool: " << tool;
    }
    EXPECT_FALSE(sky::shipping::IsForbiddenExtensionlessTool("DemoGame"));
    EXPECT_FALSE(sky::shipping::IsForbiddenExtensionlessTool("Launcher"));
    EXPECT_FALSE(sky::shipping::IsForbiddenExtensionlessTool(""));

    const std::array<std::string_view, 14> forbiddenScoped = {
        "configs/modules.json",
        "configs/modules_editor.json",
        "configs/modules_asset_tool.json",
        "configs/modules_asset_audit.json",
        "configs/cook_targets.jsonc",
        "configs/export_preset.schema.json",
        "configs/shader_requirements.json",
        "CONFIGS/MODULES_EDITOR.JSON",
        "products/bundles.json",
        "products/asset-roots.json",
        "products/asset-closure.json",
        "products/shaders/requirements.json",
        "resource.meta",
        "shader.meta",
    };
    for (const auto rel : forbiddenScoped) {
        EXPECT_TRUE(sky::shipping::IsForbiddenScopedConfigOrManifest(rel)) << "Expected forbidden scoped path: " << rel;
    }

    const std::array<std::string_view, 8> allowedScoped = {
        "assets/ui/modules.json",
        "assets/scenes/sandbox.world",
        "assets/textures/mcp_logo.png",
        "configs/modules_game.json",
        "configs/licenses/Jolt.txt",
        "products/catalog.bin",
        "products/shaders/distribution.json",
        "",
    };
    for (const auto rel : allowedScoped) {
        EXPECT_FALSE(sky::shipping::IsForbiddenScopedConfigOrManifest(rel)) << "Expected allowed path: " << rel;
    }
}

// ---------------------------------------------------------------------------
// 3. ProjectResourceDiscovery (CollectProjectResourceConfigs)
// ---------------------------------------------------------------------------

TEST(StageBFrameworkBlindTest, ProjectResourceDiscoveryBuiltinDepthPluginsAndResourceModules)
{
    const sky_test::ScopedTempDir tmp("stageb_res_discovery");
    const fs::path                engineDir  = tmp.root / "engine";
    const fs::path                projectDir = tmp.root / "project";

    // Engine builtins at engine/*/resources.json.
    const fs::path auroraCfg  = WriteShaderModule(engineDir / "engine/aurora", "aurora", {{"aurora/Core.slang", "// a\n"}}, {}, {}, {}, "resources.json");
    const fs::path weatherCfg = WriteShaderModule(engineDir / "engine/weather", "weather", {{"weather/Sky.slang", "// w\n"}}, {"aurora"}, {}, {}, "resources.json");
    // Deeply nested resources.json under engine/ must be ignored.
    const fs::path nestedCfg = WriteShaderModule(engineDir / "engine/aurora/sub/test", "nested", {{"nested/Test.slang", "// n\n"}}, {}, {}, {}, "resources.json");

    // Engine plugins matched by modules_game.json.
    const fs::path terrainCfg = WriteShaderModule(engineDir / "plugins/terrain", "terrain", {{"terrain/T.slang", "// t\n"}}, {"aurora"}, {}, {}, "plugin.json", {"Terrain.AuroraRender"});
    const fs::path vegCfg     = WriteShaderModule(engineDir / "plugins/vegetation", "vegetation", {{"vegetation/V.slang", "// v\n"}}, {"aurora"}, {}, {}, "plugin.json", {"Vegetation.AuroraRender"});
    ASSERT_TRUE(sky_test::WriteTextFile(
        engineDir / "configs/modules_game.json",
        R"({"modules": [{"name": "Terrain.AuroraRender"}, {"name": "Vegetation.AuroraRender"}]})"));

    // Project plugins (with transitive dependency) and project resourceModule.
    const fs::path toonCfg   = WriteShaderModule(projectDir / "plugins/toon", "toon", {{"toon/Toon.slang", "// toon\n"}}, {"shared"});
    const fs::path sharedCfg = WriteShaderModule(projectDir / "plugins/shared", "shared", {{"shared/Util.slang", "// util\n"}}, {"aurora"});
    const fs::path gameRes   = WriteShaderModule(projectDir / "custom_mod", "game_fx", {{"game_fx/Fx.slang", "// fx\n"}}, {"aurora"}, {}, {}, "resources.json");

    ProjectDescriptor desc;
    desc.name            = "Demo";
    desc.filePath        = (projectDir / "Demo.skyproj").string();
    desc.plugins         = {
        ProjectEntryRef{"toon", true, true, ""},
        ProjectEntryRef{"terrain", false, true, ""}, // explicitly disabled!
    };
    desc.resourceModules = {"custom_mod/resources.json"};

    std::vector<LoadedResourceConfig> configs;
    std::string                       error;
    ASSERT_TRUE(CollectProjectResourceConfigs(engineDir, projectDir, &desc, {}, configs, error)) << error;
    EXPECT_TRUE(error.empty());

    const auto pathSet = CollectConfigPathSet(configs);
    EXPECT_EQ(pathSet.size(), configs.size()); // zero duplicates
    EXPECT_TRUE(pathSet.contains(CanonicalPathKey(auroraCfg)));
    EXPECT_TRUE(pathSet.contains(CanonicalPathKey(weatherCfg)));
    EXPECT_FALSE(pathSet.contains(CanonicalPathKey(nestedCfg)));
    EXPECT_FALSE(pathSet.contains(CanonicalPathKey(terrainCfg))); // disabled in descriptor
    EXPECT_TRUE(pathSet.contains(CanonicalPathKey(vegCfg)));      // active via engine modules_game.json
    EXPECT_TRUE(pathSet.contains(CanonicalPathKey(toonCfg)));     // enabled project plugin
    EXPECT_TRUE(pathSet.contains(CanonicalPathKey(sharedCfg)));   // transitive dep of toon
    EXPECT_TRUE(pathSet.contains(CanonicalPathKey(gameRes)));     // project resourceModules

    // Every returned LoadedResourceConfig must carry a parsed JSON document with "resources".
    for (const auto &loaded : configs) {
        EXPECT_TRUE(loaded.doc.IsObject());
        EXPECT_TRUE(loaded.doc.HasMember("resources"));
    }

    // Engine-only discovery with empty projectDir and null descriptor returns only engine builtins.
    std::vector<LoadedResourceConfig> engineOnly;
    error.clear();
    ASSERT_TRUE(CollectProjectResourceConfigs(engineDir, {}, nullptr, {}, engineOnly, error)) << error;
    const auto engineSet = CollectConfigPathSet(engineOnly);
    EXPECT_TRUE(engineSet.contains(CanonicalPathKey(auroraCfg)));
    EXPECT_TRUE(engineSet.contains(CanonicalPathKey(weatherCfg)));
    EXPECT_FALSE(engineSet.contains(CanonicalPathKey(nestedCfg)));
    EXPECT_FALSE(engineSet.contains(CanonicalPathKey(toonCfg)));
}

TEST(StageBFrameworkBlindTest, ProjectResourceDiscoveryModulesManifestAndOverride)
{
    const sky_test::ScopedTempDir tmp("stageb_res_manifest");
    const fs::path                engineDir  = tmp.root / "engine";
    const fs::path                projectDir = tmp.root / "project";

    const fs::path auroraCfg  = WriteShaderModule(engineDir / "engine/aurora", "aurora", {{"aurora/Core.slang", "// a\n"}}, {}, {}, {}, "resources.json");
    const fs::path terrainCfg = WriteShaderModule(engineDir / "plugins/terrain", "terrain", {{"terrain/T.slang", "// t\n"}}, {"aurora"}, {}, {}, "plugin.json", {"Terrain.AuroraRender"});
    const fs::path vegCfg     = WriteShaderModule(engineDir / "plugins/vegetation", "vegetation", {{"vegetation/V.slang", "// v\n"}}, {"aurora"}, {}, {}, "plugin.json", {"Vegetation.AuroraRender"});

    ASSERT_TRUE(sky_test::WriteTextFile(
        engineDir / "configs/modules_game.json",
        R"({"modules": [{"name": "Terrain.AuroraRender"}, {"name": "Vegetation.AuroraRender"}]})"));
    // Legacy plugins/plugins.json must NOT override modules_game.json.
    ASSERT_TRUE(sky_test::WriteTextFile(
        engineDir / "plugins/plugins.json",
        R"({"plugins": [{"name": "terrain", "dir": "terrain", "enabled": true}, {"name": "vegetation", "dir": "vegetation", "enabled": true}]})"));
    // Project configs/modules_game.json enables ONLY vegetation.
    ASSERT_TRUE(sky_test::WriteTextFile(
        projectDir / "configs/modules_game.json",
        R"({"modules": [{"name": "Vegetation.AuroraRender"}]})"));

    ProjectDescriptor desc;
    desc.name     = "Lean";
    desc.filePath = (projectDir / "Lean.skyproj").string();

    std::vector<LoadedResourceConfig> configs;
    std::string                       error;
    ASSERT_TRUE(CollectProjectResourceConfigs(engineDir, projectDir, &desc, {}, configs, error)) << error;
    auto pathSet = CollectConfigPathSet(configs);
    EXPECT_TRUE(pathSet.contains(CanonicalPathKey(auroraCfg)));
    EXPECT_TRUE(pathSet.contains(CanonicalPathKey(vegCfg)));
    EXPECT_FALSE(pathSet.contains(CanonicalPathKey(terrainCfg)));

    // Explicit override manifest switching to terrain only.
    const fs::path overrideManifest = tmp.root / "override_modules.json";
    ASSERT_TRUE(sky_test::WriteTextFile(overrideManifest, R"({"modules": [{"name": "Terrain.AuroraRender"}]})"));

    configs.clear();
    error.clear();
    ASSERT_TRUE(CollectProjectResourceConfigs(engineDir, projectDir, &desc, overrideManifest, configs, error)) << error;
    pathSet = CollectConfigPathSet(configs);
    EXPECT_TRUE(pathSet.contains(CanonicalPathKey(terrainCfg)));
    EXPECT_FALSE(pathSet.contains(CanonicalPathKey(vegCfg)));

    // Missing override manifest fails closed.
    configs.clear();
    error.clear();
    EXPECT_FALSE(CollectProjectResourceConfigs(engineDir, projectDir, &desc, tmp.root / "does_not_exist.json", configs, error));
    EXPECT_FALSE(error.empty());

    // Malformed override manifest fails closed.
    const fs::path brokenManifest = tmp.root / "broken_modules.json";
    ASSERT_TRUE(sky_test::WriteTextFile(brokenManifest, R"({"modules": [truncated)"));
    configs.clear();
    error.clear();
    EXPECT_FALSE(CollectProjectResourceConfigs(engineDir, projectDir, &desc, brokenManifest, configs, error));
    EXPECT_FALSE(error.empty());
}

TEST(StageBFrameworkBlindTest, ProjectResourceDiscoveryRejectsCyclesDuplicatesMissingAmbiguousAndEscaping)
{
    // 1. Dependency cycle (A -> B -> A).
    {
        const sky_test::ScopedTempDir tmp("stageb_res_cycle");
        const fs::path                engineDir  = tmp.root / "engine";
        const fs::path                projectDir = tmp.root / "project";
        WriteShaderModule(engineDir / "engine/aurora", "aurora", {{"aurora/Core.slang", "// a\n"}}, {}, {}, {}, "resources.json");
        WriteShaderModule(projectDir / "plugins/cyc_a", "cyc_a", {{"cyc_a/A.slang", "// a\n"}}, {"cyc_b"});
        WriteShaderModule(projectDir / "plugins/cyc_b", "cyc_b", {{"cyc_b/B.slang", "// b\n"}}, {"cyc_a"});

        ProjectDescriptor desc;
        desc.filePath = (projectDir / "Demo.skyproj").string();
        desc.plugins  = {ProjectEntryRef{"cyc_a", true, true, ""}};

        std::vector<LoadedResourceConfig> configs;
        std::string                       error;
        EXPECT_FALSE(CollectProjectResourceConfigs(engineDir, projectDir, &desc, {}, configs, error));
        EXPECT_FALSE(error.empty());
    }

    // 2. Missing transitive dependency owner.
    {
        const sky_test::ScopedTempDir tmp("stageb_res_missing_dep");
        const fs::path                engineDir  = tmp.root / "engine";
        const fs::path                projectDir = tmp.root / "project";
        WriteShaderModule(engineDir / "engine/aurora", "aurora", {{"aurora/Core.slang", "// a\n"}}, {}, {}, {}, "resources.json");
        WriteShaderModule(projectDir / "plugins/orphan", "orphan", {{"orphan/O.slang", "// o\n"}}, {"nonexistent_owner"});

        ProjectDescriptor desc;
        desc.filePath = (projectDir / "Demo.skyproj").string();
        desc.plugins  = {ProjectEntryRef{"orphan", true, true, ""}};

        std::vector<LoadedResourceConfig> configs;
        std::string                       error;
        EXPECT_FALSE(CollectProjectResourceConfigs(engineDir, projectDir, &desc, {}, configs, error));
        EXPECT_FALSE(error.empty());
    }

    // 3. Duplicate owner across active configs.
    {
        const sky_test::ScopedTempDir tmp("stageb_res_dup_owner");
        const fs::path                engineDir  = tmp.root / "engine";
        const fs::path                projectDir = tmp.root / "project";
        WriteShaderModule(engineDir / "engine/aurora", "aurora", {{"aurora/Core.slang", "// a\n"}}, {}, {}, {}, "resources.json");
        WriteShaderModule(projectDir / "mod1", "dup_owner", {{"dup_owner/A.slang", "// a\n"}}, {}, {}, {}, "resources.json");
        WriteShaderModule(projectDir / "mod2", "dup_owner", {{"dup_owner/B.slang", "// b\n"}}, {}, {}, {}, "resources.json");

        ProjectDescriptor desc;
        desc.filePath        = (projectDir / "Demo.skyproj").string();
        desc.resourceModules = {"mod1/resources.json", "mod2/resources.json"};

        std::vector<LoadedResourceConfig> configs;
        std::string                       error;
        EXPECT_FALSE(CollectProjectResourceConfigs(engineDir, projectDir, &desc, {}, configs, error));
        EXPECT_FALSE(error.empty());
    }

    // 4. Ambiguous dependency owner declared by two different plugins.
    {
        const sky_test::ScopedTempDir tmp("stageb_res_ambig_dep");
        const fs::path                engineDir  = tmp.root / "engine";
        const fs::path                projectDir = tmp.root / "project";
        WriteShaderModule(engineDir / "engine/aurora", "aurora", {{"aurora/Core.slang", "// a\n"}}, {}, {}, {}, "resources.json");
        WriteShaderModule(projectDir / "plugins/consumer", "consumer", {{"consumer/C.slang", "// c\n"}}, {"shared_dep"});
        WriteShaderModule(projectDir / "plugins/provider_one", "shared_dep", {{"shared_dep/One.slang", "// 1\n"}});
        WriteShaderModule(projectDir / "plugins/provider_two", "shared_dep", {{"shared_dep/Two.slang", "// 2\n"}});

        ProjectDescriptor desc;
        desc.filePath = (projectDir / "Demo.skyproj").string();
        desc.plugins  = {ProjectEntryRef{"consumer", true, true, ""}};

        std::vector<LoadedResourceConfig> configs;
        std::string                       error;
        EXPECT_FALSE(CollectProjectResourceConfigs(engineDir, projectDir, &desc, {}, configs, error));
        EXPECT_FALSE(error.empty());
    }

    // 5. Escaping resourceModules path ("../outside/resources.json") and malformed JSON.
    {
        const sky_test::ScopedTempDir tmp("stageb_res_escape");
        const fs::path                engineDir  = tmp.root / "engine";
        const fs::path                projectDir = tmp.root / "project";
        std::error_code               ec;
        fs::create_directories(sky::ToNativeFsPath(projectDir), ec);
        ASSERT_FALSE(ec);
        WriteShaderModule(engineDir / "engine/aurora", "aurora", {{"aurora/Core.slang", "// a\n"}}, {}, {}, {}, "resources.json");
        WriteShaderModule(tmp.root / "outside", "outside", {{"outside/Out.slang", "// o\n"}}, {}, {}, {}, "resources.json");

        ProjectDescriptor desc;
        desc.filePath        = (projectDir / "Demo.skyproj").string();
        desc.resourceModules = {"../outside/resources.json"};

        std::vector<LoadedResourceConfig> configs;
        std::string                       error;
        EXPECT_FALSE(CollectProjectResourceConfigs(engineDir, projectDir, &desc, {}, configs, error));
        EXPECT_FALSE(error.empty());

        // Malformed resources.json inside project.
        ASSERT_TRUE(sky_test::WriteTextFile(projectDir / "broken/resources.json", "{not-valid-json"));
        desc.resourceModules = {"broken/resources.json"};
        configs.clear();
        error.clear();
        EXPECT_FALSE(CollectProjectResourceConfigs(engineDir, projectDir, &desc, {}, configs, error));
        EXPECT_FALSE(error.empty());

        // Missing declared plugin id.
        desc.resourceModules.clear();
        desc.plugins = {ProjectEntryRef{"totally_missing_plugin", true, true, ""}};
        configs.clear();
        error.clear();
        EXPECT_FALSE(CollectProjectResourceConfigs(engineDir, projectDir, &desc, {}, configs, error));
        EXPECT_FALSE(error.empty());
    }
}

// ---------------------------------------------------------------------------
// 4. ShaderSourceStager
// ---------------------------------------------------------------------------

TEST(StageBFrameworkBlindTest, ShaderSourceStagerOrderIndependentCrlfNormalizationAndMtimePreservation)
{
    const sky_test::ScopedTempDir tmp("stageb_stager_order");
    const fs::path cfgA = WriteShaderModule(
        tmp.root / "mod_a",
        "alpha",
        {
            {"alpha/Main.slang", "line1\r\nline2\r\n"},
            {"alpha/Main.slang.json", "{\r\n  \"sources\": [],\r\n  \"variants\": []\r\n}\r\n"},
            {"alpha/include/Common.slangh", "#pragma once\r\nfloat Helper() { return 1.0; }\r\n"},
        },
        {},
        {"alpha/include"});
    const fs::path cfgB = WriteShaderModule(
        tmp.root / "mod_b",
        "beta",
        {
            {"beta/Toon.slang", "#include \"Common.slangh\"\nvoid main() {}\n"},
        },
        {"alpha"});

    // Collect in both orders and verify canonical inventory equality.
    StagedShaderInventory invBA;
    StagedShaderInventory invAB;
    std::string           error;
    ASSERT_TRUE(CollectShaderSourceInventory({cfgB, cfgA}, invBA, error)) << error;
    ASSERT_TRUE(CollectShaderSourceInventory({cfgA, cfgB}, invAB, error)) << error;

    ASSERT_EQ(invBA.modules.size(), 2u);
    ASSERT_EQ(invAB.modules.size(), 2u);
    EXPECT_EQ(invBA.modules[0].owner, "alpha");
    EXPECT_EQ(invBA.modules[1].owner, "beta");
    EXPECT_EQ(invAB.modules[0].owner, "alpha");
    EXPECT_EQ(invAB.modules[1].owner, "beta");
    EXPECT_EQ(invBA.sources, invAB.sources);

    // Verify CRLF was normalized to LF.
    ASSERT_TRUE(invAB.sources.contains("alpha/Main.slang"));
    EXPECT_EQ(invAB.sources["alpha/Main.slang"], "line1\nline2\n");
    EXPECT_EQ(invAB.sources["alpha/Main.slang.json"].find('\r'), std::string::npos);

    // Stage in [B, A] order, verify manifest schema and zero host path leakage.
    const fs::path dest = tmp.root / "staged";
    ASSERT_TRUE(StageShaderSourceInventory({cfgB, cfgA}, dest, error)) << error;

    std::string manifestText;
    ASSERT_TRUE(sky_test::ReadTextFile(dest / "shader-sources.json", manifestText));
    EXPECT_EQ(manifestText.find(tmp.root.string()), std::string::npos);
    EXPECT_EQ(manifestText.find(tmp.root.generic_string()), std::string::npos);

    rapidjson::Document manifestDoc;
    manifestDoc.Parse(manifestText.c_str(), manifestText.size());
    ASSERT_FALSE(manifestDoc.HasParseError());
    ASSERT_TRUE(manifestDoc.IsObject());
    ASSERT_TRUE(manifestDoc.HasMember("version") && manifestDoc["version"].IsInt());
    EXPECT_EQ(manifestDoc["version"].GetInt(), 1);
    ASSERT_TRUE(manifestDoc.HasMember("modules") && manifestDoc["modules"].IsArray());
    ASSERT_EQ(manifestDoc["modules"].Size(), 2u);
    EXPECT_STREQ(manifestDoc["modules"][0]["owner"].GetString(), "alpha");
    EXPECT_STREQ(manifestDoc["modules"][1]["owner"].GetString(), "beta");

    std::string stagedMain;
    ASSERT_TRUE(sky_test::ReadTextFile(dest / "alpha/Main.slang", stagedMain));
    EXPECT_EQ(stagedMain, "line1\nline2\n");

    // Backdate mtimes deterministically; re-staging in reversed order [A, B] must preserve mtimes and bytes.
    std::error_code ec;
    const auto      manifestPath = sky::ToNativeFsPath(dest / "shader-sources.json");
    const auto      alphaPath    = sky::ToNativeFsPath(dest / "alpha/Main.slang");
    const auto      betaPath     = sky::ToNativeFsPath(dest / "beta/Toon.slang");
    const auto      oldTime      = fs::last_write_time(manifestPath, ec) - std::chrono::seconds(120);
    ASSERT_FALSE(ec);
    fs::last_write_time(manifestPath, oldTime, ec);
    ASSERT_FALSE(ec);
    fs::last_write_time(alphaPath, oldTime, ec);
    ASSERT_FALSE(ec);
    fs::last_write_time(betaPath, oldTime, ec);
    ASSERT_FALSE(ec);

    const auto pinnedManifestTime = fs::last_write_time(manifestPath, ec);
    const auto pinnedAlphaTime    = fs::last_write_time(alphaPath, ec);
    const auto pinnedBetaTime     = fs::last_write_time(betaPath, ec);

    ASSERT_TRUE(StageShaderSourceInventory({cfgA, cfgB}, dest, error)) << error;
    std::string manifestAfter;
    ASSERT_TRUE(sky_test::ReadTextFile(dest / "shader-sources.json", manifestAfter));
    EXPECT_EQ(manifestAfter, manifestText);
    EXPECT_EQ(fs::last_write_time(manifestPath, ec), pinnedManifestTime);
    EXPECT_EQ(fs::last_write_time(alphaPath, ec), pinnedAlphaTime);
    EXPECT_EQ(fs::last_write_time(betaPath, ec), pinnedBetaTime);

    // Updating only beta/Toon.slang must rewrite beta while preserving alpha's mtime.
    ASSERT_TRUE(sky_test::WriteTextFile(tmp.root / "mod_b/assets/shaders/beta/Toon.slang", "// updated\n"));
    ASSERT_TRUE(StageShaderSourceInventory({cfgA, cfgB}, dest, error)) << error;
    std::string updatedBeta;
    ASSERT_TRUE(sky_test::ReadTextFile(dest / "beta/Toon.slang", updatedBeta));
    EXPECT_EQ(updatedBeta, "// updated\n");
    EXPECT_EQ(fs::last_write_time(alphaPath, ec), pinnedAlphaTime);
    EXPECT_NE(fs::last_write_time(betaPath, ec), pinnedBetaTime);
}

TEST(StageBFrameworkBlindTest, ShaderSourceStagerRetiresStaleFilesAndPreservesUnrelatedAndPriorOnFailure)
{
    const sky_test::ScopedTempDir tmp("stageb_stager_retire");
    const fs::path cfgA = WriteShaderModule(tmp.root / "a", "a", {{"a/Main.slang", "// a\n"}});
    const fs::path cfgB = WriteShaderModule(tmp.root / "b", "b", {{"b/Extra.slang", "// b\n"}});
    const fs::path dest = tmp.root / "stage";

    std::string error;
    ASSERT_TRUE(StageShaderSourceInventory({cfgA, cfgB}, dest, error)) << error;
    ASSERT_TRUE(fs::exists(sky::ToNativeFsPath(dest / "b/Extra.slang")));

    // Plant unrelated files in destination.
    ASSERT_TRUE(sky_test::WriteTextFile(dest / "unrelated.txt", "keep-me"));
    ASSERT_TRUE(sky_test::WriteTextFile(dest / "custom_dir/user.bin", "keep-nested"));

    // Remove owner B: stale b/Extra.slang must be retired while unrelated files stay intact.
    ASSERT_TRUE(StageShaderSourceInventory({cfgA}, dest, error)) << error;
    EXPECT_TRUE(fs::exists(sky::ToNativeFsPath(dest / "a/Main.slang")));
    EXPECT_FALSE(fs::exists(sky::ToNativeFsPath(dest / "b/Extra.slang")));
    std::string unrelatedContent;
    ASSERT_TRUE(sky_test::ReadTextFile(dest / "unrelated.txt", unrelatedContent));
    EXPECT_EQ(unrelatedContent, "keep-me");
    ASSERT_TRUE(sky_test::ReadTextFile(dest / "custom_dir/user.bin", unrelatedContent));
    EXPECT_EQ(unrelatedContent, "keep-nested");

    // Snapshot valid staged manifest before inducing a validation failure.
    std::string manifestBefore;
    ASSERT_TRUE(sky_test::ReadTextFile(dest / "shader-sources.json", manifestBefore));

    const fs::path badB = WriteShaderModule(tmp.root / "bad_b", "bad_b", {{"bad_b/Fail.slang", "// bad\n"}}, {"missing_dep"});
    error.clear();
    EXPECT_FALSE(StageShaderSourceInventory({cfgA, badB}, dest, error));
    EXPECT_FALSE(error.empty());

    // Prior destination must remain untouched.
    std::string manifestAfter;
    ASSERT_TRUE(sky_test::ReadTextFile(dest / "shader-sources.json", manifestAfter));
    EXPECT_EQ(manifestAfter, manifestBefore);
    EXPECT_FALSE(fs::exists(sky::ToNativeFsPath(dest / "bad_b/Fail.slang")));
}

TEST(StageBFrameworkBlindTest, ShaderSourceStagerRejectsCollisionsOutOfOwnerBadExtensionsAndEmpty)
{
    const sky_test::ScopedTempDir tmp("stageb_stager_invalid");
    StagedShaderInventory         inv;
    std::string                   error;

    // 1. Duplicate owner (exact and case-insensitive).
    const fs::path dupA = WriteShaderModule(tmp.root / "dup1", "alpha", {{"alpha/A.slang", "// a\n"}});
    const fs::path dupB = WriteShaderModule(tmp.root / "dup2", "Alpha", {{"Alpha/B.slang", "// b\n"}});
    EXPECT_FALSE(CollectShaderSourceInventory({dupA, dupA}, inv, error));
    EXPECT_FALSE(error.empty());
    error.clear();
    EXPECT_FALSE(CollectShaderSourceInventory({dupA, dupB}, inv, error));
    EXPECT_FALSE(error.empty());

    // 2. File outside <owner>/ (wrong prefix and wrong case).
    const fs::path wrongPrefix = WriteShaderModule(tmp.root / "wrong_prefix", "beta", {{"other/Main.slang", "// x\n"}});
    error.clear();
    EXPECT_FALSE(CollectShaderSourceInventory({wrongPrefix}, inv, error));
    EXPECT_FALSE(error.empty());

    const fs::path wrongCase = WriteShaderModule(tmp.root / "wrong_case", "beta", {{"Beta/Main.slang", "// x\n"}});
    error.clear();
    EXPECT_FALSE(CollectShaderSourceInventory({wrongCase}, inv, error));
    EXPECT_FALSE(error.empty());

    // 3. C++ .h header and unsupported .txt extension rejected.
    const fs::path cppHeader = WriteShaderModule(tmp.root / "cpp_hdr", "hdr", {{"hdr/Pass.h", "struct Pass {};\n"}});
    error.clear();
    EXPECT_FALSE(CollectShaderSourceInventory({cppHeader}, inv, error));
    EXPECT_FALSE(error.empty());

    const fs::path badExt = WriteShaderModule(tmp.root / "bad_ext", "ext", {{"ext/Note.txt", "nope\n"}});
    error.clear();
    EXPECT_FALSE(CollectShaderSourceInventory({badExt}, inv, error));
    EXPECT_FALSE(error.empty());

    // 4. Empty inventory (no configs, or shader root with zero files).
    error.clear();
    EXPECT_FALSE(CollectShaderSourceInventory({}, inv, error));
    EXPECT_FALSE(error.empty());

    const fs::path emptyMod = WriteShaderModule(tmp.root / "empty_mod", "empty_mod", {});
    error.clear();
    EXPECT_FALSE(CollectShaderSourceInventory({emptyMod}, inv, error));
    EXPECT_FALSE(error.empty());

    // 5. Zero shader roots or duplicate shader roots in one config.
    const fs::path zeroRootsCfg = tmp.root / "zero_roots/plugin.json";
    ASSERT_TRUE(sky_test::WriteTextFile(zeroRootsCfg, R"({"resources": {"owner": "zero", "roots": []}})"));
    error.clear();
    EXPECT_FALSE(CollectShaderSourceInventory({zeroRootsCfg}, inv, error));
    EXPECT_FALSE(error.empty());

    const fs::path twoRootsDir = tmp.root / "two_roots";
    ASSERT_TRUE(sky_test::WriteTextFile(twoRootsDir / "r1/two/A.slang", "// a\n"));
    ASSERT_TRUE(sky_test::WriteTextFile(twoRootsDir / "r2/two/B.slang", "// b\n"));
    const fs::path twoRootsCfg = twoRootsDir / "plugin.json";
    ASSERT_TRUE(sky_test::WriteTextFile(
        twoRootsCfg,
        R"({"resources":{"owner":"two","roots":[{"kind":"shader","path":"r1"},{"kind":"shader","path":"r2"}]}})"));
    error.clear();
    EXPECT_FALSE(CollectShaderSourceInventory({twoRootsCfg}, inv, error));
    EXPECT_FALSE(error.empty());

    // 6. Escaping shader root path ("../escape").
    ASSERT_TRUE(sky_test::WriteTextFile(tmp.root / "escape/esc/A.slang", "// e\n"));
    const fs::path escCfg = WriteShaderModule(tmp.root / "esc_mod", "esc", {}, {}, {}, {}, "plugin.json", {}, "../escape");
    error.clear();
    EXPECT_FALSE(CollectShaderSourceInventory({escCfg}, inv, error));
    EXPECT_FALSE(error.empty());

    // 7. Case-colliding files inside same owner (only exercised on case-sensitive filesystems).
    const fs::path caseDir = tmp.root / "case_probe/assets/shaders/cc";
    ASSERT_TRUE(sky_test::WriteTextFile(caseDir / "Foo.slang", "// upper\n"));
    ASSERT_TRUE(sky_test::WriteTextFile(caseDir / "foo.slang", "// lower\n"));
    std::string probeText;
    if (sky_test::ReadTextFile(caseDir / "Foo.slang", probeText) && probeText == "// upper\n") {
        const fs::path ccCfg = tmp.root / "case_probe/plugin.json";
        ASSERT_TRUE(sky_test::WriteTextFile(
            ccCfg,
            R"({"resources":{"owner":"cc","roots":[{"kind":"shader","path":"assets/shaders"}]}})"));
        error.clear();
        EXPECT_FALSE(CollectShaderSourceInventory({ccCfg}, inv, error));
        EXPECT_FALSE(error.empty());
    }
}

TEST(StageBFrameworkBlindTest, ShaderSourceStagerIncludeRootsDependenciesAndAmbiguousAliases)
{
    const sky_test::ScopedTempDir tmp("stageb_stager_deps");
    StagedShaderInventory         inv;
    std::string                   error;

    // Independent modules with identically named helper headers under their own includeRoots are ALLOWED.
    const fs::path modA = WriteShaderModule(tmp.root / "a", "a", {{"a/include/Helper.slangh", "// a\n"}}, {}, {"a/include"});
    const fs::path modB = WriteShaderModule(tmp.root / "b", "b", {{"b/include/Helper.slangh", "// b\n"}}, {}, {"b/include"});
    ASSERT_TRUE(CollectShaderSourceInventory({modA, modB}, inv, error)) << error;

    // Direct consumer depending on both A and B sees ambiguous "Helper.slangh" -> REJECTED.
    const fs::path modC = WriteShaderModule(tmp.root / "c", "c", {{"c/Main.slang", "// c\n"}}, {"a", "b"});
    error.clear();
    EXPECT_FALSE(CollectShaderSourceInventory({modA, modB, modC}, inv, error));
    EXPECT_FALSE(error.empty());

    // Transitive dependency alias collision (d -> mid -> b, and d -> a) with case-insensitive collision -> REJECTED.
    const fs::path modBci = WriteShaderModule(tmp.root / "b_ci", "b_ci", {{"b_ci/inc/helper.slangh", "// b\n"}}, {}, {"b_ci/inc"});
    const fs::path modMid = WriteShaderModule(tmp.root / "mid", "mid", {{"mid/M.slang", "// m\n"}}, {"b_ci"});
    const fs::path modD   = WriteShaderModule(tmp.root / "d", "d", {{"d/D.slang", "// d\n"}}, {"a", "mid"});
    error.clear();
    EXPECT_FALSE(CollectShaderSourceInventory({modA, modBci, modMid, modD}, inv, error));
    EXPECT_FALSE(error.empty());

    // Self-cycle and 2-node cycle rejected.
    const fs::path selfCyc = WriteShaderModule(tmp.root / "self", "self", {{"self/S.slang", "// s\n"}}, {"self"});
    error.clear();
    EXPECT_FALSE(CollectShaderSourceInventory({selfCyc}, inv, error));
    EXPECT_FALSE(error.empty());

    const fs::path cyc1 = WriteShaderModule(tmp.root / "cyc1", "cyc1", {{"cyc1/A.slang", "// a\n"}}, {"cyc2"});
    const fs::path cyc2 = WriteShaderModule(tmp.root / "cyc2", "cyc2", {{"cyc2/B.slang", "// b\n"}}, {"cyc1"});
    error.clear();
    EXPECT_FALSE(CollectShaderSourceInventory({cyc1, cyc2}, inv, error));
    EXPECT_FALSE(error.empty());

    // Duplicate dependency rejected.
    const fs::path dupDep = WriteShaderModule(tmp.root / "dupdep", "dupdep", {{"dupdep/D.slang", "// d\n"}}, {"a", "a"});
    error.clear();
    EXPECT_FALSE(CollectShaderSourceInventory({modA, dupDep}, inv, error));
    EXPECT_FALSE(error.empty());

    // Invalid includeRoots: out-of-owner, escaping, duplicate, and unused (matches zero files).
    const fs::path outInc = WriteShaderModule(tmp.root / "out_inc", "out_inc", {{"out_inc/Main.slang", "// m\n"}}, {}, {"a/include"});
    error.clear();
    EXPECT_FALSE(CollectShaderSourceInventory({modA, outInc}, inv, error));
    EXPECT_FALSE(error.empty());

    const fs::path escInc = WriteShaderModule(tmp.root / "esc_inc", "esc_inc", {{"esc_inc/Main.slang", "// m\n"}}, {}, {"esc_inc/../a"});
    error.clear();
    EXPECT_FALSE(CollectShaderSourceInventory({escInc}, inv, error));
    EXPECT_FALSE(error.empty());

    const fs::path dupInc = WriteShaderModule(
        tmp.root / "dup_inc", "dup_inc", {{"dup_inc/inc/H.slangh", "// h\n"}}, {}, {"dup_inc/inc", "dup_inc/inc"});
    error.clear();
    EXPECT_FALSE(CollectShaderSourceInventory({dupInc}, inv, error));
    EXPECT_FALSE(error.empty());

    const fs::path unusedInc = WriteShaderModule(
        tmp.root / "unused_inc", "unused_inc", {{"unused_inc/Main.slang", "// m\n"}}, {}, {"unused_inc/empty_sub"});
    error.clear();
    EXPECT_FALSE(CollectShaderSourceInventory({unusedInc}, inv, error));
    EXPECT_FALSE(error.empty());
}

TEST(StageBFrameworkBlindTest, ShaderSourceStagerExportsAndOrphanedGeneratedFiles)
{
    const sky_test::ScopedTempDir tmp("stageb_stager_exports");
    StagedShaderInventory         inv;
    std::string                   error;

    // 1. Valid declared export with exact generated marker passes.
    const fs::path okDir = tmp.root / "ok_exp";
    ASSERT_TRUE(sky_test::WriteTextFile(okDir / "shaders/Pass.h", "struct Pass { int x; };\n"));
    const fs::path okCfg = WriteShaderModule(
        okDir,
        "demo",
        {
            {"demo/Pass.slangh", "// Generated from demo/Pass.h; do not edit.\nstruct Pass { int x; };\n"},
            {"demo/Main.slang", "#include \"demo/Pass.slangh\"\n"},
        },
        {},
        {},
        {{"shaders/Pass.h", "demo/Pass.h"}});
    ASSERT_TRUE(CollectShaderSourceInventory({okCfg}, inv, error)) << error;
    EXPECT_TRUE(inv.sources.contains("demo/Pass.slangh"));

    // 2. Corrupt/mismatched generated header fails closed.
    const fs::path badHdrDir = tmp.root / "bad_hdr";
    ASSERT_TRUE(sky_test::WriteTextFile(badHdrDir / "shaders/Pass.h", "struct Pass {};\n"));
    const fs::path badHdrCfg = WriteShaderModule(
        badHdrDir,
        "demo",
        {{"demo/Pass.slangh", "// Generated from demo/Wrong.h; do not edit.\nstruct Pass {};\n"}},
        {},
        {},
        {{"shaders/Pass.h", "demo/Pass.h"}});
    error.clear();
    EXPECT_FALSE(CollectShaderSourceInventory({badHdrCfg}, inv, error));
    EXPECT_FALSE(error.empty());

    // 3. Declared export with missing generated .slangh fails closed.
    const fs::path missGenDir = tmp.root / "miss_gen";
    ASSERT_TRUE(sky_test::WriteTextFile(missGenDir / "shaders/Pass.h", "struct Pass {};\n"));
    const fs::path missGenCfg = WriteShaderModule(
        missGenDir,
        "demo",
        {{"demo/Main.slang", "// main\n"}},
        {},
        {},
        {{"shaders/Pass.h", "demo/Pass.h"}});
    error.clear();
    EXPECT_FALSE(CollectShaderSourceInventory({missGenCfg}, inv, error));
    EXPECT_FALSE(error.empty());

    // 4. Declared export with missing or escaping source header fails closed.
    const fs::path missSrcCfg = WriteShaderModule(
        tmp.root / "miss_src",
        "demo",
        {{"demo/Pass.slangh", "// Generated from demo/Pass.h; do not edit.\n"}},
        {},
        {},
        {{"shaders/Missing.h", "demo/Pass.h"}});
    error.clear();
    EXPECT_FALSE(CollectShaderSourceInventory({missSrcCfg}, inv, error));
    EXPECT_FALSE(error.empty());

    ASSERT_TRUE(sky_test::WriteTextFile(tmp.root / "outside.h", "struct O {};\n"));
    const fs::path escSrcCfg = WriteShaderModule(
        tmp.root / "esc_src",
        "demo",
        {{"demo/Pass.slangh", "// Generated from demo/Pass.h; do not edit.\n"}},
        {},
        {},
        {{"../outside.h", "demo/Pass.h"}});
    error.clear();
    EXPECT_FALSE(CollectShaderSourceInventory({escSrcCfg}, inv, error));
    EXPECT_FALSE(error.empty());

    // 5. Orphaned generated file (starts with "// Generated from " but not declared in exports) fails closed.
    const fs::path orphanCfg = WriteShaderModule(
        tmp.root / "orphan_gen",
        "demo",
        {{"demo/Stale.slangh", "// Generated from demo/Stale.h; do not edit.\nstruct Stale {};\n"}});
    error.clear();
    EXPECT_FALSE(CollectShaderSourceInventory({orphanCfg}, inv, error));
    EXPECT_FALSE(error.empty());
}

TEST(StageBFrameworkBlindTest, ShaderSourceStagerRejectsTamperedPreexistingManifestPaths)
{
    const sky_test::ScopedTempDir tmp("stageb_stager_tamper");
    const fs::path                cfgA = WriteShaderModule(tmp.root / "a", "a", {{"a/Main.slang", "// a\n"}});
    const fs::path                dest = tmp.root / "stage";

    ASSERT_TRUE(sky_test::WriteTextFile(tmp.root / "victim.txt", "do-not-delete"));
    ASSERT_TRUE(sky_test::WriteTextFile(
        dest / "shader-sources.json",
        R"({"version":1,"modules":[{"owner":"evil","dependencies":[],"includeRoots":[],"files":["../victim.txt"]}]})"));

    std::string error;
    EXPECT_FALSE(StageShaderSourceInventory({cfgA}, dest, error));
    EXPECT_FALSE(error.empty());

    std::string victim;
    ASSERT_TRUE(sky_test::ReadTextFile(tmp.root / "victim.txt", victim));
    EXPECT_EQ(victim, "do-not-delete");
}

TEST(StageBFrameworkBlindTest, ShaderSourceStagerRejectsSymlinksInSourceAndDestination)
{
    const sky_test::ScopedTempDir tmp("stageb_stager_symlink");

    // Probe symlink capability first (Windows unprivileged shells may deny symlink creation).
    const fs::path targetFile = tmp.root / "target.slang";
    ASSERT_TRUE(sky_test::WriteTextFile(targetFile, "// external\n"));
    std::error_code ec;
    const fs::path  probeLink = tmp.root / "probe_link.slang";
    fs::create_symlink(targetFile, probeLink, ec);
    if (ec) {
        GTEST_SKIP() << "Symlink creation unavailable without elevation on this host: " << ec.message();
    }

    // 1. Symlinked shader file inside shader root must be rejected.
    const fs::path symModDir = tmp.root / "sym_mod";
    const fs::path symCfg    = WriteShaderModule(symModDir, "sym", {{"sym/Real.slang", "// real\n"}});
    fs::create_symlink(targetFile, symModDir / "assets/shaders/sym/Linked.slang", ec);
    ASSERT_FALSE(ec);

    StagedShaderInventory inv;
    std::string           error;
    EXPECT_FALSE(CollectShaderSourceInventory({symCfg}, inv, error));
    EXPECT_FALSE(error.empty());

    // 2. Symlinked destination directory must be rejected.
    const fs::path cleanCfg   = WriteShaderModule(tmp.root / "clean", "clean", {{"clean/Main.slang", "// ok\n"}});
    const fs::path realDest   = tmp.root / "real_dest";
    const fs::path linkedDest = tmp.root / "linked_dest";
    fs::create_directories(sky::ToNativeFsPath(realDest), ec);
    ASSERT_FALSE(ec);
    fs::create_directory_symlink(realDest, linkedDest, ec);
    if (!ec) {
        error.clear();
        EXPECT_FALSE(StageShaderSourceInventory({cleanCfg}, linkedDest, error));
        EXPECT_FALSE(error.empty());
        EXPECT_FALSE(fs::exists(sky::ToNativeFsPath(realDest / "shader-sources.json")));
    }
}

TEST(StageBFrameworkBlindTest, StageProjectShaderSourcesEndToEndComposition)
{
    const sky_test::ScopedTempDir tmp("stageb_stage_project");
    const fs::path                engineDir  = tmp.root / "engine";
    const fs::path                projectDir = tmp.root / "project";
    const fs::path                destDir    = tmp.root / "out_shaders";

    WriteShaderModule(engineDir / "engine/aurora", "aurora", {{"aurora/Base.slang", "// base\r\n"}}, {}, {}, {}, "resources.json");
    WriteShaderModule(engineDir / "plugins/terrain", "terrain", {{"terrain/Ground.slang", "// ground\n"}}, {"aurora"}, {}, {}, "plugin.json", {"Terrain.AuroraRender"});
    WriteShaderModule(projectDir / "custom", "custom", {{"custom/Effect.slang", "// effect\r\n"}}, {"aurora"}, {}, {}, "resources.json");

    ASSERT_TRUE(sky_test::WriteTextFile(
        engineDir / "configs/modules_game.json",
        R"({"modules": [{"name": "Terrain.AuroraRender"}]})"));

    ProjectDescriptor project;
    project.name            = "StageDemo";
    project.filePath        = (projectDir / "StageDemo.skyproj").string();
    project.resourceModules = {"custom/resources.json"};
    project.plugins         = {ProjectEntryRef{"terrain", false, true, ""}}; // disabled!

    std::string error;
    ASSERT_TRUE(StageProjectShaderSources(engineDir, project, destDir, error)) << error;
    EXPECT_TRUE(error.empty());

    std::string content;
    ASSERT_TRUE(sky_test::ReadTextFile(destDir / "aurora/Base.slang", content));
    EXPECT_EQ(content, "// base\n");
    ASSERT_TRUE(sky_test::ReadTextFile(destDir / "custom/Effect.slang", content));
    EXPECT_EQ(content, "// effect\n");
    EXPECT_FALSE(fs::exists(sky::ToNativeFsPath(destDir / "terrain/Ground.slang")));
    EXPECT_TRUE(fs::exists(sky::ToNativeFsPath(destDir / "shader-sources.json")));

    // Re-enabling terrain via explicit override manifest stages terrain cleanly.
    project.plugins.clear();
    const fs::path overrideManifest = tmp.root / "with_terrain.json";
    ASSERT_TRUE(sky_test::WriteTextFile(overrideManifest, R"({"modules": [{"name": "Terrain.AuroraRender"}]})"));
    ASSERT_TRUE(StageProjectShaderSources(engineDir, project, destDir, error, overrideManifest)) << error;
    EXPECT_TRUE(fs::exists(sky::ToNativeFsPath(destDir / "terrain/Ground.slang")));
}

// ---------------------------------------------------------------------------
// 5. Shared ProjectResourceDiscovery Platform, Project/Preset & Target Helpers
// ---------------------------------------------------------------------------

TEST(StageBFrameworkBlindTest, IsKnownPlatformNameAndFindPrimarySkyproj)
{
    for (const std::string_view plat : {"windows", "macos", "ios", "android", "linux", "harmonyos"}) {
        EXPECT_TRUE(IsKnownPlatformName(plat)) << "Expected known platform: " << plat;
    }
    for (const std::string_view bad : {"", "unknown", "playstation", "win32", "darwin"}) {
        EXPECT_FALSE(IsKnownPlatformName(bad)) << "Expected unknown platform: " << bad;
    }

    const sky_test::ScopedTempDir tmp("stageb_find_skyproj");
    fs::path                      found;

    // Nonexistent and empty directories return false.
    EXPECT_FALSE(FindPrimarySkyproj(tmp.root / "missing", found));
    const fs::path emptyDir = tmp.root / "empty";
    std::error_code ec;
    fs::create_directories(sky::ToNativeFsPath(emptyDir), ec);
    ASSERT_FALSE(ec);
    EXPECT_FALSE(FindPrimarySkyproj(emptyDir, found));

    // Nested .skyproj inside a subdirectory must NOT be picked up as primary.
    ASSERT_TRUE(sky_test::WriteTextFile(emptyDir / "sub/Nested.skyproj", R"({"name":"Nested"})"));
    EXPECT_FALSE(FindPrimarySkyproj(emptyDir, found));

    // Single top-level .skyproj is discovered cleanly.
    const fs::path singleDir = tmp.root / "MyGame";
    ASSERT_TRUE(sky_test::WriteTextFile(singleDir / "MyGame.skyproj", R"({"name":"MyGame"})"));
    ASSERT_TRUE(FindPrimarySkyproj(singleDir, found));
    EXPECT_EQ(found.filename().string(), "MyGame.skyproj");
}

TEST(StageBFrameworkBlindTest, LoadProjectExportPresetAndLoadProjectAndPreset)
{
    const sky_test::ScopedTempDir tmp("stageb_load_preset");
    const fs::path                projectDir = tmp.root / "DemoProj";
    ASSERT_TRUE(sky_test::WriteTextFile(projectDir / "DemoProj.skyproj", R"({"name":"DemoProj","defaultScene":"scenes/main.world"})"));

    // Missing export_presets.json fails closed for LoadProjectExportPreset.
    ExportPreset preset;
    std::string  error;
    EXPECT_FALSE(LoadProjectExportPreset(projectDir, "android-ship", preset, error));
    EXPECT_FALSE(error.empty());

    // LoadProjectAndPreset with empty presetName loads project without requiring export_presets.json.
    ProjectDescriptor loadedProj;
    bool              hasProject = false;
    bool              hasPreset  = false;
    error.clear();
    ASSERT_TRUE(LoadProjectAndPreset(projectDir, "", loadedProj, hasProject, preset, hasPreset, error)) << error;
    EXPECT_TRUE(hasProject);
    EXPECT_FALSE(hasPreset);
    EXPECT_EQ(loadedProj.name, "DemoProj");

    // Write valid export_presets.json and verify both helpers load the named preset.
    ASSERT_TRUE(sky_test::WriteTextFile(
        projectDir / "export_presets.json",
        R"([
            {
                "name": "android-ship",
                "platform": "android",
                "cookTarget": "AndroidLow",
                "shaderTargets": ["vulkan"],
                "shaderEnvironments": {
                    "vulkan": {
                        "profile": "spirv_1_5",
                        "minimumVersion": 10500
                    }
                }
            }
        ])"));

    error.clear();
    ASSERT_TRUE(LoadProjectExportPreset(projectDir, "android-ship", preset, error)) << error;
    EXPECT_EQ(preset.name, "android-ship");
    EXPECT_EQ(preset.platform, "android");
    EXPECT_EQ(preset.cookTarget, "AndroidLow");
    EXPECT_EQ(preset.shaderTargets, (std::vector<std::string>{"vulkan"}));

    // Unknown preset fails closed.
    error.clear();
    EXPECT_FALSE(LoadProjectExportPreset(projectDir, "does-not-exist", preset, error));
    EXPECT_FALSE(error.empty());

    // LoadProjectAndPreset loads both project and preset together.
    loadedProj = ProjectDescriptor{};
    preset     = ExportPreset{};
    hasProject = false;
    hasPreset  = false;
    error.clear();
    ASSERT_TRUE(LoadProjectAndPreset(projectDir, "android-ship", loadedProj, hasProject, preset, hasPreset, error)) << error;
    EXPECT_TRUE(hasProject);
    EXPECT_TRUE(hasPreset);
    EXPECT_EQ(loadedProj.name, "DemoProj");
    EXPECT_EQ(preset.name, "android-ship");

    // Project dir with NO .skyproj and empty presetName succeeds with hasProject=false, hasPreset=false.
    const fs::path bareDir = tmp.root / "BareDir";
    std::error_code ec;
    fs::create_directories(sky::ToNativeFsPath(bareDir), ec);
    ASSERT_FALSE(ec);
    hasProject = true;
    hasPreset  = true;
    error.clear();
    ASSERT_TRUE(LoadProjectAndPreset(bareDir, "", loadedProj, hasProject, preset, hasPreset, error)) << error;
    EXPECT_FALSE(hasProject);
    EXPECT_FALSE(hasPreset);

    // Corrupt .skyproj fails closed.
    const fs::path badProjDir = tmp.root / "BadProj";
    ASSERT_TRUE(sky_test::WriteTextFile(badProjDir / "BadProj.skyproj", "{corrupt-json"));
    error.clear();
    EXPECT_FALSE(LoadProjectAndPreset(badProjDir, "", loadedProj, hasProject, preset, hasPreset, error));
    EXPECT_FALSE(error.empty());

    // Corrupt export_presets.json fails closed.
    ASSERT_TRUE(sky_test::WriteTextFile(projectDir / "export_presets.json", "[{broken"));
    error.clear();
    EXPECT_FALSE(LoadProjectExportPreset(projectDir, "android-ship", preset, error));
    EXPECT_FALSE(error.empty());
}

TEST(StageBFrameworkBlindTest, ResolveEffectiveTargetAndShadersHandlesTargetsPlatformsPresetsAndErrors)
{
    const sky_test::ScopedTempDir tmp("stageb_resolve_target");
    const fs::path                engineDir  = tmp.root / "engine";
    const fs::path                projectDir = tmp.root / "project";

    ASSERT_TRUE(sky_test::WriteTextFile(
        engineDir / "configs/cook_targets.jsonc",
        R"({
            "targets": {
                "base": { "abstract": true },
                "pc_base": { "extends": "base", "abstract": true, "shader": { "targets": ["vulkan"] } },
                "windows": { "extends": "pc_base", "shader": { "targets": ["vulkan", "d3d12"] } },
                "macos": { "extends": "pc_base", "shader": { "targets": ["metal"] } },
                "linux": { "extends": "pc_base" },
                "mobile_base": { "extends": "base", "abstract": true },
                "ios": { "extends": "mobile_base", "shader": { "targets": ["metal"] } },
                "android": { "extends": "mobile_base", "shader": { "targets": ["vulkan"], "spirv": "1.3" } },
                "harmonyos": { "extends": "mobile_base", "shader": { "targets": ["vulkan"], "spirv": "1.5" } }
            }
        })"));

    ASSERT_TRUE(sky_test::WriteTextFile(
        projectDir / "configs/cook_targets.jsonc",
        R"({
            "targets": {
                "AndroidLow": {
                    "extends": "android",
                    "shader": { "targets": ["vulkan"], "spirv": "1.4" }
                }
            }
        })"));
    ASSERT_TRUE(sky_test::WriteTextFile(projectDir / "Demo.skyproj", R"({"name":"Demo"})"));
    ASSERT_TRUE(sky_test::WriteTextFile(
        projectDir / "export_presets.json",
        R"([
            {
                "name": "android-low-preset",
                "platform": "android",
                "cookTarget": "AndroidLow",
                "shaderTargets": ["vulkan"]
            }
        ])"));

    // 1. Mixed-case custom target resolves canonical casing, inherited platform, and spirv="1.4".
    {
        ResolvedTargetAndShaders resolved;
        std::string              error;
        ASSERT_TRUE(ResolveEffectiveTargetAndShaders(engineDir, projectDir, "androidlow", "", "", {}, resolved, error)) << error;
        EXPECT_EQ(resolved.canonicalTarget, "AndroidLow");
        EXPECT_EQ(resolved.platform, "android");
        EXPECT_TRUE(resolved.isConcrete);
        EXPECT_EQ(resolved.shaderTargets, (std::vector<std::string>{"vulkan"}));
        EXPECT_EQ(resolved.spirv, "1.4");
    }

    // 2. Platform-only resolution for Windows yields default ["vulkan", "d3d12"].
    {
        ResolvedTargetAndShaders resolved;
        std::string              error;
        ASSERT_TRUE(ResolveEffectiveTargetAndShaders(engineDir, projectDir, "", "windows", "", {}, resolved, error)) << error;
        EXPECT_EQ(resolved.canonicalTarget, "windows");
        EXPECT_EQ(resolved.platform, "windows");
        EXPECT_TRUE(resolved.isConcrete);
        EXPECT_EQ(resolved.shaderTargets, (std::vector<std::string>{"vulkan", "d3d12"}));
    }

    // 3. Explicit shaderTargets overrides platform defaults.
    {
        ResolvedTargetAndShaders resolved;
        std::string              error;
        ASSERT_TRUE(
            ResolveEffectiveTargetAndShaders(engineDir, projectDir, "", "windows", "", {"vulkan"}, resolved, error))
            << error;
        EXPECT_EQ(resolved.shaderTargets, (std::vector<std::string>{"vulkan"}));
    }

    // 4. Preset-driven resolution (both loaded from disk and via preloadedPreset pointer).
    {
        ResolvedTargetAndShaders resolved;
        std::string              error;
        ASSERT_TRUE(ResolveEffectiveTargetAndShaders(engineDir, projectDir, "", "", "android-low-preset", {}, resolved, error))
            << error;
        EXPECT_EQ(resolved.canonicalTarget, "AndroidLow");
        EXPECT_EQ(resolved.platform, "android");
        EXPECT_EQ(resolved.spirv, "1.4");

        ExportPreset preloaded;
        preloaded.name          = "preloaded-win";
        preloaded.platform      = "windows";
        preloaded.shaderTargets = {"d3d12"};
        ResolvedTargetAndShaders fromPreloaded;
        error.clear();
        ASSERT_TRUE(
            ResolveEffectiveTargetAndShaders(engineDir, projectDir, "", "", "preloaded-win", {}, fromPreloaded, error, &preloaded))
            << error;
        EXPECT_EQ(fromPreloaded.platform, "windows");
        EXPECT_EQ(fromPreloaded.shaderTargets, (std::vector<std::string>{"d3d12"}));
    }

    // 5. Query semantics for unknown/abstract targets, unknown platforms, explicit platform overrides,
    //    and fail-closed behavior on structural/config errors.
    {
        // Unknown target returns true with preserved canonicalTarget, isConcrete=false, and empty shaderTargets.
        ResolvedTargetAndShaders unknownRes;
        std::string              error;
        ASSERT_TRUE(ResolveEffectiveTargetAndShaders(engineDir, projectDir, "NoSuchTarget", "", "", {}, unknownRes, error))
            << error;
        EXPECT_EQ(unknownRes.canonicalTarget, "NoSuchTarget");
        EXPECT_FALSE(unknownRes.isConcrete);
        EXPECT_TRUE(unknownRes.shaderTargets.empty());

        // Abstract target returns true with isConcrete=false and empty shaderTargets.
        ResolvedTargetAndShaders abstractRes;
        error.clear();
        ASSERT_TRUE(ResolveEffectiveTargetAndShaders(engineDir, projectDir, "mobile_base", "", "", {}, abstractRes, error))
            << error;
        EXPECT_EQ(abstractRes.canonicalTarget, "mobile_base");
        EXPECT_FALSE(abstractRes.isConcrete);
        EXPECT_TRUE(abstractRes.shaderTargets.empty());

        // Unknown platform returns true with lowercased platform, isConcrete=false, and empty shaderTargets.
        ResolvedTargetAndShaders bogusPlatRes;
        error.clear();
        ASSERT_TRUE(ResolveEffectiveTargetAndShaders(engineDir, projectDir, "", "Bogus_OS", "", {}, bogusPlatRes, error))
            << error;
        EXPECT_EQ(bogusPlatRes.platform, "bogus_os");
        EXPECT_FALSE(bogusPlatRes.isConcrete);
        EXPECT_TRUE(bogusPlatRes.shaderTargets.empty());

        // Explicit requestedPlatform overrides target-inherited platform.
        ResolvedTargetAndShaders overridePlatRes;
        error.clear();
        ASSERT_TRUE(
            ResolveEffectiveTargetAndShaders(engineDir, projectDir, "AndroidLow", "ios", "", {}, overridePlatRes, error))
            << error;
        EXPECT_EQ(overridePlatRes.canonicalTarget, "AndroidLow");
        EXPECT_EQ(overridePlatRes.platform, "ios");

        // Structural/config errors (nonexistent projectDir, unknown presetName, cyclic cook_targets.jsonc) fail closed.
        ResolvedTargetAndShaders errRes;
        error.clear();
        EXPECT_FALSE(
            ResolveEffectiveTargetAndShaders(engineDir, tmp.root / "does_not_exist", "windows", "", "", {}, errRes, error));
        EXPECT_FALSE(error.empty());

        error.clear();
        EXPECT_FALSE(
            ResolveEffectiveTargetAndShaders(engineDir, projectDir, "", "", "nonexistent-preset", {}, errRes, error));
        EXPECT_FALSE(error.empty());

        const fs::path cyclicProject = tmp.root / "cyclic_project";
        ASSERT_TRUE(sky_test::WriteTextFile(
            cyclicProject / "configs/cook_targets.jsonc",
            R"({"targets":{"A":{"extends":"B"},"B":{"extends":"A"}}})"));
        error.clear();
        EXPECT_FALSE(ResolveEffectiveTargetAndShaders(engineDir, cyclicProject, "A", "", "", {}, errRes, error));
        EXPECT_FALSE(error.empty());
    }
}
