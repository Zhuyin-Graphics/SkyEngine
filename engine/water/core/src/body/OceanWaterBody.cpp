//
// Created on 2026/12/17.
//

#include <water/body/OceanWaterBody.h>

#include "WaterValidation.h"
#include <algorithm>
#include <cmath>
#include <mutex>
#include <water/WaterSync.h>
#include <water/geometry/InfiniteOceanGeometry.h>
#include <water/wave/GerstnerWaveSimulator.h>

namespace sky::water {
    namespace {
        struct OceanFftCpuCache {
            std::mutex                              mutex;
            OceanFftResolvedParams                  resolved;
            std::shared_ptr<const OceanFftH0Table>  h0;
            std::shared_ptr<const OceanFftCpuField> field;
            double                                  phaseSeconds = -1.0;

            std::shared_ptr<const OceanFftCpuField> GetOrEvaluate(const OceanFftResolvedParams &next, double phase)
            {
                std::lock_guard<std::mutex> lock(mutex);
                const bool sameH0 = h0 && next.MatchesH0(resolved);
                if (sameH0 && field && phaseSeconds == phase && resolved.speedScale == next.speedScale &&
                    resolved.foamScale == next.foamScale && resolved.lambdas == next.lambdas &&
                    resolved.foamBiases == next.foamBiases) {
                    return field;
                }
                if (!sameH0)
                    h0 = BuildOceanFftH0Table(next);
                resolved     = next;
                phaseSeconds = phase;
                field        = h0 ? OceanFftCpuField::Evaluate(next, *h0, phase) : nullptr;
                return field;
            }

            void Reset()
            {
                std::lock_guard<std::mutex> lock(mutex);
                resolved     = {};
                h0.reset();
                field.reset();
                phaseSeconds = -1.0;
            }
        };

        class OceanWaterSurface final : public IWaterBodySurface {
        public:
            OceanWaterSurface(Uuid                                  inId,
                              OceanBodyParams                       inParams,
                              std::shared_ptr<const IWaterWaveField> inField,
                              WaterGeometryRenderDesc               inGeom,
                              WaterShadingSettings                  inShading,
                              std::shared_ptr<OceanFftCpuCache>     inFftCache,
                              double                                inPhase)
                : id(inId)
                , params(inParams)
                , field(std::move(inField))
                , geomDesc(inGeom)
                , shading(inShading)
                , fftCache(std::move(inFftCache))
                , phaseSeconds(inPhase)
            {
            }

            Uuid          GetId() const override { return id; }
            WaterBodyType GetType() const override { return WaterBodyType::OCEAN; }
            int32_t       GetPriority() const override { return 0; }
            bool          IsEnabled() const override { return params.enabled; }
            WaterWaveSyncCapability GetSyncCapability() const override
            {
                return field ? field->GetSyncCapability() : WaterWaveSyncCapability{true, false};
            }

            bool ContainsXZ(const Vector3 &position) const override
            {
                if (params.infinite)
                    return true;
                return position.x >= params.boundsMin.x && position.x <= params.boundsMax.x &&
                       position.z >= params.boundsMin.z && position.z <= params.boundsMax.z;
            }

