//
// Created on 2026/12/17.
//

#include <water/world/WaterSystem.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <framework/interface/Interface.h>
#include <framework/world/Actor.h>
#include <framework/world/TransformComponent.h>
#include <framework/world/WorldSubSystemRegistry.h>
#include <physics/IPhysicsSystem.h>
#include <water/WaterIntegration.h>
#include <water/WaterPhysics.h>
#include <water/WaterSession.h>
#include <water/world/WaterBodyComponents.h>
#include <water/world/WaterBuoyancyComponent.h>
#include <weather/IWeatherSession.h>

namespace sky::water {
    // Entries are removed before their World is destroyed; discovery and mutation are host-thread-only.
    class WaterWorldProvider final : public Singleton<WaterWorldProvider>, public IWaterWorldProvider {
    public:
        struct Entry {
            World                         *world = nullptr;
            std::shared_ptr<WaterSession>  session;
        };

        WaterResult<std::shared_ptr<IWaterSession>> Resolve(const Uuid &id) override
        {
            const auto found = entries.find(id);
            if (!active || found == entries.end())
                return WaterError{WaterErrorCode::NOT_READY, "No Water session for this World"};
            if (found->second.world->GetRuntimeId() != id || found->second.session->GetDiagnostics().stopped) {
                found->second.session->Stop();
                entries.erase(found);
                return WaterError{WaterErrorCode::STOPPED, "Water World identity expired"};
            }
            return std::shared_ptr<IWaterSession>(found->second.session);
        }

        WaterStatus BuildAuthoredRenderFrame(const Uuid       &world,
                                             double            presentationSeconds,
                                             const Vector3    *externalWind,
                                             WaterRenderFrame &out) const override
        {
            if (!active)
                return WaterError{WaterErrorCode::NOT_READY, "Water World service is unavailable"};
            return WaterBodyRegistry::Get()->BuildAuthoredRenderFrame(world, presentationSeconds, externalWind, out);
        }

        WaterStatus QueryWeatherBinding(const Uuid &world, WaterWeatherBinding &out) const override
        {
            if (!active)
                return WaterError{WaterErrorCode::NOT_READY, "Water World service is unavailable"};
            return WaterBodyRegistry::Get()->QueryWeatherBinding(world, out);
        }

        WaterStatus SetBedHeightProvider(const Uuid &world, std::shared_ptr<const IWaterBedHeightProvider> provider) override
        {
            if (!active)
                return WaterError{WaterErrorCode::NOT_READY, "Water World service is unavailable"};
            if (!world)
                return WaterError{WaterErrorCode::INVALID_ARGUMENT, "Water bed height binding requires a valid World identity"};
            if (provider)
                bedProviders[world] = provider;
            else
                bedProviders.erase(world);
            if (const auto found = entries.find(world); found != entries.end() && found->second.session)
                found->second.session->SetBedHeightProvider(std::move(provider));
            return {};
        }

        WaterStatus ClearBedHeightProviderIfMatch(const Uuid &world,
                                                  const std::shared_ptr<const IWaterBedHeightProvider> &expected) override
        {
            if (!active)
                return WaterError{WaterErrorCode::NOT_READY, "Water World service is unavailable"};
            if (!world)
                return WaterError{WaterErrorCode::INVALID_ARGUMENT, "Water bed height binding requires a valid World identity"};
            if (!expected)
                return {};
            if (const auto bedIt = bedProviders.find(world); bedIt != bedProviders.end() && bedIt->second == expected)
                bedProviders.erase(bedIt);
            if (const auto found = entries.find(world); found != entries.end() && found->second.session)
                found->second.session->ClearBedHeightProviderIfMatch(expected);
            return {};
        }

        bool                                                                     active = false;
        std::unordered_map<Uuid, Entry>                                          entries;
        std::unordered_map<Uuid, std::shared_ptr<const IWaterBedHeightProvider>> bedProviders;
    };

