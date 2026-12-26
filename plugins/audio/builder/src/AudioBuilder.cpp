//
// Created on 2026/09/21.
//

#include <builder/audio/AudioBuilder.h>

#include "AudioDecoder.h"
#include <audio/AudioClipAsset.h>
#include <audio/AudioImport.h>
#include <core/logger/Logger.h>
#include <core/type/TypeInfo.h>
#include <framework/asset/AssetManager.h>
#include <framework/asset/CookSettingsCodec.h>
#include <framework/serialization/PropertyCommon.h>
#include <framework/serialization/SerializationContext.h>

static const char *TAG = "AudioBuilder";

namespace sky::builder {

    void RegisterAudioCookSettings()
    {
        auto *context = SerializationContext::Get();
        context->Register<AudioCookSettings>("AudioCookSettings")
            .Member<&AudioCookSettings::defaultLoadMode>("defaultLoadMode")
            .Property(static_cast<uint32_t>(CommonPropertyKey::LABEL), Any(std::string("Load Mode")))
            .Property(static_cast<uint32_t>(CommonPropertyKey::ORDER), Any(0))
            .Member<&AudioCookSettings::defaultBus>("defaultBus")
            .Property(static_cast<uint32_t>(CommonPropertyKey::LABEL), Any(std::string("Default Bus")))
            .Property(static_cast<uint32_t>(CommonPropertyKey::ORDER), Any(1))
            .Member<&AudioCookSettings::loop>("loop")
            .Property(static_cast<uint32_t>(CommonPropertyKey::LABEL), Any(std::string("Loop")))
            .Property(static_cast<uint32_t>(CommonPropertyKey::ORDER), Any(2));
    }

    const TypeInfoRT *AudioBuilder::GetSettingsType() const
    {
        return TypeInfoObj<AudioCookSettings>::Get()->RtInfo();
    }

    bool AudioBuilder::ValidateSettings(const Any &settings, std::string &error) const
    {
        error.clear();
        const auto *cfg = settings.GetAsConst<AudioCookSettings>();
        if (cfg == nullptr) {
            error = "Audio cook settings type mismatch";
            return false;
        }
        if (cfg->defaultLoadMode >= AudioLoadMode::END) {
            error = "Audio defaultLoadMode is out of range";
            return false;
        }
        if (cfg->defaultBus.empty()) {
            error = "Audio defaultBus must not be empty";
            return false;
        }
        return true;
    }

    std::string_view AudioBuilder::QueryType(const std::string &ext) const
    {
        (void)ext;
        return AssetTraits<AudioClip>::ASSET_TYPE;
    }

    void AudioBuilder::Request(const AssetBuildRequest &request, AssetBuildResult &result)
    {
        result.retCode = AssetBuildRetCode::FAILED;
        result.error.clear();
        if (!request.assetInfo || !request.file) {
            result.error = "Audio cook requires an identified source file";
            return;
        }

        AudioCookSettings cfg;
        if (!ResolveRequestSettings(request, cfg, result.error)) {
            return;
        }

        std::vector<uint8_t> raw;
        if (!request.file->ReadBin(raw) || raw.empty()) {
            LOG_W(TAG, "Empty audio source: %s", request.assetInfo->path.GetStr().c_str());
            result.error = "Audio source is empty or unreadable";
            return;
        }

        const auto asset = CreateProduct<AudioClip>(request, result);
        if (!asset) {
            return;
        }
        auto &data = asset->Data();

        data.desc.source     = request.assetInfo->path.GetStr();
        data.desc.loadMode   = cfg.defaultLoadMode;
        data.desc.defaultBus = cfg.defaultBus;
        data.desc.loop       = cfg.loop;

        if (!DecodeAudioClipMetadata(raw, data.desc)) {
            LOG_W(TAG, "Unsupported audio source: %s", data.desc.source.c_str());
            result.error = "Audio source cannot be decoded";
            return;
        }

        data.encodedOffset = 0;
        data.encodedSize   = raw.size();
        asset->AddBulk(raw.data(), raw.size());

        FinishProduct(asset, request, result);
    }

} // namespace sky::builder