            WaterStatus SampleSurface(const Vector3          &position,
                                      const WaterGlobalState &global,
                                      WaterSurfaceSample     &out) const override
            {
                GerstnerWaveConfig gerstner{0};
                const bool hasGerstner = field && field->ExtractGerstnerConfig(gerstner);
                if (!hasGerstner)
                    gerstner.waveCount = 0;

                const OceanFftResolvedParams fftResolved = ResolveOceanFftRuntimeParams(params.fft, gerstner, global.wind);
                WaterWaveSample              wave;
                if (fftResolved.active) {
                    if (!std::isfinite(position.x) || !std::isfinite(position.z))
                        return WaterError{WaterErrorCode::INVALID_ARGUMENT, "Ocean sample position must be finite"};
                    std::shared_ptr<const OceanFftCpuField> cpuField;
                    if (fftCache) {
                        cpuField = fftCache->GetOrEvaluate(fftResolved, phaseSeconds);
                    } else if (const auto h0 = BuildOceanFftH0Table(fftResolved)) {
                        cpuField = OceanFftCpuField::Evaluate(fftResolved, *h0, phaseSeconds);
                    }
                    if (cpuField) {
                        const OceanFftCpuSample fftSample = cpuField->Sample({position.x, position.z});
                        wave.displacement                 = fftSample.displacement;
                        wave.normal                       = fftSample.normal;
                        wave.orbitalVelocity              = fftSample.orbitalVelocity;
                        wave.crestFoam                    = fftSample.crestFoam;
                    }
                    if (field) {
                        WaterWaveSample extra;
                        if (const auto error = field->SampleNonGerstnerWave({position.x, position.z}, extra))
                            return error;
                        wave.displacement += extra.displacement;
                        wave.orbitalVelocity += extra.orbitalVelocity;
                        wave.crestFoam = std::clamp(wave.crestFoam + extra.crestFoam, 0.f, 1.f);
                        Vector3 combinedN{wave.normal.x + extra.normal.x, wave.normal.y + extra.normal.y - 1.f,
                                          wave.normal.z + extra.normal.z};
                        if (combinedN.Dot(combinedN) <= 1e-8f)
                            combinedN = {0.f, 1.f, 0.f};
                        else
                            combinedN.Normalize();
                        wave.normal = combinedN;
                    }
                } else if (field) {
                    if (const auto error = field->SampleWave({position.x, position.z}, wave))
                        return error;
                }

                const float baseY     = params.seaLevel + global.waterLevelOffset;
                const float baseDepth = std::max(0.f, baseY - params.bedElevation);
                Vector3     disp      = wave.displacement;
                Vector3     vel{global.ambientCurrent.x + global.wind.x * 0.05f + wave.orbitalVelocity.x,
                            wave.orbitalVelocity.y,
                            global.ambientCurrent.y + global.wind.z * 0.05f + wave.orbitalVelocity.z};
                Vector3     normal    = wave.normal;
                float       foam      = wave.crestFoam;

                if (params.wavelet.enabled && params.wavelet.amplitude > 0.f) {
                    const float att   = std::exp(-params.wavelet.damping * 0.01f * std::abs(position.x + position.z));
                    const float phase = (position.x + position.z) * 0.7f * params.wavelet.frequencyScale -
                                        params.wavelet.propagationSpeed * static_cast<float>(phaseSeconds);
                    disp.y += params.wavelet.amplitude * att * std::sin(phase);
                    const float slope = params.wavelet.amplitude * att * 0.7f * params.wavelet.frequencyScale * std::cos(phase);
                    normal.x -= slope;
                    normal.z -= slope;
                    normal.Normalize();
                }

                if (params.procedural.current.enabled) {
                    vel.x += params.procedural.current.velocity.x;
                    vel.z += params.procedural.current.velocity.y;
                    if (params.procedural.current.swirlScale > 0.f) {
                        const float swirl = std::sin(position.x * 0.05f - position.z * 0.05f) * params.procedural.current.swirlScale;
                        vel.x += -params.procedural.current.velocity.y * swirl;
                        vel.z += params.procedural.current.velocity.x * swirl;
                    }
                }

                if (params.procedural.breakingWave.enabled && wave.crestFoam > params.procedural.breakingWave.crestThreshold) {
                    const float excess = wave.crestFoam - params.procedural.breakingWave.crestThreshold;
                    disp.x += params.procedural.breakingWave.forwardRoll * excess;
                    foam += excess * params.procedural.breakingWave.foamGeneration * 2.f;
                }

                if (params.procedural.whirlpool.enabled &&
                    params.procedural.whirlpool.outerRadius > params.procedural.whirlpool.coreRadius) {
                    const auto &wp   = params.procedural.whirlpool;
                    const float rx   = position.x - wp.centerXZ.x;
                    const float rz   = position.z - wp.centerXZ.y;
                    const float dist = std::sqrt(rx * rx + rz * rz);
                    if (dist < wp.outerRadius) {
                        const float u    = 1.f - std::clamp((dist - wp.coreRadius) / (wp.outerRadius - wp.coreRadius), 0.f, 1.f);
                        const float pull = u * u;
                        disp.y -= wp.drawdownDepth * pull;
                        if (dist > 1e-4f) {
                            const float invD = 1.f / dist;
                            vel.x += -rz * invD * wp.tangentialSpeed * pull;
                            vel.z += rx * invD * wp.tangentialSpeed * pull;
                            const float dPull = 2.f * u / std::max(0.01f, wp.outerRadius - wp.coreRadius);
                            const float slope = wp.drawdownDepth * dPull;
                            normal.x += rx * invD * slope;
                            normal.z += rz * invD * slope;
                            normal.Normalize();
                        }
                        foam += pull * 0.6f;
                    }
                }

                if (params.procedural.shoreline.enabled && params.procedural.shoreline.depthThreshold > 0.f &&
                    baseDepth < params.procedural.shoreline.depthThreshold) {
                    const float shallow = 1.f - std::clamp(baseDepth / params.procedural.shoreline.depthThreshold, 0.f, 1.f);
                    disp.y += params.procedural.shoreline.surgeAmplitude * shallow *
                              std::sin(static_cast<float>(phaseSeconds) * 1.4f + position.x * 0.25f);
                    foam += shallow * params.procedural.shoreline.foamIntensity;
                }

                out.surfaceHeight   = baseY + disp.y;
                out.waterDepth      = std::max(0.f, out.surfaceHeight - params.bedElevation);
                out.displacement    = disp;
                out.normal          = normal;
                out.velocity        = vel;
                out.foamFactor      = std::clamp(foam * global.foamScale, 0.f, 1.f);
                out.bodyType        = WaterBodyType::OCEAN;
                out.insideWaterBody = ContainsXZ(position);
                return {};
            }

