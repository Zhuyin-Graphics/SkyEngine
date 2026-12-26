//
// Created on 2026/11/26.
//

#include <audio/AudioClipResource.h>

#include <audio/AudioRegistry.h>
#include <core/logger/Logger.h>
#include <framework/asset/AssetBulkCodec.h>

static const char *TAG = "AudioClipResource";

namespace sky {
    CounterPtr<AudioClip> CreateAudioClipFromAsset(const AudioClipAssetPtr &asset)
    {
        if (asset == nullptr || !asset->IsLoaded()) {
            return {};
        }
        return asset->GetOrCreateResource([](Asset<AudioClip> &inAsset) -> CounterPtr<AudioClip> {
            const auto &data = inAsset.Data();
            auto       *clip = AudioRegistry::Get()->CreateClip(data.desc);
            if (clip == nullptr) {
                LOG_W(TAG, "No audio backend, clip asset stays silent.");
                return {};
            }
            if (data.encodedSize > 0) {
                std::vector<uint8_t> encoded;
                if (!ReadBulkExact(inAsset, data.encodedOffset, data.encodedSize, encoded)) {
                    LOG_W(TAG, "Failed to read audio clip bulk payload: %s", data.desc.source.c_str());
                    delete clip;
                    return {};
                }
                clip->SetEncodedData(encoded);
            }
            if (!clip->Load()) {
                LOG_W(TAG, "Failed to load audio clip: %s", data.desc.source.c_str());
                delete clip;
                return {};
            }
            if (data.desc.loadMode != AudioLoadMode::Streaming) {
                inAsset.ReleaseBulk();
            }
            return CounterPtr<AudioClip>(clip);
        });
    }
} // namespace sky
