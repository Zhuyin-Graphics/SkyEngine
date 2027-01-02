//
// Blind specification tests for Stage B Aurora AssetTool extensions:
// - CreateAuroraPackageContributor() (Name, HandlesSubsystem, HandlesSourceExtension, ValidateSubsystem,
//   PackageContributorRegistry integration)
// - CreateAuroraShaderUsageCommand() (Name, TriggerToken, Mode, SupportsPostCookChaining,
//   CLI validation fail-closed, v3 usage + v2 distribution round-trip, material projection, editor bundle filter,
//   cookedDir & resolvedCookTarget post-cook fallback, spirv overrides & malformed rejection,
//   preset.shaderEnvironments overrides, duplicate/unknown material options, AssetToolCommandRegistry integration)
//

#include "CoreTestHelpers.h"

#include <aurora/adaptor/assets/AuroraAssetToolExtensions.h>
#include <aurora/rhi/ShaderArtifact.h>
#include <aurora/shader/ShaderCacheStore.h>
#include <aurora/shader/ShaderDistribution.h>
#include <aurora/shader/ShaderUsage.h>
#include <core/file/FileSystem.h>
#include <framework/asset/AssetCatalog.h>
#include <framework/asset/AssetToolExtensions.h>

#include <gtest/gtest.h>

#include <array>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

using namespace sky;
using namespace sky::aurora;

namespace {

    namespace fs = std::filesystem;

    constexpr const char *kEngineCookTargetsJsonc = R"({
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
    })";

    class ScopedContributorRegistration {
    public:
        explicit ScopedContributorRegistration(std::shared_ptr<IPackageContributor> inContrib) : contrib(std::move(inContrib))
        {
            registered = PackageContributorRegistry::Get()->RegisterContributor(contrib);
        }

        ~ScopedContributorRegistration()
        {
            if (registered && contrib) {
                (void)PackageContributorRegistry::Get()->UnregisterContributor(contrib);
            }
        }

        ScopedContributorRegistration(const ScopedContributorRegistration &)            = delete;
        ScopedContributorRegistration &operator=(const ScopedContributorRegistration &) = delete;

        bool Registered() const
        {
            return registered;
        }

    private:
        std::shared_ptr<IPackageContributor> contrib;
        bool                                 registered = false;
    };

    class ScopedCommandRegistration {
    public:
        explicit ScopedCommandRegistration(std::shared_ptr<IAssetToolCommand> inCmd) : cmd(std::move(inCmd))
        {
            registered = AssetToolCommandRegistry::Get()->RegisterCommand(cmd);
        }

        ~ScopedCommandRegistration()
        {
            if (registered && cmd) {
                (void)AssetToolCommandRegistry::Get()->UnregisterCommand(cmd);
            }
        }

        ScopedCommandRegistration(const ScopedCommandRegistration &)            = delete;
        ScopedCommandRegistration &operator=(const ScopedCommandRegistration &) = delete;

        bool Registered() const
        {
            return registered;
        }

    private:
        std::shared_ptr<IAssetToolCommand> cmd;
        bool                               registered = false;
    };

    void WriteValidDistribution(const fs::path                                          &dir,
                                ShaderPlatform                                           platform,
                                const std::vector<std::pair<std::string, ShaderTarget>> &targets,
                                bool                                                     writeIndices = true)
    {
        ShaderDistributionManifest manifest;
        manifest.formatVersion = SHADER_DISTRIBUTION_FORMAT_VERSION;
        manifest.platform      = platform;
        for (const auto &[name, target] : targets) {
            manifest.targets.push_back(name);
            manifest.environments[name] = DefaultShaderEnvironment(target, platform);
        }

        ASSERT_TRUE(sky_test::WriteTextFile(dir / "distribution.json", SerializeShaderDistributionJson(manifest)));

        if (writeIndices) {
            const ShaderCacheIndex emptyIdx;
            const auto             indexBytes = EncodeIndex(emptyIdx);
            for (const auto &[name, target] : targets) {
                (void)target;
                ASSERT_TRUE(sky_test::WriteRawBytes(dir / name / "index.bin", indexBytes));
            }
        }
    }

    void WriteStagedSources(const fs::path                                         &sourcesDir,
                            const std::string                                      &owner,
                            const std::vector<std::pair<std::string, std::string>> &files)
    {
        std::string filesJson = "[";
        for (size_t i = 0; i < files.size(); ++i) {
            ASSERT_TRUE(sky_test::WriteTextFile(sourcesDir / files[i].first, files[i].second));
            if (i > 0u) {
                filesJson += ", ";
            }
            filesJson += "\"" + files[i].first + "\"";
        }
        filesJson += "]";

        const std::string manifest =
            "{\n"
            "  \"version\": 1,\n"
            "  \"modules\": [\n"
            "    {\n"
            "      \"owner\": \"" + owner + "\",\n"
            "      \"dependencies\": [],\n"
            "      \"includeRoots\": [],\n"
            "      \"files\": " + filesJson + "\n"
            "    }\n"
            "  ]\n"
            "}\n";
        ASSERT_TRUE(sky_test::WriteTextFile(sourcesDir / "shader-sources.json", manifest));
    }

    PackageSubsystemContext MakeShaderSubCtx(const FileSystemPtr &fsObj,
                                             std::string_view     expectedPlatform,
                                             bool                 verifyFiles = true,
                                             bool                 shipping    = false)
    {
        PackageSubsystemContext ctx;
        ctx.logicalPrefix    = "products/shaders";
        ctx.fs               = fsObj;
        ctx.expectedPlatform = expectedPlatform;
        ctx.verifyFiles      = verifyFiles;
        ctx.shipping         = shipping;
        return ctx;
    }

    struct MinimalEmitFixture {
        sky_test::ScopedTempDir tmp;
        fs::path                engineDir;
        fs::path                projectDir;
        fs::path                cookedDir;
        fs::path                sourcesDir;
        fs::path                outDir;

        explicit MinimalEmitFixture(std::string_view prefix)
            : tmp(prefix),
              engineDir(tmp.root / "engine"),
              projectDir(tmp.root / "project"),
              cookedDir(tmp.root / "cooked"),
              sourcesDir(tmp.root / "sources"),
              outDir(tmp.root / "out")
        {
            std::error_code ec;
            fs::create_directories(sky::ToNativeFsPath(engineDir / "engine"), ec);
            fs::create_directories(sky::ToNativeFsPath(projectDir / "configs"), ec);
            fs::create_directories(sky::ToNativeFsPath(projectDir / "assets/shaders"), ec);
            fs::create_directories(sky::ToNativeFsPath(cookedDir), ec);
            fs::create_directories(sky::ToNativeFsPath(outDir), ec);

            EXPECT_TRUE(sky_test::WriteTextFile(engineDir / "configs/cook_targets.jsonc", kEngineCookTargetsJsonc));
            EXPECT_TRUE(sky_test::WriteTextFile(projectDir / "Demo.skyproj", R"({"name":"Demo","plugins":[]})"));

            const auto cookedFs = NativeFileSystem::Create(FilePath(cookedDir));
            if (cookedFs) {
                (void)AssetCatalog::SaveAtomic(cookedFs, AssetCatalog{});
            }
        }

        AssetToolCommandContext MakeBaseContext(std::string_view                platform,
                                                const std::vector<std::string> &targets,
                                                std::string_view                outStem,
                                                bool                            includeDistOut   = true,
                                                bool                            includeCookedDir = false) const
        {
            AssetToolCommandContext ctx;
            ctx.engineDir  = engineDir;
            ctx.projectDir = projectDir;
            ctx.args       = {
                "--emit-shader-usage",
                (outDir / (std::string(outStem) + "_usage.json")).string(),
                "--shader-sources",
                sourcesDir.string(),
                "--engine",
                engineDir.string(),
                "--project",
                projectDir.string(),
            };
            if (includeDistOut) {
                ctx.args.emplace_back("--distribution-out");
                ctx.args.emplace_back((outDir / (std::string(outStem) + "_dist.json")).string());
            }
            if (includeCookedDir) {
                ctx.args.emplace_back("--cooked");
                ctx.args.emplace_back(cookedDir.string());
            }
            if (!platform.empty()) {
                ctx.args.emplace_back("--platform");
                ctx.args.emplace_back(std::string(platform));
            }
            for (const auto &t : targets) {
                ctx.args.emplace_back("--shader-target");
                ctx.args.emplace_back(t);
            }
            return ctx;
        }
    };

} // namespace

