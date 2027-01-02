//
// Project query and shader staging subcommands for AssetTool.
//

#pragma once

#include <filesystem>
#include <string>
#include <vector>

namespace sky::asset_tool {

    struct ProjectQueryOptions {
        std::filesystem::path    engineDir;
        std::filesystem::path    projectDir;
        std::string              presetName;
        std::string              requestedTarget;
        std::string              requestedPlatform;
        std::filesystem::path    modulesManifestOverride;
        std::vector<std::string> explicitShaderTargets;
    };

    struct StageShadersOptions {
        std::filesystem::path engineDir;
        std::filesystem::path projectDir;
        std::filesystem::path destination;
        std::filesystem::path modulesManifestOverride;
    };

    int RunProjectQueryCommand(const ProjectQueryOptions &options);
    int RunStageShadersCommand(const StageShadersOptions &options);

} // namespace sky::asset_tool
