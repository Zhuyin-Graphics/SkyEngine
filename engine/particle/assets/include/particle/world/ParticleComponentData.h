//
// Created on 2026/12/23.
//

#pragma once

#include <core/math/Transform.h>
#include <core/math/Vector3.h>
#include <core/util/Uuid.h>
#include <framework/asset/AssetRef.h>
#include <particle/ParticleTypes.h>

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace sky {
    class SerializationContext;
} // namespace sky

namespace sky::particle {

    inline constexpr std::string_view kParticleComponentName    = "ParticleComponent";
    inline constexpr std::string_view kParticleCueComponentName = "ParticleCueComponent";

    struct ParticleComponentData {
        TaggedAssetRef<"ParticleEffect">    effect;
        bool                                autoplay       = true;
        bool                                visible        = true;
        float                               rateScale      = 1.f;
        uint32_t                            budget         = 0u;
        bool                                cameraRelative = false;
        Vector3                             cameraOffset{0.f, 10.f, 0.f};
        std::vector<ParticleUserParamValue> userParamOverrides;

        bool operator==(const ParticleComponentData &) const = default;
    };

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
        Transform                        localOffset;
        float                            rateScale            = 1.f;
        float                            burstDuration        = 0.5f;
        float                            cooldownSeconds      = 0.f;
        uint32_t                         maxConcurrent        = 4u;
        bool                             followStateTransform = true;
        bool                             scaleRateByIntensity = false;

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

    bool RegisterParticleComponentMetadata(SerializationContext *context);

} // namespace sky::particle
