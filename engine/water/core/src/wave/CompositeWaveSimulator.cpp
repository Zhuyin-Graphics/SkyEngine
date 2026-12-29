//
// Created on 2026/12/17.
//

#include <water/wave/CompositeWaveSimulator.h>

#include <algorithm>
#include <cmath>
#include <water/WaterSync.h>
#include <water/wave/GerstnerWaveSimulator.h>

namespace sky::water {
    namespace {
        template <typename SampleFn>
        WaterStatus SampleCompositeImpl(const std::vector<std::shared_ptr<const IWaterWaveField>> &fields,
                                        const Vector2                                           &positionXZ,
                                        WaterWaveSample                                         &out,
                                        SampleFn                                               &&fn)
        {
            if (!std::isfinite(positionXZ.x) || !std::isfinite(positionXZ.y))
                return WaterError{WaterErrorCode::INVALID_ARGUMENT, "Composite wave sample position must be finite"};

            Vector3 displacement{};
            Vector3 normalAccum{0.f, 1.f, 0.f};
            Vector3 velocity{};
            float   foam = 0.f;

            for (const auto &f : fields) {
                if (!f)
                    continue;
                WaterWaveSample sub;
                if (const auto error = fn(*f, positionXZ, sub))
                    return error;
                displacement += sub.displacement;
                normalAccum += Vector3{sub.normal.x, sub.normal.y - 1.f, sub.normal.z};
                velocity += sub.orbitalVelocity;
                foam += sub.crestFoam;
            }

            const float normSq = normalAccum.Dot(normalAccum);
            if (!std::isfinite(normSq) || normSq <= 1e-8f) {
                normalAccum = {0.f, 1.f, 0.f};
            } else {
                normalAccum.Normalize();
            }
            out.displacement    = displacement;
            out.normal          = normalAccum;
            out.orbitalVelocity = velocity;
            out.crestFoam       = std::clamp(foam, 0.f, 1.f);
            return {};
        }
    } // namespace

    CompositeWaveField::CompositeWaveField(std::vector<std::shared_ptr<const IWaterWaveField>> list)
        : fields(std::move(list))
    {
    }

    WaterWaveSyncCapability CompositeWaveField::GetSyncCapability() const
    {
        WaterWaveSyncCapability combined;
        for (const auto &f : fields) {
            if (f)
                combined = CombineSyncCapability(combined, f->GetSyncCapability());
        }
        return combined;
    }

    WaterStatus CompositeWaveField::SampleWave(const Vector2 &positionXZ, WaterWaveSample &out) const
    {
        return SampleCompositeImpl(fields, positionXZ, out,
                                   [](const IWaterWaveField &field, const Vector2 &pos, WaterWaveSample &sub) {
                                       return field.SampleWave(pos, sub);
                                   });
    }

    WaterStatus CompositeWaveField::SampleNonGerstnerWave(const Vector2 &positionXZ, WaterWaveSample &out) const
    {
        return SampleCompositeImpl(fields, positionXZ, out,
                                   [](const IWaterWaveField &field, const Vector2 &pos, WaterWaveSample &sub) {
                                       return field.SampleNonGerstnerWave(pos, sub);
                                   });
    }

    void CompositeWaveField::ExportGpuImpulses(std::span<Vector4> originsAndRadii,
                                               std::span<Vector4> ampsAndDirs,
                                               uint32_t          &outCount) const
    {
        outCount              = 0;
        const size_t capacity = std::min(originsAndRadii.size(), ampsAndDirs.size());
        for (const auto &f : fields) {
            if (!f || outCount >= capacity)
                continue;
            uint32_t written = 0;
            f->ExportGpuImpulses(originsAndRadii.subspan(outCount, capacity - outCount),
                                 ampsAndDirs.subspan(outCount, capacity - outCount), written);
            outCount += std::min<uint32_t>(written, static_cast<uint32_t>(capacity - outCount));
        }
    }

    bool CompositeWaveField::ExtractGerstnerConfig(GerstnerWaveConfig &out) const
    {
        for (const auto &f : fields) {
            if (f && f->ExtractGerstnerConfig(out))
                return true;
        }
        return false;
    }

    void CompositeWaveSimulator::AddSimulator(std::unique_ptr<IWaterWaveSimulator> simulator)
    {
        if (simulator)
            simulators.push_back(std::move(simulator));
    }

