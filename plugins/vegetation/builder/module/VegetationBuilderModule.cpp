//
// Created on 2026/12/23.
//

#include <builder/vegetation/VegetationBuilder.h>
#include <builder/vegetation/VegetationSource.h>

#include <framework/asset/AssetBuilderManager.h>
#include <framework/interface/IModule.h>

namespace sky::builder {

    class VegetationBuilderModule final : public IModule {
    public:
        void RegisterMeta() override
        {
            vegetation::RegisterVegetationSourceTypes();
            AssetBuilderManager::Get()->RegisterBuilder(new VegetationBuilder());
        }
    };

} // namespace sky::builder

REGISTER_MODULE_TAGGED(sky::builder::VegetationBuilderModule)