TEST(StageBAuroraHookBlindTest, PackageContributorMetadataAndValidateSubsystemChecks)
{
    const auto contributor = CreateAuroraPackageContributor();
    ASSERT_NE(contributor, nullptr);

    EXPECT_EQ(contributor->Name(), "aurora.shaders");
    EXPECT_TRUE(contributor->HandlesSubsystem("products/shaders"));
    EXPECT_FALSE(contributor->HandlesSubsystem("products/audio"));
    EXPECT_FALSE(contributor->HandlesSubsystem(""));
    EXPECT_FALSE(contributor->HandlesSourceExtension(".world"));
    EXPECT_FALSE(contributor->HandlesSourceExtension(".slang"));

    // 1. Null filesystem fails closed.
    {
        const auto st = contributor->ValidateSubsystem(MakeShaderSubCtx(FileSystemPtr{}, "ios", true));
        EXPECT_FALSE(static_cast<bool>(st));
        EXPECT_FALSE(st.message.empty());
    }

    const sky_test::ScopedTempDir tmp("stageb_aurora_contrib_dist");

    // 2. Missing distribution.json fails closed.
    {
        const auto emptyFs = NativeFileSystem::Create(FilePath(tmp.root / "empty"));
        ASSERT_NE(emptyFs, nullptr);
        const auto st = contributor->ValidateSubsystem(MakeShaderSubCtx(emptyFs, "ios", true));
        EXPECT_FALSE(static_cast<bool>(st));
        EXPECT_FALSE(st.message.empty());
    }

    // 3. Corrupt JSON distribution.json fails closed.
    {
        const fs::path corruptDir = tmp.root / "corrupt_json";
        ASSERT_TRUE(sky_test::WriteTextFile(corruptDir / "distribution.json", "{not-json"));
        const auto fsObj = NativeFileSystem::Create(FilePath(corruptDir));
        const auto st    = contributor->ValidateSubsystem(MakeShaderSubCtx(fsObj, "ios", false));
        EXPECT_FALSE(static_cast<bool>(st));
        EXPECT_FALSE(st.message.empty());
    }

    // 4. Legacy v1 distribution.json rejected (both omitted formatVersion and explicit formatVersion=1).
    {
        const fs::path v1Dir = tmp.root / "legacy_v1";
        ASSERT_TRUE(sky_test::WriteTextFile(v1Dir / "distribution.json", R"({"targets":["metal"]})"));
        const auto fsObj = NativeFileSystem::Create(FilePath(v1Dir));
        const auto st    = contributor->ValidateSubsystem(MakeShaderSubCtx(fsObj, "ios", false));
        EXPECT_FALSE(static_cast<bool>(st));
        EXPECT_FALSE(st.message.empty());

        ASSERT_TRUE(sky_test::WriteTextFile(
            v1Dir / "distribution.json",
            R"({"formatVersion":1,"platform":"ios","targets":["metal"]})"));
        const auto st2 = contributor->ValidateSubsystem(MakeShaderSubCtx(fsObj, "ios", false));
        EXPECT_FALSE(static_cast<bool>(st2));
        EXPECT_FALSE(st2.message.empty());
    }

    // 5. Valid v2 iOS distribution with valid metal/index.bin.
    {
        const fs::path iosDir = tmp.root / "valid_ios";
        WriteValidDistribution(iosDir, ShaderPlatform::IOS, {{"metal", ShaderTarget::MSL}}, true);
        const auto fsObj = NativeFileSystem::Create(FilePath(iosDir));

        // Platform mismatch ("ios" vs "macos") rejected.
        const auto mismatch = contributor->ValidateSubsystem(MakeShaderSubCtx(fsObj, "macos", true));
        EXPECT_FALSE(static_cast<bool>(mismatch));
        EXPECT_FALSE(mismatch.message.empty());

        // Unknown expectedPlatform rejected.
        const auto unknownPlat = contributor->ValidateSubsystem(MakeShaderSubCtx(fsObj, "bogus_platform", true));
        EXPECT_FALSE(static_cast<bool>(unknownPlat));
        EXPECT_FALSE(unknownPlat.message.empty());

        // Matching platform accepted.
        const auto match = contributor->ValidateSubsystem(MakeShaderSubCtx(fsObj, "ios", true));
        EXPECT_TRUE(static_cast<bool>(match)) << match.Describe();

        // Empty expectedPlatform accepted.
        const auto anyPlat = contributor->ValidateSubsystem(MakeShaderSubCtx(fsObj, "", true));
        EXPECT_TRUE(static_cast<bool>(anyPlat)) << anyPlat.Describe();
    }

    // 6. Missing and corrupt index.bin handling with verifyFiles true vs false.
    {
        const fs::path noIdxDir = tmp.root / "missing_idx";
        WriteValidDistribution(noIdxDir, ShaderPlatform::IOS, {{"metal", ShaderTarget::MSL}}, false);
        const auto fsObj = NativeFileSystem::Create(FilePath(noIdxDir));

        const auto failMissing = contributor->ValidateSubsystem(MakeShaderSubCtx(fsObj, "ios", true));
        EXPECT_FALSE(static_cast<bool>(failMissing));
        EXPECT_FALSE(failMissing.message.empty());

        const auto okManifestOnly = contributor->ValidateSubsystem(MakeShaderSubCtx(fsObj, "ios", false));
        EXPECT_TRUE(static_cast<bool>(okManifestOnly)) << okManifestOnly.Describe();

        const std::array<uint8_t, 2> truncated = {0x0Cu, 0x00u};
        ASSERT_TRUE(sky_test::WriteRawBytes(noIdxDir / "metal/index.bin", truncated));
        EXPECT_FALSE(static_cast<bool>(contributor->ValidateSubsystem(MakeShaderSubCtx(fsObj, "ios", true))));

        const std::array<uint8_t, 8> badVersion = {0x01u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u};
        ASSERT_TRUE(sky_test::WriteRawBytes(noIdxDir / "metal/index.bin", badVersion));
        EXPECT_FALSE(static_cast<bool>(contributor->ValidateSubsystem(MakeShaderSubCtx(fsObj, "ios", true))));
    }

    // 7. Multi-target Windows distribution rejects partial missing target index.
    {
        const fs::path winDir = tmp.root / "win_multi";
        WriteValidDistribution(
            winDir,
            ShaderPlatform::WINDOWS,
            {{"vulkan", ShaderTarget::SPIRV}, {"d3d12", ShaderTarget::DXIL}},
            true);
        const auto fsObj = NativeFileSystem::Create(FilePath(winDir));
        EXPECT_TRUE(static_cast<bool>(contributor->ValidateSubsystem(MakeShaderSubCtx(fsObj, "windows", true))));

        std::error_code ec;
        fs::remove(sky::ToNativeFsPath(winDir / "d3d12/index.bin"), ec);
        ASSERT_FALSE(ec);
        EXPECT_FALSE(static_cast<bool>(contributor->ValidateSubsystem(MakeShaderSubCtx(fsObj, "windows", true))));
    }
}

