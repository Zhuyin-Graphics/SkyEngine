//
// Created on 2026/12/17.
//

#pragma once

#include <memory>
#include <span>
#include <vector>
#include <water/WaterBedHeight.h>
#include <water/WaterCommon.h>
#include <water/WaterRendering.h>
#include <water/body/IWaterBody.h>

namespace sky::water {
    // Immutable publication holding captured body surfaces; safe across threads.
    struct WaterSnapshot {
        WaterStamp                                       stamp;
        WaterGlobalState                                 state;
        WaterWaveSyncState                               sync;
        std::vector<std::shared_ptr<const IWaterBodySurface>> bodies;
        std::shared_ptr<const IWaterBedHeightProvider>        bedHeightProvider;
        double                                           simulationSeconds = 0.0;
        double                                           wavePhaseSeconds  = 0.0;
        double                                           timeScale         = 1.0;
        bool                                             paused            = false;
        bool                                             stopped           = false;

        WaterWaveSyncCapability GetSyncCapability() const;
        bool                    IsSyncable() const
        {
            return GetSyncCapability().syncable;
        }
        bool HasTimeIntegration() const
        {
            return GetSyncCapability().hasTimeIntegration;
        }
        WaterStatus SampleSurface(const Vector3 &position, WaterSurfaceSample &out) const;
        WaterStatus SampleSurfaceBatch(std::span<const Vector3> positions, std::span<WaterSurfaceSample> out) const;
        WaterStatus BuildRenderFrame(const Vector3 *externalWind, WaterRenderFrame &out) const;
    };
} // namespace sky::water
