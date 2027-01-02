//
// Created on 2027/01/02.
//

#pragma once

#include <memory>

namespace sky {
    class IAssetToolCommand;
    class IPackageContributor;
}

namespace sky::aurora {

    std::shared_ptr<IAssetToolCommand>   CreateAuroraShaderUsageCommand();
    std::shared_ptr<IPackageContributor> CreateAuroraPackageContributor();

} // namespace sky::aurora
