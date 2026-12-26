//
// Created on 2026/12/23.
//

#include <water/world/WaterBuoyancyComponent.h>

#include <algorithm>
#include <cmath>
#include <framework/interface/Interface.h>
#include <framework/serialization/JsonArchive.h>
#include <framework/serialization/PropertyCommon.h>
#include <framework/serialization/SerializationContext.h>
#include <framework/world/Actor.h>
#include <framework/world/ComponentFactory.h>
#include <framework/world/World.h>

namespace sky::water {
    WaterStatus ValidateBuoyancyComponentData(const WaterBuoyancyComponentData &value)
    {
        if (const auto err = ValidateBuoyancySettings(value.buoyancy))
            return err;
        if (const auto err = ValidateWaterWakeSettings(value.wake))
            return err;
        if (value.pontoonCount == 0u || value.pontoonCount > MAX_BUOYANCY_PONTOONS)
            return WaterError{WaterErrorCode::INVALID_ARGUMENT, "Buoyancy pontoonCount must be in [1, 8]"};
        if (!std::isfinite(value.massOverride) || value.massOverride < 0.f || value.massOverride > 1e9f)
            return WaterError{WaterErrorCode::INVALID_ARGUMENT, "Buoyancy massOverride must be finite and non-negative"};

        float totalWeight = 0.f;
        for (uint32_t i = 0; i < value.pontoonCount; ++i) {
            const auto &p = value.pontoons[i];
            if (!std::isfinite(p.localOffset.x) || !std::isfinite(p.localOffset.y) || !std::isfinite(p.localOffset.z) ||
                !std::isfinite(p.radius) || p.radius < 0.001f || p.radius > 1000.f ||
                !std::isfinite(p.volumeWeight) || p.volumeWeight < 0.f || p.volumeWeight > 1000.f) {
                return WaterError{WaterErrorCode::INVALID_ARGUMENT, "Invalid buoyancy pontoon in component data"};
            }
            totalWeight += p.volumeWeight;
        }
        if (totalWeight <= 0.f)
            return WaterError{WaterErrorCode::INVALID_ARGUMENT, "Buoyancy pontoon weights must sum above zero"};
        return {};
    }

    bool WaterBuoyancyRegistry::Attach(const Uuid &world, WaterBuoyancyComponent &component)
    {
        if (!world)
            return false;
        auto      &list   = componentsByWorld[world];
        const bool exists = std::any_of(list.begin(), list.end(), [&](const auto *p) { return p == &component; });
        if (exists || list.size() >= 1024u)
            return false;
        list.push_back(&component);
        return true;
    }

    void WaterBuoyancyRegistry::Detach(const Uuid &world, const WaterBuoyancyComponent &component)
    {
        const auto found = componentsByWorld.find(world);
        if (found == componentsByWorld.end())
            return;
        auto &list = found->second;
        list.erase(std::remove_if(list.begin(), list.end(), [&](const auto *p) { return p == &component; }), list.end());
        if (list.empty())
            componentsByWorld.erase(found);
    }

    void WaterBuoyancyRegistry::CollectBuoyancyComponents(const Uuid &world, std::vector<WaterBuoyancyComponent *> &out) const
    {
        out.clear();
        const auto found = componentsByWorld.find(world);
        if (found == componentsByWorld.end())
            return;
        out = found->second;
    }

    WaterBuoyancyComponent::~WaterBuoyancyComponent()
    {
        OnDetachFromWorld();
    }

