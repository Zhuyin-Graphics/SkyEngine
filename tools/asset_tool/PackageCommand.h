//
// C++ unified packager (`AssetTool pack`): closure calculation, chunk assignment,
// optional metadata payload verification, config/shader staging, and zero-temp-stage SKYPGK2 packing.
//

#pragma once

#include <framework/asset/AssetProduct.h>

#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

namespace sky {

    struct PackageCommandOptions {
        std::filesystem::path    projectDir;
        std::filesystem::path    engineDir;
        std::filesystem::path    cookedDir;
        std::filesystem::path    shadersDir;
        std::filesystem::path    outDir;
        std::string              presetName;
        std::string              platform;
        std::string              cookTarget;
        std::string              packageId;
        std::string              assetPackaging;       // loose | pkg (overrides preset if non-empty)
        std::string              shaderCachePackaging; // embedded | separate | none (overrides preset if non-empty)
        uint64_t                 volumeLimitBytes = 0;
        bool                     hasVolumeLimit   = false;
        bool                     development      = false;
        bool                     verifyPayloads   = false;
        std::vector<std::string> worlds;
        std::vector<std::string> extraRoots;
        std::string              defaultScene;
    };

    ProductStatus RunPackageCommand(const PackageCommandOptions &options);

} // namespace sky
