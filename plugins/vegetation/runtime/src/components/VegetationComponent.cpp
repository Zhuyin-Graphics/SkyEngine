//
// Created on 2026/09/22.
//

#include <vegetation/components/VegetationComponent.h>

#include <vegetation/VegetationAsset.h>
#include <vegetation/VegetationSystem.h>

#include <core/logger/Logger.h>
#include <framework/asset/AssetManager.h>
#include <framework/serialization/SerializationContext.h>
#include <framework/world/Actor.h>
#include <framework/world/ComponentFactory.h>
#include <framework/world/TransformComponent.h>
#include <framework/world/World.h>

static const char *TAG = "VegetationComponent";

namespace sky::vegetation {

    void VegetationComponent::Reflect(SerializationContext *context)
    {
        context->Register<VegetationComponent>(kVegetationComponentName);
        ComponentFactory::Get()->RegisterComponent<VegetationComponent>("Vegetation");
    }

    VegetationSystem *VegetationComponent::GetSystem() const
    {
        auto *world = actor != nullptr ? actor->GetWorld() : nullptr;
        if (world == nullptr) {
            return nullptr;
        }
        return static_cast<VegetationSystem *>(world->GetSubSystem(Name(VegetationSystem::NAME.data())));
    }

    ComponentPreparation VegetationComponent::PrepareForWorld(World &, std::string &error)
    {
        const auto prep = assetSlot.Prepare(data.vegetationAsset, error);
        if (prep == ComponentPreparation::Failed) {
            lastLoadError = error;
        } else if (!data.vegetationAsset) {
            lastLoadError.clear();
            loggedSlotFailure = false;
        }
        return prep;
    }

    ComponentPreparation VegetationComponent::PollWorldPreparation(std::string &error)
    {
        const auto prep = assetSlot.Poll(data.vegetationAsset, error);
        if (prep == ComponentPreparation::Failed) {
            lastLoadError = error;
        } else if (!data.vegetationAsset) {
            lastLoadError.clear();
            loggedSlotFailure = false;
        }
        return prep;
    }

    void VegetationComponent::CancelPreparation()
    {
        assetSlot.Reset();
        lastLoadError.clear();
        loggedSlotFailure = false;
    }

    void VegetationComponent::PollVegetationAsset()
    {
        auto *system = GetSystem();
        if (system == nullptr) {
            return;
        }
        std::string slotError;
        assetSlot.ConsumeIfReady(
            [this, system](const VegetationAssetPtr &loaded) {
                const auto                            &assetData = loaded->Data();
                std::vector<VegetationInstance>        bulkInstances;
                const std::vector<VegetationInstance> *instancesToApply = &assetData.instances;
                if (assetData.instanceCount > 0u) {
                    if (ReadVegetationInstances(*loaded, assetData, bulkInstances)) {
                        instancesToApply = &bulkInstances;
                    } else if (assetData.instances.empty()) {
                        lastLoadError = "Failed to read vegetation bulk instances for asset " + loaded->GetUuid().ToString();
                        LOG_E(TAG, "%s (expected %u instances)", lastLoadError.c_str(), assetData.instanceCount);
                        return;
                    }
                }
                system->SetPalette(assetData.palette);
                system->SetPlacementConfig(assetData.config);
                system->SetInstances(*instancesToApply);
                lastLoadError.clear();
                loggedSlotFailure = false;
            },
            &slotError);
        if (assetSlot.HasFailed()) {
            std::string err = !slotError.empty() ? slotError : assetSlot.GetLastErrorMessage();
            if (err.empty()) {
                err = "Vegetation asset failed to load: " + data.vegetationAsset.GetId().ToString();
            }
            const uint64_t failedGen = assetSlot.GetBoundGeneration();
            if (!loggedSlotFailure || lastLoadError != err || lastLoggedFailureGen != failedGen) {
                LOG_E(TAG, "%s", err.c_str());
                loggedSlotFailure    = true;
                lastLoggedFailureGen = failedGen;
            }
            lastLoadError = std::move(err);
        }
    }

    void VegetationComponent::OnDataChanged(std::string_view)
    {
        assetSlot.InvalidateApplied();
        if (GetSystem() != nullptr) {
            OnAttachToWorld();
        }
    }

    void VegetationComponent::OnAttachToWorld()
    {
        auto *system = GetSystem();
        if (system == nullptr) {
            return;
        }

        assetSlot.InvalidateApplied();
        if (data.vegetationAsset) {
            assetSlot.Request(data.vegetationAsset);
            PollVegetationAsset();
        } else {
            assetSlot.Reset();
            lastLoadError.clear();
            loggedSlotFailure = false;
        }

        system->SetStreamingRadii(data.loadRadius, data.unloadRadius);
        system->SetLoadBudget(data.loadBudget);
        system->SetStreamingEnabled(true);

        Tick(0.f);
    }

    void VegetationComponent::OnDetachFromWorld()
    {
        assetSlot.Reset();
        lastLoadError.clear();
        loggedSlotFailure = false;
        if (auto *system = GetSystem()) {
            system->SetStreamingEnabled(false);
        }
    }

    void VegetationComponent::Tick(float time)
    {
        PollVegetationAsset();
        auto *system = GetSystem();
        if (system == nullptr || actor == nullptr) {
            return;
        }

        auto *transform = actor->GetComponent<TransformComponent>();
        if (transform != nullptr) {
            system->SetStreamingFocus(transform->GetWorldTransform().translation);
        }
    }

} // namespace sky::vegetation
