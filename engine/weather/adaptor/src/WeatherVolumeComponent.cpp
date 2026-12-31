//
// Created on 2026/12/13.
//

#include <weather/world/WeatherVolumeComponent.h>

#include <framework/asset/AssetManager.h>
#include <framework/serialization/PropertyCommon.h>
#include <framework/world/ComponentFactory.h>
#include <framework/world/TransformComponent.h>
#include <framework/world/World.h>
#include <weather/assets/WeatherPresetAsset.h>

#include <cmath>
#include <utility>

namespace sky::weather {
    namespace {
        bool ValidateWeatherVolumeData(const WeatherVolumeSettings &settings, std::string &error)
        {
            if (const auto invalid = ValidateWeatherVolumeSettings(settings)) {
                error = invalid->message;
                return false;
            }
            return true;
        }
    } // namespace

    bool WeatherVolumeRegistry::Attach(const Uuid &world, const Uuid &actor, const WeatherVolumeComponent &component)
    {
        return world && actor && bindings[world].emplace(actor, &component).second;
    }

    void WeatherVolumeRegistry::Detach(const Uuid &world, const Uuid &actor, const WeatherVolumeComponent &component)
    {
        const auto found = bindings.find(world);
        if (found == bindings.end())
            return;
        const auto entry = found->second.find(actor);
        if (entry != found->second.end() && entry->second == &component)
            found->second.erase(entry);
        if (found->second.empty())
            bindings.erase(found);
    }

    void WeatherVolumeRegistry::CollectVolumes(const Uuid &world, std::vector<WeatherVolume> &out, std::vector<WeatherError> *errors) const
    {
        out.clear();
        const auto found = bindings.find(world);
        if (found == bindings.end())
            return;
        for (const auto &[actorId, component] : found->second) {
            if (!component || !component->GetSettings().enabled)
                continue;
            WeatherVolume built;
            if (const auto status = component->BuildVolume(built)) {
                if (errors)
                    errors->push_back(*status);
                continue;
            }
            out.push_back(std::move(built));
        }
    }

    WeatherVolumeComponent::~WeatherVolumeComponent()
    {
        OnDetachFromWorld();
    }

    void WeatherVolumeComponent::Reflect(SerializationContext *context)
    {
        context->Register<WeatherVolumeComponent>(kWeatherVolumeComponentName);
        ComponentFactory::Get()->RegisterComponent<WeatherVolumeComponent>(
            "Weather", {Name("Weather")}, &ComponentFactory::ValidatePersistentData<WeatherVolumeSettings, &ValidateWeatherVolumeData>);
    }

    void WeatherVolumeComponent::LoadJson(JsonInputArchive &archive)
    {
        WeatherVolumeSettings loaded;
        archive.LoadValueObject(loaded);
        if (!archive.GetError().empty())
            return;
        if (const auto invalid = ValidateWeatherVolumeSettings(loaded)) {
            archive.SetError(invalid->message);
            return;
        }
        if (data.presetAsset != loaded.presetAsset)
            presetSlot.Reset();
        data = loaded;
    }

    bool WeatherVolumeComponent::SetSettings(const WeatherVolumeSettings &value)
    {
        if (ValidateWeatherVolumeSettings(value))
            return false;
        if (data.presetAsset != value.presetAsset)
            presetSlot.Reset();
        data = value;
        return true;
    }

    ComponentPreparation WeatherVolumeComponent::PrepareForWorld(World &, std::string &error)
    {
        if (const auto invalid = ValidateWeatherVolumeSettings(data)) {
            error = invalid->message;
            return ComponentPreparation::Failed;
        }
        return PollWorldPreparation(error);
    }

    ComponentPreparation WeatherVolumeComponent::PollWorldPreparation(std::string &error)
    {
        if (!data.presetAsset) {
            presetSlot.Reset();
            error.clear();
            return ComponentPreparation::Ready;
        }
        presetSlot.Request(data.presetAsset);
        const auto prep = presetSlot.Poll(data.presetAsset, error);
        if (prep != ComponentPreparation::Ready)
            return prep;
        const auto &loaded = presetSlot.GetLoaded();
        if (!loaded || !loaded->Data().IsLoadValid()) {
            error = "WeatherPreset asset product is invalid or incomplete";
            return ComponentPreparation::Failed;
        }
        return ComponentPreparation::Ready;
    }

