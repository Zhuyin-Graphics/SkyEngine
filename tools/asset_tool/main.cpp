//
// Created by blues on 2026/10/3.
//

#include "PackageAudit.h"
#include "PackageCommand.h"
#include "ProjectQuery.h"
#include "ToolCommon.h"
#include <core/cmdline/CmdParser.h>
#include <core/file/FileIO.h>
#include <core/hash/Sha256.h>
#include <core/logger/Logger.h>
#include <framework/application/Application.h>
#include <framework/application/ModuleManifest.h>
#include <framework/asset/AssetBuilderManager.h>
#include <framework/asset/AssetCatalog.h>
#include <framework/asset/AssetDataBase.h>
#include <framework/asset/AssetDdc.h>
#include <framework/asset/AssetManager.h>
#include <framework/asset/AssetProduct.h>
#include <framework/asset/AssetToolExtensions.h>
#include <framework/asset/CookEngine.h>
#include <framework/asset/SourceGroup.h>
#include <framework/platform/PlatformBase.h>
#include <framework/project/ProjectResourceDiscovery.h>

#include <charconv>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <mutex>
#include <rapidjson/document.h>
#include <rapidjson/stringbuffer.h>
#include <rapidjson/writer.h>
#include <sstream>
#include <string>
#include <string_view>
#include <unordered_set>
#include <utility>
#include <vector>

using namespace sky;

namespace {

    const char *TAG = "AssetTool";

    void PrintUsage(FILE *stream)
    {
        std::fprintf(stream, "Usage: AssetTool <mode|subcommand|extension> [options]\n"
                             "\n"
                             "Built-in Subcommands & Modes:\n"
                             "  query                          Query resolved project, target/shaders, and active resource configs (JSON)\n"
                             "  stage-shaders                  Stage project shader sources and shader-sources.json (metadata-free)\n"
                             "  --cook-all                     Cook all project sources in topological waves (incremental + orphan GC)\n"
                             "  --cook-ids <uuid1,uuid2,...>   Cook specific source UUIDs\n"
                             "  pack                           Compute SCAT v2 closure, assign chunks, verify payloads, and pack SKYPGK2\n"
                             "  audit --package <dir>          Mount packaged output via CreateBundleFileSystem and verify end-to-end\n"
                             "  --dump-catalog <catalog.bin>   Inspect a binary SCAT v2 catalog.bin file\n"
                             "  -h, --help                     Print this help message\n"
                             "\n"
                             "Module Extension Commands:\n"
                             "  Commands registered by loaded *.Metadata modules (e.g. --emit-shader-usage, --export-scene)\n"
                             "  are discovered and dispatched automatically via AssetToolCommandRegistry.\n"
                             "\n"
                             "Common Options:\n"
                             "  -p, --project <dir>            Project workspace directory\n"
                             "  -e, --engine <dir>             Engine root directory\n"
                             "  --target <name>                Concrete cook target (alias: --platform)\n"
                             "  --platform <name>              Target platform name\n"
                             "  --modules-manifest <path>      Override active modules_game.json manifest for resource discovery\n"
                             "  --ddc <dir>                    Override local Asset DDC directory (default: <project>/cache/ddc)\n"
                             "  -d, --destination <dir>        Destination shader directory for stage-shaders\n"
                             "  --force-recook                 Bypass Asset DDC lookup and rebuild selected sources\n"
                             "  --cooked <dir>                 Cooked target directory containing catalog.bin\n"
                             "  --shaders <dir>                Cooked shader products directory for pack\n"
                             "  --preset <name>                Export preset name from <project>/export_presets.json\n"
                             "  --out <dir>                    Output directory for pack\n"
                             "  --package-id <id>              Logical package identifier for SKYPGK2\n"
                             "  --asset-packaging <mode>       loose | pkg\n"
                             "  --shader-packaging <mode>      embedded | separate | none\n"
                             "  --volume-bytes <N>             Maximum volume size in bytes (0 = single volume)\n"
                             "  --world <path>                 Primary .world root (repeatable or comma-separated)\n"
                             "  --extra-root <ref>             Additional root path/UUID/prefix (repeatable or comma-separated)\n"
                             "  --default-scene <path>         Override defaultScene written to staged modules_game.json\n"
                             "  --development                  Keep development configs/loose layout during pack\n"
                             "  --verify-payloads              Decode every product via *.Metadata handlers during pack/audit\n"
                             "  --shipping                     Enforce strict shipping hygiene during audit\n"
                             "  --require-shaders              Require products/shaders/distribution.json during audit\n"
                             "  --allow-no-shaders             Allow shipping audit without products/shaders/distribution.json\n");
    }

    std::vector<std::string> SplitCsv(const std::string &csv)
    {
        std::vector<std::string> out;
        std::stringstream        ss(csv);
        std::string              item;
        while (std::getline(ss, item, ',')) {
            while (!item.empty() && (item.front() == ' ' || item.front() == '\t')) {
                item.erase(item.begin());
            }
            while (!item.empty() && (item.back() == ' ' || item.back() == '\t')) {
                item.pop_back();
            }
            if (!item.empty()) {
                out.push_back(std::move(item));
            }
        }
        return out;
    }

    void CollectCsvOption(const CmdParseResult &parsed, const std::string &name, std::vector<std::string> &dest)
    {
        std::vector<std::string> values;
        if (parsed.TryGetValue(name, values)) {
            for (const auto &raw : values) {
                for (auto &item : SplitCsv(raw)) {
                    dest.push_back(std::move(item));
                }
            }
        }
    }

