//
// Created on 2026/12/17.
//

#include <water/body/LakeWaterBody.h>

#include "WaterValidation.h"
#include <algorithm>
#include <cmath>
#include <water/WaterSync.h>
#include <water/geometry/SimpleMeshGeometry.h>
#include <water/wave/WaveParticleSimulator.h>

namespace sky::water {
    namespace {
        class LakeWaterSurface final : public IWaterBodySurface {
        public:
            LakeWaterSurface(Uuid                                  inId,
                             LakeBodyParams                        inParams,
                             std::shared_ptr<const IWaterWaveField> inField,
                             WaterGeometryRenderDesc               inGeom,
                             WaterShadingSettings                  inShading,
                             double                                inPhase)
                : id(inId)
                , params(inParams)
                , field(std::move(inField))
                , geomDesc(inGeom)
                , shading(inShading)
                , phaseSeconds(inPhase)
            {
            }

            Uuid          GetId() const override { return id; }
            WaterBodyType GetType() const override { return WaterBodyType::LAKE; }
            int32_t       GetPriority() const override { return 10; }
            bool          IsEnabled() const override { return params.enabled; }
            WaterWaveSyncCapability GetSyncCapability() const override
            {
                return field ? field->GetSyncCapability() : WaterWaveSyncCapability{true, false};
            }

            bool ContainsXZ(const Vector3 &position) const override
            {
                return position.x >= params.boundsMin.x && position.x <= params.boundsMax.x &&
                       position.z >= params.boundsMin.z && position.z <= params.boundsMax.z;
            }

            WaterStatus SampleSurface(const Vector3          &position,
                                      const WaterGlobalState &global,
                                      WaterSurfaceSample     &out) const override
            {
                WaterWaveSample wave;
                if (field) {
                    if (const auto error = field->SampleWave({position.x, position.z}, wave))
                        return error;
                }
                const float windMag = std::sqrt(global.wind.x * global.wind.x + global.wind.z * global.wind.z);
                const float rippleAmp =
                    params.windRippleAmplitude * std::clamp(windMag * 0.1f + 0.25f, 0.f, 2.f) / (1.f + params.damping * 0.1f);
                const float ripple = rippleAmp * std::sin((position.x + position.z) * params.windRippleScale -
                                                          static_cast<float>(phaseSeconds) * 1.8f);

                out.surfaceHeight   = params.surfaceElevation + global.waterLevelOffset + ripple + wave.displacement.y;
                out.waterDepth      = params.depth;
                out.displacement    = {wave.displacement.x, ripple + wave.displacement.y, wave.displacement.z};
                out.normal          = wave.normal;
                out.velocity        = {global.wind.x * 0.02f + wave.orbitalVelocity.x, wave.orbitalVelocity.y,
                                       global.wind.z * 0.02f + wave.orbitalVelocity.z};
                out.foamFactor      = std::clamp(wave.crestFoam * global.foamScale, 0.f, 1.f);
                out.bodyType        = WaterBodyType::LAKE;
                out.insideWaterBody = ContainsXZ(position);
                return {};
            }

            WaterRenderBodyDraw BuildRenderDraw(const WaterGlobalState &global) const override
            {
                WaterRenderBodyDraw draw;
                draw.bodyType      = WaterBodyType::LAKE;
                draw.boundsMin     = params.boundsMin;
                draw.boundsMax     = params.boundsMax;
                draw.modelMatrix   = Matrix4::Identity();
                draw.baseElevation = params.surfaceElevation + global.waterLevelOffset;
                draw.bedElevation  = draw.baseElevation - params.depth;
                if (!field || !field->ExtractGerstnerConfig(draw.gerstner))
                    draw.gerstner.waveCount = 0;
                if (field)
                    field->ExportGpuImpulses(draw.impulseOriginsRadii, draw.impulseAmpsDirs, draw.gpuImpulseCount);
                draw.geometry             = geomDesc;
                draw.geometry.elevation   = draw.baseElevation;
                draw.shading              = shading;
                draw.proceduralMisc.w     = params.windRippleAmplitude;
                draw.lakeRippleOrWaterfall = {params.windRippleScale, params.damping, 0.f, 0.f};
                const auto cap             = GetSyncCapability();
                draw.syncable              = cap.syncable;
                draw.hasTimeIntegration    = cap.hasTimeIntegration;
                return draw;
            }

        private:
            Uuid                                   id;
            LakeBodyParams                         params;
            std::shared_ptr<const IWaterWaveField> field;
            WaterGeometryRenderDesc                geomDesc;
            WaterShadingSettings                   shading;
            double                                 phaseSeconds = 0.0;
        };
    } // namespace

