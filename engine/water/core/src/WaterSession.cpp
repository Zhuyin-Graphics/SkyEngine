//
// Created on 2026/12/17.
//

#include <water/WaterSession.h>

#include <algorithm>
#include <cmath>
#include <limits>
#include <utility>
#include <water/WaterSync.h>
#include <water/geometry/InfiniteOceanGeometry.h>

namespace sky::water {
    WaterStatus WaterSession::Init(const WaterConfig &config, const Uuid &world, uint64_t generation)
    {
        if (ready)
            return WaterError{WaterErrorCode::BUSY, "A Water session cannot be initialized twice"};
        if (const auto error = ValidateWaterConfig(config))
            return error;
        if (!world || generation == 0)
            return WaterError{WaterErrorCode::INVALID_ARGUMENT, "Water requires a World identity and nonzero generation"};

        state.config     = config;
        state.source     = config.initial;
        state.target     = config.initial;
        state.timeScale  = config.timeScale;
        state.paused     = config.paused;
        stamp.world      = world;
        stamp.generation = generation;
        bodies.clear();
        defaultBody.reset();
        EnsureDefaultBody();
        ready = true;
        Publish();
        return {};
    }

    void WaterSession::EnsureDefaultBody()
    {
        if (!bodies.empty() || !state.config.enableDefaultOcean) {
            if (!bodies.empty())
                defaultBody.reset();
            return;
        }
        if (!defaultBody) {
            defaultBody = std::make_unique<OceanWaterBody>(
                Uuid::Create(), state.config.defaultOcean,
                std::make_unique<GerstnerWaveSimulator>(state.config.defaultGerstner),
                std::make_unique<InfiniteOceanGeometry>());
        }
    }

    bool WaterSession::HasBodyRevision(const Uuid &id, uint64_t revision) const
    {
        return std::any_of(bodies.begin(), bodies.end(), [&](const BodyEntry &entry) {
            return entry.id == id && entry.revision == revision && entry.body != nullptr;
        });
    }

    void WaterSession::SyncBodies(std::span<SyncedWaterBodyInput> incoming)
    {
        std::vector<BodyEntry> next;
        const size_t           limit = std::min<size_t>(incoming.size(), WaterStateLimits::MAX_WATER_BODIES);
        next.reserve(limit);

        for (size_t i = 0; i < limit; ++i) {
            auto &item = incoming[i];
            if (!item.id)
                continue;
            const auto existing = std::find_if(bodies.begin(), bodies.end(), [&](const BodyEntry &entry) {
                return entry.id == item.id && entry.revision == item.revision && entry.body != nullptr;
            });
            if (existing != bodies.end()) {
                next.push_back(std::move(*existing));
                existing->body.reset();
            } else if (item.body) {
                next.push_back(BodyEntry{item.id, item.revision, std::move(item.body)});
            }
        }
        bodies = std::move(next);
        if (bodies.empty())
            EnsureDefaultBody();
        else
            defaultBody.reset();
    }

    void WaterSession::SetExternalWind(std::optional<Vector3> wind)
    {
        externalWind = wind;
    }

    void WaterSession::SetBedHeightProvider(std::shared_ptr<const IWaterBedHeightProvider> provider)
    {
        bedHeightProvider = std::move(provider);
        if (ready && !stopped)
            Publish();
    }

    void WaterSession::ClearBedHeightProviderIfMatch(const std::shared_ptr<const IWaterBedHeightProvider> &expected)
    {
        if (!expected || bedHeightProvider != expected)
            return;
        bedHeightProvider.reset();
        if (ready && !stopped)
            Publish();
    }

    WaterResult<uint64_t> WaterSession::Enqueue(const WaterCommand &command)
    {
        if (!ready || stopped)
            return WaterError{stopped ? WaterErrorCode::STOPPED : WaterErrorCode::NOT_READY, "Water session is not accepting commands"};
        if (static_cast<uint32_t>(command.type) >= static_cast<uint32_t>(WaterCommandType::END) ||
            !std::isfinite(command.value) || command.value < 0.0) {
            return WaterError{WaterErrorCode::INVALID_ARGUMENT, "Invalid Water command type or value"};
        }

        if (command.type == WaterCommandType::TRANSITION) {
            if (const auto error = ValidateWaterGlobalState(command.target))
                return *error;
            if (command.value > WaterLimits::MAX_TRANSITION_SECONDS)
                return WaterError{WaterErrorCode::INVALID_ARGUMENT, "Water transition duration exceeds its supported range"};
        } else if (command.type == WaterCommandType::SYNC_WAVE_CLOCK) {
            if (const auto error = ValidateWaterWaveSync(command.sync))
                return *error;
        } else if (command.type == WaterCommandType::APPLY_WAVE_DISTURBANCE) {
            if (const auto error = ValidateWaveDisturbance(command.disturbance))
                return *error;
        } else if ((command.type == WaterCommandType::SEEK && command.value > WaterLimits::MAX_SIMULATION_SECONDS) ||
                   (command.type == WaterCommandType::SET_TIME_SCALE && command.value > WaterLimits::MAX_TIME_SCALE)) {
            return WaterError{WaterErrorCode::INVALID_ARGUMENT, "Water command value exceeds its supported range"};
        }

        if (pending.size() + completions.size() >= state.config.commandCapacity || state.nextCommandId >= WaterLimits::MAX_COMMAND_ID)
            return WaterError{WaterErrorCode::CAPACITY, "Water command or completion capacity is exhausted"};

        const auto id = state.nextCommandId++;
        pending.emplace_back(id, command);
        return id;
    }

