//
// Created on 2026/12/17.
//

#pragma once

#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <utility>
#include <vector>
#include <water/IWaterSession.h>
#include <water/body/IWaterBody.h>

namespace sky::water {
    struct SyncedWaterBodyInput {
        Uuid                                id;
        uint64_t                            revision = 0;
        std::unique_ptr<IWaterBody>         body;
    };

    class WaterSession final : public IWaterSession {
    public:
        WaterStatus Init(const WaterConfig &, const Uuid &world, uint64_t generation);
        bool        HasBodyRevision(const Uuid &id, uint64_t revision) const;
        // Preserves existing body instances (and stateful wave simulators) when id and revision match.
        void        SyncBodies(std::span<SyncedWaterBodyInput> incoming);
        void        SetExternalWind(std::optional<Vector3> wind);
        // A suspended host still publishes controls, but preserves simulation time and accumulated debt.
        // Valid controls complete even if the time increment fails; failed increments preserve existing debt.
        WaterStatus Advance(double elapsedSeconds, bool advanceTime = true);
        void        Stop();
        WaterStatus Save(WaterCheckpoint &out) const override;
        WaterStatus Restore(const WaterCheckpoint &value) override;
        WaterStatus ExportSyncState(WaterSessionSyncState &out) const override;
        WaterStatus ApplySyncState(const WaterSessionSyncState &value) override;
        void        SetBedHeightProvider(std::shared_ptr<const IWaterBedHeightProvider> provider) override;
        void        ClearBedHeightProviderIfMatch(const std::shared_ptr<const IWaterBedHeightProvider> &expected) override;

        WaterResult<uint64_t>                Enqueue(const WaterCommand &) override;
        std::shared_ptr<const WaterSnapshot> AcquireSnapshot() const override;
        std::vector<WaterCommandCompletion>  DrainCompletions() override;
        WaterDiagnostics                     GetDiagnostics() const override;

    private:
        struct BodyEntry {
            Uuid                        id;
            uint64_t                    revision = 0;
            std::unique_ptr<IWaterBody> body;
        };

        void                                           EnsureDefaultBody();
        void                                           Publish();
        WaterCheckpoint                                state;
        WaterStamp                                     stamp;
        std::vector<BodyEntry>                         bodies;
        std::unique_ptr<IWaterBody>                    defaultBody;
        std::optional<Vector3>                         externalWind;
        std::shared_ptr<const IWaterBedHeightProvider> bedHeightProvider;
        std::vector<std::pair<uint64_t, WaterCommand>> pending;
        std::vector<WaterCommandCompletion>            completions;
        mutable std::mutex                             publishedMutex;
        std::shared_ptr<const WaterSnapshot>           published;
        bool                                           ready   = false;
        bool                                           stopped = false;
    };
} // namespace sky::water
