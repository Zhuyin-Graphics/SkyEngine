//
// Cook orchestration split out of EditorAssetCatalog (see AssetCookService.h).
//

#include <editor/core/asset/AssetCookService.h>

#include <editor/core/asset/EditorAssetCatalog.h>
#include <editor/core/document/SceneDocumentBackendRegistry.h>

#include <framework/asset/AssetBuilderManager.h>
#include <framework/asset/AssetDataBase.h>
#include <framework/asset/AssetExecutor.h>
#include <framework/asset/AssetManager.h>
#include <framework/asset/CookConfig.h>
#include <framework/asset/CookEngine.h>

#include <algorithm>
#include <map>
#include <string>
#include <unordered_map>
#include <vector>

namespace sky::editor {

    namespace {
        void NotifySourceAndChildren(EditorAssetCatalog                                *catalog,
                                     sky::AssetDataBase                                *db,
                                     const Uuid                                        &srcId,
                                     const std::string                                 &target,
                                     bool                                               ok,
                                     const std::string                                 &error,
                                     uint64_t                                           sessionId,
                                     const std::unordered_map<Uuid, std::vector<Uuid>> &childMap)
        {
            catalog->OnBuildFinished(srcId, target, ok, error, sessionId);
            if (const auto it = childMap.find(srcId); it != childMap.end()) {
                for (const auto &childId : it->second) {
                    sky::GeneratedAssetRecord rec;
                    if (db != nullptr && db->GetGenerated(childId, rec) && !rec.active) {
                        catalog->ResetCookState(childId);
                        continue;
                    }
                    catalog->OnBuildFinished(childId, target, ok, error, sessionId);
                }
            }
        }

        void LaunchTargetSession(sky::AssetDataBase                         &db,
                                 sky::AssetBuilderManager                   &builders,
                                 sky::AssetManager                          &assets,
                                 const std::string                          &target,
                                 const std::vector<Uuid>                    &sources,
                                 bool                                        reconcileOrphans,
                                 bool                                        pruneDdc,
                                 uint64_t                                    sessionId,
                                 std::unordered_map<Uuid, std::vector<Uuid>> childMap = {})
        {
            struct BufferedResult {
                bool        ok = false;
                std::string error;
            };
            struct SessionBuffer {
                std::mutex                               mutex;
                std::unordered_map<Uuid, BufferedResult> results;
            };
            auto buffer = std::make_shared<SessionBuffer>();

            sky::CookSessionOptions opts;
            opts.target           = target;
            opts.reconcileOrphans = reconcileOrphans;
            opts.pruneDdc         = pruneDdc;
            opts.emitEvents       = true;
            opts.useSourceFilter  = !reconcileOrphans;
            opts.sessionId        = sessionId;
            if (!reconcileOrphans) {
                opts.sourceFilter = sources;
            }
            // Buffer per-source outcomes during Phase B/C waves; settle UI Ready state only after Phase D commits catalog.bin.
            opts.onSourceFinished = [buffer](const Uuid &srcId, const std::string &, bool ok, bool /*ddcHit*/, const std::string &err) {
                std::lock_guard<std::mutex> lock(buffer->mutex);
                buffer->results[srcId] = {ok, err};
            };
            auto                sessionSources = sources;
            sky::AssetDataBase *dbPtr          = &db;
            sky::CookEngine(db, builders, assets, builders.GetAssetDdc())
                .RunAsync(std::move(opts),
                          [buffer, dbPtr, sessionSources = std::move(sessionSources), childMap = std::move(childMap), target, sessionId](
                              const sky::CookSessionReport &report) {
                              auto       *catalog       = EditorAssetCatalog::Get();
                              const auto  fallbackError = !report.errors.empty() ? report.errors.front()
                                                          : (report.hasCycle ? std::string("Cyclic build dependency graph detected")
                                                                             : std::string("Cook session failed"));
                              const bool  catalogOk     = report.catalogCommitted;
                              const auto  catalogErr    = !report.catalogError.empty() ? report.catalogError : fallbackError;
                              std::unordered_map<Uuid, BufferedResult> settled;
                              {
                                  std::lock_guard<std::mutex> lock(buffer->mutex);
                                  settled.swap(buffer->results);
                              }
                              std::unordered_set<Uuid> notified;
                              for (const auto &[srcId, res] : settled) {
                                  const bool        ok  = res.ok && catalogOk;
                                  const std::string err = ok ? std::string{} : (!res.ok ? res.error : catalogErr);
                                  NotifySourceAndChildren(catalog, dbPtr, srcId, target, ok, err, sessionId, childMap);
                                  notified.insert(srcId);
                              }
                              for (const auto &srcId : sessionSources) {
                                  if (!notified.contains(srcId)) {
                                      const std::string err = !catalogOk ? catalogErr : fallbackError;
                                      NotifySourceAndChildren(catalog, dbPtr, srcId, target, false, err, sessionId, childMap);
                                  }
                              }
                          });
        }
    } // namespace

    void AssetCookService::RequestCook(const Uuid &uuid)
    {
        std::lock_guard<std::mutex> lock(mutex);
        pending.insert(uuid);
    }

    void AssetCookService::RequestCookAll()
    {
        std::lock_guard<std::mutex> lock(mutex);
        cookAllPending = true;
    }

