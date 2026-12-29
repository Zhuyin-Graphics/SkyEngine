//
// Created on 2026/12/17.
//

#pragma once

#include <framework/world/World.h>
#include <water/WaterBedHeight.h>
#include <water/WaterTypes.h>

#include <memory>

namespace sky::water {
    class WaterPhysicsStepBridge;
    class WaterSession;

    class WaterSystem final : public IWorldSubSystem {
    public:
        static constexpr std::string_view NAME = "Water";
        WaterStatus                       SetConfig(const WaterConfig &value);
        void                              SetBedHeightProvider(std::shared_ptr<const IWaterBedHeightProvider> provider);
        void                              OnAttachToWorld(World &world) override;
        void                              OnDetachFromWorld(World &world) override;
        void                              OnWorldReset(World &world) override;
        void                              StartSimulation() override;
        void                              StopSimulation() override;
        void                              PreTick(float time) override;
        const WaterStatus                &GetLastError() const;

    private:
        void                                    ResetSession();
        void                                    SyncPhysicsBridge();
        void                                    DetachPhysicsBridge();
        World                                  *world = nullptr;
        Uuid                                    identity;
        uint64_t                                generation = 0;
        WaterConfig                             config;
        std::shared_ptr<WaterSession>           session;
        std::shared_ptr<WaterPhysicsStepBridge> physicsBridge;
        WaterStatus                             lastError;
        bool                                    running = false;
    };

    bool RegisterWaterWorld(std::string &error);
    void UnregisterWaterWorld();
} // namespace sky::water
