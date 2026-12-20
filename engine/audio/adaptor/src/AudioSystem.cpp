//
// Created on 2026/09/21.
//

#include <audio/AudioSystem.h>

#include <audio/AudioEngine.h>
#include <audio/AudioListener.h>
#include <audio/AudioRegistry.h>
#include <audio/AudioSource.h>
#include <audio/AudioWorldHost.h>
#include <audio/components/AudioCueBankComponent.h>
#include <audio/components/AudioListenerComponent.h>
#include <audio/components/AudioSourceComponent.h>
#include <core/environment/Singleton.h>
#include <core/logger/Logger.h>
#include <framework/world/Actor.h>
#include <framework/world/TransformComponent.h>

#include <algorithm>
#include <cmath>
#include <unordered_map>

namespace sky {

    namespace {
        float SignedUnitHash(const Uuid &actor, uint32_t cueIdx, uint32_t seq) noexcept
        {
            uint32_t h = 2166136261u ^ actor.u32[0] ^ (actor.u32[1] * 16777619u) ^ (cueIdx * 2246822519u) ^ (seq * 3266489917u);
            h          = ((h >> 16u) ^ h) * 0x45d9f3bu;
            h          = ((h >> 16u) ^ h) * 0x45d9f3bu;
            h          = (h >> 16u) ^ h;
            const float unit = static_cast<float>(h & 0x00ffffffu) / static_cast<float>(0x01000000u);
            return unit * 2.f - 1.f;
        }

        bool ActorMatchesCueListener(const Actor &actor, const AudioCueBankData &bank, const Uuid &signalActor) noexcept
        {
            if (!bank.enabled || !signalActor) {
                return false;
            }
            if (bank.listenSelf && actor.GetUuid() == signalActor) {
                return true;
            }
            if (bank.listenActor && bank.listenActor == signalActor) {
                return true;
            }
            if (bank.listenParentActor) {
                const auto *tr   = actor.GetComponent<TransformComponent>();
                const auto *pTr  = tr ? tr->GetParent() : nullptr;
                uint32_t    hops = 0u;
                while (pTr != nullptr && hops < 16u) {
                    const Actor *pActor = pTr->GetActor();
                    if (pActor != nullptr && pActor->GetUuid() == signalActor) {
                        return true;
                    }
                    pTr = pTr->GetParent();
                    ++hops;
                }
            }
            return false;
        }
    } // namespace

    class AudioWorldBindings : public Singleton<AudioWorldBindings> {
    public:
        std::unordered_map<World *, AudioSystem *> systems;
    };

    AudioSystem *AudioSystem::Find(World &world)
    {
        const auto &bindings = AudioWorldBindings::Get()->systems;
        const auto  found    = bindings.find(&world);
        return found != bindings.end() && world.GetSubSystem(Name(NAME.data())) == found->second ? found->second : nullptr;
    }

    struct AudioWorldState {
        std::vector<AudioSystem *> systems;
        bool                       stopped = false;
    };

    AudioWorldHost::AudioWorldHost() : state(std::make_shared<AudioWorldState>())
    {
    }

    AudioWorldHost::~AudioWorldHost()
    {
        Drain();
    }

    std::unique_ptr<AudioSystem> AudioWorldHost::CreateSystem()
    {
        return state->stopped ? nullptr : std::unique_ptr<AudioSystem>(new AudioSystem(state));
    }

    void AudioWorldHost::Drain()
    {
        state->stopped = true;
        for (auto *system : state->systems) {
            system->Stop();
        }
    }

    AudioSystem::AudioSystem() = default;

    AudioSystem::AudioSystem(std::shared_ptr<AudioWorldState> inState) : state(std::move(inState))
    {
        state->systems.push_back(this);
    }

    AudioSystem::~AudioSystem()
    {
        if (world != nullptr) {
            OnDetachFromWorld(*world);
        } else {
            Stop();
        }
        if (state) {
            std::erase(state->systems, this);
        }
    }

