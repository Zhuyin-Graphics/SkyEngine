//
// Lod group component: framework component-layer view over an aurora lod group
// asset (mirrors the legacy LodGroup reference on StaticMeshComponent).
//

#pragma once

#include <aurora/adaptor/assets/LodGroupAsset.h>
#include <aurora/adaptor/components/AuroraComponentData.h>
#include <aurora/adaptor/renderer/SceneComponentEvent.h>
#include <framework/asset/AssetManager.h>
#include <framework/world/AsyncAssetSlot.h>

#include <memory>
#include <string>
#include <string_view>

namespace sky::aurora {

    class LodGroupComponent : public SceneComponentAdaptor<LodGroupComponentData> {
    public:
        LodGroupComponent()           = default;
        ~LodGroupComponent() override = default;

        COMPONENT_RUNTIME_INFO(LodGroupComponent)

        static void Reflect(SerializationContext *context);

        ComponentTickFlags GetTickFlags() const override
        {
            return ComponentTickFlags::Tick;
        }

        void SetLoadPolicy(AssetLoadPolicy policy)
        {
            if (lodGroupSlot.GetLoadPolicy() != policy) {
                lodGroupSlot.SetLoadPolicy(policy);
                if (!lodGroupSlot.GetLoaded()) {
                    lodGroupSlot.Reset();
                }
                syncFailed    = false;
                syncLoadError = AssetLoadError::None;
                syncBoundGen  = 0;
            }
        }
        AssetLoadPolicy GetLoadPolicy() const
        {
            return lodGroupSlot.GetLoadPolicy();
        }

        void SetLodGroupUuid(const Uuid &uuid)
        {
            data.lodGroup = TaggedAssetRef<"AuroraLodGroup">(uuid);
            OnDataChanged("lodGroup");
        }
        const Uuid &GetLodGroupUuid() const
        {
            return data.lodGroup.GetId();
        }

        ComponentPreparation PrepareForWorld(World &, std::string &error) override
        {
            return PollLodGroupAsync(&error);
        }
        ComponentPreparation PollWorldPreparation(std::string &error) override
        {
            return PollLodGroupAsync(&error);
        }
        void CancelPreparation() override
        {
            lodGroupSlot.Reset();
            retainedAsset.reset();
            retainedId    = {};
            syncFailed    = false;
            syncLoadError = AssetLoadError::None;
            syncBoundGen  = 0;
        }
        void Tick(float) override
        {
            PollLodGroupAsync();
            const Uuid currentInstanceId = retainedAsset ? retainedAsset->GetInstanceId() : Uuid{};
            const bool currentFailed     = syncFailed || lodGroupSlot.HasFailed();
            if (currentInstanceId != notifiedInstanceId || currentFailed != notifiedFailed) {
                notifiedInstanceId = currentInstanceId;
                notifiedFailed     = currentFailed;
                SceneComponentAdaptor<LodGroupComponentData>::OnDataChanged("lodGroup");
            }
        }

        void OnDataChanged(std::string_view fieldName = {}) override
        {
            if (fieldName.empty() || fieldName == "lodGroup") {
                PollLodGroupAsync();
                RecordNotifiedState();
            }
            SceneComponentAdaptor<LodGroupComponentData>::OnDataChanged(fieldName);
        }
        void OnAttachToWorld() override
        {
            PollLodGroupAsync();
            RecordNotifiedState();
            SceneComponentAdaptor<LodGroupComponentData>::OnAttachToWorld();
        }
        void OnSerialized() override
        {
            PollLodGroupAsync();
            RecordNotifiedState();
            SceneComponentAdaptor<LodGroupComponentData>::OnSerialized();
        }

        void SetCastShadow(bool value)
        {
            data.castShadow = value;
            OnDataChanged("castShadow");
        }
        bool GetCastShadow() const
        {
            return data.castShadow;
        }

        void SetReceiveShadow(bool value)
        {
            data.receiveShadow = value;
            OnDataChanged("receiveShadow");
        }
        bool GetReceiveShadow() const
        {
            return data.receiveShadow;
        }

        // Non-blocking polling accessors for render-bridge evaluation; never invoke SyncLodGroupBlocking() or BlockUntilLoaded().
        ComponentPreparation PollLodGroupNonBlocking(std::string *outError = nullptr) const
        {
            return PollLodGroupAsync(outError);
        }
        const Asset<sky::aurora::LodGroup> *TryGetLodGroupAssetNonBlocking() const
        {
            PollLodGroupAsync();
            return (retainedAsset && retainedAsset->IsLoaded()) ? retainedAsset.get() : nullptr;
        }
        AssetLoadError GetLodGroupLoadErrorNonBlocking() const
        {
            PollLodGroupAsync();
            return syncFailed ? syncLoadError : lodGroupSlot.GetLastError();
        }

