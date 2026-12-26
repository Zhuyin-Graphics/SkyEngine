#include <particle/world/ParticleSystem.h>

#include <core/hash/Fnv1a.h>
#include <framework/asset/AssetManager.h>
#include <framework/interface/Interface.h>
#include <framework/world/TransformComponent.h>
#include <particle/ParticleOps.h>
#include <particle/ParticleTypes.h>
#include <particle/ParticleView.h>
#include <particle/assets/ParticlePreviewEffectRegistry.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <limits>
#include <memory>
#include <span>

namespace sky::particle {
    namespace {
        uint32_t SeedFrom(const Uuid &id)
        {
            uint32_t hash = FNVOffsetBias32;
            for (const auto word : id.u32) {
                hash = Fnv1a32Step(hash, word);
            }
            return hash ? hash : 1u;
        }

        Vector3 TransformPosition(const Matrix4 &matrix, const Vector3 &position)
        {
            const auto value = matrix * Vector4{position.x, position.y, position.z, 1.f};
            return {value.x, value.y, value.z};
        }

        bool IsFiniteMatrix(const Matrix4 &m) noexcept
        {
            for (const float v : m.v) {
                if (!std::isfinite(v))
                    return false;
            }
            return true;
        }

        ParticleGpuCapabilities QueryGpuCapabilities() noexcept
        {
            if (const auto *provider = Interface<IParticleGpuCapabilityProvider>::Get()->GetApi())
                return provider->GetCapabilities();
            return {};
        }

        std::vector<uint32_t> BuildTopologicalOrder(const std::vector<CompiledEmitterProgram> &emitters)
        {
            const uint32_t        n = static_cast<uint32_t>(emitters.size());
            std::vector<uint32_t> indegree(n, 0u);
            for (const auto &e : emitters) {
                for (const auto &s : e.subEmitters) {
                    if (s.targetEmitterIndex < n)
                        ++indegree[s.targetEmitterIndex];
                }
            }
            std::vector<uint32_t> order;
            order.reserve(n);
            std::vector<uint8_t> emitted(n, 0u);
            for (uint32_t iter = 0u; iter < n; ++iter) {
                bool progressed = false;
                for (uint32_t i = 0u; i < n; ++i) {
                    if (!emitted[i] && indegree[i] == 0u) {
                        emitted[i] = 1u;
                        order.push_back(i);
                        for (const auto &s : emitters[i].subEmitters) {
                            if (s.targetEmitterIndex < n && indegree[s.targetEmitterIndex] > 0u)
                                --indegree[s.targetEmitterIndex];
                        }
                        progressed = true;
                        break;
                    }
                }
                if (!progressed)
                    break;
            }
            for (uint32_t i = 0u; i < n; ++i) {
                if (!emitted[i])
                    order.push_back(i);
            }
            return order;
        }

        void TrimPoolExcess(CpuParticlePool &pool, uint32_t maxAlive)
        {
            while (pool.aliveCount > maxAlive && !pool.alive.empty())
                pool.KillAliveIndex(pool.alive.size() - 1u);
        }

        float ComputeEmitterMaxLifetime(const CompiledEmitterProgram &program, std::span<const Vector4> dynamicArena = {}) noexcept
        {
            float maxLife = 0.f;
            bool  found   = false;
            if (program.spawnOpOffset > program.opStream.size())
                return 1.f;
            const size_t opCount = std::min<size_t>(program.spawnOpCount, program.opStream.size() - program.spawnOpOffset);
            const auto   arena   = std::span<const Vector4>{program.paramArena};
            for (size_t i = 0u; i < opCount; ++i) {
                const auto &op = program.opStream[program.spawnOpOffset + i];
                if (op.opCode != static_cast<uint32_t>(ParticleOpCode::INIT_ATTRIBUTES))
                    continue;
                GpuInitAttributesParams cfg;
                if (!ReadGpuParamBlock(arena, op.paramOffset, cfg))
                    continue;
                float          life    = std::max(cfg.lifetimeSizeRange.x, cfg.lifetimeSizeRange.y);
                const uint32_t dynMask = (op.flags >> GPU_OP_DYN_MASK_SHIFT) & 0xfu;
                if ((dynMask & 1u) != 0u && op.dynamicSlot != INVALID_PARTICLE_SLOT && op.dynamicSlot < dynamicArena.size())
                    life = std::max(life, dynamicArena[op.dynamicSlot].x);
                if (std::isfinite(life) && life > 0.f) {
                    maxLife = std::max(maxLife, life);
                    found   = true;
                }
            }
            return found ? std::clamp(maxLife, 0.05f, 60.f) : 1.f;
        }

        bool ActorMatchesParticleCue(const Actor &actor, const ParticleCueBankData &bank, const Uuid &signalActor) noexcept
        {
            if (!bank.enabled || !signalActor)
                return false;
            if (bank.listenSelf && actor.GetUuid() == signalActor)
                return true;
            if (bank.listenActor && bank.listenActor == signalActor)
                return true;
            if (bank.listenParentActor) {
                const auto *tr   = actor.GetComponent<TransformComponent>();
                const auto *pTr  = tr ? tr->GetParent() : nullptr;
                uint32_t    hops = 0u;
                while (pTr != nullptr && hops < 16u) {
                    const Actor *pActor = pTr->GetActor();
                    if (pActor != nullptr && pActor->GetUuid() == signalActor)
                        return true;
                    pTr = pTr->GetParent();
                    ++hops;
                }
            }
            return false;
        }
    } // namespace

    ParticleSystem::~ParticleSystem()
    {
        signalBinder.Reset();
        FlushAllActiveSignals(Name("Detached"));
    }

    void ParticleSystem::OnAttachToWorld(World &inWorld)
    {
        world          = &inWorld;
        running        = false;
        elapsedSeconds = 0.0;
        instances.clear();
        activeInstances.clear();
        cueInstances.clear();
        pendingCueSpawns.clear();
        toggledActorStates.clear();
        cueLastTriggerTime.clear();
        cueAssetCache.clear();
        ParticleRuntimeTelemetryRegistry::Get()->RegisterWorld(inWorld.GetRuntimeId(), [this]() { return CollectRuntimeTelemetry(); });
        signalBinder.Bind(this, &inWorld);
    }

    void ParticleSystem::OnDetachFromWorld(World &inWorld)
    {
        FlushAllActiveSignals(Name("Detached"));
        signalBinder.Reset();
        ParticleRuntimeTelemetryRegistry::Get()->UnregisterWorld(inWorld.GetRuntimeId());
        if (sinkAttached) {
            if (auto *sink = Interface<IParticleRenderSink>::Get()->GetApi())
                sink->RemoveWorld(publishedWorld);
            sinkAttached = false;
        }
        instances.clear();
        activeInstances.clear();
        cueInstances.clear();
        pendingCueSpawns.clear();
        toggledActorStates.clear();
        cueLastTriggerTime.clear();
        cueAssetCache.clear();
        world = nullptr;
    }

    void ParticleSystem::StartSimulation()
    {
        running = true;
    }

    void ParticleSystem::OnWorldReset(World &)
    {
        FlushAllActiveSignals(Name("Reset"));
        if (sinkAttached) {
            if (auto *sink = Interface<IParticleRenderSink>::Get()->GetApi())
                sink->RemoveWorld(publishedWorld);
            sinkAttached = false;
        }
        instances.clear();
        activeInstances.clear();
        cueInstances.clear();
        pendingCueSpawns.clear();
        toggledActorStates.clear();
        cueLastTriggerTime.clear();
        cueAssetCache.clear();
        elapsedSeconds = 0.0;
    }

