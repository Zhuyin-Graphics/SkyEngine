//
// Created on 2026/12/23.
//

#include <framework/interface/IModule.h>
#include <framework/serialization/SerializationContext.h>
#include <network/world/NetworkMetadata.h>

namespace sky::net {

    // Process-unique metadata owner for NetworkWorldConfig and persistent network component schemas.
    class NetworkMetadataModule final : public IModule {
    public:
        void RegisterMeta() override
        {
            RegisterNetworkMetadata(SerializationContext::Get());
        }
    };

} // namespace sky::net

REGISTER_MODULE_TAGGED(sky::net::NetworkMetadataModule)