    std::string_view TriggerTokenOf(std::string_view token)
    {
        if (token.starts_with("--")) {
            const size_t eqPos = token.find('=');
            if (eqPos != std::string_view::npos) {
                return token.substr(0, eqPos);
            }
        }
        return token;
    }

    bool ExtractSharedContextArgs(const std::vector<std::string> &args,
                                  std::string                    &outProject,
                                  std::string                    &outEngine,
                                  std::string                    &outPreset)
    {
        outProject.clear();
        outEngine.clear();
        outPreset.clear();
        for (size_t i = 0; i < args.size(); ++i) {
            const std::string_view tok   = args[i];
            const size_t           eqPos = tok.find('=');
            const std::string_view name  = eqPos != std::string_view::npos ? tok.substr(0, eqPos) : tok;
            const auto             readV = [&](std::string &dest) {
                if (eqPos != std::string_view::npos) {
                    dest.assign(tok.substr(eqPos + 1u));
                } else if (i + 1u < args.size()) {
                    dest = args[++i];
                }
            };
            if (name == "--project" || name == "-p") {
                readV(outProject);
            } else if (name == "--engine" || name == "-e") {
                readV(outEngine);
            } else if (name == "--preset") {
                readV(outPreset);
            }
        }
        return true;
    }

    int DumpAssetCatalogFile(const std::string &pathStr)
    {
        std::vector<uint8_t> bytes;
        if (!ReadBin(FilePath(pathStr), bytes)) {
            std::fprintf(stderr, "AssetTool: failed to read asset catalog '%s'\n", pathStr.c_str());
            return 1;
        }
        AssetCatalog catalog;
        if (!catalog.Parse(bytes)) {
            std::fprintf(stderr, "AssetTool: invalid SCAT v2 asset catalog '%s'\n", pathStr.c_str());
            return 1;
        }
        const auto entries = catalog.ToEntries();
        std::printf("SCAT v2 catalog '%s': %u asset(s), %u path(s), %u type(s), %u dep(s)\n", pathStr.c_str(), catalog.AssetCount(),
                    catalog.PathCount(), catalog.TypeCount(), catalog.DepCount());
        for (const auto &entry : entries) {
            std::printf("  %s  %-20s  hdr=%llu  bulk=%llu  deps=%zu  %s\n", entry.uuid.ToString().c_str(), entry.type.c_str(),
                        static_cast<unsigned long long>(entry.headerSize), static_cast<unsigned long long>(entry.bulkSize),
                        entry.dependencies.size(), entry.path.c_str());
        }
        return 0;
    }

    struct ConfigDigest {
        std::string path;
        std::string sha256;
    };

    bool CollectCookConfigDigests(AssetBuilderManager &builderMgr, std::vector<ConfigDigest> &outDigests)
    {
        outDigests.clear();
        const auto  cfgRel = FilePath("configs") / FilePath(CookConfig::CONFIG_FILENAME);
        std::string cfgLogical;
        if (!NormalizeLogicalPath(cfgRel.GetStr(), cfgLogical)) {
            cfgLogical = cfgRel.GetStr();
        }
        for (const bool isProject : {false, true}) {
            const auto root = isProject ? builderMgr.GetWorkSpaceFs() : builderMgr.GetEngineFs();
            if (!root || !root->FileExist(cfgRel)) {
                continue;
            }
            const auto           file = root->OpenFile(cfgRel);
            std::vector<uint8_t> bytes;
            if (!file || !file->ReadBin(bytes)) {
                return false;
            }
            outDigests.push_back({(isProject ? std::string{} : std::string("@engine/")) + cfgLogical, Sha256Hex(bytes)});
        }
        return true;
    }

    enum class HostRunMode {
        PACK,
        AUDIT,
        COOK,
        EXTENSION_METADATA,
        EXTENSION_DEVELOP,
    };

    class AssetToolApplication : public Application {
    public:
        AssetToolApplication(HostRunMode mode, std::string preProject = {}, std::string preEngine = {})
            : hostMode(mode)
            , projectPath(std::move(preProject))
            , enginePath(std::move(preEngine))
        {
        }

        bool                            CookAllRequested() const { return cookAll; }
        const std::vector<std::string> &CookIds() const { return cookIds; }
        const std::string              &CookTargetName() const { return targetName; }
        const std::string              &PlatformName() const { return platformName; }
        const std::string              &PresetName() const { return presetName; }
        const std::string              &CookConfigError() const { return cookConfigError; }
        const std::string              &ProjectPath() const { return projectPath; }
        const std::string              &EnginePath() const { return enginePath; }
        const std::string              &StatisticsOutput() const { return statisticsOutput; }
        const std::string              &SourcePrefix() const { return sourcePrefix; }
        bool                            ForceRecook() const { return forceRecook; }
        const std::vector<std::string> &UnmatchedArgs() const { return unmatchedArgs; }
        const PackageCommandOptions    &PackOptions() const { return packOptions; }
        const PackageAuditOptions      &AuditPackageOptions() const { return auditPackageOptions; }

    protected:
        void ParseStartArgs() override
        {
            if (hostMode == HostRunMode::EXTENSION_METADATA || hostMode == HostRunMode::EXTENSION_DEVELOP) {
                return;
            }
            const std::vector<std::string> argList(arguments.values.begin(), arguments.values.end());
            if (hostMode == HostRunMode::COOK) {
                ParseCookArgs(argList);
                return;
            }
            if (hostMode == HostRunMode::PACK) {
                ParsePackArgs(argList);
                return;
            }
            if (hostMode == HostRunMode::AUDIT) {
                ParseAuditArgs(argList);
                return;
            }
        }

