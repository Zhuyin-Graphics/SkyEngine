//
// Created on 2026/12/23.
//

#include <framework/interface/IModule.h>
#include <framework/serialization/SerializationContext.h>
#include <navigation/NavigationComponentData.h>

namespace sky::ai {

    class RecastMetadataModule final : public IModule {
    public:
        void RegisterMeta() override
        {
            RegisterNavigationMetadata(SerializationContext::Get());
        }
    };

} // namespace sky::ai

REGISTER_MODULE_TAGGED(sky::ai::RecastMetadataModule)