    void ParticleSystem::StopSimulation()
    {
        running = false;
        FlushAllActiveSignals(Name("Reset"));
        if (world && sinkAttached) {
            if (auto *sink = Interface<IParticleRenderSink>::Get()->GetApi())
                sink->RemoveWorld(publishedWorld);
            sinkAttached = false;
        }
        instances.clear();
        activeInstances.clear();
        cueInstances.clear();
        pendingCueSpawns.clear();
        toggledActorStates.clear();
        cueLastTriggerTime.clear();
        cueAssetCache.clear();
    }

    bool ParticleSystem::SetConfig(const ParticleWorldConfig &value)
    {
        if (!ValidateParticleWorldConfig(value, lastError))
            return false;
        config = value;
        return true;
    }

    const std::string &ParticleSystem::GetLastError() const
    {
        return lastError;
    }

    void ParticleSystem::Tick(float time)
    {
        if (!world)
            return;
        if (!running || !config.simulate) {
            if (sinkAttached) {
                if (auto *sink = Interface<IParticleRenderSink>::Get()->GetApi())
                    sink->RemoveWorld(publishedWorld);
                sinkAttached = false;
            }
            return;
        }
        std::vector<ParticleViewInfo> views;
        if (auto *provider = Interface<IParticleViewProvider>::Get()->GetApi())
            views = provider->GetViews(world->GetRuntimeId());
        if (views.size() > MAX_PARTICLE_VIEWS_PER_WORLD || std::any_of(views.begin(), views.end(), [](const auto &view) {
                return !view.valid || !std::isfinite(view.position.x) || !std::isfinite(view.position.y) || !std::isfinite(view.position.z);
            })) {
            lastError = "Particle view list is invalid or exceeds " + std::to_string(MAX_PARTICLE_VIEWS_PER_WORLD) + " views";
            if (sinkAttached) {
                if (auto *sink = Interface<IParticleRenderSink>::Get()->GetApi())
                    sink->RemoveWorld(publishedWorld);
                sinkAttached = false;
            }
            return;
        }
        for (size_t i = 0; i < views.size(); ++i) {
            for (size_t j = 0; j < i; ++j) {
                if (views[i].id == views[j].id) {
                    lastError = "Duplicate Particle view identity";
                    if (sinkAttached) {
                        if (auto *sink = Interface<IParticleRenderSink>::Get()->GetApi())
                            sink->RemoveWorld(publishedWorld);
                        sinkAttached = false;
                    }
                    return;
                }
            }
        }
        if (std::isfinite(time) && time > 0.f) {
            elapsedSeconds += static_cast<double>(time);
        }
        Reconcile(*world, views);
        Simulate(views, time);
        Publish(*world);
    }

    void ParticleSystem::FlushInstanceActiveSignals(Instance &instance, Name endReason)
    {
        if (world == nullptr)
            return;
        for (auto &emitter : instance.emitters) {
            if (!emitter.program || emitter.activeSignalStateIds.empty())
                continue;
            const size_t count = std::min(emitter.activeSignalStateIds.size(), emitter.program->signals.size());
            for (size_t i = 0u; i < count; ++i) {
                if (!emitter.activeSignalStateIds[i])
                    continue;
                const auto &rule = emitter.program->signals[i];
                Transform   xform;
                xform.translation = TransformPosition(instance.transform, {});
                WorldSignal sig;
                sig.actor  = instance.actorUuid;
                sig.source = Name(NAME.data());
                sig.name   = rule.tag;
                sig.params.reserve(6u);
                sig.Set(Name("phase"), Name("StateEnd"));
                sig.Set(Name("endReason"), endReason);
                sig.Set(Name("stateId"), emitter.activeSignalStateIds[i]);
                sig.Set(Name("transform"), xform);
                sig.Set(Name("intensity"), 0.f);
                if (!rule.payloadJson.empty()) {
                    sig.Set(Name("payload"), rule.payloadJson);
                }
                emitter.activeSignalStateIds[i] = {};
                world->DispatchSignal(sig);
            }
        }
    }

    void ParticleSystem::FlushAllActiveSignals(Name endReason)
    {
        for (auto &[key, inst] : instances)
            FlushInstanceActiveSignals(inst, endReason);
        const bool prevLoop = inCueSimLoop;
        inCueSimLoop        = true;
        for (size_t i = 0; i < cueInstances.size(); ++i)
            FlushInstanceActiveSignals(cueInstances[i].instance, endReason);
        inCueSimLoop = prevLoop;
    }

