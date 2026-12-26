//
// Created on 2026/12/23.
//

#include <framework/interface/IModule.h>
#include <framework/serialization/SerializationContext.h>
#include <vegetation/VegetationComponentData.h>

namespace sky::vegetation {

    class VegetationMetadataModule final : public IModule {
    public:
        void RegisterMeta() override
        {
            RegisterVegetationMetadata(SerializationContext::Get());
        }
    };

} // namespace sky::vegetation

REGISTER_MODULE_TAGGED(sky::vegetation::VegetationMetadataModule)
