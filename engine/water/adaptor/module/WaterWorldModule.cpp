//
// Created on 2026/12/17.
//

#include <core/logger/Logger.h>
#include <framework/interface/IModule.h>
#include <framework/serialization/SerializationContext.h>
#include <water/world/WaterBodyComponents.h>
#include <water/world/WaterSystem.h>

static const char *TAG = "Water.World";

namespace sky::water {
    class WaterWorldModule final : public IModule {
    public:
        void RegisterMeta() override
        {
            ReflectWaterBodyComponents(SerializationContext::Get());
        }

        bool Init(const StartArguments &) override
        {
            std::string error;
            registered = RegisterWaterWorld(error);
            if (!registered)
                LOG_E(TAG, "%s", error.c_str());
            return registered;
        }

        void Shutdown() override
        {
            if (registered)
                UnregisterWaterWorld();
            registered = false;
        }

    private:
        bool registered = false;
    };
} // namespace sky::water
REGISTER_MODULE_TAGGED(sky::water::WaterWorldModule)