    void ParticleSystem::EmitEmitterSignals(const Instance &instance, EmitterSlot &emitter)
    {
        if (world == nullptr || !emitter.program || emitter.program->signals.empty())
            return;

        const auto &rules = emitter.program->signals;
        if (emitter.activeSignalStateIds.size() != rules.size())
            emitter.activeSignalStateIds.assign(rules.size(), Uuid{});
        if (emitter.signalLastTriggerTime.size() != rules.size())
            emitter.signalLastTriggerTime.assign(rules.size(), -1e9);

        const auto     currLife    = emitter.state.lifecycleState;
        const uint32_t currLoop    = emitter.state.loopIndex;
        const bool     isActiveNow = (currLife == ParticleEmitterLifecycleState::ACTIVE || currLife == ParticleEmitterLifecycleState::COMPLETING);
        const bool     wasActive   = emitter.hasPrevLifecycle &&
                                     (emitter.prevLifecycle == ParticleEmitterLifecycleState::ACTIVE ||
                                      emitter.prevLifecycle == ParticleEmitterLifecycleState::COMPLETING);
        const Vector3 emitterPos = TransformPosition(instance.transform, {});
        const Vector3 emitterVel = {emitter.lastStep.header.emitterVelocityDt.x, emitter.lastStep.header.emitterVelocityDt.y,
                                    emitter.lastStep.header.emitterVelocityDt.z};

        const auto makeBase = [&](const CompiledSignalRule &rule) {
            Transform xform;
            xform.translation = emitterPos;
            WorldSignal sig;
            sig.actor  = instance.actorUuid;
            sig.source = Name(NAME.data());
            sig.name   = rule.tag;
            sig.params.reserve(7u);
            sig.Set(Name("transform"), xform);
            sig.Set(Name("velocity"), emitterVel);
            sig.Set(Name("intensity"), rule.intensityScale);
            if (!rule.payloadJson.empty()) {
                sig.Set(Name("payload"), rule.payloadJson);
            }
            return sig;
        };

        const auto cooldownReady = [&](size_t idx, float minInterval) {
            return minInterval <= 0.f || (elapsedSeconds - emitter.signalLastTriggerTime[idx]) >= static_cast<double>(minInterval);
        };

        for (size_t rIdx = 0u; rIdx < rules.size(); ++rIdx) {
            const auto &rule = rules[rIdx];
            switch (rule.trigger) {
            case ParticleSignalTrigger::ON_EMITTER_START:
                if (isActiveNow && !wasActive && cooldownReady(rIdx, rule.minIntervalSeconds)) {
                    WorldSignal sig = makeBase(rule);
                    emitter.signalLastTriggerTime[rIdx] = elapsedSeconds;
                    world->DispatchSignal(sig);
                }
                break;

            case ParticleSignalTrigger::ON_EMITTER_LOOP:
                if (emitter.hasPrevLifecycle && currLoop > emitter.prevLoopIndex && cooldownReady(rIdx, rule.minIntervalSeconds)) {
                    WorldSignal sig = makeBase(rule);
                    emitter.signalLastTriggerTime[rIdx] = elapsedSeconds;
                    world->DispatchSignal(sig);
                }
                break;

            case ParticleSignalTrigger::ON_EMITTER_COMPLETE:
                if (currLife == ParticleEmitterLifecycleState::COMPLETE && emitter.prevLifecycle != ParticleEmitterLifecycleState::COMPLETE) {
                    WorldSignal sig = makeBase(rule);
                    emitter.signalLastTriggerTime[rIdx] = elapsedSeconds;
                    world->DispatchSignal(sig);
                }
                break;

            case ParticleSignalTrigger::EMITTER_ACTIVE_STATE: {
                float normIntensity = 1.f;
                if (emitter.actualSimTarget == ParticleSimTarget::CPU && rule.referenceCount > 0u && emitter.pool.aliveCount > 0u) {
                    normIntensity = std::clamp(static_cast<float>(emitter.pool.aliveCount) / static_cast<float>(rule.referenceCount), 0.f, 1.f);
                }
                if (isActiveNow) {
                    WorldSignal sig = makeBase(rule);
                    sig.Set(Name("intensity"), normIntensity * rule.intensityScale);
                    sig.Set(Name("normalizedTime"), emitter.lastStep.header.timing.x);
                    if (!emitter.activeSignalStateIds[rIdx]) {
                        emitter.activeSignalStateIds[rIdx] = Uuid::Create();
                        sig.Set(Name("phase"), Name("StateBegin"));
                    } else {
                        sig.Set(Name("phase"), Name("StateTick"));
                    }
                    sig.Set(Name("stateId"), emitter.activeSignalStateIds[rIdx]);
                    world->DispatchSignal(sig);
                } else if (emitter.activeSignalStateIds[rIdx]) {
                    WorldSignal sig = makeBase(rule);
                    sig.Set(Name("phase"), Name("StateEnd"));
                    sig.Set(Name("endReason"), Name("Completed"));
                    sig.Set(Name("stateId"), emitter.activeSignalStateIds[rIdx]);
                    sig.Set(Name("intensity"), 0.f);
                    emitter.activeSignalStateIds[rIdx] = {};
                    world->DispatchSignal(sig);
                }
                break;
            }

            case ParticleSignalTrigger::ON_BURST:
                if (emitter.lastStep.burstSpawnCount > 0u && cooldownReady(rIdx, rule.minIntervalSeconds)) {
                    WorldSignal sig = makeBase(rule);
                    sig.Set(Name("intensity"),
                            std::clamp(static_cast<float>(emitter.lastStep.burstSpawnCount) /
                                           static_cast<float>(std::max(1u, rule.referenceCount)),
                                       0.f, 1.f) *
                                rule.intensityScale);
                    emitter.signalLastTriggerTime[rIdx] = elapsedSeconds;
                    world->DispatchSignal(sig);
                }
                break;

            case ParticleSignalTrigger::ON_PARTICLE_BIRTH:
            case ParticleSignalTrigger::ON_PARTICLE_DEATH:
            case ParticleSignalTrigger::ON_PARTICLE_COLLIDE: {
                if (emitter.actualSimTarget != ParticleSimTarget::CPU || emitter.emittedEvents.empty() ||
                    !cooldownReady(rIdx, rule.minIntervalSeconds)) {
                    break;
                }
                uint32_t wantTrigger = static_cast<uint32_t>(ParticleEventTrigger::ON_BIRTH);
                if (rule.trigger == ParticleSignalTrigger::ON_PARTICLE_DEATH)
                    wantTrigger = static_cast<uint32_t>(ParticleEventTrigger::ON_DEATH);
                else if (rule.trigger == ParticleSignalTrigger::ON_PARTICLE_COLLIDE)
                    wantTrigger = static_cast<uint32_t>(ParticleEventTrigger::ON_COLLIDE);

                std::vector<const GpuParticleEvent *> matched;
                for (const auto &ev : emitter.emittedEvents) {
                    if (ev.trigger == wantTrigger)
                        matched.push_back(&ev);
                }
                if (matched.empty())
                    break;

                emitter.signalLastTriggerTime[rIdx] = elapsedSeconds;
                const uint32_t maxEmit              = std::max(1u, rule.maxSignalsPerFrame);
                if (rule.aggregation == ParticleSignalAggregation::CENTROID) {
                    Vector3 sumPos = VEC3_ZERO;
                    Vector3 sumVel = VEC3_ZERO;
                    for (const auto *ev : matched) {
                        sumPos = sumPos + Vector3{ev->positionSize.x, ev->positionSize.y, ev->positionSize.z};
                        sumVel = sumVel + Vector3{ev->velocityAge.x, ev->velocityAge.y, ev->velocityAge.z};
                    }
                    const float invN = 1.f / static_cast<float>(matched.size());
                    Transform   cTr;
                    cTr.translation = sumPos * invN;
                    WorldSignal sig = makeBase(rule);
                    sig.Set(Name("transform"), cTr);
                    sig.Set(Name("velocity"), sumVel * invN);
                    sig.Set(Name("intensity"),
                            std::clamp(static_cast<float>(matched.size()) / static_cast<float>(std::max(1u, rule.referenceCount)), 0.f, 1.f) *
                                rule.intensityScale);
                    world->DispatchSignal(sig);
                } else {
                    if (rule.aggregation == ParticleSignalAggregation::MAX_SPEED) {
                        std::sort(matched.begin(), matched.end(), [](const GpuParticleEvent *a, const GpuParticleEvent *b) {
                            const float sa = a->velocityAge.x * a->velocityAge.x + a->velocityAge.y * a->velocityAge.y +
                                             a->velocityAge.z * a->velocityAge.z;
                            const float sb = b->velocityAge.x * b->velocityAge.x + b->velocityAge.y * b->velocityAge.y +
                                             b->velocityAge.z * b->velocityAge.z;
                            return sa > sb;
                        });
                    }
                    const size_t emitCount = std::min<size_t>(matched.size(), maxEmit);
                    for (size_t k = 0u; k < emitCount; ++k) {
                        const auto *ev = matched[k];
                        Transform   pTr;
                        pTr.translation = {ev->positionSize.x, ev->positionSize.y, ev->positionSize.z};
                        WorldSignal sig = makeBase(rule);
                        sig.Set(Name("transform"), pTr);
                        sig.Set(Name("velocity"), Vector3{ev->velocityAge.x, ev->velocityAge.y, ev->velocityAge.z});
                        sig.Set(Name("intensity"), rule.intensityScale);
                        world->DispatchSignal(sig);
                    }
                }
                break;
            }

            case ParticleSignalTrigger::END:
                break;
            }
        }

        emitter.prevLifecycle    = currLife;
        emitter.prevLoopIndex    = currLoop;
        emitter.hasPrevLifecycle = true;
    }