        bool IsMetadataOnlyMode() const
        {
            return hostMode == HostRunMode::PACK || hostMode == HostRunMode::AUDIT || hostMode == HostRunMode::EXTENSION_METADATA;
        }

        bool LoadConfigs() override
        {
            if (!parseError.empty()) {
                LOG_E(TAG, "%s", parseError.c_str());
                return false;
            }
            const bool metadataOnly = IsMetadataOnlyMode();
#if !SKY_DEVELOP
            if (!metadataOnly) {
                LOG_E(TAG, "This AssetTool build supports audit/pack/metadata operations only; develop operations require SKY_DEVELOP");
                return false;
            }
#endif
            const std::string root = metadataOnly ? Platform::Get()->GetBundlePath()
                                                  : (!enginePath.empty() ? enginePath : Platform::Get()->GetBundlePath());
            const std::string path = root + (metadataOnly ? "/configs/modules_asset_audit.json" : "/configs/modules_asset_tool.json");
            std::string       json;
            if (root.empty() || !ReadString(path, json)) {
                LOG_E(TAG, "Cannot read module manifest: %s", path.c_str());
                return false;
            }
            auto selection = ParseModuleManifest(json);
            if (const auto *error = std::get_if<std::string>(&selection)) {
                LOG_E(TAG, "Invalid module manifest %s: %s", path.c_str(), error->c_str());
                return false;
            }
            for (const auto &module : std::get<std::vector<ModuleInfo>>(selection)) {
                if (!moduleManager->RegisterModule(module)) {
                    return false;
                }
            }
            return true;
        }

        bool PreInit() override
        {
            if (IsMetadataOnlyMode()) {
                return true;
            }
            if (hostMode == HostRunMode::COOK && (projectPath.empty() || enginePath.empty())) {
                LOG_E(TAG, "AssetTool requires --project and --engine");
                return false;
            }
            if (projectPath.empty() || enginePath.empty()) {
                return true;
            }

            const NativeFileSystemPtr workFs   = NativeFileSystem::Create(projectPath);
            const NativeFileSystemPtr engineFs = new NativeFileSystem(enginePath);

            AssetDataBase::Get()->SetLockFileSystem(workFs->CreateSubSystem(".sky/locks", true));
            AssetDataBase::Get()->SetEngineFs(engineFs);
            AssetDataBase::Get()->SetWorkSpaceFs(workFs->CreateSubSystem("assets", true));
            AssetManager::Get()->SetSourceCatalog(AssetDataBase::Get());

            auto *builders = AssetBuilderManager::Get();
            builders->SetEngineFs(engineFs);
            if (!builders->SetWorkSpaceFs(workFs, &cookConfigError)) {
                LOG_E(TAG, "Failed to read asset cook configuration: %s", cookConfigError.c_str());
                return false;
            }
            if (!ddcDir.empty()) {
                auto ddcCfg    = builders->GetAssetDdc().GetConfig();
                ddcCfg.rootDir = FilePath(ddcDir);
                builders->ConfigureAssetDdc(std::move(ddcCfg));
            }
            workspaceReady = true;
            return true;
        }

        void PostInit() override
        {
            if (!workspaceReady) {
                return;
            }
            cookConfigError.clear();
            if (!AssetBuilderManager::Get()->ReloadCookConfig(&cookConfigError)) {
                LOG_E(TAG, "Cook configuration validation failed: %s", cookConfigError.c_str());
            }
        }

    private:
        void ParseCookArgs(const std::vector<std::string> &argList)
        {
            const auto readOpt = [&](size_t &idx, std::string_view tok, size_t eqPos, std::string &dest) -> bool {
                if (eqPos != std::string_view::npos) {
                    dest.assign(tok.substr(eqPos + 1u));
                    if (dest.empty()) {
                        parseError = "missing value for option: " + std::string(tok.substr(0, eqPos));
                        return false;
                    }
                    return true;
                }
                if (idx + 1u >= argList.size()) {
                    parseError = "missing value for option: " + std::string(tok);
                    return false;
                }
                dest = argList[++idx];
                return true;
            };

            bool hasExplicitTarget = false;
            for (size_t i = 1; i < argList.size(); ++i) {
                const std::string_view tok   = argList[i];
                const size_t           eqPos = tok.find('=');
                const std::string_view name  = eqPos != std::string_view::npos ? tok.substr(0, eqPos) : tok;

                if (name == "--cook-all") {
                    if (eqPos != std::string_view::npos) {
                        parseError = "flag does not take a value: --cook-all";
                        return;
                    }
                    cookAll = true;
                } else if (name == "--force-recook") {
                    if (eqPos != std::string_view::npos) {
                        parseError = "flag does not take a value: --force-recook";
                        return;
                    }
                    forceRecook = true;
                } else if (name == "--project" || name == "-p") {
                    if (!readOpt(i, tok, eqPos, projectPath)) {
                        return;
                    }
                } else if (name == "--engine" || name == "-e") {
                    if (!readOpt(i, tok, eqPos, enginePath)) {
                        return;
                    }
                } else if (name == "--ddc") {
                    if (!readOpt(i, tok, eqPos, ddcDir)) {
                        return;
                    }
                } else if (name == "--target") {
                    if (!readOpt(i, tok, eqPos, targetName)) {
                        return;
                    }
                    hasExplicitTarget = true;
                } else if (name == "--platform") {
                    if (!readOpt(i, tok, eqPos, platformName)) {
                        return;
                    }
                    if (!hasExplicitTarget) {
                        targetName = platformName;
                    }
                } else if (name == "--preset") {
                    if (!readOpt(i, tok, eqPos, presetName)) {
                        return;
                    }
                } else if (name == "--cook-ids") {
                    std::string raw;
                    if (!readOpt(i, tok, eqPos, raw)) {
                        return;
                    }
                    for (auto &id : SplitCsv(raw)) {
                        cookIds.push_back(std::move(id));
                    }
                } else if (name == "--mesh-statistics") {
                    if (!readOpt(i, tok, eqPos, statisticsOutput)) {
                        return;
                    }
                } else if (name == "--source-prefix") {
                    if (!readOpt(i, tok, eqPos, sourcePrefix)) {
                        return;
                    }
                } else {
                    unmatchedArgs.push_back(argList[i]);
                }
            }
        }