    WaterStatus WaterSession::Advance(double elapsedSeconds, bool advanceTime)
    {
        if (!ready || stopped)
            return WaterError{stopped ? WaterErrorCode::STOPPED : WaterErrorCode::NOT_READY, "Water session cannot advance"};
        if (!std::isfinite(elapsedSeconds) || elapsedSeconds < 0.0 || elapsedSeconds > WaterLimits::MAX_ELAPSED_SECONDS)
            return WaterError{WaterErrorCode::INVALID_ARGUMENT, "Water elapsed time must be finite and within range"};

        auto next      = state;
        auto nextClock = stamp.clockRevision;
        std::vector<std::pair<Uuid, WaveDisturbance>> disturbances;

        for (const auto &[id, command] : pending) {
            switch (command.type) {
            case WaterCommandType::TRANSITION:
                next.source             = EvaluateWater(next);
                next.target             = command.target;
                next.transitionStart    = next.simulationSeconds;
                next.transitionDuration = command.value;
                break;
            case WaterCommandType::PAUSE:
                next.paused = true;
                break;
            case WaterCommandType::RESUME:
                next.paused = false;
                break;
            case WaterCommandType::SET_TIME_SCALE:
                next.timeScale = command.value;
                break;
            case WaterCommandType::SEEK:
                next.simulationSeconds = command.value;
                next.timeDebt          = 0.0;
                ++nextClock;
                break;
            case WaterCommandType::SYNC_WAVE_CLOCK:
                next.sync              = command.sync;
                next.syncAnchorSeconds = next.simulationSeconds;
                ++nextClock;
                break;
            case WaterCommandType::APPLY_WAVE_DISTURBANCE:
                disturbances.emplace_back(command.targetBodyId, command.disturbance);
                break;
            default:
                break;
            }
        }

        if (const auto error = ValidateWaterCheckpoint(next))
            return error;

        double      advancedSeconds = 0.0;
        WaterStatus advanceError;
        if (advanceTime && !next.paused) {
            auto advanced = next;
            advanced.timeDebt += elapsedSeconds * advanced.timeScale;
            advanceError = ValidateWaterCheckpoint(advanced);
            if (!advanceError) {
                uint32_t     steps         = 0;
                const double stepTolerance = advanced.config.stepSeconds * 8.0 * std::numeric_limits<double>::epsilon();
                while (steps < advanced.config.maxSteps && advanced.timeDebt >= advanced.config.stepSeconds - stepTolerance) {
                    advanced.timeDebt = std::max(0.0, advanced.timeDebt - advanced.config.stepSeconds);
                    advanced.simulationSeconds += advanced.config.stepSeconds;
                    advancedSeconds += advanced.config.stepSeconds;
                    ++advanced.tick;
                    ++steps;
                }
                advanceError = ValidateWaterCheckpoint(advanced);
            }
            if (!advanceError)
                next = std::move(advanced);
        }

        if (advanceError)
            advanceError = WaterError{WaterErrorCode::CAPACITY, "Water time increment exceeds the supported time or tick range"};
        if (advanceError && pending.empty())
            return advanceError;

        const double nextPhase = ComputeWavePhaseSeconds(next);
        for (const auto &[targetId, impulse] : disturbances) {
            if (!bodies.empty()) {
                for (auto &entry : bodies) {
                    if (entry.body && (!targetId || entry.id == targetId || entry.body->GetId() == targetId))
                        entry.body->ApplyDisturbance(impulse);
                }
            } else if (defaultBody) {
                defaultBody->ApplyDisturbance(impulse);
            }
        }

        if (!bodies.empty()) {
            for (auto &entry : bodies) {
                if (entry.body)
                    entry.body->Step(advancedSeconds, nextPhase);
            }
        } else if (defaultBody) {
            defaultBody->Step(advancedSeconds, nextPhase);
        }

        state               = next;
        stamp.clockRevision = nextClock;
        for (const auto &[id, command] : pending)
            completions.push_back({id, WaterCommandOutcome::APPLIED});
        pending.clear();
        Publish();
        return advanceError;
    }

