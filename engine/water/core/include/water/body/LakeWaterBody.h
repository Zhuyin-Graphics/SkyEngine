//
// Created on 2026/12/17.
//

#pragma once

#include <water/body/IWaterBody.h>

namespace sky::water {
    struct LakeBodyParams {
        bool    enabled             = true;
        float   surfaceElevation    = 0.f;
        float   depth               = 12.f;
        float   windRippleAmplitude = 0.04f;
        float   windRippleScale     = 1.2f;
        float   damping             = 0.8f;
        Vector3 boundsMin{-40.f, -15.f, -40.f};
        Vector3 boundsMax{40.f, 15.f, 40.f};
    };

    WaterStatus ValidateLakeBodyParams(const LakeBodyParams &value);

    class LakeWaterBody final : public IWaterBody {
    public:
        LakeWaterBody(Uuid                                id,
                      LakeBodyParams                      params,
                      std::unique_ptr<IWaterWaveSimulator> simulator,
                      std::unique_ptr<IWaterGeometry>      geometry,
                      WaterShadingSettings                shading = {});

        Uuid          GetId() const override { return id; }
        WaterBodyType GetType() const override { return WaterBodyType::LAKE; }
        int32_t       GetPriority() const override { return 10; }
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
        const LakeBodyParams                    &GetParams() const { return params; }
        std::unique_ptr<IWaterBody>              Clone() const override;

    private:
        Uuid                                 id;
        LakeBodyParams                       params;
        std::unique_ptr<IWaterWaveSimulator> simulator;
        std::unique_ptr<IWaterGeometry>      geometry;
        WaterShadingSettings                 shading;
        double                               latestPhaseSeconds = 0.0;
    };
} // namespace sky::water