        void ParsePackArgs(const std::vector<std::string> &argList)
        {
            CmdOptions options("AssetTool pack", "SkyEngine unified asset packager");
            options.add_options()("p,project", "Project Directory", CmdValue<std::string>())(
                "e,engine", "Engine Directory", CmdValue<std::string>())("cooked", "Cooked target directory", CmdValue<std::string>())(
                "shaders", "Cooked shader products directory", CmdValue<std::string>())("target", "Concrete cook target name", CmdValue<std::string>())(
                "platform", "Target platform name", CmdValue<std::string>())("preset", "Export preset name", CmdValue<std::string>())(
                "out", "Output directory for pack", CmdValue<std::string>())("package-id", "Logical package ID for SKYPGK2", CmdValue<std::string>())(
                "asset-packaging", "Asset packaging mode (loose|pkg)", CmdValue<std::string>())(
                "shader-packaging", "Shader cache packaging (embedded|separate|none)", CmdValue<std::string>())(
                "volume-bytes", "Volume byte limit for SKYPGK2", CmdValue<std::string>())(
                "world", "Primary .world root (repeatable/CSV)", CmdValue<std::string>())(
                "extra-root", "Additional asset root (repeatable/CSV)", CmdValue<std::string>())(
                "default-scene", "Override defaultScene written to staged modules_game.json", CmdValue<std::string>())(
                "development", "Development packaging mode")("verify-payloads", "Verify product payload decoding via Metadata handlers");

            std::vector<const char *> argv;
            argv.reserve(argList.size() + 1u);
            argv.push_back(argList.empty() ? "AssetTool" : argList[0].c_str());
            for (size_t i = 1; i < argList.size(); ++i) {
                if (i == 1 && argList[i] == "pack") {
                    continue;
                }
                argv.push_back(argList[i].c_str());
            }

            CmdParseResult result;
            if (!options.Parse(static_cast<int32_t>(argv.size()), argv.data(), result)) {
                parseError = result.GetError();
                return;
            }
            CollectCsvOption(result, "world", packOptions.worlds);
            CollectCsvOption(result, "extra-root", packOptions.extraRoots);

            if (result.count("project") != 0u) {
                projectPath            = result["project"].as<std::string>();
                packOptions.projectDir = projectPath;
            }
            if (result.count("engine") != 0u) {
                enginePath            = result["engine"].as<std::string>();
                packOptions.engineDir = enginePath;
            }
            if (result.count("cooked") != 0u) {
                packOptions.cookedDir = result["cooked"].as<std::string>();
            }
            if (result.count("shaders") != 0u) {
                packOptions.shadersDir = result["shaders"].as<std::string>();
            }
            if (result.count("target") != 0u) {
                packOptions.cookTarget = result["target"].as<std::string>();
            } else if (result.count("platform") != 0u) {
                packOptions.cookTarget = result["platform"].as<std::string>();
            }
            if (result.count("platform") != 0u) {
                packOptions.platform = result["platform"].as<std::string>();
            }
            if (result.count("preset") != 0u) {
                packOptions.presetName = result["preset"].as<std::string>();
            }
            if (result.count("out") != 0u) {
                packOptions.outDir = result["out"].as<std::string>();
            }
            if (result.count("package-id") != 0u) {
                packOptions.packageId = result["package-id"].as<std::string>();
            }
            if (result.count("asset-packaging") != 0u) {
                packOptions.assetPackaging = result["asset-packaging"].as<std::string>();
            }
            if (result.count("shader-packaging") != 0u) {
                packOptions.shaderCachePackaging = result["shader-packaging"].as<std::string>();
            }
            if (result.count("default-scene") != 0u) {
                packOptions.defaultScene = result["default-scene"].as<std::string>();
            }
            packOptions.development    = result.count("development") != 0u;
            packOptions.verifyPayloads = result.count("verify-payloads") != 0u;
            if (result.count("volume-bytes") != 0u) {
                const std::string raw = result["volume-bytes"].as<std::string>();
                uint64_t          val = 0;
                const auto [ptr, ec]  = std::from_chars(raw.data(), raw.data() + raw.size(), val, 10);
                if (ec == std::errc{} && ptr == raw.data() + raw.size()) {
                    packOptions.volumeLimitBytes = val;
                    packOptions.hasVolumeLimit   = true;
                } else {
                    parseError = "invalid --volume-bytes value: " + raw;
                }
            }
        }