    class WaterPhysicsStepBridge final : public phy::IPhysicsStepListener {
    public:
        WaterPhysicsStepBridge(const Uuid                    &worldId,
                               std::weak_ptr<WaterSession>    session,
                               phy::IPhysicsSystem           *physicsSystem)
            : worldId(worldId), session(std::move(session)), physicsSystem(physicsSystem)
        {
        }

        bool Matches(const Uuid &id, const std::shared_ptr<WaterSession> &currentSession, const phy::IPhysicsSystem *currentPhysics) const
        {
            return active && worldId == id && physicsSystem == currentPhysics && session.lock() == currentSession;
        }

        void Detach()
        {
            active = false;
            if (physicsSystem) {
                physicsSystem->RemoveStepListener(this);
                physicsSystem = nullptr;
            }
        }

        phy::PhysicsStatus BeforePhysicsStep(phy::IPhysicsWorld &physicsWorld, float delta) override
        {
            if (!active || !std::isfinite(delta) || delta <= 0.f)
                return {};
            const auto liveSession = session.lock();
            if (!liveSession)
                return {};
            const auto snapshot = liveSession->AcquireSnapshot();
            if (!snapshot || snapshot->stopped || snapshot->paused || snapshot->bodies.empty())
                return {};

            std::vector<WaterBuoyancyComponent *> components;
            WaterBuoyancyRegistry::Get()->CollectBuoyancyComponents(worldId, components);
            if (components.empty())
                return {};

            std::array<BuoyancyPontoonForce, MAX_BUOYANCY_PONTOONS> pontoonForces;
            for (auto *comp : components) {
                if (!comp)
                    continue;
                const auto &settings = comp->GetSettings();
                if (!settings.enabled || settings.pontoonCount == 0u || settings.pontoonCount > MAX_BUOYANCY_PONTOONS)
                    continue;

                WaterPhysicsBodyBinding binding;
                if (!comp->ResolvePhysicsBody(binding) || !phy::IsValid(binding.objectId) || !binding.dynamic ||
                    !physicsWorld.HasObject(binding.objectId)) {
                    continue;
                }

                Transform trs;
                Vector3   linVel{};
                Vector3   angVel{};
                if (!physicsWorld.GetBodyTransform(binding.objectId, trs) ||
                    !physicsWorld.GetBodyVelocity(binding.objectId, linVel, angVel)) {
                    continue;
                }

                const float effectiveMass = settings.massOverride > 0.f ? settings.massOverride : binding.mass;
                if (!std::isfinite(effectiveMass) || effectiveMass <= 0.f)
                    continue;

                WaterRigidBodyState rbState;
                rbState.position        = trs.translation;
                rbState.rotation        = trs.rotation;
                rbState.linearVelocity  = linVel;
                rbState.angularVelocity = angVel;
                rbState.mass            = effectiveMass;

                const std::span<const BuoyancyPontoon> pontoonsSpan(settings.pontoons.data(), settings.pontoonCount);
                const std::span<BuoyancyPontoonForce>  forcesSpan(pontoonForces.data(), settings.pontoonCount);
                BuoyancyForceResult                    result;
                if (EvaluateBuoyancyDetailed(*snapshot, rbState, settings.buoyancy, pontoonsSpan, result, forcesSpan))
                    continue;

                comp->SetLastBuoyancyResult(result);
                if (result.submergedPontoons > 0u) {
                    physicsWorld.Wake(binding.objectId);
                    for (const auto &pf : forcesSpan) {
                        if (pf.submerged)
                            physicsWorld.ApplyForce(binding.objectId, pf.force, pf.worldPosition);
                    }
                    if (settings.buoyancy.angularDrag > 0.f && result.submergedRatio > 0.f) {
                        const float decay = std::exp(-settings.buoyancy.angularDrag * result.submergedRatio * delta);
                        physicsWorld.SetBodyVelocity(binding.objectId, linVel, angVel * decay);
                    }
                }

                WaveDisturbance disturbance;
                bool            emitted = false;
                if (!EvaluateWakeDisturbance(*snapshot, rbState, result, settings.wake, static_cast<double>(delta),
                                             comp->MutableWakeState(), disturbance, emitted) &&
                    emitted) {
                    WaterCommand cmd;
                    cmd.type        = WaterCommandType::APPLY_WAVE_DISTURBANCE;
                    cmd.disturbance = disturbance;
                    (void)liveSession->Enqueue(cmd);
                }
            }
            return {};
        }

