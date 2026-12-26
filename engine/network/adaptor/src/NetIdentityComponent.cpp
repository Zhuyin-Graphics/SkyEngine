//
// Created on 2026/12/15.
//

#include <network/world/NetIdentityComponent.h>

#include <framework/serialization/SerializationContext.h>
#include <framework/world/ComponentFactory.h>

namespace sky::net {

    void NetIdentityComponent::Reflect(SerializationContext *context)
    {
        if (context == nullptr) {
            return;
        }
        context->Register<NetIdentityComponent>(kNetIdentityComponentName);
        ComponentFactory::Get()->RegisterComponent<NetIdentityComponent>(*context, "Network");
    }

} // namespace sky::net
