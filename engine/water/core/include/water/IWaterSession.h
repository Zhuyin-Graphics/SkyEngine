//
// Created on 2026/12/17.
//

#pragma once

#include <memory>
#include <vector>
#include <water/WaterBedHeight.h>
#include <water/WaterRendering.h>
#include <water/WaterSnapshot.h>
#include <water/WaterTypes.h>

namespace sky::water {
    struct WaterSessionSyncState;

    // Acquisition and retained snapshot reads are thread-safe; all other operations use the host thread.
    class IWaterSession {
    public:
        virtual ~IWaterSession()                                                           = default;
        virtual WaterResult<uint64_t>                Enqueue(const WaterCommand &)         = 0;
        virtual std::shared_ptr<const WaterSnapshot> AcquireSnapshot() const               = 0;
        virtual std::vector<WaterCommandCompletion>  DrainCompletions()                    = 0;
        virtual WaterDiagnostics                     GetDiagnostics() const                = 0;
        virtual WaterStatus                          Save(WaterCheckpoint &out) const      = 0;
        virtual WaterStatus                          Restore(const WaterCheckpoint &value) = 0;
        virtual WaterStatus                          ExportSyncState(WaterSessionSyncState &out) const = 0;
        virtual WaterStatus                          ApplySyncState(const WaterSessionSyncState &value) = 0;
        virtual void                                 SetBedHeightProvider(std::shared_ptr<const IWaterBedHeightProvider> provider)
        {
            (void)provider;
        }
        virtual void                                 ClearBedHeightProviderIfMatch(const std::shared_ptr<const IWaterBedHeightProvider> &expected)
        {
            (void)expected;
        }
    };

    class IWaterWorldProvider {
    public:
        virtual ~IWaterWorldProvider()                                                                       = default;
        virtual WaterResult<std::shared_ptr<IWaterSession>> Resolve(const Uuid &world)                       = 0;
        virtual WaterStatus BuildAuthoredRenderFrame(const Uuid          &world,
                                                     double               presentationSeconds,
                                                     const Vector3       *externalWind,
                                                     WaterRenderFrame    &out) const                         = 0;
        virtual WaterStatus QueryWeatherBinding(const Uuid &world, WaterWeatherBinding &out) const           = 0;
        virtual WaterStatus SetBedHeightProvider(const Uuid &world, std::shared_ptr<const IWaterBedHeightProvider> provider)
        {
            (void)world;
            (void)provider;
            return WaterError{WaterErrorCode::NOT_READY, "Bed height provider binding is unsupported"};
        }
        virtual WaterStatus ClearBedHeightProviderIfMatch(const Uuid &world, const std::shared_ptr<const IWaterBedHeightProvider> &expected)
        {
            (void)world;
            (void)expected;
            return WaterError{WaterErrorCode::NOT_READY, "Bed height provider binding is unsupported"};
        }
    };
} // namespace sky::water
