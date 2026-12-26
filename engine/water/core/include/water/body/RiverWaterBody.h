//
// Created on 2026/12/17.
//

#pragma once

#include <core/math/Matrix4.h>
#include <water/body/IWaterBody.h>

namespace sky::water {
    struct RiverBodyParams {
        bool    enabled          = true;
        float   surfaceElevation = 0.f;
        float   channelHalfWidth = 10.f;
        float   channelDepth     = 4.f;
        Vector2 flowVelocity{2.f, 0.f};
        float   flowMapStrength  = 0.5f;
        float   flowUvScale      = 1.f;
        Uuid    flowMapAsset;
        Uuid    customMeshAsset;
        Vector3 boundsMin{-50.f, -10.f, -15.f};
        Vector3 boundsMax{50.f, 10.f, 15.f};
        Matrix4 modelMatrix = Matrix4::Identity();
    };

    WaterStatus ValidateRiverBodyParams(const RiverBodyParams &value);

    class RiverWaterBody final : public IWaterBody {
    public:
        RiverWaterBody(Uuid                                id,
                       RiverBodyParams                     params,
                       std::unique_ptr<IWaterWaveSimulator> simulator,
                       std::unique_ptr<IWaterGeometry>      geometry,
                       WaterShadingSettings                shading = {});

        Uuid          GetId() const override { return id; }
        WaterBodyType GetType() const override { return WaterBodyType::RIVER; }
        int32_t       GetPriority() const override { return 20; }
        bool          IsEnabled() const override { return params.enabled; }
        WaterStatus   ExportSyncState(WaterBodySyncState &out) const override;
        WaterStatus   CanApplySyncState(const WaterBodySyncState &state) const override;
        WaterStatus   ApplySyncState(const WaterBodySyncState &state, double wavePhaseSeconds) override;
        WaterStatus   Validate() const override;
        void          Step(double dtSeconds, double wavePhaseSeconds) override;
        WaterStatus   ApplyDisturbance(const WaveDisturbance &impulse) override;
        std::shared_ptr<const IWaterBodySurface> CaptureSurface() const override;
        const IWaterWaveSimulator               *GetWaveSimulator() const override { return simulator.get(); }
        const IWaterGeometry                    *GetGeometry() const override { return geometry.get(); }
        const WaterShadingSettings              &GetShading() const override { return shading; }
        const RiverBodyParams                   &GetParams() const { return params; }
        std::unique_ptr<IWaterBody>              Clone() const override;

    private:
        Uuid                                 id;
        RiverBodyParams                      params;
        std::unique_ptr<IWaterWaveSimulator> simulator;
        std::unique_ptr<IWaterGeometry>      geometry;
        WaterShadingSettings                 shading;
        double                               latestPhaseSeconds = 0.0;
    };
} // namespace sky::water