        phy::PhysicsStatus AfterPhysicsStep(phy::IPhysicsWorld &, float) override
        {
            return {};
        }

        void OnPhysicsWorldClosing(phy::IPhysicsWorld &) override
        {
            active        = false;
            physicsSystem = nullptr;
        }

    private:
        Uuid                        worldId;
        std::weak_ptr<WaterSession> session;
        phy::IPhysicsSystem        *physicsSystem = nullptr;
        bool                        active        = true;
    };

    namespace {
        void RemoveSession(const Uuid &id, const std::shared_ptr<WaterSession> &session)
        {
            if (!session)
                return;
            session->Stop();
            auto      &entries = WaterWorldProvider::Get()->entries;
            const auto found   = entries.find(id);
            if (found != entries.end() && found->second.session == session)
                entries.erase(found);
        }

        std::optional<Vector3> SampleExternalWeatherWind(const Uuid &worldId, const std::vector<WaterBodySourceMeta> &sources)
        {
            bool wantsWind = false;
            for (const auto &s : sources) {
                if (s.weather.driveWind) {
                    wantsWind = true;
                    break;
                }
            }
            if (!wantsWind)
                return {};
            auto *weatherProvider = Interface<weather::IWeatherWorldProvider>::Get()->GetApi();
            if (!weatherProvider)
                return {};
            const auto resolved = weatherProvider->Resolve(worldId);
            const auto *session = std::get_if<std::shared_ptr<weather::IWeatherSession>>(&resolved);
            if (!session || !*session)
                return {};
            const auto snap = (*session)->AcquireSnapshot();
            if (!snap || snap->stopped || snap->stamp.world != worldId)
                return {};
            return snap->state.wind;
        }
    } // namespace

    WaterStatus WaterSystem::SetConfig(const WaterConfig &value)
    {
        if (world)
            return WaterError{WaterErrorCode::BUSY, "Rebuild the Water World to change its configuration"};
        if (const auto error = ValidateWaterConfig(value))
            return error;
        config = value;
        return {};
    }

    void WaterSystem::SetBedHeightProvider(std::shared_ptr<const IWaterBedHeightProvider> provider)
    {
        if (identity)
            (void)WaterWorldProvider::Get()->SetBedHeightProvider(identity, std::move(provider));
        else if (session)
            session->SetBedHeightProvider(std::move(provider));
    }

    void WaterSystem::DetachPhysicsBridge()
    {
        if (physicsBridge) {
            physicsBridge->Detach();
            physicsBridge.reset();
        }
    }

    void WaterSystem::SyncPhysicsBridge()
    {
        if (!world || !session) {
            DetachPhysicsBridge();
            return;
        }
        auto *physicsSystem = static_cast<phy::IPhysicsSystem *>(world->GetSubSystem(Name(phy::PHYSICS_SYSTEM_NAME.data())));
        if (!physicsSystem || !physicsSystem->GetWorld()) {
            DetachPhysicsBridge();
            return;
        }
        if (physicsBridge && physicsBridge->Matches(identity, session, physicsSystem))
            return;
        DetachPhysicsBridge();
        auto bridge = std::make_shared<WaterPhysicsStepBridge>(identity, session, physicsSystem);
        if (physicsSystem->AddStepListener(bridge))
            physicsBridge = std::move(bridge);
    }

