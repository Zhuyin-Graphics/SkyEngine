#pragma once

#include <memory>

namespace sky {
    class CookConfig;
}
namespace sky::phy {
    class IMeshAuthoringCompiler;
}
namespace sky::aurora::cook {
    // Optional explicit CookConfig for isolated unit tests; nullptr queries AssetBuilderManager::Get()->GetCookConfig().
    std::shared_ptr<phy::IMeshAuthoringCompiler> CreateMeshAuthoringCompiler(std::shared_ptr<const CookConfig> cookConfig = {});
} // namespace sky::aurora::cook