        void ParseAuditArgs(const std::vector<std::string> &argList)
        {
            CmdOptions options("AssetTool audit", "SkyEngine packaged bundle auditor");
            options.add_options()("package", "Packaged directory for audit", CmdValue<std::string>())(
                "verify-payloads", "Verify product payload decoding via Metadata handlers")(
                "shipping", "Enforce strict shipping hygiene during audit")(
                "require-shaders", "Require products/shaders/distribution.json during audit")(
                "allow-no-shaders", "Allow shipping audit without products/shaders/distribution.json");

            std::vector<const char *> argv;
            argv.reserve(argList.size() + 1u);
            argv.push_back(argList.empty() ? "AssetTool" : argList[0].c_str());
            for (size_t i = 1; i < argList.size(); ++i) {
                if (i == 1 && argList[i] == "audit") {
                    continue;
                }
                argv.push_back(argList[i].c_str());
            }

            CmdParseResult result;
            if (!options.Parse(static_cast<int32_t>(argv.size()), argv.data(), result)) {
                parseError = result.GetError();
                return;
            }
            if (result.count("package") != 0u) {
                auditPackageOptions.packageDir = result["package"].as<std::string>();
            }
            auditPackageOptions.verifyPayloads = result.count("verify-payloads") != 0u;
            auditPackageOptions.shipping       = result.count("shipping") != 0u;
            auditPackageOptions.requireShaders = result.count("require-shaders") != 0u;
            auditPackageOptions.allowNoShaders = result.count("allow-no-shaders") != 0u;
            if (auditPackageOptions.requireShaders && auditPackageOptions.allowNoShaders) {
                parseError = "--require-shaders and --allow-no-shaders are mutually exclusive";
            }
        }

        HostRunMode              hostMode = HostRunMode::COOK;
        std::string              projectPath;
        std::string              enginePath;
        std::string              ddcDir;
        std::string              targetName;
        std::string              platformName;
        std::string              presetName;
        std::string              cookConfigError;
        std::string              parseError;
        std::vector<std::string> cookIds;
        std::vector<std::string> unmatchedArgs;
        std::string              statisticsOutput;
        std::string              sourcePrefix;
        PackageCommandOptions    packOptions;
        PackageAuditOptions      auditPackageOptions;
        bool                     cookAll        = false;
        bool                     forceRecook    = false;
        bool                     workspaceReady = false;
    };