    void WaterSystem::ResetSession()
    {
        DetachPhysicsBridge();
        const Uuid oldIdentity = identity;
        RemoveSession(identity, session);
        session.reset();
        identity       = world->GetRuntimeId();
        auto &provider = *WaterWorldProvider::Get();
        if (!provider.active) {
            lastError = WaterError{WaterErrorCode::NOT_READY, "Water World service is unavailable"};
            return;
        }
        if (oldIdentity && oldIdentity != identity && provider.bedProviders.find(identity) == provider.bedProviders.end()) {
            if (const auto oldBed = provider.bedProviders.find(oldIdentity); oldBed != provider.bedProviders.end()) {
                provider.bedProviders[identity] = oldBed->second;
                provider.bedProviders.erase(oldBed);
            }
        }
        auto next = std::make_shared<WaterSession>();
        lastError = next->Init(config, identity, ++generation);
        if (lastError)
            return;
        if (const auto found = provider.bedProviders.find(identity); found != provider.bedProviders.end())
            next->SetBedHeightProvider(found->second);
        if (!provider.entries.emplace(identity, WaterWorldProvider::Entry{world, next}).second) {
            next->Stop();
            lastError = WaterError{WaterErrorCode::BUSY, "Duplicate Water World binding"};
            return;
        }
        session = std::move(next);
    }

    void WaterSystem::OnAttachToWorld(World &value)
    {
        world = &value;
        ResetSession();
    }

    void WaterSystem::OnDetachFromWorld(World &)
    {
        DetachPhysicsBridge();
        RemoveSession(identity, session);
        session.reset();
        world   = nullptr;
        running = false;
    }

    void WaterSystem::OnWorldReset(World &)
    {
        DetachPhysicsBridge();
        RemoveSession(identity, session);
        session.reset();
        running = false;
    }

    void WaterSystem::StartSimulation()
    {
        running = true;
    }

    void WaterSystem::StopSimulation()
    {
        running = false;
    }

    void WaterSystem::PreTick(float time)
    {
        if (!world)
            return;
        if (world->GetRuntimeId() != identity)
            ResetSession();
        if (!session)
            return;
        SyncPhysicsBridge();

        std::vector<WaterBodySourceMeta> collected;
        WaterBodyRegistry::Get()->CollectSourceMeta(identity, collected);

        std::vector<SyncedWaterBodyInput> syncInputs;
        syncInputs.reserve(collected.size());
        for (const auto &item : collected) {
            std::unique_ptr<IWaterBody> body;
            if (!session->HasBodyRevision(item.attachment, item.revision) && item.source)
                body = item.source->CreateBody(item.attachment);
            syncInputs.push_back(SyncedWaterBodyInput{item.attachment, item.revision, std::move(body)});
        }
        session->SyncBodies(syncInputs);
        session->SetExternalWind(SampleExternalWeatherWind(identity, collected));

        lastError = session->Advance(static_cast<double>(time), running);
        if (!running || lastError)
            return;

        std::vector<WaterSurfaceDrifterComponent *> drifters;
        WaterDrifterRegistry::Get()->CollectDrifters(identity, drifters);
        if (drifters.empty())
            return;

        const auto snapshot = session->AcquireSnapshot();
        if (!snapshot || snapshot->stopped || snapshot->paused || snapshot->bodies.empty())
            return;

        std::vector<WaterSurfaceDrifterComponent *> active;
        std::vector<SurfaceDrifterInput>            inputs;
        active.reserve(drifters.size());
        inputs.reserve(drifters.size());
        for (auto *drifter : drifters) {
            if (!drifter || !drifter->GetSettings().enabled || !drifter->GetActor())
                continue;
            const auto *transform = drifter->GetActor()->GetComponent<TransformComponent>();
            if (!transform)
                continue;
            SurfaceDrifterInput in;
            in.position    = transform->GetWorldTransform().translation;
            in.driftScale  = drifter->GetSettings().driftScale;
            in.normalBlend = drifter->GetSettings().normalBlend;
            active.push_back(drifter);
            inputs.push_back(in);
        }
        if (inputs.empty())
            return;

        std::vector<SurfaceDrifterState> outputs(inputs.size());
        if (EvaluateSurfaceDrifters(*snapshot, inputs, outputs))
            return;

        const float dt = std::max(0.f, time * static_cast<float>(std::max(0.0, snapshot->timeScale)));
        if (dt <= 0.f)
            return;
        for (size_t i = 0; i < active.size(); ++i) {
            const auto &state = outputs[i];
            if (!state.onWater)
                continue;
            auto *transform = active[i]->GetActor()->GetComponent<TransformComponent>();
            if (!transform)
                continue;
            const Vector3 newPos{
                state.snappedPosition.x + state.advectionVelocity.x * dt,
                state.snappedPosition.y + active[i]->GetSettings().verticalOffset,
                state.snappedPosition.z + state.advectionVelocity.z * dt,
            };
            transform->SetWorldTranslation(newPos);

            const float dotY = std::clamp(state.surfaceNormal.y, -1.f, 1.f);
            if (dotY < 0.9999f) {
                Vector3 axis{state.surfaceNormal.z, 0.f, -state.surfaceNormal.x};
                const float lenSq = axis.x * axis.x + axis.z * axis.z;
                if (lenSq > 1e-8f) {
                    axis.Normalize();
                    transform->SetWorldRotation(Quaternion(std::acos(dotY), axis));
                } else if (dotY < -0.9999f) {
                    transform->SetWorldRotation(Quaternion(3.14159265f, Vector3{1.f, 0.f, 0.f}));
                }
            } else {
                transform->SetWorldRotation(Quaternion{});
            }
        }
    }