    AudioSource *AudioSystem::Play(AudioClip *clip, const AudioPlaybackDesc &desc)
    {
        if (engine == nullptr) {
            return nullptr;
        }

        auto *source = engine->CreateSource();
        if (source == nullptr) {
            return nullptr;
        }

        source->SetClip(clip);
        source->SetVolume(desc.volume);
        source->SetPitch(desc.pitch);
        source->SetLoop(desc.loop);
        source->SetSpatialBlend(desc.spatialBlend);
        source->SetAttenuation(desc.attenuation, desc.minDistance, desc.maxDistance);
        source->SetDopplerFactor(desc.dopplerFactor);
        source->SetPosition(desc.position);
        source->SetVelocity(desc.velocity);
        if (!desc.bus.empty()) {
            source->SetBus(engine->GetBus(desc.bus));
        }

        sources.push_back({CounterPtr<AudioClip>(clip), std::unique_ptr<AudioSource>(source), {}});
        source->Play();
        return source;
    }

    void AudioSystem::RegisterRuntimeClip(const Uuid &id, CounterPtr<AudioClip> clip)
    {
        if (id && clip) {
            runtimeClips[id] = std::move(clip);
        }
    }

    void AudioSystem::UnregisterRuntimeClip(const Uuid &id)
    {
        runtimeClips.erase(id);
    }

    void AudioSystem::OnAttachToWorld(World &inWorld)
    {
        if (inWorld.GetSubSystem(Name(NAME.data())) != this || !AudioWorldBindings::Get()->systems.emplace(&inWorld, this).second) {
            LOG_E("AudioSystem", "AudioSystem must own the world's Audio subsystem slot.");
            stopped = true;
            return;
        }
        world  = &inWorld;
        engine = !stopped && (!state || !state->stopped) ? AudioRegistry::Get()->GetEngine() : nullptr;
        signalBinder.Bind(this, &inWorld);
    }

    void AudioSystem::OnDetachFromWorld(World &inWorld)
    {
        signalBinder.Reset();
        Stop();
        auto      &bindings = AudioWorldBindings::Get()->systems;
        const auto found    = bindings.find(&inWorld);
        if (found != bindings.end() && found->second == this) {
            bindings.erase(found);
        }
        world = nullptr;
    }

    void AudioSystem::OnWorldReset(World &)
    {
        for (auto &v : stateVoices) {
            if (v.source) {
                v.source->Stop();
            }
        }
        stateVoices.clear();
        sources.clear();
        cueLastTriggerTime.clear();
        elapsedSeconds = 0.0;
    }

    void AudioSystem::Stop()
    {
        signalBinder.Reset();
        if (world != nullptr) {
            for (const auto &actor : world->GetActors()) {
                if (auto *component = actor->GetComponent<AudioSourceComponent>(); component != nullptr) {
                    component->ReleasePlayback();
                }
                if (auto *cueBank = actor->GetComponent<AudioCueBankComponent>(); cueBank != nullptr) {
                    cueBank->ReleaseCachedClips();
                }
            }
        }
        for (auto &v : stateVoices) {
            if (v.source) {
                v.source->Stop();
            }
        }
        stateVoices.clear();
        sources.clear();
        cueLastTriggerTime.clear();
        runtimeClips.clear();
        engine  = nullptr;
        stopped = true;
    }

    void AudioSystem::StartSimulation()
    {
        if (world == nullptr || stopped) {
            return;
        }
        for (const auto &actor : world->GetActors()) {
            if (auto *component = actor->GetComponent<AudioSourceComponent>(); component != nullptr) {
                component->OnSimulationStart();
            }
            if (auto *cueBank = actor->GetComponent<AudioCueBankComponent>(); cueBank != nullptr) {
                cueBank->PollClipAssets();
            }
        }
    }

    void AudioSystem::StopSimulation()
    {
        if (world != nullptr) {
            for (const auto &actor : world->GetActors()) {
                if (auto *component = actor->GetComponent<AudioSourceComponent>(); component != nullptr) {
                    component->OnSimulationStop();
                }
            }
        }
        for (auto &v : stateVoices) {
            if (v.source) {
                v.source->Stop();
            }
        }
        stateVoices.clear();
        sources.clear();
        cueLastTriggerTime.clear();
    }

    void AudioSystem::ReclaimFinishedSources()
    {
        std::erase_if(sources, [](const PlayingSource &entry) { return !entry.source || !entry.source->IsPlaying(); });
        std::erase_if(stateVoices, [](const TrackedStateVoice &entry) { return !entry.source || !entry.source->IsPlaying(); });
    }

