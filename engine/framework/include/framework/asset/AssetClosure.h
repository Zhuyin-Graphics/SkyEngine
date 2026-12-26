//
// Explicit transitive asset closure loading with caller-owned strong pins and per-node diagnostics.
//

#pragma once

#include <atomic>
#include <core/util/Macros.h>
#include <framework/asset/Asset.h>
#include <future>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

namespace sky {

    struct AssetClosureFailure {
        Uuid           uuid;
        AssetLoadError error = AssetLoadError::None;
        std::string    message;
    };

    struct AssetClosureResult {
        AssetPtr                           root;
        std::unordered_map<Uuid, AssetPtr> assets;
        std::vector<AssetClosureFailure>   failures;
        bool                               hasCycle = false;

        bool Succeeded() const
        {
            return root && root->IsLoaded() && failures.empty() && !hasCycle;
        }

        AssetPtr Find(const Uuid &id) const
        {
            const auto found = assets.find(id);
            return found != assets.end() ? found->second : nullptr;
        }

        template <typename T>
        std::shared_ptr<Asset<T>> Find(const Uuid &id) const
        {
            const auto found = Find(id);
            return found && found->GetType() == Name(std::string(AssetTraits<T>::ASSET_TYPE).c_str())
                       ? std::static_pointer_cast<Asset<T>>(found)
                       : nullptr;
        }
    };

    class AssetClosureRequest {
    public:
        bool IsResolved() const
        {
            return resolved.load(std::memory_order_acquire);
        }

        void Wait() const
        {
            if (waitHandle.valid()) {
                waitHandle.wait();
            }
        }

        const std::shared_future<void> &GetWaitHandle() const
        {
            return waitHandle;
        }

        void Cancel() noexcept
        {
            cancelled.store(true, std::memory_order_release);
        }

        bool IsCancelled() const noexcept
        {
            return cancelled.load(std::memory_order_acquire);
        }

        const AssetClosureResult &GetResult() const
        {
            SKY_ASSERT(IsResolved());
            return result;
        }

    private:
        friend class AssetManager;
        AssetClosureResult       result;
        std::shared_future<void> waitHandle;
        std::atomic<bool>        resolved{false};
        std::atomic<bool>        cancelled{false};
    };

} // namespace sky
