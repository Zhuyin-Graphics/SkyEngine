#include <framework/asset/AssetClosure.h>

#include <framework/asset/AssetManager.h>

#include <functional>
#include <mutex>
#include <unordered_set>

namespace sky {

    namespace {
        void AppendUniqueFailure(std::vector<AssetClosureFailure> &failures, const Uuid &id, AssetLoadError error)
        {
            for (const auto &existing : failures) {
                if (existing.uuid == id && existing.error == error) {
                    return;
                }
            }
            failures.push_back({id, error, AssetLoadErrorToString(error)});
        }
    } // namespace

    AssetClosureResult AssetManager::LoadAssetClosure(const Uuid &rootUuid, AssetLoadPolicy policy)
    {
        AssetClosureResult result;
        if (!rootUuid) {
            AppendUniqueFailure(result.failures, rootUuid, AssetLoadError::InvalidUuid);
            return result;
        }

        std::unordered_set<Uuid>                 activeStack;
        std::unordered_set<Uuid>                 completed;
        std::unordered_map<Uuid, AssetLoadError> prefetchErrors;

        const auto recordFailure = [&](const Uuid &id, AssetLoadError error) { AppendUniqueFailure(result.failures, id, error); };

        std::function<void(const Uuid &)> visit = [&](const Uuid &id) {
            if (!id) {
                recordFailure(id, AssetLoadError::InvalidUuid);
                return;
            }
            if (activeStack.contains(id)) {
                result.hasCycle = true;
                recordFailure(id, AssetLoadError::DependencyCycle);
                return;
            }
            if (completed.contains(id)) {
                return;
            }

            activeStack.insert(id);

            AssetPtr       asset;
            AssetLoadError loadError = AssetLoadError::None;
            if (const auto existing = result.assets.find(id); existing != result.assets.end()) {
                asset = existing->second;
            } else if (const auto failed = prefetchErrors.find(id); failed != prefetchErrors.end()) {
                loadError = failed->second;
            } else {
                asset = LoadAsset(id, policy, &loadError);
                if (asset) {
                    result.assets.emplace(id, asset);
                }
            }
            if (id == rootUuid) {
                result.root = asset;
            }

            if (!asset) {
                const auto err = loadError != AssetLoadError::None ? loadError : AssetLoadError::MissingProduct;
                recordFailure(id, err);
                activeStack.erase(id);
                completed.insert(id);
                return;
            }

            asset->BlockUntilLoaded();
            if (!asset->IsLoaded()) {
                const auto err = asset->GetLoadError() != AssetLoadError::None ? asset->GetLoadError() : AssetLoadError::DecodeFailed;
                recordFailure(id, err);
                activeStack.erase(id);
                completed.insert(id);
                return;
            }

            const auto deps = asset->GetDependencies();
            // Kick off sibling loads concurrently before awaiting them in DFS order.
            for (const auto &dep : deps) {
                if (!dep || activeStack.contains(dep) || completed.contains(dep) || result.assets.contains(dep) || prefetchErrors.contains(dep)) {
                    continue;
                }
                AssetLoadError depError = AssetLoadError::None;
                if (auto depAsset = LoadAsset(dep, policy, &depError); depAsset) {
                    result.assets.emplace(dep, std::move(depAsset));
                } else {
                    prefetchErrors.emplace(dep, depError != AssetLoadError::None ? depError : AssetLoadError::MissingProduct);
                }
            }
            for (const auto &dep : deps) {
                visit(dep);
            }

            activeStack.erase(id);
            completed.insert(id);
        };

        visit(rootUuid);
        return result;
    }

    namespace {

        class AsyncClosureState final : public std::enable_shared_from_this<AsyncClosureState> {
        public:
            using PublishFn = std::function<void(AssetClosureResult)>;

            AsyncClosureState(AssetManager                        *mgr,
                              std::shared_ptr<AssetClosureRequest> req,
                              const Uuid                          &root,
                              AssetLoadPolicy                      pol,
                              PublishFn                            publish)
                : manager(mgr), request(std::move(req)), rootUuid(root), policy(pol), publishFn(std::move(publish))
            {
            }

            std::shared_future<void> GetFuture()
            {
                return promise.get_future().share();
            }

            void Start()
            {
                if (!rootUuid) {
                    RecordFailureLocked(rootUuid, AssetLoadError::InvalidUuid);
                    Finalize();
                    return;
                }
                {
                    std::lock_guard<std::mutex> lock(mutex);
                    dispatched.insert(rootUuid);
                    pendingNodes = 1;
                }
                DispatchNode(rootUuid);
            }

        private:
            void RecordFailureLocked(const Uuid &id, AssetLoadError error)
            {
                AppendUniqueFailure(failures, id, error);
            }

            void CompleteNodeFailure(const Uuid &id, AssetLoadError error)
            {
                bool shouldFinalize = false;
                {
                    std::lock_guard<std::mutex> lock(mutex);
                    RecordFailureLocked(id, error);
                    if (--pendingNodes == 0 && !finished) {
                        finished       = true;
                        shouldFinalize = true;
                    }
                }
                if (shouldFinalize) {
                    Finalize();
                }
            }