            WaterRenderBodyDraw BuildRenderDraw(const WaterGlobalState &global) const override
            {
                WaterRenderBodyDraw draw;
                draw.bodyType               = WaterBodyType::OCEAN;
                draw.boundsMin              = params.boundsMin;
                draw.boundsMax              = params.boundsMax;
                draw.modelMatrix            = Matrix4::Identity();
                draw.baseElevation          = params.seaLevel + global.waterLevelOffset;
                draw.bedElevation           = params.bedElevation;
                draw.flowVelocity           = params.procedural.current.enabled ? params.procedural.current.velocity : Vector2{};
                draw.shorelineFoamIntensity = params.procedural.shoreline.enabled ? params.procedural.shoreline.foamIntensity : 0.f;
                draw.whirlpoolDrawdown      = params.procedural.whirlpool.enabled ? params.procedural.whirlpool.drawdownDepth : 0.f;
                if (!field || !field->ExtractGerstnerConfig(draw.gerstner))
                    draw.gerstner.waveCount = 0;
                if (field)
                    field->ExportGpuImpulses(draw.impulseOriginsRadii, draw.impulseAmpsDirs, draw.gpuImpulseCount);

                float          ampSum    = 0.f;
                const uint32_t waveCount = std::min<uint32_t>(draw.gerstner.waveCount, WaterStateLimits::MAX_GERSTNER_WAVES);
                for (uint32_t i = 0; i < waveCount; ++i)
                    ampSum += draw.gerstner.waves[i].amplitude;
                const float surge      = params.procedural.shoreline.enabled ? params.procedural.shoreline.surgeAmplitude : 0.f;
                const float waveletAmp = params.wavelet.enabled ? params.wavelet.amplitude : 0.f;
                const float fftAmpMult = params.fft.enabled ? std::max(1.f, params.fft.amplitudeScale) : 1.f;

                draw.fft                            = params.fft;
                draw.geometry                       = geomDesc;
                draw.geometry.elevation             = draw.baseElevation;
                draw.geometry.verticalBoundsPadding = std::max(1.f, ampSum * fftAmpMult + surge + waveletAmp + draw.whirlpoolDrawdown + 1.f);
                draw.shading                        = shading;
                if (params.wavelet.enabled) {
                    draw.waveletParams = {params.wavelet.amplitude, params.wavelet.frequencyScale,
                                          params.wavelet.propagationSpeed, params.wavelet.damping};
                }
                if (params.procedural.whirlpool.enabled &&
                    params.procedural.whirlpool.outerRadius > params.procedural.whirlpool.coreRadius) {
                    draw.whirlpoolParams = {params.procedural.whirlpool.centerXZ.x, params.procedural.whirlpool.centerXZ.y,
                                            params.procedural.whirlpool.outerRadius, params.procedural.whirlpool.coreRadius};
                    draw.whirlpoolMotionAndBreaking.x = params.procedural.whirlpool.tangentialSpeed;
                    draw.whirlpoolMotionAndBreaking.y = params.procedural.whirlpool.drawdownDepth;
                }
                if (params.procedural.breakingWave.enabled) {
                    draw.whirlpoolMotionAndBreaking.z = params.procedural.breakingWave.crestThreshold;
                    draw.whirlpoolMotionAndBreaking.w = params.procedural.breakingWave.foamGeneration;
                    draw.lakeRippleOrWaterfall.z      = params.procedural.breakingWave.forwardRoll;
                }
                if (params.procedural.shoreline.enabled) {
                    draw.proceduralMisc.x = params.procedural.shoreline.depthThreshold;
                    draw.proceduralMisc.y = params.procedural.shoreline.surgeAmplitude;
                }
                if (params.procedural.current.enabled) {
                    draw.proceduralMisc.z = params.procedural.current.swirlScale;
                }
                const auto cap          = GetSyncCapability();
                draw.syncable           = cap.syncable;
                draw.hasTimeIntegration = cap.hasTimeIntegration;
                return draw;
            }