    void ParticleSystem::OnWorldSignal(const WorldSignal &signal)
    {
        if (world == nullptr || signal.name.Empty())
            return;

        const Name       phase        = signal.Get<Name>(Name("phase"));
        const bool       isStateBegin = (phase == Name("StateBegin"));
        const bool       isStateTick  = (phase == Name("StateTick"));
        const bool       isStateEnd   = (phase == Name("StateEnd"));
        const bool       isInstant    = phase.Empty() || phase == Name("Instant");
        const Uuid       stateId      = signal.Get<Uuid>(Name("stateId"));
        const Transform *sigTransform = signal.Find<Transform>(Name("transform"));
        const float      sigInt       = signal.Get<float>(Name("intensity"), 1.f);

        if (isStateTick) {
            if (!stateId)
                return;
            const auto updateCue = [&](CueSpawnedInstance &cue) {
                if (cue.stateInstanceId != stateId)
                    return;
                if (cue.followStateTransform && sigTransform != nullptr) {
                    cue.instance.transform = ((*sigTransform) * cue.localOffset).ToMatrix();
                }
                if (cue.scaleRateByIntensity && std::isfinite(sigInt)) {
                    cue.instance.config.rateScale = std::max(0.f, cue.baseRateScale * std::clamp(sigInt, 0.f, 2.f));
                }
            };
            for (auto &cue : cueInstances)
                updateCue(cue);
            for (auto &cue : pendingCueSpawns)
                updateCue(cue);
            return;
        }
        if (isStateEnd) {
            if (!stateId)
                return;
            const auto endCue = [&](CueSpawnedInstance &cue) {
                if (cue.stateInstanceId == stateId) {
                    cue.draining = true;
                }
            };
            for (auto &cue : cueInstances)
                endCue(cue);
            for (auto &cue : pendingCueSpawns)
                endCue(cue);
            std::erase_if(toggledActorStates, [&](const ToggledActorState &st) {
                if (st.stateInstanceId != stateId)
                    return false;
                if (Actor *a = world->GetActorByUuid(st.actorUuid)) {
                    if (auto *pc = a->GetComponent<ParticleComponent>())
                        pc->SetAutoplay(false);
                }
                return true;
            });
            return;
        }

        if (!running || !config.simulate)
            return;
        if (!isInstant && !isStateBegin)
            return;

        if (!static_cast<bool>(TypeInfoObj<ParticleCueComponent>::Get()->RtInfo()->registeredId))
            return;

        const std::string_view tagStr = signal.name.GetStr();
        for (const auto &actorPtr : world->GetActors()) {
            Actor *actor = actorPtr.get();
            if (actor == nullptr)
                continue;
            const auto *cueComp = actor->GetComponent<ParticleCueComponent>();
            if (cueComp == nullptr || !ActorMatchesParticleCue(*actor, cueComp->GetData(), signal.actor))
                continue;

            const auto &cues = cueComp->GetCues();
            for (uint32_t cueIdx = 0u; cueIdx < static_cast<uint32_t>(cues.size()); ++cueIdx) {
                const auto &entry = cues[cueIdx];
                if (entry.signalTag != tagStr)
                    continue;

                const CueKey key{actor->GetUuid(), cueIdx};
                if (entry.cooldownSeconds > 0.f) {
                    const auto lastIt = cueLastTriggerTime.find(key);
                    if (lastIt != cueLastTriggerTime.end() &&
                        (elapsedSeconds - lastIt->second) < static_cast<double>(entry.cooldownSeconds)) {
                        continue;
                    }
                }

                if (entry.mode == ParticleCueMode::ToggleActorComponent) {
                    if (auto *pc = actor->GetComponent<ParticleComponent>()) {
                        pc->SetAutoplay(true);
                        if (entry.scaleRateByIntensity && std::isfinite(sigInt)) {
                            pc->SetRateScale(std::max(0.f, entry.rateScale * std::clamp(sigInt, 0.f, 2.f)));
                        }
                        if (isStateBegin && stateId) {
                            toggledActorStates.push_back({stateId, actor->GetUuid()});
                        }
                        cueLastTriggerTime[key] = elapsedSeconds;
                    }
                    continue;
                }

                if (!entry.effect)
                    continue;
                if (entry.maxConcurrent > 0u) {
                    uint32_t activeCount = 0u;
                    for (const auto &ci : cueInstances) {
                        if (ci.cueKey == key && !ci.draining)
                            ++activeCount;
                    }
                    for (const auto &ci : pendingCueSpawns) {
                        if (ci.cueKey == key && !ci.draining)
                            ++activeCount;
                    }
                    if (activeCount >= entry.maxConcurrent)
                        continue;
                }

                Transform baseTr;
                if (sigTransform != nullptr) {
                    baseTr = *sigTransform;
                } else if (const auto *tr = actor->GetComponent<TransformComponent>()) {
                    baseTr = tr->GetWorldTransform();
                }

                CueSpawnedInstance spawned;
                spawned.cueKey               = key;
                spawned.stateInstanceId      = isStateBegin ? stateId : Uuid{};
                spawned.mode                 = entry.mode;
                spawned.localOffset          = entry.localOffset;
                spawned.followStateTransform = entry.followStateTransform;
                spawned.scaleRateByIntensity = entry.scaleRateByIntensity;
                spawned.baseRateScale        = std::max(0.f, entry.rateScale);
                spawned.remainingTime        = std::max(0.f, entry.burstDuration);
                spawned.draining             = false;

                spawned.instance.actorUuid        = actor->GetUuid();
                spawned.instance.actorName        = actor->GetName();
                spawned.instance.attachment       = Uuid::Create();
                spawned.instance.config.effect    = entry.effect;
                spawned.instance.config.autoplay  = true;
                spawned.instance.config.visible   = true;
                spawned.instance.config.rateScale = (entry.scaleRateByIntensity && std::isfinite(sigInt))
                                                        ? std::max(0.f, entry.rateScale * std::clamp(sigInt, 0.f, 2.f))
                                                        : std::max(0.f, entry.rateScale);
                spawned.instance.transform        = (baseTr * entry.localOffset).ToMatrix();
                spawned.instance.previewActive =
                    ParticlePreviewEffectRegistry::Get()->Find(world->GetRuntimeId(), entry.effect.GetId()) != nullptr;
                RequestInstance(spawned.instance);
                PollInstance(spawned.instance);

                cueLastTriggerTime[key] = elapsedSeconds;
                if (inCueSimLoop) {
                    pendingCueSpawns.push_back(std::move(spawned));
                } else {
                    cueInstances.push_back(std::move(spawned));
                }
            }
        }
    }

    void ParticleSystem::ResolveUserParams(Instance &instance) const
    {
        instance.resolvedUserParams.resize(instance.userParamDefs.size());
        for (size_t i = 0; i < instance.userParamDefs.size(); ++i) {
            const auto &def = instance.userParamDefs[i];
            auto       &out = instance.resolvedUserParams[i];
            out.name        = def.name;
            out.type        = def.type;
            out.floatValue  = def.floatDefault;
            out.vec3Value   = def.vec3Default;
            out.colorValue  = def.colorDefault;
            out.boolValue   = def.boolDefault;
            for (const auto &ov : instance.config.userParamOverrides) {
                if (ov.name == def.name && ov.type == def.type) {
                    out = ov;
                    break;
                }
            }
        }
    }

    void ParticleSystem::Simulate(std::span<const ParticleViewInfo> views, float time)
    {
        uint32_t remainingCpu = config.maxParticles;
        uint32_t remainingGpu = config.maxGpuParticles;

        for (const auto &id : activeInstances) {
            SimulateInstance(instances.at(id), views, time, remainingCpu, remainingGpu);
        }

        const float       dt = (std::isfinite(time) && time > 0.f) ? time : 0.f;
        std::vector<bool> removeMask(cueInstances.size(), false);
        inCueSimLoop = true;
        for (size_t i = 0; i < cueInstances.size(); ++i) {
            auto &cue = cueInstances[i];
            PollInstance(cue.instance);
            SimulateInstance(cue.instance, views, time, remainingCpu, remainingGpu, cue.draining);
            if (!cue.draining && !cue.instance.pending && cue.mode == ParticleCueMode::BurstAtSignal) {
                cue.remainingTime -= dt;
                if (cue.remainingTime <= 0.f) {
                    cue.draining = true;
                }
            }

            bool anyAlive = false;
            for (const auto &em : cue.instance.emitters) {
                if (em.actualSimTarget == ParticleSimTarget::CPU) {
                    if (em.pool.aliveCount > 0u) {
                        anyAlive = true;
                        break;
                    }
                } else if (em.gpuDrainRemaining > 0.f) {
                    anyAlive = true;
                    break;
                }
            }
            if (cue.draining && !anyAlive && !cue.instance.pending) {
                FlushInstanceActiveSignals(cue.instance, Name("Completed"));
                removeMask[i] = true;
            }
        }
        inCueSimLoop = false;

        size_t writeIdx = 0u;
        for (size_t i = 0; i < cueInstances.size(); ++i) {
            if (!removeMask[i]) {
                if (writeIdx != i) {
                    cueInstances[writeIdx] = std::move(cueInstances[i]);
                }
                ++writeIdx;
            }
        }
        cueInstances.resize(writeIdx);
        for (auto &spawned : pendingCueSpawns) {
            cueInstances.push_back(std::move(spawned));
        }
        pendingCueSpawns.clear();
    }

