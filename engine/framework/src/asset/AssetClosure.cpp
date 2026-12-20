#include <framework/asset/AssetClosure.h>

#include <framework/asset/AssetManager.h>

#include <functional>
#include <unordered_set>

namespace sky {

    AssetClosureResult AssetManager::LoadAssetClosure(const Uuid &rootUuid, AssetLoadPolicy policy)
    {
        AssetClosureResult result;
        if (!rootUuid) {
            result.failures.push_back({rootUuid, AssetLoadError::InvalidUuid, AssetLoadErrorToString(AssetLoadError::InvalidUuid)});
            return result;
        }

        std::unordered_set<Uuid>                activeStack;
        std::unordered_set<Uuid>                completed;
        std::unordered_map<Uuid, AssetLoadError> prefetchErrors;

        const auto recordFailure = [&](const Uuid &id, AssetLoadError error) {
            for (const auto &existing : result.failures) {
                if (existing.uuid == id && existing.error == error) {
                    return;
                }
            }
            result.failures.push_back({id, error, AssetLoadErrorToString(error)});
        };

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

    std::shared_ptr<AssetClosureRequest> AssetManager::LoadAssetClosureAsync(const Uuid &rootUuid, AssetLoadPolicy policy)
    {
        auto request = std::make_shared<AssetClosureRequest>();
        // Execute on ioPool so closure waiting never occupies loaderPool workers.
        auto task = AssetExecutor::Get()->SubmitIoTask([this, request, rootUuid, policy]() {
            request->result = LoadAssetClosure(rootUuid, policy);
            request->resolved.store(true, std::memory_order_release);
        });
        request->waitHandle = task.second.share();
        return request;
    }

} // namespace sky