        private:
            Uuid                                   id;
            OceanBodyParams                        params;
            std::shared_ptr<const IWaterWaveField> field;
            WaterGeometryRenderDesc                geomDesc;
            WaterShadingSettings                   shading;
            std::shared_ptr<OceanFftCpuCache>      fftCache;
            double                                 phaseSeconds = 0.0;
        };
    } // namespace

    WaterStatus ValidateOceanBodyParams(const OceanBodyParams &value)
    {
        if (!detail::InRange(value.seaLevel, -WaterStateLimits::MAX_ELEVATION, WaterStateLimits::MAX_ELEVATION) ||
            !detail::InRange(value.bedElevation, -WaterStateLimits::MAX_ELEVATION, WaterStateLimits::MAX_ELEVATION) ||
            value.bedElevation > value.seaLevel ||
            !detail::FiniteVec3(value.boundsMin) || !detail::FiniteVec3(value.boundsMax) ||
            value.boundsMin.x > value.boundsMax.x || value.boundsMin.y > value.boundsMax.y || value.boundsMin.z > value.boundsMax.z) {
            return WaterError{WaterErrorCode::INVALID_ARGUMENT, "Invalid OceanBodyParams elevations or bounds"};
        }
        if (const auto error = ValidateOceanFftSettings(value.fft))
            return error;
        const auto &wl = value.wavelet;
        if (!detail::InRange(wl.amplitude, 0.0, WaterStateLimits::MAX_WAVE_AMPLITUDE) ||
            !detail::InRange(wl.frequencyScale, 0.0, 1000.0) ||
            !detail::InRange(wl.propagationSpeed, 0.0, WaterStateLimits::MAX_SPEED) ||
            !detail::InRange(wl.damping, 0.0, 100.0)) {
            return WaterError{WaterErrorCode::INVALID_ARGUMENT, "Invalid WaveletSettings"};
        }
        const auto &sh = value.procedural.shoreline;
        if (!detail::InRange(sh.depthThreshold, 0.0, WaterStateLimits::MAX_DEPTH) ||
            !detail::InRange(sh.surgeAmplitude, 0.0, WaterStateLimits::MAX_WAVE_AMPLITUDE) ||
            !detail::InRange(sh.foamIntensity, 0.0, 10.0) ||
            !detail::InRange(sh.falloffDistance, 0.0, WaterStateLimits::MAX_WHIRLPOOL_RADIUS)) {
            return WaterError{WaterErrorCode::INVALID_ARGUMENT, "Invalid ShorelineSettings"};
        }
        const auto &cur = value.procedural.current;
        if (!detail::FiniteVec2(cur.velocity) ||
            !detail::InRange(cur.velocity.x, -WaterStateLimits::MAX_SPEED, WaterStateLimits::MAX_SPEED) ||
            !detail::InRange(cur.velocity.y, -WaterStateLimits::MAX_SPEED, WaterStateLimits::MAX_SPEED) ||
            !detail::InRange(cur.swirlScale, 0.0, 100.0)) {
            return WaterError{WaterErrorCode::INVALID_ARGUMENT, "Invalid OceanCurrentSettings"};
        }
        const auto &bw = value.procedural.breakingWave;
        if (!detail::InRange(bw.crestThreshold, 0.0, 10.0) || !detail::InRange(bw.forwardRoll, 0.0, 100.0) ||
            !detail::InRange(bw.foamGeneration, 0.0, 10.0)) {
            return WaterError{WaterErrorCode::INVALID_ARGUMENT, "Invalid BreakingWaveSettings"};
        }
        const auto &wp = value.procedural.whirlpool;
        if (!detail::FiniteVec2(wp.centerXZ) ||
            !detail::InRange(wp.coreRadius, 0.0, WaterStateLimits::MAX_WHIRLPOOL_RADIUS) ||
            !detail::InRange(wp.outerRadius, wp.coreRadius, WaterStateLimits::MAX_WHIRLPOOL_RADIUS) ||
            !detail::InRange(wp.tangentialSpeed, -WaterStateLimits::MAX_SPEED, WaterStateLimits::MAX_SPEED) ||
            !detail::InRange(wp.drawdownDepth, 0.0, WaterStateLimits::MAX_DEPTH)) {
            return WaterError{WaterErrorCode::INVALID_ARGUMENT, "Invalid WhirlpoolSettings"};
        }
        return {};
    }

