//
// Created on 2026/12/17.
//

#include <water/body/WaterfallWaterBody.h>

#include "WaterValidation.h"
#include <algorithm>
#include <cmath>
#include <water/WaterSync.h>
#include <water/geometry/SimpleMeshGeometry.h>
#include <water/wave/WaveParticleSimulator.h>

namespace sky::water {
    namespace {
        class WaterfallWaterSurface final : public IWaterBodySurface {
        public:
            WaterfallWaterSurface(Uuid                                  inId,
                                  WaterfallBodyParams                   inParams,
                                  std::shared_ptr<const IWaterWaveField> inField,
                                  WaterGeometryRenderDesc               inGeom,
                                  WaterShadingSettings                  inShading)
                : id(inId)
                , params(inParams)
                , invModelMatrix(detail::InvertibleMat4(inParams.modelMatrix) ? inParams.modelMatrix.Inverse() : Matrix4::Identity())
                , field(std::move(inField))
                , geomDesc(inGeom)
                , shading(inShading)
            {
            }

            Uuid          GetId() const override { return id; }
            WaterBodyType GetType() const override { return WaterBodyType::WATERFALL; }
            int32_t       GetPriority() const override { return 30; }
            bool          IsEnabled() const override { return params.enabled; }
            WaterWaveSyncCapability GetSyncCapability() const override
            {
                return field ? field->GetSyncCapability() : WaterWaveSyncCapability{true, false};
            }

            bool ContainsXZ(const Vector3 &position) const override
            {
                return ContainsLocalXZ(WorldToLocal(position));
            }

            WaterStatus SampleSurface(const Vector3          &position,
                                      const WaterGlobalState &global,
                                      WaterSurfaceSample     &out) const override
            {
                const Vector3 local = WorldToLocal(position);
                WaterWaveSample wave;
                if (field) {
                    if (const auto error = field->SampleWave({local.x, local.z}, wave))
                        return error;
                }
                const float spanZ         = std::max(0.01f, params.boundsMax.z - params.boundsMin.z);
                const float t             = std::clamp((local.z - params.boundsMin.z) / spanZ, 0.f, 1.f);
                const float localSurfaceY = params.topElevation - params.dropHeight * t + global.waterLevelOffset + wave.displacement.y;

                out.surfaceHeight   = LocalToWorldPoint({local.x, localSurfaceY, local.z}).y;
                out.waterDepth      = 0.5f;
                out.displacement    = LocalToWorldVector(wave.displacement);
                out.normal          = LocalToWorldNormal({0.f, 0.35f, 0.9367f});
                out.velocity        = LocalToWorldVector({0.f, -params.flowSpeed, params.flowSpeed * 0.4f});
                out.foamFactor      = std::clamp((params.foamTrim + wave.crestFoam) * global.foamScale, 0.f, 1.f);
                out.bodyType        = WaterBodyType::WATERFALL;
                out.insideWaterBody = ContainsLocalXZ(local);
                return {};
            }

            WaterRenderBodyDraw BuildRenderDraw(const WaterGlobalState &global) const override
            {
                WaterRenderBodyDraw draw;
                draw.bodyType               = WaterBodyType::WATERFALL;
                draw.boundsMin              = params.boundsMin;
                draw.boundsMax              = params.boundsMax;
                draw.modelMatrix            = params.modelMatrix;
                draw.baseElevation          = params.topElevation + global.waterLevelOffset;
                draw.bedElevation           = draw.baseElevation - params.dropHeight;
                draw.flowMapStrength        = params.flowMapStrength;
                draw.flowUvScale            = params.flowUvScale;
                draw.waterfallDropAndSpeed  = {params.dropHeight, params.flowSpeed};
                draw.shorelineFoamIntensity = params.foamTrim;
                draw.customMeshAsset        = params.customMeshAsset;
                draw.flowMapAsset           = params.flowMapAsset;
                if (!field || !field->ExtractGerstnerConfig(draw.gerstner))
                    draw.gerstner.waveCount = 0;
                if (field)
                    field->ExportGpuImpulses(draw.impulseOriginsRadii, draw.impulseAmpsDirs, draw.gpuImpulseCount);
                draw.geometry             = geomDesc;
                draw.geometry.elevation   = draw.baseElevation;
                draw.shading              = shading;
                draw.proceduralMisc.w     = params.mistIntensity;
                draw.lakeRippleOrWaterfall.w = params.width;
                const auto cap               = GetSyncCapability();
                draw.syncable                = cap.syncable;
                draw.hasTimeIntegration      = cap.hasTimeIntegration;
                return draw;
            }

        private:
            Vector3 WorldToLocal(const Vector3 &worldPos) const
            {
                const Vector4 local4 = invModelMatrix * Vector4{worldPos.x, worldPos.y, worldPos.z, 1.f};
                return {local4.x, local4.y, local4.z};
            }

            Vector3 LocalToWorldPoint(const Vector3 &localPos) const
            {
                const Vector4 world4 = params.modelMatrix * Vector4{localPos.x, localPos.y, localPos.z, 1.f};
                return {world4.x, world4.y, world4.z};
            }

            Vector3 LocalToWorldVector(const Vector3 &localVec) const
            {
                const Vector4 world4 = params.modelMatrix * Vector4{localVec.x, localVec.y, localVec.z, 0.f};
                return {world4.x, world4.y, world4.z};
            }