    void WaterSession::Publish()
    {
        auto next      = std::make_shared<WaterSnapshot>();
        stamp.tick     = state.tick;
        ++stamp.revision;
        next->stamp = stamp;
        next->state = EvaluateWater(state);
        if (externalWind)
            next->state.wind = *externalWind;
        next->sync              = state.sync;
        next->simulationSeconds = state.simulationSeconds;
        next->wavePhaseSeconds  = ComputeWavePhaseSeconds(state);
        next->timeScale         = state.timeScale;
        next->paused            = state.paused;
        next->stopped           = stopped;
        next->bedHeightProvider = bedHeightProvider;

        if (!bodies.empty()) {
            next->bodies.reserve(bodies.size());
            for (const auto &entry : bodies) {
                if (entry.body)
                    next->bodies.push_back(entry.body->CaptureSurface());
            }
        } else if (defaultBody) {
            next->bodies.push_back(defaultBody->CaptureSurface());
        }

        std::shared_ptr<const WaterSnapshot> nextSnapshot = std::move(next);
        {
            std::lock_guard<std::mutex> lock(publishedMutex);
            published.swap(nextSnapshot);
        }
    }

    void WaterSession::Stop()
    {
        if (!ready || stopped)
            return;
        stopped = true;
        for (const auto &[id, command] : pending)
            completions.push_back({id, WaterCommandOutcome::CANCELLED});
        pending.clear();
        Publish();
    }

    std::shared_ptr<const WaterSnapshot> WaterSession::AcquireSnapshot() const
    {
        std::lock_guard<std::mutex> lock(publishedMutex);
        return published;
    }

    std::vector<WaterCommandCompletion> WaterSession::DrainCompletions()
    {
        std::vector<WaterCommandCompletion> result;
        result.swap(completions);
        return result;
    }

    WaterDiagnostics WaterSession::GetDiagnostics() const
    {
        WaterWaveSyncCapability cap;
        uint32_t                bodyCount = 0;
        if (!bodies.empty()) {
            bodyCount = static_cast<uint32_t>(bodies.size());
            for (const auto &entry : bodies) {
                if (entry.body && entry.body->IsEnabled())
                    cap = CombineSyncCapability(cap, entry.body->GetSyncCapability());
            }
        } else if (defaultBody) {
            bodyCount = 1u;
            if (defaultBody->IsEnabled())
                cap = CombineSyncCapability(cap, defaultBody->GetSyncCapability());
        }
        return {state.timeDebt, static_cast<uint32_t>(pending.size()), static_cast<uint32_t>(completions.size()), bodyCount, ready,
                stopped, cap.syncable, cap.hasTimeIntegration};
    }

    WaterStatus WaterSession::ExportSyncState(WaterSessionSyncState &out) const
    {
        if (!ready || stopped)
            return WaterError{WaterErrorCode::NOT_READY, "Water sync export requires a live initialized session"};

        WaterSessionSyncState syncState;
        syncState.clock.wavePhaseSeconds  = ComputeWavePhaseSeconds(state);
        syncState.clock.simulationSeconds = state.simulationSeconds;
        syncState.clock.timeScale         = state.timeScale;
        syncState.clock.authorityTick     = state.tick;
        syncState.clock.clockRevision     = stamp.clockRevision;
        syncState.clock.paused            = state.paused;
        syncState.source                  = state.source;
        syncState.target                  = state.target;
        syncState.transitionStart         = state.transitionStart;
        syncState.transitionDuration      = state.transitionDuration;
        syncState.externalWind            = externalWind;

        WaterWaveSyncCapability cap;
        const auto exportOne = [&](IWaterBody &body) -> WaterStatus {
            WaterBodySyncState bodySync;
            if (const auto error = body.ExportSyncState(bodySync))
                return error;
            if (body.IsEnabled())
                cap = CombineSyncCapability(cap, bodySync.capability);
            syncState.bodies.push_back(std::move(bodySync));
            return {};
        };

        if (!bodies.empty()) {
            syncState.bodies.reserve(bodies.size());
            for (const auto &entry : bodies) {
                if (!entry.body)
                    continue;
                if (const auto error = exportOne(*entry.body))
                    return error;
            }
        } else if (defaultBody) {
            if (const auto error = exportOne(*defaultBody))
                return error;
        }
        syncState.capability = cap;

        if (const auto error = ValidateWaterSessionSyncState(syncState))
            return error;
        out = std::move(syncState);
        return {};
    }