TEST(StageBAuroraHookBlindTest, ShaderUsageCommandMetadataAndFailClosedCliValidation)
{
    const auto command = CreateAuroraShaderUsageCommand();
    ASSERT_NE(command, nullptr);

    EXPECT_EQ(command->Name(), "emit-shader-usage");
    EXPECT_EQ(command->TriggerToken(), "--emit-shader-usage");
    EXPECT_EQ(command->Mode(), AssetToolCommandMode::METADATA_ONLY);
    EXPECT_TRUE(command->SupportsPostCookChaining());

    MinimalEmitFixture fx("stageb_aurora_cmd_err");
    WriteStagedSources(fx.sourcesDir, "toon", {{"toon/Main.slang", "// main\n"}});
    ASSERT_TRUE(sky_test::WriteTextFile(
        fx.projectDir / "configs/shader_requirements.json",
        R"({"programs":[{"path":"toon/Main.slang","entries":[{"stage":"compute","name":"Main"}]}]})"));

    // 1. Empty context fails closed.
    {
        const AssetToolCommandContext emptyCtx;
        const auto                    st = command->Execute(emptyCtx);
        EXPECT_FALSE(static_cast<bool>(st));
        EXPECT_FALSE(st.message.empty());
    }

    // 2. Missing value after --emit-shader-usage fails closed.
    {
        AssetToolCommandContext ctx;
        ctx.engineDir  = fx.engineDir;
        ctx.projectDir = fx.projectDir;
        ctx.args       = {"--emit-shader-usage"};
        EXPECT_FALSE(static_cast<bool>(command->Execute(ctx)));
    }

    // 3. Missing or nonexistent --shader-sources fails closed.
    {
        AssetToolCommandContext ctx;
        ctx.engineDir  = fx.engineDir;
        ctx.projectDir = fx.projectDir;
        ctx.args       = {
            "--emit-shader-usage",
            (fx.outDir / "no_src_usage.json").string(),
            "--engine",
            fx.engineDir.string(),
            "--project",
            fx.projectDir.string(),
            "--platform",
            "windows",
        };
        EXPECT_FALSE(static_cast<bool>(command->Execute(ctx)));

        ctx.args.emplace_back("--shader-sources");
        ctx.args.emplace_back((fx.tmp.root / "missing_sources").string());
        EXPECT_FALSE(static_cast<bool>(command->Execute(ctx)));
    }

    // 4. Unknown platform and unrecognized CLI flag fail closed.
    {
        auto ctx = fx.MakeBaseContext("unknown_os", {"vulkan"}, "bad_plat");
        EXPECT_FALSE(static_cast<bool>(command->Execute(ctx)));

        auto badFlag = fx.MakeBaseContext("windows", {"vulkan"}, "bad_flag");
        badFlag.args.emplace_back("--completely-unknown-shader-flag");
        EXPECT_FALSE(static_cast<bool>(command->Execute(badFlag)));
    }

    // 5. Incompatible platform/target combinations fail closed without emitting distribution.
    const std::array<std::pair<std::string_view, std::string_view>, 4> badCombos = {{
        {"ios", "vulkan"},
        {"android", "metal"},
        {"linux", "d3d12"},
        {"harmonyos", "metal"},
    }};
    for (size_t i = 0; i < badCombos.size(); ++i) {
        const std::string stem = "bad_combo_" + std::to_string(i);
        auto              ctx  = fx.MakeBaseContext(badCombos[i].first, {std::string(badCombos[i].second)}, stem);
        const auto        st   = command->Execute(ctx);
        EXPECT_FALSE(static_cast<bool>(st)) << "Expected reject for " << badCombos[i].first << "/" << badCombos[i].second;
        EXPECT_FALSE(fs::exists(sky::ToNativeFsPath(fx.outDir / (stem + "_dist.json"))));
    }
}

