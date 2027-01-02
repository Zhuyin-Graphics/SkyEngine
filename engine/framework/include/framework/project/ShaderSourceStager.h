//
// Created on 2027/01/02.
//

#pragma once

#include <filesystem>
#include <map>
#include <string>
#include <vector>

namespace sky {

    struct ProjectDescriptor;

    struct StagedShaderModule {
        std::string              owner;
        std::vector<std::string> dependencies;
        std::vector<std::string> includeRoots;
        std::vector<std::string> files;
    };

    struct StagedShaderInventory {
        std::vector<StagedShaderModule>    modules;
        std::map<std::string, std::string> sources;
    };

    bool CollectShaderSourceInventory(const std::vector<std::filesystem::path> &configPaths,
                                      StagedShaderInventory                    &outInventory,
                                      std::string                              &error);

    bool StageShaderSourceInventory(const std::vector<std::filesystem::path> &configPaths,
                                    const std::filesystem::path              &destination,
                                    std::string                              &error);

    bool StageProjectShaderSources(const std::filesystem::path &engineDir,
                                   const ProjectDescriptor     &project,
                                   const std::filesystem::path &destination,
                                   std::string                 &error,
                                   const std::filesystem::path &modulesManifestOverride = {});

} // namespace sky
