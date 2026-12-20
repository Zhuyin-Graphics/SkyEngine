//
// Created on 2026/09/21.
//

#pragma once

#include <core/math/Vector3.h>

#include <cstdint>
#include <string>

namespace sky {

    enum class AudioLoadMode : uint32_t { InMemory = 0, Streaming = 1, END };

    enum class AttenuationModel : uint32_t { None = 0, Inverse, Linear, Exponential, END };

    namespace audio {
        inline constexpr const char *MASTER_BUS = "master";
        inline constexpr const char *MUSIC_BUS  = "music";
        inline constexpr const char *SFX_BUS    = "sfx";
    } // namespace audio

    struct AudioClipDesc {
        std::string   source;
        AudioLoadMode loadMode   = AudioLoadMode::InMemory;
        std::string   defaultBus = audio::SFX_BUS;
        bool          loop       = false;
        float         duration   = 0.f;
        uint32_t      channels   = 0;
        uint32_t      sampleRate = 0;
    };

    struct AudioPlaybackDesc {
        float            volume        = 1.f;
        float            pitch         = 1.f;
        bool             loop          = false;
        float            spatialBlend  = 0.f;
        float            minDistance   = 1.f;
        float            maxDistance   = 50.f;
        AttenuationModel attenuation   = AttenuationModel::Inverse;
        float            dopplerFactor = 0.f;
        Vector3          position      = VEC3_ZERO;
        Vector3          velocity      = VEC3_ZERO;
        std::string      bus           = audio::SFX_BUS;
    };

} // namespace sky
