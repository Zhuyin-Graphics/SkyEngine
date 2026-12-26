//
// Created on 2026/12/17.
//

#pragma once

#include <core/math/Matrix4.h>
#include <water/body/IWaterBody.h>

namespace sky::water {
    struct WaterfallBodyParams {
        bool    enabled         = true;
        float   topElevation    = 10.f;
        float   dropHeight      = 10.f;
        float   width           = 6.f;
        float   flowSpeed       = 9.f;
        float   flowMapStrength = 0.5f;
        float   flowUvScale     = 1.f;
        float   foamTrim        = 0.85f;
        float   mistIntensity   = 0.6f;
        Uuid    flowMapAsset;
        Uuid    customMeshAsset;
        Vector3 boundsMin{-4.f, 0.f, -5.f};
        Vector3 boundsMax{4.f, 12.f, 5.f};
        Matrix4 modelMatrix = Matrix4::Identity();
    };

    WaterStatus ValidateWaterfallBodyParams(const WaterfallBodyParams &value);

    class WaterfallWaterBody final : public IWaterBody {
    public:
        WaterfallWaterBody(Uuid                                id,
                           WaterfallBodyParams                 params,
                           std::unique_ptr<IWaterWaveSimulator> simulator,
                           std::unique_ptr<IWaterGeometry>      geometry,
                           WaterShadingSettings                shading = {});

        Uuid          GetId() const override { return id; }
        WaterBodyType GetType() const override { return WaterBodyType::WATERFALL; }
        int32_t       GetPriority() const override { return 30; }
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
        const WaterfallBodyParams               &GetParams() const { return params; }
        std::unique_ptr<IWaterBody>              Clone() const override;

    private:
        Uuid                                 id;
        WaterfallBodyParams                  params;
        std::unique_ptr<IWaterWaveSimulator> simulator;
        std::unique_ptr<IWaterGeometry>      geometry;
        WaterShadingSettings                 shading;
    };
} // namespace sky::water