            void DispatchNode(const Uuid &id)
            {
                if (request->IsCancelled()) {
                    CompleteNodeFailure(id, AssetLoadError::Cancelled);
                    return;
                }

                auto self = shared_from_this();
                (void)manager->LoadAssetAsync(id, policy, [self = std::move(self), id](AssetPtr asset, AssetLoadError loadError) {
                    self->OnAssetResolved(id, std::move(asset), loadError);
                });
            }

            void OnAssetResolved(const Uuid &id, AssetPtr asset, AssetLoadError loadError)
            {
                if (request->IsCancelled()) {
                    CompleteNodeFailure(id, AssetLoadError::Cancelled);
                    return;
                }

                if (!asset) {
                    CompleteNodeFailure(id, loadError != AssetLoadError::None ? loadError : AssetLoadError::MissingProduct);
                    return;
                }

                {
                    std::lock_guard<std::mutex> lock(mutex);
                    loadedAssets.emplace(id, asset);
                    if (id == rootUuid) {
                        rootAsset = asset;
                    }
                }

                auto self = shared_from_this();
                asset->AddCompletionCallback([self = std::move(self), id, asset]() { self->OnAssetCompleted(id, asset); });
            }

            void OnAssetCompleted(const Uuid &id, const AssetPtr &asset)
            {
                std::vector<Uuid> toDispatch;
                bool              shouldFinalize = false;
                {
                    std::lock_guard<std::mutex> lock(mutex);
                    if (request->IsCancelled()) {
                        RecordFailureLocked(id, AssetLoadError::Cancelled);
                    } else if (!asset->IsLoaded()) {
                        const auto err = asset->GetLoadError() != AssetLoadError::None ? asset->GetLoadError() : AssetLoadError::DecodeFailed;
                        RecordFailureLocked(id, err);
                    } else {
                        const auto deps      = asset->GetDependencies();
                        auto      &nodeEdges = edges[id];
                        nodeEdges.assign(deps.begin(), deps.end());
                        for (const auto &dep : deps) {
                            if (!dep) {
                                RecordFailureLocked(dep, AssetLoadError::InvalidUuid);
                                continue;
                            }
                            if (dispatched.insert(dep).second) {
                                ++pendingNodes;
                                toDispatch.push_back(dep);
                            }
                        }
                    }
                    if (--pendingNodes == 0 && !finished) {
                        finished       = true;
                        shouldFinalize = true;
                    }
                }

                for (const auto &dep : toDispatch) {
                    DispatchNode(dep);
                }
                if (shouldFinalize) {
                    Finalize();
                }
            }

            void Finalize()
            {
                AssetClosureResult result;
                {
                    std::lock_guard<std::mutex> lock(mutex);
                    result.root     = std::move(rootAsset);
                    result.assets   = std::move(loadedAssets);
                    result.failures = std::move(failures);

                    std::unordered_set<Uuid> activeStack;
                    std::unordered_set<Uuid> visited;
                    std::function<void(const Uuid &)> dfs = [&](const Uuid &id) {
                        if (!id) {
                            return;
                        }
                        if (activeStack.contains(id)) {
                            result.hasCycle = true;
                            AppendUniqueFailure(result.failures, id, AssetLoadError::DependencyCycle);
                            return;
                        }
                        if (visited.contains(id)) {
                            return;
                        }
                        activeStack.insert(id);
                        if (const auto it = edges.find(id); it != edges.end()) {
                            for (const auto &dep : it->second) {
                                dfs(dep);
                            }
                        }
                        activeStack.erase(id);
                        visited.insert(id);
                    };
                    if (rootUuid && edges.contains(rootUuid)) {
                        dfs(rootUuid);
                    }
                }

                publishFn(std::move(result));
                promise.set_value();
            }

            AssetManager                        *manager = nullptr;
            std::shared_ptr<AssetClosureRequest> request;
            Uuid                                 rootUuid;
            AssetLoadPolicy                      policy = AssetLoadPolicy::ProductsOnly;
            PublishFn                            publishFn;
            std::promise<void>                   promise;

            std::mutex                                  mutex;
            AssetPtr                                    rootAsset;
            std::unordered_set<Uuid>                    dispatched;
            std::unordered_map<Uuid, AssetPtr>          loadedAssets;
            std::unordered_map<Uuid, std::vector<Uuid>> edges;
            std::vector<AssetClosureFailure>            failures;
            size_t                                      pendingNodes = 0;
            bool                                        finished     = false;
        };

    } // namespace

    std::shared_ptr<AssetClosureRequest> AssetManager::LoadAssetClosureAsync(const Uuid &rootUuid, AssetLoadPolicy policy)
    {
        auto request = std::make_shared<AssetClosureRequest>();
        auto state   = std::make_shared<AsyncClosureState>(this, request, rootUuid, policy, [request](AssetClosureResult res) {
            request->result = std::move(res);
            request->resolved.store(true, std::memory_order_release);
        });
        request->waitHandle = state->GetFuture();
        state->Start();
        return request;
    }

} // namespace sky
