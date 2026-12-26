//
// Created on 2026/12/23.
//

#include <pvs/PVSAsset.h>

#include <framework/interface/IModule.h>

namespace sky {

    class PVSMetadataModule final : public IModule {
    public:
        void RegisterMeta() override
        {
            RegisterPVSAssetType();
        }
    };

} // namespace sky

REGISTER_MODULE_TAGGED(sky::PVSMetadataModule)