TEST(StageBAuroraHookBlindTest, ShaderUsageCommandV3UsageV2DistributionMaterialProjectionEditorFilterAndCookTargetFallback)
{
    const auto command = CreateAuroraShaderUsageCommand();
    ASSERT_NE(command, nullptr);

    MinimalEmitFixture fx("stageb_aurora_cmd_full");
    WriteStagedSources(
        fx.sourcesDir,
        "toon",
        {
            {"toon/Req.slang", "// compute\n"},
            {"toon/Runtime.slang", "// runtime\n"},
            {"toon/EditorOnly.slang", "// editor\n"},
            {"toon/V.slang", "// vs\n"},
            {"toon/V.slang.json", R"({"sources":[],"variants":[]})"},
            {"toon/F.slang", "// fs\n"},
            {"toon/F.slang.json", R"({"sources":[{"name":"shader","width":1}],"variants":[{"key":"TEXTURED","source":"shader","type":"bool"}]})"},
        });

    // Resource modules declared in Demo.skyproj: one editor bundle (must be skipped) and one runtime bundle (must emit).
    ASSERT_TRUE(sky_test::WriteTextFile(
        fx.projectDir / "editor_res.json",
        R"({"resources":{"owner":"toon_ed","roots":[{"kind":"shader","path":"assets/shaders","bundle":"editor","programs":[{"path":"toon/EditorOnly.slang","entries":[{"stage":"compute","name":"EdMain"}]}]}]}})"));
    ASSERT_TRUE(sky_test::WriteTextFile(
        fx.projectDir / "runtime_res.json",
        R"({"resources":{"owner":"toon","roots":[{"kind":"shader","path":"assets/shaders","programs":[{"path":"toon/Runtime.slang","entries":[{"stage":"compute","name":"RunMain"}]}]}]}})"));
    ASSERT_TRUE(sky_test::WriteTextFile(
        fx.projectDir / "Demo.skyproj",
        R"({"name":"Demo","plugins":[],"resourceModules":["editor_res.json","runtime_res.json"]})"));

    ASSERT_TRUE(sky_test::WriteTextFile(
        fx.projectDir / "configs/shader_requirements.json",
        R"({
            "programs": [
                {
                    "path": "toon/Req.slang",
                    "entries": [{"stage": "compute", "name": "ReqMain"}],
                    "variants": [
                        {"SIGNED": -3, "ON": true, "UINT": 7},
                        {"SIGNED": -3, "ON": true, "UINT": 7}
                    ]
                }
            ]
        })"));

    // Authoring .mat with MaterialPropertyValue bool variant index 7 projecting onto F.slang (not V.slang).
    ASSERT_TRUE(sky_test::WriteTextFile(
        fx.projectDir / "assets/custom.mat",
        R"({
            "techniques": [{
                "tag": "opaque",
                "program": {
                    "vertex": {"relativePath": "toon/V.slang", "entry": "VSMain"},
                    "fragment": {"relativePath": "toon/F.slang", "entry": "FSMain"}
                }
            }],
            "properties": [
                {"name": "TEXTURED", "type": 10, "value": {"index": 7, "value": true}}
            ]
        })"));

    const auto ctx = fx.MakeBaseContext("windows", {"vulkan", "d3d12"}, "full", true, false);
    const auto st  = command->Execute(ctx);
    ASSERT_TRUE(static_cast<bool>(st)) << st.Describe();

    // Verify v2 distribution.json round-trips cleanly.
    std::string distText;
    ASSERT_TRUE(sky_test::ReadTextFile(fx.outDir / "full_dist.json", distText));
    ShaderDistributionManifest dist;
    std::string                parseErr;
    ASSERT_TRUE(ParseShaderDistributionJson(distText, dist, parseErr)) << parseErr;
    EXPECT_EQ(dist.formatVersion, SHADER_DISTRIBUTION_FORMAT_VERSION);
    EXPECT_EQ(dist.platform, ShaderPlatform::WINDOWS);
    EXPECT_EQ(dist.targets, (std::vector<std::string>{"vulkan", "d3d12"}));
    ASSERT_TRUE(dist.environments.contains("vulkan"));
    ASSERT_TRUE(dist.environments.contains("d3d12"));
    EXPECT_EQ(dist.environments["vulkan"].profile, "spirv_1_5");
    EXPECT_EQ(dist.environments["vulkan"].minimumVersion, 10500u);
    EXPECT_EQ(dist.environments["d3d12"].profile, "sm_6_5");
    EXPECT_EQ(dist.environments["d3d12"].minimumVersion, 60500u);

    // Verify v3 usage JSON round-trips through ShaderUsageCollector::Load.
    NativeFileSystem              outFs(FilePath(fx.outDir));
    std::vector<ShaderUsageEntry> entries;
    std::string                   loadErr;
    ASSERT_TRUE(ShaderUsageCollector::Load(outFs, "full_usage.json", entries, &loadErr)) << loadErr;

    // 4 programs (Req, Runtime, V, F) x 2 targets (vulkan, d3d12) = 8 deduplicated entries; EditorOnly must be absent.
    EXPECT_EQ(entries.size(), 8u);
    bool sawRuntime  = false;
    bool sawReq      = false;
    bool sawVertex   = false;
    bool sawFragment = false;
    bool sawEditor   = false;
    for (const auto &entry : entries) {
        if (entry.relativePath == "toon/EditorOnly.slang") {
            sawEditor = true;
        } else if (entry.relativePath == "toon/Runtime.slang") {
            sawRuntime = true;
        } else if (entry.relativePath == "toon/Req.slang") {
            sawReq = true;
            EXPECT_EQ(entry.variant.entries.size(), 3u);
        } else if (entry.relativePath == "toon/V.slang") {
            sawVertex = true;
            EXPECT_TRUE(entry.variant.entries.empty());
        } else if (entry.relativePath == "toon/F.slang") {
            sawFragment = true;
            ASSERT_EQ(entry.variant.entries.size(), 1u);
            EXPECT_EQ(entry.variant.entries[0].key.GetStr(), "TEXTURED");
            EXPECT_EQ(entry.variant.entries[0].type, ShaderVariantType::BOOL);
            EXPECT_EQ(entry.variant.entries[0].value, 1u);
        }
    }
    EXPECT_TRUE(sawRuntime);
    EXPECT_TRUE(sawReq);
    EXPECT_TRUE(sawVertex);
    EXPECT_TRUE(sawFragment);
    EXPECT_FALSE(sawEditor);

    // Emitting without --distribution-out succeeds and emits usage JSON only.
    const auto usageOnlyCtx = fx.MakeBaseContext("windows", {"vulkan"}, "usage_only", false, false);
    const auto stUsageOnly  = command->Execute(usageOnlyCtx);
    EXPECT_TRUE(static_cast<bool>(stUsageOnly)) << stUsageOnly.Describe();
    EXPECT_TRUE(fs::exists(sky::ToNativeFsPath(fx.outDir / "usage_only_usage.json")));

    // Emitting with --cooked pointing at a valid SCAT v2 catalog.bin succeeds cleanly.
    const auto cookedCtx = fx.MakeBaseContext("windows", {"vulkan"}, "with_cooked", true, true);
    const auto stCooked  = command->Execute(cookedCtx);
    EXPECT_TRUE(static_cast<bool>(stCooked)) << stCooked.Describe();
    EXPECT_TRUE(fs::exists(sky::ToNativeFsPath(fx.outDir / "with_cooked_usage.json")));
    EXPECT_TRUE(fs::exists(sky::ToNativeFsPath(fx.outDir / "with_cooked_dist.json")));

    // Post-cook chaining fallback via context.resolvedCookTarget when --target/--platform are omitted from args.
    ASSERT_TRUE(sky_test::WriteTextFile(
        fx.projectDir / "configs/cook_targets.jsonc",
        R"({"targets":{"android_vk15":{"extends":"android","shader":{"targets":["vulkan"],"spirv":"1.5"}}}})"));
    auto postCookCtx               = fx.MakeBaseContext("", {}, "post_cook", true, false);
    postCookCtx.resolvedCookTarget = "android_vk15";
    const auto stPostCook          = command->Execute(postCookCtx);
    ASSERT_TRUE(static_cast<bool>(stPostCook)) << stPostCook.Describe();

    std::string                postDistText;
    ShaderDistributionManifest postDist;
    ASSERT_TRUE(sky_test::ReadTextFile(fx.outDir / "post_cook_dist.json", postDistText));
    ASSERT_TRUE(ParseShaderDistributionJson(postDistText, postDist, parseErr)) << parseErr;
    EXPECT_EQ(postDist.platform, ShaderPlatform::ANDROID_OS);
    EXPECT_EQ(postDist.environments["vulkan"].profile, "spirv_1_5");
    EXPECT_EQ(postDist.environments["vulkan"].minimumVersion, 10500u);
}

