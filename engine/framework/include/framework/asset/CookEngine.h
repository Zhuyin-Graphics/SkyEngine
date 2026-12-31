//
// Unified C++ CookEngine shared by AssetTool CLI and SandboxEditor AssetCookService.
// Executes single-read SourceSnapshot capture, Build DAG topological waves,
// SKY_COOK_V3 AssetDdc lookup/store, and clean Intermediate/cooked/<target>/ materialization.
//

#pragma once

#include <core/file/FileSystem.h>
#include <core/util/Uuid.h>
#include <framework/asset/AssetCommon.h>

#include <cstdint>
#include <functional>
#include <string>
#include <unordered_map>
#include <vector>

namespace sky {

    class AssetDataBase;
    class AssetBuilderManager;
    class AssetManager;
    class AssetDdc;

    struct CookSessionOptions {
        std::string       target;                   // concrete target name (empty => active platform target)
        std::vector<Uuid> sourceFilter;             // subset source list (honor even when empty if useSourceFilter is true)
        bool              useSourceFilter  = false; // explicitly treat session as filtered subset even when sourceFilter is empty
        std::string       sourcePrefix;             // optional logical path prefix filter (subset cook)
        FileSystemPtr     outputFs;                 // optional override for tests; null => Intermediate/cooked/<target>/
        bool              forceRecook      = false;
        bool              reconcileOrphans = true;  // remove unreferenced .bin files on full zero-failure cook
        bool              pruneDdc         = true;
        bool              emitEvents       = true;  // post IAssetEvent::OnAssetBuildFinished to ThreadRole::Main
        uint64_t          sessionId        = 0;     // optional monotonic caller session token stamped on build events

        // Invoked per source upon completion (may run on a cook worker thread).
        std::function<void(const Uuid &sourceUuid, const std::string &target, bool ok, bool ddcHit, const std::string &error)> onSourceFinished;
        // Optional hook invoked after a fresh build or DDC hit with the captured request (e.g. --mesh-statistics).
        std::function<void(const AssetBuildRequest &request, bool ddcHit)> onRequestReady;
    };

    struct CookSessionReport {
        std::string                           target;
        uint32_t                              totalSources         = 0;
        uint32_t                              builtCount           = 0;
        uint32_t                              ddcHitCount          = 0;
        uint32_t                              failedCount          = 0;
        uint32_t                              materializedProducts = 0;
        uint32_t                              removedOrphans       = 0;
        uint64_t                              snapshotDiskReads    = 0;
        bool                                  hasCycle             = false;
        bool                                  catalogCommitted     = false;
        std::string                           catalogError;
        std::vector<Uuid>                                 cycleNodes;
        std::vector<std::string>                          errors;
        std::unordered_map<Uuid, std::string>             cookKeys;
        std::unordered_map<Uuid, AssetBuildRetCode>       sourceResults;
        std::unordered_map<Uuid, std::string>             sourceErrors;

        bool Succeeded() const
        {
            return !hasCycle && failedCount == 0 && errors.empty();
        }
    };

    class CookEngine {
    public:
        CookEngine(AssetDataBase &db, AssetBuilderManager &builders, AssetManager &assets, AssetDdc &ddc);

        // Execute a cook session synchronously (used by AssetTool CLI and unit tests).
        CookSessionReport Run(const CookSessionOptions &options);

        // Execute a cook session asynchronously on AssetExecutor::cookPool (used by Editor AssetCookService).
        void RunAsync(CookSessionOptions options, std::function<void(CookSessionReport)> onDone = {});

    private:
        AssetDataBase       &db;
        AssetBuilderManager &builders;
        AssetManager        &assets;
        AssetDdc            &ddc;
    };

} // namespace sky
