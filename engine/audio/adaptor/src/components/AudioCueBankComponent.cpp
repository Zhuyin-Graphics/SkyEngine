//
// Created on 2026/12/19.
//

#include <audio/components/AudioCueBankComponent.h>

#include <audio/AudioClipResource.h>
#include <audio/AudioSystem.h>
#include <framework/serialization/SerializationContext.h>
#include <framework/world/Actor.h>
#include <framework/world/ComponentFactory.h>

#include <unordered_set>

namespace sky {

    void AudioCueBankComponent::Reflect(SerializationContext *context)
    {
        context->Register<AudioCueBankComponent>(kAudioCueBankComponentName);
        ComponentFactory::Get()->RegisterComponent<AudioCueBankComponent>("Audio", {Name(AudioSystem::NAME.data())});
    }

    void AudioCueBankComponent::OnDataChanged(std::string_view fieldName)
    {
        if (fieldName.empty() || fieldName == "cues") {
            SyncClipSlots();
        }
    }

    bool AudioCueBankComponent::TryAttachToWorld(std::string &error)
    {
        if (actor == nullptr || actor->GetWorld() == nullptr || AudioSystem::Find(*actor->GetWorld()) == nullptr) {
            error = "AudioCueBankComponent requires world subsystem Audio";
            return false;
        }
        OnAttachToWorld();
        return true;
    }

    void AudioCueBankComponent::OnAttachToWorld()
    {
        system = (actor != nullptr && actor->GetWorld() != nullptr) ? AudioSystem::Find(*actor->GetWorld()) : nullptr;
        SyncClipSlots();
    }

    void AudioCueBankComponent::OnDetachFromWorld()
    {
        ReleaseCachedClips();
        system = nullptr;
    }

    void AudioCueBankComponent::SyncClipSlots()
    {
        std::unordered_set<Uuid> wanted;
        for (const auto &cue : data.cues) {
            if (cue.clip) {
                wanted.insert(cue.clip.GetId());
            }
        }
        for (auto it = clipCache.begin(); it != clipCache.end();) {
            if (!wanted.contains(it->first)) {
                it->second.slot.Reset();
                it = clipCache.erase(it);
            } else {
                ++it;
            }
        }
        if (system == nullptr || system->GetEngine() == nullptr) {
            return;
        }
        for (const Uuid &id : wanted) {
            auto &entry = clipCache[id];
            if (!entry.clip && !entry.slot.HasPending()) {
                entry.slot.Request(id);
                entry.slot.InvalidateApplied();
            }
        }
        PollClipAssets();
    }

    void AudioCueBankComponent::PollClipAssets()
    {
        if (system == nullptr || system->GetEngine() == nullptr) {
            return;
        }
        for (auto &[id, entry] : clipCache) {
            if (entry.clip) {
                continue;
            }
            entry.slot.ConsumeIfReady([&entry](const AudioClipAssetPtr &loaded) {
                entry.clip = CreateAudioClipFromAsset(loaded);
            });
        }
    }

    void AudioCueBankComponent::ReleaseCachedClips()
    {
        for (auto &[id, entry] : clipCache) {
            entry.slot.Reset();
            entry.clip = nullptr;
        }
        clipCache.clear();
    }

    AudioClip *AudioCueBankComponent::FindLoadedClip(const Uuid &clipUuid) const noexcept
    {
        const auto it = clipCache.find(clipUuid);
        return it != clipCache.end() ? it->second.clip.Get() : nullptr;
    }

} // namespace sky