    WaterStatus WaterSession::ApplySyncState(const WaterSessionSyncState &value)
    {
        if (!ready || stopped)
            return WaterError{WaterErrorCode::NOT_READY, "Water sync import requires a live initialized session"};
        if (const auto error = ValidateWaterSessionSyncState(value))
            return error;

        auto findBodySlot = [&](const Uuid &id) -> std::unique_ptr<IWaterBody> * {
            if (!bodies.empty()) {
                for (auto &entry : bodies) {
                    if (entry.body && (entry.id == id || entry.body->GetId() == id))
                        return &entry.body;
                }
                return nullptr;
            }
            if (defaultBody && defaultBody->GetId() == id)
                return &defaultBody;
            return nullptr;
        };

        // Pre-validate and stage clones so failed imports leave live bodies, state, and snapshot unchanged.
        std::vector<std::pair<std::unique_ptr<IWaterBody> *, const WaterBodySyncState *>> matched;
        matched.reserve(value.bodies.size());
        for (const auto &bodySync : value.bodies) {
            if (!bodySync.capability.syncable)
                continue;
            auto *slot = findBodySlot(bodySync.bodyId);
            if (!slot)
                continue;
            const bool duplicate = std::any_of(matched.begin(), matched.end(), [slot](const auto &pair) {
                return pair.first == slot;
            });
            if (duplicate)
                return WaterError{WaterErrorCode::INVALID_ARGUMENT, "Duplicate target body matched in WaterSessionSyncState"};
            if (const auto error = (*slot)->CanApplySyncState(bodySync))
                return error;
            matched.emplace_back(slot, &bodySync);
        }

        // Preserve default ocean reconstruction when syncing between default-ocean sessions with mismatched generated UUIDs.
        if (bodies.empty() && defaultBody && matched.empty() && value.bodies.size() == 1u &&
            value.bodies[0].bodyType == WaterBodyType::OCEAN && value.bodies[0].capability.syncable) {
            if (const auto error = defaultBody->CanApplySyncState(value.bodies[0]))
                return error;
            matched.emplace_back(&defaultBody, &value.bodies[0]);
        }

        std::vector<std::pair<std::unique_ptr<IWaterBody> *, std::unique_ptr<IWaterBody>>> staged;
        staged.reserve(matched.size());
        for (const auto &[slot, bodySync] : matched) {
            auto cloned = (*slot)->Clone();
            if (!cloned)
                return WaterError{WaterErrorCode::INCOMPATIBLE, "Water body clone failed during sync import"};
            if (const auto error = cloned->ApplySyncState(*bodySync, value.clock.wavePhaseSeconds))
                return error;
            staged.emplace_back(slot, std::move(cloned));
        }

        for (auto &[slot, nextBody] : staged)
            *slot = std::move(nextBody);

        state.simulationSeconds       = value.clock.simulationSeconds;
        state.timeScale               = value.clock.timeScale;
        state.paused                  = value.clock.paused;
        state.tick                    = value.clock.authorityTick;
        state.timeDebt                = 0.0;
        state.source                  = value.source;
        state.target                  = value.target;
        state.transitionStart         = value.transitionStart;
        state.transitionDuration      = value.transitionDuration;
        state.sync.serverWaveSeconds  = value.clock.wavePhaseSeconds;
        state.sync.phaseOffsetSeconds = 0.0;
        state.sync.authorityTick      = value.clock.authorityTick;
        state.sync.synchronized       = true;
        state.syncAnchorSeconds       = value.clock.simulationSeconds;
        externalWind                  = value.externalWind;
        ++stamp.clockRevision;
        pending.clear();
        Publish();
        return {};
    }

    WaterStatus WaterSession::Save(WaterCheckpoint &out) const
    {
        if (!ready || stopped)
            return WaterError{WaterErrorCode::NOT_READY, "Water checkpoint requires a live initialized session"};
        if (!pending.empty() || !completions.empty())
            return WaterError{WaterErrorCode::BUSY, "Drain Water commands and completions before checkpointing"};
        out = state;
        return {};
    }

    WaterStatus WaterSession::Restore(const WaterCheckpoint &value)
    {
        if (!ready || stopped)
            return WaterError{WaterErrorCode::NOT_READY, "Water restore requires a live initialized session"};
        if (!pending.empty() || !completions.empty())
            return WaterError{WaterErrorCode::BUSY, "Drain Water commands and completions before restoring"};
        if (const auto error = ValidateWaterCheckpoint(value))
            return error;
        const auto nextId   = std::max(state.nextCommandId, value.nextCommandId);
        state               = value;
        state.nextCommandId = nextId;
        ++stamp.clockRevision;
        Publish();
        return {};
    }
} // namespace sky::water