    int RunBatchCook(const AssetToolApplication &app, bool isSubset, std::string *outResolvedTarget = nullptr)
    {
        if (!app.CookConfigError().empty()) {
            LOG_E(TAG, "cook aborted: %s", app.CookConfigError().c_str());
            return 1;
        }

        auto *db         = AssetDataBase::Get();
        auto *builderMgr = AssetBuilderManager::Get();
        auto *am         = AssetManager::Get();

        std::string requestedTarget = app.CookTargetName();
        if (!app.ProjectPath().empty()) {
            ProjectDescriptor proj;
            ExportPreset      preset;
            bool              hasProj   = false;
            bool              hasPreset = false;
            std::string       presetErr;
            if (!LoadProjectAndPreset(app.ProjectPath(), app.PresetName(), proj, hasProj, preset, hasPreset, presetErr)) {
                LOG_E(TAG, "cook aborted: %s", presetErr.c_str());
                return 1;
            }
            if (requestedTarget.empty() && hasPreset) {
                requestedTarget = !preset.cookTarget.empty() ? preset.cookTarget : preset.platform;
            }
        }
        if (!requestedTarget.empty()) {
            const auto canonical = builderMgr->GetCookConfig().ResolveCanonicalTarget(requestedTarget);
            if (!canonical.empty()) {
                requestedTarget = canonical;
            }
            builderMgr->SetActivePlatform(requestedTarget);
        }
        if (outResolvedTarget != nullptr) {
            *outResolvedTarget = requestedTarget;
        }

        CookSessionOptions options;
        options.target           = requestedTarget;
        options.useSourceFilter  = isSubset;
        options.sourcePrefix     = app.SourcePrefix();
        options.forceRecook      = app.ForceRecook();
        options.reconcileOrphans = !isSubset && app.SourcePrefix().empty();
        options.emitEvents       = false;

        if (isSubset) {
            for (const auto &rawId : app.CookIds()) {
                const Uuid id = Uuid::CreateFromString(rawId);
                if (!id) {
                    LOG_E(TAG, "cook-ids: invalid UUID '%s'", rawId.c_str());
                    return 1;
                }
                Uuid owner;
                if (!db->GetOwner(id, owner)) {
                    LOG_E(TAG, "cook-ids: unknown source UUID '%s'", rawId.c_str());
                    return 1;
                }
                options.sourceFilter.push_back(owner);
            }
        }

        std::mutex                     statsMutex;
        std::vector<AssetBuildRequest> statsRequests;
        if (!app.StatisticsOutput().empty()) {
            options.onRequestReady = [&statsMutex, &statsRequests](const AssetBuildRequest &req, bool) {
                std::lock_guard lock(statsMutex);
                statsRequests.push_back(req);
            };
        }

        options.onSourceFinished = [db](const Uuid &uuid, const std::string &target, bool ok, bool, const std::string &err) {
            if (!ok) {
                const auto        src  = db->FindAsset(uuid);
                const std::string name = src ? src->path.GetStr() : uuid.ToString();
                LOG_E(TAG, "cook-all: failed '%s' target '%s': %s", name.c_str(), target.c_str(), err.c_str());
            }
        };

        CookEngine        engine(*db, *builderMgr, *am, builderMgr->GetAssetDdc());
        CookSessionReport report = engine.Run(options);

        if (report.hasCycle) {
            std::string list;
            for (const auto &c : report.cycleNodes) {
                if (!list.empty()) {
                    list += ", ";
                }
                list += c.ToString();
            }
            LOG_E(TAG, "cook aborted: circular build dependencies detected (%s)", list.c_str());
            return 1;
        }
        for (const auto &err : report.errors) {
            LOG_E(TAG, "cook: %s", err.c_str());
        }

        uint32_t failedCount = report.failedCount;
        if (!app.StatisticsOutput().empty() && failedCount == 0) {
            std::vector<ConfigDigest> configDigests;
            if (!CollectCookConfigDigests(*builderMgr, configDigests)) {
                ++failedCount;
            }
            rapidjson::Document statistics(rapidjson::kArrayType);
            for (const auto &captured : statsRequests) {
                if (!captured.assetInfo) {
                    continue;
                }
                const auto *builder = builderMgr->QueryBuilder(captured.assetInfo->ext);
                std::string statsJson;
                const auto  status = builder ? builder->InspectProductStatistics(captured, statsJson)
                                             : ProductStatus{ProductError::Unsupported, {}};
                if (status.error == ProductError::Unsupported) {
                    continue;
                }
                if (!status) {
                    LOG_E(TAG, "statistics: %s", status.Describe().c_str());
                    ++failedCount;
                    continue;
                }
                rapidjson::Document value;
                value.Parse(statsJson.data(), statsJson.size());
                if (value.HasParseError() || !value.IsObject()) {
                    LOG_E(TAG, "statistics: invalid producer report");
                    ++failedCount;
                    continue;
                }
                auto            &allocator = value.GetAllocator();
                rapidjson::Value configurations(rapidjson::kArrayType);
                for (const auto &digest : configDigests) {
                    rapidjson::Value configuration(rapidjson::kObjectType);
                    configuration.AddMember("path", rapidjson::Value(digest.path.c_str(), allocator), allocator);
                    configuration.AddMember("sha256", rapidjson::Value(digest.sha256.c_str(), allocator), allocator);
                    configurations.PushBack(configuration, allocator);
                }
                value.AddMember("configurationFiles", configurations, allocator);
                rapidjson::Value copied;
                copied.CopyFrom(value, statistics.GetAllocator());
                statistics.PushBack(copied, statistics.GetAllocator());
            }
            if (statistics.Empty()) {
                LOG_E(TAG, "statistics: no supported mesh products matched the request");
                ++failedCount;
            } else if (failedCount == 0) {
                rapidjson::StringBuffer                    buffer;
                rapidjson::Writer<rapidjson::StringBuffer> writer(buffer);
                statistics.Accept(writer);
                const std::filesystem::path path(app.StatisticsOutput());
                std::error_code             error;
                const auto                  parent = path.parent_path().empty() ? std::filesystem::current_path(error) : path.parent_path();
                if (!error && !path.parent_path().empty()) {
                    std::filesystem::create_directories(parent, error);
                }
                if (error || path.filename().empty()) {
                    LOG_E(TAG, "statistics: invalid output path");
                    ++failedCount;
                } else {
                    FileSystemPtr outputFs = new NativeFileSystem(FilePath(parent));
                    const auto    written  = SaveAtomic(outputFs, FilePath(path.filename()), std::string(buffer.GetString(), buffer.GetSize()));
                    if (!written) {
                        LOG_E(TAG, "statistics: output write failed: %s", written.status.message.c_str());
                        ++failedCount;
                    }
                }
            }
        }

        const uint32_t totalSucceeded = report.builtCount + report.ddcHitCount;
        LOG_I(TAG, "cook-all: %u product(s), %u failed for target '%s' (%u built, %u ddc hit, %u orphan(s) removed)", totalSucceeded, failedCount,
              report.target.c_str(), report.builtCount, report.ddcHitCount, report.removedOrphans);
        return failedCount == 0 && !report.hasCycle && report.errors.empty() ? 0 : 1;
    }

    std::vector<std::shared_ptr<IAssetToolCommand>> MatchRegisteredCommands(const std::vector<std::string> &args)
    {
        std::vector<std::shared_ptr<IAssetToolCommand>> matched;
        std::unordered_set<std::string>                 seenNames;
        auto                                           *registry = AssetToolCommandRegistry::Get();
        for (const auto &tok : args) {
            const auto cmd = registry->FindByTrigger(TriggerTokenOf(tok));
            if (cmd && seenNames.emplace(cmd->Name()).second) {
                matched.push_back(cmd);
            }
        }
        return matched;
    }

} // namespace

