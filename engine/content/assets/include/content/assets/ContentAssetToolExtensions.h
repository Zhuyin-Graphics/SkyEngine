//
// Created on 2027/01/02.
//

#pragma once

#include <memory>

namespace sky {
    class IAssetToolCommand;
    class IPackageContributor;
}

namespace sky::content {

    std::shared_ptr<IAssetToolCommand>   CreateContentSceneExportCommand();
    std::shared_ptr<IPackageContributor> CreateContentPackageContributor();

} // namespace sky::content
