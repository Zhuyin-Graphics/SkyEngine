//
// Created on 2026/12/23.
//

#include <framework/interface/IModule.h>
#include <framework/serialization/SerializationContext.h>
#include <jolt/PhysicsMetadata.h>

namespace sky::phy {

    class JoltMetadataModule final : public IModule {
    public:
        void RegisterMeta() override
        {
            RegisterPhysicsMetadata(SerializationContext::Get());
        }
    };

} // namespace sky::phy

REGISTER_MODULE_TAGGED(sky::phy::JoltMetadataModule)
