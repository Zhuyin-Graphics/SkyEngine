//
// Created on 2026/12/17.
//

#pragma once

#include <core/math/Vector3.h>
#include <core/util/Uuid.h>
#include <memory>
#include <water/WaterCommon.h>
#include <water/WaterRendering.h>
#include <water/geometry/IWaterGeometry.h>
#include <water/wave/IWaterWaveSimulator.h>

namespace sky::water {
    struct WaterBodySyncState;

    // Immutable snapshot-side water body surface; safe across threads.
    class IWaterBodySurface {
    public:
        virtual ~IWaterBodySurface()                                                 = default;
        virtual Uuid                   GetId() const                                 = 0;
        virtual WaterBodyType          GetType() const                               = 0;
        virtual int32_t                GetPriority() const                           = 0;
        virtual bool                   IsEnabled() const                             = 0;
        virtual WaterWaveSyncCapability GetSyncCapability() const
        {
            return {true, false};
        }
        bool IsSyncable() const
        {
            return GetSyncCapability().syncable;
        }
        bool HasTimeIntegration() const
        {
            return GetSyncCapability().hasTimeIntegration;
        }
        virtual bool                   ContainsXZ(const Vector3 &position) const     = 0;
        virtual WaterStatus            SampleSurface(const Vector3          &position,
                                                     const WaterGlobalState &global,
                                                     WaterSurfaceSample     &out) const = 0;
        virtual WaterRenderBodyDraw    BuildRenderDraw(const WaterGlobalState &global) const = 0;
    };

    // Authoritative simulation water body; owns decoupled wave simulator, geometry, and shading.
    class IWaterBody {
    public:
        virtual ~IWaterBody()                                                             = default;
        virtual Uuid                                  GetId() const                       = 0;
        virtual WaterBodyType                         GetType() const                     = 0;
        virtual int32_t                               GetPriority() const                 = 0;
        virtual bool                                  IsEnabled() const                   = 0;
        WaterWaveSyncCapability                       GetSyncCapability() const
        {
            const auto *sim = GetWaveSimulator();
            return sim ? sim->GetSyncCapability() : WaterWaveSyncCapability{true, false};
        }
        bool IsSyncable() const
        {
            return GetSyncCapability().syncable;
        }
        bool HasTimeIntegration() const
        {
            return GetSyncCapability().hasTimeIntegration;
        }
        virtual WaterStatus ExportSyncState(WaterBodySyncState &out) const
        {
            (void)out;
            return WaterError{WaterErrorCode::INCOMPATIBLE, "Water body does not support sync export"};
        }
        virtual WaterStatus CanApplySyncState(const WaterBodySyncState &state) const
        {
            (void)state;
            return WaterError{WaterErrorCode::INCOMPATIBLE, "Water body does not support sync import"};
        }
        virtual WaterStatus ApplySyncState(const WaterBodySyncState &state, double wavePhaseSeconds)
        {
            (void)state;
            (void)wavePhaseSeconds;
            return WaterError{WaterErrorCode::INCOMPATIBLE, "Water body does not support sync import"};
        }
        virtual WaterStatus                           Validate() const                    = 0;
        virtual void                                  Step(double dtSeconds, double wavePhaseSeconds) = 0;
        virtual WaterStatus                           ApplyDisturbance(const WaveDisturbance &impulse) = 0;
        virtual std::shared_ptr<const IWaterBodySurface> CaptureSurface() const           = 0;
        virtual const IWaterWaveSimulator            *GetWaveSimulator() const            = 0;
        virtual const IWaterGeometry                 *GetGeometry() const                 = 0;
        virtual const WaterShadingSettings           &GetShading() const                  = 0;
        virtual std::unique_ptr<IWaterBody>           Clone() const                       = 0;
    };
} // namespace sky::water
