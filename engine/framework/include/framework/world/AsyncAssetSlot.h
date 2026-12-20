#pragma once

#include <framework/asset/AssetRef.h>
#include <core/util/Uuid.h>
#include <framework/asset/AssetManager.h>
#include <framework/world/Component.h>

#include <memory>
#include <string>

namespace sky {

    // Reusable non-blocking asset loading slot for components implementing PrepareForWorld / PollWorldPreparation.
    template <typename AssetT>
    class AsyncAssetSlot {
    public:
        using Ptr = std::shared_ptr<Asset<AssetT>>;

        void SetLoadPolicy(AssetLoadPolicy policy)
        {
            loadPolicy = policy;
        }
        AssetLoadPolicy GetLoadPolicy() const
        {
            return loadPolicy;
        }

        ComponentPreparation Prepare(const Uuid &id, std::string &error)
        {
            error.clear();
            if (!id) {
                Reset();
                return ComponentPreparation::Ready;
            }
            Request(id);
            return Poll(id, error);
        }

        ComponentPreparation Prepare(const AssetRef<AssetT> &ref, std::string &error)
        {
            return Prepare(ref.GetId(), error);
        }

        ComponentPreparation Poll(const Uuid &id, std::string &error)
        {
            error.clear();
            if (!id) {
                return ComponentPreparation::Ready;
            }
            if (requestedId != id) {
                error = "Asset request mismatch: " + id.ToString();
                return ComponentPreparation::Failed;
            }
            Advance();
            if (failed) {
                error = lastErrorMessage;
                return ComponentPreparation::Failed;
            }
            if (pendingRequest) {
                return ComponentPreparation::Preparing;
            }
            if (!asset) {
                error = "Asset could not be requested: " + id.ToString();
                return ComponentPreparation::Failed;
            }
            return asset->IsLoaded() ? ComponentPreparation::Ready : ComponentPreparation::Preparing;
        }

        ComponentPreparation Poll(const AssetRef<AssetT> &ref, std::string &error)
        {
            return Poll(ref.GetId(), error);
        }

        void Request(const Uuid &id)
        {
            if (!id) {
                Reset();
                return;
            }
            if (requestedId == id && (asset || pendingRequest || failed)) {
                return;
            }
            Reset();
            requestedId = id;
            if (const auto cached = AssetManager::Get()->FindAsset<AssetT>(id); cached && cached->IsLoaded()) {
                asset = cached;
                return;
            }
            pendingRequest = AssetManager::Get()->LoadAssetAsync(id, loadPolicy);
        }

        void Request(const AssetRef<AssetT> &ref)
        {
            Request(ref.GetId());
        }

        // Invokes onLoaded once when the requested asset reaches LOADED; preserves error state on failure.
        template <typename Fn>
        bool ConsumeIfReady(Fn &&onLoaded, std::string *outError = nullptr)
        {
            if (applied || !requestedId) {
                return false;
            }
            Advance();
            if (failed) {
                if (outError != nullptr) {
                    *outError = lastErrorMessage;
                }
                return false;
            }
            if (!asset || !asset->IsLoaded()) {
                return false;
            }
            onLoaded(asset);
            applied = true;
            return true;
        }

        bool HasPending() const
        {
            return !applied && !failed && (pendingRequest != nullptr || asset != nullptr);
        }

        bool HasFailed() const
        {
            return failed;
        }

        AssetLoadError GetLastError() const
        {
            return lastError;
        }

        const std::string &GetLastErrorMessage() const
        {
            return lastErrorMessage;
        }

        void InvalidateApplied()
        {
            applied = false;
        }

        void Reset()
        {
            pendingRequest.reset();
            asset.reset();
            requestedId = {};
            applied     = false;
            failed      = false;
            lastError   = AssetLoadError::None;
            lastErrorMessage.clear();
        }

    private:
        void Advance()
        {
            if (failed) {
                return;
            }
            if (pendingRequest && pendingRequest->IsResolved()) {
                const auto resolved = pendingRequest->GetAsset();
                const auto reqErr   = pendingRequest->GetError();
                pendingRequest.reset();
                if (!resolved) {
                    failed    = true;
                    lastError = reqErr != AssetLoadError::None ? reqErr : AssetLoadError::MissingProduct;
                    lastErrorMessage =
                        "Asset failed to resolve (" + std::string(AssetLoadErrorToString(lastError)) + "): " + requestedId.ToString();
                    return;
                }
                if (resolved->GetType() != Name(std::string(AssetTraits<AssetT>::ASSET_TYPE).c_str())) {
                    failed           = true;
                    lastError        = AssetLoadError::TypeMismatch;
                    lastErrorMessage = "Asset type mismatch for " + requestedId.ToString();
                    return;
                }
                asset = std::static_pointer_cast<Asset<AssetT>>(resolved);
            }
            if (asset && asset->GetStatus() == AssetBase::Status::FAILED) {
                failed    = true;
                lastError = asset->GetLoadError() != AssetLoadError::None ? asset->GetLoadError() : AssetLoadError::DecodeFailed;
                lastErrorMessage =
                    "Asset failed to load (" + std::string(AssetLoadErrorToString(lastError)) + "): " + requestedId.ToString();
            }
        }

        AssetLoadPolicy                   loadPolicy = AssetLoadPolicy::ProductsOnly;
        Uuid                              requestedId;
        std::shared_ptr<AssetLoadRequest> pendingRequest;
        Ptr                               asset;
        bool                              applied   = false;
        bool                              failed    = false;
        AssetLoadError                    lastError = AssetLoadError::None;
        std::string                       lastErrorMessage;
    };

} // namespace sky