    void WaterBuoyancyComponent::Reflect(SerializationContext *context)
    {
        if (context == nullptr)
            return;
        constexpr auto label = static_cast<uint32_t>(CommonPropertyKey::LABEL);
        constexpr auto min   = static_cast<uint32_t>(CommonPropertyKey::RANGE_MIN);
        constexpr auto max   = static_cast<uint32_t>(CommonPropertyKey::RANGE_MAX);

        context->Register<WaterBuoyancyComponentData>("WaterBuoyancyComponentData")
            .Member<&WaterBuoyancyComponentData::enabled>("enabled")
            .Member<&WaterBuoyancyComponentData::buoyancy>("buoyancy")
            .Member<&WaterBuoyancyComponentData::wake>("wake")
            .Member<&WaterBuoyancyComponentData::pontoonCount>("pontoonCount")
            .Property(label, Any(std::string_view("Pontoon Count")))
            .Property(min, Any(1u))
            .Property(max, Any(MAX_BUOYANCY_PONTOONS))
            .Member<&WaterBuoyancyComponentData::pontoons>("pontoons")
            .Member<&WaterBuoyancyComponentData::massOverride>("massOverride")
            .Property(label, Any(std::string_view("Mass Override (0 = Physics)")))
            .Property(min, Any(0.f))
            .Property(max, Any(1e9f));

        context->Register<WaterBuoyancyComponent>("WaterBuoyancyComponent");
        ComponentFactory::Get()->RegisterComponent<WaterBuoyancyComponent>("Water", {}, [](const void *value, std::string &error) {
            if (const auto invalid = ValidateBuoyancyComponentData(*static_cast<const WaterBuoyancyComponentData *>(value))) {
                error = invalid->message;
                return false;
            }
            return true;
        });
        const bool persistent = ComponentFactory::Get()->RegisterPersistentDataType(
            TypeInfo<WaterBuoyancyComponent>::RegisteredId(),
            TypeInfoObj<WaterBuoyancyComponentData>::Get()->RtInfo(),
            [](const void *value, std::vector<ComponentAssetReference> &, std::string &error) {
                if (!value) {
                    error = "WaterBuoyancyComponentData is null";
                    return false;
                }
                if (const auto invalid = ValidateBuoyancyComponentData(*static_cast<const WaterBuoyancyComponentData *>(value))) {
                    error = invalid->message;
                    return false;
                }
                return true;
            },
            [](const void *value, std::string &error) {
                if (!value) {
                    error = "WaterBuoyancyComponentData is null";
                    return false;
                }
                if (const auto invalid = ValidateBuoyancyComponentData(*static_cast<const WaterBuoyancyComponentData *>(value))) {
                    error = invalid->message;
                    return false;
                }
                return true;
            });
        SKY_ASSERT(persistent);
    }

    void WaterBuoyancyComponent::LoadJson(JsonInputArchive &archive)
    {
        WaterBuoyancyComponentData loaded;
        archive.LoadValueObject(loaded);
        if (!archive.GetError().empty())
            return;
        if (const auto invalid = ValidateBuoyancyComponentData(loaded)) {
            archive.SetError(invalid->message);
            return;
        }
        data = loaded;
    }

    bool WaterBuoyancyComponent::TryAttachToWorld(std::string &error)
    {
        if (const auto invalid = ValidateBuoyancyComponentData(data)) {
            error = invalid->message;
            return false;
        }
        const auto *world = GetActor() ? GetActor()->GetWorld() : nullptr;
        if (!world) {
            error = "WaterBuoyancyComponent requires an attached World";
            return false;
        }
        const auto id = world->GetRuntimeId();
        if (attachedWorld == id)
            return true;
        if (!WaterBuoyancyRegistry::Get()->Attach(id, *this)) {
            error = "Failed to attach WaterBuoyancyComponent to World";
            return false;
        }
        attachedWorld = id;
        return true;
    }

    void WaterBuoyancyComponent::OnDetachFromWorld()
    {
        if (attachedWorld) {
            WaterBuoyancyRegistry::Get()->Detach(attachedWorld, *this);
            attachedWorld = Uuid{};
        }
    }

    bool WaterBuoyancyComponent::SetSettings(const WaterBuoyancyComponentData &value)
    {
        if (ValidateBuoyancyComponentData(value))
            return false;
        data = value;
        return true;
    }

    void WaterBuoyancyComponent::BindPhysicsBody(phy::PhysicsObjectId id, float mass, bool dynamic)
    {
        explicitBinding = WaterPhysicsBodyBinding{id, mass, dynamic};
    }

    void WaterBuoyancyComponent::UnbindPhysicsBody()
    {
        explicitBinding = WaterPhysicsBodyBinding{};
    }

    bool WaterBuoyancyComponent::ResolvePhysicsBody(WaterPhysicsBodyBinding &out) const
    {
        if (phy::IsValid(explicitBinding.objectId)) {
            out = explicitBinding;
            return true;
        }
        const auto *actor = GetActor();
        if (!actor)
            return false;
        auto *resolver = Interface<IWaterPhysicsBodyResolver>::Get()->GetApi();
        return resolver && resolver->ResolveActorBody(*actor, out);
    }
} // namespace sky::water
