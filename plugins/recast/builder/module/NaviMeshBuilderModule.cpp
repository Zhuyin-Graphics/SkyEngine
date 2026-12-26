//
// Created on 2026/10/30.
//

#include <builder/navigation/NaviMeshBuilder.h>

#include <framework/asset/AssetBuilderManager.h>
#include <framework/interface/IModule.h>

namespace sky::builder {

    class NaviMeshBuilderModule final : public IModule {
    public:
        void RegisterMeta() override
        {
            AssetBuilderManager::Get()->RegisterBuilder(new NaviMeshBuilder());
        }
    };

} // namespace sky::builder
REGISTER_MODULE_TAGGED(sky::builder::NaviMeshBuilderModule)
