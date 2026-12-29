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
    namespace {
        bool ValidateBuoyancySchema(const WaterBuoyancyComponentData &value, std::string &error)
        {
            if (const auto invalid = ValidateBuoyancyComponentData(value)) {
                error = invalid->message;
                return false;
            }
            return true;
        }
    } // namespace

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
        context->Register<WaterBuoyancyComponent>(kWaterBuoyancyComponentName);
        ComponentFactory::Get()->RegisterComponent<WaterBuoyancyComponent>(
            "Water", {}, &ComponentFactory::ValidatePersistentData<WaterBuoyancyComponentData, &ValidateBuoyancySchema>);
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