    void ParticleSystem::SimulateInstance(Instance                         &instance,
                                          std::span<const ParticleViewInfo> views,
                                          float                             time,
                                          uint32_t                         &remainingCpu,
                                          uint32_t                         &remainingGpu,
                                          bool                              draining)
    {
        instance.culled    = false;
        instance.rateScale = 1.f;
        if (!views.empty()) {
            const auto position = TransformPosition(instance.transform, {});
            float      distance = std::numeric_limits<float>::max();
            for (const auto &view : views) {
                if (!instance.view || instance.view == view.id)
                    distance = std::min(distance, (position - view.position).Length());
            }
            const float cullDistance = std::min(instance.lod.cullDistance, config.cullDistance);
            const float lodStart     = std::min(instance.lod.startDistance, config.lodStart);
            const float lodEnd       = std::max(lodStart, std::min(instance.lod.endDistance, config.lodEnd));
            const float lodMinRate   = std::min(instance.lod.minRateScale, config.lodMinRate);
            instance.culled          = distance >= cullDistance;
            if (!instance.culled && distance > lodStart) {
                const auto range   = std::max(1.f, lodEnd - lodStart);
                const auto t       = std::min(1.f, (distance - lodStart) / range);
                instance.rateScale = lodMinRate + (1.f - lodMinRate) * (1.f - t);
            }
        }

        ResolveUserParams(instance);

        const Matrix4 invTransform = instance.transform.Inverse();
        const Matrix4 worldToEm    = IsFiniteMatrix(invTransform) ? invTransform : Matrix4::Identity();
        uint32_t      allowedCpu   = instance.config.budget ? std::min(remainingCpu, instance.config.budget) : remainingCpu;
        uint32_t      allowedGpu   = instance.config.budget ? std::min(remainingGpu, instance.config.budget) : remainingGpu;

        for (auto &em : instance.emitters) {
            em.emittedEvents.clear();
            em.incomingSubEmitters.clear();
        }

        for (const uint32_t emIdx : instance.emitterOrder) {
            if (emIdx >= instance.emitters.size())
                continue;
            auto &emitter = instance.emitters[emIdx];
            if (!emitter.program)
                continue;
            if (!emitter.program->enabled) {
                emitter.lastStep            = {};
                emitter.lastCpuSimMs        = 0.f;
                emitter.lastEffectiveBudget = 0u;
                emitter.lastBudgetStarved   = false;
                if (emitter.actualSimTarget == ParticleSimTarget::CPU && emitter.pool.aliveCount > 0u)
                    emitter.pool.Reset();
                continue;
            }

            const uint32_t    emBudget = (emitter.actualSimTarget == ParticleSimTarget::CPU) ? allowedCpu : allowedGpu;
            const uint32_t    cpuHeadroom =
                (emitter.actualSimTarget == ParticleSimTarget::CPU)
                    ? (allowedCpu > emitter.pool.aliveCount ? (allowedCpu - emitter.pool.aliveCount) : 0u)
                    : allowedGpu;
            const bool        shouldSimulate = !instance.culled && (instance.config.autoplay || draining);
            EmitterFrameInput frameIn;
            frameIn.deltaSeconds       = shouldSimulate ? time : 0.f;
            frameIn.emitterToWorld     = instance.transform;
            frameIn.worldToEmitter     = worldToEm;
            frameIn.componentRateScale = instance.config.rateScale;
            frameIn.lodRateScale       = instance.rateScale;
            frameIn.allowSpawn         = !instance.culled && instance.config.autoplay && !draining;
            frameIn.culled             = instance.culled;
            frameIn.maxSpawnBudget     = cpuHeadroom;
            frameIn.resolvedUserParams = instance.resolvedUserParams;

            emitter.lastEffectiveBudget = emBudget;
            emitter.lastBudgetStarved   = (emBudget == 0u && frameIn.allowSpawn);

            if (emitter.actualSimTarget == ParticleSimTarget::CPU) {
                const auto t0          = std::chrono::steady_clock::now();
                const bool hasIncoming = !emitter.incomingSubEmitters.empty();
                if (hasIncoming && frameIn.deltaSeconds > 0.f && emitter.state.lifecycleState == ParticleEmitterLifecycleState::COMPLETE)
                    emitter.state.lifecycleState = ParticleEmitterLifecycleState::COMPLETING;

                ParticleKernels::ExecuteEmitterUpdate(*emitter.program, frameIn, emitter.pool.aliveCount, emitter.state, emitter.lastStep);
                if (emitter.lastStep.shouldSimulate || hasIncoming) {
                    std::vector<GpuParticleEvent> *evOut = emitter.program->eventTriggerMask != 0u ? &emitter.emittedEvents : nullptr;
                    if (emitter.lastStep.shouldSimulate) {
                        ParticleKernels::ExecuteParticleSpawn(*emitter.program, emitter.lastStep.header, emitter.lastStep.dynamicArena,
                                                              emitter.pool, evOut);
                    }
                    for (const auto &link : emitter.incomingSubEmitters) {
                        const uint32_t subHeadroom = allowedCpu > emitter.pool.aliveCount ? (allowedCpu - emitter.pool.aliveCount) : 0u;
                        if (subHeadroom == 0u)
                            break;
                        if (!link.cpuEvents.empty()) {
                            ParticleKernels::ExecuteParticleSpawnFromEvents(*emitter.program, emitter.lastStep.header,
                                                                            emitter.lastStep.dynamicArena, link.rule, link.cpuEvents,
                                                                            emitter.pool, evOut, subHeadroom);
                        }
                    }
                    if (emitter.lastStep.shouldSimulate) {
                        ParticleKernels::ExecuteSolverUpdate(*emitter.program, emitter.lastStep.header, emitter.lastStep.dynamicArena,
                                                             emitter.pool, evOut);
                    }
                }
                TrimPoolExcess(emitter.pool, allowedCpu);
                const auto t1        = std::chrono::steady_clock::now();
                emitter.lastCpuSimMs = std::chrono::duration<float, std::milli>(t1 - t0).count();
                const uint32_t alive = emitter.pool.aliveCount;
                allowedCpu -= std::min(allowedCpu, alive);
                remainingCpu -= std::min(remainingCpu, alive);

                // Fan out filtered CPU parent events to downstream sub-emitters (CPU or GPU).
                if (!emitter.emittedEvents.empty()) {
                    for (uint32_t rIdx = 0u; rIdx < emitter.program->subEmitters.size(); ++rIdx) {
                        const auto &rule = emitter.program->subEmitters[rIdx];
                        if (rule.targetEmitterIndex >= instance.emitters.size())
                            continue;
                        const uint32_t wantTrigger = static_cast<uint32_t>(rule.trigger);
                        std::vector<GpuParticleEvent> filtered;
                        for (const auto &evt : emitter.emittedEvents) {
                            if (evt.trigger == wantTrigger)
                                filtered.push_back(evt);
                        }
                        if (filtered.empty())
                            continue;
                        GpuSubEmitterLink link;
                        link.rule.eventCount    = static_cast<uint32_t>(filtered.size());
                        link.rule.spawnPerEvent = rule.spawnCount;
                        link.rule.triggerFilter = wantTrigger;
                        link.rule.inheritColor  = rule.inheritColor ? 1u : 0u;
                        link.rule.probability   = rule.probability;
                        link.rule.inheritVel    = rule.inheritVelocity;
                        link.rule.inheritSize   = rule.inheritSizeScale;
                        link.rule.ruleSeed      = PcgCombine(emitter.lastStep.header.frameSeed, emIdx, rIdx);
                        link.cpuEvents          = std::move(filtered);
                        instance.emitters[rule.targetEmitterIndex].incomingSubEmitters.push_back(std::move(link));
                    }
                }
            } else {
                emitter.lastCpuSimMs   = 0.f;
                const bool hasIncoming = !emitter.incomingSubEmitters.empty();
                if (hasIncoming && frameIn.deltaSeconds > 0.f && emitter.state.lifecycleState == ParticleEmitterLifecycleState::COMPLETE)
                    emitter.state.lifecycleState = ParticleEmitterLifecycleState::COMPLETING;

                const uint32_t gpuAliveProxy = (emitter.gpuDrainRemaining > 0.f) ? 1u : 0u;
                ParticleKernels::ExecuteEmitterUpdate(*emitter.program, frameIn, gpuAliveProxy, emitter.state, emitter.lastStep);

                const float maxLifeThisFrame =
                    std::max(emitter.gpuMaxParticleLifetime, ComputeEmitterMaxLifetime(*emitter.program, emitter.lastStep.dynamicArena));
                if (emitter.lastStep.header.spawnCount > 0u || hasIncoming || emitter.lastStep.warmupSubsteps > 0u) {
                    emitter.gpuDrainRemaining = std::max(emitter.gpuDrainRemaining, maxLifeThisFrame);
                } else if (frameIn.deltaSeconds > 0.f && emitter.gpuDrainRemaining > 0.f) {
                    emitter.gpuDrainRemaining = std::max(0.f, emitter.gpuDrainRemaining - frameIn.deltaSeconds);
                }
                if (emitter.state.lifecycleState == ParticleEmitterLifecycleState::COMPLETING && emitter.gpuDrainRemaining <= 0.f)
                    emitter.state.lifecycleState = ParticleEmitterLifecycleState::COMPLETE;
                if (emitter.state.lifecycleState == ParticleEmitterLifecycleState::COMPLETE &&
                    emitter.program->control.completionMode == ParticleCompletionMode::KILL_IMMEDIATELY) {
                    emitter.gpuDrainRemaining       = 0.f;
                    emitter.lastStep.resetRequested = true;
                }

                if (!instance.culled && instance.config.visible && emitter.state.lifecycleState != ParticleEmitterLifecycleState::COMPLETE) {
                    const uint32_t reserved = std::min(allowedGpu, emitter.program->capacity);
                    allowedGpu -= reserved;
                    remainingGpu -= reserved;
                }

                // Link GPU parent event buffer into downstream GPU sub-emitters only when parent actually simulates this frame.
                const bool parentWillSim = !instance.culled && instance.config.visible && (emitter.lastStep.shouldSimulate || hasIncoming);
                if (parentWillSim) {
                    for (uint32_t rIdx = 0u; rIdx < emitter.program->subEmitters.size(); ++rIdx) {
                        const auto &rule = emitter.program->subEmitters[rIdx];
                        if (rule.targetEmitterIndex >= instance.emitters.size())
                            continue;
                        GpuSubEmitterLink link;
                        link.sourceInstanceId   = emitter.runtimeInstanceId;
                        link.rule.eventCount    = MAX_PARTICLE_EVENTS_PER_FRAME;
                        link.rule.spawnPerEvent = rule.spawnCount;
                        link.rule.triggerFilter = static_cast<uint32_t>(rule.trigger);
                        link.rule.inheritColor  = rule.inheritColor ? 1u : 0u;
                        link.rule.probability   = rule.probability;
                        link.rule.inheritVel    = rule.inheritVelocity;
                        link.rule.inheritSize   = rule.inheritSizeScale;
                        link.rule.ruleSeed      = PcgCombine(emitter.lastStep.header.frameSeed, emIdx, rIdx);
                        instance.emitters[rule.targetEmitterIndex].incomingSubEmitters.push_back(std::move(link));
                    }
                }
            }

            EmitEmitterSignals(instance, emitter);
        }
    }