    void AssetCookService::Drain()
    {
        std::unordered_set<Uuid> batch;
        bool                     all = false;
        {
            std::lock_guard<std::mutex> lock(mutex);
            batch.swap(pending);
            all            = cookAllPending;
            cookAllPending = false;
        }

        if (all) {
            CookAll();
            return;
        }
        if (!batch.empty()) {
            CookBatch(batch);
        }
    }

    void AssetCookService::Shutdown()
    {
        {
            std::lock_guard<std::mutex> lock(mutex);
            pending.clear();
            cookAllPending = false;
        }
        if (auto *executor = sky::AssetExecutor::Get(); executor != nullptr) {
            executor->WaitForAll();
        }
    }

    void AssetCookService::CookBatch(const std::unordered_set<Uuid> &batch)
    {
        auto *db       = sky::AssetDataBase::Get();
        auto *builders = sky::AssetBuilderManager::Get();
        auto *assets   = sky::AssetManager::Get();
        if (db == nullptr || builders == nullptr || assets == nullptr) {
            return;
        }

        auto       *catalog = EditorAssetCatalog::Get();
        const auto  cookCfg = builders->GetCookConfig();
        std::map<std::string, std::vector<Uuid>>    byTarget;
        std::unordered_map<Uuid, std::vector<Uuid>> requestedChildren;

        for (const auto &uuid : batch) {
            Uuid owner;
            if (!db->GetOwner(uuid, owner)) {
                continue;
            }
            const auto source = db->FindAsset(owner);
            if (!source) {
                continue;
            }
            const auto targets = cookCfg.GetTargets(db->GetCookJson(owner), cookCfg.GetActivePlatform());

            if (SceneDocumentBackendRegistry::Get()->Has(source->ext) && !builders->HasBuilder(source->ext)) {
                const uint64_t failSession = catalog->AllocateCookSessionId();
                if (targets.empty()) {
                    catalog->OnBuildFinished(uuid, {}, false, "Scene source has no registered AssetBuilder", failSession);
                }
                for (const auto &target : targets) {
                    catalog->OnBuildFinished(uuid, target, false, "Scene source has no registered AssetBuilder", failSession);
                }
                continue;
            }

            if (uuid != owner) {
                auto &children = requestedChildren[owner];
                if (std::find(children.begin(), children.end(), uuid) == children.end()) {
                    children.push_back(uuid);
                }
            }
            for (const auto &target : targets) {
                auto &list = byTarget[target];
                if (std::find(list.begin(), list.end(), owner) == list.end()) {
                    list.push_back(owner);
                }
            }
        }

        for (const auto &[target, sources] : byTarget) {
            const uint64_t sessionId = catalog->AllocateCookSessionId();
            for (const auto &owner : sources) {
                catalog->BeginCook(owner, {target}, sessionId);
                if (const auto chIt = requestedChildren.find(owner); chIt != requestedChildren.end()) {
                    for (const auto &childId : chIt->second) {
                        catalog->BeginCook(childId, {target}, sessionId);
                    }
                }
            }
            LaunchTargetSession(*db, *builders, *assets, target, sources, false, false, sessionId, requestedChildren);
        }
    }

    void AssetCookService::CookAll()
    {
        auto *db       = sky::AssetDataBase::Get();
        auto *builders = sky::AssetBuilderManager::Get();
        auto *assets   = sky::AssetManager::Get();
        if (db == nullptr || builders == nullptr || assets == nullptr) {
            return;
        }

        auto                                     *catalog              = EditorAssetCatalog::Get();
        const auto                                cookCfg              = builders->GetCookConfig();
        std::map<std::string, std::vector<Uuid>>  byTarget;
        size_t                                    totalDbSources       = 0;
        bool                                      hasNonBuilderSources = false;

        db->ForEachSource([&](const sky::AssetSourcePtr &source) {
            if (!source) {
                return;
            }
            ++totalDbSources;
            const auto targets = cookCfg.GetTargets(db->GetCookJson(source->uuid), cookCfg.GetActivePlatform());
            if (!builders->HasBuilder(source->ext)) {
                hasNonBuilderSources = true;
                if (SceneDocumentBackendRegistry::Get()->Has(source->ext)) {
                    const uint64_t failSession = catalog->AllocateCookSessionId();
                    if (targets.empty()) {
                        catalog->OnBuildFinished(source->uuid, {}, false, "Scene source has no registered AssetBuilder", failSession);
                    }
                    for (const auto &target : targets) {
                        catalog->OnBuildFinished(source->uuid, target, false, "Scene source has no registered AssetBuilder", failSession);
                    }
                }
                return;
            }
            for (const auto &target : targets) {
                byTarget[target].push_back(source->uuid);
            }
        });

        for (const auto &[target, sources] : byTarget) {
            const bool     fullTarget = !hasNonBuilderSources && sources.size() == totalDbSources;
            const uint64_t sessionId  = catalog->AllocateCookSessionId();
            for (const auto &srcId : sources) {
                catalog->BeginCook(srcId, {target}, sessionId);
            }
            LaunchTargetSession(*db, *builders, *assets, target, sources, fullTarget, true, sessionId);
        }
    }

} // namespace sky::editor
