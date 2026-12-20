//
// Created on 2026/12/19.
//

#pragma once

#include <audio/AudioClip.h>
#include <audio/AudioClipAsset.h>
#include <audio/AudioComponentData.h>
#include <core/template/ReferenceObject.h>
#include <core/util/Uuid.h>
#include <framework/world/AsyncAssetSlot.h>
#include <framework/world/Component.h>

#include <string_view>
#include <unordered_map>
#include <vector>

namespace sky {

    class SerializationContext;
    class AudioSystem;

    // Maps domain-neutral WorldSignal tags to AudioClip playback descriptors on an actor.
    class AudioCueBankComponent final : public ComponentAdaptor<AudioCueBankData> {
    public:
        AudioCueBankComponent()           = default;
        ~AudioCueBankComponent() override = default;

        static void Reflect(SerializationContext *context);
        COMPONENT_RUNTIME_INFO(AudioCueBankComponent)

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
        void SetCues(std::vector<AudioCueEntry> cues)
        {
            data.cues = std::move(cues);
            NotifyDataChanged("cues");
        }
        const std::vector<AudioCueEntry> &GetCues() const noexcept
        {
            return data.cues;
        }

        void OnDataChanged(std::string_view fieldName) override;
        void PollClipAssets();
        void ReleaseCachedClips();

        AudioClip *FindLoadedClip(const Uuid &clipUuid) const noexcept;

    private:
        friend class AudioSystem;
        bool TryAttachToWorld(std::string &error) override;
        void OnAttachToWorld() override;
        void OnDetachFromWorld() override;

        void SyncClipSlots();

        struct ClipSlotEntry {
            AsyncAssetSlot<AudioClip> slot;
            CounterPtr<AudioClip>     clip;
        };

        AudioSystem                          *system = nullptr;
        std::unordered_map<Uuid, ClipSlotEntry> clipCache;
    };

} // namespace sky