    uint32_t ParticleSystem::GetActiveParticleCount() const
    {
        uint32_t count = 0u;
        for (const auto &[key, instance] : instances) {
            for (const auto &emitter : instance.emitters) {
                if (emitter.actualSimTarget == ParticleSimTarget::CPU)
                    count += emitter.pool.aliveCount;
            }
        }
        for (const auto &cue : cueInstances) {
            for (const auto &emitter : cue.instance.emitters) {
                if (emitter.actualSimTarget == ParticleSimTarget::CPU)
                    count += emitter.pool.aliveCount;
            }
        }
        return count;
    }

    uint32_t ParticleSystem::GetActiveCueInstanceCount() const noexcept
    {
        return static_cast<uint32_t>(cueInstances.size());
    }

    std::vector<ParticleRuntimeInstanceTelemetry> ParticleSystem::CollectRuntimeTelemetry() const
    {
        std::vector<ParticleRuntimeInstanceTelemetry> out;
        out.reserve(activeInstances.size());
        for (const auto &id : activeInstances) {
            const auto &inst = instances.at(id);
            ParticleRuntimeInstanceTelemetry instTel;
            instTel.actorUuid  = inst.actorUuid;
            instTel.actorName  = inst.actorName;
            instTel.effectUuid = inst.config.effect.GetId();
            instTel.viewUuid   = inst.view;
            instTel.visible    = inst.config.visible;
            instTel.culled     = inst.culled;
            instTel.emitters.reserve(inst.emitters.size());
            for (const auto &em : inst.emitters) {
                if (!em.program)
                    continue;
                ParticleRuntimeEmitterTelemetry emTel;
                emTel.name               = em.program->name;
                emTel.lifecycleState     = em.program->enabled ? em.state.lifecycleState : ParticleEmitterLifecycleState::INACTIVE;
                emTel.requestedSimTarget = em.program->simTarget;
                emTel.actualSimTarget    = em.actualSimTarget;
                emTel.aliveCount           = em.actualSimTarget == ParticleSimTarget::CPU ? em.pool.aliveCount : 0u;
                emTel.capacity             = em.program->capacity;
                emTel.effectiveSpawnBudget = em.lastEffectiveBudget;
                emTel.budgetStarved        = em.lastBudgetStarved;
                emTel.emitterAge           = em.state.emitterAge;
                emTel.loopIndex          = em.state.loopIndex;
                emTel.enabled            = em.program->enabled;
                emTel.culled             = inst.culled;
                emTel.lodRateScale       = inst.rateScale;
                emTel.cpuSimMs           = em.lastCpuSimMs;
                emTel.fallbackReason     = em.fallbackReason;
                instTel.emitters.push_back(std::move(emTel));
            }
            out.push_back(std::move(instTel));
        }
        return out;
    }

    void ParticleSystem::RequestInstance(Instance &instance)
    {
        instance.error.clear();
        instance.effectGeneration = AssetManager::Get()->GetAssetGeneration(instance.config.effect.GetId());
        if (ParticlePreviewEffectRegistry::Get()->Find(world->GetRuntimeId(), instance.config.effect.GetId())) {
            instance.asset.reset();
            instance.pending = false;
            return;
        }
        instance.asset   = AssetManager::Get()->LoadAsset<ParticleEffectAsset>(instance.config.effect.GetId(), AssetLoadPolicy::ProductsOnly);
        instance.pending = instance.asset != nullptr;
        if (!instance.asset) {
            instance.emitters.clear();
            instance.systemHash = 0u;
            instance.error      = "Particle effect product is unavailable";
        }
    }

