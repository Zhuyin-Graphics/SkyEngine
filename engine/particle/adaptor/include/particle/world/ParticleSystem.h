#pragma once

#include <core/event/Event.h>
#include <framework/asset/Asset.h>
#include <framework/world/World.h>
#include <framework/world/WorldSignal.h>
#include <particle/ParticleCompiled.h>
#include <particle/ParticleGpuContract.h>
#include <particle/ParticleKernels.h>
#include <particle/ParticlePool.h>
#include <particle/ParticleRenderTypes.h>
#include <particle/ParticleView.h>
#include <particle/world/ParticleComponent.h>
#include <particle/world/ParticleCueComponent.h>
#include <particle/world/ParticleWorldConfig.h>

#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace sky::particle {

    class ParticleEffectAsset;

    class ParticleSystem final : public IWorldSubSystem, public IWorldSignalListener {
    public:
        ~ParticleSystem() override;

        static constexpr std::string_view NAME = "Particle";

        WorldSubSystemSchedule GetTickSchedule() const override
        {
            return {Name("Effect"), {Name("Pose")}, {}, 0};
        }

        void OnAttachToWorld(World &world) override;
        void OnDetachFromWorld(World &world) override;
        void OnWorldReset(World &world) override;
        void StartSimulation() override;
        void StopSimulation() override;
        void Tick(float time) override;
        void OnWorldSignal(const WorldSignal &signal) override;

        uint32_t                                        GetActiveParticleCount() const;
        uint32_t                                        GetActiveCueInstanceCount() const noexcept;
        bool                                            SetConfig(const ParticleWorldConfig &value);
        const std::string                              &GetLastError() const;
        std::vector<ParticleRuntimeInstanceTelemetry>   CollectRuntimeTelemetry() const;

    private:
        struct InstanceKey {
            Uuid actor;
            Uuid view;
            bool operator==(const InstanceKey &) const = default;
        };
        struct InstanceHash {
            size_t operator()(const InstanceKey &key) const
            {
                return std::hash<Uuid>{}(key.actor) ^ (std::hash<Uuid>{}(key.view) << 1);
            }
        };
        struct EmitterSlot {
            std::shared_ptr<const CompiledEmitterProgram> program;
            Uuid                                          runtimeInstanceId;
            ParticleSimTarget                             actualSimTarget = ParticleSimTarget::CPU;
            std::string                                   fallbackReason;
            EmitterRuntimeState                           state;
            CpuParticlePool                               pool;
            EmitterStepOutput                             lastStep;
            std::vector<GpuParticleEvent>                 emittedEvents;
            std::vector<GpuSubEmitterLink>                incomingSubEmitters;
            uint32_t                                      lastEffectiveBudget    = 0u;
            bool                                          lastBudgetStarved      = false;
            float                                         lastCpuSimMs           = 0.f;
            float                                         gpuMaxParticleLifetime = 1.f;
            float                                         gpuDrainRemaining      = 0.f;
            ParticleEmitterLifecycleState                 prevLifecycle          = ParticleEmitterLifecycleState::INACTIVE;
            uint32_t                                      prevLoopIndex          = 0u;
            bool                                          hasPrevLifecycle       = false;
            std::vector<Uuid>                             activeSignalStateIds;
            std::vector<double>                           signalLastTriggerTime;
        };
        struct Instance {
            Uuid                                        actorUuid;
            std::string                                 actorName;
            Uuid                                        attachment;
            Uuid                                        view;
            ParticleComponentData                       config;
            ParticleLodPolicy                           lod;
            std::shared_ptr<Asset<ParticleEffectAsset>> asset;
            uint64_t                                    effectGeneration = 0u;
            uint64_t                                    systemHash       = 0u;
            std::vector<ParticleUserParamDesc>          userParamDefs;
            std::vector<ParticleUserParamValue>         resolvedUserParams;
            std::vector<EmitterSlot>                    emitters;
            std::vector<uint32_t>                       emitterOrder; // Topological parent-before-child order for sub-emitters.
            Uuid                                        productInstance;
            uint64_t                                    previewRevision = 0u;
            Matrix4                                     transform       = Matrix4::Identity();
            std::string                                 error;
            bool                                        pending       = false;
            bool                                        seen          = false;
            bool                                        culled        = false;
            bool                                        previewActive = false;
            float                                       rateScale     = 1.f;
        };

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
        struct CueSpawnedInstance {
            CueKey          cueKey;
            Uuid            stateInstanceId;
            ParticleCueMode mode                 = ParticleCueMode::BurstAtSignal;
            Transform       localOffset;
            bool            followStateTransform = true;
            bool            scaleRateByIntensity = false;
            float           baseRateScale        = 1.f;
            float           remainingTime        = 0.5f;
            bool            draining             = false;
            Instance        instance;
        };
        struct ToggledActorState {
            Uuid stateInstanceId;
            Uuid actorUuid;
        };

        void                                 Reconcile(World &world, std::span<const ParticleViewInfo> views);
        void                                 RequestInstance(Instance &instance);
        void                                 PollInstance(Instance &instance);
        bool                                 ApplySystem(Instance &instance, const CompiledParticleSystem &compiled);
        void                                 ResolveUserParams(Instance &instance) const;
        void                                 SimulateInstance(Instance &instance, std::span<const ParticleViewInfo> views, float time,
                                                              uint32_t &remainingCpu, uint32_t &remainingGpu, bool draining = false);
        void                                 EmitEmitterSignals(const Instance &instance, EmitterSlot &emitter);
        void                                 FlushInstanceActiveSignals(Instance &instance, Name endReason);
        void                                 FlushAllActiveSignals(Name endReason);
        void                                 Simulate(std::span<const ParticleViewInfo> views, float time);
        std::shared_ptr<ParticleRenderFrame> BuildFrame(const World &world, uint64_t frameRevision) const;
        void                                 Publish(World &world);

        World                                                  *world = nullptr;
        ParticleWorldConfig                                     config;
        bool                                                    running              = false;
        bool                                                    sinkAttached         = false;
        bool                                                    lastGpuCapsSupported = false;
        Uuid                                                    publishedWorld;
        uint64_t                                                              revision       = 0u;
        double                                                                elapsedSeconds = 0.0;
        std::string                                                           lastError;
        EventBinder<IWorldSignalListener>                                     signalBinder;
        std::vector<InstanceKey>                                              activeInstances;
        std::unordered_map<InstanceKey, Instance, InstanceHash>               instances;
        std::vector<CueSpawnedInstance>                                       cueInstances;
        std::vector<CueSpawnedInstance>                                       pendingCueSpawns;
        bool                                                                  inCueSimLoop = false;
        std::vector<ToggledActorState>                                        toggledActorStates;
        std::unordered_map<CueKey, double, CueKeyHash>                        cueLastTriggerTime;
        std::unordered_map<Uuid, std::pair<uint64_t, std::shared_ptr<Asset<ParticleEffectAsset>>>> cueAssetCache;
    };

} // namespace sky::particle
