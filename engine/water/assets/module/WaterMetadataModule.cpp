//
// Created on 2026/12/17.
//

#include <framework/interface/IModule.h>
#include <framework/serialization/SerializationContext.h>
#include <water/assets/WaterArchive.h>

namespace sky::water {
    class WaterMetadataModule final : public IModule {
    public:
        void RegisterMeta() override
        {
            RegisterWaterMetadata(SerializationContext::Get());
        }
    };
} // namespace sky::water
REGISTER_MODULE_TAGGED(sky::water::WaterMetadataModule)
