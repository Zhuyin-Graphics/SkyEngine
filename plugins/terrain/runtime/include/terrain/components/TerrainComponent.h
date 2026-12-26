//
// Created on 2026/09/22.
//

#pragma once

#include <framework/world/AsyncAssetSlot.h>
#include <framework/world/Component.h>

#include <terrain/TerrainAsset.h>
#include <terrain/TerrainComponentData.h>
#include <terrain/TerrainTypes.h>

namespace sky {
    class SerializationContext;
} // namespace sky

namespace sky::terrain {

    class TerrainSystem;

    class TerrainComponent : public ComponentAdaptor<TerrainComponentData> {
    public:
        TerrainComponent()           = default;
        ~TerrainComponent() override = default;

        static void Reflect(SerializationContext *context);
        COMPONENT_RUNTIME_INFO(TerrainComponent)

        ComponentPreparation PrepareForWorld(World &world, std::string &error) override;
        ComponentPreparation PollWorldPreparation(std::string &error) override;
        void                 CancelPreparation() override;
        void                 OnDataChanged(std::string_view fieldName) override;

    private:
        void OnAttachToWorld() override;
        void OnDetachFromWorld() override;
        ComponentTickFlags GetTickFlags() const override
        {
            return ComponentTickFlags::Tick;
        }
        void Tick(float time) override;

        TerrainSystem               *GetSystem() const;
        void                         ConfigureSystem(TerrainSystem &system);
        void                         ApplyToSystem(const TerrainAssetPtr &asset);
        void                         ApplyToSystem(const TerrainAssetData &assetData);
        void                         PollTerrainAsset();
        AsyncAssetSlot<TerrainAsset> assetSlot;
    };

} // namespace sky::terrain