    void ParticleSystem::PollInstance(Instance &instance)
    {
        if (auto *preview = ParticlePreviewEffectRegistry::Get(); preview) {
            const auto data = preview->Find(world->GetRuntimeId(), instance.config.effect.GetId());
            if (data) {
                if (instance.previewRevision == preview->GetRevision())
                    return;
                instance.previewRevision = preview->GetRevision();
                if (!data->valid || data->system.emitters.empty()) {
                    instance.emitters.clear();
                    instance.systemHash = 0u;
                    instance.error      = "Particle effect preview data is invalid";
                    return;
                }
                if (ApplySystem(instance, data->system))
                    instance.error.clear();
                return;
            }
        }
        if (!instance.pending)
            return;
        if (instance.asset->GetStatus() == AssetBase::Status::FAILED) {
            instance.pending = false;
            instance.error   = "Particle effect product failed to load";
            return;
        }
        if (!instance.asset->IsLoaded())
            return;
        instance.pending = false;
        if (!instance.asset->Data().IsLoadValid()) {
            instance.error = "Particle effect product is invalid";
            return;
        }
        if (instance.productInstance == instance.asset->GetInstanceId())
            return;
        if (ApplySystem(instance, instance.asset->Data().system))
            instance.error.clear();
        instance.productInstance = instance.asset->GetInstanceId();
    }

    bool ParticleSystem::ApplySystem(Instance &instance, const CompiledParticleSystem &compiled)
    {
        const auto caps = QueryGpuCapabilities();
        const auto resolveTargets = [&]() {
            std::vector<ParticleSimTarget> targets(compiled.emitters.size(), ParticleSimTarget::CPU);
            std::vector<std::string>       reasons(compiled.emitters.size());
            for (size_t i = 0; i < compiled.emitters.size(); ++i) {
                const auto &prog = compiled.emitters[i];
                if (prog.simTarget == ParticleSimTarget::GPU) {
                    if (caps.SupportsGpuParticles()) {
                        targets[i] = ParticleSimTarget::GPU;
                    } else {
                        targets[i] = ParticleSimTarget::CPU;
                        reasons[i] = "GPU particle backend capabilities unavailable";
                    }
                }
            }
            // GPU parent cannot feed a CPU child without readback: transparently fall back parent to CPU.
            bool changedTarget = true;
            while (changedTarget) {
                changedTarget = false;
                for (size_t i = 0; i < compiled.emitters.size(); ++i) {
                    if (targets[i] != ParticleSimTarget::GPU)
                        continue;
                    for (const auto &rule : compiled.emitters[i].subEmitters) {
                        if (rule.targetEmitterIndex < targets.size() && targets[rule.targetEmitterIndex] == ParticleSimTarget::CPU) {
                            targets[i]    = ParticleSimTarget::CPU;
                            reasons[i]    = "Sub-emitter targets CPU emitter";
                            changedTarget = true;
                            break;
                        }
                    }
                }
            }
            return std::pair{std::move(targets), std::move(reasons)};
        };
        const auto [resolvedTargets, resolvedReasons] = resolveTargets();

        bool unchanged = instance.systemHash == compiled.hash && instance.emitters.size() == compiled.emitters.size();
        for (size_t i = 0; unchanged && i < compiled.emitters.size(); ++i) {
            const auto &slot = instance.emitters[i];
            if (!slot.program || slot.program->hash != compiled.emitters[i].hash || slot.actualSimTarget != resolvedTargets[i])
                unchanged = false;
        }
        if (unchanged)
            return true;

        for (const auto &prog : compiled.emitters) {
            if (instance.config.cameraRelative && prog.simSpace != ParticleSimSpace::WORLD) {
                instance.error = "Camera-relative particles require WORLD simulation space";
                return false;
            }
        }

        std::vector<EmitterSlot> slots;
        slots.reserve(compiled.emitters.size());
        uint32_t index = 0u;

        instance.lod           = compiled.settings.lod;
        instance.userParamDefs = compiled.userParameters;
        ResolveUserParams(instance);

        const Matrix4 invTransform = instance.transform.Inverse();
        const Matrix4 worldToEm    = IsFiniteMatrix(invTransform) ? invTransform : Matrix4::Identity();

        for (size_t i = 0; i < compiled.emitters.size(); ++i) {
            const auto &prog = compiled.emitters[i];

            EmitterSlot slot;
            slot.program                = std::make_shared<CompiledEmitterProgram>(prog);
            slot.runtimeInstanceId      = Uuid::Create();
            slot.actualSimTarget        = resolvedTargets[i];
            slot.fallbackReason         = resolvedReasons[i];
            slot.gpuMaxParticleLifetime = ComputeEmitterMaxLifetime(*slot.program);
            slot.gpuDrainRemaining      = (slot.program->control.warmupSeconds > 0.f && slot.program->enabled) ? slot.gpuMaxParticleLifetime : 0.f;

            const uint32_t seed = (SeedFrom(instance.attachment) ^ (instance.view ? SeedFrom(instance.view) : 0u)) + index++;
            ParticleKernels::ExecuteEmitterInit(*slot.program, seed, slot.state);

            if (slot.actualSimTarget == ParticleSimTarget::CPU) {
                slot.pool.Init(slot.program->capacity);
                if (slot.program->enabled && slot.program->control.warmupSeconds > 0.f) {
                    EmitterFrameInput warmIn;
                    warmIn.emitterToWorld     = instance.transform;
                    warmIn.worldToEmitter     = worldToEm;
                    warmIn.componentRateScale = instance.config.rateScale;
                    warmIn.allowSpawn         = instance.config.autoplay;
                    warmIn.resolvedUserParams = instance.resolvedUserParams;
                    ParticleKernels::ExecuteCpuWarmup(*slot.program, warmIn, slot.state, slot.pool);
                }
                slot.state.resetRequested = false;
            }
            slots.push_back(std::move(slot));
        }

        instance.emitters     = std::move(slots);
        instance.emitterOrder = BuildTopologicalOrder(compiled.emitters);
        instance.systemHash   = compiled.hash;
        return true;
    }

