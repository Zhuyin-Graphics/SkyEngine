//
// Created by blues on 2026/10/3.
//

#include "PackageAudit.h"
#include "PackageCommand.h"
#include "ProjectQuery.h"
#include "ShaderUsageEmitter.h"
#include "ToolCommon.h"
#include <content/scene/SceneInterchange.h>
#include <content/scene/SceneStage.h>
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
#include <framework/asset/CookEngine.h>
#include <framework/asset/JsonLines.h>
#include <framework/asset/SourceGroup.h>
#include <framework/platform/PlatformBase.h>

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
#include <utility>
#include <vector>

using namespace sky;

namespace {

    const char *TAG = "AssetTool";

    void PrintUsage(FILE *stream)
    {
        std::fprintf(stream, "Usage: AssetTool <mode|subcommand> [options]\n"
                             "\n"
                             "Subcommands & Modes:\n"
                             "  query                          Query resolved project, target/shaders, and active resource configs (JSON)\n"
                             "  --cook-all                     Cook all project sources in topological waves (incremental + orphan GC)\n"
                             "  --cook-ids <uuid1,uuid2,...>   Cook specific source UUIDs\n"
                             "  --emit-shader-usage <path>     Emit canonical ShaderUsageCollector v3 JSON (& optional --distribution-out)\n"
                             "  pack                           Compute SCAT v2 closure, assign chunks, verify payloads, and pack SKYPGK2\n"
                             "  audit --package <dir>          Mount packaged output via CreateBundleFileSystem and verify end-to-end\n"
                             "  --export-scene <scene.world>   Export a native layered scene via registered export plugin\n"
                             "  --dump-catalog <catalog.bin>   Inspect a binary SCAT v2 catalog.bin file\n"
                             "  -h, --help                     Print this help message\n"
                             "\n"
                             "Options:\n"
                             "  -p, --project <dir>            Project workspace directory\n"
                             "  -e, --engine <dir>             Engine root directory\n"
                             "  --target <name>                Concrete cook target (alias: --platform)\n"
                             "  --modules-manifest <path>      Override active modules_game.json manifest for resource discovery\n"
                             "  --ddc <dir>                    Override local Asset DDC directory (default: <project>/cache/ddc)\n"
                             "  --force-recook                 Bypass Asset DDC lookup and rebuild selected sources\n"
                             "  --cooked <dir>                 Cooked target directory containing catalog.bin\n"
                             "  --shader-sources <dir>         Staged shader sources directory for --emit-shader-usage\n"
                             "  --shaders <dir>                Cooked shader products directory for pack\n"
                             "  --distribution <name>          Shader distribution name\n"
                             "  --distribution-out <path>      Optional distribution.json v2 output path for --emit-shader-usage\n"
                             "  --shader-target <t>            Shader target (vulkan|metal|d3d12; repeatable or comma-separated)\n"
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
                             "  --shipping                     Enforce zero compiler/builder/shader-source contamination in audit\n"
                             "  --require-shaders              Require products/shaders/distribution.json during audit\n"
                             "  --allow-no-shaders             Allow shipping audit without products/shaders/distribution.json\n"
                             "  --format <id>                  Export format ID (default: usd)\n"
                             "  --output <path>                Destination path for --export-scene\n"
                             "  --flatten                      Export a single flattened file instead of preserving layers\n"
                             "  --no-meshes                    Skip standard geometry export during --export-scene\n"
                             "  --no-materials                 Skip standard material export during --export-scene\n"
                             "  --include-custom-components    Also emit engine sky:comp:* attributes during --export-scene\n");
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
        const auto cfgRel = FilePath("configs") / FilePath(CookConfig::CONFIG_FILENAME);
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

    class AssetToolApplication : public Application {
    public:
        bool CookAllRequested() const { return cookAll; }
        const std::vector<std::string> &CookIds() const { return cookIds; }
        const std::string &CookTargetName() const { return targetName; }
        const std::string &PresetName() const { return presetName; }
        const std::string &DdcDir() const { return ddcDir; }
        bool ForceRecook() const { return forceRecook; }
        const std::string &CookConfigError() const { return cookConfigError; }
        const std::string &ParseError() const { return parseError; }
        const std::string &ProjectPath() const { return projectPath; }
        const std::string &ExportScenePath() const { return exportScenePath; }
        const std::string &ExportFormat() const { return exportFormat; }
        const std::string &ExportOutput() const { return exportOutput; }
        bool ExportFlatten() const { return exportFlatten; }
        bool ExportMeshes() const { return !exportNoMeshes; }
        bool ExportMaterials() const { return !exportNoMaterials; }
        bool ExportCustomComponents() const { return exportIncludeCustomComponents; }
        const std::string &StatisticsOutput() const { return statisticsOutput; }
        const std::string &SourcePrefix() const { return sourcePrefix; }
        const std::string &EnginePath() const { return enginePath; }
        bool PackRequested() const { return packMode; }
        bool AuditPackageRequested() const { return auditPackageMode; }
        const std::string &EmitShaderUsagePath() const { return emitShaderUsagePath; }
        const ShaderUsageEmitOptions &ShaderUsageOptions() const { return shaderUsageOptions; }
        const PackageCommandOptions &PackOptions() const { return packOptions; }
        const PackageAuditOptions &AuditPackageOptions() const { return auditPackageOptions; }

    protected:
        void ParseStartArgs() override
        {
            CmdOptions options("AssetTool", "SkyEngine stateless batch asset cook, pack & audit CLI");
            options.add_options()("dump-catalog", "Inspect a binary SCAT v2 catalog.bin file", CmdValue<std::string>())(
                "mesh-statistics", "Export producer-owned statistics after successful cook", CmdValue<std::string>())(
                "source-prefix", "Restrict cook-all to a logical source directory", CmdValue<std::string>())(
                "p,project", "Project Directory", CmdValue<std::string>())("e,engine", "Engine Directory", CmdValue<std::string>())(
                "modules-manifest", "Override active modules_game.json manifest", CmdValue<std::string>())(
                "ddc", "Override Asset DDC root directory", CmdValue<std::string>())(
                "force-recook", "Bypass Asset DDC lookup and force rebuild")(
                "cook-all", "Cook all project sources in topological waves via CookEngine")(
                "cook-ids", "Comma-separated source UUIDs to cook", CmdValue<std::string>())(
                "target", "Concrete cook target name", CmdValue<std::string>())("platform", "Target platform name", CmdValue<std::string>())(
                "emit-shader-usage", "Emit ShaderUsageCollector v3 JSON", CmdValue<std::string>())(
                "shader-sources", "Staged shader sources directory", CmdValue<std::string>())(
                "distribution", "Shader distribution name", CmdValue<std::string>())(
                "distribution-out", "Output path for shader distribution.json v2", CmdValue<std::string>())(
                "shader-target", "Shader target (repeatable/CSV)", CmdValue<std::string>())(
                "cooked", "Cooked target directory", CmdValue<std::string>())(
                "shaders", "Cooked shader products directory", CmdValue<std::string>())(
                "preset", "Export preset name", CmdValue<std::string>())("out", "Output directory for pack", CmdValue<std::string>())(
                "package-id", "Logical package ID for SKYPGK2", CmdValue<std::string>())(
                "asset-packaging", "Asset packaging mode (loose|pkg)", CmdValue<std::string>())(
                "shader-packaging", "Shader cache packaging (embedded|separate|none)", CmdValue<std::string>())(
                "volume-bytes", "Volume byte limit for SKYPGK2", CmdValue<std::string>())(
                "world", "Primary .world root (repeatable/CSV)", CmdValue<std::string>())(
                "extra-root", "Additional asset root (repeatable/CSV)", CmdValue<std::string>())(
                "default-scene", "Override defaultScene written to staged modules_game.json", CmdValue<std::string>())(
                "package", "Packaged directory for audit", CmdValue<std::string>())("development", "Development packaging mode")(
                "verify-payloads", "Verify product payload decoding via Metadata handlers")(
                "shipping", "Enforce strict shipping hygiene during audit")(
                "require-shaders", "Require products/shaders/distribution.json during audit")(
                "allow-no-shaders", "Allow shipping audit without products/shaders/distribution.json")(
                "export-scene", "Native layered .world scene to export", CmdValue<std::string>())(
                "format", "Export format ID (e.g. usd)", CmdValue<std::string>())("output", "Output path for scene export", CmdValue<std::string>())(
                "flatten", "Export flattened single-file scene")("no-meshes", "Skip mesh geometry export")("no-materials", "Skip material export")(
                "include-custom-components", "Include custom sky:comp:* attributes")("h,help", "Print usage");

            const std::vector<std::string> argList(arguments.values.begin(), arguments.values.end());
            std::vector<const char *>      argv;
            argv.reserve(argList.size() + 1u);
            argv.push_back(argList.empty() ? "AssetTool" : argList[0].c_str());
            for (size_t i = 1; i < argList.size(); ++i) {
                const std::string &tok = argList[i];
                if (i == 1 && tok == "pack") {
                    packMode = true;
                    continue;
                }
                if (i == 1 && tok == "audit") {
                    auditPackageMode = true;
                    continue;
                }
                argv.push_back(tok.c_str());
            }

            CmdParseResult result;
            if (!options.Parse(static_cast<int32_t>(argv.size()), argv.data(), result)) {
                parseError = result.GetError();
                return;
            }
            const auto collectMulti = [&](const std::string &name, std::vector<std::string> &dest) {
                std::vector<std::string> values;
                if (result.TryGetValue(name, values)) {
                    for (const auto &raw : values) {
                        for (auto &item : SplitCsv(raw)) {
                            dest.push_back(std::move(item));
                        }
                    }
                }
            };
            collectMulti("shader-target", shaderUsageOptions.shaderTargets);
            collectMulti("world", packOptions.worlds);
            collectMulti("extra-root", packOptions.extraRoots);

            if (result.count("project") != 0u) {
                projectPath = result["project"].as<std::string>();
            }
            if (result.count("engine") != 0u) {
                enginePath = result["engine"].as<std::string>();
            }
            if (result.count("ddc") != 0u) {
                ddcDir = result["ddc"].as<std::string>();
            }
            forceRecook = result.count("force-recook") != 0u;
            if (result.count("target") != 0u) {
                targetName = result["target"].as<std::string>();
            } else if (result.count("platform") != 0u) {
                targetName = result["platform"].as<std::string>();
            }
            if (result.count("platform") != 0u) {
                platformName = result["platform"].as<std::string>();
            }
            if (result.count("cook-ids") != 0u) {
                cookIds = SplitCsv(result["cook-ids"].as<std::string>());
            }
            cookAll = result.count("cook-all") != 0u;
            if (result.count("emit-shader-usage") != 0u) {
                emitShaderUsagePath = result["emit-shader-usage"].as<std::string>();
            }
            if (result.count("export-scene") != 0u) {
                exportScenePath = result["export-scene"].as<std::string>();
            }
            if (result.count("format") != 0u) {
                exportFormat = result["format"].as<std::string>();
            }
            if (result.count("output") != 0u) {
                exportOutput = result["output"].as<std::string>();
            }
            exportFlatten                 = result.count("flatten") != 0u;
            exportNoMeshes                = result.count("no-meshes") != 0u;
            exportNoMaterials             = result.count("no-materials") != 0u;
            exportIncludeCustomComponents = result.count("include-custom-components") != 0u;
            if (result.count("mesh-statistics") != 0u) {
                statisticsOutput = result["mesh-statistics"].as<std::string>();
            }
            if (result.count("source-prefix") != 0u) {
                sourcePrefix = result["source-prefix"].as<std::string>();
            }

            shaderUsageOptions.projectDir      = projectPath;
            shaderUsageOptions.engineDir       = enginePath;
            shaderUsageOptions.outputUsagePath = emitShaderUsagePath;
            shaderUsageOptions.platform        = !platformName.empty() ? platformName : targetName;
            if (result.count("cooked") != 0u) {
                shaderUsageOptions.cookedDir = result["cooked"].as<std::string>();
                packOptions.cookedDir        = result["cooked"].as<std::string>();
            }
            if (result.count("shader-sources") != 0u) {
                shaderUsageOptions.shaderSourcesDir = result["shader-sources"].as<std::string>();
            }
            if (result.count("distribution") != 0u) {
                shaderUsageOptions.distributionName = result["distribution"].as<std::string>();
            }
            if (result.count("distribution-out") != 0u) {
                shaderUsageOptions.outputDistributionPath = result["distribution-out"].as<std::string>();
            }
            if (result.count("modules-manifest") != 0u) {
                shaderUsageOptions.modulesManifest = result["modules-manifest"].as<std::string>();
            }
            if (result.count("preset") != 0u) {
                presetName                    = result["preset"].as<std::string>();
                shaderUsageOptions.presetName = presetName;
                packOptions.presetName        = presetName;
            }

            packOptions.projectDir     = projectPath;
            packOptions.engineDir      = enginePath;
            packOptions.platform       = platformName;
            packOptions.cookTarget     = targetName;
            packOptions.development    = result.count("development") != 0u;
            packOptions.verifyPayloads = result.count("verify-payloads") != 0u;
            if (result.count("shaders") != 0u) {
                packOptions.shadersDir = result["shaders"].as<std::string>();
            }
            if (result.count("default-scene") != 0u) {
                packOptions.defaultScene = result["default-scene"].as<std::string>();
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

            if (result.count("package") != 0u) {
                auditPackageOptions.packageDir = result["package"].as<std::string>();
                auditPackageMode               = true;
            }
            auditPackageOptions.verifyPayloads = result.count("verify-payloads") != 0u;
            auditPackageOptions.shipping       = result.count("shipping") != 0u;
            auditPackageOptions.requireShaders = result.count("require-shaders") != 0u;
            auditPackageOptions.allowNoShaders = result.count("allow-no-shaders") != 0u;
            if (auditPackageOptions.requireShaders && auditPackageOptions.allowNoShaders) {
                parseError = "--require-shaders and --allow-no-shaders are mutually exclusive";
            }
        }

        bool IsMetadataOnlyMode() const
        {
            if (cookAll || !cookIds.empty() || !exportScenePath.empty()) {
                return false;
            }
            return auditPackageMode || packMode || !emitShaderUsagePath.empty();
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
                LOG_E(TAG, "This AssetTool build supports audit/pack/metadata operations only; cook requires SKY_DEVELOP");
                return false;
            }
#endif
            const std::string root = metadataOnly ? Platform::Get()->GetBundlePath() : enginePath;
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
            if (projectPath.empty() || enginePath.empty()) {
                LOG_E(TAG, "AssetTool requires --project and --engine");
                return false;
            }

            const NativeFileSystemPtr workFs   = NativeFileSystem::Create(projectPath);
            const NativeFileSystemPtr engineFs = new NativeFileSystem(enginePath);

            AssetManager::Get()->SetWorkFileSystem(workFs);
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
            return true;
        }

        void PostInit() override
        {
            if (IsMetadataOnlyMode()) {
                return;
            }
            cookConfigError.clear();
            if (!AssetBuilderManager::Get()->ReloadCookConfig(&cookConfigError)) {
                LOG_E(TAG, "Cook configuration validation failed: %s", cookConfigError.c_str());
            }
        }

    private:
        std::string              projectPath;
        std::string              enginePath;
        std::string              ddcDir;
        std::string              targetName;
        std::string              platformName;
        std::string              presetName;
        std::string              cookConfigError;
        std::string              parseError;
        std::vector<std::string> cookIds;
        std::string              emitShaderUsagePath;
        std::string              exportScenePath;
        std::string              exportFormat;
        std::string              exportOutput;
        std::string              statisticsOutput;
        std::string              sourcePrefix;
        ShaderUsageEmitOptions   shaderUsageOptions;
        PackageCommandOptions    packOptions;
        PackageAuditOptions      auditPackageOptions;
        bool                     packMode                      = false;
        bool                     auditPackageMode              = false;
        bool                     cookAll                       = false;
        bool                     forceRecook                   = false;
        bool                     exportFlatten                 = false;
        bool                     exportNoMeshes                = false;
        bool                     exportNoMaterials             = false;
        bool                     exportIncludeCustomComponents = false;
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
            if (!asset_tool::LoadProjectAndPreset(app.ProjectPath(), app.PresetName(), proj, hasProj, preset, hasPreset, presetErr)) {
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

    int RunSceneExport(const AssetToolApplication &app)
    {
        const std::string format   = app.ExportFormat().empty() ? std::string("usd") : app.ExportFormat();
        const auto        exporter = scene::SceneInterchangeRegistry::Get()->FindExporter(format);
        if (!exporter) {
            LOG_E(TAG, "export-scene: no scene exporter registered for format '%s' (ensure its export module is enabled)", format.c_str());
            return 1;
        }
        if (app.ExportOutput().empty()) {
            LOG_E(TAG, "export-scene requires --output <path>");
            return 1;
        }
        std::unique_ptr<scene::SceneStage> stage;
        if (const auto status = scene::SceneStage::Open(app.ExportScenePath(), stage); !status) {
            LOG_E(TAG, "export-scene: failed to open '%s': %s", app.ExportScenePath().c_str(), status.message.c_str());
            return 1;
        }
        scene::SceneExportOptions options;
        options.outputPath             = app.ExportOutput();
        options.mode                   = app.ExportFlatten() ? scene::SceneExportMode::FLATTENED : scene::SceneExportMode::LAYERED;
        options.exportMeshes           = app.ExportMeshes();
        options.exportMaterials        = app.ExportMaterials();
        options.exportCustomComponents = app.ExportCustomComponents();
        options.projectDirectory       = app.ProjectPath();

        const auto result = exporter->ExportStage(*stage, options);
        for (const auto &warn : result.warnings) {
            LOG_W(TAG, "export-scene warning: %s", warn.c_str());
        }
        if (!result.ok) {
            LOG_E(TAG, "export-scene failed: %s", result.error.c_str());
            return 1;
        }
        LOG_I(TAG, "export-scene: exported %zu file(s) to '%s'", result.writtenFiles.size(), options.outputPath.c_str());
        return 0;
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
        std::vector<std::string> rawShaderTargets;
        if (parsed.TryGetValue("shader-target", rawShaderTargets)) {
            for (const auto &raw : rawShaderTargets) {
                for (auto &item : SplitCsv(raw)) {
                    qOpts.explicitShaderTargets.push_back(std::move(item));
                }
            }
        }
        return asset_tool::RunProjectQueryCommand(qOpts);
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

    Platform *platform = Platform::Get();
    if (!platform->Init({})) {
        return 1;
    }

    AssetToolApplication app;
    if (!app.Init(argc, argv)) {
        return 1;
    }

    if (app.AuditPackageRequested()) {
        const auto status = RunPackageAudit(app.AuditPackageOptions());
        if (!status) {
            LOG_E(TAG, "audit failed: %s", status.message.c_str());
        }
        return status ? 0 : 1;
    }

    if (app.PackRequested()) {
        const auto status = RunPackageCommand(app.PackOptions());
        if (!status) {
            LOG_E(TAG, "pack failed: %s", status.message.c_str());
        }
        return status ? 0 : 1;
    }

    if (!app.EmitShaderUsagePath().empty() && !app.CookAllRequested() && app.CookIds().empty()) {
        const auto status = EmitShaderUsage(app.ShaderUsageOptions());
        if (!status) {
            LOG_E(TAG, "emit-shader-usage failed: %s", status.message.c_str());
        }
        return status ? 0 : 1;
    }

    const bool hasMode = app.CookAllRequested() || !app.CookIds().empty() || !app.ExportScenePath().empty();
    if (!hasMode) {
        PrintUsage(stderr);
        return 1;
    }

    if (const auto error = AssetDataBase::Get()->Load(); !error.Complete()) {
        if (!error.errors.empty())
            LOG_E(TAG, "asset scan failed at '%s': %s", error.errors.front().path.GetStr().c_str(), error.errors.front().code.message().c_str());
        else
            LOG_E(TAG, "asset scan skipped %zu blocked directories; resolve pending publication before cook", error.blockedDirs.size());
        return 1;
    }

    if (!app.ExportScenePath().empty()) {
        return RunSceneExport(app);
    }

    int         cookExit = 0;
    std::string resolvedCookTarget;
    if (app.CookAllRequested()) {
        cookExit = RunBatchCook(app, false, &resolvedCookTarget);
    } else if (!app.CookIds().empty()) {
        cookExit = RunBatchCook(app, true, &resolvedCookTarget);
    } else {
        PrintUsage(stderr);
        return 1;
    }
    if (cookExit != 0) {
        return cookExit;
    }
    if (!app.EmitShaderUsagePath().empty()) {
        ShaderUsageEmitOptions emitOpts = app.ShaderUsageOptions();
        const std::string      effectiveTarget = !resolvedCookTarget.empty() ? resolvedCookTarget : app.CookTargetName();
        if (emitOpts.cookedDir.empty() && !app.ProjectPath().empty() && !effectiveTarget.empty()) {
            emitOpts.cookedDir = std::filesystem::path(app.ProjectPath()) / "Intermediate" / "cooked" / effectiveTarget;
        }
        const auto status = EmitShaderUsage(emitOpts);
        if (!status) {
            LOG_E(TAG, "emit-shader-usage failed: %s", status.message.c_str());
            return 1;
        }
    }
    return 0;
}
