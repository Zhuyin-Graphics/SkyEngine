//
// Created on 2026/12/23.
//

#pragma once

#include <array>
#include <core/environment/Singleton.h>
#include <framework/world/Component.h>
#include <unordered_map>
#include <vector>
#include <water/WaterPhysics.h>
#include <water/world/IWaterPhysicsBodyResolver.h>

namespace sky::water {
    static constexpr uint32_t MAX_BUOYANCY_PONTOONS = 8u;

    struct WaterBuoyancyComponentData {
        bool                                         enabled      = true;
        BuoyancySettings                             buoyancy;
        WaterWakeSettings                            wake;
        uint32_t                                     pontoonCount = 4u;
        std::array<BuoyancyPontoon, MAX_BUOYANCY_PONTOONS> pontoons{{
            {{-0.5f, -0.25f, -0.5f}, 0.35f, 1.f},
            {{0.5f, -0.25f, -0.5f}, 0.35f, 1.f},
            {{-0.5f, -0.25f, 0.5f}, 0.35f, 1.f},
            {{0.5f, -0.25f, 0.5f}, 0.35f, 1.f},
        }};
        // Zero uses the resolved physics body's mass.
        float massOverride = 0.f;
    };

    WaterStatus ValidateBuoyancyComponentData(const WaterBuoyancyComponentData &value);

    class WaterBuoyancyComponent;

    class WaterBuoyancyRegistry final : public Singleton<WaterBuoyancyRegistry> {
        friend class Singleton<WaterBuoyancyRegistry>;

    public:
        bool Attach(const Uuid &world, WaterBuoyancyComponent &component);
        void Detach(const Uuid &world, const WaterBuoyancyComponent &component);
        void CollectBuoyancyComponents(const Uuid &world, std::vector<WaterBuoyancyComponent *> &out) const;

    private:
        std::unordered_map<Uuid, std::vector<WaterBuoyancyComponent *>> componentsByWorld;
    };

    class WaterBuoyancyComponent final : public ComponentAdaptor<WaterBuoyancyComponentData> {
    public:
        COMPONENT_RUNTIME_INFO(WaterBuoyancyComponent)
        ~WaterBuoyancyComponent() override;
        static void                        Reflect(SerializationContext *context);
        void                               LoadJson(JsonInputArchive &archive) override;
        bool                               TryAttachToWorld(std::string &error) override;
        void                               OnDetachFromWorld() override;
        bool                               SetSettings(const WaterBuoyancyComponentData &value);
        const WaterBuoyancyComponentData  &GetSettings() const { return data; }

        void BindPhysicsBody(phy::PhysicsObjectId id, float mass, bool dynamic = true);
        void UnbindPhysicsBody();
        bool ResolvePhysicsBody(WaterPhysicsBodyBinding &out) const;

        WaterWakeEmitterState       &MutableWakeState() { return wakeState; }
        const WaterWakeEmitterState &GetWakeEmitterState() const { return wakeState; }
        void                         SetLastBuoyancyResult(const BuoyancyForceResult &value) { lastResult = value; }
        const BuoyancyForceResult   &GetLastBuoyancyResult() const { return lastResult; }

    private:
        Uuid                    attachedWorld;
        WaterPhysicsBodyBinding explicitBinding;
        WaterWakeEmitterState   wakeState;
        BuoyancyForceResult     lastResult;
    };
} // namespace sky::water
