//
// Created on 2026/09/22.
//

#include <terrain/components/TerrainComponent.h>

#include <terrain/TerrainAsset.h>
#include <terrain/TerrainGenerator.h>
#include <terrain/TerrainSystem.h>

#include <framework/asset/AssetManager.h>
#include <framework/serialization/SerializationContext.h>
#include <framework/world/Actor.h>
#include <framework/world/ComponentFactory.h>
#include <framework/world/TransformComponent.h>
#include <framework/world/World.h>

namespace sky::terrain {

    void TerrainComponent::Reflect(SerializationContext *context)
    {
        context->Register<TerrainComponent>(kTerrainComponentName);
        ComponentFactory::Get()->RegisterComponent<TerrainComponent>("Terrain");
    }

    TerrainSystem *TerrainComponent::GetSystem() const
    {
        auto *world = actor != nullptr ? actor->GetWorld() : nullptr;
        if (world == nullptr) {
            return nullptr;
        }
        return static_cast<TerrainSystem *>(world->GetSubSystem(Name(TerrainSystem::NAME.data())));
    }

    ComponentPreparation TerrainComponent::PrepareForWorld(World &, std::string &error)
    {
        return assetSlot.Prepare(data.terrainAsset, error);
    }

    ComponentPreparation TerrainComponent::PollWorldPreparation(std::string &error)
    {
        return assetSlot.Poll(data.terrainAsset, error);
    }

    void TerrainComponent::CancelPreparation()
    {
        assetSlot.Reset();
    }

    void TerrainComponent::ConfigureSystem(TerrainSystem &system)
    {
        system.SetStreamingRadii(data.loadRadius, data.unloadRadius);
        system.SetLoadBudget(data.loadBudget);
        system.SetStreamingEnabled(true);

        if (data.generationEnabled != 0) {
            TerrainGenerateConfig config;
            config.seed         = data.generateSeed;
            config.lodCount     = data.lodCount;
            config.heightScale  = data.heightScale;
            config.heightOffset = data.heightOffset;
            config.layerCount   = data.layerCount;
            system.SetGenerateConfig(config);
            system.SetGenerationEnabled(true);
        } else {
            system.SetGenerationEnabled(false);
        }
    }

    void TerrainComponent::ApplyToSystem(const TerrainAssetPtr &asset)
    {
        auto *system = GetSystem();
        if (system == nullptr || !asset) {
            return;
        }
        system->Setup(asset);
        ConfigureSystem(*system);
    }

    void TerrainComponent::ApplyToSystem(const TerrainAssetData &assetData)
    {
        auto *system = GetSystem();
        if (system == nullptr) {
            return;
        }
        system->Setup(assetData);
        ConfigureSystem(*system);
    }

    void TerrainComponent::PollTerrainAsset()
    {
        assetSlot.ConsumeIfReady([this](const TerrainAssetPtr &loaded) { ApplyToSystem(loaded); });
    }

    void TerrainComponent::OnDataChanged(std::string_view)
    {
        assetSlot.InvalidateApplied();
        if (GetSystem() != nullptr) {
            OnAttachToWorld();
        }
    }

    void TerrainComponent::OnAttachToWorld()
    {
        auto *system = GetSystem();
        if (system == nullptr) {
            return;
        }

        assetSlot.InvalidateApplied();
        if (data.terrainAsset) {
            assetSlot.Request(data.terrainAsset);
            PollTerrainAsset();
        } else if (data.generationEnabled != 0) {
            assetSlot.Reset();
            TerrainAssetData assetData;
            assetData.meta = data.ToMeta();
            ApplyToSystem(assetData);
        } else {
            assetSlot.Reset();
            return;
        }

        Tick(0.f);
    }

    void TerrainComponent::OnDetachFromWorld()
    {
        assetSlot.Reset();
        if (auto *system = GetSystem()) {
            system->SetStreamingEnabled(false);
            system->OnTerrainChanged();
        }
    }

    void TerrainComponent::Tick(float time)
    {
        PollTerrainAsset();
        auto *system = GetSystem();
        if (system == nullptr || actor == nullptr) {
            return;
        }

        auto *transform = actor->GetComponent<TransformComponent>();
        if (transform != nullptr) {
            system->SetStreamingFocus(transform->GetWorldTransform().translation);
        }
    }

} // namespace sky::terrain
