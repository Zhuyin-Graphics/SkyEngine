//
// Created on 2026/09/21.
//

#include <audio/AudioClipAsset.h>

#include <framework/serialization/BinaryArchive.h>

#include <limits>
#include <utility>

namespace sky {

    namespace {
        constexpr uint32_t MAX_AUDIO_STRING = 4096U;
    } // namespace

    void AudioClipData::Load(BinaryInputArchive &archive)
    {
        AudioClipData candidate;
        uint32_t      magic   = 0;
        uint32_t      version = 0;
        archive.LoadValue(magic);
        archive.LoadValue(version);
        if (!archive.IsValid() || magic != MAGIC || version != CURRENT_VERSION) {
            archive.Invalidate();
            return;
        }

        if (!archive.LoadStringBounded(candidate.desc.source, MAX_AUDIO_STRING)) {
            return;
        }
        uint32_t loadMode = 0;
        archive.LoadValue(loadMode);
        if (!archive.IsValid() || loadMode >= static_cast<uint32_t>(AudioLoadMode::END)) {
            archive.Invalidate();
            return;
        }
        candidate.desc.loadMode = static_cast<AudioLoadMode>(loadMode);
        if (!archive.LoadStringBounded(candidate.desc.defaultBus, MAX_AUDIO_STRING)) {
            return;
        }
        archive.LoadValue(candidate.desc.loop);
        archive.LoadValue(candidate.desc.duration);
        archive.LoadValue(candidate.desc.channels);
        archive.LoadValue(candidate.desc.sampleRate);
        archive.LoadValue(candidate.encodedOffset);
        archive.LoadValue(candidate.encodedSize);

        if (!archive.IsValid() || !BulkSliceFits(candidate.encodedOffset, candidate.encodedSize, std::numeric_limits<uint64_t>::max())) {
            archive.Invalidate();
            return;
        }
        *this = std::move(candidate);
    }

    void AudioClipData::Save(BinaryOutputArchive &archive) const
    {
        if (static_cast<uint32_t>(desc.loadMode) >= static_cast<uint32_t>(AudioLoadMode::END) || desc.source.size() > MAX_AUDIO_STRING ||
            desc.defaultBus.size() > MAX_AUDIO_STRING || !BulkSliceFits(encodedOffset, encodedSize, std::numeric_limits<uint64_t>::max())) {
            archive.Invalidate();
            return;
        }
        archive.SaveValue(MAGIC);
        archive.SaveValue(CURRENT_VERSION);
        archive.SaveValue(desc.source);
        archive.SaveValue(static_cast<uint32_t>(desc.loadMode));
        archive.SaveValue(desc.defaultBus);
        archive.SaveValue(desc.loop);
        archive.SaveValue(desc.duration);
        archive.SaveValue(desc.channels);
        archive.SaveValue(desc.sampleRate);
        archive.SaveValue(encodedOffset);
        archive.SaveValue(encodedSize);
    }

} // namespace sky
