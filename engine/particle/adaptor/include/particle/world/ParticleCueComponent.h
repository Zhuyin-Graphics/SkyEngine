//
// Created on 2026/12/19.
//

#pragma once

#include <framework/asset/AssetRef.h>
#include <core/math/Transform.h>
#include <core/util/Uuid.h>
#include <framework/world/Component.h>

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace sky {
    class SerializationContext;
}

namespace sky::particle {

    inline constexpr std::string_view kParticleCueComponentName = "ParticleCueComponent";

    enum class ParticleCueMode : uint8_t {
        BurstAtSignal = 0,
        StateWindowFollow,
        ToggleActorComponent,
        END
    };

    constexpr bool IsValidParticleCueMode(uint32_t raw) noexcept
    {
        return raw < static_cast<uint32_t>(ParticleCueMode::END);
    }

    struct ParticleCueEntry {
        std::string                      signalTag;
        TaggedAssetRef<"ParticleEffect"> effect;
        ParticleCueMode                  mode                 = ParticleCueMode::BurstAtSignal;
        Transform       localOffset;
        float           rateScale            = 1.f;
        float           burstDuration        = 0.5f;
        float           cooldownSeconds      = 0.f;
        uint32_t        maxConcurrent        = 4u;
        bool            followStateTransform = true;
        bool            scaleRateByIntensity = false;

        bool operator==(const ParticleCueEntry &rhs) const noexcept
        {
            return signalTag == rhs.signalTag && effect == rhs.effect && mode == rhs.mode &&
                   localOffset.translation == rhs.localOffset.translation &&
                   localOffset.scale == rhs.localOffset.scale &&
                   localOffset.rotation.x == rhs.localOffset.rotation.x &&
                   localOffset.rotation.y == rhs.localOffset.rotation.y &&
                   localOffset.rotation.z == rhs.localOffset.rotation.z &&
                   localOffset.rotation.w == rhs.localOffset.rotation.w &&
                   rateScale == rhs.rateScale && burstDuration == rhs.burstDuration &&
                   cooldownSeconds == rhs.cooldownSeconds && maxConcurrent == rhs.maxConcurrent &&
                   followStateTransform == rhs.followStateTransform &&
                   scaleRateByIntensity == rhs.scaleRateByIntensity;
        }
    };

    struct ParticleCueBankData {
        bool                          enabled           = true;
        bool                          listenSelf        = true;
        bool                          listenParentActor = false;
        Uuid                          listenActor;
        std::vector<ParticleCueEntry> cues;

        bool operator==(const ParticleCueBankData &) const = default;
    };

    // Maps domain-neutral WorldSignal tags to ParticleEffect bursts, state windows, or component toggles.
    class ParticleCueComponent final : public ComponentAdaptor<ParticleCueBankData> {
    public:
        COMPONENT_RUNTIME_INFO(ParticleCueComponent)
        static void Reflect(SerializationContext *context);

        void SetEnabled(bool value)
        {
            data.enabled = value;
            NotifyDataChanged("enabled");
        }
        bool IsEnabled() const noexcept
        {
            return data.enabled;
        }
        void SetListenSelf(bool value)
        {
            data.listenSelf = value;
            NotifyDataChanged("listenSelf");
        }
        bool GetListenSelf() const noexcept
        {
            return data.listenSelf;
        }
        void SetListenParentActor(bool value)
        {
            data.listenParentActor = value;
            NotifyDataChanged("listenParentActor");
        }
        bool GetListenParentActor() const noexcept
        {
            return data.listenParentActor;
        }
        void SetListenActor(const Uuid &id)
        {
            data.listenActor = id;
            NotifyDataChanged("listenActor");
        }
        const Uuid &GetListenActor() const noexcept
        {
            return data.listenActor;
        }
        void SetCues(std::vector<ParticleCueEntry> cues)
        {
            data.cues = std::move(cues);
            NotifyDataChanged("cues");
        }
        const std::vector<ParticleCueEntry> &GetCues() const noexcept
        {
            return data.cues;
        }
    };

} // namespace sky::particle