    WaterStatus ValidateLakeBodyParams(const LakeBodyParams &value)
    {
        if (!detail::InRange(value.surfaceElevation, -WaterStateLimits::MAX_ELEVATION, WaterStateLimits::MAX_ELEVATION) ||
            !detail::InRange(value.depth, 0.01, WaterStateLimits::MAX_DEPTH) ||
            !detail::InRange(value.windRippleAmplitude, 0.0, WaterStateLimits::MAX_WAVE_AMPLITUDE) ||
            !detail::InRange(value.windRippleScale, 0.0, 100.0) ||
            !detail::InRange(value.damping, 0.0, 100.0) ||
            !detail::FiniteVec3(value.boundsMin) || !detail::FiniteVec3(value.boundsMax) ||
            value.boundsMin.x > value.boundsMax.x || value.boundsMin.y > value.boundsMax.y || value.boundsMin.z > value.boundsMax.z) {
            return WaterError{WaterErrorCode::INVALID_ARGUMENT, "Invalid LakeBodyParams"};
        }
        return {};
    }

    LakeWaterBody::LakeWaterBody(Uuid                                 inId,
                                 LakeBodyParams                       inParams,
                                 std::unique_ptr<IWaterWaveSimulator> inSimulator,
                                 std::unique_ptr<IWaterGeometry>      inGeometry,
                                 WaterShadingSettings                 inShading)
        : id(inId ? inId : Uuid::Create())
        , params(inParams)
        , simulator(inSimulator ? std::move(inSimulator) : std::make_unique<WaveParticleSimulator>())
        , geometry(inGeometry ? std::move(inGeometry) : std::make_unique<SimpleMeshGeometry>())
        , shading(inShading)
    {
    }

    WaterStatus LakeWaterBody::ExportSyncState(WaterBodySyncState &out) const
    {
        WaterBodySyncState state;
        state.bodyId     = id;
        state.bodyType   = WaterBodyType::LAKE;
        state.capability = GetSyncCapability();
        if (state.capability.syncable && simulator) {
            WaterWaveSimulatorSyncState waveState;
            if (const auto error = simulator->ExportSyncState(waveState))
                return error;
            state.wave = std::move(waveState);
        }
        out = std::move(state);
        return {};
    }

    WaterStatus LakeWaterBody::CanApplySyncState(const WaterBodySyncState &state) const
    {
        if (state.bodyType != WaterBodyType::LAKE || !state.capability.syncable || !state.wave.has_value())
            return WaterError{WaterErrorCode::INCOMPATIBLE, "Sync state is incompatible with LakeWaterBody"};
        if (!simulator)
            return WaterError{WaterErrorCode::NOT_READY, "LakeWaterBody simulator unavailable"};
        return simulator->CanApplySyncState(*state.wave);
    }

    WaterStatus LakeWaterBody::ApplySyncState(const WaterBodySyncState &state, double wavePhaseSeconds)
    {
        if (const auto error = CanApplySyncState(state))
            return error;
        if (const auto error = simulator->ApplySyncState(*state.wave, wavePhaseSeconds))
            return error;
        latestPhaseSeconds = wavePhaseSeconds;
        return {};
    }

    WaterStatus LakeWaterBody::Validate() const
    {
        if (const auto error = ValidateLakeBodyParams(params))
            return error;
        if (const auto error = ValidateWaterShading(shading))
            return error;
        if (!simulator)
            return WaterError{WaterErrorCode::INVALID_ARGUMENT, "LakeWaterBody requires a wave simulator"};
        if (const auto error = simulator->Validate())
            return error;
        if (!geometry)
            return WaterError{WaterErrorCode::INVALID_ARGUMENT, "LakeWaterBody requires geometry"};
        return geometry->Validate();
    }

    void LakeWaterBody::Step(double dtSeconds, double wavePhaseSeconds)
    {
        latestPhaseSeconds = wavePhaseSeconds;
        if (simulator)
            simulator->Step(dtSeconds, wavePhaseSeconds);
    }

    WaterStatus LakeWaterBody::ApplyDisturbance(const WaveDisturbance &impulse)
    {
        if (!simulator)
            return WaterError{WaterErrorCode::NOT_READY, "LakeWaterBody simulator unavailable"};
        return simulator->ApplyDisturbance(impulse);
    }

    std::shared_ptr<const IWaterBodySurface> LakeWaterBody::CaptureSurface() const
    {
        const auto field = simulator ? simulator->CaptureField() : nullptr;
        const auto geomDesc = geometry ? geometry->DescribeRender(params.boundsMin, params.boundsMax, params.surfaceElevation)
                                       : WaterGeometryRenderDesc{};
        return std::make_shared<LakeWaterSurface>(id, params, field, geomDesc, shading, latestPhaseSeconds);
    }

    std::unique_ptr<IWaterBody> LakeWaterBody::Clone() const
    {
        auto copy = std::make_unique<LakeWaterBody>(
            id, params, simulator ? simulator->Clone() : nullptr, geometry ? geometry->Clone() : nullptr, shading);
        copy->latestPhaseSeconds = latestPhaseSeconds;
        return copy;
    }
} // namespace sky::water