int main(int argc, char **argv)
{
    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "-h") == 0 || std::strcmp(argv[i], "--help") == 0) {
            PrintUsage(stdout);
            return 0;
        }
        if (std::strcmp(argv[i], "--dump-catalog") == 0) {
            if (i + 1 >= argc) {
                std::fprintf(stderr, "AssetTool: --dump-catalog requires a file path\n");
                return 1;
            }
            return DumpAssetCatalogFile(argv[i + 1]);
        }
    }

    if (argc >= 2 && std::string_view(argv[1]) == "query") {
        CmdOptions queryCmd("AssetTool query", "Query project resource configs and resolved CookConfig target");
        queryCmd.add_options()("e,engine", "Engine Directory", CmdValue<std::string>())(
            "p,project", "Project Directory or .skyproj", CmdValue<std::string>())(
            "preset", "Export preset name", CmdValue<std::string>())("target", "Requested cook target", CmdValue<std::string>())(
            "platform", "Target platform name", CmdValue<std::string>())(
            "modules-manifest", "Override active modules_game.json manifest", CmdValue<std::string>())(
            "shader-target", "Shader target override (repeatable/CSV)", CmdValue<std::string>());
        std::vector<const char *> queryArgv;
        queryArgv.reserve(static_cast<size_t>(argc));
        queryArgv.push_back(argv[0]);
        for (int i = 2; i < argc; ++i) {
            queryArgv.push_back(argv[i]);
        }
        CmdParseResult parsed;
        if (!queryCmd.Parse(static_cast<int32_t>(queryArgv.size()), queryArgv.data(), parsed)) {
            std::fprintf(stderr, "AssetTool query: %s\n", parsed.GetError().c_str());
            return 1;
        }
        asset_tool::ProjectQueryOptions qOpts;
        if (parsed.count("engine") != 0u) {
            qOpts.engineDir = parsed["engine"].as<std::string>();
        }
        if (parsed.count("project") != 0u) {
            qOpts.projectDir = parsed["project"].as<std::string>();
        }
        if (parsed.count("preset") != 0u) {
            qOpts.presetName = parsed["preset"].as<std::string>();
        }
        if (parsed.count("target") != 0u) {
            qOpts.requestedTarget = parsed["target"].as<std::string>();
        }
        if (parsed.count("platform") != 0u) {
            qOpts.requestedPlatform = parsed["platform"].as<std::string>();
        }
        if (parsed.count("modules-manifest") != 0u) {
            qOpts.modulesManifestOverride = parsed["modules-manifest"].as<std::string>();
        }
        CollectCsvOption(parsed, "shader-target", qOpts.explicitShaderTargets);
        return asset_tool::RunProjectQueryCommand(qOpts);
    }

    if (argc >= 2 && std::string_view(argv[1]) == "stage-shaders") {
        CmdOptions stageCmd("AssetTool stage-shaders", "Stage project shader sources and shader-sources.json");
        stageCmd.add_options()("e,engine", "Engine Directory", CmdValue<std::string>())(
            "p,project", "Project Directory or .skyproj", CmdValue<std::string>())(
            "d,destination", "Destination shader directory", CmdValue<std::string>())(
            "modules-manifest", "Override active modules_game.json manifest", CmdValue<std::string>());
        std::vector<const char *> stageArgv;
        stageArgv.reserve(static_cast<size_t>(argc));
        stageArgv.push_back(argv[0]);
        for (int i = 2; i < argc; ++i) {
            stageArgv.push_back(argv[i]);
        }
        CmdParseResult parsed;
        if (!stageCmd.Parse(static_cast<int32_t>(stageArgv.size()), stageArgv.data(), parsed)) {
            std::fprintf(stderr, "AssetTool stage-shaders: %s\n", parsed.GetError().c_str());
            return 1;
        }
        asset_tool::StageShadersOptions sOpts;
        if (parsed.count("engine") != 0u) {
            sOpts.engineDir = parsed["engine"].as<std::string>();
        }
        if (parsed.count("project") != 0u) {
            sOpts.projectDir = parsed["project"].as<std::string>();
        }
        if (parsed.count("destination") != 0u) {
            sOpts.destination = parsed["destination"].as<std::string>();
        }
        if (parsed.count("modules-manifest") != 0u) {
            sOpts.modulesManifestOverride = parsed["modules-manifest"].as<std::string>();
        }
        return asset_tool::RunStageShadersCommand(sOpts);
    }

    Logger::SetOutputStream(stderr);
    if (argc >= 2 && (std::string_view(argv[1]) == "--publish-source-group" || std::string_view(argv[1]) == "--recover-source-group")) {
        if (argc != 3) {
            LOG_E(TAG, "Source group operation requires exactly one path");
            return 1;
        }
        const auto result = std::string_view(argv[1]) == "--publish-source-group"
                                ? PublishSourceGroupRequest(FilePath(argv[2]))
                                : RecoverSourceGroup(FileSystemPtr(new NativeFileSystem(FilePath(argv[2]))));
        if (!result)
            LOG_E(TAG, "%s", result.Describe().c_str());
        else
            LOG_I(TAG, "Source group operation completed");
        return result ? 0 : 1;
    }

    if (argc < 2) {
        PrintUsage(stderr);
        return 1;
    }

    const bool isPackMode  = std::string_view(argv[1]) == "pack";
    bool       isAuditMode = std::string_view(argv[1]) == "audit";
    bool       isCookMode  = false;
    bool       hasPkgFlag  = false;
    for (int i = 1; i < argc; ++i) {
        const std::string_view tok = TriggerTokenOf(argv[i]);
        if (tok == "--cook-all" || tok == "--cook-ids") {
            isCookMode = true;
        } else if (tok == "--package") {
            hasPkgFlag = true;
        }
    }
    if (!isPackMode && !isCookMode && hasPkgFlag) {
        isAuditMode = true;
    }

    if (!Platform::Get()->Init({})) {
        return 1;
    }

    if (isAuditMode) {
        AssetToolApplication app(HostRunMode::AUDIT);
        if (!app.Init(argc, argv)) {
            return 1;
        }
        const auto status = RunPackageAudit(app.AuditPackageOptions());
        if (!status) {
            LOG_E(TAG, "audit failed: %s", status.message.c_str());
        }
        return status ? 0 : 1;
    }

    if (isPackMode) {
        AssetToolApplication app(HostRunMode::PACK);
        if (!app.Init(argc, argv)) {
            return 1;
        }
        const auto status = RunPackageCommand(app.PackOptions());
        if (!status) {
            LOG_E(TAG, "pack failed: %s", status.message.c_str());
        }
        return status ? 0 : 1;
    }

    if (isCookMode) {
        AssetToolApplication app(HostRunMode::COOK);
        if (!app.Init(argc, argv)) {
            return 1;
        }

        std::shared_ptr<IAssetToolCommand> chainedCmd;
        if (!app.UnmatchedArgs().empty()) {
            const auto matched = MatchRegisteredCommands(app.UnmatchedArgs());
            if (matched.empty()) {
                LOG_E(TAG, "cook: unrecognized option(s): %s", app.UnmatchedArgs().front().c_str());
                return 1;
            }
            if (matched.size() > 1u) {
                LOG_E(TAG, "cook: multiple chained extension commands cannot be combined");
                return 1;
            }
            chainedCmd = matched.front();
            if (!chainedCmd->SupportsPostCookChaining()) {
                LOG_E(TAG, "cook: command '%s' does not support post-cook chaining", std::string(chainedCmd->Name()).c_str());
                return 1;
            }
        }

        if (const auto error = AssetDataBase::Get()->RebuildCacheFromScan(); !error.Complete()) {
            if (!error.errors.empty())
                LOG_E(TAG, "asset scan failed at '%s': %s", error.errors.front().path.GetStr().c_str(), error.errors.front().code.message().c_str());
            else
                LOG_E(TAG, "asset scan skipped %zu blocked directories; resolve pending publication before cook", error.blockedDirs.size());
            return 1;
        }

        std::string resolvedCookTarget;
        const int   cookExit = RunBatchCook(app, !app.CookAllRequested(), &resolvedCookTarget);
        if (cookExit != 0) {
            return cookExit;
        }

        if (chainedCmd) {
            AssetToolCommandContext ctx;
            ctx.args               = app.UnmatchedArgs();
            ctx.engineDir          = app.EnginePath();
            ctx.projectDir         = app.ProjectPath();
            ctx.resolvedCookTarget = !resolvedCookTarget.empty() ? resolvedCookTarget : app.CookTargetName();
            ctx.presetName         = app.PresetName();
            if (!app.PlatformName().empty()) {
                ctx.args.emplace_back("--platform");
                ctx.args.push_back(app.PlatformName());
            }
            const auto status = chainedCmd->Execute(ctx);
            if (!status) {
                LOG_E(TAG, "%s failed: %s", std::string(chainedCmd->Name()).c_str(), status.message.c_str());
                return 1;
            }
        }
        return 0;
    }

    // Standalone extension command dispatch: Phase 1 (METADATA_ONLY) -> optional Phase 2 (FULL_DEVELOP).
    std::vector<std::string> rawArgs;
    rawArgs.reserve(static_cast<size_t>(argc - 1));
    for (int i = 1; i < argc; ++i) {
        rawArgs.emplace_back(argv[i]);
    }
    std::string preProject;
    std::string preEngine;
    std::string prePreset;
    ExtractSharedContextArgs(rawArgs, preProject, preEngine, prePreset);

    std::string developCommandName;
    {
        AssetToolApplication auditApp(HostRunMode::EXTENSION_METADATA, preProject, preEngine);
        if (!auditApp.Init(argc, argv)) {
            return 1;
        }
        const auto matched = MatchRegisteredCommands(rawArgs);
        if (matched.empty()) {
            LOG_E(TAG, "unrecognized command or option: %s", rawArgs.front().c_str());
            return 1;
        }
        if (matched.size() > 1u) {
            LOG_E(TAG, "ambiguous invocation: multiple extension commands matched");
            return 1;
        }
        const auto &cmd = matched.front();
        if (cmd->Mode() == AssetToolCommandMode::METADATA_ONLY) {
            AssetToolCommandContext ctx;
            ctx.args       = rawArgs;
            ctx.engineDir  = preEngine;
            ctx.projectDir = preProject;
            ctx.presetName = prePreset;
            const auto st  = cmd->Execute(ctx);
            if (!st) {
                LOG_E(TAG, "%s failed: %s", std::string(cmd->Name()).c_str(), st.message.c_str());
            }
            return st ? 0 : 1;
        }
#if !SKY_DEVELOP
        LOG_E(TAG, "This AssetTool build supports audit/pack/metadata operations only; '%s' requires SKY_DEVELOP",
              std::string(cmd->Name()).c_str());
        return 1;
#else
        developCommandName.assign(cmd->Name());
#endif
    }

    // Re-initialize Platform after Phase 1 Application::~Application() released it.
    if (!Platform::Get()->Init({})) {
        return 1;
    }

    AssetToolApplication devApp(HostRunMode::EXTENSION_DEVELOP, preProject, preEngine);
    if (!devApp.Init(argc, argv)) {
        return 1;
    }
    if (!preProject.empty() && !preEngine.empty()) {
        if (const auto error = AssetDataBase::Get()->RebuildCacheFromScan(); !error.Complete()) {
            if (!error.errors.empty())
                LOG_E(TAG, "asset scan failed at '%s': %s", error.errors.front().path.GetStr().c_str(), error.errors.front().code.message().c_str());
            else
                LOG_E(TAG, "asset scan skipped %zu blocked directories; resolve pending publication before command", error.blockedDirs.size());
            return 1;
        }
    }
    const auto devCmd = AssetToolCommandRegistry::Get()->FindCommand(developCommandName);
    if (!devCmd) {
        LOG_E(TAG, "command '%s' is unavailable in develop mode", developCommandName.c_str());
        return 1;
    }
    AssetToolCommandContext ctx;
    ctx.args       = rawArgs;
    ctx.engineDir  = preEngine;
    ctx.projectDir = preProject;
    ctx.presetName = prePreset;
    const auto st  = devCmd->Execute(ctx);
    if (!st) {
        LOG_E(TAG, "%s failed: %s", developCommandName.c_str(), st.message.c_str());
        return 1;
    }
    return 0;
}
