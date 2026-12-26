//
// Created on 2026/09/21.
//

#pragma once

#include <audio/AudioTypes.h>
#include <framework/asset/AssetBuilder.h>

#include <string>
#include <string_view>
#include <vector>

namespace sky::builder {

    struct AudioCookSettings {
        AudioLoadMode defaultLoadMode = AudioLoadMode::InMemory;
        std::string   defaultBus      = audio::SFX_BUS;
        bool          loop            = false;
    };

    // Owned by SkyAudio.Builder metadata phase; consumers only bind instances.
    void RegisterAudioCookSettings();

    class AudioBuilder : public AssetBuilder {
    public:
        AudioBuilder()           = default;
        ~AudioBuilder() override = default;

        std::string_view GetSettingsDomain() const override
        {
            return "audio";
        }
        const TypeInfoRT *GetSettingsType() const override;
        bool              ValidateSettings(const Any &settings, std::string &error) const override;

    private:
        void                            Request(const AssetBuildRequest &request, AssetBuildResult &result) override;
        const std::vector<std::string> &GetExtensions() const override
        {
            return extensions;
        }
        std::string_view QueryType(const std::string &ext) const override;

        std::vector<std::string> extensions = {".wav", ".mp3", ".flac", ".ogg"};
    };

} // namespace sky::builder
