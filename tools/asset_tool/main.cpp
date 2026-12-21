//
// Created by blues on 2026/10/3.
//

#include "ProductAudit.h"
#include <content/scene/SceneInterchange.h>
#include <content/scene/SceneStage.h>
#include <core/cmdline/CmdParser.h>
#include <core/file/FileIO.h>
#include <core/file/MultiFileSystem.h>
#include <core/hash/Sha256.h>
#include <core/logger/Logger.h>
#include <framework/application/Application.h>
#include <framework/application/ModuleManifest.h>
#include <framework/asset/AssetBuilderManager.h>
#include <framework/asset/AssetDataBase.h>
#include <framework/asset/AssetDependencyProvider.h>
#include <framework/asset/AssetExecutor.h>
#include <framework/asset/AssetManager.h>
#include <framework/asset/CookCache.h>
#include <framework/asset/JsonLines.h>
#include <framework/asset/ProductIndex.h>
#include <framework/asset/SourceGroup.h>
#include <framework/platform/PlatformBase.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <map>
#include <mutex>
#include <rapidjson/stringbuffer.h>
#include <rapidjson/writer.h>
#include <sstream>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

using namespace sky;

namespace {

    const char *TAG = "AssetTool";

    void PrintUsage(FILE *stream)
    {
        std::fprintf(stream, "Usage: AssetTool <mode> [options]\n"
                             "\n"
                             "Modes (specify one):\n"
                             "  --cook-all                     Cook all project sources in topological waves (incremental + orphan GC)\n"
                             "  --cook-ids <uuid1,uuid2,...>   Cook specific source UUIDs\n"
                             "  --export-scene <scene.world>   Export a native layered scene via registered export plugin\n"
                             "  --audit-products <manifest>    Verify a staged package asset-roots.json without source access\n"
                             "  --dump-index <product.idx>     Inspect a binary SPDI v1 product.idx file\n"
                             "  -m, --migrate                  Seed legacy (bundle, path) UUIDs into source manifests\n"
                             "  -h, --help                     Print this help message\n"
                             "\n"
                             "Options:\n"
                             "  -p, --project <dir>            Project workspace directory\n"
                             "  -e, --engine <dir>             Engine root directory\n"
                             "  -i, --intermediate <dir>       Intermediate directory (default: <project>/Intermediate)\n"
                             "  --target <name>                Target platform / quality tier (alias: --platform)\n"
                             "  --bundles <b1,b2,...>          Restrict cooking to the listed product bundles\n"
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

    int DumpProductIndexFile(const std::string &pathStr)
    {
        std::vector<uint8_t> bytes;
        if (!ReadBin(FilePath(pathStr), bytes)) {
            std::fprintf(stderr, "AssetTool: failed to read product index '%s'\n", pathStr.c_str());
            return 1;
        }
        ProductIndex index;
        if (!index.Parse(bytes)) {
            std::fprintf(stderr, "AssetTool: invalid SPDI v1 product index '%s'\n", pathStr.c_str());
            return 1;
        }
        const auto records = index.ToRecords();
        std::printf("SPDI v1 index '%s': %zu entries\n", pathStr.c_str(), records.size());
        for (const auto &rec : records) {
            std::printf("  %s  %s\n", rec.uuid.ToString().c_str(), rec.path.c_str());
        }
        return 0;
    }

    class AssetToolApplication : public Application {
    public:
        bool MigrateRequested() const
        {
            return migrate;
        }
        bool CookAllRequested() const
        {
            return cookAll;
        }
        const std::vector<std::string> &CookIds() const
        {
            return cookIds;
        }
        const std::string &CookTargetName() const
        {
            return targetName;
        }
        const std::unordered_set<std::string> &BundleFilter() const
        {
            return bundleFilter;
        }
        const std::string &AuditManifest() const
        {
            return auditManifest;
        }
        const std::string &ProjectPath() const
        {
            return projectPath;
        }
        const std::string &ExportScenePath() const
        {
            return exportScenePath;
        }
        const std::string &ExportFormat() const
        {
            return exportFormat;
        }
        const std::string &ExportOutput() const
        {
            return exportOutput;
        }
        bool ExportFlatten() const
        {
            return exportFlatten;
        }
        bool ExportMeshes() const
        {
            return !exportNoMeshes;
        }
        bool ExportMaterials() const
        {
            return !exportNoMaterials;
        }
        bool ExportCustomComponents() const
        {
            return exportIncludeCustomComponents;
        }
        const std::string &StatisticsOutput() const
        {
            return statisticsOutput;
        }
        const std::string &SourcePrefix() const
        {
            return sourcePrefix;
        }

    protected:
        void ParseStartArgs() override
        {
            CmdOptions options("AssetTool", "SkyEngine stateless batch asset cook & audit CLI");
            options.allow_unrecognised_options();
            options.add_options()("audit-products", "Verify a staged package asset-roots.json without source access or cook",
                                  CmdValue<std::string>())("dump-index", "Inspect a binary SPDI v1 product.idx file", CmdValue<std::string>())(
                "mesh-statistics", "Export producer-owned statistics after successful cook",
                CmdValue<std::string>())("source-prefix", "Restrict cook-all to a logical source directory",
                                         CmdValue<std::string>())("p,project", "Project Directory", CmdValue<std::string>())(
                "e,engine", "Engine Directory", CmdValue<std::string>())("i,intermediate", "Intermediate Directory", CmdValue<std::string>())(
                "m,migrate", "Seed legacy (bundle, path) UUIDs into every source manifest")("cook-all",
                                                                                            "Cook all project sources for --target/--platform")(
                "cook-ids", "Comma-separated source UUIDs to cook",
                CmdValue<std::string>())("target", "Target name / platform",
                                         CmdValue<std::string>())("platform", "Target platform alias for --target", CmdValue<std::string>())(
                "bundles", "Comma-separated product bundles to cook",
                CmdValue<std::string>())("export-scene", "Native layered .world scene to export", CmdValue<std::string>())(
                "format", "Export format ID (e.g. usd)", CmdValue<std::string>())("output", "Output path for scene export", CmdValue<std::string>())(
                "flatten", "Export flattened single-file scene")("no-meshes", "Skip mesh geometry export")("no-materials", "Skip material export")(
                "include-custom-components", "Include custom sky:comp:* attributes")("h,help", "Print usage");

            std::vector<const char *> argv(arguments.args.begin(), arguments.args.end());
            if (argv.empty() || (argv.front() != nullptr && argv.front()[0] == '-')) {
                argv.insert(argv.begin(), "AssetTool");
            }
            auto result = options.parse(static_cast<int32_t>(argv.size()), argv.data());
            if (result.count("project") != 0u) {
                projectPath = result["project"].as<std::string>();
            }
            if (result.count("engine") != 0u) {
                enginePath = result["engine"].as<std::string>();
            }
            if (result.count("intermediate") != 0u) {
                intermediatePath = result["intermediate"].as<std::string>();
            }
            if (result.count("target") != 0u) {
                targetName = result["target"].as<std::string>();
            } else if (result.count("platform") != 0u) {
                targetName = result["platform"].as<std::string>();
            }
            if (result.count("bundles") != 0u) {
                for (auto &b : SplitCsv(result["bundles"].as<std::string>())) {
                    bundleFilter.insert(std::move(b));
                }
            }
            if (result.count("cook-ids") != 0u) {
                cookIds = SplitCsv(result["cook-ids"].as<std::string>());
            }
            migrate = result.count("migrate") != 0u;
            cookAll = result.count("cook-all") != 0u;
            if (result.count("audit-products") != 0u) {
                auditManifest = result["audit-products"].as<std::string>();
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
        }

        bool LoadConfigs() override
        {
            const bool audit = !auditManifest.empty();
#if !SKY_DEVELOP
            if (!audit) {
                LOG_E(TAG, "This AssetTool build supports product audit only; cook requires SKY_DEVELOP");
                return false;
            }
#endif
            const std::string root = audit ? Platform::Get()->GetBundlePath() : enginePath;
            const std::string path = root + (audit ? "/configs/modules_asset_audit.json" : "/configs/modules_asset_tool.json");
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
            if (!auditManifest.empty()) {
                return true;
            }
            if (projectPath.empty() || enginePath.empty()) {
                LOG_E(TAG, "AssetTool requires --project and --engine");
                return false;
            }

            const std::string intermediate = intermediatePath.empty() ? (projectPath + "/Intermediate") : intermediatePath;

            const NativeFileSystemPtr workFs   = new NativeFileSystem(projectPath);
            const NativeFileSystemPtr engineFs = new NativeFileSystem(enginePath);

            AssetManager::Get()->SetWorkFileSystem(workFs);
            AssetDataBase::Get()->SetEngineFs(engineFs);
            AssetDataBase::Get()->SetWorkSpaceFs(workFs->CreateSubSystem("assets", true));
            AssetManager::Get()->SetSourceCatalog(AssetDataBase::Get());

            // Configure engine and intermediate roots BEFORE SetWorkSpaceFs parses cook presets.
            AssetBuilderManager::Get()->SetEngineFs(engineFs);
            AssetBuilderManager::Get()->SetInterMediateFs(new NativeFileSystem(intermediate));
            if (!AssetBuilderManager::Get()->SetWorkSpaceFs(workFs)) {
                LOG_E(TAG, "Failed to read asset cook configuration");
                return false;
            }
            return true;
        }

        void PostInit() override
        {
            if (!auditManifest.empty()) {
                return;
            }
            auto                       *builders = AssetBuilderManager::Get();
            CounterPtr<MultiFileSystem> configs  = new MultiFileSystem();
            configs->AddFileSystem(builders->GetWorkSpaceFs()->CreateSubSystem("configs", false));
            configs->AddFileSystem(builders->GetEngineFs()->CreateSubSystem("configs", false));
            builders->LoadBuildConfigs(configs);
        }

    private:
        std::string                     projectPath;
        std::string                     enginePath;
        std::string                     intermediatePath;
        std::string                     targetName;
        std::unordered_set<std::string> bundleFilter;
        std::vector<std::string>        cookIds;
        std::string                     auditManifest;
        std::string                     exportScenePath;
        std::string                     exportFormat;
        std::string                     exportOutput;
        std::string                     statisticsOutput;
        std::string                     sourcePrefix;
        bool                            migrate                       = false;
        bool                            cookAll                       = false;
        bool                            exportFlatten                 = false;
        bool                            exportNoMeshes                = false;
        bool                            exportNoMaterials             = false;
        bool                            exportIncludeCustomComponents = false;
    };

    std::vector<Uuid> CollectProductsForSource(AssetDataBase *db, const Uuid &ownerId)
    {
        std::vector<Uuid> products{ownerId};
        db->ForEachGenerated([&](const GeneratedAssetRecord &rec) {
            if (rec.active && rec.owner == ownerId && rec.uuid) {
                products.push_back(rec.uuid);
            }
        });
        return products;
    }

    int RunBatchCook(const AssetToolApplication &app, bool isSubset)
    {
        auto *db         = AssetDataBase::Get();
        auto *builderMgr = AssetBuilderManager::Get();
        auto *am         = AssetManager::Get();

        auto cookConfig = builderMgr->GetCookConfig();
        if (!app.CookTargetName().empty()) {
            cookConfig.SetActivePlatform(app.CookTargetName());
        }
        builderMgr->SetCookConfig(std::move(cookConfig));
        const auto        effectiveCfg   = builderMgr->GetCookConfig();
        const std::string activePlatform = effectiveCfg.GetActivePlatform();

        // Determine source subset (all sources or explicit --cook-ids).
        const auto               allSources = db->GetSources();
        std::unordered_set<Uuid> selectedSources;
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
                selectedSources.insert(owner);
            }
        } else {
            for (const auto &[id, src] : allSources) {
                if (!app.SourcePrefix().empty() && src) {
                    auto logical = src->path.GetStr();
                    std::replace(logical.begin(), logical.end(), '\\', '/');
                    if (!logical.starts_with(app.SourcePrefix())) {
                        continue;
                    }
                }
                selectedSources.insert(id);
            }
        }

        AssetDependencyGraph graph;
        db->BuildDependencyGraph(graph);
        std::vector<std::vector<Uuid>> waves;
        std::vector<Uuid>              cycleNodes;
        if (!graph.TopologicalWaves(waves, cycleNodes)) {
            std::string list;
            for (const auto &c : cycleNodes) {
                if (!list.empty()) {
                    list += ", ";
                }
                list += c.ToString();
            }
            LOG_E(TAG, "cook aborted: circular source dependencies detected (%s)", list.c_str());
            return 1;
        }

        NativeFileSystemPtr workspaceFs = new NativeFileSystem(app.ProjectPath());
        CookCache           cookCache(workspaceFs);

        std::unordered_set<std::string>                           loadedStates;
        std::map<std::pair<std::string, std::string>, bool>       dirtyStates;
        std::unordered_map<std::string, std::unordered_set<Uuid>> activeProductsByBundle;
        const bool                                                hasSubsetFilter = isSubset || !app.SourcePrefix().empty();
        if (!hasSubsetFilter) {
            // Seed all bundles targeted by this run so bundles whose sources were all deleted are still GC'd.
            for (const auto &target : effectiveCfg.GetTargets("", activePlatform)) {
                const std::string bundle = effectiveCfg.ResolveBundleForTarget(target);
                if (app.BundleFilter().empty() || app.BundleFilter().contains(bundle)) {
                    activeProductsByBundle[bundle];
                }
            }
        }
        std::unordered_map<std::string, std::unordered_map<Uuid, std::string>> computedCookKeys; // target -> (sourceUuid -> cookKey)

        const auto ensureStateLoaded = [&](const std::string &target, const std::string &bundle) {
            std::string key = target;
            key.push_back('\0');
            key.append(bundle);
            if (loadedStates.insert(key).second) {
                cookCache.LoadState(target, bundle);
            }
        };

        uint32_t cookedCount  = 0;
        uint32_t skippedCount = 0;
        uint32_t failedCount  = 0;
        uint32_t resolvedJobs = 0;

        for (const auto &wave : waves) {
            struct PendingJob {
                AssetSourcePtr src;
                std::string    target;
                std::string    bundle;
                std::string    cookKey;
                FileSystemPtr  bundleFs;
            };

            std::vector<PendingJob> toBuild;
            for (const auto &uuid : wave) {
                if (!selectedSources.contains(uuid)) {
                    continue;
                }
                const auto srcIt = allSources.find(uuid);
                if (srcIt == allSources.end() || !srcIt->second) {
                    continue;
                }
                const auto &src      = srcIt->second;
                const auto *builder  = builderMgr->QueryBuilder(src->ext);
                const auto  cookJson = db->GetCookJson(uuid);
                const auto  targets  = effectiveCfg.GetTargets(cookJson, activePlatform);

                for (const auto &target : targets) {
                    const std::string bundle = effectiveCfg.ResolveBundleForTarget(target);
                    if (!app.BundleFilter().empty() && !app.BundleFilter().contains(bundle)) {
                        continue;
                    }
                    ++resolvedJobs;
                    ensureStateLoaded(target, bundle);

                    const auto bundleFs = am->GetBundleFileSystem(bundle);
                    if (!bundleFs) {
                        LOG_E(TAG, "cook: product bundle '%s' (target '%s') is not registered", bundle.c_str(), target.c_str());
                        ++failedCount;
                        continue;
                    }

                    // Compute SHA-256 CookKey for incremental skip.
                    std::string cookKey;
                    const bool  platformDependent = builder ? builder->IsPlatformDependent() : false;
                    if (builder != nullptr) {
                        const auto           snapshot = db->CaptureSource(uuid);
                        std::vector<uint8_t> sourceBytes;
                        if (snapshot.filesystem && snapshot.source) {
                            if (const auto f = snapshot.filesystem->OpenFile(snapshot.source->path)) {
                                f->ReadBin(sourceBytes);
                            }
                        }
                        CookKeyInput keyIn;
                        keyIn.sourceUuid                   = uuid;
                        keyIn.builderId                    = src->ext;
                        keyIn.builderVersion               = builder->GetVersion();
                        keyIn.isPlatformDependent          = platformDependent;
                        keyIn.target                       = target;
                        const std::string domain           = std::string(builder->QueryType(src->ext));
                        const auto        overrideSettings = effectiveCfg.GetEffectiveTargetSettings(cookJson, target, domain);
                        for (const auto &[k, v] : builderMgr->GetBuilderSettings(src->ext, bundle, overrideSettings)) {
                            keyIn.effectiveSettings[k] = v;
                        }
                        for (const auto &[k, v] : overrideSettings) {
                            keyIn.effectiveSettings[k] = v;
                        }
                        keyIn.sourceBytes        = sourceBytes;
                        bool extraInputsComplete = true;
                        if (snapshot.filesystem && snapshot.source) {
                            std::vector<std::string> extraFiles;
                            if (builder->CollectAdditionalInputFiles(snapshot.filesystem, snapshot.source->path, extraFiles)) {
                                for (const auto &ef : extraFiles) {
                                    std::vector<uint8_t> extraBytes;
                                    if (ReadBin(FilePath(ef), extraBytes)) {
                                        keyIn.extraInputSha256.emplace_back(ef, CookCache::Sha256Hex(extraBytes));
                                    } else {
                                        extraInputsComplete = false;
                                        break;
                                    }
                                }
                            } else {
                                extraInputsComplete = false;
                            }
                        }
                        const auto &keyMap = computedCookKeys[target];
                        for (const auto &depId : src->dependencies) {
                            Uuid depOwner = depId;
                            db->GetOwner(depId, depOwner);
                            const auto kIt = keyMap.find(depOwner);
                            keyIn.directDepCookKeys.emplace_back(depId, kIt != keyMap.end() ? kIt->second : std::string{});
                        }
                        if (extraInputsComplete) {
                            cookKey = CookCache::ComputeCookKey(keyIn);
                        }
                    }

                    // Incremental cache hit check (fast 64B SPRD v2 header check).
                    if (!cookKey.empty() && cookCache.CanSkip(target, bundle, uuid, cookKey, bundleFs)) {
                        CookStateEntry entry;
                        if (cookCache.GetEntry(target, bundle, uuid, entry)) {
                            for (const auto &pid : entry.productUuids) {
                                activeProductsByBundle[bundle].insert(pid);
                            }
                        }
                        computedCookKeys[target][uuid] = cookKey;
                        ++skippedCount;
                        continue;
                    }

                    toBuild.push_back({src, target, bundle, cookKey, bundleFs});
                }
            }

            if (toBuild.empty()) {
                continue;
            }

            // Execute all independent jobs in this wave concurrently on AssetExecutor::cookPool.
            std::vector<AssetBuildResult> results(toBuild.size());
            std::vector<uint8_t>          completed(toBuild.size(), 0);
            std::mutex                    resultMutex;

            for (size_t i = 0; i < toBuild.size(); ++i) {
                const auto &job = toBuild[i];
                builderMgr->BuildRequest(job.src->uuid, job.target, [&, i](const AssetBuildResult &res) {
                    std::lock_guard<std::mutex> lock(resultMutex);
                    results[i]   = res;
                    completed[i] = 1;
                });
            }
            AssetExecutor::Get()->WaitForAll();

            for (size_t i = 0; i < toBuild.size(); ++i) {
                const auto &job = toBuild[i];
                if (!completed[i]) {
                    LOG_E(TAG, "cook: missing build completion for '%s' target '%s'", job.src->path.GetStr().c_str(), job.target.c_str());
                    ++failedCount;
                    continue;
                }
                const auto &res = results[i];
                if (res.retCode != AssetBuildRetCode::SUCCESS && res.retCode != AssetBuildRetCode::SKIPPED) {
                    LOG_E(TAG, "cook-all: failed '%s' target '%s': %s", job.src->path.GetStr().c_str(), job.target.c_str(), res.error.c_str());
                    ++failedCount;
                    continue;
                }

                const auto products = CollectProductsForSource(db, job.src->uuid);
                for (const auto &pid : products) {
                    activeProductsByBundle[job.bundle].insert(pid);
                }
                if (!job.cookKey.empty()) {
                    cookCache.PutEntry(job.target, job.bundle, {job.src->uuid, job.cookKey, products});
                    dirtyStates[{job.target, job.bundle}]       = true;
                    computedCookKeys[job.target][job.src->uuid] = job.cookKey;
                }
                ++cookedCount;
            }
        }

        for (const auto &[tb, dirty] : dirtyStates) {
            if (dirty) {
                cookCache.SaveState(tb.first, tb.second);
            }
        }

        if (!isSubset && !selectedSources.empty() && resolvedJobs == 0) {
            LOG_E(TAG, "cook-all: %zu source(s) found but 0 cook targets resolved for target/platform '%s'", selectedSources.size(),
                  activePlatform.c_str());
            return 1;
        }

        uint32_t reclaimedFiles = 0;
        uint32_t reclaimedIdx   = 0;
        if (!hasSubsetFilter && failedCount == 0) {
            for (const auto &[bundle, activeIds] : activeProductsByBundle) {
                if (const auto bundleFs = am->GetBundleFileSystem(bundle)) {
                    const auto gc = CookCache::ReclaimOrphanProducts(bundleFs, activeIds);
                    reclaimedFiles += gc.removedProductFiles;
                    reclaimedIdx += gc.removedIndexEntries;
                    if (gc.removedIndexEntries > 0) {
                        am->RefreshProductIndex();
                    }
                }
            }
        }

        if (!app.StatisticsOutput().empty() && failedCount == 0) {
            rapidjson::Document statistics(rapidjson::kArrayType);
            for (const auto &uuid : selectedSources) {
                const auto srcIt = allSources.find(uuid);
                if (srcIt == allSources.end() || !srcIt->second)
                    continue;
                const auto &src      = srcIt->second;
                const auto *builder  = builderMgr->QueryBuilder(src->ext);
                const auto  cookJson = db->GetCookJson(uuid);
                for (const auto &target : effectiveCfg.GetTargets(cookJson, activePlatform)) {
                    AssetBuildRequest captured;
                    if (const auto status = builderMgr->PrepareRequest(uuid, target, captured); !status) {
                        LOG_E(TAG, "statistics: preparation failed: %s", status.Describe().c_str());
                        ++failedCount;
                        continue;
                    }
                    std::string report;
                    const auto  status = builder ? builder->InspectProductStatistics(captured, report) : ProductStatus{ProductError::Unsupported, {}};
                    if (status.error == ProductError::Unsupported)
                        continue;
                    if (!status) {
                        LOG_E(TAG, "statistics: %s", status.Describe().c_str());
                        ++failedCount;
                        continue;
                    }
                    rapidjson::Document value;
                    value.Parse(report.data(), report.size());
                    if (value.HasParseError() || !value.IsObject()) {
                        LOG_E(TAG, "statistics: invalid producer report");
                        ++failedCount;
                        continue;
                    }
                    auto            &allocator = value.GetAllocator();
                    rapidjson::Value configurations(rapidjson::kArrayType);
                    bool             valid = true;
                    for (const auto &relative : builder->ConfigurationFiles()) {
                        const auto           filePath = FilePath("configs") / relative;
                        const bool           project  = builderMgr->GetWorkSpaceFs()->FileExist(filePath);
                        const auto           root     = project ? builderMgr->GetWorkSpaceFs() : builderMgr->GetEngineFs();
                        const auto           file     = root ? root->OpenFile(filePath) : FilePtr{};
                        std::vector<uint8_t> bytes;
                        if (!file || !file->ReadBin(bytes)) {
                            valid = false;
                            break;
                        }
                        const auto  digest = Sha256(bytes);
                        std::string hash;
                        for (const auto byte : digest) {
                            hash += "0123456789abcdef"[byte >> 4];
                            hash += "0123456789abcdef"[byte & 15];
                        }
                        rapidjson::Value configuration(rapidjson::kObjectType);
                        const auto       path = (project ? std::string{} : std::string("@engine/")) + filePath.GetStr();
                        configuration.AddMember("path", rapidjson::Value(path.c_str(), allocator), allocator);
                        configuration.AddMember("sha256", rapidjson::Value(hash.c_str(), allocator), allocator);
                        configurations.PushBack(configuration, allocator);
                    }
                    if (!valid) {
                        LOG_E(TAG, "statistics: configuration snapshot failed");
                        ++failedCount;
                        continue;
                    }
                    std::unique_ptr<AssetPublicationScope> statisticsScope;
                    if (const auto pubStatus = captured.publication->Acquire(statisticsScope); !pubStatus) {
                        LOG_E(TAG, "statistics: %s", pubStatus.Describe().c_str());
                        ++failedCount;
                        continue;
                    }
                    value.AddMember("configurationFiles", configurations, allocator);
                    rapidjson::Value copied;
                    copied.CopyFrom(value, statistics.GetAllocator());
                    statistics.PushBack(copied, statistics.GetAllocator());
                }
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
                if (!error && !path.parent_path().empty())
                    std::filesystem::create_directories(parent, error);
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

        LOG_I(TAG, "cook-all: %u product(s), %u failed for platform '%s' (%u skipped, %u orphan file(s) / %u index entry(ies) reclaimed)",
              cookedCount, failedCount, activePlatform.c_str(), skippedCount, reclaimedFiles, reclaimedIdx);
        return failedCount == 0 ? 0 : 1;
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
    // Handle zero-init CLI inspection/help modes before platform or module initialization.
    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "-h") == 0 || std::strcmp(argv[i], "--help") == 0) {
            PrintUsage(stdout);
            return 0;
        }
        if (std::strcmp(argv[i], "--dump-index") == 0) {
            if (i + 1 >= argc) {
                std::fprintf(stderr, "AssetTool: --dump-index requires a file path\n");
                return 1;
            }
            return DumpProductIndexFile(argv[i + 1]);
        }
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

    if (!app.AuditManifest().empty()) {
        const auto status = AuditPackagedProducts(app.AuditManifest());
        if (!status) {
            LOG_E(TAG, "package audit failed: %s", status.message.c_str());
        } else {
            LOG_I(TAG, "package dependency closure verified without source access");
        }
        return status ? 0 : 1;
    }

    const bool hasMode = app.MigrateRequested() || app.CookAllRequested() || !app.CookIds().empty() || !app.ExportScenePath().empty();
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

    if (app.MigrateRequested()) {
        if (const auto report = AssetDataBase::Get()->MigrateLegacyIdentity(); !report.Complete()) {
            if (!report.errors.empty()) {
                LOG_E(TAG, "identity migration scan failed at '%s': %s", report.errors.front().path.GetStr().c_str(),
                      report.errors.front().code.message().c_str());
            } else {
                LOG_E(TAG, "identity migration skipped %zu blocked directories", report.blockedDirs.size());
            }
            return 1;
        }
        LOG_I(TAG, "legacy identity migration complete");
        return 0;
    }

    if (app.CookAllRequested()) {
        return RunBatchCook(app, false);
    }

    if (!app.CookIds().empty()) {
        return RunBatchCook(app, true);
    }

    PrintUsage(stderr);
    return 1;
}