    const WaterStatus &WaterSystem::GetLastError() const
    {
        return lastError;
    }

    bool RegisterWaterWorld(std::string &error)
    {
        auto &provider = *WaterWorldProvider::Get();
        auto *service  = Interface<IWaterWorldProvider>::Get();
        auto &registry = WorldSubSystemRegistry::Get();
        if (provider.active || service->GetApi() || registry.IsRegistered(Name(WaterSystem::NAME.data()))) {
            error = "Water World service already has an owner";
            return false;
        }
        WorldSubSystemRegistration registration;
        registration.configType        = TypeInfoObj<WaterConfig>::Get()->RtInfo();
        registration.makeDefaultConfig = [] { return Any(std::in_place_type<WaterConfig>); };
        registration.validate          = [](const Any &value, std::string &reason) {
            const auto *config = value.GetAsConst<WaterConfig>();
            if (!config) {
                if (!value) {
                    reason.clear();
                    return true;
                }
                reason = "Expected WaterConfig";
                return false;
            }
            const auto result = ValidateWaterConfig(*config);
            reason            = result ? result->message : std::string{};
            return !result;
        };
        registration.factory = [](World &, const Any &value) -> std::unique_ptr<IWorldSubSystem> {
            auto system = std::make_unique<WaterSystem>();
            if (value && !value.GetAsConst<WaterConfig>())
                return {};
            if (const auto *config = value.GetAsConst<WaterConfig>(); config && system->SetConfig(*config))
                return {};
            return system;
        };
        if (!registry.Register(Name(WaterSystem::NAME.data()), std::move(registration))) {
            error = "Water subsystem registration failed";
            return false;
        }
        provider.active = true;
        service->Register(provider);
        error.clear();
        return true;
    }

    void UnregisterWaterWorld()
    {
        auto &provider = *WaterWorldProvider::Get();
        if (!provider.active)
            return;
        provider.active = false;
        auto *service   = Interface<IWaterWorldProvider>::Get();
        if (service->GetApi() == &provider)
            service->UnRegister();
        WorldSubSystemRegistry::Get().Unregister(Name(WaterSystem::NAME.data()));
        for (const auto &[id, entry] : provider.entries)
            entry.session->Stop();
        provider.entries.clear();
        provider.bedProviders.clear();
    }
} // namespace sky::water