    void WeatherVolumeComponent::CancelPreparation()
    {
        presetSlot.Reset();
    }

    bool WeatherVolumeComponent::TryAttachToWorld(std::string &error)
    {
        if (const auto invalid = ValidateWeatherVolumeSettings(data)) {
            error = invalid->message;
            return false;
        }
        const auto *actor = GetActor();
        const auto *world = actor ? actor->GetWorld() : nullptr;
        if (!world) {
            error = "WeatherVolumeComponent requires an attached World";
            return false;
        }
        if (attachedWorld == world->GetRuntimeId() && attachedActor == actor->GetUuid())
            return true;
        const Uuid previousWorld = attachedWorld;
        const Uuid previousActor = attachedActor;
        if (!WeatherVolumeRegistry::Get()->Attach(world->GetRuntimeId(), actor->GetUuid(), *this)) {
            error = "Duplicate WeatherVolumeComponent binding for this actor";
            return false;
        }
        if (previousWorld)
            WeatherVolumeRegistry::Get()->Detach(previousWorld, previousActor, *this);
        attachedWorld = world->GetRuntimeId();
        attachedActor = actor->GetUuid();
        return true;
    }

    void WeatherVolumeComponent::OnDetachFromWorld()
    {
        if (attachedWorld)
            WeatherVolumeRegistry::Get()->Detach(attachedWorld, attachedActor, *this);
        attachedWorld = {};
        attachedActor = {};
        presetSlot.Reset();
    }

    WeatherStatus WeatherVolumeComponent::BuildVolume(WeatherVolume &out) const
    {
        if (const auto invalid = ValidateWeatherVolumeSettings(data))
            return invalid;
        auto *actor = GetActor();
        if (!actor)
            return WeatherError{WeatherErrorCode::NOT_READY, "WeatherVolumeComponent has no owning actor"};
        Matrix4 worldToLocal = Matrix4::Identity();
        if (const auto *transform = actor->GetComponent<TransformComponent>()) {
            const Matrix4 worldMatrix = transform->GetWorldMatrix();
            const float   det         = worldMatrix.Determinant();
            if (!std::isfinite(det) || std::abs(det) <= 1.e-12f)
                return WeatherError{WeatherErrorCode::INVALID_ARGUMENT, "WeatherVolumeComponent has a singular world transform"};
            worldToLocal = worldMatrix.Inverse();
        }
        WeatherState resolvedState = data.state;
        if (data.presetAsset) {
            presetSlot.Request(data.presetAsset);
            std::string loadError;
            const auto  prep   = presetSlot.Poll(data.presetAsset, loadError);
            const auto &loaded = presetSlot.GetLoaded();
            if (prep != ComponentPreparation::Ready || !loaded || !loaded->Data().IsLoadValid()) {
                if (loadError.empty()) {
                    loadError = (prep == ComponentPreparation::Preparing) ? "WeatherPreset asset is loading"
                                                                          : "WeatherPreset asset product is invalid or incomplete";
                }
                return WeatherError{WeatherErrorCode::NOT_READY, std::move(loadError)};
            }
            resolvedState = loaded->Data().state;
        } else {
            presetSlot.Reset();
        }
        WeatherVolume volume;
        volume.id            = actor->GetUuid();
        volume.shape         = data.shape;
        volume.worldToLocal  = worldToLocal;
        volume.halfExtents   = data.halfExtents;
        volume.radius        = data.radius;
        volume.blendDistance = data.blendDistance;
        volume.priority      = data.priority;
        volume.weight        = data.weight;
        volume.state         = resolvedState;
        if (const auto status = ValidateWeatherVolume(volume))
            return status;
        out = std::move(volume);
        return {};
    }
} // namespace sky::weather
