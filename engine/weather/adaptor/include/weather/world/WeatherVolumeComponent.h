//
// Created on 2026/12/13.
//

#pragma once

#include <core/environment/Singleton.h>
#include <framework/world/AsyncAssetSlot.h>
#include <framework/world/Component.h>
#include <weather/WeatherSnapshot.h>
#include <weather/assets/WeatherPresetAsset.h>
#include <weather/assets/WeatherVolumeData.h>

#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

namespace sky::weather {
    class WeatherVolumeComponent final : public ComponentAdaptor<WeatherVolumeSettings> {
    public:
        COMPONENT_RUNTIME_INFO(WeatherVolumeComponent)
        ~WeatherVolumeComponent() override;
        static void                  Reflect(SerializationContext *context);
        void                         LoadJson(JsonInputArchive &archive) override;
        bool                         SetSettings(const WeatherVolumeSettings &value);
        const WeatherVolumeSettings &GetSettings() const
        {
            return data;
        }
        ComponentPreparation PrepareForWorld(World &world, std::string &error) override;
        ComponentPreparation PollWorldPreparation(std::string &error) override;
        void                 CancelPreparation() override;
        bool                 TryAttachToWorld(std::string &error) override;
        void                 OnDetachFromWorld() override;

        // Evaluates this volume into a runtime WeatherVolume using the actor's world transform and optional presetAsset.
        WeatherStatus BuildVolume(WeatherVolume &out) const;

    private:
        Uuid                                       attachedWorld;
        Uuid                                       attachedActor;
        mutable AsyncAssetSlot<WeatherPresetAsset> presetSlot;
    };

    class WeatherVolumeRegistry final : public Singleton<WeatherVolumeRegistry> {
        friend class Singleton<WeatherVolumeRegistry>;

    public:
        bool Attach(const Uuid &world, const Uuid &actor, const WeatherVolumeComponent &component);
        void Detach(const Uuid &world, const Uuid &actor, const WeatherVolumeComponent &component);
        void CollectVolumes(const Uuid &world, std::vector<WeatherVolume> &out, std::vector<WeatherError> *errors = nullptr) const;

    private:
        std::unordered_map<Uuid, std::unordered_map<Uuid, const WeatherVolumeComponent *>> bindings;
    };
} // namespace sky::weather