    WaterWaveSyncCapability CompositeWaveSimulator::GetSyncCapability() const
    {
        WaterWaveSyncCapability combined;
        for (const auto &sim : simulators) {
            if (sim)
                combined = CombineSyncCapability(combined, sim->GetSyncCapability());
        }
        return combined;
    }

    WaterStatus CompositeWaveSimulator::ExportSyncState(WaterWaveSimulatorSyncState &out) const
    {
        const auto cap = GetSyncCapability();
        if (!cap.syncable)
            return WaterError{WaterErrorCode::INCOMPATIBLE, "Composite wave simulator contains a non-syncable child"};
        WaterWaveSimulatorSyncState state;
        state.kind       = WaterWaveSimulatorKind::COMPOSITE;
        state.capability = cap;
        state.children.reserve(simulators.size());
        for (const auto &sim : simulators) {
            if (!sim)
                continue;
            WaterWaveSimulatorSyncState childState;
            if (const auto error = sim->ExportSyncState(childState))
                return error;
            state.children.push_back(std::move(childState));
        }
        out = std::move(state);
        return {};
    }

    WaterStatus CompositeWaveSimulator::CanApplySyncState(const WaterWaveSimulatorSyncState &state) const
    {
        if (state.kind != WaterWaveSimulatorKind::COMPOSITE || !state.capability.syncable)
            return WaterError{WaterErrorCode::INCOMPATIBLE, "Sync state is incompatible with CompositeWaveSimulator"};
        size_t nonNullCount = 0;
        for (const auto &sim : simulators) {
            if (sim)
                ++nonNullCount;
        }
        if (state.children.size() != nonNullCount)
            return WaterError{WaterErrorCode::INCOMPATIBLE, "Composite wave simulator child count mismatch"};
        size_t childIdx = 0;
        for (const auto &sim : simulators) {
            if (!sim)
                continue;
            if (const auto error = sim->CanApplySyncState(state.children[childIdx++]))
                return error;
        }
        return {};
    }

    WaterStatus CompositeWaveSimulator::ApplySyncState(const WaterWaveSimulatorSyncState &state, double wavePhaseSeconds)
    {
        if (const auto error = CanApplySyncState(state))
            return error;
        size_t childIdx = 0;
        for (const auto &sim : simulators) {
            if (!sim)
                continue;
            if (const auto error = sim->ApplySyncState(state.children[childIdx++], wavePhaseSeconds))
                return error;
        }
        return {};
    }

    WaterStatus CompositeWaveSimulator::Validate() const
    {
        for (const auto &sim : simulators) {
            if (!sim)
                continue;
            if (const auto error = sim->Validate())
                return error;
        }
        return {};
    }

    void CompositeWaveSimulator::Step(double dtSeconds, double wavePhaseSeconds)
    {
        for (const auto &sim : simulators) {
            if (sim)
                sim->Step(dtSeconds, wavePhaseSeconds);
        }
    }

    WaterStatus CompositeWaveSimulator::ApplyDisturbance(const WaveDisturbance &impulse)
    {
        if (const auto error = ValidateWaveDisturbance(impulse))
            return error;
        for (const auto &sim : simulators) {
            if (!sim)
                continue;
            if (const auto error = sim->ApplyDisturbance(impulse))
                return error;
        }
        return {};
    }

    void CompositeWaveSimulator::Reset()
    {
        for (const auto &sim : simulators) {
            if (sim)
                sim->Reset();
        }
    }

    std::shared_ptr<const IWaterWaveField> CompositeWaveSimulator::CaptureField() const
    {
        std::vector<std::shared_ptr<const IWaterWaveField>> captured;
        captured.reserve(simulators.size());
        for (const auto &sim : simulators) {
            if (sim)
                captured.push_back(sim->CaptureField());
        }
        return std::make_shared<CompositeWaveField>(std::move(captured));
    }

    std::unique_ptr<IWaterWaveSimulator> CompositeWaveSimulator::Clone() const
    {
        auto copy = std::make_unique<CompositeWaveSimulator>();
        for (const auto &sim : simulators) {
            if (sim)
                copy->AddSimulator(sim->Clone());
        }
        return copy;
    }
} // namespace sky::water