TEST(StageBAuroraHookBlindTest, ShaderUsageCommandSpirvOverridesMalformedRejectionAndPresetOverrides)
{
    const auto command = CreateAuroraShaderUsageCommand();
    ASSERT_NE(command, nullptr);

    MinimalEmitFixture fx("stageb_aurora_cmd_spirv");
    WriteStagedSources(fx.sourcesDir, "toon", {{"toon/Main.slang", "// main\n"}});
    ASSERT_TRUE(sky_test::WriteTextFile(
        fx.projectDir / "configs/shader_requirements.json",
        R"({"programs":[{"path":"toon/Main.slang","entries":[{"stage":"compute","name":"Main"}]}]})"));

    ASSERT_TRUE(sky_test::WriteTextFile(
        fx.projectDir / "configs/cook_targets.jsonc",
        R"({
            "targets": {
                "android_vk15": { "extends": "android", "shader": { "targets": ["vulkan"], "spirv": "1.5" } },
                "android_vk13": { "extends": "android", "shader": { "targets": ["vulkan"], "spirv": "1.3" } },
                "win_vk13": { "extends": "windows", "shader": { "targets": ["vulkan"], "spirv": "1.3" } }
            }
        })"));

    // 1. Android Vulkan with spirv="1.5" -> spirv_1_5 / 10500 in both distribution & usage entries.
    {
        auto ctx = fx.MakeBaseContext("android", {"vulkan"}, "android_15");
        ctx.args.emplace_back("--target");
        ctx.args.emplace_back("android_vk15");
        const auto st = command->Execute(ctx);
        ASSERT_TRUE(static_cast<bool>(st)) << st.Describe();

        std::string                distText;
        ShaderDistributionManifest dist;
        std::string                err;
        ASSERT_TRUE(sky_test::ReadTextFile(fx.outDir / "android_15_dist.json", distText));
        ASSERT_TRUE(ParseShaderDistributionJson(distText, dist, err)) << err;
        EXPECT_EQ(dist.environments["vulkan"].profile, "spirv_1_5");
        EXPECT_EQ(dist.environments["vulkan"].minimumVersion, 10500u);

        NativeFileSystem              outFs(FilePath(fx.outDir));
        std::vector<ShaderUsageEntry> entries;
        ASSERT_TRUE(ShaderUsageCollector::Load(outFs, "android_15_usage.json", entries, &err)) << err;
        ASSERT_EQ(entries.size(), 1u);
        EXPECT_EQ(entries[0].environment.profile, "spirv_1_5");
        EXPECT_EQ(entries[0].environment.minimumVersion, 10500u);
    }

    // 2. Windows Vulkan with spirv="1.3" -> spirv_1_3 / 10300.
    {
        auto ctx = fx.MakeBaseContext("windows", {"vulkan"}, "win_13");
        ctx.args.emplace_back("--target");
        ctx.args.emplace_back("win_vk13");
        const auto st = command->Execute(ctx);
        ASSERT_TRUE(static_cast<bool>(st)) << st.Describe();

        std::string                distText;
        ShaderDistributionManifest dist;
        std::string                err;
        ASSERT_TRUE(sky_test::ReadTextFile(fx.outDir / "win_13_dist.json", distText));
        ASSERT_TRUE(ParseShaderDistributionJson(distText, dist, err)) << err;
        EXPECT_EQ(dist.environments["vulkan"].profile, "spirv_1_3");
        EXPECT_EQ(dist.environments["vulkan"].minimumVersion, 10300u);
    }

    // 3. Preset shaderEnvironments overrides take precedence over cook_targets spirv and canonicalize options.
    ASSERT_TRUE(sky_test::WriteTextFile(
        fx.projectDir / "export_presets.json",
        R"([
            {
                "name": "android-custom",
                "platform": "android",
                "cookTarget": "android_vk13",
                "shaderTargets": ["vulkan"],
                "shaderEnvironments": {
                    "vulkan": {
                        "profile": "spirv_1_5",
                        "minimumVersion": 10500,
                        "requiredCapabilities": 9,
                        "matrixLayout": 1,
                        "options": ["zeta", "alpha", "alpha"]
                    }
                }
            }
        ])"));
    {
        auto ctx = fx.MakeBaseContext("android", {"vulkan"}, "preset_ov");
        ctx.args.emplace_back("--target");
        ctx.args.emplace_back("android_vk13");
        ctx.args.emplace_back("--preset");
        ctx.args.emplace_back("android-custom");
        const auto st = command->Execute(ctx);
        ASSERT_TRUE(static_cast<bool>(st)) << st.Describe();

        std::string                distText;
        ShaderDistributionManifest dist;
        std::string                err;
        ASSERT_TRUE(sky_test::ReadTextFile(fx.outDir / "preset_ov_dist.json", distText));
        ASSERT_TRUE(ParseShaderDistributionJson(distText, dist, err)) << err;
        const auto &vkEnv = dist.environments["vulkan"];
        EXPECT_EQ(vkEnv.profile, "spirv_1_5");
        EXPECT_EQ(vkEnv.minimumVersion, 10500u);
        EXPECT_EQ(vkEnv.requiredCapabilities, 9u);
        EXPECT_EQ(static_cast<uint32_t>(vkEnv.matrixLayout), 1u);
        EXPECT_EQ(vkEnv.options, (std::vector<std::string>{"alpha", "zeta"}));
    }

    // 4. Malformed spirv strings fail closed without emitting distribution.json.
    const std::array<std::string_view, 9> badSpirvValues = {
        "1", "abc", "0.5", "1.2.3", "1.a", ".4", "1.", "-1.4", "1.4 ",
    };
    for (size_t i = 0; i < badSpirvValues.size(); ++i) {
        ASSERT_TRUE(sky_test::WriteTextFile(
            fx.projectDir / "configs/cook_targets.jsonc",
            "{\"targets\":{\"android_bad\":{\"extends\":\"android\",\"shader\":{\"targets\":[\"vulkan\"],\"spirv\":\"" +
                std::string(badSpirvValues[i]) + "\"}}}}"));
        const std::string stem = "bad_spirv_" + std::to_string(i);
        auto              ctx  = fx.MakeBaseContext("android", {"vulkan"}, stem);
        ctx.args.emplace_back("--target");
        ctx.args.emplace_back("android_bad");
        const auto st = command->Execute(ctx);
        EXPECT_FALSE(static_cast<bool>(st)) << "Malformed spirv must fail: '" << badSpirvValues[i] << "'";
        EXPECT_FALSE(st.message.empty());
        EXPECT_FALSE(fs::exists(sky::ToNativeFsPath(fx.outDir / (stem + "_dist.json"))));
    }
}

