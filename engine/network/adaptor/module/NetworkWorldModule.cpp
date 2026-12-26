//
// Created on 2026/12/14.
//

#include <network/world/NetworkWorldSubSystem.h>

#include <framework/interface/IModule.h>
#include <framework/serialization/SerializationContext.h>

namespace sky::net {

    // Runtime component and WorldSubSystem owner for NetworkWorld (metadata owned by Network.Metadata).
    class NetworkWorldModule final : public IModule {
    public:
        void RegisterMeta() override
        {
            RegisterNetworkWorldRuntimeComponents(SerializationContext::Get());
        }

        bool Init(const StartArguments &) override
        {
            if (initialized) {
                return true;
            }
            if (!RegisterNetworkWorldSubSystem()) {
                return false;
            }
            initialized = true;
            return true;
        }

        void Shutdown() override
        {
            if (!initialized) {
                return;
            }
            UnregisterNetworkWorldSubSystem();
            initialized = false;
        }

    private:
        bool initialized = false;
    };

} // namespace sky::net

REGISTER_MODULE_TAGGED(sky::net::NetworkWorldModule)
