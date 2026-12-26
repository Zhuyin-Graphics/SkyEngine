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
        const auto validate = [](const void *value, std::string &error) {
            if (!value) {
                error = "Missing WeatherVolumeSettings value";
                return false;
            }
            if (const auto invalid = ValidateWeatherVolumeSettings(*static_cast<const WeatherVolumeSettings *>(value))) {
                error = invalid->message;
                return false;
            }
            return true;
        };
        ComponentFactory::Get()->RegisterComponent<WeatherVolumeComponent>("Weather", {Name("Weather")}, validate);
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
        data = loaded;
    }

    bool WeatherVolumeComponent::SetSettings(const WeatherVolumeSettings &value)
    {
        if (ValidateWeatherVolumeSettings(value))
            return false;
        data = value;
        return true;
    }

    void WeatherVolumeComponent::ResetPresetCache() const
    {
        cachedPresetId         = {};
        cachedPresetGeneration = 0;
        cachedPresetAsset.reset();
        pendingPresetRequest.reset();
        presetLoadFailed = false;
        cachedPresetError.clear();
    }

    WeatherVolumeComponent::PresetResolveState WeatherVolumeComponent::ResolvePresetAsync(WeatherState &outState, std::string &outError) const
    {
        if (!data.presetAsset) {
            ResetPresetCache();
            outState = data.state;
            outError.clear();
            return PresetResolveState::Ready;
        }

        auto *manager = AssetManager::Get();
        if (!manager) {
            outError = "AssetManager is unavailable";
            return PresetResolveState::Failed;
        }

        static const Name presetType(AssetTraits<WeatherPresetAsset>::ASSET_TYPE.data());
        const uint64_t    presetGen = manager->GetAssetGeneration(data.presetAsset.GetId());
        if (cachedPresetId != data.presetAsset.GetId()) {
            ResetPresetCache();
            cachedPresetId = data.presetAsset.GetId();
        } else if (cachedPresetGeneration != presetGen) {
            cachedPresetAsset.reset();
            pendingPresetRequest.reset();
            presetLoadFailed = false;
            cachedPresetError.clear();
        }

        if (!cachedPresetAsset && !pendingPresetRequest && !presetLoadFailed) {
            cachedPresetGeneration = presetGen;
            if (auto existing = manager->FindAsset(data.presetAsset.GetId());
                existing && existing->GetType() == presetType &&
                (existing->IsLoaded() || existing->GetStatus() == AssetBase::Status::LOADING)) {
                cachedPresetAsset = std::move(existing);
            } else {
                pendingPresetRequest = manager->LoadAssetAsync(data.presetAsset.GetId(), AssetLoadPolicy::ProductsOnly);
            }
        }

        if (pendingPresetRequest) {
            if (!pendingPresetRequest->IsResolved()) {
                outError = "WeatherPreset asset is loading";
                return PresetResolveState::Loading;
            }
            AssetPtr raw = pendingPresetRequest->GetAsset();
            pendingPresetRequest.reset();
            if (!raw || raw->GetType() != presetType) {
                presetLoadFailed  = true;
                cachedPresetError = "WeatherPreset asset could not be loaded";
                outError          = cachedPresetError;
                return PresetResolveState::Failed;
            }
            cachedPresetAsset = std::move(raw);
        }

        if (cachedPresetAsset) {
            const auto status = cachedPresetAsset->GetStatus();
            if (status == AssetBase::Status::INITIAL || status == AssetBase::Status::LOADING) {
                outError = "WeatherPreset asset is loading";
                return PresetResolveState::Loading;
            }
            if (status != AssetBase::Status::LOADED) {
                presetLoadFailed  = true;
                cachedPresetError = "WeatherPreset asset product is invalid or incomplete";
                cachedPresetAsset.reset();
                outError = cachedPresetError;
                return PresetResolveState::Failed;
            }
            const auto &typed = *static_cast<const Asset<WeatherPresetAsset> *>(cachedPresetAsset.get());
            if (!typed.Data().IsLoadValid()) {
                presetLoadFailed  = true;
                cachedPresetError = "WeatherPreset asset product is invalid or incomplete";
                cachedPresetAsset.reset();
                outError = cachedPresetError;
                return PresetResolveState::Failed;
            }
            outState = typed.Data().state;
            outError.clear();
            return PresetResolveState::Ready;
        }

        outError = presetLoadFailed && !cachedPresetError.empty() ? cachedPresetError : "WeatherPreset asset could not be loaded";
        return PresetResolveState::Failed;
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
            error.clear();
            return ComponentPreparation::Ready;
        }
        WeatherState state;
        switch (ResolvePresetAsync(state, error)) {
        case PresetResolveState::Ready: return ComponentPreparation::Ready;
        case PresetResolveState::Loading: return ComponentPreparation::Preparing;
        case PresetResolveState::Failed: return ComponentPreparation::Failed;
        }
        return ComponentPreparation::Failed;
    }

    void WeatherVolumeComponent::CancelPreparation()
    {
        ResetPresetCache();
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
        ResetPresetCache();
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
            std::string loadError;
            if (ResolvePresetAsync(resolvedState, loadError) != PresetResolveState::Ready)
                return WeatherError{WeatherErrorCode::NOT_READY, std::move(loadError)};
        } else if (cachedPresetId) {
            ResetPresetCache();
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