            Vector3 LocalToWorldNormal(const Vector3 &localNormal) const
            {
                // Transform normal by (invModelMatrix)^T upper 3x3.
                Vector3 n{
                    invModelMatrix[0].x * localNormal.x + invModelMatrix[0].y * localNormal.y + invModelMatrix[0].z * localNormal.z,
                    invModelMatrix[1].x * localNormal.x + invModelMatrix[1].y * localNormal.y + invModelMatrix[1].z * localNormal.z,
                    invModelMatrix[2].x * localNormal.x + invModelMatrix[2].y * localNormal.y + invModelMatrix[2].z * localNormal.z,
                };
                if (n.Dot(n) <= 1e-8f)
                    return {0.f, 1.f, 0.f};
                n.Normalize();
                return n;
            }

            bool ContainsLocalXZ(const Vector3 &local) const
            {
                return local.x >= params.boundsMin.x && local.x <= params.boundsMax.x &&
                       local.z >= params.boundsMin.z && local.z <= params.boundsMax.z;
            }

            Uuid                                   id;
            WaterfallBodyParams                    params;
            Matrix4                                invModelMatrix = Matrix4::Identity();
            std::shared_ptr<const IWaterWaveField> field;
            WaterGeometryRenderDesc                geomDesc;
            WaterShadingSettings                   shading;
        };
    } // namespace

    WaterStatus ValidateWaterfallBodyParams(const WaterfallBodyParams &value)
    {
        if (!detail::InRange(value.topElevation, -WaterStateLimits::MAX_ELEVATION, WaterStateLimits::MAX_ELEVATION) ||
            !detail::InRange(value.dropHeight, 0.01, WaterStateLimits::MAX_DEPTH) ||
            !detail::InRange(value.width, 0.01, WaterStateLimits::MAX_ELEVATION) ||
            !detail::InRange(value.flowSpeed, 0.0, WaterStateLimits::MAX_SPEED) ||
            !detail::InRange(value.flowMapStrength, 0.0, 10.0) ||
            !detail::InRange(value.flowUvScale, 0.001, 1000.0) ||
            !detail::InRange(value.foamTrim, 0.0, 1.0) ||
            !detail::InRange(value.mistIntensity, 0.0, 10.0) ||
            !detail::FiniteVec3(value.boundsMin) || !detail::FiniteVec3(value.boundsMax) ||
            value.boundsMin.x > value.boundsMax.x || value.boundsMin.y > value.boundsMax.y || value.boundsMin.z > value.boundsMax.z ||
            !detail::InvertibleMat4(value.modelMatrix)) {
            return WaterError{WaterErrorCode::INVALID_ARGUMENT, "Invalid WaterfallBodyParams"};
        }
        return {};
    }

    WaterfallWaterBody::WaterfallWaterBody(Uuid                                 inId,
                                           WaterfallBodyParams                  inParams,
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

    WaterStatus WaterfallWaterBody::ExportSyncState(WaterBodySyncState &out) const
    {
        WaterBodySyncState state;
        state.bodyId     = id;
        state.bodyType   = WaterBodyType::WATERFALL;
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

    WaterStatus WaterfallWaterBody::CanApplySyncState(const WaterBodySyncState &state) const
    {
        if (state.bodyType != WaterBodyType::WATERFALL || !state.capability.syncable || !state.wave.has_value())
            return WaterError{WaterErrorCode::INCOMPATIBLE, "Sync state is incompatible with WaterfallWaterBody"};
        if (!simulator)
            return WaterError{WaterErrorCode::NOT_READY, "WaterfallWaterBody simulator unavailable"};
        return simulator->CanApplySyncState(*state.wave);
    }

    WaterStatus WaterfallWaterBody::ApplySyncState(const WaterBodySyncState &state, double wavePhaseSeconds)
    {
        if (const auto error = CanApplySyncState(state))
            return error;
        return simulator->ApplySyncState(*state.wave, wavePhaseSeconds);
    }

    WaterStatus WaterfallWaterBody::Validate() const
    {
        if (const auto error = ValidateWaterfallBodyParams(params))
            return error;
        if (const auto error = ValidateWaterShading(shading))
            return error;
        if (!simulator)
            return WaterError{WaterErrorCode::INVALID_ARGUMENT, "WaterfallWaterBody requires a wave simulator"};
        if (const auto error = simulator->Validate())
            return error;
        if (!geometry)
            return WaterError{WaterErrorCode::INVALID_ARGUMENT, "WaterfallWaterBody requires geometry"};
        return geometry->Validate();
    }

    void WaterfallWaterBody::Step(double dtSeconds, double wavePhaseSeconds)
    {
        if (simulator)
            simulator->Step(dtSeconds, wavePhaseSeconds);
    }

    WaterStatus WaterfallWaterBody::ApplyDisturbance(const WaveDisturbance &impulse)
    {
        if (!simulator)
            return WaterError{WaterErrorCode::NOT_READY, "WaterfallWaterBody simulator unavailable"};
        return simulator->ApplyDisturbance(impulse);
    }

    std::shared_ptr<const IWaterBodySurface> WaterfallWaterBody::CaptureSurface() const
    {
        const auto field = simulator ? simulator->CaptureField() : nullptr;
        const auto geomDesc = geometry ? geometry->DescribeRender(params.boundsMin, params.boundsMax, params.topElevation)
                                       : WaterGeometryRenderDesc{};
        return std::make_shared<WaterfallWaterSurface>(id, params, field, geomDesc, shading);
    }

    std::unique_ptr<IWaterBody> WaterfallWaterBody::Clone() const
    {
        return std::make_unique<WaterfallWaterBody>(
            id, params, simulator ? simulator->Clone() : nullptr, geometry ? geometry->Clone() : nullptr, shading);
    }
} // namespace sky::water
