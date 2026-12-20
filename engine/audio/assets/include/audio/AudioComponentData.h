//
// Created on 2026/11/26.
//

#pragma once

#include <audio/AudioTypes.h>
#include <framework/asset/AssetRef.h>
#include <core/util/Uuid.h>

#include <string>
#include <string_view>
#include <vector>

namespace sky {

    inline constexpr std::string_view kAudioSourceComponentName   = "AudioSourceComponent";
    inline constexpr std::string_view kAudioListenerComponentName = "AudioListenerComponent";
    inline constexpr std::string_view kAudioCueBankComponentName  = "AudioCueBankComponent";

    struct AudioSourceData {
        TaggedAssetRef<"AudioClip"> clip;
        float                       volume       = 1.f;
        float       pitch        = 1.f;
        bool        loop         = false;
        bool        playOnStart  = true;
        float       spatialBlend = 1.f;
        float       minDistance  = 1.f;
        float       maxDistance  = 50.f;
        std::string bus          = audio::SFX_BUS;
    };

    struct AudioListenerData {
        bool active = true;
    };

    struct AudioCueEntry {
        std::string                 signalTag;
        TaggedAssetRef<"AudioClip"> clip;
        std::string                 bus                    = audio::SFX_BUS;
        float            volume                 = 1.f;
        float            volumeVariance         = 0.f;
        float            pitch                  = 1.f;
        float            pitchVariance          = 0.f;
        bool             loop                   = false;
        float            spatialBlend           = 1.f;
        float            minDistance            = 1.f;
        float            maxDistance            = 50.f;
        AttenuationModel attenuation            = AttenuationModel::Inverse;
        float            dopplerFactor          = 0.f;
        float            cooldownSeconds        = 0.f;
        uint32_t         maxConcurrent          = 4u;
        bool             followStateTransform   = true;
        bool             stopOnStateEnd         = true;
        bool             scaleVolumeByIntensity = true;

        bool operator==(const AudioCueEntry &) const = default;
    };

    struct AudioCueBankData {
        bool                       enabled           = true;
        bool                       listenSelf        = true;
        bool                       listenParentActor = false;
        Uuid                       listenActor;
        std::vector<AudioCueEntry> cues;

        bool operator==(const AudioCueBankData &) const = default;
    };

} // namespace sky