TEST(StageBAuroraHookBlindTest, ShaderUsageCommandRejectsDuplicateUnknownMaterialOptionsAndMissingShader)
{
    const auto command = CreateAuroraShaderUsageCommand();
    ASSERT_NE(command, nullptr);

    MinimalEmitFixture fx("stageb_aurora_cmd_mat_err");
    WriteStagedSources(
        fx.sourcesDir,
        "toon",
        {
            {"toon/V.slang", "// vs\n"},
            {"toon/V.slang.json", R"({"sources":[],"variants":[]})"},
            {"toon/F.slang", "// fs\n"},
            {"toon/F.slang.json", R"({"sources":[{"name":"shader","width":1}],"variants":[{"key":"TEXTURED","source":"shader","type":"bool"}]})"},
        });

    // 1. Duplicate option between program.variant and properties (bool index 7) fails closed.
    ASSERT_TRUE(sky_test::WriteTextFile(
        fx.projectDir / "assets/dup.mat",
        R"({
            "techniques": [{
                "tag": "opaque",
                "program": {
                    "vertex": {"relativePath": "toon/V.slang", "entry": "Main"},
                    "fragment": {"relativePath": "toon/F.slang", "entry": "Main"},
                    "variant": {"TEXTURED": false}
                }
            }],
            "properties": [
                {"name": "TEXTURED", "type": 10, "value": {"index": 7, "value": true}}
            ]
        })"));
    {
        const auto ctx = fx.MakeBaseContext("macos", {"vulkan"}, "dup_mat");
        const auto st  = command->Execute(ctx);
        EXPECT_FALSE(static_cast<bool>(st));
        EXPECT_FALSE(st.message.empty());
    }

    // 2. Unknown option in program.variant fails closed.
    ASSERT_TRUE(sky_test::WriteTextFile(
        fx.projectDir / "assets/dup.mat",
        R"({
            "techniques": [{
                "tag": "opaque",
                "program": {
                    "vertex": {"relativePath": "toon/V.slang", "entry": "Main"},
                    "fragment": {"relativePath": "toon/F.slang", "entry": "Main"},
                    "variant": {"TYPO_OPTION": true}
                }
            }],
            "properties": []
        })"));
    {
        const auto ctx = fx.MakeBaseContext("macos", {"vulkan"}, "unk_mat");
        const auto st  = command->Execute(ctx);
        EXPECT_FALSE(static_cast<bool>(st));
        EXPECT_FALSE(st.message.empty());
    }

    // 3. Missing shader referenced in shader_requirements.json fails closed.
    std::error_code ec;
    fs::remove(sky::ToNativeFsPath(fx.projectDir / "assets/dup.mat"), ec);
    ASSERT_TRUE(sky_test::WriteTextFile(
        fx.projectDir / "configs/shader_requirements.json",
        R"({"programs":[{"path":"toon/DoesNotExist.slang","entries":[{"stage":"compute","name":"Main"}]}]})"));
    {
        const auto ctx = fx.MakeBaseContext("macos", {"vulkan"}, "missing_shader");
        const auto st  = command->Execute(ctx);
        EXPECT_FALSE(static_cast<bool>(st));
        EXPECT_FALSE(st.message.empty());
    }
}

