//
// Created on 2026/09/21.
//

#pragma once

#include <audio/AudioClip.h>
#include <audio/AudioTypes.h>
#include <core/event/Event.h>
#include <core/util/Uuid.h>
#include <framework/world/World.h>
#include <framework/world/WorldSignal.h>

#include <cstdint>
#include <memory>
#include <unordered_map>
#include <vector>

namespace sky {

    class AudioEngine;
    class AudioSource;
    class AudioWorldHost;
    struct AudioWorldState;

    class AudioSystem : public IWorldSubSystem, public IWorldSignalListener {
    public:
        // Manually owned systems must be destroyed before their audio device.
        AudioSystem();
        ~AudioSystem() override;

        static constexpr std::string_view NAME = "Audio";
        static AudioSystem               *Find(World &world);

        WorldSubSystemSchedule GetTickSchedule() const override
        {
            return {Name("Presentation"), {Name("Pose"), Name("Effect")}, {}, 0};
        }

        AudioEngine *GetEngine() const
        {
            return engine;
        }

        AudioSource *Play(AudioClip *clip, const AudioPlaybackDesc &desc = {});

        // Register or remove an in-memory AudioClip by UUID for immediate cue lookup without disk I/O.
        void RegisterRuntimeClip(const Uuid &id, CounterPtr<AudioClip> clip);
        void UnregisterRuntimeClip(const Uuid &id);

        uint32_t GetActiveOneShotCount() const noexcept
        {
            return static_cast<uint32_t>(sources.size());
        }
        uint32_t GetActiveStateVoiceCount() const noexcept
        {
            return static_cast<uint32_t>(stateVoices.size());
        }

    private:
        friend class AudioWorldHost;
        explicit AudioSystem(std::shared_ptr<AudioWorldState> state);
        void Stop();
        void OnAttachToWorld(World &inWorld) override;
        void OnDetachFromWorld(World &inWorld) override;
        void OnWorldReset(World &inWorld) override;
        void StartSimulation() override;
        void StopSimulation() override;
        void Tick(float time) override;
        void OnWorldSignal(const WorldSignal &signal) override;

        void UpdateListener(World &inWorld);
        void ReclaimFinishedSources();

        AudioEngine *engine = nullptr;
        World       *world  = nullptr;

        struct CueKey {
            Uuid     actor;
            uint32_t cueIndex = 0u;
            bool     operator==(const CueKey &) const = default;
        };
        struct CueKeyHash {
            size_t operator()(const CueKey &k) const noexcept
            {
                return std::hash<Uuid>{}(k.actor) ^ (static_cast<size_t>(k.cueIndex) * 2654435761u);
            }
        };

        struct PlayingSource {
            CounterPtr<AudioClip>        clip;
            std::unique_ptr<AudioSource> source;
            CueKey                       cueKey;
        };
        struct TrackedStateVoice {
            Uuid                         stateInstanceId;
            CueKey                       cueKey;
            CounterPtr<AudioClip>        clip;
            std::unique_ptr<AudioSource> source;
            float                        baseVolume             = 1.f;
            bool                         followStateTransform   = true;
            bool                         stopOnStateEnd         = true;
            bool                         scaleVolumeByIntensity = true;
        };

        std::vector<PlayingSource>                     sources;
        std::vector<TrackedStateVoice>                 stateVoices;
        std::unordered_map<CueKey, double, CueKeyHash> cueLastTriggerTime;
        std::unordered_map<Uuid, CounterPtr<AudioClip>> runtimeClips;
        EventBinder<IWorldSignalListener>              signalBinder;
        std::shared_ptr<AudioWorldState>               state;
        double                                         elapsedSeconds = 0.0;
        uint32_t                                       triggerCounter = 0u;
        bool                                           stopped        = false;
    };

} // namespace sky