    void AudioSystem::Tick(float time)
    {
        if (world == nullptr) {
            return;
        }
        if (std::isfinite(time) && time > 0.f) {
            elapsedSeconds += static_cast<double>(time);
        }

        ReclaimFinishedSources();
        UpdateListener(*world);

        for (const auto &actor : world->GetActors()) {
            if (auto *component = actor->GetComponent<AudioSourceComponent>(); component != nullptr) {
                component->PollClipAsset();
                component->SyncTransform();
            }
            if (auto *cueBank = actor->GetComponent<AudioCueBankComponent>(); cueBank != nullptr) {
                cueBank->PollClipAssets();
            }
        }
    }

    void AudioSystem::OnWorldSignal(const WorldSignal &signal)
    {
        if (world == nullptr || engine == nullptr || stopped || signal.name.Empty()) {
            return;
        }

        const Name  phase       = signal.Get<Name>(Name("phase"));
        const bool  isStateBegin = (phase == Name("StateBegin"));
        const bool  isStateTick  = (phase == Name("StateTick"));
        const bool  isStateEnd   = (phase == Name("StateEnd"));
        const bool  isInstant    = phase.Empty() || phase == Name("Instant");
        const Uuid  stateId      = signal.Get<Uuid>(Name("stateId"));
        const auto *sigTransform = signal.Find<Transform>(Name("transform"));
        const Vector3 sigVel     = signal.Get<Vector3>(Name("velocity"), VEC3_ZERO);
        const float   sigInt     = signal.Get<float>(Name("intensity"), 1.f);

        // Update or terminate already-tracked state voices regardless of simulation flag so StateEnd always cleans up.
        if (isStateTick) {
            if (!stateId) {
                return;
            }
            for (auto &voice : stateVoices) {
                if (voice.stateInstanceId != stateId || !voice.source) {
                    continue;
                }
                if (voice.followStateTransform && sigTransform != nullptr) {
                    voice.source->SetPosition(sigTransform->translation);
                    voice.source->SetVelocity(sigVel);
                }
                if (voice.scaleVolumeByIntensity && std::isfinite(sigInt)) {
                    voice.source->SetVolume(std::max(0.f, voice.baseVolume * std::clamp(sigInt, 0.f, 2.f)));
                }
            }
            return;
        }
        if (isStateEnd) {
            if (!stateId) {
                return;
            }
            std::erase_if(stateVoices, [&](TrackedStateVoice &voice) {
                if (voice.stateInstanceId != stateId) {
                    return false;
                }
                if (voice.stopOnStateEnd && voice.source) {
                    voice.source->Stop();
                }
                return voice.stopOnStateEnd;
            });
            return;
        }

        if (!world->IsSimulating()) {
            return;
        }
        if (!isInstant && !isStateBegin) {
            return;
        }

        ReclaimFinishedSources();
        const std::string_view tagStr = signal.name.GetStr();

        for (const auto &actorPtr : world->GetActors()) {
            Actor *actor = actorPtr.get();
            if (actor == nullptr) {
                continue;
            }
            auto *bankComp = actor->GetComponent<AudioCueBankComponent>();
            if (bankComp == nullptr || !ActorMatchesCueListener(*actor, bankComp->GetData(), signal.actor)) {
                continue;
            }
            bankComp->PollClipAssets();

            const auto &cues = bankComp->GetCues();
            for (uint32_t cueIdx = 0u; cueIdx < static_cast<uint32_t>(cues.size()); ++cueIdx) {
                const auto &cue = cues[cueIdx];
                if (cue.signalTag != tagStr) {
                    continue;
                }

                const CueKey key{actor->GetUuid(), cueIdx};
                if (cue.cooldownSeconds > 0.f) {
                    const auto lastIt = cueLastTriggerTime.find(key);
                    if (lastIt != cueLastTriggerTime.end() && (elapsedSeconds - lastIt->second) < static_cast<double>(cue.cooldownSeconds)) {
                        continue;
                    }
                }

                if (cue.maxConcurrent > 0u) {
                    uint32_t activeCount = 0u;
                    for (const auto &s : sources) {
                        if (s.cueKey == key && s.source && s.source->IsPlaying()) {
                            ++activeCount;
                        }
                    }
                    for (const auto &v : stateVoices) {
                        if (v.cueKey == key && v.source && v.source->IsPlaying()) {
                            ++activeCount;
                        }
                    }
                    if (activeCount >= cue.maxConcurrent) {
                        continue;
                    }
                }

                if (!cue.clip) {
                    continue;
                }
                AudioClip *resolvedClip = nullptr;
                if (const auto rtIt = runtimeClips.find(cue.clip.GetId()); rtIt != runtimeClips.end()) {
                    resolvedClip = rtIt->second.Get();
                } else {
                    resolvedClip = bankComp->FindLoadedClip(cue.clip.GetId());
                }
                if (resolvedClip == nullptr) {
                    continue;
                }

                auto *source = engine->CreateSource();
                if (source == nullptr) {
                    continue;
                }

                const uint32_t seq     = ++triggerCounter;
                const float    volJit  = (cue.volumeVariance > 0.f) ? (SignedUnitHash(actor->GetUuid(), cueIdx, seq) * cue.volumeVariance) : 0.f;
                const float    pitJit  = (cue.pitchVariance > 0.f) ? (SignedUnitHash(actor->GetUuid(), cueIdx + 17u, seq) * cue.pitchVariance) : 0.f;
                const float    baseVol = std::max(0.f, cue.volume + volJit);
                const float    effVol  = (cue.scaleVolumeByIntensity && std::isfinite(sigInt))
                                             ? std::max(0.f, baseVol * std::clamp(sigInt, 0.f, 2.f))
                                             : baseVol;
                const float    effPit  = std::max(0.05f, cue.pitch + pitJit);
                const bool     useLoop = isStateBegin ? cue.loop : false;
                Vector3        playPos = VEC3_ZERO;
                if (sigTransform != nullptr) {
                    playPos = sigTransform->translation;
                } else if (const auto *tr = actor->GetComponent<TransformComponent>()) {
                    playPos = tr->GetWorldTransform().translation;
                }

                source->SetClip(resolvedClip);
                source->SetVolume(effVol);
                source->SetPitch(effPit);
                source->SetLoop(useLoop);
                source->SetSpatialBlend(cue.spatialBlend);
                source->SetAttenuation(cue.attenuation, cue.minDistance, cue.maxDistance);
                source->SetDopplerFactor(cue.dopplerFactor);
                source->SetPosition(playPos);
                source->SetVelocity(sigVel);
                if (!cue.bus.empty()) {
                    source->SetBus(engine->GetBus(cue.bus));
                }
                source->Play();

                cueLastTriggerTime[key] = elapsedSeconds;
                if (isStateBegin && stateId) {
                    TrackedStateVoice tracked;
                    tracked.stateInstanceId        = stateId;
                    tracked.cueKey                 = key;
                    tracked.clip                   = CounterPtr<AudioClip>(resolvedClip);
                    tracked.source                 = std::unique_ptr<AudioSource>(source);
                    tracked.baseVolume             = baseVol;
                    tracked.followStateTransform   = cue.followStateTransform;
                    tracked.stopOnStateEnd         = cue.stopOnStateEnd;
                    tracked.scaleVolumeByIntensity = cue.scaleVolumeByIntensity;
                    stateVoices.push_back(std::move(tracked));
                } else {
                    sources.push_back({CounterPtr<AudioClip>(resolvedClip), std::unique_ptr<AudioSource>(source), key});
                }
            }
        }
    }

    void AudioSystem::UpdateListener(World &inWorld)
    {
        if (engine == nullptr) {
            return;
        }

        auto *listener = engine->GetListener();
        if (listener == nullptr) {
            return;
        }

        for (const auto &actor : inWorld.GetActors()) {
            auto *component = actor->GetComponent<AudioListenerComponent>();
            if (component == nullptr || !component->IsActive()) {
                continue;
            }

            auto *transform = actor->GetComponent<TransformComponent>();
            if (transform == nullptr) {
                continue;
            }

            const auto &worldTrans = transform->GetWorldTransform();
            listener->SetPosition(worldTrans.translation);
            listener->SetOrientation(worldTrans.rotation * Vector3(0.f, 0.f, 1.f), worldTrans.rotation * Vector3(0.f, 1.f, 0.f));
            return;
        }
    }

} // namespace sky