    void ParticleSystem::Reconcile(World &inWorld, std::span<const ParticleViewInfo> views)
    {
        auto      *assetMgr       = AssetManager::Get();
        const bool gpuCapsNow     = QueryGpuCapabilities().SupportsGpuParticles();
        const bool gpuCapsChanged = (gpuCapsNow != lastGpuCapsSupported);
        lastGpuCapsSupported      = gpuCapsNow;
        lastError.clear();
        activeInstances.clear();
        for (auto &[key, instance] : instances)
            instance.seen = false;

        for (const auto &actor : inWorld.GetActors()) {
            const auto *component = actor->GetComponent<ParticleComponent>();
            if (!component || !component->GetData().effect)
                continue;
            const auto &data         = component->GetData();
            const auto  finiteVector = [](const Vector3 &v) { return std::isfinite(v.x) && std::isfinite(v.y) && std::isfinite(v.z); };
            if (!std::isfinite(data.rateScale) || data.rateScale < 0.f || !finiteVector(data.cameraOffset)) {
                lastError = "Particle component rate or camera offset is invalid";
                continue;
            }

            const auto reconcile = [&](const ParticleViewInfo *view) {
                const InstanceKey key{actor->GetUuid(), view ? view->id : Uuid{}};
                auto             &instance = instances[key];
                const bool        changed  = instance.attachment != component->GetAttachment() || instance.config.effect != data.effect ||
                                      instance.config.cameraRelative != data.cameraRelative;
                if (changed) {
                    instance            = {};
                    instance.actorUuid  = actor->GetUuid();
                    instance.actorName  = actor->GetName();
                    instance.attachment = component->GetAttachment();
                    instance.view       = key.view;
                }
                instance.seen         = true;
                instance.actorName    = actor->GetName();
                instance.config       = data;
                const auto *transform = actor->GetComponent<TransformComponent>();
                instance.transform    = transform ? transform->GetWorldMatrix() : Matrix4::Identity();
                if (view) {
                    instance.transform       = Matrix4::Identity();
                    instance.transform.v[12] = view->position.x + data.cameraOffset.x;
                    instance.transform.v[13] = view->position.y + data.cameraOffset.y;
                    instance.transform.v[14] = view->position.z + data.cameraOffset.z;
                }
                const bool     preview      = ParticlePreviewEffectRegistry::Get()->Find(inWorld.GetRuntimeId(), data.effect.GetId()) != nullptr;
                const uint64_t currentGen   = assetMgr != nullptr ? assetMgr->GetAssetGeneration(data.effect.GetId()) : 0u;
                const bool     assetChanged = currentGen != instance.effectGeneration;
                if (changed || assetChanged || instance.previewActive != preview) {
                    instance.previewActive = preview;
                    RequestInstance(instance);
                } else if (gpuCapsChanged) {
                    instance.previewRevision = 0u;
                    instance.productInstance = {};
                    if (instance.asset && instance.asset->IsLoaded())
                        instance.pending = true;
                }
                PollInstance(instance);
                if (!instance.error.empty())
                    lastError = instance.error;
                activeInstances.push_back(key);
            };

            if (data.cameraRelative) {
                for (const auto &view : views) {
                    if (view.id)
                        reconcile(&view);
                }
                if (views.empty() || std::any_of(views.begin(), views.end(), [](const auto &view) { return !view.id; }))
                    lastError = "Camera-relative particles are waiting for identified views";
            } else {
                reconcile(nullptr);
            }
        }
        for (auto it = instances.begin(); it != instances.end();) {
            if (!it->second.seen) {
                FlushInstanceActiveSignals(it->second, Name("Detached"));
                it = instances.erase(it);
            } else {
                ++it;
            }
        }

        // Pre-warm referenced ParticleCueComponent products using per-UUID generation checks.
        std::unordered_map<Uuid, std::pair<uint64_t, std::shared_ptr<Asset<ParticleEffectAsset>>>> nextCueCache;
        auto                                                                                      *preview = ParticlePreviewEffectRegistry::Get();
        const bool                                                                                 cueRegistered =
            static_cast<bool>(TypeInfoObj<ParticleCueComponent>::Get()->RtInfo()->registeredId);
        if (assetMgr != nullptr && cueRegistered) {
            for (const auto &actor : inWorld.GetActors()) {
                const auto *cueComp = actor ? actor->GetComponent<ParticleCueComponent>() : nullptr;
                if (cueComp == nullptr || !cueComp->IsEnabled())
                    continue;
                for (const auto &entry : cueComp->GetCues()) {
                    if (entry.mode == ParticleCueMode::ToggleActorComponent || !entry.effect)
                        continue;
                    const Uuid effId = entry.effect.GetId();
                    if (nextCueCache.contains(effId))
                        continue;
                    if (preview != nullptr && preview->Find(inWorld.GetRuntimeId(), effId) != nullptr)
                        continue;
                    const uint64_t gen = assetMgr->GetAssetGeneration(effId);
                    if (const auto prevIt = cueAssetCache.find(effId); prevIt != cueAssetCache.end() && prevIt->second.first == gen) {
                        nextCueCache.emplace(effId, prevIt->second);
                    } else if (auto loaded = assetMgr->LoadAsset<ParticleEffectAsset>(effId, AssetLoadPolicy::ProductsOnly)) {
                        nextCueCache.emplace(effId, std::pair{gen, std::move(loaded)});
                    }
                }
            }
        }
        cueAssetCache = std::move(nextCueCache);
    }

    std::shared_ptr<ParticleRenderFrame> ParticleSystem::BuildFrame(const World &inWorld, uint64_t frameRevision) const
    {
        const auto frame = std::make_shared<ParticleRenderFrame>();
        frame->world    = inWorld.GetRuntimeId();
        frame->revision = frameRevision;

        const auto appendInstanceFrames = [&](const Instance &instance) {
            if (!instance.config.visible || instance.culled)
                return;
            for (const uint32_t emIdx : instance.emitterOrder) {
                if (emIdx >= instance.emitters.size())
                    continue;
                const auto &emitter = instance.emitters[emIdx];
                if (!emitter.program || !emitter.program->enabled ||
                    (emitter.program->renderers.empty() && emitter.program->subEmitters.empty()))
                    continue;
                if (emitter.actualSimTarget == ParticleSimTarget::CPU) {
                    if (emitter.program->renderers.empty())
                        continue;
                    CpuParticleSimFrame cpuFrame;
                    cpuFrame.instanceId     = emitter.runtimeInstanceId;
                    cpuFrame.programHash    = emitter.program->hash;
                    cpuFrame.view           = instance.view;
                    cpuFrame.emitterToWorld = instance.transform;
                    cpuFrame.simSpace       = emitter.program->simSpace;
                    cpuFrame.subUvColumns   = emitter.program->subUvColumns;
                    cpuFrame.subUvRows      = emitter.program->subUvRows;
                    cpuFrame.elapsedTime    = emitter.lastStep.header.timing.y;
                    cpuFrame.renderers      = emitter.program->renderers;
                    cpuFrame.states.reserve(emitter.pool.alive.size());
                    for (const uint32_t slot : emitter.pool.alive)
                        cpuFrame.states.push_back(emitter.pool.ReadSlot(slot));
                    frame->cpuFrames.push_back(std::move(cpuFrame));
                } else {
                    GpuParticleSimFrame gpuFrame;
                    gpuFrame.instanceId          = emitter.runtimeInstanceId;
                    gpuFrame.view                = instance.view;
                    gpuFrame.worldRevision       = frameRevision;
                    gpuFrame.programHash         = emitter.program->hash;
                    gpuFrame.program             = emitter.program;
                    gpuFrame.frameHeader         = emitter.lastStep.header;
                    gpuFrame.dynamicArena        = emitter.lastStep.dynamicArena;
                    gpuFrame.resetRequested      = emitter.lastStep.resetRequested;
                    gpuFrame.simulateThisFrame   = emitter.lastStep.shouldSimulate || !emitter.incomingSubEmitters.empty();
                    gpuFrame.warmupSubsteps      = emitter.lastStep.warmupSubsteps;
                    gpuFrame.warmupSubDt         = emitter.lastStep.warmupSubDt;
                    gpuFrame.renderers           = emitter.program->renderers;
                    gpuFrame.incomingSubEmitters = emitter.incomingSubEmitters;
                    frame->gpuFrames.push_back(std::move(gpuFrame));
                }
            }
        };

        for (const auto &id : activeInstances) {
            appendInstanceFrames(instances.at(id));
        }
        for (const auto &cue : cueInstances) {
            appendInstanceFrames(cue.instance);
        }
        return frame;
    }

    void ParticleSystem::Publish(World &inWorld)
    {
        auto *sink = Interface<IParticleRenderSink>::Get()->GetApi();
        if (!sink)
            return;
        const uint64_t nextRev = ++revision;
        const auto     frame   = BuildFrame(inWorld, nextRev);
        sinkAttached           = true;
        publishedWorld         = frame->world;
        sink->Submit(frame);
    }

} // namespace sky::particle