        // Direct synchronous accessors ensure ready/error state immediately while keeping PrepareForWorld non-blocking.
        Asset<sky::aurora::LodGroup> *GetLodGroupAsset() const
        {
            SyncLodGroupBlocking();
            return retainedAsset.get();
        }
        bool IsLodGroupLoaded() const
        {
            SyncLodGroupBlocking();
            return retainedAsset && retainedAsset->IsLoaded();
        }
        bool HasLodGroupFailed() const
        {
            SyncLodGroupBlocking();
            return syncFailed || lodGroupSlot.HasFailed();
        }
        AssetLoadError GetLodGroupLoadError() const
        {
            SyncLodGroupBlocking();
            return syncFailed ? syncLoadError : lodGroupSlot.GetLastError();
        }
        bool IsLodGroupReloadPending() const
        {
            PollLodGroupAsync();
            return static_cast<bool>(data.lodGroup) && !syncFailed && !lodGroupSlot.HasFailed() && lodGroupSlot.GetLoaded() == nullptr;
        }
        bool NeedsLodGroupEvaluation() const
        {
            if (!data.lodGroup) {
                return static_cast<bool>(retainedId);
            }
            const Uuid id = data.lodGroup.GetId();
            if (retainedId != id) {
                return true;
            }
            const uint64_t currentGen = AssetManager::Get()->GetAssetGeneration(id);
            if (syncFailed) {
                return syncBoundGen != currentGen;
            }
            if (currentGen != lodGroupSlot.GetBoundGeneration()) {
                return true;
            }
            return !lodGroupSlot.HasFailed() && lodGroupSlot.GetLoaded() == nullptr;
        }

    private:
        ComponentPreparation PollLodGroupAsync(std::string *outError = nullptr) const
        {
            if (outError != nullptr) {
                outError->clear();
            }
            if (!data.lodGroup) {
                lodGroupSlot.Reset();
                retainedAsset.reset();
                retainedId    = {};
                syncFailed    = false;
                syncLoadError = AssetLoadError::None;
                syncBoundGen  = 0;
                return ComponentPreparation::Ready;
            }
            const Uuid     id         = data.lodGroup.GetId();
            const uint64_t currentGen = AssetManager::Get()->GetAssetGeneration(id);
            if (retainedId != id) {
                retainedAsset.reset();
                retainedId    = id;
                syncFailed    = false;
                syncLoadError = AssetLoadError::None;
                syncBoundGen  = 0;
            } else if (syncFailed && syncBoundGen != currentGen) {
                syncFailed    = false;
                syncLoadError = AssetLoadError::None;
            }
            if (syncFailed) {
                if (outError != nullptr) {
                    *outError = std::string("LodGroup asset failed to load: ") + AssetLoadErrorToString(syncLoadError);
                }
                return ComponentPreparation::Failed;
            }
            lodGroupSlot.Request(data.lodGroup);
            std::string  localError;
            std::string &errRef = (outError != nullptr) ? *outError : localError;
            const auto   prep   = lodGroupSlot.Poll(data.lodGroup, errRef);
            if (prep == ComponentPreparation::Ready) {
                retainedAsset = lodGroupSlot.GetLoaded();
            } else if (prep == ComponentPreparation::Failed) {
                retainedAsset.reset();
            }
            return prep;
        }

        void SyncLodGroupBlocking() const
        {
            const auto prep = PollLodGroupAsync();
            if (prep != ComponentPreparation::Preparing || !data.lodGroup) {
                return;
            }
            const Uuid     id         = data.lodGroup.GetId();
            const uint64_t currentGen = AssetManager::Get()->GetAssetGeneration(id);
            AssetLoadError err        = AssetLoadError::None;
            const auto     raw        = AssetManager::Get()->LoadAsset(id, lodGroupSlot.GetLoadPolicy(), &err);
            if (raw && raw->GetStatus() == AssetBase::Status::LOADING) {
                raw->BlockUntilLoaded();
            }
            if (!raw) {
                lodGroupSlot.Reset();
                retainedAsset.reset();
                syncFailed    = true;
                syncLoadError = (err != AssetLoadError::None) ? err : AssetLoadError::MissingProduct;
                syncBoundGen  = currentGen;
                return;
            }
            if (raw->GetType() != Name(std::string(AssetTraits<sky::aurora::LodGroup>::ASSET_TYPE).c_str())) {
                lodGroupSlot.Reset();
                retainedAsset.reset();
                syncFailed    = true;
                syncLoadError = AssetLoadError::TypeMismatch;
                syncBoundGen  = currentGen;
                return;
            }
            if (raw->GetStatus() == AssetBase::Status::FAILED || !raw->IsLoaded()) {
                lodGroupSlot.Reset();
                retainedAsset.reset();
                syncFailed    = true;
                syncLoadError = (raw->GetLoadError() != AssetLoadError::None) ? raw->GetLoadError()
                              : (err != AssetLoadError::None)                 ? err
                                                                              : AssetLoadError::DecodeFailed;
                syncBoundGen  = currentGen;
                return;
            }
            lodGroupSlot.Reset();
            lodGroupSlot.Request(data.lodGroup);
            std::string pollErr;
            if (lodGroupSlot.Poll(data.lodGroup, pollErr) == ComponentPreparation::Ready) {
                retainedAsset = lodGroupSlot.GetLoaded();
            }
        }

        void RecordNotifiedState()
        {
            notifiedInstanceId = retainedAsset ? retainedAsset->GetInstanceId() : Uuid{};
            notifiedFailed     = syncFailed || lodGroupSlot.HasFailed();
        }

        mutable AsyncAssetSlot<sky::aurora::LodGroup>         lodGroupSlot;
        mutable std::shared_ptr<Asset<sky::aurora::LodGroup>> retainedAsset;
        mutable Uuid                                          retainedId;
        mutable bool                                          syncFailed    = false;
        mutable AssetLoadError                                syncLoadError = AssetLoadError::None;
        mutable uint64_t                                      syncBoundGen  = 0;
        Uuid                                                  notifiedInstanceId;
        bool                                                  notifiedFailed = false;
    };

} // namespace sky::aurora
