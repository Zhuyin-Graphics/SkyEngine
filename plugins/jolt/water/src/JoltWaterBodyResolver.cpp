//
// Created on 2026/12/23.
//

#include <jolt/water/JoltWaterBodyResolver.h>

#include <framework/interface/Interface.h>
#include <framework/world/Actor.h>
#include <jolt/components/PhysicsBodyComponent.h>

namespace sky::phy {
    bool JoltWaterBodyResolver::ResolveActorBody(const Actor &actor, water::WaterPhysicsBodyBinding &out) const
    {
        const auto *body = actor.GetComponent<PhysicsBodyComponent>();
        if (!body || !IsValid(body->GetObjectId()))
            return false;
        out.objectId = body->GetObjectId();
        out.mass     = body->GetMass();
        out.dynamic  = body->GetKind() == BodyKind::Dynamic;
        return true;
    }

    bool RegisterJoltWaterBridge()
    {
        auto *service  = Interface<water::IWaterPhysicsBodyResolver>::Get();
        auto &resolver = *JoltWaterBodyResolver::Get();
        if (service->GetApi() == &resolver)
            return true;
        if (service->GetApi() != nullptr)
            return false;
        service->Register(resolver);
        return true;
    }

    void UnregisterJoltWaterBridge()
    {
        auto *service  = Interface<water::IWaterPhysicsBodyResolver>::Get();
        auto &resolver = *JoltWaterBodyResolver::Get();
        if (service->GetApi() == &resolver)
            service->UnRegister();
    }
} // namespace sky::phy
