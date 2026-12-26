//
// Created on 2026/12/23.
//

#include <builder/pvs/PVSBuilder.h>

#include <framework/asset/AssetBuilderManager.h>
#include <framework/interface/IModule.h>

namespace sky::builder {

    class PVSBuilderModule final : public IModule {
    public:
        void RegisterMeta() override
        {
            AssetBuilderManager::Get()->RegisterBuilder(new PVSBuilder());
        }
    };

} // namespace sky::builder

REGISTER_MODULE_TAGGED(sky::builder::PVSBuilderModule)