    OceanWaterBody::OceanWaterBody(Uuid                                 inId,
                                   OceanBodyParams                      inParams,
                                   std::unique_ptr<IWaterWaveSimulator> inSimulator,
                                   std::unique_ptr<IWaterGeometry>      inGeometry,
                                   WaterShadingSettings                 inShading)
        : id(inId ? inId : Uuid::Create())
        , params(inParams)
        , simulator(inSimulator ? std::move(inSimulator) : std::make_unique<GerstnerWaveSimulator>())
        , geometry(inGeometry ? std::move(inGeometry) : std::make_unique<InfiniteOceanGeometry>())
        , shading(inShading)
        , fftCache(std::make_shared<OceanFftCpuCache>())
    {
    }

    WaterStatus OceanWaterBody::ExportSyncState(WaterBodySyncState &out) const
    {
        WaterBodySyncState state;
        state.bodyId     = id;
        state.bodyType   = WaterBodyType::OCEAN;
        state.capability = GetSyncCapability();
        state.oceanFft   = params.fft;
        if (state.capability.syncable && simulator) {
            WaterWaveSimulatorSyncState waveState;
            if (const auto error = simulator->ExportSyncState(waveState))
                return error;
            state.wave = std::move(waveState);
        }
        out = std::move(state);
        return {};
    }

    WaterStatus OceanWaterBody::CanApplySyncState(const WaterBodySyncState &state) const
    {
        if (state.bodyType != WaterBodyType::OCEAN || !state.capability.syncable || !state.wave.has_value())
            return WaterError{WaterErrorCode::INCOMPATIBLE, "Sync state is incompatible with OceanWaterBody"};
        if (state.oceanFft.has_value()) {
            if (const auto error = ValidateOceanFftSettings(*state.oceanFft))
                return error;
        }
        if (!simulator)
            return WaterError{WaterErrorCode::NOT_READY, "OceanWaterBody simulator unavailable"};
        return simulator->CanApplySyncState(*state.wave);
    }

    WaterStatus OceanWaterBody::ApplySyncState(const WaterBodySyncState &state, double wavePhaseSeconds)
    {
        if (const auto error = CanApplySyncState(state))
            return error;
        if (const auto error = simulator->ApplySyncState(*state.wave, wavePhaseSeconds))
            return error;
        if (state.oceanFft.has_value()) {
            params.fft = *state.oceanFft;
            if (fftCache)
                std::static_pointer_cast<OceanFftCpuCache>(fftCache)->Reset();
        }
        latestPhaseSeconds = wavePhaseSeconds;
        return {};
    }

    WaterStatus OceanWaterBody::Validate() const
    {
        if (const auto error = ValidateOceanBodyParams(params))
            return error;
        if (const auto error = ValidateWaterShading(shading))
            return error;
        if (!simulator)
            return WaterError{WaterErrorCode::INVALID_ARGUMENT, "OceanWaterBody requires a wave simulator"};
        if (const auto error = simulator->Validate())
            return error;
        if (!geometry)
            return WaterError{WaterErrorCode::INVALID_ARGUMENT, "OceanWaterBody requires geometry"};
        return geometry->Validate();
    }

    void OceanWaterBody::Step(double dtSeconds, double wavePhaseSeconds)
    {
        latestPhaseSeconds = wavePhaseSeconds;
        if (simulator)
            simulator->Step(dtSeconds, wavePhaseSeconds);
    }

    WaterStatus OceanWaterBody::ApplyDisturbance(const WaveDisturbance &impulse)
    {
        if (!simulator)
            return WaterError{WaterErrorCode::NOT_READY, "OceanWaterBody simulator unavailable"};
        return simulator->ApplyDisturbance(impulse);
    }

    std::shared_ptr<const IWaterBodySurface> OceanWaterBody::CaptureSurface() const
    {
        const auto field    = simulator ? simulator->CaptureField() : nullptr;
        const auto geomDesc = geometry ? geometry->DescribeRender(params.boundsMin, params.boundsMax, params.seaLevel)
                                       : WaterGeometryRenderDesc{};
        return std::make_shared<OceanWaterSurface>(id, params, field, geomDesc, shading,
                                                   std::static_pointer_cast<OceanFftCpuCache>(fftCache), latestPhaseSeconds);
    }

    std::unique_ptr<IWaterBody> OceanWaterBody::Clone() const
    {
        auto copy = std::make_unique<OceanWaterBody>(
            id, params, simulator ? simulator->Clone() : nullptr, geometry ? geometry->Clone() : nullptr, shading);
        copy->latestPhaseSeconds = latestPhaseSeconds;
        return copy;
    }
} // namespace sky::water
