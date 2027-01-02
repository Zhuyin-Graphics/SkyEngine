//
// Created on 2026/09/22.
//

#pragma once

#include <framework/world/AsyncAssetSlot.h>
#include <framework/world/Component.h>

#include <vegetation/VegetationAsset.h>
#include <vegetation/VegetationComponentData.h>
#include <vegetation/VegetationTypes.h>

namespace sky {
    class SerializationContext;
} // namespace sky

namespace sky::vegetation {

    class VegetationSystem;

    class VegetationComponent : public ComponentAdaptor<VegetationComponentData> {
    public:
        VegetationComponent()           = default;
        ~VegetationComponent() override = default;

        static void Reflect(SerializationContext *context);
        COMPONENT_RUNTIME_INFO(VegetationComponent)

        ComponentPreparation PrepareForWorld(World &world, std::string &error) override;
        ComponentPreparation PollWorldPreparation(std::string &error) override;
        void                 CancelPreparation() override;
        void                 OnDataChanged(std::string_view fieldName) override;
        const std::string   &GetLastLoadError() const noexcept
        {
            return lastLoadError;
        }

    private:
        void OnAttachToWorld() override;
        void OnDetachFromWorld() override;
        ComponentTickFlags GetTickFlags() const override
        {
            return ComponentTickFlags::Tick;
        }
        void Tick(float time) override;

        VegetationSystem               *GetSystem() const;
        void                            PollVegetationAsset();
        AsyncAssetSlot<VegetationAsset> assetSlot;
        std::string                     lastLoadError;
        bool                            loggedSlotFailure    = false;
        uint64_t                        lastLoggedFailureGen = 0;
    };

} // namespace sky::vegetation
