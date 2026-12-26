//
// Created on 2026/12/23.
//

#include <framework/interface/IModule.h>
#include <framework/serialization/SerializationContext.h>
#include <terrain/TerrainComponentData.h>

namespace sky::terrain {

    class TerrainMetadataModule final : public IModule {
    public:
        void RegisterMeta() override
        {
            RegisterTerrainMetadata(SerializationContext::Get());
        }
    };

} // namespace sky::terrain

REGISTER_MODULE_TAGGED(sky::terrain::TerrainMetadataModule)
