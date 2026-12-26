//
// C++ shader usage emitter: generates canonical ShaderUsageCollector v3 JSON
// and distribution.json v2 directly from GlobalVariantLayout, module shader
// inventories, and cooked SPRD v3 MaterialAssetData products.
//

#pragma once

#include <framework/asset/AssetProduct.h>

#include <filesystem>
#include <string>
#include <vector>

namespace sky {

    struct ShaderUsageEmitOptions {
        std::filesystem::path    projectDir;
        std::filesystem::path    engineDir;
        std::filesystem::path    cookedDir;
        std::filesystem::path    shaderSourcesDir;
        std::filesystem::path    outputUsagePath;
        std::filesystem::path    outputDistributionPath;
        std::filesystem::path    modulesManifest;
        std::string              distributionName;
        std::string              platform;
        std::string              presetName;
        std::vector<std::string> shaderTargets;
    };

    ProductStatus EmitShaderUsage(const ShaderUsageEmitOptions &options);

} // namespace sky
