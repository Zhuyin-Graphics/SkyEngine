//
// Lod group component: framework component-layer view over an aurora lod group
// asset (mirrors the legacy LodGroup reference on StaticMeshComponent).
//

#pragma once

#include <aurora/adaptor/assets/LodGroupAsset.h>
#include <aurora/adaptor/components/AuroraComponentData.h>
#include <aurora/adaptor/renderer/SceneComponentEvent.h>
#include <framework/asset/AssetManager.h>

namespace sky::aurora {

    class LodGroupComponent : public SceneComponentAdaptor<LodGroupComponentData> {
    public:
        LodGroupComponent()           = default;
        ~LodGroupComponent() override = default;

        COMPONENT_RUNTIME_INFO(LodGroupComponent)

        static void Reflect(SerializationContext *context);

        void SetLoadPolicy(AssetLoadPolicy policy)
        {
            loadPolicy = policy;
        }
        AssetLoadPolicy GetLoadPolicy() const
        {
            return loadPolicy;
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

        void OnDataChanged(std::string_view fieldName = {}) override
        {
            if (fieldName.empty() || fieldName == "lodGroup") {
                RefreshLodGroupAsset();
            }
            SceneComponentAdaptor<LodGroupComponentData>::OnDataChanged(fieldName);
        }
        void OnAttachToWorld() override
        {
            RefreshLodGroupAsset();
            SceneComponentAdaptor<LodGroupComponentData>::OnAttachToWorld();
        }
        void OnSerialized() override
        {
            RefreshLodGroupAsset();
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

        // Loaded asset payload (null until the async load completes or if unavailable).
        Asset<sky::aurora::LodGroup> *GetLodGroupAsset() const
        {
            return lodGroupAsset.get();
        }
        bool IsLodGroupLoaded() const
        {
            return lodGroupAsset && lodGroupAsset->IsLoaded();
        }
        bool HasLodGroupFailed() const
        {
            return missingLodGroup || (lodGroupAsset && lodGroupAsset->GetStatus() == AssetBase::Status::FAILED);
        }
        AssetLoadError GetLodGroupLoadError() const
        {
            if (lodGroupAsset && lodGroupAsset->GetStatus() == AssetBase::Status::FAILED) {
                return lodGroupAsset->GetLoadError();
            }
            return lastError;
        }

    private:
        void RefreshLodGroupAsset()
        {
            if (!data.lodGroup) {
                lodGroupAsset.reset();
                missingLodGroup = false;
                lastError       = AssetLoadError::None;
                return;
            }
            if (lodGroupAsset && lodGroupAsset->GetUuid() == data.lodGroup.GetId() && lodGroupAsset->GetStatus() != AssetBase::Status::FAILED) {
                return;
            }
            AssetLoadError err = AssetLoadError::None;
            const auto     raw = AssetManager::Get()->LoadAsset(data.lodGroup.GetId(), loadPolicy, &err);
            if (!raw) {
                lodGroupAsset.reset();
                missingLodGroup = true;
                lastError       = err != AssetLoadError::None ? err : AssetLoadError::MissingProduct;
                return;
            }
            if (raw->GetType() != Name(std::string(AssetTraits<sky::aurora::LodGroup>::ASSET_TYPE).c_str())) {
                lodGroupAsset.reset();
                missingLodGroup = true;
                lastError       = AssetLoadError::TypeMismatch;
                return;
            }
            lodGroupAsset   = std::static_pointer_cast<Asset<sky::aurora::LodGroup>>(raw);
            missingLodGroup = false;
            lastError       = AssetLoadError::None;
        }

        AssetLoadPolicy                               loadPolicy      = AssetLoadPolicy::ProductsOnly;
        std::shared_ptr<Asset<sky::aurora::LodGroup>> lodGroupAsset;
        bool                                          missingLodGroup = false;
        AssetLoadError                                lastError       = AssetLoadError::None;
    };

} // namespace sky::aurora