TEST(StageBAuroraHookBlindTest, AuroraExtensionsIntegrateWithCommandAndContributorRegistries)
{
    const auto command     = CreateAuroraShaderUsageCommand();
    const auto contributor = CreateAuroraPackageContributor();
    ASSERT_NE(command, nullptr);
    ASSERT_NE(contributor, nullptr);

    ScopedCommandRegistration     regCmd(command);
    ScopedContributorRegistration regContrib(contributor);
    ASSERT_TRUE(regCmd.Registered());
    ASSERT_TRUE(regContrib.Registered());

    auto *cmdReg     = AssetToolCommandRegistry::Get();
    auto *contribReg = PackageContributorRegistry::Get();

    EXPECT_EQ(cmdReg->FindCommand("emit-shader-usage"), command);
    EXPECT_EQ(cmdReg->FindByTrigger("--emit-shader-usage"), command);
    EXPECT_EQ(contribReg->FindContributor("aurora.shaders"), contributor);
    EXPECT_TRUE(contribReg->HasSubsystemHandler("products/shaders"));
    EXPECT_FALSE(contribReg->HasSubsystemHandler("products/audio"));

    const sky_test::ScopedTempDir tmp("stageb_aurora_reg");
    WriteValidDistribution(tmp.root / "dist", ShaderPlatform::LINUX, {{"vulkan", ShaderTarget::SPIRV}}, true);
    const auto distFs = NativeFileSystem::Create(FilePath(tmp.root / "dist"));
    const auto st     = contribReg->ValidateSubsystem(MakeShaderSubCtx(distFs, "linux", true));
    EXPECT_TRUE(static_cast<bool>(st)) << st.Describe();
}
